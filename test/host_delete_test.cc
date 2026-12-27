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

// Host::delete_group (docs/mechanisms/host-delete.md): a deleted group, closed or released,
// reopens empty and accepts writes while its neighbors keep every acknowledged record; its old
// records never come back, across reopens, later commits of its slot and a re-partition; a power
// cut at every step of the delete, and of the open that finishes one, keeps the whole group or
// none of it, in full flush mode and in plain; a held group, one with records staged or in flight, one neither closed nor released,
// one in doubt after a failed commit, or one on a failed driver is refused, changing nothing; and the group's own loop thread deletes it right after
// closing or releasing it, with no handoff. `host_delete_test [case]`.
#undef NDEBUG  // the range table's owner check (docs/mechanisms/host-ranges.md) runs in every build
#include "faultlab/faultfs.h"
#include "journal/store.h"
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <functional>
#include <iostream>
#include <map>
#include <optional>
#include <set>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace j = kronuz::journal;
namespace fl = kronuz::faultlab;
namespace hd = kronuz::journal::host_detail;

namespace {
std::atomic<int> checks{0}, failures{0};  // loop_thread checks from two threads
void check(bool value, const std::string& what) {
	++checks;
	if (!value) { ++failures; std::cerr << "FAIL: " << what << '\n'; }
}
const j::Identity host_identity{'D', 'E', 'L', 'E', 'T', 'E'};
const j::TurnLogOptions turn_options{16 * 1024, 1024, 1, 4, 4096};
const j::AdmissionLimits limits{{64u << 20, 4096}, {1u << 20, 8}, {8u << 20, 8}, 64, 3};
const fl::crash_policy sector_cut{.size = fl::size_pick::sector};
j::Identity identity(std::uint64_t group) { j::Identity id{'G'}; for (unsigned i = 0; i < 8; ++i) { id[1 + i] = static_cast<char>(group >> (8 * i)); } return id; }

std::shared_ptr<j::IO> host_io(fl::filesystem& disk) {
	const auto names = disk.list();
	if (std::find(names.begin(), names.end(), "host") == names.end()) { disk.make_directory("host"); }
	return std::make_shared<fl::io>(disk, "host");
}
std::string read(j::ArtifactReader& reader) {
	std::string bytes(static_cast<std::size_t>(reader.descriptor().length), '\0');
	for (std::size_t at = 0; at < bytes.size();) { at += reader.read_at(at, std::span<char>(bytes.data() + at, bytes.size() - at)); }
	return bytes;
}
// A group's state as recovery gives it: its checkpoint's bundle and the batches after it.
struct State {
	std::string bundle; std::vector<std::string> batches;
	bool operator==(const State&) const = default;
};
std::string show(const State& state) {
	std::string text = "{" + state.bundle + ":";
	for (const auto& batch : state.batches) { text += " " + batch; }
	return text + "}";
}

// One group's Store and its loop's driver, on whichever thread runs that loop.
struct Group {
	j::Host& host;
	std::uint64_t id;
	std::unique_ptr<j::Store> store;
	State recovered;
	j::TurnDriver& turns() { return host.driver_of(id); }
	void commit() { while (!turns().idle()) { turns().commit(); } }
	// Creates the group when the host holds none of it, else recovers it.
	j::Store& open() {
		if (store) { return *store; }
		store = std::make_unique<j::Store>(host, id, limits);
		if (host.status(id) == j::GroupStatus::none) { store->create(identity(id)); }
		else {
			recovered = {};
			store->recover([&](std::uint64_t, std::string_view bytes) { recovered.batches.emplace_back(bytes); },
				[&](const j::Frontier&, j::ArtifactReader& bundle, std::span<j::ArtifactReader>) { recovered.bundle = read(bundle); });
		}
		commit();
		while (!store->inventory_step(64).complete) {}
		return *store;
	}
	void append(const std::string& batch) {
		auto& s = open();
		auto operation = s.begin_append(std::move(*s.reserve_append(j::AdmissionClass::Normal, batch.size())), batch);
		commit(); operation->result();
	}
	void checkpoint(const std::string& bundle) {
		auto& s = open();
		auto artifact = s.reserve_replacement(1024, 1u << 20);
		s.begin_artifact(*artifact, j::ArtifactPart::Application); s.write_chunk(*artifact, "application"); s.finish_artifact(*artifact);
		s.begin_artifact(*artifact, j::ArtifactPart::Bundle); s.write_chunk(*artifact, bundle); s.finish_artifact(*artifact);
		auto publication = s.begin_publication(*artifact, s.frontier().sequence);
		commit(); publication->result();
	}
	void close() { open().close(); store.reset(); }
};

struct Node {
	fl::filesystem& disk;
	std::unique_ptr<j::Host> host;
	std::map<std::uint64_t, Group> groups;
	Node(fl::filesystem& d, std::uint32_t loops = 1) : disk(d), host(std::make_unique<j::Host>(host_io(d), host_identity, j::HostOptions{loops, turn_options})) {}
	~Node() { groups.clear(); host.reset(); }
	Group& operator[](std::uint64_t id) { return groups.try_emplace(id, Group{*host, id, nullptr, {}}).first->second; }
	j::GroupStatus status(std::uint64_t id) const { return host->status(id); }
	// The group's state as a recover reads it.
	State recover(std::uint64_t id) { auto& group = (*this)[id]; group.open(); return group.recovered; }
	std::set<std::string> files(std::uint64_t id) const {
		std::set<std::string> names;
		for (const auto& name : disk.list("host")) { if (name.starts_with(hd::group_prefix(id))) { names.insert(name); } }
		return names;
	}
};

// Ids in group's slot: one table shard holds them all until it splits.
std::vector<std::uint64_t> slot_mates(std::uint64_t group, std::size_t count) {
	std::vector<std::uint64_t> ids{group};
	for (std::uint64_t id = group + 1; ids.size() < count; ++id) { if (hd::slot(id) == hd::slot(group)) { ids.push_back(id); } }
	return ids;
}

// A1. Group a (two checkpoints, a batch between) closes and is deleted; b, open with batches, and
// c, closed, share its shard; d lives in another slot. a's checkpoint record and artifacts go, and
// the next create starts it empty, as its second incarnation, writes after its old records' floor
// and keeps what it writes across a reopen while the log still holds the old records. b, c and d
// keep every acknowledged record.
void closed_empty() {
	fl::filesystem disk;
	const auto ids = slot_mates(1, 3);
	const auto a = ids[0], b = ids[1], c = ids[2];
	std::uint64_t d = 2;
	while (hd::slot(d) == hd::slot(a)) { ++d; }
	const State b_state{"b-state", {"b-1", "b-2"}}, c_state{"c-state", {}}, d_state{"d-state", {"d-1"}}, a_new{"a-new", {"a-new-2"}};
	std::uint64_t floor = 0;
	{
		Node node(disk);
		node[a].checkpoint("a-old"); node[a].append("a-1"); node[a].checkpoint("a-old-2");
		node[b].checkpoint("b-state"); node[b].append("b-1"); node[b].append("b-2");
		node[c].checkpoint("c-state"); node[c].close();
		node[d].checkpoint("d-state"); node[d].append("d-1");
		const auto old = node.files(a);
		check(old.size() >= 2, "group a's checkpoints left artifacts: " + std::to_string(old.size()));
		node[a].close();
		floor = node.host->entry(a)->base;
		node.host->delete_group(a);
		check(node.status(a) == j::GroupStatus::none, "a deleted group's status is none");
		const auto entry = node.host->entry(a);
		check(entry && entry->state == j::GroupState::deleted && entry->manifest.empty() && entry->base == floor && entry->incarnation == 1 && entry->mark == entry->high,
			"its entry is deleted: no checkpoint record, its floor and incarnation kept, no serials left");
		check(node.files(a).empty(), "its artifacts are gone");
		node[a].append("a-new-1"); node[a].checkpoint("a-new"); node[a].append("a-new-2");
		check(node.host->entry(a)->incarnation == 2, "the next create is its second incarnation");
		check(node[a].turns().sequence(a) > floor + 1, "its records follow the deleted incarnation's floor");
		for (const auto& name : node.files(a)) { check(name.starts_with(hd::group_prefix(a) + "artifact-" + hd::hex(2, 16)), "its artifacts are named by the new incarnation: " + name); }
		for (const auto& name : old) { check(!node.files(a).contains(name), "no old artifact is back: " + name); }
	}
	Node node(disk);
	// Read c's status before a recover opens it: check's arguments run in no fixed order.
	const auto c_status = node.status(c);
	const auto a_got = node.recover(a), b_got = node.recover(b), c_got = node.recover(c), d_got = node.recover(d);
	check(a_got == a_new, "a reopened host recovers the new incarnation alone: " + show(a_got));
	check(b_got == b_state, "b keeps every acknowledged record: " + show(b_got));
	check(c_status == j::GroupStatus::closed && c_got == c_state, "c stays closed with its checkpoint: " + show(c_got));
	check(d_got == d_state, "d keeps every acknowledged record: " + show(d_got));
	node[a].append("a-new-3");
	check(node[a].turns().sequence(a) > floor + 1, "the new incarnation accepts writes after the reopen");
}

// How a released group's Store ended before its delete: in this session with the loop's settle
// still to run (consensus's Driver::leave) or run (its records evicted), or before the host's open,
// which recovered its records and no Store held them since.
enum class Release { unsettled, settled, at_open };
const Release releases[] = {Release::unsettled, Release::settled, Release::at_open};
std::string named(Release how) { return how == Release::unsettled ? "unsettled" : how == Release::settled ? "settled" : "at open"; }
// Ends group a's Store as `how` says, on a host that recovered it at its open.
void release(Node& node, std::uint64_t a, Release how) {
	if (how == Release::at_open) { return; }
	node.recover(a);
	node[a].store.reset();
	if (how == Release::settled) { node.host->settle(node.host->loop(a)); }
}

// A1. Group a, released with batches after its last checkpoint (its Store ended, never closed),
// is deleted: its entry is deleted with a floor at its last record, its artifacts go, the log
// forgets it and a view of it lists nothing. A create in the same session, and one after a reopen,
// start it empty as its second incarnation, after the floor; a reopen recovers what the new
// incarnation wrote alone. b, open with batches, and c, closed, share its shard and its log; d
// lives in another slot: each keeps every acknowledged record.
void released_empty(Release how) {
	fl::filesystem disk;
	const auto ids = slot_mates(1, 3);
	const auto a = ids[0], b = ids[1], c = ids[2];
	std::uint64_t d = 2;
	while (hd::slot(d) == hd::slot(a)) { ++d; }
	const auto at = " (" + named(how) + ")";
	const State b_state{"b-state", {"b-1", "b-2"}}, c_state{"c-state", {}}, d_state{"d-state", {"d-1"}}, a_new{"a-new", {"a-new-2"}};
	std::uint64_t floor = 0;
	std::set<std::string> old;
	auto deletes = [&](Node& node) {
		check(node.status(a) == j::GroupStatus::stored && !node.host->holding(a) && node.host->entry(a)->state == j::GroupState::open, "group a is released" + at);
		auto view = node.host->group_io(a);
		std::size_t listed = 0;
		for (auto cursor = view->scan_directory(); cursor->next();) { ++listed; }
		check(listed == old.size(), "a view of the released group lists its artifacts" + at);
		node.host->delete_group(a);
		check(node.status(a) == j::GroupStatus::none, "a deleted group's status is none" + at);
		const auto entry = node.host->entry(a);
		check(entry && entry->state == j::GroupState::deleted && entry->manifest.empty() && entry->base == floor && entry->bound == 0 && entry->incarnation == 1 && entry->mark == entry->high,
			"its entry is deleted: no checkpoint record, a floor at its last record, its incarnation kept, no serials left" + at);
		check(node.files(a).empty(), "its artifacts are gone" + at);
		auto& turns = node[a].turns();
		check(!turns.holds(a) && !turns.has_group(a) && !turns.evicted(a) && turns.retired(a) == floor + 1, "the log forgets it and retires its sequences through the floor" + at);
		check(!view->scan_directory()->next(), "a view taken before the delete lists nothing" + at);
	};
	auto recreates = [&](Node& node) {
		node[a].append("a-new-1");
		check(node[a].recovered == State{}, "the next create starts the group empty" + at);
		node[a].checkpoint("a-new"); node[a].append("a-new-2");
		check(node.host->entry(a)->incarnation == 2, "the next create is its second incarnation" + at);
		check(node[a].turns().sequence(a) > floor + 1, "its records follow the deleted incarnation's floor" + at);
		for (const auto& name : node.files(a)) { check(name.starts_with(hd::group_prefix(a) + "artifact-" + hd::hex(2, 16)), "its artifacts are named by the new incarnation: " + name + at); }
	};
	{
		Node node(disk);
		node[a].checkpoint("a-old"); node[a].append("a-1"); node[a].checkpoint("a-old-2"); node[a].append("a-2"); node[a].append("a-3");
		node[b].checkpoint("b-state"); node[b].append("b-1"); node[b].append("b-2");
		node[c].checkpoint("c-state"); node[c].close();
		node[d].checkpoint("d-state"); node[d].append("d-1");
		old = node.files(a);
		check(old.size() >= 2, "group a's checkpoints left artifacts: " + std::to_string(old.size()) + at);
		floor = node[a].turns().sequence(a);
		check(floor > node.host->entry(a)->base, "group a's last record is past its entry's base" + at);
		if (how != Release::at_open) {
			node[a].store.reset();
			if (how == Release::settled) { node.host->settle(node.host->loop(a)); }
			deletes(node);
			recreates(node);
			node[a].store.reset();
			const auto again = node.recover(a);
			check(again == a_new, "a recover in the same session reads the new incarnation alone: " + show(again) + at);
		}
	}
	if (how == Release::at_open) {
		{ Node node(disk); deletes(node); }
		Node node(disk);
		check(node.status(a) == j::GroupStatus::none && !node[a].turns().has_group(a), "a reopen recovers none of the deleted group's records" + at);
		recreates(node);
	}
	Node node(disk);
	const auto c_status = node.status(c);
	const auto a_got = node.recover(a), b_got = node.recover(b), c_got = node.recover(c), d_got = node.recover(d);
	check(a_got == a_new, "a reopened host recovers the new incarnation alone: " + show(a_got) + at);
	check(b_got == b_state, "b keeps every acknowledged record: " + show(b_got) + at);
	check(c_status == j::GroupStatus::closed && c_got == c_state, "c stays closed with its checkpoint: " + show(c_got) + at);
	check(d_got == d_state, "d keeps every acknowledged record: " + show(d_got) + at);
}

void reopen_empty() {
	closed_empty();
	for (auto how : releases) { released_empty(how); }
}

// A1. A deleted group, closed or released with batches after its last checkpoint, stays deleted:
// a reopen while the log still holds its old records, a later commit of its slot (a create of a
// slot mate), a reopen after it, and a re-partition all keep it at none and carry none of its
// records; then it is created on the re-partitioned host and keeps its new records.
void stays_deleted(bool released) {
	fl::filesystem disk;
	const auto ids = slot_mates(1, 2);
	const auto a = ids[0], e = ids[1];
	const std::string at = released ? " (released)" : " (closed)";
	{
		Node node(disk);
		node[a].checkpoint("a-old"); node[a].append("a-1"); node[a].checkpoint("a-old-2");
		if (released) { node[a].append("a-2"); node[a].store.reset(); } else { node[a].close(); }
		node.host->delete_group(a);
	}
	{
		Node node(disk);
		check(node.status(a) == j::GroupStatus::none && !node[a].turns().has_group(a), "a reopen with the old records still in the log keeps the group deleted" + at);
		node[e].checkpoint("e-state");  // a create of a slot mate commits the slot's shard
	}
	{
		Node node(disk);
		check(node.status(a) == j::GroupStatus::none && node.host->entry(a)->state == j::GroupState::deleted, "a later commit of its slot keeps the deleted entry" + at);
		check(node.recover(e) == State{"e-state", {}}, "the slot mate keeps its checkpoint" + at);
	}
	{
		Node node(disk, 3);
		check(node.status(a) == j::GroupStatus::none && !node[a].turns().has_group(a), "a re-partition keeps the group deleted and carries none of its records" + at);
		node[a].append("fresh-1"); node[a].append("fresh-2");
	}
	Node node(disk, 3);
	const auto got = node.recover(a);
	check(got == State{"", {"fresh-1", "fresh-2"}}, "the group created after the re-partition keeps its records: " + show(got) + at);
	check(node.recover(e) == State{"e-state", {}}, "the slot mate keeps its checkpoint after the re-partition" + at);
}

// A table commit of the delete's slot made right before it, unflushed, as strata's two-disk
// re-found does (it flushes only its index device): none, a's close (now, or deferred and then
// commit_closes), or slot mate c's close.
enum class Late { none, close, deferred, mate };
// The base disk of the crash cases: a closed with two checkpoints' artifacts, or released with a
// batch after its last checkpoint; b open with batches in its shard; c closed in its shard. A
// close that `late` names is left to prepare(). In plain mode the device is flushed after it, so
// a cut loses only what the run writes after the base.
struct Base { fl::filesystem disk; bool released = false; Late late = Late::none; std::uint64_t a = 0, b = 0, c = 0; std::set<std::string> artifacts; State whole; };
void populate(Base& base, bool released, bool plain, Late late = Late::none) {
	const auto ids = slot_mates(1, 3);
	base.released = released; base.late = late; base.a = ids[0]; base.b = ids[1]; base.c = ids[2];
	if (plain) { base.disk.set_flush_mode(fl::flush_mode::plain, fl::sync_platform::macos); }
	{
		Node node(base.disk);
		node[base.a].checkpoint("a-old"); node[base.a].append("a-1"); node[base.a].checkpoint("a-state");
		if (released) { node[base.a].append("a-2"); base.whole = State{"a-state", {"a-2"}}; }
		else { if (late != Late::close && late != Late::deferred) { node[base.a].close(); } base.whole = State{"a-state", {}}; }
		node[base.b].checkpoint("b-state"); node[base.b].append("b-1"); node[base.b].append("b-2");
		node[base.c].checkpoint("c-state"); if (late != Late::mate) { node[base.c].close(); }
		base.artifacts = node.files(base.a);
	}
	fl::io(base.disk).flush_device();
}
// After a cut and a reopen: group a whole (closed or released as it was, every artifact, its
// checkpoint and batches recovered) or none of it (status none, a deleted entry, no artifact,
// and a group created again recovers only its own records), and b and c intact. Whether a is gone.
bool verify(fl::filesystem& disk, const Base& base, const std::string& at) {
	bool gone = false;
	{
		Node node(disk);
		const auto status = node.status(base.a);
		// A late close is durable before the delete's first write (its own syncs in full mode, the
		// delete's flush in plain mode): no cut loses it.
		if (status == (base.released ? j::GroupStatus::stored : j::GroupStatus::closed)) {
			check(node.files(base.a) == base.artifacts, "a whole group keeps every artifact: " + at);
			State state;
			try { state = node.recover(base.a); } catch (const std::exception& error) { state.bundle = std::string("recover failed: ") + error.what(); }
			check(state == base.whole, "a whole group recovers its checkpoint and batches: " + show(state) + ", " + at);
		} else if (status == j::GroupStatus::none) {
			gone = true;
			const auto entry = node.host->entry(base.a);
			check(entry && entry->state == j::GroupState::deleted && entry->mark == entry->high, "a gone group's entry is deleted with no serials left: " + at);
			check(node.files(base.a).empty(), "a gone group has no artifact: " + at);
			check(!node[base.a].turns().has_group(base.a), "a gone group's records are not recovered: " + at);
		} else {
			check(false, "group a is whole or gone, never another status (" + std::to_string(static_cast<int>(status)) + "): " + at);
		}
		check(node.recover(base.b) == State{"b-state", {"b-1", "b-2"}}, "b keeps every acknowledged record: " + at);
		const auto c_status = node.status(base.c);
		check(c_status == j::GroupStatus::closed && node.recover(base.c) == State{"c-state", {}}, "c stays closed with its checkpoint: " + at);
		if (gone) { node[base.a].append("again"); }
	}
	if (gone) {
		Node node(disk);
		const auto again = node.recover(base.a);
		check(again == State{"", {"again"}}, "a group created again recovers only its own records: " + show(again) + ", " + at);
	}
	return gone;
}
// Ends a released group's Store as `how` says (release), or runs the late close, on a host open
// on the crash disk.
void prepare(Node& node, const Base& base, Release how) {
	if (base.released) { release(node, base.a, how); }
	if (base.late == Late::close) { node[base.a].close(); }
	if (base.late == Late::deferred) { node[base.a].open().close({}, j::Close::deferred); node[base.a].store.reset(); node.host->commit_closes(); }
	if (base.late == Late::mate) { node[base.c].close(); }
}
// The mutations a delete of a makes on a host open on a snapshot of the base disk.
std::uint64_t deleting(const Base& base, Release how) {
	auto disk = base.disk.snapshot();
	Node node(disk);
	prepare(node, base, how);
	const auto start = disk.mutations();
	node.host->delete_group(base.a);
	return disk.mutations() - start;
}
// The state of group a in its shard file as an open would read it, if the file holds it.
std::optional<j::GroupEntry> filed(fl::filesystem& disk, std::uint64_t group) {
	const auto name = hd::shard_name({hd::slot(group), 1});
	const auto names = disk.list("host");
	if (std::find(names.begin(), names.end(), name) == names.end()) { return std::nullopt; }
	auto entries = hd::decode_shard(disk.view("host/" + name), host_identity, {hd::slot(group), 1});
	if (auto found = entries.find(group); found != entries.end()) { return found->second; }
	return std::nullopt;
}
// The kinds of group a delete takes: closed, and released each way; closed with a late close.
struct Kind { bool released; Release how; std::string name; Late late = Late::none; };
const std::vector<Kind> kinds{{false, Release::at_open, "closed"}, {true, Release::unsettled, "released unsettled"}, {true, Release::settled, "released settled"},
	{true, Release::at_open, "released at open"}, {false, Release::at_open, "closed late", Late::close}, {false, Release::at_open, "closed late deferred", Late::deferred},
	{false, Release::at_open, "closed, mate closed late", Late::mate}};
// A crash's draws: four seeds tearing at sectors; in plain mode four more, the crash that keeps
// nothing unflushed, and the one that keeps everything written.
std::size_t draws(bool plain) { return plain ? 10 : 4; }
void crash_with(fl::filesystem& disk, std::uint64_t seed, std::size_t draw) {
	if (draw == 8) { disk.crash(seed, {fl::epoch_pick::none, fl::name_pick::durable, fl::size_pick::durable, fl::sector_pick::old}); return; }
	if (draw == 9) { disk.crash(seed, {fl::epoch_pick::all, fl::name_pick::all, fl::size_pick::current, fl::sector_pick::fresh}); return; }
	disk.crash(seed, sector_cut);
}
std::string mode_of(bool plain) { return plain ? "plain, " : "full, "; }

// A2. A power cut after each mutation of delete_group, under several crash draws, then a reopen:
// group a, closed or released, is whole or gone, never part or lost, and b and c keep every
// record. Both outcomes occur for each kind. In plain mode the syncs only reach the drive's
// cache, so only the delete's first flush and its ordering points keep a shard's rename behind
// its bytes. In plain mode a late close's cut before the delete's first mutation (its flush) is
// the close's own: plain mode promises no unflushed commit. In full mode the delete makes no
// flush, so every cut from 0 keeps the late close (docs/mechanisms/host-delete.md, "Ordering").
void crash_in(bool plain) {
	for (const auto& kind : kinds) {
		Base setup; populate(setup, kind.released, plain, kind.late);
		const auto total = deleting(setup, kind.how);
		const auto name = mode_of(plain) + kind.name;
		check(total > 0, "the delete writes: " + name);
		std::size_t whole = 0, gone = 0;
		std::string failing;
		for (std::uint64_t cut = kind.late == Late::none || !plain ? 0 : 1; cut <= total; ++cut) {
			const auto before = failures.load();
			for (std::size_t draw = 0; draw < draws(plain); ++draw) {
				auto disk = setup.disk.snapshot();
				const auto at = name + ", cut " + std::to_string(cut) + " of " + std::to_string(total) + ", draw " + std::to_string(draw);
				{
					Node node(disk);
					prepare(node, setup, kind.how);
					disk.power_off_after(cut);
					try { node.host->delete_group(setup.a); } catch (const std::exception&) {}
				}
				crash_with(disk, cut * 7919 + draw, draw);
				try { (verify(disk, setup, at) ? gone : whole) += 1; }
				catch (const std::exception& error) { check(false, std::string("the reopen threw ") + error.what() + ": " + at); }
			}
			if (failures != before) { failing += " " + std::to_string(cut); }
		}
		check(whole > 0 && gone > 0, "cuts leave the whole group and none of it: " + name + ", " + std::to_string(whole) + " whole, " + std::to_string(gone) + " gone");
		std::cout << "crash " << name << ": " << total << " mutations, " << whole << " whole, " << gone << " gone; failing cuts:" << (failing.empty() ? " none" : failing) << '\n';
	}
}
void crash() { crash_in(false); }
void crash_plain() { crash_in(true); }

// A2. A delete recorded with its artifacts still on disk (a cut after its first commit), then a
// power cut after each mutation of the open that finishes it, then a reopen: the group is gone.
void crash_finish_in(bool plain) {
	for (const auto& kind : kinds) {
		Base setup; populate(setup, kind.released, plain, kind.late);
		const auto total = deleting(setup, kind.how);
		const auto name = mode_of(plain) + kind.name;
		std::size_t unfinished = 0;
		for (std::uint64_t cut = 0; cut < total; ++cut) {
			for (std::size_t seed = 0; seed < draws(plain); ++seed) {
				auto recorded = setup.disk.snapshot();
				{
					Node node(recorded);
					prepare(node, setup, kind.how);
					recorded.power_off_after(cut);
					try { node.host->delete_group(setup.a); } catch (const std::exception&) {}
				}
				crash_with(recorded, cut * 7919 + seed, seed);
				const auto entry = filed(recorded, setup.a);
				bool left = false;
				for (const auto& name : recorded.list("host")) { left |= name.starts_with(hd::group_prefix(setup.a)); }
				if (!entry || entry->state != j::GroupState::deleted || !left) { continue; }
				++unfinished;
				std::uint64_t opening = 0;
				{
					auto probe = recorded.snapshot();
					const auto start = probe.mutations();
					{ Node node(probe); }
					opening = probe.mutations() - start;
				}
				for (std::uint64_t at = 0; at <= opening; ++at) {
					auto disk = recorded.snapshot();
					const auto where = name + ", delete cut " + std::to_string(cut) + " draw " + std::to_string(seed) + ", open cut " + std::to_string(at) + " of " + std::to_string(opening);
					disk.power_off_after(at);
					try { Node node(disk); } catch (const std::exception&) {}
					crash_with(disk, at * 31 + cut, seed);
					try { check(verify(disk, setup, where), "a recorded delete stays deleted: " + where); }
					catch (const std::exception& error) { check(false, std::string("the reopen threw ") + error.what() + ": " + where); }
				}
			}
		}
		check(unfinished > 0, "some cut leaves a recorded delete unfinished: " + name + ", " + std::to_string(unfinished));
	}
}
void crash_finish() { crash_finish_in(false); }
void crash_finish_plain() { crash_finish_in(true); }

// The slot's shard files, pending ones included.
std::vector<std::string> slot_files(fl::filesystem& disk, std::uint32_t slot) {
	std::vector<std::string> names;
	for (const auto& name : disk.list("host")) { if (name.starts_with(hd::shard_name({slot, 1}).substr(0, 11))) { names.push_back(name); } }
	return names;
}
// A2. The delete's first commit splits its shard: closed slot mates bring the root near a leaf
// and groups created just before the delete join its commit. A power cut after each mutation in
// plain mode: a, closed with artifacts or released without, is whole or gone, and every closed
// mate stays closed (a cut never keeps the split node's removal without both children).
void crash_split_plain() {
	const auto ids = slot_mates(1, 200);
	constexpr std::size_t created = 150;  // ids[created...] are created right before the delete
	for (const bool artifacts : {true, false}) {
		const auto name = std::string(artifacts ? "closed" : "released");
		fl::filesystem base;
		base.set_flush_mode(fl::flush_mode::plain, fl::sync_platform::macos);
		{
			Node node(base);
			if (artifacts) { node[ids[0]].checkpoint("a-state"); node[ids[0]].close(); }
			else { node[ids[0]].append("a-1"); node[ids[0]].append("a-2"); }
		}
		const State whole = artifacts ? State{"a-state", {}} : State{"", {"a-1", "a-2"}};
		auto run = [&](fl::filesystem& disk, std::size_t creates, std::optional<std::uint64_t> cut) {
			Node node(disk);
			for (std::size_t i = 0; i < creates; ++i) { node.host->create_group(ids[created + i]); }
			if (cut) { disk.power_off_after(*cut); }
			try { node.host->delete_group(ids[0]); } catch (const std::exception&) {}
		};
		// The fewest closed mates, then creates, whose delete splits the root.
		const auto slot = hd::slot(ids[0]);
		std::size_t mates = 0, creates = 0;
		for (bool split = false; !split && mates + 1 < created;) {
			{ Node node(base); node[ids[++mates]].checkpoint("m"); node[ids[mates]].close(); }
			fl::io(base).flush_device();
			if (slot_files(base, slot).size() != 1) { break; }
			for (creates = 0; creates <= 12 && !split; ++creates) {
				auto disk = base.snapshot();
				run(disk, creates, std::nullopt);
				split = slot_files(disk, slot).size() > 1;
			}
			if (split) { --creates; }
		}
		std::uint64_t total = 0;
		{
			auto disk = base.snapshot();
			Node node(disk);
			for (std::size_t i = 0; i < creates; ++i) { node.host->create_group(ids[created + i]); }
			const auto start = disk.mutations();
			node.host->delete_group(ids[0]);
			total = disk.mutations() - start;
			check(slot_files(disk, slot).size() > 1, "the delete's commit splits the shard: " + name);
		}
		std::size_t whole_count = 0, gone = 0;
		std::string failing;
		for (std::uint64_t cut = 0; cut <= total; ++cut) {
			const auto before = failures.load();
			for (std::size_t draw = 0; draw < draws(true); ++draw) {
				auto disk = base.snapshot();
				run(disk, creates, cut);
				crash_with(disk, cut * 7919 + draw, draw);
				const auto at = name + ", " + std::to_string(mates) + " mates, " + std::to_string(creates) + " created, cut " + std::to_string(cut) + " of " + std::to_string(total) + ", draw " + std::to_string(draw);
				try {
					Node node(disk);
					const auto status = node.status(ids[0]);
					if (status == (artifacts ? j::GroupStatus::closed : j::GroupStatus::stored)) {
						++whole_count;
						check(node.recover(ids[0]) == whole, "a whole group recovers: " + at);
					} else if (status == j::GroupStatus::none) {
						++gone;
						const auto entry = node.host->entry(ids[0]);
						check(entry && entry->state == j::GroupState::deleted, "a gone group's entry is deleted: " + at);
					} else {
						check(false, "a is whole or gone, not status " + std::to_string(static_cast<int>(status)) + ": " + at);
					}
					for (std::size_t i = 1; i <= mates; ++i) {
						if (node.status(ids[i]) != j::GroupStatus::closed) { check(false, "closed mate " + std::to_string(i) + " stays closed: " + at); break; }
					}
				} catch (const std::exception& error) { check(false, std::string("the reopen threw ") + error.what() + ": " + at); }
			}
			if (failures != before) { failing += " " + std::to_string(cut); }
		}
		check(whole_count > 0 && gone > 0, "cuts leave the whole group and none of it: " + name);
		std::cout << "crash_split_plain " << name << ": " << mates << " mates, " << creates << " created, " << total << " mutations, " << whole_count << " whole, " << gone << " gone; failing cuts:" << (failing.empty() ? " none" : failing) << '\n';
	}
}

// A3. A delete's first commit fails at the directory sync after its rename, so the shard file may
// say deleted while memory holds the group as it was: the group is in doubt, a hold and a second
// delete fail with EIO, and a clean restart finds it whole or gone, never lost; gone, it is
// created again empty.
void failed_commit(bool released) {
	fl::filesystem disk;
	const std::uint64_t a = 1;
	const std::string at = released ? " (released)" : " (closed)";
	const State whole = released ? State{"a-state", {"a-1"}} : State{"a-state-2", {}};
	auto eio = [](const std::system_error& error) { return error.code() == std::error_code(EIO, std::generic_category()); };
	{
		Node node(disk);
		node[a].checkpoint("a-state"); node[a].append("a-1");
		if (released) { node[a].store.reset(); } else { node[a].checkpoint("a-state-2"); node[a].close(); }
		disk.add_fault(fl::fault{fl::op::sync_directory, 2, EIO, false});  // the first is the ordering point before the rename
		bool threw = false;
		try { node.host->delete_group(a); } catch (const std::exception&) { threw = true; }
		disk.clear_faults();
		check(threw, "the delete's failed commit throws" + at);
		const auto entry = node.host->entry(a);
		check(entry && entry->in_doubt, "the group is in doubt after the failed commit" + at);
		bool held = true, deleted = true;
		try { auto pin = node.host->hold(a); } catch (const std::system_error& error) { held = !eio(error); }
		try { node.host->delete_group(a); } catch (const std::system_error& error) { deleted = !eio(error); }
		check(!held && !deleted, "a hold and a second delete of a group in doubt fail with EIO" + at);
	}
	bool gone = false;
	{
		Node node(disk);
		const auto status = node.status(a);
		if (status == j::GroupStatus::none) {
			gone = true;
			check(node.host->entry(a)->state == j::GroupState::deleted && node.files(a).empty(), "a gone group's entry is deleted with no artifact" + at);
			node[a].append("fresh");
		} else {
			State got;
			try { got = node.recover(a); } catch (const std::exception& error) { got.bundle = std::string("recover failed: ") + error.what(); }
			check(status == (released ? j::GroupStatus::stored : j::GroupStatus::closed) && got == whole, "a clean restart finds the group whole or gone, never lost: status " + std::to_string(static_cast<int>(status)) + ", " + show(got) + at);
		}
	}
	if (gone) {
		Node node(disk);
		const auto got = node.recover(a);
		check(got == State{"", {"fresh"}}, "the group created again recovers only its own records: " + show(got) + at);
	}
}

// A3. A released group's last turn fails at its barrier after its bytes are durable, so its loop's
// driver fails and the turn's record may be past sequence(): the delete is refused with EIO and
// changes nothing. The reopened host keeps the group with its acknowledged records, deletes it,
// and creates it again empty.
void failed_turn() {
	fl::filesystem disk;
	const std::uint64_t a = 1;
	{
		Node node(disk);
		node[a].checkpoint("a-state"); node[a].append("a-1");
		disk.add_fault(fl::fault{fl::op::sync, 1, EIO, true});
		bool failed = false;
		try { node[a].append("a-failed"); } catch (const std::exception&) { failed = true; }
		disk.clear_faults();
		check(failed && node[a].turns().failed(), "the append's barrier fails its loop's driver");
		node[a].store.reset();
		check(!node.host->holding(a) && !node[a].turns().staged(a), "the group is released with nothing staged");
		const auto before = disk.mutations();
		bool refused = false;
		try { node.host->delete_group(a); } catch (const std::system_error& error) { refused = error.code() == std::error_code(EIO, std::generic_category()); }
		check(refused && disk.mutations() == before, "the delete on a failed driver is refused with EIO and changes nothing");
		node.groups.clear();
	}
	{
		Node node(disk);
		const auto status = node.status(a);
		State got;
		try { got = node.recover(a); } catch (const std::exception& error) { got.bundle = std::string("recover failed: ") + error.what(); }
		check(status == j::GroupStatus::stored && (got == State{"a-state", {"a-1"}} || got == State{"a-state", {"a-1", "a-failed"}}),
			"the reopened host keeps the group: status " + std::to_string(static_cast<int>(status)) + ", " + show(got));
		node[a].store.reset();
		node.host->delete_group(a);
		check(node.status(a) == j::GroupStatus::none, "the reopened host deletes it");
	}
	{
		Node node(disk);
		check(node.status(a) == j::GroupStatus::none && !node[a].turns().has_group(a), "a reopen recovers none of its records, the failed turn's included");
		node[a].append("fresh");
	}
	Node node(disk);
	const auto got = node.recover(a);
	check(got == State{"", {"fresh"}}, "the group created again recovers only its own records: " + show(got));
}

// A3. The delete's first flush fails: it throws EIO and changes nothing. A closed group stays
// closed and a retry deletes it; a released group's deferred close stays staged, commit_closes
// closes it, and a reopen recovers it closed with its checkpoint.
void failed_flush(bool released) {
	fl::filesystem disk;
	disk.set_flush_mode(fl::flush_mode::plain, fl::sync_platform::macos);  // the one mode whose delete flushes
	const std::uint64_t a = 1;
	const std::string at = released ? " (released, close deferred)" : " (closed)";
	{
		Node node(disk);
		node[a].checkpoint("a-old"); node[a].append("a-1"); node[a].checkpoint("a-state");
		if (released) { node[a].open().close({}, j::Close::deferred); node[a].store.reset(); }
		else { node[a].close(); }
		check(node.host->staged_close(a) == released, "the close is staged only when deferred" + at);
		const auto files = node.files(a);
		const auto before = disk.mutations();
		disk.add_fault(fl::fault{fl::op::flush_device, 1, EIO, false});
		bool eio = false;
		try { node.host->delete_group(a); } catch (const std::system_error& error) { eio = error.code() == std::error_code(EIO, std::generic_category()); }
		disk.clear_faults();
		check(eio, "the failed flush throws EIO" + at);
		const auto entry = node.host->entry(a);
		check(entry && !entry->in_doubt && entry->state != j::GroupState::deleted && node.files(a) == files && disk.mutations() == before + 1,
			"the failed flush changes nothing: the entry is not in doubt, the artifacts stay, nothing else is written" + at);
		if (released) {
			check(node.host->staged_close(a), "the deferred close stays staged" + at);
			check(node.host->commit_closes() == 1 && node.status(a) == j::GroupStatus::closed, "commit_closes closes it" + at);
		} else {
			check(node.status(a) == j::GroupStatus::closed, "the group stays closed" + at);
			node.host->delete_group(a);
			check(node.status(a) == j::GroupStatus::none && node.files(a).empty(), "a retry deletes it" + at);
		}
	}
	Node node(disk);
	if (released) {
		const auto status = node.status(a);
		const auto got = node.recover(a);
		check(status == j::GroupStatus::closed && got == State{"a-state", {}}, "a reopen recovers it closed with its checkpoint: status " + std::to_string(static_cast<int>(status)) + ", " + show(got) + at);
	} else {
		check(node.status(a) == j::GroupStatus::none && node.host->entry(a)->state == j::GroupState::deleted, "a reopen reads it deleted" + at);
	}
}

// A1. The delete flushes the device exactly when a sync may stay in the drive's cache, faultlab's
// macOS plain, and never where every sync reaches the medium (macOS full, Linux in either mode,
// elsewhere); the host's IO and a group's view answer as the disk's model does. Where it makes no
// flush, the returned delete survives a power cut that keeps only what persisted. Each table
// commit and replace_file orders the directory after the renames only where a sync stays cached:
// elsewhere the directory sync persists them, and a second call is one more device flush.
void flush_by_mode() {
	const std::pair<fl::flush_mode, fl::sync_platform> modes[] = {{fl::flush_mode::full, fl::sync_platform::macos}, {fl::flush_mode::plain, fl::sync_platform::macos},
		{fl::flush_mode::full, fl::sync_platform::linux_kernel}, {fl::flush_mode::plain, fl::sync_platform::linux_kernel}, {fl::flush_mode::full, fl::sync_platform::other},
		{fl::flush_mode::plain, fl::sync_platform::other}};
	for (const auto& [mode, platform] : modes) {
		const bool flushes = mode == fl::flush_mode::plain && platform == fl::sync_platform::macos;
		const auto at = std::string(" (") + (mode == fl::flush_mode::plain ? "plain" : "full") + ", platform " + std::to_string(static_cast<int>(platform)) + ")";
		fl::filesystem disk;
		disk.set_flush_mode(mode, platform);
		const std::uint64_t a = 1;
		{
			Node node(disk);
			node[a].checkpoint("a-state"); node[a].close();
			check(host_io(disk)->syncs_need_device_flush() == flushes, "the disk's IO answers whether a sync stays in the drive's cache" + at);
			check(node.host->group_io(a)->syncs_need_device_flush() == flushes, "a group's view answers as the host's IO" + at);
			const auto before = disk.operations(fl::op::flush_device);
			const bool artifacts = !node.files(a).empty();
			const auto directory_syncs = disk.operations(fl::op::sync_directory);
			node.host->delete_group(a);
			check(disk.operations(fl::op::flush_device) - before == (flushes ? 1u : 0u), "the delete flushes once where a sync stays cached, else never" + at);
			// Per commit: the .pending files' ordering point, the one after the renames where a sync
			// stays cached, the directory sync; and the artifacts' directory sync between the commits.
			const std::uint64_t commits = artifacts ? 2 : 1, made = disk.operations(fl::op::sync_directory) - directory_syncs;
			check(made == (flushes ? 3u : 2u) * commits + (artifacts ? 1u : 0u), "the delete makes " + std::to_string(made) + " directory syncs and ordering points" + at);
			check(node.status(a) == j::GroupStatus::none && node.files(a).empty(), "the delete deletes" + at);
		}
		fl::filesystem layout;
		layout.set_flush_mode(mode, platform);
		const auto io = host_io(layout);
		const auto replace_syncs = layout.operations(fl::op::sync_directory);
		j::host_detail::replace_file(*io, "probe", "replaced");
		check(layout.operations(fl::op::sync_directory) - replace_syncs == (flushes ? 3u : 2u), "replace_file orders after its rename only where a sync stays cached" + at);
		if (flushes) { continue; }  // plain macOS promises a power loss nothing after the flush
		const fl::crash_policy persisted{fl::epoch_pick::none, fl::name_pick::durable, fl::size_pick::durable, fl::sector_pick::old};
		layout.crash(0, persisted);
		check(j::host_detail::read_file(*host_io(layout), "probe", 64) == "replaced", "the returned replace_file survives a power cut" + at);
		disk.crash(0, persisted);
		Node node(disk);
		check(node.status(a) == j::GroupStatus::none && node.host->entry(a)->state == j::GroupState::deleted, "the returned delete survives a power cut" + at);
	}
}

// A3. Deleting a group a Store holds (open, or closed under a pin) or a released one with a record
// staged or in flight is refused with EWOULDBLOCK, one the host does not hold or a deleted one
// with logic_error, and each changes nothing. The record staged at the refusals stays the released
// group's. A failed commit and a failed driver are refused with EIO until the host reopens.
void refused() {
	fl::filesystem disk;
	Node node(disk);
	const std::uint64_t a = 1, b = 2;
	node[a].checkpoint("a-state"); node[a].append("a-1");
	node[b].checkpoint("b-state"); node[b].close();
	auto refuses = [&](std::uint64_t group, const std::function<bool(const std::exception&)>& named, const std::string& what) {
		const auto before = disk.mutations();
		bool refused = false;
		try { node.host->delete_group(group); } catch (const std::exception& error) { refused = named(error); }
		check(refused, what + " is refused with its named error");
		check(disk.mutations() == before, what + " changes nothing on disk");
	};
	auto logic = [](const std::exception& error) { return dynamic_cast<const std::logic_error*>(&error) != nullptr; };
	auto busy = [](const std::exception& error) {
		const auto* system = dynamic_cast<const std::system_error*>(&error);
		return system && system->code() == std::error_code(EWOULDBLOCK, std::generic_category());
	};
	refuses(a, busy, "an open group a Store holds");
	node[a].store.reset();
	check(!node.host->holding(a) && node.status(a) == j::GroupStatus::stored, "group a is released");
	auto& turns = node[a].turns();
	turns.stage(j::TurnRecord{a, turns.sequence(a) + 1, j::TurnRecordKind::Batch, "a-2"});
	refuses(a, busy, "a released group with a record staged");
	const auto& write = turns.begin();
	refuses(a, busy, "a released group with a record in flight");
	check(write.file->write_at(write.offset, write.bytes) == write.bytes.size(), "the turn writes");
	turns.log().flush(write); turns.completed();
	refuses(99, logic, "a group the host does not hold");
	{
		auto pin = node.host->hold(b);
		refuses(b, busy, "a closed group with a live hold");
	}
	check(node.status(b) == j::GroupStatus::closed && node.recover(b) == State{"b-state", {}}, "the refused group stays closed with its checkpoint");
	node[b].close();
	node.host->delete_group(b);
	refuses(b, logic, "a deleted group");
	check(node.recover(a) == State{"a-state", {"a-1", "a-2"}}, "the released group keeps its records, the one in flight at the refusal included");
	failed_flush(false); failed_flush(true);
	failed_commit(false); failed_commit(true);
	failed_turn();
}

// Whether `run` aborts, run in a forked child (this process must hold no other thread), its
// stderr silenced; a child that returns exits 0.
bool aborts(const std::function<void()>& run) {
	std::cout.flush(); std::cerr.flush();
	const auto child = ::fork();
	if (child == 0) {
		if (const auto null = ::open("/dev/null", O_WRONLY); null >= 0) { ::dup2(null, STDERR_FILENO); }
		try { run(); } catch (...) { ::_exit(2); }
		::_exit(0);
	}
	int status = 0;
	return child > 0 && ::waitpid(child, &status, 0) == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT;
}

// A7. Each loop's own thread, the one that owns its range table, creates, writes, closes or
// releases (the middle round), and at once deletes its group, three times, while the other loop's
// thread does the same: no handoff
// (adopt_loop), no settle, and the owner check, on in this build, passes. The next incarnation
// starts empty each time. A delete from a thread that does not own the loop aborts on the check.
void loop_thread() {
	fl::filesystem disk;
	auto host = std::make_unique<j::Host>(host_io(disk), host_identity, j::HostOptions{2, turn_options});
	std::uint64_t ids[2] = {0, 0};
	for (std::uint64_t id = 1; !ids[0] || !ids[1]; ++id) { if (!ids[host->loop(id)]) { ids[host->loop(id)] = id; } }
	std::atomic<int> done{0};
	std::string errors[2];
	auto run = [&](int loop) {
		try {
			for (int round = 0; round < 3; ++round) {
				Group group{*host, ids[loop], nullptr, {}};
				group.open();
				check(group.recovered == State{}, "each incarnation starts empty");
				group.append("batch-" + std::to_string(round)); group.checkpoint("state-" + std::to_string(round));
				if (round == 1) { group.append("after-" + std::to_string(round)); group.store.reset(); } else { group.close(); }
				host->delete_group(ids[loop]);
				check(host->status(ids[loop]) == j::GroupStatus::none, "the loop's thread deletes its group right after closing or releasing it");
			}
			done += 1;
		} catch (const std::exception& error) { errors[loop] = error.what(); }
	};
	std::thread zero(run, 0), one(run, 1);
	zero.join(); one.join();
	check(done == 2, "both loops' threads delete with no handoff: " + errors[0] + errors[1]);
	check(host->entry(ids[1])->incarnation == 3, "loop 1's group went through three incarnations");
	// The check is live: on a thread that does not own the loop, a delete aborts.
	check(aborts([&] { host->adopt_loop(1); Group group{*host, ids[1], nullptr, {}}; group.open(); group.close(); std::thread([&] { host->delete_group(ids[1]); }).join(); }),
		"a delete from a thread that does not own the loop aborts on the owner check");
}
}  // namespace

int main(int argc, char** argv) {
	const std::string only = argc > 1 ? argv[1] : "";
	const std::vector<std::pair<std::string, void (*)()>> cases{
		{"reopen_empty", reopen_empty}, {"stays_deleted", [] { stays_deleted(false); stays_deleted(true); }}, {"crash", crash}, {"crash_finish", crash_finish},
		{"crash_plain", crash_plain}, {"crash_finish_plain", crash_finish_plain}, {"crash_split_plain", crash_split_plain}, {"refused", refused}, {"flush_by_mode", flush_by_mode}, {"loop_thread", loop_thread}};
	for (const auto& [name, run] : cases) {
		if (!only.empty() && only != name) { continue; }
		try { run(); } catch (const std::exception& error) { check(false, name + ": " + error.what()); }
	}
	std::cout << checks << " host-delete checks, " << failures << " failures\n";
	return failures ? 1 : 0;
}
