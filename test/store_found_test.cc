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

// Store::found (docs/mechanisms/group-lifetime.md, "Founding"): a shared group's new incarnation
// whose first record is its first publication. A founded group publishes a checkpoint at the
// founding sequence and reopens whole, by value; a power cut at every durable step of the path,
// each cut ended 18 ways, reopens it absent or whole, never stored without its checkpoint; a
// found of an id that exists, an append or close before the publication, and a publication at
// another sequence are refused and leave nothing; a founding released before its publication is
// absent at once; on a loop whose turn failed, a found, create, close or delete of a group is
// refused with EIO and a park parks nothing. `store_found_test [case]`.
#include "faultlab/faultfs.h"
#include "journal/store.h"
#include <algorithm>
#include <array>
#include <cerrno>
#include <functional>
#include <iostream>
#include <map>
#include <optional>
#include <set>
#include <system_error>

namespace j = kronuz::journal;
namespace fl = kronuz::faultlab;
namespace hd = kronuz::journal::host_detail;

namespace {
int checks = 0, failures = 0;
void check(bool value, const std::string& what) {
	++checks;
	if (!value) { ++failures; std::cerr << "FAIL: " << what << '\n'; }
}
const j::Identity host_identity{'F', 'O', 'U', 'N', 'D'};
const j::TurnLogOptions turn_options{16 * 1024, 1024, 1, 4, 4096};
const j::AdmissionLimits limits{{64u << 20, 4096}, {1u << 20, 8}, {8u << 20, 8}, 64, 3};
const std::uint64_t founded = 7, neighbor = 3, sequence = 41;  // the founded group's checkpoint covers 41
const std::string application = "application-41", bundle = "bundle-41";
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
// A group as a recover reads it: its frontier, its checkpoint's two artifacts, the batches after it.
struct State { j::Frontier frontier; std::string application, bundle; std::vector<std::string> batches; };

struct Node {
	fl::filesystem& disk;
	std::unique_ptr<j::Host> host;
	std::map<std::uint64_t, std::unique_ptr<j::Store>> stores;
	explicit Node(fl::filesystem& d) : disk(d), host(std::make_unique<j::Host>(host_io(d), host_identity, j::HostOptions{1, turn_options})) {}
	~Node() { stores.clear(); host.reset(); }
	void commit() { auto& turns = host->driver(0); while (!turns.idle()) { turns.commit(); } }
	j::Store& fresh(std::uint64_t group) { return *(stores[group] = std::make_unique<j::Store>(*host, group, limits)); }
	void ready(j::Store& store) { while (!store.inventory_step(64).complete) {} }
	State recover(std::uint64_t group) {
		auto& store = fresh(group);
		State state;
		state.frontier = store.recover([&](std::uint64_t, std::string_view batch) { state.batches.emplace_back(batch); },
			[&](const j::Frontier&, j::ArtifactReader& checkpoint, std::span<j::ArtifactReader> dependencies) {
				state.bundle = read(checkpoint);
				if (dependencies.size() == 1) { state.application = read(dependencies[0]); }
			});
		commit(); ready(store);
		return state;
	}
	j::Store& held(std::uint64_t group) {
		auto& store = stores[group];
		if (store) { return *store; }
		if (host->status(group) == j::GroupStatus::none) { fresh(group).create(identity(group)); commit(); ready(*stores[group]); }
		else { recover(group); }
		return *stores[group];
	}
	void append(std::uint64_t group, const std::string& batch) {
		auto& store = held(group);
		auto operation = store.begin_append(std::move(*store.reserve_append(j::AdmissionClass::Normal, batch.size())), batch);
		commit(); operation->result();
	}
	void checkpoint(std::uint64_t group, const std::string& bytes) {
		auto& store = held(group);
		auto id = store.reserve_replacement(1024, 1u << 20);
		store.begin_artifact(*id, j::ArtifactPart::Application); store.write_chunk(*id, "application"); store.finish_artifact(*id);
		store.begin_artifact(*id, j::ArtifactPart::Bundle); store.write_chunk(*id, bytes); store.finish_artifact(*id);
		auto publication = store.begin_publication(*id, store.frontier().sequence);
		commit(); publication->result();
	}
	std::set<std::string> artifacts(std::uint64_t group) {
		std::set<std::string> names;
		for (const auto& name : disk.list("host")) { if (name.starts_with(hd::group_prefix(group))) { names.insert(name); } }
		return names;
	}
};

// Founds `founded` at `sequence`, as consensus re-founds a group from a capture: the loop runs its
// turns while the application artifact is written, a neighbor's batch commits between the two
// artifacts, and the publication's turn is the founded group's first.
// `phase` names each step as it ends (the trace case).
j::Frontier found(Node& node, const std::function<void(const char*)>& phase = [](const char*) {}, bool neighbor_turn = true) {
	auto& store = node.fresh(founded);
	store.found(identity(founded), sequence);
	node.commit();
	node.ready(store);
	phase("found");
	auto id = store.reserve_replacement(1024, 1u << 20);
	store.begin_artifact(*id, j::ArtifactPart::Application); store.write_chunk(*id, application); store.finish_artifact(*id);
	node.commit();
	phase("application artifact");
	if (neighbor_turn) { node.append(neighbor, "neighbor"); }
	phase("neighbor's batch");
	store.begin_artifact(*id, j::ArtifactPart::Bundle); store.write_chunk(*id, bundle); store.finish_artifact(*id);
	node.commit();
	phase("bundle artifact");
	auto publication = store.begin_publication(*id, sequence);
	node.commit();
	phase("publication's turn");
	return publication->result();
}
// Whole: the founded identity, at the founding sequence, its checkpoint's artifacts by value, no batch.
bool whole(const State& state) {
	return state.frontier.identity == identity(founded) && state.frontier.sequence == sequence && state.frontier.base_sequence == sequence &&
		state.frontier.checkpoint && state.frontier.dependencies.size() == 1 && state.frontier.closed.empty() &&
		state.application == application && state.bundle == bundle && state.batches.empty();
}
std::string describe(const State& state) {
	return "identity " + std::string(state.frontier.identity == identity(founded) ? "founded" : "other") + ", sequence " + std::to_string(state.frontier.sequence) +
		", base " + std::to_string(state.frontier.base_sequence) + ", checkpoint " + (state.frontier.checkpoint ? "yes" : "no") +
		", application '" + state.application + "', bundle '" + state.bundle + "', " + std::to_string(state.batches.size()) + " batches";
}

// A1: the founded group reopens whole, by value: in the same host once released, and after the
// host reopens; its first record is the publication, at the founding sequence.
void founded_whole() {
	fl::filesystem disk;
	{
		Node node(disk);
		node.append(neighbor, "seed");
		const auto staged_before = node.host->driver(0).sequence(founded);
		const auto result = found(node);
		check(staged_before == 0 && node.host->driver(0).sequence(founded) == 1, "the publication is the founded group's first record");
		check(result.identity == identity(founded) && result.sequence == sequence && result.base_sequence == sequence && result.checkpoint && result.dependencies.size() == 1,
			"the publication returns the founding frontier");
		node.stores.erase(founded);
		const auto state = node.recover(founded);
		check(whole(state), "a released founded group recovers whole in the same host: " + describe(state));
		check(node.artifacts(founded).size() == 2, "the founded group holds its two artifacts");
	}
	for (int reopen = 0; reopen < 2; ++reopen) {
		Node node(disk);
		check(node.host->status(founded) == j::GroupStatus::stored, "the founded group is stored after a reopen");
		const auto state = node.recover(founded);
		check(whole(state), "the founded group recovers whole after a reopen: " + describe(state));
	}
	Node node(disk);
	node.append(founded, "after");
	node.stores.erase(founded);
	const auto later = node.recover(founded);
	check(later.batches == std::vector<std::string>{"after"} && later.frontier.sequence == sequence + 1 && later.frontier.base_sequence == sequence,
		"a batch follows the founding sequence");
}

// The layouts a found starts from: an id never used, a deleted earlier incarnation (its records
// retired in the log), and a founding released before its publication (its artifact orphaned).
fl::filesystem layout(const std::string& name) {
	fl::filesystem disk;
	{
		Node node(disk);
		node.append(neighbor, "seed");
		if (name == "deleted") {
			node.append(founded, "old");
			node.checkpoint(founded, "old-bundle");
			node.stores[founded]->close(); node.stores.erase(founded);
			node.host->delete_group(founded);
		} else if (name == "abandoned") {
			auto& store = node.fresh(founded);
			store.found(identity(founded), sequence);
			node.ready(store);
			auto id = store.reserve_replacement(1024, 1u << 20);
			store.begin_artifact(*id, j::ArtifactPart::Application); store.write_chunk(*id, "abandoned"); store.finish_artifact(*id);
			node.stores.erase(founded);
			check(node.host->status(founded) == j::GroupStatus::none && node.artifacts(founded).size() == 1, "the abandoned layout leaves an orphaned artifact and no group");
		}
		node.commit();
	}
	return disk.snapshot();
}

// A2: a power cut at every mutation of the found path, each ended 18 ways (16 crash seeds, the
// crash that keeps nothing unsynced and the one that keeps everything written): the reopen finds
// the founded group absent (status none) or whole, never stored without its checkpoint. An absent
// group founds again whole, and its earlier incarnation's artifacts are gone.
void cut() {
	for (const std::string name : {"fresh", "deleted", "abandoned"}) {
		const auto base = layout(name);
		std::uint64_t total = 0;
		{
			fl::filesystem probe = base.snapshot();
			Node node(probe);
			const auto start = probe.mutations();
			found(node);
			total = probe.mutations() - start;
		}
		std::size_t absent = 0, stored = 0, first_stored = total + 1;
		for (std::uint64_t at = 0; at <= total; ++at) {
			for (int outcome = 0; outcome < 18; ++outcome) {
				fl::filesystem disk = base.snapshot();
				const auto where = name + ", cut at " + std::to_string(at) + " of " + std::to_string(total) + " outcome " + std::to_string(outcome) + ": ";
				{
					Node node(disk);
					disk.power_off_after(at);
					try { found(node); check(at == total, where + "only the uncut run founds"); }
					catch (const std::exception& error) { check(disk.powered_off(), where + "only the power cut fails the run, which threw " + error.what()); }
				}
				fl::crash_policy policy{};
				if (outcome == 16) { policy = {fl::epoch_pick::none, fl::name_pick::durable, fl::size_pick::durable, fl::sector_pick::old}; }
				if (outcome == 17) { policy = {fl::epoch_pick::all, fl::name_pick::all, fl::size_pick::current, fl::sector_pick::fresh}; }
				disk.crash(at * 7919 + 1 + static_cast<std::uint64_t>(outcome) * 104729, policy);
				try {
					Node node(disk);
					const auto status = node.host->status(founded);
					if (status == j::GroupStatus::stored) {
						++stored; first_stored = std::min<std::size_t>(first_stored, at);
						const auto state = node.recover(founded);
						check(whole(state), where + "a stored founded group is whole: " + describe(state));
						continue;
					}
					check(status == j::GroupStatus::none, where + "the founded group is absent or stored, not status " + std::to_string(static_cast<int>(status)));
					check(at < total, where + "the uncut run is never absent");
					++absent;
					bool refused = false;
					try { node.recover(founded); } catch (const j::Corruption&) { refused = true; }
					check(refused, where + "an absent group does not recover");
					node.stores.erase(founded);
					found(node);
					check(node.artifacts(founded).size() == 2, where + "founding again leaves only its own two artifacts");
					node.stores.erase(founded);
					const auto state = node.recover(founded);
					check(whole(state), where + "an absent group founds again whole: " + describe(state));
				} catch (const std::exception& error) { check(false, where + "the reopen threw " + error.what()); }
			}
		}
		std::cout << name << ": " << total << " mutations, " << (total + 1) * 18 << " outcomes: " << absent << " absent, " << stored << " stored; stored from cut " << first_stored << '\n';
	}
}

// The re-found's journal half (strata's group_refound crash): an old group closed at its
// checkpoint and the device flushed, then the old group's delete and the found, cut at every
// mutation, each cut ended 18 ways, in each flush mode, with and without a neighbor's batch
// between the artifacts and after the found, with the old id distinct from the founded one or
// equal to it, on two devices or one:
//   - two devices: the journal on a device of its own, which nothing else flushes;
//   - one device: strata's index shares it, so the run is strata's whole re-found: the marker
//     written and the device flushed, the delete and the found, then the device flushed and the
//     marker removed.
// The founded group reopens absent or whole by value, never lost or stored without its
// checkpoint; the old group closed as it was or deleted; without the marker on one device, an
// absent founded group leaves the old one closed; an absent group founds again whole, and a run
// that returned reopens whole. In plain mode before the found's first device flush, the delete's
// commit may tear the shard the old id falls in (the delete's own plain-mode outcome,
// journal-delete-power-atomic): the old id reads lost with a damaged shard (entry incarnation 0),
// and with equal ids that id is the founded one. `power` and `power_one` admit and count those
// outcomes; `delete_tear` runs the equal ids in plain mode and fails on each.
const std::uint64_t old_group = 5;
bool admit_torn_delete = true;
struct Variant { bool plain, neighbor, equal, one_device; };
std::string name_of(const Variant& v) {
	return std::string(v.plain ? "plain" : "full") + (v.one_device ? ", one device" : ", two devices") + (v.equal ? ", equal ids" : ", distinct ids") + (v.neighbor ? ", neighbor" : ", alone");
}
std::uint64_t old_of(const Variant& v) { return v.equal ? founded : old_group; }
std::shared_ptr<j::IO> index_io(fl::filesystem& disk) { return std::make_shared<fl::io>(disk, "index"); }
bool marked(fl::filesystem& disk) {
	const auto names = disk.list("index");
	return std::find(names.begin(), names.end(), "rf") != names.end();
}
fl::filesystem carried(const Variant& v) {
	fl::filesystem disk;
	if (v.plain) { disk.set_flush_mode(fl::flush_mode::plain, fl::sync_platform::macos); }
	if (v.one_device) { disk.make_directory("index"); }
	{
		Node node(disk);
		if (v.neighbor) { node.append(neighbor, "seed"); }
		node.append(old_of(v), "old");
		node.checkpoint(old_of(v), "old-bundle");
		node.stores[old_of(v)]->close(); node.stores.erase(old_of(v));
		node.commit();
		node.host->flush_device();
	}
	return disk.snapshot();
}
// As strata's write_marker and its D3 finish: the marker synced, renamed and the device flushed
// before the delete; after the found, the device flushed, then the marker removed.
void carry(Node& node, const Variant& v) {
	if (v.one_device) {
		auto index = index_io(node.disk);
		auto file = index->create_exclusive("rf.tmp");
		j::detail::write_all(*file, 0, "marker");
		file->sync(); file.reset();
		index->replace("rf.tmp", "rf");
		index->sync_directory();
		index->flush_device();
	}
	node.host->delete_group(old_of(v));
	found(node, [](const char*) {}, v.neighbor);
	if (v.neighbor) { node.append(neighbor, "after"); }
	if (v.one_device) {
		auto index = index_io(node.disk);
		index->flush_device();
		index->remove("rf");
		index->sync_directory();
	}
}
void power_cut(const Variant& v) {
	const auto name = name_of(v);
	const auto old = old_of(v);
	const auto base = carried(v);
	std::optional<j::GroupEntry> old_entry;
	{
		fl::filesystem probe = base.snapshot();
		Node node(probe);
		old_entry = node.host->entry(old);
	}
	std::uint64_t total = 0;
	{
		fl::filesystem probe = base.snapshot();
		Node node(probe);
		const auto start = probe.mutations();
		carry(node, v);
		total = probe.mutations() - start;
	}
	std::size_t absent = 0, stored = 0, torn = 0, failed_cuts = 0;
	std::string failed_at;
	// The cut at `at` fails operation `at`, which the counts include: the flushes that took effect
	// before it are the ones the cut at `at - 1` counted. The marker's flush is not the found's.
	const std::uint64_t marker_flushes = v.one_device ? 1 : 0;
	std::uint64_t counted = 0, completed = 0;
	for (std::uint64_t at = 0; at <= total; ++at) {
		const auto before = failures;
		const bool flushed = completed > marker_flushes;
		for (int outcome = 0; outcome < 18; ++outcome) {
			fl::filesystem disk = base.snapshot();
			const auto where = name + ", cut at " + std::to_string(at) + " of " + std::to_string(total) + " outcome " + std::to_string(outcome) + ": ";
			const auto flushes_before = disk.operations(fl::op::flush_device);
			{
				Node node(disk);
				disk.power_off_after(at);
				try { carry(node, v); check(at == total, where + "only the uncut run founds"); }
				catch (const std::exception& error) { check(disk.powered_off(), where + "only the power cut fails the run, which threw " + error.what()); }
			}
			counted = disk.operations(fl::op::flush_device) - flushes_before;
			fl::crash_policy policy{};
			if (outcome == 16) { policy = {fl::epoch_pick::none, fl::name_pick::durable, fl::size_pick::durable, fl::sector_pick::old}; }
			if (outcome == 17) { policy = {fl::epoch_pick::all, fl::name_pick::all, fl::size_pick::current, fl::sector_pick::fresh}; }
			disk.crash(at * 7919 + 1 + static_cast<std::uint64_t>(outcome) * 104729, policy);
			try {
				const bool marker = v.one_device && marked(disk);
				Node node(disk);
				const auto old_status = node.host->status(old);
				const bool torn_delete = v.plain && !flushed && old_status == j::GroupStatus::lost && node.host->entry(old).value_or(j::GroupEntry{1}).incarnation == 0;
				if (torn_delete) {
					++torn;
					check(admit_torn_delete, where + "the delete tore the shard of id " + std::to_string(old) + ", which reads lost");
					if (v.equal) { continue; }
				}
				const auto status = node.host->status(founded);
				const bool old_closed = old_status == j::GroupStatus::closed && node.host->entry(old)->incarnation == old_entry->incarnation;
				if (old_closed) { check(node.host->entry(old)->manifest == old_entry->manifest, where + "the old group stays closed at its checkpoint"); }
				if (!v.equal) {
					check(old_status == j::GroupStatus::none || old_status == j::GroupStatus::closed || torn_delete,
						where + "the old group is closed or deleted, not status " + std::to_string(static_cast<int>(old_status)));
				}
				if (status == j::GroupStatus::stored) {
					++stored;
					const auto state = node.recover(founded);
					check(whole(state), where + "a stored founded group is whole: " + describe(state));
					continue;
				}
				check(status == j::GroupStatus::none || (v.equal && old_closed), where + "the founded group is absent or stored, not status " + std::to_string(static_cast<int>(status)));
				if (status != j::GroupStatus::none && !(v.equal && old_closed)) { continue; }
				check(at < total, where + "the uncut run is never absent");
				if (v.one_device) { check(marker || old_closed, where + "without the marker, an absent founded group leaves the old group closed"); }
				++absent;
				if (old_closed) { node.host->delete_group(old); }
				found(node, [](const char*) {}, v.neighbor);
				node.stores.erase(founded);
				const auto state = node.recover(founded);
				check(whole(state), where + "an absent group founds again whole: " + describe(state));
			} catch (const std::exception& error) { check(false, where + "the reopen threw " + error.what()); }
		}
		completed = counted;
		if (failures != before) { ++failed_cuts; failed_at += " " + std::to_string(at); }
	}
	std::cout << "power " << name << ": " << total << " mutations, " << (total + 1) * 18 << " outcomes: " << absent << " absent, " << stored << " stored, torn by the delete " << torn
		<< "; failing cuts:" << (failed_cuts ? failed_at : " none") << '\n';
}
void power_on(bool one_device) {
	for (const bool plain : {false, true}) {
		for (const bool equal : {false, true}) {
			for (const bool with_neighbor : {false, true}) { power_cut({plain, with_neighbor, equal, one_device}); }
		}
	}
}
void power() { power_on(false); }
void power_one() { power_on(true); }
void delete_tear() {
	admit_torn_delete = false;
	for (const bool one_device : {false, true}) { power_cut({true, false, true, one_device}); }
}

// The found path's mutations in order, by step and operation, for each layout (the cut table in
// docs/mechanisms/group-lifetime.md).
void trace() {
	static_assert(static_cast<int>(fl::op::lease) == 10, "a faultfs op was added: name it here");
	const char* const op_names[] = {"write", "sync", "sync_directory", "flush_device", "create", "replace", "remove", "truncate", "link", "preallocate", "lease"};
	for (const std::string name : {"fresh", "deleted", "abandoned"}) {
		const auto base = layout(name);
		// The operation the cut at `at` fails is the one whose count grew since the cut before it.
		std::vector<std::string> kinds;
		std::array<std::uint64_t, 11> previous{};
		for (std::uint64_t at = 0;; ++at) {
			fl::filesystem disk = base.snapshot();
			std::array<std::uint64_t, 11> counts{};
			{
				Node node(disk);
				std::array<std::uint64_t, 11> before{};
				for (int k = 0; k < 11; ++k) { before[k] = disk.operations(static_cast<fl::op>(k)); }
				disk.power_off_after(at);
				bool done = false;
				try { found(node); done = true; } catch (const std::exception&) {}
				if (done) { break; }
				for (int k = 0; k < 11; ++k) { counts[k] = disk.operations(static_cast<fl::op>(k)) - before[k]; }
			}
			std::string kind;
			for (int k = 0; k < 11; ++k) { if (counts[k] > previous[k]) { kind += (kind.empty() ? "" : "+") + std::string(op_names[k]); } }
			kinds.push_back(kind); previous = counts;
		}
		fl::filesystem disk = base.snapshot();
		Node node(disk);
		const auto start = disk.mutations();
		std::uint64_t from = 0;
		found(node, [&](const char* step) {
			const auto to = disk.mutations() - start;
			std::cout << name << ": " << step << ": cuts " << from << "-" << to << ":";
			for (auto at = from; at < to && at < kinds.size(); ++at) { std::cout << ' ' << kinds[at]; }
			std::cout << '\n'; from = to;
		});
	}
}

// A3: refusals. A found of an id that is stored, closed or held fails and changes nothing; before
// the publication, an append, a close and a publication at another sequence fail with nothing
// staged and the Store unfenced; a found on an owned Store fails.
void refused() {
	fl::filesystem disk;
	Node node(disk);
	node.append(neighbor, "seed");
	node.checkpoint(5, "five"); node.stores[5]->close(); node.stores.erase(5);
	const auto stored_entry = node.host->entry(neighbor), closed_entry = node.host->entry(5);
	const auto neighbor_artifacts = node.artifacts(neighbor);
	node.stores.erase(neighbor);
	for (const std::uint64_t id : {neighbor, std::uint64_t{5}}) {
		auto& store = node.fresh(id);
		bool refused = false;
		try { store.found(identity(id), sequence); } catch (const std::logic_error& error) { refused = std::string(error.what()) == "the group exists, is closed, or is lost"; }
		check(refused && store.fenced(), "a found of a stored or closed id is refused: " + std::to_string(id));
		node.stores.erase(id);
	}
	check(node.host->status(neighbor) == j::GroupStatus::stored && node.host->entry(neighbor)->incarnation == stored_entry->incarnation && node.artifacts(neighbor) == neighbor_artifacts,
		"the refused found leaves the stored group as it was");
	check(node.host->status(5) == j::GroupStatus::closed && node.host->entry(5)->manifest == closed_entry->manifest && node.host->entry(5)->incarnation == closed_entry->incarnation,
		"the refused found leaves the closed group as it was");
	check(node.recover(neighbor).batches == std::vector<std::string>{"seed"}, "the stored group recovers its batch");
	node.stores.erase(neighbor);

	auto& store = node.fresh(founded);
	store.found(identity(founded), sequence);
	node.ready(store);
	{
		j::Store second(*node.host, founded, limits);
		bool busy = false;
		try { second.found(identity(founded), sequence); } catch (const std::system_error& error) { busy = error.code() == std::errc::operation_would_block; }
		check(busy, "a found of an id a founding holds is busy");
	}
	auto& turns = node.host->driver(0);
	const std::string founding = "a founded group's first record is its first publication";
	auto reservation = store.reserve_append(j::AdmissionClass::Normal, 8);
	bool append_refused = false;
	try { store.begin_append(std::move(*reservation), "batch"); } catch (const std::logic_error& error) { append_refused = error.what() == founding; }
	check(append_refused, "an append before the publication is refused");
	bool close_refused = false;
	try { store.close(); } catch (const std::logic_error& error) { close_refused = error.what() == founding; }
	check(close_refused, "a close before the publication is refused");
	auto id = store.reserve_replacement(1024, 1u << 20);
	store.begin_artifact(*id, j::ArtifactPart::Application); store.write_chunk(*id, application); store.finish_artifact(*id);
	store.begin_artifact(*id, j::ArtifactPart::Bundle); store.write_chunk(*id, bundle); store.finish_artifact(*id);
	bool stale = false;
	try { store.begin_publication(*id, sequence + 1); } catch (const std::invalid_argument&) { stale = true; }
	check(stale, "a publication at another sequence is refused");
	node.commit();
	check(!store.fenced() && !turns.staged(founded) && turns.sequence(founded) == 0 && store.frontier().sequence == sequence && !store.frontier().checkpoint,
		"the refusals stage nothing and leave the founding Store unfenced at its sequence");
	{
		auto publication = store.begin_publication(*id, sequence);
		node.commit(); publication->result();
	}
	node.stores.erase(founded);
	check(whole(node.recover(founded)), "after the refusals the founding publishes whole, with no batch");

	fl::filesystem owned_disk;
	owned_disk.make_directory("owned");
	j::Store owned(std::make_shared<fl::io>(owned_disk, "owned"), limits);
	bool owned_refused = false;
	try { owned.found(identity(1), sequence); } catch (const std::logic_error& error) { owned_refused = std::string(error.what()) == "only a shared group is founded"; }
	check(owned_refused, "an owned Store does not found");
}

// A founding released before its publication: absent at once in the same host, its id founds
// again, and the new incarnation's found removes the released one's artifact.
void abandoned() {
	fl::filesystem disk;
	Node node(disk);
	auto& store = node.fresh(founded);
	store.found(identity(founded), sequence);
	check(node.host->status(founded) == j::GroupStatus::stored, "a held founding is taken");
	node.ready(store);
	auto id = store.reserve_replacement(1024, 1u << 20);
	store.begin_artifact(*id, j::ArtifactPart::Application); store.write_chunk(*id, "abandoned"); store.finish_artifact(*id);
	node.commit();
	node.stores.erase(founded);
	check(node.host->status(founded) == j::GroupStatus::none, "a released founding is absent at once");
	bool refused = false;
	try { node.recover(founded); } catch (const j::Corruption&) { refused = true; }
	check(refused, "a released founding does not recover");
	node.stores.erase(founded);
	const auto orphaned = node.artifacts(founded);
	found(node);
	auto now = node.artifacts(founded);
	check(orphaned.size() == 1 && now.size() == 2 && !now.contains(*orphaned.begin()), "founding again removes the released founding's artifact");
	node.stores.erase(founded);
	check(whole(node.recover(founded)), "the id founds again whole");
}

// A failed loop: the publication's turn, which also carries a neighbor's batch, fails at its
// barrier after its bytes are durable, so both records may be on disk past sequence(). Until the
// host reopens, every transition that acts on the loop's view of a group is refused with EIO
// (found, create, close, delete) or skips it (park), and changes nothing. A plain reopen and a
// crash that keeps only synced bytes each find the founded group whole and the neighbor at its
// checkpoint.
void failed_loop() {
	const std::string neighbor_bundle = "neighbor-bundle";
	for (const bool crash : {false, true}) {
		const std::string where = crash ? "durable-only crash: " : "plain reopen: ";
		fl::filesystem disk;
		std::set<std::string> founded_artifacts, neighbor_artifacts;
		{
			Node node(disk);
			node.append(neighbor, "seed");
			node.checkpoint(neighbor, neighbor_bundle);
			auto& store = node.fresh(founded);
			store.found(identity(founded), sequence);
			node.commit(); node.ready(store);
			auto id = store.reserve_replacement(1024, 1u << 20);
			store.begin_artifact(*id, j::ArtifactPart::Application); store.write_chunk(*id, application); store.finish_artifact(*id);
			store.begin_artifact(*id, j::ArtifactPart::Bundle); store.write_chunk(*id, bundle); store.finish_artifact(*id);
			node.commit();
			founded_artifacts = node.artifacts(founded); neighbor_artifacts = node.artifacts(neighbor);
			auto& other = *node.stores[neighbor];
			auto publication = store.begin_publication(*id, sequence);
			auto batch = other.begin_append(std::move(*other.reserve_append(j::AdmissionClass::Normal, 6)), "failed");
			auto& turns = node.host->driver(0);
			disk.add_fault(fl::fault{fl::op::sync, 1, EIO, true});
			try { node.commit(); } catch (const std::exception&) {}
			disk.clear_faults();
			bool failed = false, batch_failed = false;
			try { publication->result(); } catch (const std::exception&) { failed = true; }
			try { batch->result(); } catch (const std::exception&) { batch_failed = true; }
			check(failed && batch_failed && turns.failed(), where + "the turn's barrier fails both records and the loop");
			publication.reset(); batch.reset();
			node.stores.clear();
			check(!node.host->holding(founded) && !node.host->holding(neighbor) && !turns.staged(founded) && !turns.staged(neighbor), where + "both groups are released with nothing staged");
			const auto eio = [](const std::system_error& error) { return error.code() == std::error_code(EIO, std::generic_category()); };
			const auto before = disk.mutations();
			for (const bool founding : {true, false}) {
				auto& again = node.fresh(founded);
				bool refused = false;
				try { if (founding) { again.found(identity(founded), sequence); } else { again.create(identity(founded)); } }
				catch (const std::system_error& error) { refused = eio(error); }
				catch (const std::exception&) {}
				check(refused && again.fenced(), where + (founding ? "found" : "create") + " of the id on the failed loop is refused with EIO");
				node.stores.erase(founded);
			}
			const auto live = turns.log().peek(neighbor);  // the neighbor's acknowledged checkpoint
			check(live.size() == 1, where + "the neighbor's live record is its checkpoint");
			std::size_t parked = 1;
			try { parked = node.host->park(0); } catch (const std::exception&) {}
			check(parked == 0, where + "the failed loop parks nothing");
			bool close_refused = false;
			try { node.host->close_group(neighbor, live.back().sequence, live.back().payload); }
			catch (const std::system_error& error) { close_refused = eio(error); }
			catch (const std::exception&) {}
			check(close_refused, where + "a close on the failed loop is refused with EIO");
			bool delete_refused = false;
			try { node.host->delete_group(neighbor); }
			catch (const std::system_error& error) { delete_refused = eio(error); }
			catch (const std::exception&) {}
			check(delete_refused, where + "a delete on the failed loop is refused with EIO");
			check(disk.mutations() == before && node.artifacts(founded) == founded_artifacts && node.artifacts(neighbor) == neighbor_artifacts,
				where + "the refusals change nothing on disk; the failed publication's artifacts stay");
		}
		if (crash) { disk.crash(1, {fl::epoch_pick::none, fl::name_pick::durable, fl::size_pick::durable, fl::sector_pick::old}); }
		for (int reopen = 0; reopen < 2; ++reopen) {
			try {
				Node node(disk);
				const auto status = node.host->status(founded), other = node.host->status(neighbor);
				check(status == j::GroupStatus::stored && other == j::GroupStatus::stored, where + "both groups are stored after reopen " + std::to_string(reopen) + ": founded " + std::to_string(static_cast<int>(status)) + ", neighbor " + std::to_string(static_cast<int>(other)));
				const auto state = node.recover(founded);
				check(whole(state) && node.artifacts(founded) == founded_artifacts, where + "the founded group recovers whole: " + describe(state));
				const auto kept = node.recover(neighbor);
				check(kept.bundle == neighbor_bundle && (kept.batches.empty() || kept.batches == std::vector<std::string>{"failed"}),
					where + "the neighbor recovers its checkpoint, then the failed batch or nothing: bundle '" + kept.bundle + "', " + std::to_string(kept.batches.size()) + " batches");
			} catch (const std::exception& error) { check(false, where + "reopen " + std::to_string(reopen) + " threw " + error.what()); }
		}
	}
}
}  // namespace

int main(int argc, char** argv) {
	const std::string only = argc > 1 ? argv[1] : "";
	const std::vector<std::pair<std::string, void (*)()>> cases{{"whole", founded_whole}, {"cut", cut}, {"refused", refused}, {"abandoned", abandoned}, {"failed_loop", failed_loop}, {"power", power}, {"power_one", power_one}, {"delete_tear", delete_tear}, {"trace", trace}};
	for (const auto& [name, run] : cases) {
		if (only.empty() ? name == "trace" || name == "delete_tear" : only != name) { continue; }  // delete_tear fails until the delete orders its shard
		try { run(); } catch (const std::exception& error) { check(false, name + ": " + error.what()); }
	}
	std::cout << checks << " store-found checks, " << failures << " failures\n";
	return failures ? 1 : 0;
}
