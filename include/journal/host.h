/*
 * Copyright (c) 2026 Germán Méndez Bravo (Kronuz)
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

// One directory per host (Detent async-drivers Q3 (b)): every group of the host and every loop's
// turn log in one flat directory under one owner lock, the directory's own lock, which strata's
// cold tier takes too. A group holds a table entry and no descriptor. Names:
//
//   layout                          RJHL0001: L and the log generation; replaced whole
//   groups-<slot:3x>-<node:9x>      RJGT0001: the group table's entries under one node of a slot's
//                                   trie, at most leaf_bytes unless one entry; replaced whole
//   l<generation:16x>-<loop:4x>-turns-<segment:16x>   a loop's RFTW0002 segment
//   g<group:16x>-artifact-<incarnation:16x><serial:16x>   a group's artifact
//
// docs/design/host-layout.md has the layout and the re-partition protocol.

#pragma once

#include "turn_driver.h"
#include <algorithm>
#include <bit>
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <functional>
#include <limits>
#include <map>
#include <mutex>
#include <thread>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <system_error>
#include <tuple>
#include <vector>
#include "host_table.h"

namespace kronuz::journal {

// A view of the host's directory under a name prefix: a loop's turn log, or a group's
// artifacts. Names pass through with the prefix; scan_directory yields what `scan` lists; the
// owner lock is the host's, so the view's is a token that holds nothing.
class PrefixIO final : public IO {
public:
	using Scan = std::function<std::unique_ptr<DirectoryCursor>()>;
	PrefixIO(std::shared_ptr<IO> io, std::string prefix, Scan scan) : io_(std::move(io)), prefix_(std::move(prefix)), scan_(std::move(scan)) {}
	FilesystemClass directory_filesystem() const override { return io_->directory_filesystem(); }
	DirectoryTrust directory_trust() const override { return io_->directory_trust(); }
	std::unique_ptr<OwnerLock> acquire_owner(bool) override { return std::make_unique<OwnerLock>(); }
	void open_existing_read_only_into(std::string_view name, File& file) override { io_->open_existing_read_only_into(path(name), file); }
	bool open_reclaim_candidate_read_only_into(std::string_view name, File& file) override { return io_->open_reclaim_candidate_read_only_into(path(name), file); }
	std::unique_ptr<File> open_reclaim_candidate_read_only(std::string_view name) override { return io_->open_reclaim_candidate_read_only(path(name)); }
	std::unique_ptr<File> open_existing(std::string_view name) override { return io_->open_existing(path(name)); }
	std::unique_ptr<File> open_existing_read_only(std::string_view name) override { return io_->open_existing_read_only(path(name)); }
	std::unique_ptr<File> create_exclusive(std::string_view name) override { return io_->create_exclusive(path(name)); }
	void replace(std::string_view source, std::string_view destination) override { io_->replace(path(source), path(destination)); }
	void remove(std::string_view name) override { io_->remove(path(name)); }
	std::unique_ptr<DirectoryCursor> scan_directory() override { return scan_(); }
	std::optional<EntryFootprint> entry_footprint(std::string_view name) override { return io_->entry_footprint(path(name)); }
	std::optional<EntryInspection> inspect_entry(std::string_view name) override { return io_->inspect_entry(path(name)); }
	std::unique_ptr<File> open_reclaim_candidate(std::string_view name) override { return io_->open_reclaim_candidate(path(name)); }
	void sync_directory() override { io_->sync_directory(); }
	void flush_device() override { io_->flush_device(); }
	bool syncs_need_device_flush() const noexcept override { return io_->syncs_need_device_flush(); }
	void sync_files(std::span<File* const> files) override { io_->sync_files(files); }
	void sync_data_files(std::span<File* const> files) override { io_->sync_data_files(files); }
	void sync_files_and_directory(std::span<File* const> files) override { io_->sync_files_and_directory(files); }
	void order_files_and_directory(std::span<File* const> files) override { io_->order_files_and_directory(files); }
private:
	std::string path(std::string_view name) const { return prefix_ + std::string(name); }
	std::shared_ptr<IO> io_;
	std::string prefix_;
	Scan scan_;
};

// A close's table record: committed now, or staged on the host until Host::commit_closes.
enum class Close { now, deferred };

// The host: its directory's lock, layout and group table, and one turn driver per loop. Opening
// recovers every loop's log of the stored generation and marks the ids recovery calls lost in
// the table before anything else; another L re-partitions first. Stores (store.h) open on it
// and must not outlive it: a Host outlives every Journal on it, and a Debug build aborts at
// ~Host while a Store still holds a group.
class Host {
public:
	Host(std::shared_ptr<IO> io, Identity identity, HostOptions options = {}) : io_(std::move(io)), identity_(identity), options_(options) {
		if (!io_) { throw std::invalid_argument("null host IO"); }
		if (!options_.loops || options_.loops > host_detail::slots) { throw std::invalid_argument("a host runs 1 to 4,096 loops"); }
		lock_ = io_->acquire_owner(OwnerLockOptions{OwnerLockMode::directory, OwnerFile::open_existing});
		open();
	}
	Host(const Host&) = delete;
	Host& operator=(const Host&) = delete;
	~Host() { assert(holds_.empty() && "a Host outlives every Journal on it: a Store still holds a group, and its Journal's end would unhold on a destroyed Host"); }

	std::uint32_t loops() const noexcept { return loops_; }
	std::uint64_t generation() const noexcept { return generation_; }
	std::uint32_t loop(std::uint64_t group) const noexcept { return host_detail::loop(host_detail::slot(group), loops_); }
	TurnDriver& driver(std::uint32_t loop) { return *drivers_.at(loop); }
	TurnDriver& driver_of(std::uint64_t group) { return driver(loop(group)); }
	IO& io() noexcept { return *io_; }
	// Flushes the host's device cache now, in any flush mode (`IO::flush_device`): a caller whose
	// promise must survive a power loss although its syncs are plain calls it after the writes the
	// promise covers. Synchronous; a failure throws what the IO throws.
	void flush_device() { io_->flush_device(); }
	// Hands the loop's range table to the calling thread, for a caller that serializes the loop
	// itself (strata's turn mutex): that serialization orders this after the old owner's last table
	// call. Debug builds then check the loop's table calls against this thread.
	void adopt_loop(std::uint32_t loop) {
		[[maybe_unused]] auto& ranges = ranges_.at(loop);
#ifndef NDEBUG
		ranges.owner = std::this_thread::get_id();
#endif
	}
	// The group's table entry. Open and lost entries live in memory; a closed one only in its
	// shard file, read back here, so a closed id costs the live host nothing.
	std::optional<GroupEntry> entry(std::uint64_t group) const {
		if (const auto* found = resident(group)) { return *found; }
		return stored(group);
	}
	// An open entry is stored once its group has a record (recovered, in the log or staged) or a
	// table manifest, or while it is created or recovered and not released: a founding
	// (Store::found) released before its first record reads none at once, as after a crash.
	GroupStatus status(std::uint64_t group) const {
		std::optional<GroupEntry> closed;
		const auto* found = resident(group);
		if (!found) { closed = stored(group); found = closed ? &*closed : nullptr; }
		if (!found) { return GroupStatus::none; }
		if (found->state == GroupState::lost) { return GroupStatus::lost; }
		if (found->state == GroupState::closed) { return GroupStatus::closed; }
		if (found->state == GroupState::deleted) { return GroupStatus::none; }
		auto& turns = drivers_.at(loop(group));
		if (turns->lost(group)) { return GroupStatus::lost; }
		if (found->bound) { return GroupStatus::bounded; }
		return (opened_[loop(group)].contains(group) && !released(group)) || turns->has_group(group) || turns->holds(group) || !found->manifest.empty() ? GroupStatus::stored : GroupStatus::none;
	}
	// A bounded group's bound (GroupStatus::bounded), or 0.
	std::uint64_t bound(std::uint64_t group) const {
		const auto* found = resident(group);
		return found && found->state == GroupState::open ? found->bound : 0;
	}
	// A reader of a bounded group that does not hold it through its bound loses it: durably, with
	// its artifacts, as an open marks the ids recovery calls lost; the log forgets it. On its loop.
	void lose(std::uint64_t group) {
		if (!bound(group)) { throw std::logic_error("only a bounded group is lost by its reader"); }
		mark_lost({group});
		auto& turns = driver_of(group);
		turns.forget(group, std::numeric_limits<std::uint64_t>::max());
		turns.log().refuse(group);
		opened_[loop(group)].erase(group); founding_[host_detail::slot(group)].erase(group);
		closes_[loop(group)].erase(group);  // a lost group's staged close is withdrawn
	}
	// The group's view of the directory: its own names, and a scan that probes its serials. On the
	// group's loop, which owns the loop's range table (ranges_).
	std::shared_ptr<IO> group_io(std::uint64_t group) {
		if (!group) { throw std::invalid_argument("group 0 is reserved"); }
		auto& owned = owned_ranges(group);
		auto& ranges = owned.table;
		if (ranges.size() >= owned.sweep_at) {
			std::erase_if(ranges, [](const auto& item) { return item.second.expired(); });
			owned.sweep_at = std::max(2 * ranges.size(), host_detail::sweep_floor);
		}
		// A resident group's live views share one range; a closed or unborn group's view shares only
		// an unpublished one, so it never shows a closed incarnation's artifacts.
		const auto* found = resident(group);
		std::shared_ptr<host_detail::Range> range;
		for (auto [at, last] = ranges.equal_range(group); at != last;) {
			auto live = at->second.lock();
			if (!live) { at = ranges.erase(at); continue; }
			if (!range) {
				std::lock_guard hold(live->mutex);
				if (found || !live->incarnation) { range = live; }
			}
			++at;
		}
		if (!range) {
			range = std::make_shared<host_detail::Range>(); ranges.emplace(group, range);
			if (found) { publish(group, *found); }
		}
		return std::make_shared<PrefixIO>(io_, host_detail::group_prefix(group), [io = io_, group, range]() -> std::unique_ptr<DirectoryCursor> {
			std::uint64_t incarnation, serial, high;
			{ std::lock_guard hold(range->mutex); incarnation = range->incarnation; serial = range->mark; high = range->high; }
			return std::make_unique<host_detail::NameCursor>([io, group, incarnation, serial, high]() mutable -> std::optional<std::string> {
				for (; serial < high; ++serial) {
					if (io->entry_footprint(host_detail::artifact_name(group, incarnation, serial))) {
						return "artifact-" + host_detail::hex(incarnation, 16) + host_detail::hex(serial++, 16);
					}
				}
				return std::nullopt;
			});
		});
	}

	// A Store recovered the group: it is stored whatever its turn log still holds in memory.
	void attach(std::uint64_t group) { opened_[loop(group)].insert(group); }

	// A Store's hold on its group (journal.h), from its create or recover until its close or the
	// end of its Journal, whichever comes first: two live Stores never hold one id. Busy
	// (EWOULDBLOCK, as a held owner lock is) while another Store holds the group or while records
	// its last one staged are unsettled. EIO while a failed close leaves the group in doubt, until
	// the host reopens. On the group's loop; a hold ends on any thread.
	class Hold {
	public:
		Hold(const Hold&) = delete;
		Hold& operator=(const Hold&) = delete;
		~Hold() { host_.unhold(group_); }
	private:
		friend class Host;
		Hold(Host& host, std::uint64_t group) : host_(host), group_(group) {}
		Host& host_;
		std::uint64_t group_;
	};
	std::unique_ptr<Hold> hold(std::uint64_t group) {
		if (const auto* found = resident(group); found && found->in_doubt) {
			throw std::system_error(EIO, std::generic_category(), "the group's failed close may be on disk: it holds again once the host reopens");
		}
		const auto at = loop(group);
		settle(at);
		const bool staged = driver(at).staged(group);
		std::lock_guard lock(holds_mutex_);
		if (staged || holds_.contains(group)) {
			throw std::system_error(EWOULDBLOCK, std::generic_category(), "the group is held by a live Store or its last records are unsettled");
		}
		holds_.insert(group);
		closes_[at].erase(group);  // a staged close is withdrawn: the group continues open
		return std::unique_ptr<Hold>(new Hold(*this, group));
	}
	bool holding(std::uint64_t group) const { std::lock_guard lock(holds_mutex_); return holds_.contains(group); }
	// The group's hold ended and settle has not yet taken it: it leaves opened_ there.
	bool released(std::uint64_t group) const {
		std::lock_guard lock(holds_mutex_);
		const auto& ended = released_[loop(group)];
		return !holds_.contains(group) && std::find(ended.begin(), ended.end(), group) != ended.end();
	}
	// Releases the loop's groups whose holds ended and whose records are settled: each leaves
	// memory but not the log (TurnDriver::evict), so retention keeps every durable record and
	// the next recover reads them back. On the loop; hold() runs it first.
	void settle(std::uint32_t at) {
		std::vector<std::uint64_t> ended;
		{ std::lock_guard lock(holds_mutex_); ended.swap(released_[at]); }
		std::vector<std::uint64_t> unsettled;
		auto& turns = driver(at);
		for (auto group : ended) {
			if (holding(group)) { continue; }
			if (turns.staged(group)) { unsettled.push_back(group); continue; }
			turns.evict(group); opened_[at].erase(group); founding_[host_detail::slot(group)].erase(group);
		}
		if (!unsettled.empty()) {
			std::lock_guard lock(holds_mutex_);
			released_[at].insert(released_[at].end(), unsettled.begin(), unsettled.end());
		}
	}
	// The shared Journal's table transitions (journal.h). Create and reopen change the entry in
	// memory and mark its slot: the slot commits before the next turn of the group's loop
	// (TurnDriver::before_turn), so each is durable before the turn carrying the group's first
	// record (docs/design/idle-groups.md D5). Close and park are durable when they return.
	// A new incarnation of the group: a group the table does not hold, one whose first turn never
	// became durable, or a deleted one; the earlier incarnation's artifacts go first. Its first
	// serial block is reserved by its first artifact (next_artifact), durably, so no artifact is
	// named by an undurable block. It keeps a deleted incarnation's floor (base): its records
	// follow that incarnation's in the log, from TurnDriver::retired on. A founding's (Store::found)
	// slot commits flush the device until founded() (docs/mechanisms/group-lifetime.md, "Founding").
	void create_group(std::uint64_t group, bool founding = false) {
		// A failed turn's records may be durable past sequence(), so status() may read none.
		if (driver_of(group).failed()) { throw std::system_error(EIO, std::generic_category(), "the group's loop failed: it is created once the host reopens"); }
		if (status(group) != GroupStatus::none) { throw std::logic_error("the group exists, is closed, or is lost"); }
		load(group);
		auto& entry = shards_[host_detail::slot(group)][group];
		if (remove_artifacts(group, entry)) { io_->sync_directory(); }
		entry = GroupEntry{entry.incarnation + 1, GroupState::open, 0, 0, entry.base, {}, 0};
		dirty_[loop(group)].insert(group);
		opened_[loop(group)].insert(group);
		if (founding) { founding_[host_detail::slot(group)].insert(group); }
		publish(group, entry);  // its views name nothing until its first block
	}
	// The founding's first publication is durable: its slot's commits stop flushing the device.
	void founded(std::uint64_t group) { founding_[host_detail::slot(group)].erase(group); }
	// A closed or parked group opens again; its table record is staged again by its holder.
	void reopen_group(std::uint64_t group) {
		load(group);
		auto& entry = held(group, GroupState::closed);
		entry.state = GroupState::open;
		dirty_[loop(group)].insert(group);
		publish(group, entry);  // its views list its incarnation's artifacts, as the census counts them
	}
	// The table takes the group's last record, a checkpoint record that covers or supersedes every
	// batch; once that is durable the log forgets the group, so retention reclaims its records. As
	// TurnLog's checkpoint guard does, it refuses a sequence below the group's last acknowledged
	// record, in the log or the table, whose records the forget would drop. The forget fails the
	// group's durable() waiters with group_closed (TurnDriver::forget). A failed commit leaves the
	// group open in memory and in later commits of its slot, in doubt (GroupEntry::in_doubt).
	// Close::deferred stages the record instead, the entry still open, for commit_closes
	// (docs/mechanisms/clean-close.md has the staged window's rules).
	void close_group(std::uint64_t group, std::uint64_t sequence, std::string manifest, Close mode = Close::now) {
		const auto base = held(group, GroupState::open).base;
		auto& turns = driver_of(group);
		// A failed turn's records may be durable past sequence(): a close at it would drop them.
		if (turns.failed()) { throw std::system_error(EIO, std::generic_category(), "the group's loop failed: it closes once the host reopens"); }
		if (turns.staged(group)) { throw std::logic_error("the group has records staged or in flight"); }
		if (sequence < std::max(base, turns.sequence(group))) {
			throw std::logic_error("a close behind the group's last acknowledged record");
		}
		TurnRecord record{group, sequence, TurnRecordKind::Checkpoint, std::move(manifest)};
		if (mode == Close::deferred) { closes_[loop(group)].insert_or_assign(group, std::move(record)); return; }
		closes_[loop(group)].erase(group);  // a close made now supersedes a staged close
		std::vector<TurnRecord> closing{std::move(record)};
		close_into_table(closing);
	}
	// Closes every group whose close is still staged (close_group's Close::deferred) with one table
	// commit, then the log forgets them; returns how many. A staged group whose entry is no longer
	// open (a failed lose) or whose log moved since (a sealed record) is skipped. With no loop
	// running, on a thread that owns each staged group's loop (adopt_loop). A failed commit leaves
	// each taken group open, in doubt, as a failed close does; none stays staged.
	std::size_t commit_closes() {
		std::vector<TurnRecord> closing;
		for (std::uint32_t at = 0; at < closes_.size(); ++at) {
			auto& turns = driver(at);
			for (auto& [group, record] : closes_[at]) {
				const auto* found = resident(group);
				if (!found || found->state != GroupState::open || found->in_doubt) { continue; }
				if (turns.staged(group) || turns.sealed(group) || turns.sequence(group) > record.sequence) { continue; }
				closing.push_back(std::move(record));
			}
			closes_[at].clear();
		}
		if (!closing.empty()) { close_into_table(closing); }
		return closing.size();
	}
	// Whether the group's close is staged for commit_closes. On the group's loop.
	bool staged_close(std::uint64_t group) const { return closes_[loop(group)].contains(group); }
	// Deletes a closed or released group (open, no Store holding it) so its next create_group
	// starts it empty: the entry commits deleted with a floor past its records in the log, the log
	// forgets it, then its artifacts go. A power cut keeps all of it or none, in every flush mode:
	// it first flushes the device where a sync may stay in the drive's cache, and its commits are
	// ordered as every commit is; an open finishes a recorded delete. Refusals and crash steps: docs/mechanisms/host-delete.md. On the group's loop.
	void delete_group(std::uint64_t group) {
		const auto found = entry(group);
		auto& turns = driver_of(group);
		const bool released = found && found->state == GroupState::open && !turns.lost(group);
		if (!found || (found->state != GroupState::closed && !released)) { throw std::logic_error("only a closed or released group is deleted"); }
		// A failed turn's records may be durable past sequence(): only the next open reads them.
		if (found->in_doubt || turns.failed()) { throw std::system_error(EIO, std::generic_category(), "the group is in doubt or its loop failed: it is deleted once the host reopens"); }
		if (holding(group) || turns.staged(group)) { throw std::system_error(EWOULDBLOCK, std::generic_category(), "a Store holds the group or its records are unsettled"); }
		load(group);
		auto& shard = shards_[host_detail::slot(group)];
		auto deleted = shard.at(group);
		deleted.base = std::max({deleted.base, deleted.bound, turns.sequence(group)});  // past its last record in the log
		deleted.state = GroupState::deleted; deleted.manifest = {}; deleted.bound = 0;
		// First, so no cut of the delete keeps an earlier unflushed commit of its slot torn; where
		// every sync reaches the medium, that commit's own syncs made it durable.
		if (io_->syncs_need_device_flush()) { io_->flush_device(); }
		closes_[loop(group)].erase(group);  // the delete supersedes a staged close; a failed flush keeps it
		// The rename may be in the namespace: nothing holds the group until the host reopens.
		try { update(group, [&](GroupEntry& entry) { entry = deleted; }); }
		catch (...) { shard.at(group).in_doubt = true; throw; }
		turns.forget(group, deleted.base + 1); opened_[loop(group)].erase(group); founding_[host_detail::slot(group)].erase(group);
		if (deleted.mark == deleted.high) { return; }
		auto& entry = shard.emplace(group, std::move(deleted)).first->second;
		if (remove_artifacts(group, entry)) { io_->sync_directory(); }
		update(group, [](GroupEntry&) {});
	}
	// Parks the loop's idle groups (docs/design/idle-groups.md D2): every group no consumer has
	// open (no Store holds it, no sealer is registered), with nothing staged and one live record, a
	// checkpoint, closes into
	// the table as close_group does, with one commit for them all (each touched shard, one file
	// sync, one directory sync). On the loop's thread; mid-turn it skips the turn's groups (D10).
	// Returns how many parked; a failed commit leaves each of them in doubt, as a failed close does.
	std::size_t park(std::uint32_t at) {
		settle(at);
		auto& turns = driver(at);
		if (turns.failed()) { return 0; }  // as close_group: a failed turn's records may be past the parked one
		std::vector<TurnRecord> parking;
		for (auto group : turns.log().idle()) {
			if (holding(group) || turns.staged(group) || turns.sealed(group) || closes_[at].contains(group)) { continue; }
			const auto* found = resident(group);
			if (!found || found->state != GroupState::open || found->in_doubt) { continue; }
			auto records = turns.log().peek(group);
			parking.push_back(std::move(records.front()));
		}
		if (!parking.empty()) { close_into_table(parking); }
		return parking.size();
	}
	// Commits the loop's groups that a create or reopen changed: the hook every driver runs before
	// a turn with records.
	void commit_transitions(std::uint32_t at) {
		if (dirty_.empty() || dirty_[at].empty()) { return; }
		commit(std::set<std::uint64_t>(dirty_[at]));
	}
	// The group's next artifact identity; a used-up block reserves the next one in the table.
	Identity next_artifact(std::uint64_t group) {
		auto& entry = held(group, GroupState::open);
		if (entry.next == entry.high) {
			update(group, [&](GroupEntry& reserved) { settle_mark(group, reserved); reserved.high += host_detail::serial_block; });
		}
		return host_detail::artifact_identity(entry.incarnation, entry.next++);
	}

private:
	const GroupEntry* resident(std::uint64_t group) const {
		const auto& shard = shards_[host_detail::slot(group)];
		auto found = shard.find(group); return found == shard.end() ? nullptr : &found->second;
	}
	// The shard the group's entry falls in: the stored node on its path, or its slot's root before
	// the slot's first commit. A slot's nodes are prefix-free and in path order.
	host_detail::Shard shard_of(std::uint64_t group) const {
		const auto slot = host_detail::slot(group);
		const auto& nodes = nodes_[slot];
		const auto path = host_detail::mix(group) >> 20 & 0xffffffffu;
		auto at = std::upper_bound(nodes.begin(), nodes.end(), path, [](std::uint64_t p, std::uint64_t node) { return p < host_detail::first_path(node); });
		if (at != nodes.begin() && host_detail::holds(*std::prev(at), group)) { return {slot, *std::prev(at)}; }
		return {slot, 1};
	}
	bool stored(host_detail::Shard shard) const { return std::binary_search(nodes_[shard.first].begin(), nodes_[shard.first].end(), shard.second, host_detail::path_order); }
	bool damaged(host_detail::Shard shard) const { const auto& nodes = damaged_[shard.first]; return std::find(nodes.begin(), nodes.end(), shard.second) != nodes.end(); }
	// The shard's file as stored, or nothing before its first commit.
	host_detail::Entries stored_shard(host_detail::Shard shard) const {
		if (!stored(shard)) { return {}; }
		return host_detail::decode_shard(host_detail::read_file(*io_, host_detail::shard_name(shard), std::uint64_t{1} << 32), identity_, shard);
	}
	// A group of a damaged shard is lost: what the shard held of it is unknown.
	std::optional<GroupEntry> stored(std::uint64_t group) const {
		const auto shard = shard_of(group);
		if (damaged(shard)) { return GroupEntry{0, GroupState::lost, 0, 0, 0, {}, 0}; }
		auto entries = stored_shard(shard);
		auto found = entries.find(group);
		if (found == entries.end()) { return std::nullopt; }
		return std::move(found->second);
	}
	// retired() for the loops' drivers: a group the table closed retires through its close's
	// sequence + 1 (TurnDriver::forget keeps any floor past it), and so does the incarnation
	// reopened after it, until its own close. An unreadable or damaged shard retires every sequence.
	std::uint64_t retired_floor(std::uint64_t group) const noexcept {
		try {
			if (const auto* found = resident(group)) { return found->base ? found->base + 1 : 0; }
			if (damaged(shard_of(group))) { return std::numeric_limits<std::uint64_t>::max(); }
			const auto closed = stored(group);
			return closed && closed->base ? closed->base + 1 : 0;
		} catch (...) { return std::numeric_limits<std::uint64_t>::max(); }
	}
	void unhold(std::uint64_t group) noexcept {
		std::lock_guard lock(holds_mutex_);
		holds_.erase(group);
		try { released_[loop(group)].push_back(group); } catch (...) {}  // unsettled: its records stay indexed
	}
	// Brings the group's entry into memory when only its shard file holds it (closed or deleted).
	void load(std::uint64_t group) {
		if (resident(group)) { return; }
		if (auto filed = stored(group)) { shards_[host_detail::slot(group)].emplace(group, std::move(*filed)); }
	}
	GroupEntry& held(std::uint64_t group, GroupState state) {
		auto& shard = shards_[host_detail::slot(group)];
		auto found = shard.find(group);
		if (found == shard.end() || found->second.state != state || found->second.in_doubt) { throw std::logic_error("the group is not in the table state this needs"); }
		return found->second;
	}
	// Serials below the first one that still names a file are gone for good: serials are never
	// reused, and none is being created (a group prepares one artifact at a time).
	void settle_mark(std::uint64_t group, GroupEntry& entry) {
		while (entry.mark < entry.next && !io_->entry_footprint(host_detail::artifact_name(group, entry.incarnation, entry.mark))) { ++entry.mark; }
	}
	// Each record, a group's last and a checkpoint record covering every batch, becomes its table entry's
	// base; the slots commit once, then the log forgets each group, and the closed entries and
	// opened_ leave memory. Every closed entry is built before any entry changes, so a failure
	// anywhere leaves each entry open, in doubt.
	void close_into_table(std::vector<TurnRecord>& records) {
		std::set<std::uint64_t> groups; std::set<std::uint32_t> slots;
		std::vector<GroupEntry*> entries; std::vector<GroupEntry> closed; bool swapped = false;
		try {
			entries.reserve(records.size()); closed.reserve(records.size());
			for (auto& record : records) {
				entries.push_back(&shards_[host_detail::slot(record.group)].at(record.group));
				auto& entry = closed.emplace_back(*entries.back());
				settle_mark(record.group, entry); entry.state = GroupState::closed; entry.base = record.sequence; entry.manifest = std::move(record.payload);
				entry.bound = 0;  // the closing record covers every batch, so the base supersedes it
				groups.insert(record.group); slots.insert(host_detail::slot(record.group));
			}
			for (std::size_t i = 0; i < entries.size(); ++i) { std::swap(*entries[i], closed[i]); }  // noexcept: from here only the commit throws
			swapped = true;
			commit(groups);
		} catch (...) {
			if (swapped) { for (std::size_t i = 0; i < entries.size(); ++i) { std::swap(*entries[i], closed[i]); } }
			for (const auto& record : records) {
				auto& shard = shards_[host_detail::slot(record.group)];
				if (auto found = shard.find(record.group); found != shard.end()) { found->second.in_doubt = true; }
			}
			throw;
		}
		for (const auto& record : records) { driver_of(record.group).forget(record.group, record.sequence + 1); opened_[loop(record.group)].erase(record.group); founding_[host_detail::slot(record.group)].erase(record.group); }
		for (auto slot : slots) { std::erase_if(shards_[slot], [](const auto& item) { return host_detail::filed(item.second); }); }
	}
	bool remove_artifacts(std::uint64_t group, GroupEntry& entry) {
		bool removed = false;
		for (auto serial = entry.mark; serial < entry.high; ++serial) {
			const auto name = host_detail::artifact_name(group, entry.incarnation, serial);
			if (io_->entry_footprint(name)) { io_->remove(name); removed = true; }
		}
		entry.mark = entry.high;
		return removed;
	}
	// Changes the group's entry and commits its shard. A failed write restores the entry, so the
	// table in memory never runs ahead of the disk and nothing acts on an undurable change. A
	// restored closed entry stays in memory, since the file may hold it open, until a commit of its
	// slot writes it; a committed slot keeps no closed entry in memory.
	template <class Change> void update(std::uint64_t group, Change&& change) {
		auto& shard = shards_[host_detail::slot(group)];
		std::optional<GroupEntry> before;
		if (auto found = shard.find(group); found != shard.end()) { before = found->second; }
		auto& entry = shard[group];
		try { change(entry); commit({group}); }
		catch (...) {
			if (before) { entry = std::move(*before); } else { shard.erase(group); }
			throw;
		}
		std::erase_if(shard, [](const auto& item) { return host_detail::filed(item.second); });
	}
	// Replaces the shards the groups' entries fall in: writes each `.pending`, orders them all with
	// one ordering point, renames them, orders the directory (where a sync may stay in the drive's
	// cache), then syncs it, so the commit is durable when it returns
	// (IO::order_files_and_directory promises order, not durability); the groups'
	// views see their ranges. The ordering points keep every rename behind its bytes and every later
	// removal (the caller's, a split node's, the log's) behind the renames, in every flush mode
	// (docs/mechanisms/record-order.md). When a slot holds a founding, the device is also flushed
	// before the renames and after the directory's ordering point, so the entry is durable before
	// any artifact it reserves is named. A shard holds the open and lost entries in memory under its
	// node and the closed ones only its file holds; one past leaf_bytes splits, and the split node's
	// file goes once its children are durable. A damaged shard is never rewritten. A committed group
	// is no longer dirty.
	void commit(const std::set<std::uint64_t>& groups) {
		std::set<host_detail::Shard> shards; std::set<std::uint32_t> slots;
		for (auto group : groups) { shards.insert(shard_of(group)); slots.insert(host_detail::slot(group)); }
		bool founding = false;
		for (auto slot : slots) { founding = founding || !founding_[slot].empty(); }
		remove_orphans(slots);
		struct Write { host_detail::Shard shard; std::string bytes; };
		std::vector<Write> writes; std::vector<host_detail::Shard> split;
		for (auto shard : shards) {
			if (damaged(shard)) { throw Corruption("damaged group table shard: its groups are lost"); }
			auto entries = stored_shard(shard);
			const auto& resident = shards_[shard.first];
			std::erase_if(entries, [&](const auto& item) { return !host_detail::filed(item.second) || resident.contains(item.first); });
			for (const auto& [id, entry] : resident) { if (host_detail::holds(shard.second, id)) { entries.insert_or_assign(id, entry); } }
			std::vector<std::pair<std::uint64_t, host_detail::Entries>> parts;
			// A slot's first file is its root, whole: only a stored node splits (host_detail::resolve).
			if (stored(shard)) { host_detail::partition(shard.second, std::move(entries), parts); }
			else { parts.emplace_back(shard.second, std::move(entries)); }
			if (parts.size() > 1) { split.push_back(shard); }
			for (const auto& [node, part] : parts) { writes.push_back({{shard.first, node}, host_detail::encode_shard(identity_, part)}); }
		}
		std::vector<std::unique_ptr<File>> files; files.reserve(writes.size());
		for (const auto& write : writes) {
			const auto pending = host_detail::shard_name(write.shard) + ".pending";
			io_->remove(pending);
			files.push_back(io_->create_exclusive(pending));
			detail::write_all(*files.back(), 0, write.bytes);
		}
		std::vector<File*> syncing; syncing.reserve(files.size());
		for (auto& file : files) { syncing.push_back(file.get()); }
		io_->order_files_and_directory(syncing);
		files.clear();
		if (founding) { io_->flush_device(); }
		// A split's children renamed before a failure are orphans: the next commit removes them
		// before it renames, so the split node's later versions are never shadowed.
		for (const auto& write : writes) {
			if (!stored(write.shard)) { orphans_[write.shard.first].push_back(write.shard.second); }
			io_->replace(host_detail::shard_name(write.shard) + ".pending", host_detail::shard_name(write.shard));
		}
		// Where a sync reaches the medium the directory sync orders as it persists: no second call.
		if (io_->syncs_need_device_flush()) { io_->order_files_and_directory({}); }
		io_->sync_directory();
		if (founding) { io_->flush_device(); }
		for (auto slot : slots) { std::vector<std::uint64_t>().swap(orphans_[slot]); }  // a slot keeps no capacity once its orphans are gone
		for (auto shard : split) {
			auto& nodes = nodes_[shard.first];
			if (auto at = std::lower_bound(nodes.begin(), nodes.end(), shard.second, host_detail::path_order); at != nodes.end() && *at == shard.second) {
				nodes.erase(at);
				// Durable with a later directory sync; until then open() drops it, its children covering it.
				try { io_->remove(host_detail::shard_name(shard)); } catch (...) {}
			}
		}
		for (const auto& write : writes) {
			auto& nodes = nodes_[write.shard.first];
			auto at = std::lower_bound(nodes.begin(), nodes.end(), write.shard.second, host_detail::path_order);
			if (at == nodes.end() || *at != write.shard.second) { nodes.insert(at, write.shard.second); }
		}
		auto committed = [&](std::uint64_t group) {
			const auto slot = host_detail::slot(group);
			for (auto at = shards.lower_bound({slot, 0}); at != shards.end() && at->first == slot; ++at) { if (host_detail::holds(at->second, group)) { return true; } }
			return false;
		};
		for (auto slot : slots) {
			if (!dirty_.empty()) { std::erase_if(dirty_[host_detail::loop(slot, loops_)], committed); }
			for (const auto& [id, entry] : shards_[slot]) { publish(id, entry); }
		}
	}
	// Files a failed commit renamed that no node holds: gone, durably, before any later rename in
	// their slots, so no node's later version is shadowed by them (host_detail::resolve).
	void remove_orphans(const std::set<std::uint32_t>& slots) {
		bool removed = false;
		for (auto slot : slots) {
			for (auto node : orphans_[slot]) { if (!stored({slot, node})) { io_->remove(host_detail::shard_name({slot, node})); removed = true; } }
		}
		if (removed) { io_->sync_directory(); }
		for (auto slot : slots) { std::vector<std::uint64_t>().swap(orphans_[slot]); }  // a slot keeps no capacity once its orphans are gone
	}
	void publish(std::uint64_t group, const GroupEntry& entry) {
		if (ranges_.empty()) { return; }  // the open's commits: no view exists yet
		for (auto [at, last] = owned_ranges(group).table.equal_range(group); at != last; ++at) {
			if (auto range = at->second.lock()) {
				std::lock_guard hold(range->mutex);
				range->incarnation = entry.incarnation; range->high = entry.high;
				range->mark = entry.state == GroupState::deleted ? entry.high : entry.mark;  // a deleted group's views list nothing
			}
		}
	}
	// The group's loop's range table. Debug builds check that the calling thread is the loop's: the
	// first that touched the table once the host opened, or the last that adopted it (adopt_loop).
	host_detail::Ranges& owned_ranges(std::uint64_t group) {
		auto& ranges = ranges_[loop(group)];
#ifndef NDEBUG
		if (ranges.owner == std::thread::id{}) { ranges.owner = std::this_thread::get_id(); }
		assert(ranges.owner == std::this_thread::get_id() && "group_io and the table commits run on the group's loop; adopt_loop hands it over");
#endif
		return ranges;
	}
	std::shared_ptr<IO> loop_io(std::uint64_t generation, std::uint32_t loop) {
		auto names = logs_[{generation, loop}];
		return std::make_shared<PrefixIO>(io_, host_detail::log_prefix(generation, loop), [names = std::move(names)]() -> std::unique_ptr<DirectoryCursor> {
			return std::make_unique<host_detail::NameCursor>([names, at = std::size_t{0}]() mutable -> std::optional<std::string> {
				if (at == names.size()) { return std::nullopt; }
				return names[at++];
			});
		});
	}
	// What the table tells each of L loops before it recovers.
	std::vector<TurnLogGroups> known(std::uint32_t loops) const {
		std::vector<TurnLogGroups> groups(loops);
		for (std::uint32_t slot = 0; slot < host_detail::slots; ++slot) {
			auto& loop = groups[host_detail::loop(slot, loops)];
			for (const auto& [id, entry] : shards_[slot]) {
				if (entry.state == GroupState::lost) { loop.lost.insert(id); continue; }
				if (entry.base) { loop.base[id] = entry.base; }
				if (entry.state == GroupState::open) { loop.open.push_back(id); }
				if (entry.bound) { loop.bound[id] = entry.bound; }
			}
		}
		return groups;
	}
	// The directory's names, read once per open: layout, table and log names. Artifacts are
	// never listed; a group's are probed by name.
	struct Names { bool layout = false; std::set<std::string> pending; std::map<std::uint32_t, std::vector<std::uint64_t>> shards; };
	Names scan() {
		Names names; logs_.clear();
		auto cursor = io_->scan_directory();
		while (auto name = cursor->next()) {
			if (*name == host_detail::layout_name) { names.layout = true; }
			else if (*name == "layout.pending" || (name->ends_with(".pending") && host_detail::shard_of(name->substr(0, name->size() - 8)))) { names.pending.insert(*name); }
			else if (auto shard = host_detail::shard_of(*name)) { names.shards[shard->first].push_back(shard->second); }
			else if (auto log = host_detail::log_name(*name)) { logs_[{log->generation, log->loop}].push_back(log->inner); }
		}
		return names;
	}
	void open() {
		// A killed process's renames may still be only in the drive's cache: ordered here, ahead of
		// every removal this open makes on what it reads (docs/mechanisms/record-order.md, T13).
		io_->order_files_and_directory({});
		auto names = scan();
		// Everything stored is judged before the open changes a name: the layout, every shard and
		// every log of the stored generation. A version this build does not read is refused with
		// the directory as it found it (compatibility.md); leftovers go after.
		std::uint32_t stored = options_.loops;
		if (names.layout) { std::tie(stored, generation_) = host_detail::decode_layout(host_detail::read_file(*io_, host_detail::layout_name, host_detail::judged_bytes), identity_); }
		auto table = read_table(names);
		if (!names.layout && (!names.shards.empty() || !logs_.empty())) { throw Corruption("host directory without its layout"); }
		if (!names.layout) { generation_ = 1; }  // its layout is written once the leftovers are gone
		adopt_table(table);
		loops_ = stored;
		auto groups = known(loops_);
		if (stored != options_.loops) {
			// A re-partition reads every old log, and so judges it, before it writes a target log.
			for (std::uint32_t loop = 0; loop < loops_; ++loop) { TurnLog::read(*loop_io(generation_, loop), identity_, options_.turns, groups[loop]); }
		} else {
			// Every loop's log recovers, and so is judged, before any loop writes; each driver's
			// recovery then stores its verdict before the driver writes its open record.
			for (auto& loop : groups) { loop.settle = [this](const TurnRecovery& recovered) { settle_damage(recovered); }; }
			start_drivers(groups);
		}
		remove_leftovers(names, table);
		if (!names.layout) { host_detail::replace_file(*io_, std::string(host_detail::layout_name), host_detail::encode_layout(identity_, stored, generation_)); }
		if (stored != options_.loops) {
			repartition();
			groups = known(loops_);
			for (auto& loop : groups) { loop.settle = [this](const TurnRecovery& recovered) { settle_damage(recovered); }; }
			start_drivers(groups);
		}
		opened_.resize(loops_); released_.resize(loops_); dirty_.resize(loops_); closes_.resize(loops_);
		for (std::uint32_t loop = 0; loop < loops_; ++loop) { drivers_[loop]->start(groups[loop]); }
		started_ = true;
		// A bounded group's table entry stores its bound before anything serves, so the bound
		// outlives the damage; the log then keeps its records after the bound, and it is not lost.
		std::set<std::uint64_t> lost; std::map<std::uint64_t, std::uint64_t> bounded;
		for (const auto& turns : drivers_) {
			lost.insert(turns->recovered().lost.begin(), turns->recovered().lost.end());
			for (const auto& [id, found] : turns->recovered().bounded) { bounded[id] = found.bound; }
		}
		for (auto id : mark_bounds(bounded)) { driver_of(id).keep(id); lost.erase(id); }
		mark_lost(lost);
		// The log's groups of a damaged shard are lost with it: their incarnation and serials, which
		// name their artifacts, are unknown.
		for (auto& turns : drivers_) {
			std::vector<std::uint64_t> orphaned;
			for (const auto& [id, _] : turns->recovered().groups) { if (damaged(shard_of(id))) { orphaned.push_back(id); } }
			for (auto id : orphaned) { turns->forget(id, std::numeric_limits<std::uint64_t>::max()); }
		}
		for (auto& shard : shards_) { std::erase_if(shard, [](const auto& item) { return host_detail::filed(item.second); }); }
		ranges_.resize(loops_);  // last: the open's commits publish to no table
	}
	// Each slot's stored shards, sorted into those that stand and an interrupted commit's leftovers
	// (host_detail::resolve), read without changing a name: every shard, a leftover included, is
	// judged first. A damaged or missing shard fails only its own groups, which are lost.
	struct Slot { std::vector<std::uint64_t> kept, stale, missing, damaged; std::map<std::uint64_t, GroupEntry> entries; };
	std::map<std::uint32_t, Slot> read_table(Names& names) {
		std::map<std::uint32_t, Slot> table;
		for (auto& [slot, found] : names.shards) {
			std::sort(found.begin(), found.end(), host_detail::path_order);
			auto& read = table[slot];
			host_detail::resolve(found, 1, read.kept, read.stale, read.missing);
			read.damaged = read.missing;
			for (auto node : read.stale) {
				try { host_detail::judge_sealed(host_detail::table_format, host_detail::read_file(*io_, host_detail::shard_name({slot, node}), std::uint64_t{1} << 32)); }
				catch (const Corruption&) {}  // a leftover, removed whatever its bytes
			}
			for (auto node : read.kept) {
				if (std::find(read.missing.begin(), read.missing.end(), node) != read.missing.end()) { continue; }
				try {
					auto entries = host_detail::decode_shard(host_detail::read_file(*io_, host_detail::shard_name({slot, node}), std::uint64_t{1} << 32), identity_, {slot, node});
					read.entries.merge(entries);
				} catch (const Corruption&) { read.damaged.push_back(node); }
			}
		}
		return table;
	}
	// Keeps what read_table found standing; its leftovers stay until remove_leftovers.
	void adopt_table(std::map<std::uint32_t, Slot>& table) {
		for (auto& [slot, read] : table) {
			damaged_[slot] = std::move(read.damaged);
			shards_[slot].merge(read.entries);
			nodes_[slot] = std::move(read.kept);
		}
	}
	// Each loop's driver of the current generation, recovered without writing (TurnLog::deferred).
	void start_drivers(std::vector<TurnLogGroups>& groups) {
		for (std::uint32_t loop = 0; loop < loops_; ++loop) {
			auto view = loop_io(generation_, loop);
			loop_views_.push_back(view);
			drivers_.push_back(std::make_unique<TurnDriver>(*view, identity_, options_.turns, groups[loop], TurnLog::deferred));
			drivers_.back()->retire_with([this](std::uint64_t group) { return retired_floor(group); });
			drivers_.back()->before_turn([this, loop] { commit_transitions(loop); });
		}
	}
	// Removes what an interrupted commit or re-partition left, once everything stored is judged:
	// pending files, stale shards, and logs of another generation (an unfinished re-partition's, or
	// the old generation's that its commit had not yet removed).
	void remove_leftovers(const Names& names, const std::map<std::uint32_t, Slot>& table) {
		bool removed = false;
		for (const auto& name : names.pending) { io_->remove(name); removed = true; }
		for (const auto& [slot, read] : table) {
			for (auto node : read.stale) { io_->remove(host_detail::shard_name({slot, node})); removed = true; }
		}
		for (auto it = logs_.begin(); it != logs_.end();) {
			if (it->first.first == generation_) { ++it; continue; }
			for (const auto& inner : it->second) { io_->remove(host_detail::log_prefix(it->first.first, it->first.second) + inner); }
			removed = true; it = logs_.erase(it);
		}
		if (removed) { io_->sync_directory(); }
	}
	// A log's verdict, durable before its driver writes the open record (TurnLogGroups::settle):
	// the new epoch makes the damaged one an earlier epoch, past whose kept turn a lost write no
	// longer shows (rule 5). The table stores each bounded group's bound and marks the lost ids;
	// the open's pass once every driver runs finds them stored.
	void settle_damage(const TurnRecovery& recovered) {
		std::set<std::uint64_t> lost = recovered.lost; std::map<std::uint64_t, std::uint64_t> bounded;
		for (const auto& [id, found] : recovered.bounded) { bounded[id] = found.bound; }
		for (auto id : mark_bounds(bounded)) { lost.erase(id); }
		mark_lost(lost);
	}
	// Stores each bounded group's bound in its open entry, durably, and clears the bound of an
	// open group whose log kept a checkpoint after it (which supersedes what the damage held).
	// Returns the bounded ids stored; any other (no open entry, or a damaged shard) stays lost.
	std::set<std::uint64_t> mark_bounds(const std::map<std::uint64_t, std::uint64_t>& bounded) {
		std::set<std::uint64_t> stored, changed;
		for (const auto& [id, at] : bounded) {
			if (damaged(shard_of(id))) { continue; }
			auto& shard = shards_[host_detail::slot(id)];
			auto found = shard.find(id);
			if (found == shard.end() || found->second.state != GroupState::open) { continue; }
			if (found->second.bound != at) { found->second.bound = at; changed.insert(id); }
			stored.insert(id);
		}
		for (std::uint32_t slot = 0; slot < host_detail::slots && started_; ++slot) {  // every driver runs
			for (auto& [id, entry] : shards_[slot]) {
				if (!entry.bound || bounded.contains(id) || entry.state != GroupState::open) { continue; }
				const auto& records = driver_of(id).records(id);
				if (!records.empty() && records.front().kind == TurnRecordKind::Checkpoint && records.front().sequence > entry.bound) { entry.bound = 0; changed.insert(id); }
			}
		}
		if (!changed.empty()) { commit(changed); }
		return stored;
	}
	// Every open marks the ids recovery calls lost, durably, before it serves; then their
	// artifacts go, and the entries keep the ids refused for good. A recorded delete's artifacts
	// go with them (delete_group).
	void mark_lost(const std::set<std::uint64_t>& ids) {
		std::set<std::uint64_t> changed;
		for (auto id : ids) {
			if (damaged(shard_of(id))) { continue; }  // lost with its shard, which is never rewritten
			auto& entry = shards_[host_detail::slot(id)][id];
			if (entry.state != GroupState::lost) { entry.state = GroupState::lost; entry.bound = 0; changed.insert(id); }
		}
		if (!changed.empty()) { commit(changed); }
		changed.clear(); bool removed = false;
		for (std::uint32_t slot = 0; slot < host_detail::slots; ++slot) {
			for (auto& [id, entry] : shards_[slot]) {
				if ((entry.state == GroupState::lost || entry.state == GroupState::deleted) && entry.mark < entry.high) {
					removed |= remove_artifacts(id, entry); changed.insert(id);
				}
			}
		}
		if (removed) { io_->sync_directory(); }
		if (!changed.empty()) { commit(changed); }
	}
	// L changed: (1) stream each log of the stored generation in turn into the next generation's
	// L_new logs: its groups' records join their new loop's turn, written and synced once it holds
	// a quarter segment, so memory holds one old log's live records and L_new turns; (2) mark the
	// ids recovery calls lost, durably; (3) commit by replacing the layout, then remove the old
	// logs. Before (3) the old generation is authoritative and the next open starts again. A group
	// lives in one old log and reads back in sequence order, so none is lost or reordered.
	void repartition() {
		std::set<std::uint64_t> lost;
		auto groups = known(loops_);  // open() has read, and so judged, every old log
		const auto next = generation_ + 1;
		// A turn never crosses a segment: a quarter of one, counting each record's framing.
		const auto budget = options_.turns.segment_bytes / 4;
		struct Target { std::shared_ptr<PrefixIO> view; std::unique_ptr<TurnLog> log; std::vector<TurnRecord> turn; std::uint64_t bytes = 0; };
		std::vector<Target> targets(options_.loops);
		for (std::uint32_t loop = 0; loop < options_.loops; ++loop) {
			targets[loop].view = std::make_shared<PrefixIO>(io_, host_detail::log_prefix(next, loop), [] {
				return std::make_unique<host_detail::NameCursor>([] { return std::optional<std::string>(); });
			});
			TurnRecovery fresh; targets[loop].log = std::make_unique<TurnLog>(*targets[loop].view, identity_, fresh, options_.turns);
		}
		auto flush = [](Target& target) { if (!target.turn.empty()) { target.log->append(target.turn); target.turn.clear(); target.bytes = 0; } };
		for (std::uint32_t loop = 0; loop < loops_; ++loop) {
			auto view = loop_io(generation_, loop);
			auto recovered = TurnLog::read(*view, identity_, options_.turns, groups[loop]);
			lost.insert(recovered.lost.begin(), recovered.lost.end());
			auto carry = [&](std::uint64_t id, std::vector<TurnRecord>& kept) {
				auto& target = targets[host_detail::loop(host_detail::slot(id), options_.loops)];
				for (auto& record : kept) {
					const auto size = record.payload.size() + 64;
					if (!target.turn.empty() && target.bytes + size > budget) { flush(target); }
					target.bytes += size; target.turn.push_back(std::move(record));
				}
			};
			for (auto& [id, kept] : recovered.groups) {
				// A group the table bounds, with no checkpoint since, continues in the new log after its bound.
				if (auto found = groups[loop].bound.find(id); found != groups[loop].bound.end() && kept.front().kind != TurnRecordKind::Checkpoint) { targets[host_detail::loop(host_detail::slot(id), options_.loops)].log->keep(id, found->second); }
				carry(id, kept);
			}
			// A bounded group's records after its bound, which its stored bound lets the new log start.
			for (auto& [id, found] : recovered.bounded) {
				if (mark_bounds({{id, found.bound}}).empty()) { continue; }
				lost.erase(id);
				targets[host_detail::loop(host_detail::slot(id), options_.loops)].log->keep(id, found.bound);
				carry(id, found.records);
			}
		}
		for (auto& target : targets) { flush(target); }
		targets.clear();
		mark_lost(lost);
		host_detail::replace_file(*io_, std::string(host_detail::layout_name), host_detail::encode_layout(identity_, options_.loops, next));
		const auto old = generation_;
		generation_ = next; loops_ = options_.loops;
		scan();
		for (auto it = logs_.begin(); it != logs_.end();) {
			if (it->first.first != old) { ++it; continue; }
			for (const auto& inner : it->second) { io_->remove(host_detail::log_prefix(old, it->first.second) + inner); }
			it = logs_.erase(it);
		}
		io_->sync_directory();
	}

	std::shared_ptr<IO> io_;
	Identity identity_;
	HostOptions options_;
	std::unique_ptr<OwnerLock> lock_;  // released after the drivers' files close
	std::uint32_t loops_ = 0;
	std::uint64_t generation_ = 0;
	std::vector<std::map<std::uint64_t, GroupEntry>> shards_ = std::vector<std::map<std::uint64_t, GroupEntry>>(host_detail::slots);  // open and lost entries, and closed ones a failed commit restored
	// Per slot, each touched only by its loop: its stored shards' nodes, prefix-free and in path
	// order; the damaged ones among them, whose groups are lost; a failed commit's orphans; and the
	// foundings whose first publication is not yet durable, whose slot's commits flush the device.
	std::vector<std::vector<std::uint64_t>> nodes_ = std::vector<std::vector<std::uint64_t>>(host_detail::slots);
	std::vector<std::vector<std::uint64_t>> damaged_ = std::vector<std::vector<std::uint64_t>>(host_detail::slots);
	std::vector<std::vector<std::uint64_t>> orphans_ = std::vector<std::vector<std::uint64_t>>(host_detail::slots);
	std::vector<std::set<std::uint64_t>> founding_ = std::vector<std::set<std::uint64_t>>(host_detail::slots);
	std::map<std::pair<std::uint64_t, std::uint32_t>, std::vector<std::string>> logs_;
	std::vector<std::shared_ptr<IO>> loop_views_;
	std::vector<std::set<std::uint64_t>> opened_;  // per loop: groups a consumer created or recovered, until released or closed
	mutable std::mutex holds_mutex_;
	std::set<std::uint64_t> holds_;  // groups a live Store holds
	std::vector<std::vector<std::uint64_t>> released_;  // per loop: groups whose holds ended, for settle()
	std::vector<std::set<std::uint64_t>> dirty_;  // per loop: groups a create or reopen changed, committed before its next turn
	std::vector<std::map<std::uint64_t, TurnRecord>> closes_;  // per loop: staged closes' records, for commit_closes
	// Per loop: its groups' views' ranges. Loop l's table belongs to loop l's thread, the one that
	// runs group_io and the table commits (publish) of l's groups, so no lock guards it; one shared
	// table would race across loops. adopt_loop moves it to another thread. docs/mechanisms/host-ranges.md
	// has the rule.
	std::vector<host_detail::Ranges> ranges_;
	std::vector<std::unique_ptr<TurnDriver>> drivers_;
	bool started_ = false;  // every driver has written its open record
};

}  // namespace kronuz::journal
