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

#pragma once

#include "artifact.h"
#include "mutation.h"
#include "resources.h"
#include "reclamation.h"
#include "host.h"
#include <array>
#include <limits>
#include <random>
#include <utility>
#include <optional>
#include <vector>

namespace kronuz::journal {

// What an owned recovery cut from its data file past the last whole batch (docs/mechanisms/append.md,
// "Recovery"): the bytes, and the batches among them whose header verified (a torn or damaged
// batch, at most one; zero when only a header's prefix or zeros were there).
struct Truncation {
	std::uint64_t bytes = 0;
	std::uint64_t batches = 0;
	bool operator==(const Truncation&) const = default;
};

struct Frontier {
	Identity identity{};
	std::uint64_t generation = 1;
	std::uint64_t offset = 28;
	std::uint64_t sequence = 0;
	std::uint32_t version = 1;
	Identity journal_identity{};
	std::uint64_t base_sequence = 0;
	std::optional<ArtifactDescriptor> checkpoint;
	std::vector<ArtifactDescriptor> dependencies;
	// A shared group's closed hard state, opaque, from the close that wrote the record recovered
	// (Store::close); empty for none. It supersedes the batches after the checkpoint, so a record
	// with any has sequence >= base_sequence and the consumer takes the later of it and its own.
	std::string closed;
	// What the recovery that opened this session truncated; zero after a create and for a shared
	// group (its turn log is the host's). Kept, unchanged, by every later frontier of the session.
	Truncation truncated;
};

// A session-bound publication selection, not a file pin or durable identifier.
class PublishedArtifactSelection {
public:
	PublishedArtifactSelection(const PublishedArtifactSelection&) = default;
	PublishedArtifactSelection& operator=(const PublishedArtifactSelection&) = default;
	PublishedArtifactSelection(PublishedArtifactSelection&&) noexcept = default;
	PublishedArtifactSelection& operator=(PublishedArtifactSelection&&) noexcept = default;
	const ArtifactDescriptor& descriptor() const noexcept { return dependency_; }
	const ArtifactDescriptor& checkpoint() const noexcept { return checkpoint_; }
	std::uint64_t base_sequence() const noexcept { return base_sequence_; }
	std::uint64_t generation() const noexcept { return generation_; }
private:
	friend class Journal;
	PublishedArtifactSelection(const Frontier& publication, std::size_t index, const std::shared_ptr<detail::OwnerSession>& owner)
		: owner_(owner), identity_(publication.identity), journal_identity_(publication.journal_identity),
		generation_(publication.generation), base_sequence_(publication.base_sequence), checkpoint_(*publication.checkpoint),
		index_(index), dependency_(publication.dependencies[index]) {}
	std::weak_ptr<detail::OwnerSession> owner_;
	Identity identity_, journal_identity_;
	std::uint64_t generation_, base_sequence_;
	ArtifactDescriptor checkpoint_;
	std::size_t index_;
	ArtifactDescriptor dependency_;
};

struct MutationPlan {
	StorageResources peak, added, removed;
};

// Synchronous, single-owner opaque storage batches. IO outlives the journal
// and every artifact builder, prepared handle, and reader.
// Successful append returns only after its batch's barrier (docs/mechanisms/append.md).
// Recover callbacks must build unpublished state: a later batch can fail.
class Journal {
public:
	explicit Journal(IO& io, std::size_t maximum_batch = 64u * 1024 * 1024, std::uint64_t maximum_artifact = 512ull * 1024 * 1024)
		: io_(io), maximum_batch_(maximum_batch), maximum_artifact_(maximum_artifact) {
		if (maximum_batch == 0 || maximum_batch > std::numeric_limits<std::uint32_t>::max()) {
			throw std::invalid_argument("invalid journal batch bound");
		}
		if (maximum_artifact == 0 || maximum_artifact > maximum_offset - detail::artifact_header_size) {
			throw std::invalid_argument("invalid journal artifact bound");
		}
	}
	Journal(const Journal&) = delete;
	Journal& operator=(const Journal&) = delete;
	Journal(std::shared_ptr<IO> io, std::size_t maximum_batch = 64u * 1024 * 1024,
		std::uint64_t maximum_artifact = 512ull * 1024 * 1024)
		: Journal(owned_io(io), maximum_batch, maximum_artifact) {
		io_lifetime_ = std::move(io); owner_->io_lifetime = io_lifetime_;
	}
	// The shared backend: the group's batches and checkpoint records live in its loop's turn
	// log (D11), its artifacts in the host's directory under its own names, and its state in
	// the host's group table (host.h). The host outlives the journal.
	Journal(Host& host, std::uint64_t group, std::size_t maximum_batch = 64u * 1024 * 1024,
		std::uint64_t maximum_artifact = 512ull * 1024 * 1024)
		: Journal(host.group_io(group), maximum_batch, maximum_artifact) {
		host_ = &host; turns_ = &host.driver_of(group); group_ = group;
		owner_->name_artifact = [host = host_, group] { return host->next_artifact(group); };
	}
	bool shared() const noexcept { return turns_ != nullptr; }
	IO& io() const noexcept { return io_; }
	std::uint64_t group() const noexcept { return group_; }
	bool fenced() const noexcept { return owner_->failed; }
	bool mutation_pending() const noexcept { return owner_->mutation_active; }
	// Trusted owning host: uncertainty outside a Journal method must fence
	// escaped readers and capabilities from the same storage session too.
	void fence_storage() noexcept { owner_->failed = true; ready_ = false; discard_unacknowledged(); }
	Frontier frontier() const { available(); return frontier_; }
	// Plans live beside the format encoder. Peak includes simultaneous
	// temporary names/bytes; successful settlement credits only removed names.
	static MutationPlan bootstrap_plan() {
		auto bytes = std::uint64_t(file_header_size) + encode_manifest(Frontier{}).size();
		return {{bytes, 3}, {bytes, 3}, {}};  // the lock, the data file and the manifest, pending then renamed
	}
	// A name an interrupted create leaves (its lock, data file or a pending manifest), which the
	// next create takes over.
	static bool create_leftover(std::string_view name) {
		return name == owner_lock_name || name == data_name(Frontier{}) || hexadecimal_name(name, "manifest.pending-", 32);
	}
	static MutationPlan append_footprint(std::size_t payload_bound) {
		if (payload_bound > std::numeric_limits<std::uint32_t>::max()) { throw std::length_error("journal batch wire bound"); }
		auto growth = std::uint64_t(batch_header_size) + payload_bound;
		return {{growth, 0}, {growth, 0}, {}};
	}
	MutationPlan append_plan(std::size_t payload_bound) const {
		available();
		if (payload_bound > maximum_batch_) { throw std::length_error("journal batch exceeds configured bound"); }
		// The turn log, not the group's directory, holds a shared group's batches: the
		// reservation covers the staged record until its barrier, and nothing is added.
		if (shared()) { return {{std::uint64_t(payload_bound) + 1, 0}, {}, {}}; }
		auto plan = append_footprint(payload_bound);
		auto growth = plan.added.logical_bytes;
		if (frontier_.sequence == std::numeric_limits<std::uint64_t>::max() || frontier_.offset > maximum_offset - growth) {
			throw std::length_error("journal frontier exhausted");
		}
		// A reservation may wait across migration or dependency-count changes.
		return plan;
	}
	StorageResources artifact_footprint(std::uint64_t payload) const {
		available();
		if (payload > maximum_artifact_) { throw std::length_error("artifact exceeds configured bound"); }
		return {std::uint64_t(detail::artifact_header_size) + payload, 1};
	}
	MutationPlan checkpoint_plan(std::span<const std::uint64_t> payload_bounds) const {
		// All artifacts are new. Bounds describe peak admission, not exact
		// settlement: recompute with actual lengths immediately before publish.
		// The removed manifest footprint belongs to the CURRENT generation.
		available();
		if (payload_bounds.empty() || payload_bounds.size() > maximum_dependencies + 1) {
			throw std::invalid_argument("invalid checkpoint artifact count");
		}
		Frontier target = frontier_; target.version = 2; target.checkpoint = ArtifactDescriptor{};
		target.dependencies.assign(payload_bounds.size() - 1, ArtifactDescriptor{});
		if (shared()) {
			StorageResources artifacts;
			for (auto bound : payload_bounds) { artifacts = detail::resources_add(artifacts, artifact_footprint(bound)); }
			return {artifacts, artifacts, {}};
		}
		StorageResources added{std::uint64_t(file_header_v2_size) + encode_manifest(target).size(), 2};
		for (auto bound : payload_bounds) { added = detail::resources_add(added, artifact_footprint(bound)); }
		return {added, added, {encode_manifest(frontier_).size(), 1}};
	}
	ArtifactBuilder prepare_artifact() {
		writable(); return ArtifactBuilder(io_, owner_, frontier_.identity, maximum_artifact_);
	}
	std::shared_ptr<ArtifactMutation> begin_artifact_preparation() {
		writable();
		if (!owner_->io_lifetime) { throw std::logic_error("completion artifacts require owned IO"); }
		auto state = std::make_shared<detail::ArtifactBuildState>(io_, owner_, frontier_.identity, maximum_artifact_);
		return std::shared_ptr<ArtifactMutation>(new ArtifactMutation(std::move(state), ArtifactMutation::Kind::Create));
	}
	PreparedArtifact pin_artifact(const ArtifactDescriptor& artifact) {
		available();
		if (owner_->prepared + owner_->preparing >= detail::maximum_prepared_artifacts ||
			(!(frontier_.checkpoint && *frontier_.checkpoint == artifact) && std::find(frontier_.dependencies.begin(), frontier_.dependencies.end(), artifact) == frontier_.dependencies.end())) {
			throw std::invalid_argument("artifact is not currently referenced or preparation slots are exhausted");
		}
		return PreparedArtifact(artifact, owner_);
	}


	std::optional<ArtifactVerifier> begin_artifact_verification(const PreparedArtifact& artifact) {
		auto operation = start_artifact_open(artifact, false); if (!operation) { return std::nullopt; }
		drive_synchronously(**operation); return (*operation)->take_verifier();
	}
	std::optional<std::shared_ptr<ArtifactOpen>> begin_artifact_open(const PreparedArtifact& artifact) { return start_artifact_open(artifact, true); }

	std::optional<PublishedArtifactSelection> select_published_dependency(std::size_t index) const {
		available();
		if (!frontier_.checkpoint || index >= frontier_.dependencies.size()) { return std::nullopt; }
		return PublishedArtifactSelection(frontier_, index, owner_);
	}
	std::optional<ArtifactVerifier> begin_published_verification(const PublishedArtifactSelection& selection) {
		auto operation = start_published_open(selection, false); if (!operation) { return std::nullopt; }
		drive_synchronously(**operation); return (*operation)->take_verifier();
	}
	std::optional<std::shared_ptr<ArtifactOpen>> begin_published_open(const PublishedArtifactSelection& selection) { return start_published_open(selection, true); }

	void verify_artifact(const PreparedArtifact& artifact) {
		available();
		if (!artifact.lease_ || artifact.lease_->owner != owner_) { throw std::invalid_argument("foreign artifact preparation"); }
		try {
			validate_artifact_bound(artifact.descriptor());
			ArtifactReader verified(io_, owner_, frontier_.identity, artifact.descriptor());
		} catch (...) { owner_->failed = true; throw; }
	}


	ReclaimStats reclaim_step(std::size_t scan_budget = 128) {
		auto operation = start_reclaim(scan_budget, false); drive_synchronously(*operation); return finish_reclaim(operation);
	}
	std::shared_ptr<ReclaimMutation> begin_reclaim(std::size_t scan_budget = 128) { return start_reclaim(scan_budget, true); }
	ReclaimStats finish_reclaim(const std::shared_ptr<ReclaimMutation>& operation) {
		if (!operation || reclaim_job_.lock() != operation) { throw std::invalid_argument("stale or foreign reclamation"); }
		auto result = operation->result(); reclaim_cursor_ = operation->cursor_; operation->settled(); reclaim_job_.reset(); return result;
	}

	Frontier create(Identity identity) {
		unused();
		if (shared()) { return create_shared(identity, 0, false); }
		try {
			// The manifest's rename is the create's commit point: the name never exists without its
			// bytes, the data file and the lock ordered ahead of it (record-order.md, O1). A directory
			// without it holds no store, only an interrupted create's leftovers, which this one takes
			// over; one with it, even damaged or without its lock, is never created over.
			owner_->lock = io_.acquire_owner(!io_.entry_footprint(owner_lock_name));
			std::vector<std::string> leftovers;
			for (auto cursor = io_.scan_directory(); auto name = cursor->next();) {
				if (*name == manifest_name) { throw std::system_error(EEXIST, std::generic_category(), "the directory holds a journal"); }
				if (*name != owner_lock_name && create_leftover(*name)) { leftovers.push_back(std::move(*name)); }
			}
			for (const auto& name : leftovers) { io_.remove(name); }
			frontier_.identity = identity;
			data_ = io_.create_exclusive(data_name(frontier_));
			auto header = file_header(frontier_);
			write_all(*data_, 0, header);
			detail::sync_file(io_, *data_);
			publish(frontier_);
			ready_ = true;
			return frontier_;
		} catch (...) { owner_->failed = true; throw; }
	}
	// A shared group's new incarnation whose first record is its first publication: the group's
	// hold and table entry, as create takes them, and no record. The frontier stands at
	// `sequence`; the checkpoint published at it is the group's first record and its single
	// commit point, so a crash leaves the group absent or whole. Until it is staged, appends and
	// close are refused (docs/mechanisms/group-lifetime.md, "Founding").
	Frontier found(Identity identity, std::uint64_t sequence) {
		unused();
		if (!shared()) { throw std::logic_error("only a shared group is founded"); }
		return create_shared(identity, sequence, true);
	}

	template <class Replay>
	Frontier recover(Replay&& replay) {
		return recover(std::forward<Replay>(replay), [](const Frontier&, ArtifactReader&, std::span<ArtifactReader>) {
			throw Corruption("checkpoint recovery handler required");
		});
	}
	template <class Replay, class Restore>
	Frontier recover(Replay&& replay, Restore&& restore) {
		return recover(std::forward<Replay>(replay), std::forward<Restore>(restore), [](const Frontier&) {});
	}
	// `admit` sees the frontier once every version it names is judged, before any artifact is read,
	// any batch replayed, or any byte written; it refuses the frontier's identity by throwing.
	template <class Replay, class Restore, class Admit>
	Frontier recover(Replay&& replay, Restore&& restore, Admit&& admit) {
		unused();
		if (shared()) { return recover_shared(replay, restore, admit); }
		try {
			owner_->lock = io_.acquire_owner(false);
			auto manifest = io_.open_existing(manifest_name);
			auto manifest_length = manifest->size();
			if (manifest_length < manifest_size || manifest_length > maximum_owned_manifest_size) {
				if (manifest_length >= manifest_format.size() + 4 && manifest_length <= judged_manifest_size) {
					std::string bytes(static_cast<std::size_t>(manifest_length), '\0'); read_all(*manifest, 0, bytes); judge_manifest(bytes);
				}
				throw Corruption("invalid manifest size");
			}
			std::array<char, maximum_owned_manifest_size> raw{};
			read_all(*manifest, 0, std::span<char>(raw.data(), static_cast<std::size_t>(manifest_length)));
			frontier_ = decode_manifest(std::string_view(raw.data(), static_cast<std::size_t>(manifest_length)));
			if (!frontier_.closed.empty()) { throw Corruption("an owned manifest carries no closed hard state"); }
			data_ = io_.open_existing(data_name(frontier_));
			auto expected_header = file_header(frontier_);
			// The manifest names its generation's start; the batches after it are the file's.
			if (frontier_.offset != expected_header.size() || frontier_.sequence != frontier_.base_sequence) {
				throw Corruption("an owned manifest names its generation's start");
			}
			auto size = data_->size();
			if (size >= file_format.size()) {
				std::array<char, 8> magic{};
				read_all(*data_, 0, magic);
				judge(file_format, std::string_view(magic.data(), magic.size()));
			}
			if (size < frontier_.offset) { throw Corruption("journal shorter than its header"); }
			std::array<char, file_header_v2_size> raw_header{};
			read_all(*data_, 0, std::span<char>(raw_header.data(), expected_header.size()));
			if (std::string_view(raw_header.data(), expected_header.size()) != expected_header) {
				throw Corruption("journal identity or header mismatch");
			}
			admit(std::as_const(frontier_));
			if (frontier_.checkpoint) {
				validate_artifact_bound(*frontier_.checkpoint);
				ArtifactReader checkpoint(io_, owner_, frontier_.identity, *frontier_.checkpoint);
				std::vector<ArtifactReader> dependencies;
				for (const auto& descriptor : frontier_.dependencies) {
					validate_artifact_bound(descriptor);
					dependencies.push_back(ArtifactReader(io_, owner_, frontier_.identity, descriptor));
				}
				restore(frontier_, checkpoint, std::span<ArtifactReader>(dependencies));
			}
			// Whole batches from the generation's start; the first that is not whole ends the log,
			// unless a later header verifies where it lies (docs/mechanisms/append.md, "Recovery").
			const auto seal = checksum_at_end(expected_header);
			std::string batch, last;
			std::uint64_t last_offset = frontier_.offset;
			for (;;) {
				const auto end = read_batch(*data_, size, seal, frontier_.offset, frontier_.sequence, batch);
				if (!end) { break; }
				// This view expires when the callback returns.
				replay(frontier_.sequence + 1, std::string_view(batch));
				last_offset = frontier_.offset; frontier_.offset = end; ++frontier_.sequence; batch.swap(last);
			}
			if (later_header(*data_, size, seal, frontier_.offset + 1)) { throw Corruption("a damaged batch before a later one"); }
			// The torn tail is reported, not cut: the first append cuts it, so every recovery until
			// then reports it (append.md, "Recovery", D216).
			if (size > frontier_.offset) {
				std::uint64_t batches = 0;
				if (size - frontier_.offset >= batch_header_size) {
					std::array<char, batch_header_size> raw{};
					read_all(*data_, frontier_.offset, raw);
					batches = header_verifies(seal, frontier_.offset, std::string_view(raw.data(), raw.size())) ? 1 : 0;
				}
				frontier_.truncated = {size - frontier_.offset, batches};
			}
			cut_tail_ = size > frontier_.offset;
			// The last batch kept is written again in place, so the barrier below makes what this
			// recovery returns durable even where a failed barrier left its pages readable and never
			// written (append.md, "A failed barrier", D217).
			if (frontier_.sequence != frontier_.base_sequence) {
				write_all(*data_, last_offset, batch_header(seal, last_offset, frontier_.sequence, last));
				write_all(*data_, last_offset + batch_header_size, last);
			}
			// What a killed process wrote and never synced, read back whole and replayed, reaches
			// the device (in plain mode, ahead of the next append) before the consumer acts on it.
			detail::sync_data_file(io_, *data_);
			// A process restart can observe a replaced manifest whose directory
			// barrier never ran. Seal that selected namespace before using it.
			io_.sync_directory();
			// A device flush in every mode, so plain mode's barriers, which only order, cannot let a
			// later power cut take back what this recovery returns (append.md, "Recovery", D218).
			io_.flush_device();
			ready_ = true;
			return frontier_;
		} catch (...) { owner_->failed = true; throw; }
	}

	Frontier append_batch(std::string_view batch) {
		auto operation = start_append(batch, false);
		try { drive_synchronously(*operation); return finish_append(operation); }
		catch (...) { fence_storage(); throw; }
	}
	// The completion driver retains the returned operation through every submitted
	// primitive. No mutation can interleave until finish_append settles it.
	std::shared_ptr<AppendMutation> begin_append(std::string_view batch) {
		return start_append(batch, true);
	}
	Frontier finish_append(const std::shared_ptr<AppendMutation>& operation) {
		if (!operation || operation != append_operation_.lock() || !append_target_) {
			available(); throw std::invalid_argument("foreign or settled append operation");
		}
		if (!operation->done() || operation->in_flight()) { throw std::logic_error("append has not completed"); }
		// An append that fails, or ends on a fenced journal, is not acknowledged: its bytes go.
		try { available(); operation->result(); } catch (...) { fence_storage(); throw; }
		frontier_ = std::move(*append_target_); append_target_.reset(); unacknowledged_ = false;
		operation->settled(); append_operation_.reset(); return frontier_;
	}
	// A shared journal's append or checkpoint: hands its record, with the operation that
	// owns it, to the turn driver.
	// Returns the record's sequence in the group.
	std::uint64_t enqueue_turn(std::shared_ptr<IOOperation> operation, MutationToken token) {
		if (!shared() || !turn_record_) { throw std::logic_error("no turn record staged"); }
		auto record = std::move(*turn_record_); turn_record_.reset();
		// A founding's publication, its first record, flushes the device around its turn; any other
		// publication's turn orders its artifacts ahead of it, as every checkpoint record's does (L3).
		const auto sequence = turns_->stage(std::move(record), std::move(operation), token, founding_ ? TurnOrder::flushed : TurnOrder::none);
		founded_ = std::exchange(founding_, false);  // only a checkpoint is staged while founding: the group's first record
		return sequence;
	}
	TurnDriver* turns() const noexcept { return turns_; }
	// A shared group leaves its loop: the host's table takes its last record, durable, and the
	// journal closes and releases the group. The record covers every batch: its checkpoint does,
	// or `closed`, the caller's closed hard state, supersedes the batches after it (they hold only
	// hard state it carries; docs/mechanisms/clean-close.md). Close::deferred stages the record
	// on the host until Host::commit_closes. Recovering reopens the group. A journal that cannot
	// close releases the group when it ends.
	void close(std::string_view closed = {}, Close mode = Close::now) {
		writable();
		if (!shared()) { throw std::logic_error("only a shared group closes"); }
		if (founding_) { throw std::logic_error("a founded group's first record is its first publication"); }
		if (closed.size() > maximum_closed) { throw std::invalid_argument("the closed hard state exceeds its bound"); }
		if (frontier_.sequence != frontier_.base_sequence && closed.empty()) { throw std::logic_error("closing needs a checkpoint covering every batch, or a closed hard state superseding them"); }
		if (turns_->sequence(group_) != record_sequence_) { throw std::logic_error("the group's last record is not durable yet"); }
		Frontier record = frontier_;
		if (!closed.empty()) { record.closed = closed; }
		try { host_->close_group(group_, record_sequence_, encode_manifest(record), mode); ready_ = false; }
		catch (...) { owner_->failed = true; throw; }
		hold_.reset();
	}
	static constexpr std::size_t maximum_closed = 64;
private:
	friend class Store;
	std::shared_ptr<AppendMutation> start_append(std::string_view batch, bool asynchronous) {
		writable();
		if (asynchronous && !io_lifetime_) { throw std::logic_error("asynchronous append requires owned IO"); }
		if (owner_->mutation_sequence == std::numeric_limits<std::uint64_t>::max()) {
			throw std::length_error("storage operation identity exhausted");
		}
		if (shared()) {
			if (!asynchronous) { throw std::logic_error("a shared journal appends through its turn driver"); }
			if (founding_) { throw std::logic_error("a founded group's first record is its first publication"); }
			Frontier next = frontier_; ++next.sequence;
			auto operation = std::shared_ptr<AppendMutation>(new AppendMutation(owned_backend(), owner_,
				{owner_->mutation_identity, owner_->mutation_sequence + 1, 1}, AppendMutation::Turn{}));
			turn_record_ = TurnRecord{group_, ++record_sequence_, TurnRecordKind::Batch, std::string(batch)};
			append_target_ = std::move(next); append_operation_ = operation; ++owner_->mutation_sequence;
			return operation;
		}
		auto growth = append_plan(batch.size()).added.logical_bytes;
		Frontier next = frontier_;
		++next.sequence;
		next.offset += growth;
		auto header = batch_header(checksum_at_end(file_header(frontier_)), frontier_.offset, next.sequence, batch);
		auto backend = io_lifetime_ ? io_lifetime_ : std::shared_ptr<IO>(&io_, [](IO*) {});
		// The session's first append cuts the tail recovery reported and syncs the cut before it
		// writes, so its bytes cannot complete the torn batch (append.md, "The first append", D218).
		if (cut_tail_) {
			try { data_->truncate(frontier_.offset); detail::sync_data_file(io_, *data_); } catch (...) { owner_->failed = true; throw; }
			cut_tail_ = false;
		}
		auto operation = std::shared_ptr<AppendMutation>(new AppendMutation(std::move(backend), owner_, data_,
			frontier_.offset, std::move(header), std::string(batch),
			{owner_->mutation_identity, owner_->mutation_sequence + 1, 1}));
		append_target_ = std::move(next); append_operation_ = operation; ++owner_->mutation_sequence; unacknowledged_ = true;
		return operation;
	}
	// A fenced owned append's bytes leave the data file, durably, once none of its primitives is in
	// flight: a failed barrier may leave them readable and never written (append.md, "A failed
	// barrier"). Best effort: a failure here leaves them to the next recovery, which writes the last
	// batch it keeps again.
	void discard_unacknowledged() noexcept {
		if (!unacknowledged_) { return; }
		if (const auto operation = append_operation_.lock(); operation && operation->in_flight()) { return; }
		unacknowledged_ = false;
		try { data_->truncate(frontier_.offset); detail::sync_data_file(io_, *data_); } catch (...) {}
	}
public:
	Frontier publish_checkpoint(const PreparedArtifact& checkpoint, std::span<const PreparedArtifact> dependencies, std::uint64_t covered_sequence) {
		auto operation = start_checkpoint(checkpoint, dependencies, covered_sequence, false);
		try { drive_synchronously(*operation); return finish_checkpoint(operation); }
		catch (...) { fence_storage(); throw; }
	}
	std::shared_ptr<CheckpointMutation> begin_checkpoint(const PreparedArtifact& checkpoint, std::span<const PreparedArtifact> dependencies, std::uint64_t covered_sequence) {
		return start_checkpoint(checkpoint, dependencies, covered_sequence, true);
	}
	Frontier finish_checkpoint(const std::shared_ptr<CheckpointMutation>& operation) {
		available();
		if (!operation || operation != checkpoint_operation_.lock() || !checkpoint_target_) { throw std::invalid_argument("foreign or settled checkpoint publication"); }
		operation->result();
		// Both metadata copies were allocated before submission. Terminal
		// publication settlement moves them without allocating a return copy.
		frontier_ = std::move(checkpoint_target_->selected); if (!shared()) { data_ = operation->file_; cut_tail_ = false; }
		if (std::exchange(founded_, false)) { host_->founded(group_); }  // durable and flushed: its table commits stop flushing
		auto result = std::move(checkpoint_target_->returned); checkpoint_target_.reset();
		operation->settled(); checkpoint_operation_.reset(); return result;
	}
private:
	std::shared_ptr<CheckpointMutation> start_checkpoint(const PreparedArtifact& checkpoint, std::span<const PreparedArtifact> dependencies, std::uint64_t covered_sequence, bool asynchronous) {
		writable();
		if (covered_sequence != frontier_.sequence || dependencies.size() > maximum_dependencies ||
			!checkpoint.lease_ || checkpoint.lease_->owner != owner_ || frontier_.generation == std::numeric_limits<std::uint64_t>::max()) {
			throw std::invalid_argument("stale checkpoint frontier, foreign preparation, or generation limit");
		}
		Frontier next = frontier_; next.version = 2; ++next.generation;
		next.journal_identity = detail::random_identity(); next.base_sequence = covered_sequence;
		next.offset = file_header_v2_size; next.checkpoint = checkpoint.descriptor(); next.dependencies.clear();
		for (const auto& dependency : dependencies) {
			if (!dependency.lease_ || dependency.lease_->owner != owner_ || dependency.descriptor().identity == checkpoint.descriptor().identity ||
				std::find_if(next.dependencies.begin(), next.dependencies.end(), [&](const auto& previous) {
					return previous.identity == dependency.descriptor().identity;
				}) != next.dependencies.end()) { throw std::invalid_argument("foreign or duplicate checkpoint dependency"); }
			next.dependencies.push_back(dependency.descriptor());
		}
		if (asynchronous && !io_lifetime_) { throw std::logic_error("completion checkpoint publication requires owned IO"); }
		if (owner_->mutation_sequence == std::numeric_limits<std::uint64_t>::max()) { throw std::overflow_error("storage operation sequence exhausted"); }
		validate_artifact_bound(*next.checkpoint);
		for (const auto& descriptor : next.dependencies) {
			validate_artifact_bound(descriptor);
		}
		std::vector<PreparedArtifact> retained; retained.reserve(dependencies.size() + 1); retained.push_back(checkpoint);
		for (const auto& dependency : dependencies) { retained.push_back(dependency); }
		CheckpointTarget target{next, next};
		if (shared()) {
			if (!asynchronous) { throw std::logic_error("a shared journal publishes through its turn driver"); }
			// Condition 25: the artifacts are sealed, and the record's turn orders them ahead of it (enqueue_turn).
			auto operation = std::shared_ptr<CheckpointMutation>(new CheckpointMutation(owned_backend(), owner_, std::move(retained),
				{owner_->mutation_identity, owner_->mutation_sequence + 1, 1}, CheckpointMutation::Turn{}));
			// covered_sequence is the frontier and no mutation is pending, so every batch record is in it.
			const auto covers = record_sequence_;
			turn_record_ = TurnRecord{group_, ++record_sequence_, TurnRecordKind::Checkpoint, encode_manifest(next), covers};
			checkpoint_target_.emplace(std::move(target)); checkpoint_operation_ = operation; ++owner_->mutation_sequence; return operation;
		}
		auto backend = io_lifetime_ ? io_lifetime_ : std::shared_ptr<IO>(&io_, [](IO*) {});
		auto operation = std::shared_ptr<CheckpointMutation>(new CheckpointMutation(std::move(backend), owner_, data_name(next), file_header(next), encode_manifest(next), std::move(retained), {owner_->mutation_identity, owner_->mutation_sequence + 1, 1}));
		checkpoint_target_.emplace(std::move(target)); checkpoint_operation_ = operation; ++owner_->mutation_sequence; return operation;
	}

private:
	static IO& owned_io(const std::shared_ptr<IO>& io) {
		if (!io) { throw std::invalid_argument("null owned journal IO"); } return *io;
	}
	static std::string data_name(const Frontier& frontier) {
		return frontier.version == 1 ? detail::generation_name(frontier.generation) : "generation-" + detail::hexadecimal(frontier.journal_identity);
	}
	static constexpr std::string_view manifest_name = "manifest";
	static constexpr std::string_view owner_lock_name = "owner.lock";
	static constexpr std::uint64_t manifest_magic = 0x31434d4a5a4e524bull; // KRNZJMC1
	static constexpr std::uint64_t file_magic = 0x314154444a5a4e4bull;     // KNZJDTA1
	static constexpr std::uint64_t manifest_v2_magic = 0x32434d4a5a4e524bull; // KRNZJMC2
	static constexpr std::uint64_t file_v2_magic = 0x324154444a5a4e4bull;
	static constexpr std::uint32_t batch_magic = 0x3142544bu;             // KTB1
	// Each family's window (docs/mechanisms/compatibility.md): version 1 is generation 1's
	// manifest and data file, version 2 a checkpoint generation's.
	static constexpr Format manifest_format{"KRNZJMC", 1, 1, 2}, file_format{"KNZJDTA", 1, 1, 2}, batch_format{"KTB", 1, 1, 1};
	// Each manifest's least size, with no closed hard state; it adds the closed state's bytes.
	static constexpr std::size_t manifest_size = 56, file_header_size = 28, batch_header_size = 24;
	static constexpr std::size_t manifest_v2_size = 112, file_header_v2_size = 60, maximum_dependencies = 8;
	// Only a shared group's record carries a closed hard state: an owned manifest file never does.
	static constexpr std::size_t maximum_owned_manifest_size = manifest_v2_size + maximum_dependencies * 28;
	static constexpr std::size_t maximum_manifest_size = maximum_owned_manifest_size + maximum_closed;
	static constexpr std::size_t judged_manifest_size = 64 * 1024;  // the largest manifest file read to judge its version
	std::optional<std::shared_ptr<ArtifactOpen>> start_artifact_open(const PreparedArtifact& artifact, bool asynchronous) {
		available();
		if (!artifact.lease_ || artifact.lease_->owner != owner_) { throw std::invalid_argument("foreign or moved artifact preparation"); }
		validate_artifact_bound(artifact.descriptor());
		if (owner_->verification_handles >= detail::maximum_verification_handles) { return std::nullopt; }
		if (asynchronous && !owner_->io_lifetime) { throw std::logic_error("completion metadata open requires owned IO"); }
		auto lease = std::make_shared<detail::VerificationLease>(owner_);
		return std::shared_ptr<ArtifactOpen>(new ArtifactOpen(io_, owner_, frontier_.identity, artifact.descriptor(), std::move(lease), asynchronous));
	}
	std::optional<std::shared_ptr<ArtifactOpen>> start_published_open(const PublishedArtifactSelection& selection, bool asynchronous) {
		available();
		if (selection.owner_.lock() != owner_) { throw std::invalid_argument("foreign, expired or moved publication selection"); }
		if (selection.identity_ != frontier_.identity || selection.generation_ != frontier_.generation ||
			selection.journal_identity_ != frontier_.journal_identity || selection.base_sequence_ != frontier_.base_sequence ||
			!frontier_.checkpoint || selection.checkpoint_ != *frontier_.checkpoint ||
			selection.index_ >= frontier_.dependencies.size() || selection.dependency_ != frontier_.dependencies[selection.index_]) {
			return std::nullopt;
		}
		if (owner_->verification_handles >= detail::maximum_verification_handles) { return std::nullopt; }
		if (asynchronous && !owner_->io_lifetime) { throw std::logic_error("completion metadata open requires owned IO"); }
		validate_artifact_bound(selection.dependency_);
		auto lease = std::make_shared<detail::VerificationLease>(owner_);
		return std::shared_ptr<ArtifactOpen>(new ArtifactOpen(io_, owner_, frontier_.identity, selection.dependency_, std::move(lease), asynchronous));
	}

	static constexpr std::uint64_t maximum_offset = std::numeric_limits<std::int64_t>::max();

	static bool hexadecimal_name(std::string_view name, std::string_view prefix, std::size_t digits) {
		if (!name.starts_with(prefix) || name.size() != prefix.size() + digits) { return false; }
		name.remove_prefix(prefix.size());
		return std::all_of(name.begin(), name.end(), [](unsigned char byte) { return (byte >= '0' && byte <= '9') || (byte >= 'a' && byte <= 'f'); });
	}
	static bool reclaim_artifact_name(std::string_view name) { return hexadecimal_name(name, "artifact-", 32); }
	static bool reclaim_name(std::string_view name) {
		return name == "journal-0000000000000001" || hexadecimal_name(name, "generation-", 32) ||
			hexadecimal_name(name, "artifact-", 32) || hexadecimal_name(name, "manifest.pending-", 32);
	}
	std::shared_ptr<ReclaimMutation> start_reclaim(std::size_t budget, bool asynchronous) {
		writable();
		if (!budget || budget > 4096) { throw std::invalid_argument("invalid reclamation scan budget"); }
		if (asynchronous && !owner_->io_lifetime) { throw std::logic_error("completion reclamation requires owned IO"); }
		std::vector<std::string> roots{std::string(owner_lock_name)};
		if (!shared()) { roots.push_back(std::string(manifest_name)); roots.push_back(data_name(frontier_)); }
		if (frontier_.checkpoint) { roots.push_back(artifact_name(*frontier_.checkpoint)); }
		for (const auto& artifact : frontier_.dependencies) { roots.push_back(artifact_name(artifact)); }
		auto io = owner_->io_lifetime ? owner_->io_lifetime : std::shared_ptr<IO>(&io_, [](IO*) {});
		auto operation = std::shared_ptr<ReclaimMutation>(new ReclaimMutation(std::move(io), owner_, frontier_.identity,
			reclaim_cursor_, std::move(roots), budget, maximum_owned_manifest_size, shared() ? reclaim_artifact_name : reclaim_name, reclaim_header_extent, owned_candidate_bytes));
		reclaim_job_ = operation; return operation;
	}
	static std::size_t reclaim_header_extent(std::string_view name, std::uint64_t length) {
		if (name.starts_with("manifest.pending-")) {
			return length >= manifest_size && length <= maximum_owned_manifest_size ? static_cast<std::size_t>(length) : 0;
		}
		if (name.starts_with("artifact-")) { return length >= 8 ? static_cast<std::size_t>(std::min<std::uint64_t>(length, detail::artifact_v1_header_size)) : 0; }
		auto size = name.starts_with("generation-") ? file_header_v2_size : file_header_size;
		return length >= size ? size : 0;
	}
	static bool owned_candidate_bytes(Identity identity, std::string_view name, std::uint64_t length, std::string_view raw) {
		try {
			if (name.starts_with("manifest.pending-")) { return decode_manifest(raw).identity == identity; }
			if (name.starts_with("artifact-")) {
				if (raw.size() < 8) { return false; } auto version = raw;
				if (get64(version) == detail::artifact_v2_magic) {
					if (raw.size() < detail::artifact_ownership_size) { return false; }
					auto prefix = raw.substr(0, detail::artifact_ownership_size);
					if (crc32c(prefix.substr(0, 40)) != checksum_at_end(prefix)) { return false; }
					prefix.remove_prefix(8);
					if (prefix.substr(0, 16) != std::string_view(identity.data(), 16)) { return false; }
					prefix.remove_prefix(16); Identity id{}; std::copy_n(prefix.begin(), id.size(), id.begin());
					return name == "artifact-" + detail::hexadecimal(id);
				}
			}
			auto size = name.starts_with("artifact-") ? detail::artifact_v1_header_size : (name.starts_with("generation-") ? file_header_v2_size : file_header_size);
			if (raw.size() < size) { return false; } auto bytes = raw.substr(0, size);
			if (crc32c(bytes.substr(0, size - 4)) != checksum_at_end(bytes)) { return false; }
			auto magic = get64(bytes);
			if (bytes.substr(0, identity.size()) != std::string_view(identity.data(), identity.size())) { return false; }
			bytes.remove_prefix(identity.size());
			if (name.starts_with("artifact-")) {
				Identity id{}; std::copy_n(bytes.begin(), id.size(), id.begin()); bytes.remove_prefix(id.size()); auto payload = get64(bytes);
				return magic == detail::artifact_magic && name == "artifact-" + detail::hexadecimal(id) && payload <= maximum_offset - detail::artifact_v1_header_size && length == detail::artifact_v1_header_size + payload;
			}
			if (name.starts_with("generation-")) {
				Identity id{}; std::copy_n(bytes.begin(), id.size(), id.begin()); bytes.remove_prefix(id.size());
				return magic == file_v2_magic && name == "generation-" + detail::hexadecimal(id) && get64(bytes) >= 2;
			}
			return magic == file_magic && name == "journal-0000000000000001";
		} catch (const Corruption&) { return false; } catch (const Unsupported&) { return false; }  // not provably this journal's
	}
	std::shared_ptr<IO> owned_backend() const { return io_lifetime_ ? io_lifetime_ : std::shared_ptr<IO>(&io_, [](IO*) {}); }
	// create: the group's first record names its identity, so a group recovers before its first
	// checkpoint; it rides the turn of the group's first batch. A group whose first turn was
	// lost is created again, as a new incarnation. found stages nothing: its first publication
	// is the first record, staged as create's is, after the retired floor and covering nothing.
	Frontier create_shared(Identity identity, std::uint64_t sequence, bool founding) {
		try {
			hold_ = host_->hold(group_);
			host_->create_group(group_, founding);
			owner_->lock = io_.acquire_owner(false);
			frontier_ = Frontier{}; frontier_.identity = identity; frontier_.sequence = frontier_.base_sequence = sequence;
			record_sequence_ = turns_->retired(group_);  // past a deleted incarnation's (Host::delete_group)
			founding_ = founding;
			if (!founding_) {
				const auto covers = record_sequence_;  // the group's first record: nothing before it
				turns_->stage(TurnRecord{group_, ++record_sequence_, TurnRecordKind::Checkpoint, encode_manifest(frontier_), covers});
			}
			ready_ = true;
			return frontier_;
		} catch (...) { owner_->failed = true; throw; }
	}
	// The group's records start at its latest checkpoint record; each batch after it is
	// the checkpoint's sequence plus its distance from the checkpoint record. They are the ones
	// the host's open recovered, or, for a group an earlier Store of this host held, the log's
	// live records read back by position (TurnLog::live).
	// A group the table holds closed, or one reopened before its first record became durable,
	// starts from the table's checkpoint record: no turn log is read, and that record is staged
	// again as the group's first, so its loop holds the group again. Every judge (admit, the
	// checkpoint's restore) runs before the reopen changes the table (docs/mechanisms/compatibility.md).
	template <class Replay, class Restore, class Admit>
	Frontier recover_shared(Replay& replay, Restore& restore, Admit& admit) {
		try {
			hold_ = host_->hold(group_);
			const auto status = host_->status(group_);
			if (status == GroupStatus::lost) { throw Corruption("the turn log lost this group"); }
			// A Store holds its group through its latest checkpoint record, which a bounded group's
			// log lost: no record after the bound is one (Host::open would have cleared the bound).
			if (status == GroupStatus::bounded) { host_->lose(group_); throw Corruption("the turn log lost this group"); }
			if (status == GroupStatus::none) { throw Corruption("the group has no checkpoint record"); }
			// Neither recovered at the host's open nor closed into the table: held and released here.
			const bool released = !turns_->has_group(group_) && turns_->holds(group_);
			std::vector<TurnRecord> live;
			if (released) { live = turns_->live(group_); }
			if (!turns_->has_group(group_) && !released) {
				const auto entry = host_->entry(group_);
				admit(std::as_const(frontier_ = decode_manifest(entry->manifest)));
				owner_->lock = io_.acquire_owner(false);
				restore_checkpoint(entry->manifest, restore);
				if (status == GroupStatus::closed) { host_->reopen_group(group_); }
				// The table's record covers through its base; it follows what the closed incarnation retired.
				record_sequence_ = std::max(entry->base, turns_->retired(group_));
				turns_->stage(TurnRecord{group_, ++record_sequence_, TurnRecordKind::Checkpoint, entry->manifest, entry->base});
				host_->attach(group_); ready_ = true;
				return frontier_;
			}
			const auto& records = released ? live : turns_->records(group_);
			if (records.empty() || records.front().kind != TurnRecordKind::Checkpoint) { throw Corruption("the group has no checkpoint record"); }
			admit(std::as_const(frontier_ = decode_manifest(records.front().payload)));
			owner_->lock = io_.acquire_owner(false);
			restore_checkpoint(records.front().payload, restore);
			const auto base = records.front().sequence;
			for (std::size_t i = 1; i < records.size(); ++i) {
				const auto& record = records[i];
				if (record.kind != TurnRecordKind::Batch || record.sequence != base + i) { throw Corruption("unexpected record after the checkpoint record"); }
				if (record.payload.size() > maximum_batch_) { throw Corruption("invalid durable batch length"); }
				replay(frontier_.sequence + 1, std::string_view(record.payload));
				++frontier_.sequence;
			}
			record_sequence_ = records.back().sequence;
			turns_->release(group_); host_->attach(group_);
			ready_ = true;
			return frontier_;
		} catch (...) { owner_->failed = true; throw; }
	}
	template <class Restore> void restore_checkpoint(std::string_view record, Restore& restore) {
		frontier_ = decode_manifest(record);
		// A closed hard state supersedes the batches between the checkpoint and the record.
		if (frontier_.sequence != frontier_.base_sequence && frontier_.closed.empty()) { throw Corruption("checkpoint record covers an unaligned sequence"); }
		if (frontier_.checkpoint) {
			validate_artifact_bound(*frontier_.checkpoint);
			ArtifactReader checkpoint(io_, owner_, frontier_.identity, *frontier_.checkpoint);
			std::vector<ArtifactReader> dependencies;
			for (const auto& descriptor : frontier_.dependencies) {
				validate_artifact_bound(descriptor);
				dependencies.push_back(ArtifactReader(io_, owner_, frontier_.identity, descriptor));
			}
			restore(frontier_, checkpoint, std::span<ArtifactReader>(dependencies));
		}
	}
	void unused() const {
		if (owner_->lock || ready_ || owner_->failed) { throw std::logic_error("journal already initialized or fenced"); }
	}
	void available() const { if (!ready_ || owner_->failed) { throw std::logic_error("journal unavailable"); } }
	void writable() const {
		available(); if (owner_->mutation_active) { throw std::logic_error("journal mutation is pending"); }
	}
	void validate_artifact_bound(const ArtifactDescriptor& artifact) const {
		if (artifact.length > maximum_artifact_) { throw Corruption("checkpoint artifact exceeds configured bound"); }
	}
	// A batch header's CRC covers its fields, its data file header's CRC (`seal`) and its own
	// offset: a header verifies only where its append wrote it, never inside a payload.
	static std::uint32_t batch_header_checksum(std::uint32_t seal, std::uint64_t offset, std::string_view fields) {
		std::string bound;
		put32(bound, seal); put64(bound, offset); bound.append(fields.substr(0, batch_header_size - 4));
		return crc32c(bound);
	}
	static std::string batch_header(std::uint32_t seal, std::uint64_t offset, std::uint64_t sequence, std::string_view payload) {
		std::string header;
		put32(header, batch_magic); put32(header, static_cast<std::uint32_t>(payload.size())); put64(header, sequence); put32(header, crc32c(payload));
		put32(header, batch_header_checksum(seal, offset, header));
		return header;
	}
	// A header verifies at any version of its family: its check is frozen with the magic
	// (docs/mechanisms/compatibility.md), so a sealed one of another version is judged, never torn.
	static bool header_verifies(std::uint32_t seal, std::uint64_t offset, std::string_view header) {
		return batch_format.version(header) && batch_header_checksum(seal, offset, header) == checksum_at_end(header);
	}
	// The end of the whole batch at `offset`, the one after `sequence`, its payload in `payload`;
	// zero when no whole batch is there. A header that verifies with another sequence, or a length
	// past the bound, is Corruption: only damage or a foreign writer leaves it.
	std::uint64_t read_batch(File& file, std::uint64_t size, std::uint32_t seal, std::uint64_t offset, std::uint64_t sequence, std::string& payload) const {
		if (size < offset || size - offset < batch_header_size) { return 0; }
		std::array<char, batch_header_size> raw{};
		read_all(file, offset, raw);
		std::string_view header(raw.data(), raw.size());
		if (!header_verifies(seal, offset, header)) { return 0; }
		judge(batch_format, header);
		header.remove_prefix(4);
		const auto length = get32(header);
		if (sequence == std::numeric_limits<std::uint64_t>::max() || get64(header) != sequence + 1) { throw Corruption("batch sequence mismatch"); }
		if (length > maximum_batch_) { throw Corruption("invalid durable batch length"); }
		const auto checksum = get32(header);
		if (size - offset - batch_header_size < length) { return 0; }
		payload.resize(length);
		read_all(file, offset + batch_header_size, std::span<char>(payload.data(), payload.size()));
		return crc32c(payload) == checksum ? offset + batch_header_size + length : 0;
	}
	// Whether a batch header verifies at any offset from `from`: an append wrote it after the batch
	// that ends the log, so that batch was whole once (one append is in flight at a time).
	static bool later_header(File& file, std::uint64_t size, std::uint32_t seal, std::uint64_t from) {
		constexpr std::size_t window = 64 * 1024;
		std::string bytes;
		for (auto at = from; at <= size && size - at >= batch_header_size; at += window) {
			bytes.resize(static_cast<std::size_t>(std::min<std::uint64_t>(window + batch_header_size - 1, size - at)));
			read_all(file, at, std::span<char>(bytes.data(), bytes.size()));
			for (std::size_t i = 0; i < window && i + batch_header_size <= bytes.size(); ++i) {
				const auto header = std::string_view(bytes).substr(i, batch_header_size);
				if (header_verifies(seal, at + i, header)) { judge(batch_format, header); return true; }
			}
		}
		return false;
	}
	static std::uint32_t checksum_at_end(std::string_view bytes) {
		bytes.remove_prefix(bytes.size() - 4);
		return get32(bytes);
	}
	static std::string file_header(const Frontier& frontier) {
		std::string result;
		put64(result, frontier.version == 1 ? file_magic : file_v2_magic);
		result.append(frontier.identity.data(), frontier.identity.size());
		if (frontier.version == 2) {
			result.append(frontier.journal_identity.data(), frontier.journal_identity.size());
			put64(result, frontier.generation); put64(result, frontier.base_sequence);
		}
		put32(result, crc32c(result));
		return result;
	}
	static std::string encode_manifest(const Frontier& frontier) {
		std::string result;
		put64(result, frontier.version == 1 ? manifest_magic : manifest_v2_magic);
		result.append(frontier.identity.data(), frontier.identity.size());
		put64(result, frontier.generation);
		put64(result, frontier.offset);
		put64(result, frontier.sequence);
		if (frontier.version == 2) {
			put64(result, frontier.base_sequence);
			result.append(frontier.journal_identity.data(), frontier.journal_identity.size());
			encode_artifact(result, *frontier.checkpoint);
			put32(result, static_cast<std::uint32_t>(frontier.dependencies.size()));
			for (const auto& artifact : frontier.dependencies) { encode_artifact(result, artifact); }
		}
		put32(result, static_cast<std::uint32_t>(frontier.closed.size())); result += frontier.closed;
		put32(result, crc32c(result));
		return result;
	}
	// The CRC-32C at a manifest's end seals its magic at any version and size: a sealed manifest of
	// another version is unsupported (docs/mechanisms/compatibility.md).
	static void judge_manifest(std::string_view bytes) {
		if (bytes.size() >= manifest_format.size() + 4 && crc32c(bytes.substr(0, bytes.size() - 4)) == checksum_at_end(bytes)) { judge(manifest_format, bytes); }
	}
	static Frontier decode_manifest(std::string_view bytes) {
		// The decoder checks its own length: a shared group's record reaches it unchecked.
		judge_manifest(bytes);
		if (bytes.size() < manifest_size || bytes.size() > maximum_manifest_size) { throw Corruption("invalid manifest size"); }
		if (crc32c(bytes.substr(0, bytes.size() - 4)) != checksum_at_end(bytes)) { throw Corruption("manifest checksum mismatch"); }
		auto length = bytes.size(); auto magic = get64(bytes);
		if ((magic != manifest_magic && magic != manifest_v2_magic) || (magic == manifest_v2_magic && length < manifest_v2_size)) {
			throw Corruption("unsupported journal manifest");
		}
		Frontier result;
		for (char& byte : result.identity) { byte = bytes.front(); bytes.remove_prefix(1); }
		result.generation = get64(bytes);
		result.offset = get64(bytes);
		result.sequence = get64(bytes);
		if (magic == manifest_v2_magic) {
			result.version = 2; result.base_sequence = get64(bytes);
			for (char& byte : result.journal_identity) { byte = bytes.front(); bytes.remove_prefix(1); }
			result.checkpoint = decode_artifact(bytes); auto count = get32(bytes);
			if (count > maximum_dependencies || bytes.size() < std::uint64_t(count) * 28 + 8) { throw Corruption("invalid checkpoint dependency count"); }
			for (std::uint32_t i = 0; i < count; ++i) {
				auto artifact = decode_artifact(bytes);
				if (artifact.identity == result.checkpoint->identity || std::find_if(result.dependencies.begin(), result.dependencies.end(), [&](const auto& previous) {
					return previous.identity == artifact.identity;
				}) != result.dependencies.end()) { throw Corruption("duplicate checkpoint artifact"); }
				result.dependencies.push_back(artifact);
			}
		}
		auto closed = get32(bytes);
		if (closed > maximum_closed || bytes.size() != std::uint64_t(closed) + 4) { throw Corruption("invalid closed hard state length"); }
		result.closed.assign(bytes.substr(0, closed));
		if ((result.version == 1 && result.generation != 1) || (result.version == 2 && result.generation < 2) ||
			result.offset < (result.version == 1 ? file_header_size : file_header_v2_size) || result.offset > maximum_offset ||
			result.sequence < result.base_sequence) {
			throw Corruption("unsupported generation or invalid durable offset");
		}
		return result;
	}
	static void encode_artifact(std::string& bytes, ArtifactDescriptor artifact) {
		bytes.append(artifact.identity.data(), artifact.identity.size()); put64(bytes, artifact.length); put32(bytes, artifact.checksum);
	}
	static ArtifactDescriptor decode_artifact(std::string_view& bytes) {
		if (bytes.size() < 28) { throw Corruption("truncated checkpoint descriptor"); }
		ArtifactDescriptor artifact;
		for (char& byte : artifact.identity) { byte = bytes.front(); bytes.remove_prefix(1); }
		artifact.length = get64(bytes); artifact.checksum = get32(bytes); return artifact;
	}
	static void read_all(File& file, std::uint64_t offset, std::span<char> bytes) {
		detail::read_all(file, offset, bytes);
	}
	static void write_all(File& file, std::uint64_t offset, std::string_view bytes) {
		detail::write_all(file, offset, bytes);
	}
	void publish(const Frontier& next) {
		// Exclusive creation plus a random suffix leaves interrupted publication
		// artifacts harmless. Automatic orphan cleanup is intentionally separate.
		detail::PublicationSteps operation(encode_manifest(next));
		while (!operation.done()) { operation.complete(detail::execute_primitive(io_, operation.request())); }
	}

	IO& io_;
	std::shared_ptr<IO> io_lifetime_;
	std::size_t maximum_batch_;
	std::uint64_t maximum_artifact_;
	// Data closes before the stable owner lock is released.
	std::shared_ptr<detail::OwnerSession> owner_ = std::make_shared<detail::OwnerSession>();
	std::shared_ptr<File> data_;
	struct CheckpointTarget { Frontier selected, returned; };
	std::weak_ptr<CheckpointMutation> checkpoint_operation_;
	std::optional<CheckpointTarget> checkpoint_target_;
	std::weak_ptr<AppendMutation> append_operation_;
	std::optional<Frontier> append_target_;
	bool unacknowledged_ = false;  // an owned append's bytes are in the data file, not yet acknowledged
	bool cut_tail_ = false;  // the owned recovery left a torn tail for the session's first append to cut
	Frontier frontier_;
	std::shared_ptr<DirectoryCursor> reclaim_cursor_;
	std::weak_ptr<ReclaimMutation> reclaim_job_;
	Host* host_ = nullptr;
	TurnDriver* turns_ = nullptr;
	std::uint64_t group_ = 0, record_sequence_ = 0;
	std::optional<TurnRecord> turn_record_;  // staged by start_append or start_checkpoint
	std::unique_ptr<Host::Hold> hold_;  // a shared group's, from create, found or recover until close or the journal's end
	bool ready_ = false;
	bool founding_ = false;  // found, until its first publication is staged
	bool founded_ = false;  // the founding's publication staged, until it settles
};

} // namespace kronuz::journal
