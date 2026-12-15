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

#include "journal.h"
#include "admission.h"

namespace kronuz::journal {

enum class ArtifactPart { Application, Bundle };
class Store;
class StoreAppend;
class AppendReservation {
public:
	AppendReservation(AppendReservation&&) noexcept = default;
	AppendReservation& operator=(AppendReservation&&) noexcept = default;
	AppendReservation(const AppendReservation&) = delete;
	AppendReservation& operator=(const AppendReservation&) = delete;
private:
	friend class Store;
	friend class StoreAppend;
	AppendReservation(std::shared_ptr<char> owner, StoragePermit permit, std::size_t bound)
		: owner_(std::move(owner)), permit_(std::move(permit)), bound_(bound) {}
	std::shared_ptr<char> owner_;
	StoragePermit permit_;
	std::size_t bound_;
};
class ReplacementId {
public:
	ReplacementId(const ReplacementId&) = default;
	ReplacementId& operator=(const ReplacementId&) = default;
private:
	friend class Store;
	ReplacementId(std::shared_ptr<char> owner, std::uint64_t token) : owner_(std::move(owner)), token_(token) {}
	std::shared_ptr<char> owner_;
	std::uint64_t token_;
};

// An admitted append owns its accounting permit through every suspension.
// Only the storage owner applies completions and settles the final frontier.
class StoreAppend final : public IOOperation {
public:
	~StoreAppend() override {
		if (started_ && !finished_) { journal_->fence_storage(); }
	}
	const MutationRequest& request() const override { return append_->request(); }
	void submitted() override {
		if (finished_ || append_->in_flight()) { throw std::logic_error("store append cannot submit"); }
		if (!started_) { reservation_.permit_.mark_started(); started_ = true; }
		append_->submitted();
	}
	bool complete(MutationCompletion completion) noexcept override {
		if (!append_->complete(std::move(completion))) { return false; }
		if (append_->done()) {
			try {
				append_->result();
				result_ = journal_->finish_append(append_);
				reservation_.permit_.settle(plan_.added); reservation_.owner_.reset();
			} catch (...) {
				error_ = std::current_exception(); journal_->fence_storage(); reservation_.permit_.abandon();
			}
			finished_ = true;
		}
		return true;
	}
	bool done() const noexcept override { return finished_; }
	bool in_flight() const noexcept override { return append_->in_flight(); }
	IO& io() const noexcept override { return append_->io(); }
	const Frontier& result() const {
		if (!finished_) { throw std::logic_error("store append has not completed"); }
		if (error_) { std::rethrow_exception(error_); }
		return *result_;
	}
private:
	friend class Store;
	StoreAppend(std::shared_ptr<Journal> journal, std::shared_ptr<AppendMutation> append,
		AppendReservation&& reservation, MutationPlan plan)
		: journal_(std::move(journal)), append_(std::move(append)), reservation_(std::move(reservation)), plan_(plan) {}
	std::shared_ptr<Journal> journal_;
	std::shared_ptr<AppendMutation> append_;
	AppendReservation reservation_;
	MutationPlan plan_;
	std::optional<Frontier> result_;
	std::exception_ptr error_;
	bool started_ = false, finished_ = false;
};

namespace detail {
struct StoreReplacement {
	StoreReplacement(StoragePermit value, std::uint64_t identity, std::uint64_t app, std::uint64_t bundle)
		: permit(std::move(value)), token(identity), caps{app, bundle} {}
	void dispose_known(Journal& journal) {
		if (disposed) { return; }
		StorageResources staged;
		for (unsigned index = 0; index < 2; ++index) {
			if (created[index]) { staged = resources_add(staged, journal.artifact_footprint(lengths[index])); }
		}
		builder.reset(); prepared[0].reset(); prepared[1].reset();
		if (created[0] || created[1]) { permit->settle(staged); }
		permit.reset(); disposed = true;
	}
	std::optional<StoragePermit> permit;
	std::uint64_t token, active_job = 0, next_job = 0;
	std::array<std::uint64_t, 2> caps, lengths{};
	std::array<bool, 2> created{};
	unsigned active = 0;
	std::optional<ArtifactBuilder> builder;
	std::array<std::optional<PreparedArtifact>, 2> prepared;
	bool detached = false, disposed = false;
};
class ReplacementJobLease {
public:
	explicit ReplacementJobLease(std::shared_ptr<StoreReplacement> cycle) : cycle_(std::move(cycle)) {
		if (cycle_->active_job || cycle_->detached || cycle_->disposed) { throw std::logic_error("replacement job unavailable"); }
		if (cycle_->next_job == std::numeric_limits<std::uint64_t>::max()) { throw std::overflow_error("replacement job sequence exhausted"); }
		token_ = ++cycle_->next_job; cycle_->active_job = token_;
	}
	ReplacementJobLease(const ReplacementJobLease&) = delete;
	ReplacementJobLease& operator=(const ReplacementJobLease&) = delete;
	ReplacementJobLease(ReplacementJobLease&& other) noexcept : cycle_(std::move(other.cycle_)), token_(other.token_) {}
	~ReplacementJobLease() { release(); }
	StoreReplacement& cycle() const noexcept { return *cycle_; }
	void release() noexcept { if (cycle_ && cycle_->active_job == token_) { cycle_->active_job = 0; } }
private:
	std::shared_ptr<StoreReplacement> cycle_;
	std::uint64_t token_;
};
} // namespace detail

// One bounded artifact quantum retains its whole replacement reservation.
// Phase visibility and accounting change only on terminal owner completion.
class StoreArtifactOperation final : public IOOperation {
public:
	StoreArtifactOperation(const StoreArtifactOperation&) = delete;
	StoreArtifactOperation& operator=(const StoreArtifactOperation&) = delete;
	~StoreArtifactOperation() override {
		if (started_ && !finished_) { journal_->fence_storage(); lease_.cycle().permit->abandon(); }
		if (!finished_ && !started_ && lease_.cycle().detached) {
			try { lease_.cycle().dispose_known(*journal_); }
			catch (...) { journal_->fence_storage(); lease_.cycle().permit->abandon(); }
		}
	}
	const MutationRequest& request() const override { return operation_->request(); }
	void submitted() override {
		if (done() || in_flight()) { throw std::logic_error("replacement primitive unavailable"); }
		if (!started_) { lease_.cycle().permit->mark_started(); started_ = true; }
		operation_->submitted();
	}
	bool complete(MutationCompletion completion) noexcept override {
		if (!operation_->complete(std::move(completion))) { return false; }
		if (operation_->done()) { settle(); }
		return true;
	}
	bool done() const noexcept override { return finished_; }
	bool in_flight() const noexcept override { return operation_->in_flight(); }
	IO& io() const noexcept override { return operation_->io(); }
	void result() const {
		if (!finished_) { throw std::logic_error("replacement quantum has not completed"); }
		if (error_) { std::rethrow_exception(error_); }
	}
	ArtifactDescriptor descriptor() const {
		result();
		if (kind_ != Kind::Seal) { throw std::logic_error("replacement quantum is not sealing"); }
		return descriptor_;
	}
private:
	friend class Store;
	enum class Kind { Create, Chunk, Seal };
	StoreArtifactOperation(std::shared_ptr<Journal> journal, std::shared_ptr<detail::StoreReplacement> cycle,
		std::shared_ptr<ArtifactMutation> operation, Kind kind, unsigned index, std::size_t bytes = 0)
		: journal_(std::move(journal)), operation_(std::move(operation)), lease_(std::move(cycle)), kind_(kind), index_(index), bytes_(bytes) {
		if (operation_->done()) { settle(); } // Empty payload quantum performs no IO.
	}
	void settle() noexcept {
		auto& cycle = lease_.cycle();
		try {
			operation_->result();
			switch (kind_) {
			case Kind::Create: cycle.builder.emplace(operation_->take_builder()); cycle.active = index_; cycle.created[index_] = true; break;
			case Kind::Chunk: cycle.lengths[index_] += bytes_; break;
			case Kind::Seal:
				cycle.prepared[index_].emplace(operation_->prepared_result()); descriptor_ = cycle.prepared[index_]->descriptor(); cycle.builder.reset(); break;
			}
			if (cycle.detached) { cycle.dispose_known(*journal_); }
		} catch (...) { error_ = std::current_exception(); journal_->fence_storage(); cycle.permit->abandon(); }
		finished_ = true; lease_.release();
	}
	std::shared_ptr<Journal> journal_;
	std::shared_ptr<ArtifactMutation> operation_;
	detail::ReplacementJobLease lease_;
	Kind kind_;
	unsigned index_;
	std::size_t bytes_;
	ArtifactDescriptor descriptor_{};
	std::exception_ptr error_;
	bool started_ = false, finished_ = false;
};

// Publication remains irreversible after submission. Detached jobs finish
// the complete frontier protocol; they never become canceled preparation.
class StorePublication final : public IOOperation {
public:
	StorePublication(const StorePublication&) = delete;
	StorePublication& operator=(const StorePublication&) = delete;
	~StorePublication() override {
		if (!finished_ && (started_ || lease_.cycle().detached)) { journal_->fence_storage(); lease_.cycle().permit->abandon(); }
	}
	const MutationRequest& request() const override { return operation_->request(); }
	void submitted() override {
		if (done() || in_flight()) { throw std::logic_error("publication primitive unavailable"); }
		if (!started_) { lease_.cycle().permit->mark_started(); started_ = true; }
		operation_->submitted();
	}
	bool complete(MutationCompletion completion) noexcept override {
		if (!operation_->complete(std::move(completion))) { return false; }
		if (operation_->done()) {
			auto& cycle = lease_.cycle();
			try {
				operation_->result(); result_.emplace(journal_->finish_checkpoint(operation_));
				cycle.permit->settle(plan_.added, plan_.removed); cycle.permit.reset();
				cycle.builder.reset(); cycle.prepared[0].reset(); cycle.prepared[1].reset(); cycle.disposed = true;
			} catch (...) { error_ = std::current_exception(); journal_->fence_storage(); cycle.permit->abandon(); }
			finished_ = true; lease_.release();
		}
		return true;
	}
	bool done() const noexcept override { return finished_; }
	bool in_flight() const noexcept override { return operation_->in_flight(); }
	IO& io() const noexcept override { return operation_->io(); }
	const Frontier& result() const {
		if (!finished_) { throw std::logic_error("publication has not completed"); }
		if (error_) { std::rethrow_exception(error_); }
		return *result_;
	}
private:
	friend class Store;
	StorePublication(std::shared_ptr<Journal> journal, std::shared_ptr<detail::StoreReplacement> cycle,
		std::shared_ptr<CheckpointMutation> operation, MutationPlan plan)
		: journal_(std::move(journal)), operation_(std::move(operation)), lease_(std::move(cycle)), plan_(plan) {}
	std::shared_ptr<Journal> journal_;
	std::shared_ptr<CheckpointMutation> operation_;
	detail::ReplacementJobLease lease_;
	MutationPlan plan_;
	std::optional<Frontier> result_;
	std::exception_ptr error_;
	bool started_ = false, finished_ = false;
};

// Retain quota accounting through the final directory barrier, including
// facade retirement. Physical removal alone never refunds admission.
class StoreReclaim final : public IOOperation {
public:
	StoreReclaim(const StoreReclaim&) = delete;
	StoreReclaim& operator=(const StoreReclaim&) = delete;
	~StoreReclaim() override {
		if (started_ && !finished_) { journal_->fence_storage(); admission_->taint(); }
	}
	const MutationRequest& request() const override { return operation_->request(); }
	void submitted() override { started_ = true; operation_->submitted(); }
	bool complete(MutationCompletion completion) noexcept override {
		if (!operation_->complete(std::move(completion))) { return false; }
		if (operation_->done()) {
			try {
				auto result = journal_->finish_reclaim(operation_);
				if (result.logical_bytes_saturated) { throw std::overflow_error("reclamation credit overflow"); }
				admission_->credit_durable_reclaim({result.logical_bytes, result.removed}); result_ = result;
			} catch (...) { error_ = std::current_exception(); journal_->fence_storage(); admission_->taint(); }
			finished_ = true;
		}
		return true;
	}
	bool done() const noexcept override { return finished_; }
	bool in_flight() const noexcept override { return operation_->in_flight(); }
	IO& io() const noexcept override { return operation_->io(); }
	ReclaimStats result() const {
		if (!finished_) { throw std::logic_error("Store reclamation has not completed"); }
		if (error_) { std::rethrow_exception(error_); } return *result_;
	}
private:
	friend class Store;
	StoreReclaim(std::shared_ptr<Journal> journal, std::shared_ptr<Admission> admission, std::shared_ptr<ReclaimMutation> operation)
		: journal_(std::move(journal)), admission_(std::move(admission)), operation_(std::move(operation)) {}
	std::shared_ptr<Journal> journal_;
	std::shared_ptr<Admission> admission_;
	std::shared_ptr<ReclaimMutation> operation_;
	std::optional<ReclaimStats> result_;
	std::exception_ptr error_;
	bool started_ = false, finished_ = false;
};

// Single ordered storage executor. IO outlives Store and escaped readers and
// is used EXCLUSIVELY through Store while its session is open. No mutable
// Journal, artifact builder, or prepared handle escapes this boundary.
class Store {
public:
	Store(IO& io, AdmissionLimits limits, std::size_t maximum_batch = 64u * 1024 * 1024,
		std::uint64_t maximum_artifact = 512ull * 1024 * 1024)
		: io_(io), limits_(limits), journal_(std::make_shared<Journal>(io, maximum_batch, maximum_artifact)) {
		InventoryStats empty; empty.complete = true;
		Admission validate(empty, limits); // Reject configuration before IO.
	}
	Store(std::shared_ptr<IO> io, AdmissionLimits limits, std::size_t maximum_batch = 64u * 1024 * 1024,
		std::uint64_t maximum_artifact = 512ull * 1024 * 1024)
		: io_(owned_io(io)), limits_(limits), journal_(std::make_shared<Journal>(std::move(io), maximum_batch, maximum_artifact)) {
		InventoryStats empty; empty.complete = true;
		Admission validate(empty, limits);
	}
	// The shared backend (D11): a group of a host (host.h), its batches and checkpoint records
	// in its loop's turn log, its artifacts in the host's directory under its own names.
	// Appends and publication complete at their turn's barrier, so the host drives them
	// through the driver, never as IO. The host outlives the Store.
	Store(Host& host, std::uint64_t group, AdmissionLimits limits,
		std::size_t maximum_batch = 64u * 1024 * 1024, std::uint64_t maximum_artifact = 512ull * 1024 * 1024)
		: Store(std::make_shared<Journal>(host, group, maximum_batch, maximum_artifact), limits) {}
	Store(const Store&) = delete;
	Store& operator=(const Store&) = delete;
	bool shared() const noexcept { return journal_->shared(); }
	~Store() {
		if (replacement_ && replacement_->active_job) { replacement_->detached = true; replacement_.reset(); }
		if (replacement_ && replacement_->disposed) { replacement_.reset(); }
		if (replacement_) {
			try { cancel_replacement(ReplacementId(owner_, replacement_->token)); }
			catch (...) { fence(); replacement_.reset(); }
		}
	}
	bool fenced() const noexcept { return failed_ || journal_->fenced(); }
	void fence_storage() noexcept { fence(); }
	std::optional<AdmissionStats> accounting() const noexcept {
		if (!admission_) { return std::nullopt; }
		return admission_->stats();
	}
	InventoryStats inventory_stats() const {
		if (!inventory_) { throw std::logic_error("inventory not started"); }
		return inventory_->stats();
	}
	Frontier frontier() const { healthy(); return journal_->frontier(); }
	Frontier create(Identity identity) {
		unopened();
		if (!detail::resources_fit(Journal::bootstrap_plan().peak, limits_.hard)) {
			throw std::length_error("bootstrap exceeds storage quota");
		}
		try {
			// Trusted caller excludes external mutations during bootstrap. Reject
			// every existing name but an interrupted create's leftovers, which the
			// create takes over, before the first owned namespace change; the host's
			// table decides for a shared group.
			if (!shared()) {
				for (auto cursor = io_.scan_directory(); auto name = cursor->next();) {
					if (!Journal::create_leftover(*name)) { throw std::invalid_argument("bootstrap requires an empty directory, or an interrupted create's"); }
				}
			}
			auto result = journal_->create(identity);
			opened_ = true; inventory_.emplace(io_); return result;
		} catch (...) { fence(); throw; }
	}
	// A shared group's new incarnation whose first record is its first publication
	// (Journal::found): the frontier stands at `sequence`, and the first mutation is a
	// publication at it. Appends and close before it are refused and change nothing.
	Frontier found(Identity identity, std::uint64_t sequence) {
		unopened();
		try {
			auto result = journal_->found(identity, sequence);
			opened_ = true; inventory_.emplace(io_); return result;
		} catch (...) { fence(); throw; }
	}
	template <class Replay, class Restore> Frontier recover(Replay replay, Restore restore) {
		return recover(std::move(replay), std::move(restore), [](const Frontier&) {});
	}
	// `admit` refuses the frontier's identity before anything is read past it or written
	// (Journal::recover).
	template <class Replay, class Restore, class Admit> Frontier recover(Replay replay, Restore restore, Admit admit) {
		unopened();
		try {
			auto result = journal_->recover(std::move(replay), std::move(restore), std::move(admit));
			opened_ = true; inventory_.emplace(io_); return result;
		} catch (...) { fence(); throw; }
	}
	template <class Replay> Frontier recover(Replay replay) {
		return recover(std::move(replay), [](const Frontier&, ArtifactReader&, std::span<ArtifactReader>) {
			throw Corruption("checkpoint restore callback required");
		});
	}
	// A shared group closes (Journal::close): its replacement cycle and every mutation are
	// settled, and its last record is durable. Its checkpoint covers every batch, or `closed`, the
	// caller's closed hard state (Frontier::closed), supersedes the batches after it. Close::deferred
	// stages the table record for Host::commit_closes. The Store is done; a new one recovers the
	// group, from the host's table once the close commits.
	void close(std::string_view closed = {}, Close mode = Close::now) {
		ready();
		if (replacement_ && !replacement_->disposed) { throw std::logic_error("a replacement is pending"); }
		try { journal_->close(closed, mode); closed_ = true; } catch (...) { if (journal_->fenced()) { fence(); } throw; }
	}
	InventoryStats inventory_step(std::size_t budget = 128) {
		healthy();
		if (budget == 0 || budget > 4096) { throw std::invalid_argument("invalid inventory scan budget"); }
		if (!inventory_) { throw std::logic_error("store not recovered"); }
		if (admission_) { return inventory_->stats(); }
		try {
			auto result = inventory_->step(budget);
			if (result.ready()) { admission_ = std::make_shared<Admission>(result, limits_); }
			return result;
		} catch (...) { fence(); throw; }
	}
	std::optional<AppendReservation> reserve_append(AdmissionClass kind, std::size_t maximum_encoded_bytes) {
		ready();
		if (kind == AdmissionClass::Replacement) { throw std::invalid_argument("append requires normal or control admission"); }
		auto permit = admission_->reserve(kind, journal_->append_plan(maximum_encoded_bytes).peak);
		if (!permit) { return std::nullopt; }
		return AppendReservation(owner_, std::move(*permit), maximum_encoded_bytes);
	}
	Frontier append(AppendReservation& reservation, std::string_view bytes) {
		ready();
		if (reservation.owner_ != owner_ || bytes.size() > reservation.bound_) { throw std::invalid_argument("foreign or oversized append reservation"); }
		auto operation = start_append(std::move(reservation), bytes, false);
		try {
			drive_synchronously(*operation); return operation->result();
		} catch (...) { fence(); throw; }
	}
	std::shared_ptr<StoreAppend> begin_append(AppendReservation&& reservation, std::string_view bytes) {
		return start_append(std::move(reservation), bytes, true);
	}
	std::optional<ReplacementId> reserve_replacement(std::uint64_t application_cap, std::uint64_t bundle_cap) {
		ready(); if (replacement_ && replacement_->disposed) { replacement_.reset(); } if (replacement_) { return std::nullopt; }
		if (next_replacement_ == std::numeric_limits<std::uint64_t>::max()) { throw std::overflow_error("replacement token exhausted"); }
		std::array<std::uint64_t, 2> caps{bundle_cap, application_cap};
		auto permit = admission_->reserve(AdmissionClass::Replacement, journal_->checkpoint_plan(caps).peak);
		if (!permit) { return std::nullopt; }
		replacement_ = std::make_shared<Replacement>(std::move(*permit), ++next_replacement_, application_cap, bundle_cap);
		return ReplacementId(owner_, replacement_->token);
	}
	// Funding grows before bundle preparation, without changing the replacement identity.
	bool grow_replacement(const ReplacementId& id, std::uint64_t minimum_bundle_cap) {
		auto& cycle = replacement(id);
		if (cycle.created[1] || cycle.prepared[1] || (cycle.builder && cycle.active == 1) || !cycle.permit) {
			throw std::logic_error("replacement bundle preparation already started");
		}
		if (minimum_bundle_cap <= cycle.caps[1]) { return true; }
		std::array<std::uint64_t, 2> caps{minimum_bundle_cap, cycle.caps[0]};
		MutationPlan plan;
		try { plan = journal_->checkpoint_plan(caps); }
		catch (const std::length_error&) { return false; }
		if (!admission_->grow_replacement(*cycle.permit, plan.peak)) { return false; }
		cycle.caps[1] = minimum_bundle_cap;
		return true;
	}
	std::shared_ptr<StoreArtifactOperation> begin_artifact_operation(const ReplacementId& id, ArtifactPart part) {
		auto& cycle = replacement(id); auto index = part_index(part);
		if (cycle.builder || cycle.created[index] || (index == 1 && !cycle.prepared[0])) { throw std::logic_error("invalid artifact preparation order"); }
		auto operation = journal_->begin_artifact_preparation();
		return std::shared_ptr<StoreArtifactOperation>(new StoreArtifactOperation(journal_, replacement_, std::move(operation), StoreArtifactOperation::Kind::Create, index));
	}
	std::shared_ptr<StoreArtifactOperation> begin_write_chunk(const ReplacementId& id, std::string_view bytes) {
		auto& cycle = replacement(id);
		if (!cycle.builder) { throw std::logic_error("artifact not active"); }
		auto index = cycle.active;
		if (bytes.size() > detail::artifact_chunk_size || bytes.size() > cycle.caps[index] - cycle.lengths[index]) { throw std::length_error("replacement chunk or payload exceeds reservation"); }
		auto operation = cycle.builder->begin_append_chunk(bytes);
		return std::shared_ptr<StoreArtifactOperation>(new StoreArtifactOperation(journal_, replacement_, std::move(operation), StoreArtifactOperation::Kind::Chunk, index, bytes.size()));
	}
	std::shared_ptr<StoreArtifactOperation> begin_finish_artifact(const ReplacementId& id) {
		auto& cycle = replacement(id);
		if (!cycle.builder) { throw std::logic_error("artifact not active"); }
		auto operation = cycle.builder->begin_finish();
		return std::shared_ptr<StoreArtifactOperation>(new StoreArtifactOperation(journal_, replacement_, std::move(operation), StoreArtifactOperation::Kind::Seal, cycle.active));
	}
	void begin_artifact(const ReplacementId& id, ArtifactPart part) {
		mutation_ready();
		auto& operation = replacement(id); auto index = part_index(part);
		if (operation.builder || operation.created[index] || (index == 1 && !operation.prepared[0])) {
			throw std::logic_error("invalid artifact preparation order");
		}
		operation.permit->mark_started();
		try {
			operation.builder.emplace(journal_->prepare_artifact()); operation.active = index; operation.created[index] = true;
		} catch (...) { fence(); throw; }
	}
	void write_chunk(const ReplacementId& id, std::string_view bytes) {
		mutation_ready();
		auto& operation = replacement(id);
		if (!operation.builder) { throw std::logic_error("artifact not active"); }
		auto index = operation.active;
		if (bytes.size() > detail::artifact_chunk_size || bytes.size() > operation.caps[index] - operation.lengths[index]) {
			throw std::length_error("replacement chunk or payload exceeds reservation");
		}
		try { operation.builder->append_chunk(bytes); operation.lengths[index] += bytes.size(); }
		catch (...) { fence(); throw; }
	}
	ArtifactDescriptor finish_artifact(const ReplacementId& id) {
		mutation_ready();
		auto& operation = replacement(id);
		if (!operation.builder) { throw std::logic_error("artifact not active"); }
		try {
			auto index = operation.active; operation.prepared[index].emplace(operation.builder->finish()); operation.builder.reset();
			return operation.prepared[index]->descriptor();
		} catch (...) { fence(); throw; }
	}
	std::optional<ArtifactVerifier> begin_artifact_verification(const ReplacementId& id, ArtifactPart part) {
		auto& operation = replacement(id); auto index = part_index(part);
		if (!operation.prepared[index]) { throw std::logic_error("artifact not sealed"); }
		try { return journal_->begin_artifact_verification(*operation.prepared[index]); }
		catch (...) { if (journal_->fenced()) { fence(); } throw; }
	}
	std::optional<PublishedArtifactSelection> select_published_dependency(std::size_t index) const {
		ready(); return journal_->select_published_dependency(index);
	}
	std::optional<ArtifactVerifier> begin_published_verification(const PublishedArtifactSelection& selection) {
		ready();
		try { return journal_->begin_published_verification(selection); }
		catch (...) { if (journal_->fenced()) { fence(); } throw; }
	}
	std::optional<std::shared_ptr<ArtifactOpen>> begin_verification_open(const ReplacementId& id, ArtifactPart part) {
		auto& operation = replacement(id); auto index = part_index(part);
		if (!operation.prepared[index]) { throw std::invalid_argument("unfinished artifact part"); }
		return journal_->begin_artifact_open(*operation.prepared[index]);
	}
	std::optional<std::shared_ptr<ArtifactOpen>> begin_published_open(const PublishedArtifactSelection& selection) {
		ready(); return journal_->begin_published_open(selection);
	}
	void verify_artifact(const ReplacementId& id, ArtifactPart part) {
		auto& operation = replacement(id); auto index = part_index(part);
		if (!operation.prepared[index]) { throw std::logic_error("artifact not sealed"); }
		try { journal_->verify_artifact(*operation.prepared[index]); } catch (...) { fence(); throw; }
	}
	Frontier publish(const ReplacementId& id, std::uint64_t expected_sequence) {
		auto operation = start_publication(id, expected_sequence, false);
		try { drive_synchronously(*operation); auto result = operation->result(); replacement_.reset(); return result; }
		catch (...) { fence(); throw; }
	}
	std::shared_ptr<StorePublication> begin_publication(const ReplacementId& id, std::uint64_t expected_sequence) {
		return start_publication(id, expected_sequence, true);
	}
	void cancel_replacement(const ReplacementId& id) {
		auto& operation = replacement(id); operation.dispose_known(*journal_); replacement_.reset();
	}
	ReclaimStats reclaim_step(std::size_t budget = 128) {
		healthy(); if (!opened_) { throw std::logic_error("store not recovered"); }
		if (journal_->mutation_pending()) { throw std::logic_error("storage mutation is pending"); }
		if (!budget || budget > 4096) { throw std::invalid_argument("invalid reclamation scan budget"); }
		if (admission_) {
			auto operation = start_reclaim(budget, false);
			try { drive_synchronously(*operation); return operation->result(); } catch (...) { fence(); throw; }
		}
		inventory_.reset();
		try {
			auto result = journal_->reclaim_step(budget);
			if (result.logical_bytes_saturated) { throw std::overflow_error("reclamation credit overflow"); }
			inventory_.emplace(io_); return result;
		} catch (...) { fence(); throw; }
	}
	std::shared_ptr<StoreReclaim> begin_reclaim(std::size_t budget = 1) { return start_reclaim(budget, true); }

	// The same operations as tasks over completion's seam (async-drivers D2), on the loop that
	// owns the Store and its turn driver. `token` is the caller's: requested before the operation
	// starts, nothing starts and the call throws task::cancelled. A started operation's IO runs
	// to its end with no token, so cancellation never tears one. A shared append or publication
	// completes at its turn's barrier; cancelled while it waits, the caller is released and the
	// record is still written with its turn.
	task::task<Frontier> append(AppendReservation reservation, std::string_view bytes, completion_ref io, task::cancel_token token = {}) {
		if (token.requested()) { throw task::cancelled{}; }
		auto operation = start_append(std::move(reservation), bytes, true);
		co_await settle(operation, staged_, io, std::move(token));
		try { co_return operation->result(); } catch (...) { fence(); throw; }
	}
	task::task<Frontier> publish(ReplacementId id, std::uint64_t expected_sequence, completion_ref io, task::cancel_token token = {}) {
		if (token.requested()) { throw task::cancelled{}; }
		auto operation = start_publication(id, expected_sequence, true);
		co_await settle(operation, staged_, io, std::move(token));
		try { auto result = operation->result(); replacement_.reset(); co_return result; } catch (...) { fence(); throw; }
	}
	task::task<void> prepare_artifact(ReplacementId id, ArtifactPart part, completion_ref io, task::cancel_token token = {}) {
		if (token.requested()) { throw task::cancelled{}; }
		co_await run_artifact(begin_artifact_operation(id, part), io);
	}
	task::task<void> write_chunk(ReplacementId id, std::string_view bytes, completion_ref io, task::cancel_token token = {}) {
		if (token.requested()) { throw task::cancelled{}; }
		co_await run_artifact(begin_write_chunk(id, bytes), io);
	}
	task::task<ArtifactDescriptor> finish_artifact(ReplacementId id, completion_ref io, task::cancel_token token = {}) {
		if (token.requested()) { throw task::cancelled{}; }
		auto operation = begin_finish_artifact(id);
		co_await run_artifact(operation, io);
		co_return operation->descriptor();
	}
	task::task<ReclaimStats> reclaim_step(std::size_t budget, completion_ref io, task::cancel_token token = {}) {
		if (token.requested()) { throw task::cancelled{}; }
		if (!budget || budget > 4096) { throw std::invalid_argument("invalid reclamation scan budget"); }
		auto operation = start_reclaim(budget, true);
		std::exception_ptr error;
		try { co_await io.run(operation); } catch (...) { error = std::current_exception(); }
		if (error) { fence(); std::rethrow_exception(error); }
		try { co_return operation->result(); } catch (...) { fence(); throw; }
	}

private:
	// A shared operation waits for its turn's barrier, under the caller's token; a per-group
	// one runs its primitives through `io`.
	template <class Operation> task::task<void> settle(std::shared_ptr<Operation> operation, std::uint64_t sequence, completion_ref io, task::cancel_token token) {
		std::exception_ptr error;
		try {
			if (shared()) { co_await journal_->turns()->durable(journal_->group(), sequence, std::move(token)); }
			else { co_await io.run(operation); }
		} catch (const task::cancelled&) { throw; }
		catch (...) { error = std::current_exception(); }
		if (error) { fence(); std::rethrow_exception(error); }
	}
	task::task<void> run_artifact(std::shared_ptr<StoreArtifactOperation> operation, completion_ref io) {
		std::exception_ptr error;
		if (!operation->done()) {
			try { co_await io.run(operation); } catch (...) { error = std::current_exception(); }
		}
		if (error) { fence(); std::rethrow_exception(error); }
		try { operation->result(); } catch (...) { fence(); throw; }
	}
	static IO& owned_io(const std::shared_ptr<IO>& io) {
		if (!io) { throw std::invalid_argument("null owned store IO"); } return *io;
	}
	Store(std::shared_ptr<Journal> journal, AdmissionLimits limits) : io_(journal->io()), limits_(limits), journal_(std::move(journal)) {
		InventoryStats empty; empty.complete = true;
		Admission validate(empty, limits);
	}
	std::shared_ptr<StoreAppend> start_append(AppendReservation&& reservation, std::string_view bytes, bool asynchronous) {
		ready();
		if (reservation.owner_ != owner_ || bytes.size() > reservation.bound_) { throw std::invalid_argument("foreign or oversized append reservation"); }
		auto plan = journal_->append_plan(bytes.size());
		auto append = journal_->start_append(bytes, asynchronous);
		auto token = append->token();
		auto operation = std::shared_ptr<StoreAppend>(new StoreAppend(journal_, std::move(append), std::move(reservation), plan));
		if (shared()) { staged_ = journal_->enqueue_turn(operation, token); }
		return operation;
	}
	std::shared_ptr<StorePublication> start_publication(const ReplacementId& id, std::uint64_t expected_sequence, bool asynchronous) {
		mutation_ready(); auto& cycle = replacement(id); auto current = journal_->frontier();
		if (cycle.builder || !cycle.prepared[0] || !cycle.prepared[1] || expected_sequence != current.sequence || current.generation == std::numeric_limits<std::uint64_t>::max()) { throw std::invalid_argument("unfinished or stale replacement"); }
		std::array<std::uint64_t, 2> lengths{cycle.lengths[1], cycle.lengths[0]}; auto plan = journal_->checkpoint_plan(lengths);
		auto publication = journal_->start_checkpoint(*cycle.prepared[1], std::span<const PreparedArtifact>(&*cycle.prepared[0], 1), expected_sequence, asynchronous);
		auto token = publication->token();
		auto operation = std::shared_ptr<StorePublication>(new StorePublication(journal_, replacement_, std::move(publication), plan));
		if (shared()) { staged_ = journal_->enqueue_turn(operation, token); }
		return operation;
	}
	std::shared_ptr<StoreReclaim> start_reclaim(std::size_t budget, bool asynchronous) {
		mutation_ready();
		auto operation = journal_->start_reclaim(budget, asynchronous);
		return std::shared_ptr<StoreReclaim>(new StoreReclaim(journal_, admission_, std::move(operation)));
	}
	using Replacement = detail::StoreReplacement;
	static unsigned part_index(ArtifactPart part) {
		if (part != ArtifactPart::Application && part != ArtifactPart::Bundle) { throw std::invalid_argument("invalid artifact part"); }
		return part == ArtifactPart::Application ? 0 : 1;
	}
	Replacement& replacement(const ReplacementId& id) {
		ready();
		if (id.owner_ != owner_ || !replacement_ || id.token_ != replacement_->token || replacement_->disposed) { throw std::invalid_argument("stale or foreign replacement"); }
		if (replacement_->active_job) { throw std::logic_error("replacement quantum is pending"); }
		return *replacement_;
	}
	void unopened() const { healthy(); if (opened_) { throw std::logic_error("store already opened"); } }
	void healthy() const {
		if (closed_) { throw std::logic_error("store closed"); }
		if (fenced()) { throw std::logic_error("store fenced; close and recover"); }
	}
	void mutation_ready() const { ready(); if (journal_->mutation_pending()) { throw std::logic_error("storage mutation is pending"); } }
	void ready() const { healthy(); if (!admission_) { throw std::logic_error("storage inventory not ready"); } }
	void fence() noexcept { failed_ = true; journal_->fence_storage(); if (admission_) { admission_->taint(); } }
	IO& io_;
	AdmissionLimits limits_;
	std::shared_ptr<char> owner_ = std::make_shared<char>();
	std::shared_ptr<Journal> journal_;
	std::optional<Inventory> inventory_;
	std::shared_ptr<Admission> admission_;
	std::shared_ptr<Replacement> replacement_;
	std::uint64_t next_replacement_ = 0, staged_ = 0;  // staged_: the last record staged in the turn
	bool opened_ = false, failed_ = false, closed_ = false;
};
} // namespace kronuz::journal
