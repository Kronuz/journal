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

// The record order (docs/mechanisms/record-order.md): one power-cut sweep per row the table marks
// unsafe. Each runs an operation on a settled disk, cuts the power after each of its mutations
// under twelve crash draws, reopens, and checks by value: every group recovers a state it held,
// in full mode every record an operation step acknowledged (a step that returned before the cut),
// the step in flight whole or absent, and no record names a missing or torn file.
// `record_order_test [case [plain|full]]`; with no mode, both.
#include "faultlab/faultfs.h"
#include "journal/store.h"
#include <algorithm>
#include <functional>
#include <iostream>
#include <map>
#include <optional>
#include <set>

namespace j = kronuz::journal;
namespace fl = kronuz::faultlab;
namespace hd = kronuz::journal::host_detail;

namespace {
int checks = 0, failures = 0;
void check(bool value, const std::string& what) {
	++checks;
	if (!value) { ++failures; std::cerr << "FAIL: " << what << '\n'; }
}
const j::Identity host_identity{'O', 'R', 'D', 'E', 'R'};
const j::TurnLogOptions turn_options{16 * 1024, 1024, 1, 4, 4096};
const j::AdmissionLimits limits{{64u << 20, 4096}, {1u << 20, 8}, {8u << 20, 8}, 64, 3};
j::Identity identity(std::uint64_t group) { j::Identity id{'G'}; for (unsigned i = 0; i < 8; ++i) { id[1 + i] = static_cast<char>(group >> (8 * i)); } return id; }

std::shared_ptr<j::IO> directory(fl::filesystem& disk, const std::string& name) {
	const auto names = disk.list();
	if (std::find(names.begin(), names.end(), name) == names.end()) { disk.make_directory(name); }
	return std::make_shared<fl::io>(disk, name);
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
const State absent{"(absent)", {}};  // the group, or the owned journal, does not exist
const State closed{"(closed)", {}};  // the group is closed
std::string show(const State& state) {
	std::string text = "{" + state.bundle + ":";
	for (const auto& batch : state.batches) { text += " " + batch; }
	return text + "}";
}
// Writes a checkpoint (an application artifact and `bundle`) through a Store, then publishes it.
template <class Commit> void write_checkpoint(j::Store& store, const std::string& bundle, Commit&& commit) {
	auto id = store.reserve_replacement(1024, 1u << 20);
	store.begin_artifact(*id, j::ArtifactPart::Application); store.write_chunk(*id, "application"); store.finish_artifact(*id);
	store.begin_artifact(*id, j::ArtifactPart::Bundle); store.write_chunk(*id, bundle); store.finish_artifact(*id);
	if (store.shared()) { auto publication = store.begin_publication(*id, store.frontier().sequence); commit(); publication->result(); }
	else { store.publish(*id, store.frontier().sequence); }
}

// One group of a host: its Store, and the state its recover read.
struct Group {
	j::Host& host;
	std::uint64_t id;
	std::unique_ptr<j::Store> store;
	State recovered;
	j::TurnDriver& turns() { return host.driver_of(id); }
	void commit() { while (!turns().idle()) { turns().commit(); } }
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
	void checkpoint(const std::string& bundle) { write_checkpoint(open(), bundle, [&] { commit(); }); }
	std::size_t reclaim() {
		std::size_t removed = 0, quiet = 0;
		while (quiet < 2) { const auto step = open().reclaim_step(16).removed; removed += step; quiet = step ? 0 : quiet + 1; }
		return removed;
	}
	void close(j::Close mode = j::Close::now) { open().close({}, mode); store.reset(); }
};
struct Node {
	fl::filesystem& disk;
	std::unique_ptr<j::Host> host;
	std::map<std::uint64_t, Group> groups;
	explicit Node(fl::filesystem& d, std::uint32_t loops = 1) : disk(d), host(std::make_unique<j::Host>(directory(d, "host"), host_identity, j::HostOptions{loops, turn_options})) {}
	~Node() { groups.clear(); host.reset(); }
	Group& operator[](std::uint64_t id) { return groups.try_emplace(id, Group{*host, id, nullptr, {}}).first->second; }
	std::set<std::string> files(std::uint64_t id) const {
		std::set<std::string> names;
		for (const auto& name : disk.list("host")) { if (name.starts_with(hd::group_prefix(id))) { names.insert(name); } }
		return names;
	}
};
// Ids in group 1's slot: one table shard holds them all.
std::vector<std::uint64_t> slot_mates(std::size_t count) {
	std::vector<std::uint64_t> ids{1};
	for (std::uint64_t id = 2; ids.size() < count; ++id) { if (hd::slot(id) == hd::slot(1)) { ids.push_back(id); } }
	return ids;
}
const auto ids = slot_mates(7);
const std::uint64_t a = ids[0], b = ids[1], c = ids[2], d = ids[3], n = ids[4];

// The crash draws: eight seeds tearing at sectors; the crash that keeps nothing unflushed and the
// one that keeps everything written; every name with the unordered bytes old (a rename over
// bytes it never ordered), and the durable names with every byte fresh (a record without a file).
constexpr std::size_t draws = 12;
void crash_with(fl::filesystem& disk, std::uint64_t seed, std::size_t draw) {
	switch (draw) {
		case 8: disk.crash(seed, {fl::epoch_pick::none, fl::name_pick::durable, fl::size_pick::durable, fl::sector_pick::old}); return;
		case 9: disk.crash(seed, {fl::epoch_pick::all, fl::name_pick::all, fl::size_pick::current, fl::sector_pick::fresh}); return;
		case 10: disk.crash(seed, {fl::epoch_pick::all, fl::name_pick::all, fl::size_pick::durable, fl::sector_pick::old}); return;
		case 11: disk.crash(seed, {fl::epoch_pick::all, fl::name_pick::durable, fl::size_pick::current, fl::sector_pick::fresh}); return;
		default: disk.crash(seed, {.size = fl::size_pick::sector});
	}
}
std::string mode_name(bool plain) { return plain ? "plain" : "full"; }
fl::filesystem settled_disk(bool plain) {
	fl::filesystem disk;
	if (plain) { disk.set_flush_mode(fl::flush_mode::plain, fl::sync_platform::macos); }
	return disk;
}

// The sweep: `act` on `base`'s snapshot, cut after each of its mutations (and run whole), each cut
// under every draw, then `verify` on the crashed disk. `act` gets the disk it runs on. Returns how
// many cuts it made.
using Act = std::function<void(fl::filesystem&)>;
using Verify = std::function<void(fl::filesystem&, const std::string&)>;
// How many of the act's steps returned before the cut: each acknowledges what it made durable.
// The act counts them (++acked after each step); the sweep resets it before each run.
std::size_t acked = 0;
// What a group may hold after `acked` steps returned, `steps[k]` its state after k of them: in
// full mode the acknowledged state or the step in flight's; in plain any up to the step in
// flight's, since a power loss keeps only a prefix (docs/mechanisms/sync-mode.md, "What survives").
std::vector<State> held(bool plain, const std::vector<State>& steps) {
	const auto last = std::min(acked + 1, steps.size() - 1), first = plain ? 0 : std::min(acked, last);
	return {steps.begin() + static_cast<std::ptrdiff_t>(first), steps.begin() + static_cast<std::ptrdiff_t>(last) + 1};
}
std::uint64_t sweep(const std::string& name, const fl::filesystem& base, const Act& prepare, const Act& act, const Verify& verify) {
	std::uint64_t total = 0;
	{
		auto disk = base.snapshot();
		prepare(disk);
		const auto start = disk.mutations();
		acked = 0; act(disk);
		total = disk.mutations() - start;
	}
	check(total > 0, "the operation writes: " + name);
	std::string failing;
	for (std::uint64_t cut = 0; cut <= total; ++cut) {
		const auto before = failures;
		for (std::size_t draw = 0; draw < draws; ++draw) {
			auto disk = base.snapshot();
			prepare(disk);
			disk.power_off_after(cut);
			acked = 0;
			try { act(disk); } catch (const std::exception&) {}
			crash_with(disk, cut * 7919 + draw, draw);
			const auto at = name + ", cut " + std::to_string(cut) + " of " + std::to_string(total) + ", draw " + std::to_string(draw);
			try { verify(disk, at); } catch (const std::exception& error) { check(false, std::string("the reopen threw ") + error.what() + ": " + at); }
		}
		if (failures != before) { failing += " " + std::to_string(cut); }
	}
	std::cout << name << ": " << total << " mutations, " << (total + 1) * draws << " crashes; failing cuts:" << (failing.empty() ? " none" : failing) << '\n';
	return total;
}

// Group `id` recovers one of `allowed` (`absent` among them if it may not exist), so its every
// record and every file its records name read back.
void expect(Node& node, std::uint64_t id, const std::vector<State>& allowed, const std::string& at) {
	const auto status = node.host->status(id);
	const bool may_be_absent = std::find(allowed.begin(), allowed.end(), absent) != allowed.end();
	if (status == j::GroupStatus::none) { check(may_be_absent, "group " + std::to_string(id) + " is not absent: " + at); return; }
	check(status != j::GroupStatus::lost && status != j::GroupStatus::bounded, "group " + std::to_string(id) + " is not lost (" + std::to_string(static_cast<int>(status)) + "): " + at);
	State state;
	try { node[id].open(); state = node[id].recovered; } catch (const std::exception& error) { state.bundle = std::string("recover failed: ") + error.what(); }
	check(std::find(allowed.begin(), allowed.end(), state) != allowed.end(), "group " + std::to_string(id) + " recovers a state it held: " + show(state) + ", " + at);
}

// The host's base: a ready to close (its last record a checkpoint), b open with a batch after
// its checkpoint, c closed, all in one shard; the device flushed, so a cut loses only what the
// operation writes.
const State a_state{"a-state", {}}, b_state{"b-state", {"b-1"}}, c_state{"c-state", {}}, b_new{"b-new", {}};
fl::filesystem host_base(bool plain) {
	auto disk = settled_disk(plain);
	{
		Node node(disk);
		node[a].checkpoint("a-old"); node[a].append("a-1"); node[a].checkpoint("a-state");
		node[b].checkpoint("b-state"); node[b].append("b-1");
		node[c].checkpoint("c-state"); node[c].close();
	}
	fl::io(disk).flush_device();
	return disk;
}
void expect_mates(Node& node, const std::string& at, std::uint64_t except = 0) {
	if (except != a) { expect(node, a, {a_state}, at); }
	if (except != b) { expect(node, b, {b_state}, at); }
	if (except != c) { expect(node, c, {c_state}, at); }
}
const Act nothing = [](fl::filesystem&) {};
// The mates whole, and in full mode a closed when the act acknowledged its close (step `closing`).
Verify closed_a(bool plain, std::size_t closing) {
	return [plain, closing](fl::filesystem& disk, const std::string& at) {
		Node node(disk);
		if (!plain && acked >= closing) { check(node.host->status(a) == j::GroupStatus::closed, "a's acknowledged close is durable: " + at); }
		expect_mates(node, at);
	};
}

// T3: a close's table commit.
void close_now(bool plain) {
	sweep("close, " + mode_name(plain), host_base(plain), nothing, [](fl::filesystem& disk) { Node node(disk); node[a].close(); ++acked; }, closed_a(plain, 1));
}
// T4: the staged closes' commit.
void commit_closes(bool plain) {
	sweep("commit_closes, " + mode_name(plain), host_base(plain), nothing, [](fl::filesystem& disk) {
		Node node(disk); node[a].close(j::Close::deferred); ++acked;
		check(node.host->commit_closes() == 1, "commit_closes closes a"); ++acked;
	}, closed_a(plain, 2));
}
// T5: the park's commit of an idle group.
void park(bool plain) {
	sweep("park, " + mode_name(plain), host_base(plain), nothing, [](fl::filesystem& disk) {
		Node node(disk); node[a].open(); node[a].store.reset();
		check(node.host->park(0) >= 1, "the park closes a"); ++acked;
	}, closed_a(plain, 1));
}
// T6: a create's and a reopen's commits, before the turn with each group's first record. A new
// group recovers created and empty only while its batch is unacknowledged (or in plain mode).
void transition(bool plain) {
	sweep("transition, " + mode_name(plain), host_base(plain), nothing, [](fl::filesystem& disk) {
		Node node(disk); node[n].open(); ++acked; node[n].append("n-1"); ++acked; node[c].open(); ++acked; node[c].append("c-1"); ++acked;
	}, [plain](fl::filesystem& disk, const std::string& at) {
		Node node(disk);
		const State n_1{"", {"n-1"}}, c_1{"c-state", {"c-1"}};
		expect(node, n, held(plain, {absent, State{}, n_1, n_1, n_1}), at);
		expect(node, c, held(plain, {c_state, c_state, c_state, c_state, c_1}), at);
		expect_mates(node, at, c);
	});
}
// T7 and L3: a checkpoint of a group with no serial block yet: the block's commit, the artifacts,
// then the checkpoint record.
void block(bool plain) {
	auto base = host_base(plain);
	{ Node node(base); node[d].append("d-1"); }
	fl::io(base).flush_device();
	sweep("block, " + mode_name(plain), base, nothing, [](fl::filesystem& disk) { Node node(disk); node[d].checkpoint("d-state"); ++acked; },
		[plain](fl::filesystem& disk, const std::string& at) {
			Node node(disk);
			expect(node, d, held(plain, {State{"", {"d-1"}}, State{"d-state", {}}}), at);
			expect_mates(node, at);
		});
}
// L3: a checkpoint record after its artifacts.
void checkpoint(bool plain) {
	sweep("checkpoint, " + mode_name(plain), host_base(plain), nothing, [](fl::filesystem& disk) { Node node(disk); node[b].checkpoint("b-new"); ++acked; },
		[plain](fl::filesystem& disk, const std::string& at) {
			Node node(disk);
			expect(node, b, held(plain, {b_state, b_new}), at);
			expect_mates(node, at, b);
		});
}
// L6: a checkpoint, then the reclaim of the artifacts it superseded.
void reclaim(bool plain) {
	sweep("reclaim, " + mode_name(plain), host_base(plain), nothing, [](fl::filesystem& disk) {
		Node node(disk); node[b].checkpoint("b-new"); ++acked;
		check(node[b].reclaim() > 0, "the reclaim removes the old checkpoint's artifacts"); ++acked;
	}, [plain](fl::filesystem& disk, const std::string& at) {
		Node node(disk);
		expect(node, b, held(plain, {b_state, b_new, b_new}), at);
		expect_mates(node, at, b);
	});
}
// L5: a group alone on its loop fills segments with batches, then a checkpoint supersedes the
// oldest segment's records, and its turn releases that segment.
void segment(bool plain) {
	auto base = settled_disk(plain);
	State before{"s-0", {}};
	{
		Node node(base);
		node[a].checkpoint("s-0");
		for (int i = 0; i < 24; ++i) { before.batches.push_back("s-" + std::to_string(i + 1) + std::string(900, 'x')); node[a].append(before.batches.back()); }
	}
	fl::io(base).flush_device();
	sweep("segment, " + mode_name(plain), base, nothing, [](fl::filesystem& disk) {
		Node node(disk);
		const auto released = [&] { const auto& stats = node.host->driver(0).log().stats(); return stats.segments_recycled + stats.segments_removed; };
		const auto start = released();
		node[a].checkpoint("s-new"); ++acked;
		check(released() > start, "the checkpoint's turn releases a segment");
	}, [plain, before](fl::filesystem& disk, const std::string& at) { Node node(disk); expect(node, a, held(plain, {before, State{"s-new", {}}}), at); });
}
// T1: a new host's layout, then its first group (absent, created and empty, or with its batch).
void layout_new(bool plain) {
	sweep("layout_new, " + mode_name(plain), settled_disk(plain), nothing, [](fl::filesystem& disk) { Node node(disk); node[a].open(); ++acked; node[a].append("a-1"); ++acked; },
		[plain](fl::filesystem& disk, const std::string& at) { Node node(disk); expect(node, a, held(plain, {absent, State{}, State{"", {"a-1"}}}), at); });
}
// T2: a re-partition from one loop to two.
void layout_repartition(bool plain) {
	sweep("layout_repartition, " + mode_name(plain), host_base(plain), nothing, [](fl::filesystem& disk) { Node node(disk, 2); },
		[](fl::filesystem& disk, const std::string& at) { Node node(disk, 2); expect_mates(node, at); });
}
// T13 (the delete review's N1): a delete killed after each of its mutations (the process dies, the
// drive keeps its cache), then the open that finishes it cut after each of its own: closed group
// a is whole (closed, its checkpoint and every artifact) or gone (no artifact), its mates intact.
void open_killed(bool plain) {
	auto base = host_base(plain);
	{ Node node(base); node[a].close(); }
	fl::io(base).flush_device();
	std::set<std::string> artifacts;
	std::uint64_t deleting = 0;
	{
		auto disk = base.snapshot();
		Node node(disk); artifacts = node.files(a);
		const auto start = disk.mutations(); node.host->delete_group(a); deleting = disk.mutations() - start;
	}
	check(!artifacts.empty(), "closed group a has artifacts");
	for (std::uint64_t kill = 0; kill < deleting; ++kill) {
		auto killed = base.snapshot();
		{ Node node(killed); killed.power_off_after(kill); try { node.host->delete_group(a); } catch (const std::exception&) {} }
		killed.power_on();
		sweep("open_killed at " + std::to_string(kill) + ", " + mode_name(plain), killed, nothing, [](fl::filesystem& disk) { Node node(disk); },
			[&](fl::filesystem& disk, const std::string& at) {
				Node node(disk);
				const auto status = node.host->status(a);
				if (status == j::GroupStatus::none) { check(node.files(a).empty(), "a gone group has no artifact: " + at); }
				else {
					check(status == j::GroupStatus::closed && node.files(a) == artifacts, "a whole group is closed with every artifact: " + at);
					expect(node, a, {a_state}, at);
				}
				expect(node, b, {b_state}, at); expect(node, c, {c_state}, at);
			});
	}
}
// L7 (the review's R1): b's checkpoint killed after each of its mutations (the drive keeps every
// byte the process wrote, its last turn maybe unsynced), then the open that recovers b, and
// reclaims with `reclaim`, cut after each of its own: the host opens, b holds b-state or b-new
// (b-new in full mode once the checkpoint returned) with its files, its mates intact.
void killed(bool plain, bool reclaim) {
	const auto base = host_base(plain);
	std::uint64_t total = 0;
	{
		auto disk = base.snapshot();
		Node node(disk); node[b].open();
		const auto start = disk.mutations(); node[b].checkpoint("b-new"); total = disk.mutations() - start;
	}
	const std::string name = reclaim ? "killed_reclaim" : "killed_checkpoint";
	for (std::uint64_t kill = 0; kill <= total; ++kill) {
		auto dead = base.snapshot();
		{ Node node(dead); node[b].open(); dead.power_off_after(kill); try { node[b].checkpoint("b-new"); } catch (const std::exception&) {} }
		dead.power_on();
		const auto allowed = !plain && kill == total ? std::vector<State>{b_new} : std::vector<State>{b_state, b_new};
		sweep(name + " at " + std::to_string(kill) + ", " + mode_name(plain), dead, nothing,
			[reclaim](fl::filesystem& disk) { Node node(disk); node[b].open(); if (reclaim) { node[b].reclaim(); } },
			[allowed](fl::filesystem& disk, const std::string& at) { Node node(disk); expect(node, b, allowed, at); expect_mates(node, at, b); });
	}
}
void killed_checkpoint(bool plain) { killed(plain, false); }
void killed_reclaim(bool plain) { killed(plain, true); }

// Kill then power (docs/mechanisms/recovery-sync.md): `op` killed after each of its mutations
// (the process dies, every byte stays, synced or not), then a restart that recovers and serves
// (`serve`, each group's state), in plain mode with the consumer's device flush after it, then a
// power cut under every draw: the next restart serves each group as the first did.
const State unserved{"(unserved)", {}};  // the restart could not recover the group
using Served = std::map<std::uint64_t, State>;
using Serve = std::function<Served(fl::filesystem&)>;
void served(bool plain, const std::string& name, const fl::filesystem& base, const Act& op, const Serve& serve) {
	std::uint64_t total = 0;
	{ auto disk = base.snapshot(); const auto start = disk.mutations(); op(disk); total = disk.mutations() - start; }
	check(total > 0, "the operation writes: " + name);
	std::string failing;
	for (std::uint64_t kill = 0; kill <= total; ++kill) {
		auto dead = base.snapshot();
		dead.power_off_after(kill);
		try { op(dead); } catch (const std::exception&) {}
		dead.power_on();
		const auto before = failures;
		for (std::size_t draw = 0; draw < draws; ++draw) {
			auto disk = dead.snapshot();
			const auto at = name + ", " + mode_name(plain) + ", killed at " + std::to_string(kill) + " of " + std::to_string(total) + ", draw " + std::to_string(draw);
			Served first;
			try { first = serve(disk); if (plain) { fl::io(disk).flush_device(); } }
			catch (const std::exception& error) { check(false, std::string("the restart serves: ") + error.what() + ": " + at); continue; }
			disk.power_off_after(0);  // the first restart ends with the cut
			crash_with(disk, kill * 7919 + draw, draw);
			Served again;
			try { again = serve(disk); } catch (const std::exception& error) { check(false, std::string("the reopen threw ") + error.what() + ": " + at); continue; }
			for (const auto& [id, state] : first) {
				if (state == unserved) { continue; }
				check(again[id] == state, "group " + std::to_string(id) + " keeps what the restart served, " + show(state) + ", not " + show(again[id]) + ": " + at);
			}
		}
		if (failures != before) { failing += " " + std::to_string(kill); }
	}
	std::cout << name << ", " << mode_name(plain) << ": " << total << " mutations, " << (total + 1) * draws << " kills then cuts; failing kills:" << (failing.empty() ? " none" : failing) << '\n';
}
// A host's restart serves each of `groups` it holds: absent when none or lost, its status when
// closed (opening it would reopen it with a commit of its own), else what its open recovers.
Serve host_serve(std::vector<std::uint64_t> groups) {
	return [groups](fl::filesystem& disk) {
		Served out; Node node(disk);
		for (auto id : groups) {
			const auto status = node.host->status(id);
			if (status == j::GroupStatus::none || status == j::GroupStatus::lost) { out[id] = absent; continue; }
			if (status == j::GroupStatus::closed) { out[id] = closed; continue; }
			try { node[id].open(); out[id] = node[id].recovered; } catch (const j::Corruption&) { out[id] = unserved; }
		}
		return out;
	};
}
// The restart serves a checkpoint the kill left: b's artifacts and its publication's turn.
void served_checkpoint(bool plain) {
	served(plain, "served_checkpoint", host_base(plain), [](fl::filesystem& disk) { Node node(disk); node[b].checkpoint("b-new"); }, host_serve({a, b, c}));
}
// The restart serves batches the kill left: a new group's create and batch, then b's batch.
void served_append(bool plain) {
	served(plain, "served_append", host_base(plain), [](fl::filesystem& disk) { Node node(disk); node[n].append("n-1"); node[b].append("b-2"); }, host_serve({a, b, c, n}));
}
// The restart serves a close the kill left in the table.
void served_close(bool plain) {
	served(plain, "served_close", host_base(plain), [](fl::filesystem& disk) { Node node(disk); node[a].close(); }, host_serve({a, b, c}));
}
// The restart serves a found the kill left: f's table commits and its first publication.
const std::uint64_t f = ids[6];
void served_found(bool plain) {
	served(plain, "served_found", host_base(plain), [](fl::filesystem& disk) {
		Node node(disk);
		auto& group = node[f];
		group.store = std::make_unique<j::Store>(*node.host, f, limits);
		group.store->found(identity(f), 7); group.commit();
		while (!group.store->inventory_step(64).complete) {}
		write_checkpoint(*group.store, "f-state", [&] { group.commit(); });
	}, host_serve({a, b, c, f}));
}

// L8 (the review's R2): a caller's checkpoint record naming a file it wrote and synced in another
// directory of the disk (strata's index checkpoint), sealed or staged with the default order.
const std::uint64_t s = ids[5];
void checkpoint_naming(j::Host& host, fl::filesystem& disk, bool sealed, std::uint64_t sequence) {
	const auto name = "f-" + std::to_string(sequence);
	{
		auto io = directory(disk, "idx");
		auto file = io->create_exclusive(name);
		j::detail::write_all(*file, 0, std::string(4096, static_cast<char>('0' + sequence)));
		file->sync(); io->sync_directory();
	}
	auto& turns = host.driver_of(s);
	const j::TurnRecord record{s, sequence, j::TurnRecordKind::Checkpoint, name, sequence - 1};
	if (sealed) {
		bool once = true;
		turns.seal(s, [&](std::uint64_t, bool) -> std::optional<j::TurnRecord> { if (!once) { return std::nullopt; } once = false; return record; });
		turns.wake(); turns.commit(); turns.unseal(s, nullptr);
	} else { turns.stage(record); turns.commit(); }
}
void caller_checkpoint(bool plain, bool sealed) {
	auto base = settled_disk(plain);
	{ Node node(base); node.host->create_group(s); checkpoint_naming(*node.host, base, sealed, 1); }
	fl::io(base).flush_device();
	sweep(std::string(sealed ? "sealed" : "staged") + ", " + mode_name(plain), base, nothing,
		[sealed](fl::filesystem& disk) { Node node(disk); node.host->driver_of(s).release(s); checkpoint_naming(*node.host, disk, sealed, 2); ++acked; },
		[plain](fl::filesystem& disk, const std::string& at) {
			Node node(disk);
			const auto& turns = node.host->driver_of(s);
			const auto& records = turns.records(s);
			if (turns.lost(s) || records.empty()) { check(false, "s holds its checkpoint record: " + at); return; }
			const auto& name = records.front().payload;
			const auto allowed = held(plain, {State{"f-1", {}}, State{"f-2", {}}});
			check(std::find(allowed.begin(), allowed.end(), State{name, {}}) != allowed.end(), "s holds a checkpoint it acknowledged or the one in flight: " + name + ", " + at);
			const auto names = disk.list("idx");
			const bool present = std::find(names.begin(), names.end(), name) != names.end();
			check(present && std::string(disk.view("idx/" + name)) == std::string(4096, name.back()), "s's checkpoint names a whole " + name + ": " + at);
		});
}
void sealed(bool plain) { caller_checkpoint(plain, true); }
void staged(bool plain) { caller_checkpoint(plain, false); }

// The turn log's segment data bytes (each sector's first 504), and where `bytes` start in them.
std::pair<std::string, std::uint64_t> find(fl::filesystem& disk, const std::string& bytes) {
	for (const auto& name : disk.list("host")) {
		if (!name.starts_with("l")) { continue; }
		const auto file = disk.view("host/" + name); std::string data;
		for (std::size_t at = 0; at < file.size(); at += j::turn_log_detail::sector_bytes) { data.append(file.substr(at, j::turn_log_detail::sector_data)); }
		if (const auto at = data.find(bytes); at != std::string::npos) { return {name, at}; }
	}
	return {};
}
// A bounded group (docs/mechanisms/lost-bound.md): d checkpoints, then a batch the damage takes,
// then one after it; the damaged block names d alone. The open that finds it stores d's bound.
fl::filesystem bounded_base(bool plain) {
	auto disk = host_base(plain);
	const std::string damaged(3000, 'Q');
	{ Node node(disk); node[d].checkpoint("d-state"); node[d].append(damaged); node[d].append("d-2"); }
	const auto [name, position] = find(disk, damaged.substr(0, 200));  // block headers split the whole run
	check(!name.empty(), "d's batch is in a segment");
	// A byte of a block the batch fills, past its header sector: the block's manifest names d alone.
	const auto block_data = j::turn_log_detail::data_bytes(turn_options.block_bytes);
	auto at = position + 1500;
	if (at % block_data < j::turn_log_detail::sector_data) { at += j::turn_log_detail::sector_data; }
	const auto offset = j::turn_log_detail::file_offset(at);
	const char flipped = static_cast<char>(disk.view("host/" + name)[offset] ^ 0x5a);
	{ auto file = directory(disk, "host")->open_existing(name); file->write_at(offset, std::string_view(&flipped, 1)); file->sync(); }
	fl::io(disk).flush_device();
	return disk;
}
// T8: the first open after the damage stores d's bound.
void bounds(bool plain) {
	sweep("bounds, " + mode_name(plain), bounded_base(plain), nothing, [](fl::filesystem& disk) { Node node(disk); check(node.host->status(d) == j::GroupStatus::bounded, "d is bounded"); },
		[](fl::filesystem& disk, const std::string& at) {
			Node node(disk);
			check(node.host->status(d) == j::GroupStatus::bounded, "d stays bounded: " + at);
			expect_mates(node, at);
		});
}
// T9 and T10: d's reader cannot hold it through its bound and loses it: d's entry commits lost,
// its artifacts go, and its marks commit.
void lose(bool plain) {
	auto base = bounded_base(plain);
	{ Node node(base); }
	fl::io(base).flush_device();
	sweep("lose, " + mode_name(plain), base, nothing, [](fl::filesystem& disk) {
		Node node(disk);
		check(!node.files(d).empty(), "d has artifacts");
		try { node[d].open(); check(false, "a bounded group's recover loses it"); } catch (const j::Corruption&) {}
		check(node.host->status(d) == j::GroupStatus::lost && node.files(d).empty(), "d is lost with its artifacts"); ++acked;
	}, [plain](fl::filesystem& disk, const std::string& at) {
		Node node(disk);
		const auto status = node.host->status(d);
		check(status == j::GroupStatus::lost || (status == j::GroupStatus::bounded && (plain || !acked)), "d is lost, or bounded until its loss returned: " + at);
		if (status == j::GroupStatus::lost) { check(node.files(d).empty(), "a lost d's artifacts are gone once the host opens: " + at); }
		expect_mates(node, at);
	});
}

// The owned journal: x creates, appends, checkpoints and appends again, in its own directory.
struct Owned {
	std::shared_ptr<j::IO> io;
	j::Store store;
	State recovered;
	j::Truncation truncated;  // what the recovery reported it cut
	Owned(fl::filesystem& disk, bool create) : io(directory(disk, "own")), store(io, limits) {
		if (create) { store.create(identity(7)); }
		else {
			truncated = store.recover([&](std::uint64_t, std::string_view bytes) { recovered.batches.emplace_back(bytes); },
				[&](const j::Frontier&, j::ArtifactReader& bundle, std::span<j::ArtifactReader>) { recovered.bundle = read(bundle); }).truncated;
			check(store.frontier().truncated == truncated, "the session's frontier keeps the recovery's report");
		}
		while (!store.inventory_step(64).complete) {}
	}
	void append(const std::string& batch) { auto reservation = store.reserve_append(j::AdmissionClass::Normal, batch.size()); store.append(*reservation, batch); }
	void checkpoint(const std::string& bundle) { write_checkpoint(store, bundle, [] {}); }
	std::size_t reclaim() {
		std::size_t removed = 0, quiet = 0;
		while (quiet < 2) { const auto step = store.reclaim_step(16).removed; removed += step; quiet = step ? 0 : quiet + 1; }
		return removed;
	}
};
const State x_state{"x-state", {"x-2"}};
fl::filesystem owned_base(bool plain) {
	auto disk = settled_disk(plain);
	{ Owned x(disk, true); x.append("x-1"); x.checkpoint("x-state"); x.append("x-2"); }
	fl::io(disk).flush_device();
	return disk;
}
// The owned journal recovers one of held(plain, steps). One without its manifest holds no
// journal: it is absent, and a create there succeeds and recovers empty.
Verify owned_verify(bool plain, std::vector<State> steps) {
	return [plain, steps](fl::filesystem& disk, const std::string& at) {
		const auto allowed = held(plain, steps);
		State state;
		const auto root = disk.list();
		const bool has_directory = std::find(root.begin(), root.end(), "own") != root.end();
		const auto names = has_directory ? disk.list("own") : std::vector<std::string>{};
		if (std::find(names.begin(), names.end(), "manifest") == names.end()) {
			state = absent;
			try { Owned again(disk, true); } catch (const std::exception& error) { check(false, std::string("a create where no manifest is succeeds: ") + error.what() + ", " + at); return; }
		}
		try { Owned x(disk, false); if (state != absent) { state = x.recovered; } else { check(x.recovered == State{}, "the created journal recovers empty: " + at); } }
		catch (const std::exception& error) { state.bundle = std::string("recover failed: ") + error.what(); }
		check(std::find(allowed.begin(), allowed.end(), state) != allowed.end(), "the owned journal recovers a state it held: " + show(state) + ", " + at);
	};
}
// O1: the create's first manifest after its data file and lock, then a first append. An
// interrupted create leaves no manifest, so the next create succeeds.
void owned_create(bool plain) {
	sweep("owned_create, " + mode_name(plain), settled_disk(plain), nothing, [](fl::filesystem& disk) { Owned x(disk, true); ++acked; x.append("x-1"); ++acked; },
		owned_verify(plain, {absent, State{}, State{"", {"x-1"}}}));
}
// O4 (docs/mechanisms/append.md): appends on one barrier each, the manifest untouched. An empty
// batch, one that spans sectors and a small one; recovery returns whole batches only, then an
// append after it recovers in place.
void owned_append(bool plain) {
	std::string spanning;
	for (int i = 0; spanning.size() < 3000; ++i) { spanning += "x-4." + std::to_string(i) + ';'; }
	std::vector<State> steps{x_state};
	for (const auto& batch : {std::string(), spanning, std::string("x-5")}) { steps.push_back(steps.back()); steps.back().batches.push_back(batch); }
	const auto verify = owned_verify(plain, steps);
	sweep("owned_append, " + mode_name(plain), owned_base(plain), nothing, [steps](fl::filesystem& disk) {
		Owned x(disk, false);
		const std::string manifest(disk.view("own/manifest"));
		for (std::size_t i = 1; i < steps.size(); ++i) { x.append(steps[i].batches.back()); ++acked; }
		check(std::string(disk.view("own/manifest")) == manifest, "the appends leave the manifest as the checkpoint wrote it");
	}, [verify](fl::filesystem& disk, const std::string& at) {
		verify(disk, at);
		State before;
		try { Owned x(disk, false); before = x.recovered; x.append("after"); } catch (const std::exception& error) { check(false, std::string("an append after the recovery: ") + error.what() + ", " + at); return; }
		before.batches.push_back("after");
		try { Owned y(disk, false); check(y.recovered == before, "an append after the recovery recovers in place: " + show(y.recovered) + ", " + at); }
		catch (const std::exception& error) { check(false, std::string("the recovery after an append threw ") + error.what() + ": " + at); }
	});
}
// O4's recovery rule, image by image: a batch whose payload or header did not reach the disk ends
// the log and is reported, left in place until the first append cuts it (D216), so an append after
// it recovers in place; a damaged batch with a whole one after it is Corruption, nothing cut.
void owned_tail(bool plain) {
	const std::string data = "journal-0000000000000001", t2(1000, '2');
	const auto base = [&] { auto disk = settled_disk(plain); { Owned x(disk, true); x.append("t-1"); x.append(t2); } fl::io(disk).flush_device(); return disk; }();
	const auto end = base.view("own/" + data).size();
	// The bytes of a whole third batch at the end, as an append writes them.
	const auto appended = [&](const std::string& batch) { auto disk = base.snapshot(); { Owned x(disk, false); x.append(batch); } return std::string(disk.view("own/" + data).substr(end)); };
	const auto third = appended(std::string(1000, '3'));
	// A third batch whose payload holds the first batch's bytes, header and all.
	const auto nested = appended(std::string(base.view("own/" + data).substr(28, 24 + 3)) + std::string(600, 'p'));
	const auto write = [](fl::filesystem& disk, const std::string& name, std::uint64_t at, std::string_view bytes) {
		auto file = directory(disk, "own")->open_existing(name); file->write_at(at, bytes); file->sync();
	};
	// Recovery returns the whole batches and reports the tail (D213), leaving the file as it was, so a
	// second recovery reports the same; the first append cuts it (D216), and the clean reopen after
	// it reports nothing.
	const auto recovers = [&](fl::filesystem& disk, const std::vector<std::string>& expected, j::Truncation cut, const std::string& what) {
		try {
			const std::string image(disk.view("own/" + data));
			const auto reported = [&](const Owned& x, const std::string& which) {
				check(x.recovered.batches == expected, what + ": " + which + " recovers the whole batches, " + show(x.recovered));
				check(x.truncated == cut && std::string(disk.view("own/" + data)) == image, what + ": " + which + " reports " + std::to_string(cut.bytes) + " bytes and " +
					std::to_string(cut.batches) + " batches, got " + std::to_string(x.truncated.bytes) + " and " + std::to_string(x.truncated.batches) + ", the file as it was");
			};
			{ Owned x(disk, false); reported(x, "the recovery"); }
			{
				Owned x(disk, false); reported(x, "a second recovery");
				x.append("t-4");
				check(x.store.frontier().truncated == cut, what + ": the session's frontier keeps the report after an append");
				check(disk.view("own/" + data).size() == image.size() - cut.bytes + 24 + 3, what + ": the first append cuts the tail and writes its batch at the end");
			}
			Owned y(disk, false); auto after = expected; after.push_back("t-4");
			check(y.recovered.batches == after, what + ": an append after it recovers in place, " + show(y.recovered));
			check(y.truncated == j::Truncation{}, what + ": the clean reopen reports nothing truncated");
		} catch (const std::exception& error) { check(false, what + ": " + error.what()); }
	};
	const std::vector<std::string> two{"t-1", t2};
	{ auto disk = base.snapshot(); recovers(disk, two, {}, "a clean tail, " + mode_name(plain)); }
	struct Image { std::string what, bytes; std::uint64_t batches; };
	for (const auto& [what, image, batches] : std::vector<Image>{
			{"the payload's second half unwritten", third.substr(0, 24 + 500) + std::string(500, '\0'), 1},
			{"the payload's last byte unwritten", third.substr(0, third.size() - 1) + '\0', 1},
			{"the header's second half unwritten", third.substr(0, 12) + std::string(third.size() - 12, '\0'), 0},
			{"the header alone", third.substr(0, 24), 1},
			{"a header's prefix", third.substr(0, 23), 0},
			{"zeros", std::string(third.size(), '\0'), 0},
			{"a payload holding a batch's bytes, its end unwritten", nested.substr(0, 24 + 27 + 100) + std::string(nested.size() - 24 - 27 - 100, '\0'), 1}}) {
		auto disk = base.snapshot(); write(disk, data, end, image);
		recovers(disk, two, {image.size(), batches}, what + ", " + mode_name(plain));
	}
	// A damaged t-2 with the whole third batch after it: Corruption, the file as it was.
	auto disk = base.snapshot(); write(disk, data, end, third);
	write(disk, data, end - 500, "D");
	const std::string damaged(disk.view("own/" + data));
	bool refused = false;
	try { Owned x(disk, false); } catch (const j::Corruption&) { refused = true; }
	check(refused, "a damaged batch before a whole one is Corruption, " + mode_name(plain));
	check(std::string(disk.view("own/" + data)) == damaged, "the refused recovery truncates nothing, " + mode_name(plain));
	// The same damage in the last batch reads as its torn tail: t-2's 1,024 bytes, its header whole.
	auto last = base.snapshot(); write(last, data, end - 500, "D");
	recovers(last, {"t-1"}, {24 + 1000, 1}, "a damaged last batch, " + mode_name(plain));
	// Damage before a batch whose header never reached the disk reads as the tail too (D213): t-2
	// damaged, t-3's header lost; recovery cuts both, 2,048 bytes, and reports them.
	auto lost = base.snapshot(); write(lost, data, end, std::string(24, '\0') + third.substr(24));
	write(lost, data, end - 500, "D");
	recovers(lost, {"t-1"}, {2 * (24 + 1000), 1}, "a damaged batch before a lost header, " + mode_name(plain));
	std::cout << "owned_tail, " << mode_name(plain) << '\n';
}
// D215 (append.md, "A failed barrier"): a failed barrier never costs an acknowledged batch. The
// append throws and fences the store, which truncates the data file to its last acknowledged batch
// and syncs it; a recovery writes the last batch it keeps again before its barrier (D217). Per
// barrier outcome of t-2, appended in the session that created the journal and acknowledged t-1,
// and per kill after each mutation of the append and its fence, by value: a power loss; the
// same-boot reopen (its rewrite of t-2 or t-1 included) and the append after it, the power cut
// after each of their mutations; and the reopen killed.
using Batches = std::vector<std::string>;
std::string shown(const Batches& batches) {
	std::string text = "{";
	for (const auto& batch : batches) { text += " " + (batch.size() > 8 ? std::to_string(batch.size()) + " bytes" : batch); }
	return text + " }";
}
std::string told(const j::Truncation& report) { return "{" + std::to_string(report.bytes) + ", " + std::to_string(report.batches) + "}"; }
const std::string owned_data = "journal-0000000000000001";
Batches recovered_after_power_loss(const fl::filesystem& disk, std::size_t draw, std::uint64_t seed) {
	auto cut = disk.snapshot(); crash_with(cut, seed, draw);
	Owned y(cut, false); return y.recovered.batches;
}
// D216, D217 and D218 (append.md, "The first append"), on owned_tail's "payload's second half
// unwritten" image: a reader-only open rewrites its last batch in place (the file's bytes
// unchanged), cuts nothing and reports the tail; a recovery killed, or cut by power, after each of
// its mutations leaves the next one the whole batches and the same report; the session's first
// append, killed after each of its mutations (the cut, its sync, the batch's two writes), leaves
// the next recovery the whole batches and, until the cut, the same report; a power cut there
// recovers the whole batches, or with the batch once it is acknowledged (full mode), then appends
// in place.
void owned_killed_report(bool plain) {
	const std::string data = "journal-0000000000000001", t2(1000, '2');
	const auto base = [&] { auto disk = settled_disk(plain); { Owned x(disk, true); x.append("t-1"); x.append(t2); } fl::io(disk).flush_device(); return disk; }();
	const auto end = base.view("own/" + data).size();
	std::string third;
	{ auto disk = base.snapshot(); { Owned x(disk, false); x.append(std::string(1000, '3')); } third = std::string(disk.view("own/" + data).substr(end)); }
	const std::string image = third.substr(0, 24 + 500) + std::string(500, '\0');
	auto torn = base.snapshot();
	{ auto file = directory(torn, "own")->open_existing(data); file->write_at(end, image); file->sync(); }
	fl::io(torn).flush_device();
	const std::string bytes(torn.view("own/" + data));
	const j::Truncation expected{image.size(), 1}, none{};
	const Batches whole{"t-1", t2}, three{"t-1", t2, "t-3"};
	const auto name = [&](const std::string& what) { return what + ", " + mode_name(plain); };
	const auto recovered = [&](fl::filesystem& disk, Batches& got) {
		j::Journal journal(directory(disk, "own"));
		return journal.recover([&](std::uint64_t, std::string_view batch) { got.emplace_back(batch); }).truncated;
	};
	// A reader-only open: the last batch's header and payload written again in place, its data and
	// directory syncs and the device flush, no truncate; the file's bytes as they were.
	std::uint64_t recovery = 0;
	{
		auto disk = torn.snapshot();
		const auto start = disk.mutations(), writes = disk.operations(fl::op::write), truncates = disk.operations(fl::op::truncate), flushes = disk.operations(fl::op::flush_device);
		Batches got; const auto report = recovered(disk, got);
		recovery = disk.mutations() - start;
		check(report == expected && got == whole, name("the recovery reports the torn tail, 1,024 bytes and 1 batch"));
		check(recovery == 5 && disk.operations(fl::op::write) - writes == 2 && disk.operations(fl::op::flush_device) - flushes == 1 && disk.operations(fl::op::truncate) == truncates && std::string(disk.view("own/" + data)) == bytes,
			name("a reader-only open rewrites the last batch in place, then its data file's SyncData, the directory sync and a device flush, and cuts nothing: " + std::to_string(recovery) + " mutations"));
	}
	for (std::uint64_t cut = 0; cut <= recovery; ++cut) {
		for (std::size_t draw = 0; draw < draws; ++draw) {
			auto disk = torn.snapshot();
			disk.power_off_after(cut);
			{ Batches ignored; try { recovered(disk, ignored); } catch (const std::exception&) {} }
			crash_with(disk, cut * 7919 + draw, draw);
			const auto at = name("the recovery cut by power at " + std::to_string(cut) + " of " + std::to_string(recovery) + ", draw " + std::to_string(draw));
			try {
				Batches got; const auto report = recovered(disk, got);
				check(got == whole && report == expected, "the same bytes rewritten in place: the next recovery returns the whole batches and reports the same: " + at);
			} catch (const std::exception& error) { check(false, "the next recovery threw " + std::string(error.what()) + ": " + at); }
		}
	}
	for (std::uint64_t kill = 0; kill < recovery; ++kill) {
		auto disk = torn.snapshot();
		disk.power_off_after(kill);
		{ Batches ignored; try { recovered(disk, ignored); } catch (const std::exception&) {} }
		disk.power_on();
		const auto at = name("the recovery killed at " + std::to_string(kill) + " of " + std::to_string(recovery));
		try {
			Batches got; const auto report = recovered(disk, got);
			check(got == whole && report == expected && std::string(disk.view("own/" + data)) == bytes, "the next recovery returns the whole batches and reports the same: " + at);
		} catch (const std::exception& error) { check(false, "the next recovery threw " + std::string(error.what()) + ": " + at); }
	}
	// The first append: the cut and its sync, t-3's header and payload, its barrier. Per kill point,
	// what the next recovery reports and returns.
	std::uint64_t appending = 0;
	{
		auto disk = torn.snapshot(); j::Journal journal(directory(disk, "own")); journal.recover([](std::uint64_t, std::string_view) {});
		const auto start = disk.mutations(), syncs = disk.syncs();
		journal.append_batch("t-3");
		appending = disk.mutations() - start;
		check(appending == 5 && disk.syncs() - syncs == 2 && disk.view("own/" + data).size() == end + 24 + 3,
			name("the first append is the cut and its sync, then its batch and barrier: " + std::to_string(appending) + " mutations"));
		check(std::string(disk.view("own/" + data)).substr(0, end) == bytes.substr(0, end), name("the kept batches' bytes as they were"));
	}
	struct Point { j::Truncation report; Batches batches; };
	const std::vector<Point> points{{expected, whole}, {none, whole}, {none, whole}, {{24, 1}, whole}, {none, three}};
	check(points.size() == appending, name("a kill point per mutation of the first append"));
	for (std::uint64_t kill = 0; kill < std::min<std::uint64_t>(appending, points.size()); ++kill) {
		auto disk = torn.snapshot();
		{
			j::Journal journal(directory(disk, "own")); journal.recover([](std::uint64_t, std::string_view) {});
			disk.power_off_after(kill);
			try { journal.append_batch("t-3"); } catch (const std::exception&) {}
		}
		disk.power_on();
		const auto at = name("the first append killed at " + std::to_string(kill) + " of " + std::to_string(appending));
		try {
			Batches got; const auto report = recovered(disk, got);
			check(got == points[kill].batches && report == points[kill].report, "the next recovery returns " + shown(points[kill].batches) + " and reports " +
				std::to_string(points[kill].report.bytes) + " bytes, " + std::to_string(points[kill].report.batches) + " batches; got " + shown(got) + ", " +
				std::to_string(report.bytes) + " and " + std::to_string(report.batches) + ": " + at);
		} catch (const std::exception& error) { check(false, "the next recovery threw " + std::string(error.what()) + ": " + at); }
	}
	for (std::uint64_t cut = 0; cut <= appending; ++cut) {
		for (std::size_t draw = 0; draw < draws; ++draw) {
			auto disk = torn.snapshot();
			bool acknowledged = false;
			{
				j::Journal journal(directory(disk, "own")); journal.recover([](std::uint64_t, std::string_view) {});
				disk.power_off_after(cut);
				try { journal.append_batch("t-3"); acknowledged = true; } catch (const std::exception&) {}
			}
			crash_with(disk, cut * 7919 + draw, draw);
			const auto at = name("the first append cut at " + std::to_string(cut) + " of " + std::to_string(appending) + ", draw " + std::to_string(draw));
			try {
				Batches got;
				{ Owned y(disk, false); got = y.recovered.batches; y.append("t-4"); }
				check(acknowledged && !plain ? got == three : got == whole || got == three, "a power cut recovers " + shown(got) + ": " + at);
				auto again = got; again.push_back("t-4");
				Owned z(disk, false);
				check(z.recovered.batches == again && z.truncated == none, "an append after it recovers in place, nothing to report: " + shown(z.recovered.batches) + ", " + at);
			} catch (const std::exception& error) { check(false, "the recovery after the cut threw " + std::string(error.what()) + ": " + at); }
		}
	}
	std::cout << "owned_killed_report, " << mode_name(plain) << ": recovery " << recovery << " mutations, the first append " << appending << '\n';
}
// D218 (append.md, "The first append", its table): R1's outcome (a reported torn tail X, or none) x
// t-3's relation to X (its payload extends X's, or not) x the crash point x the mode. The first
// append after a reported tail cuts it and syncs the cut before it writes, so its bytes never
// complete X. Per kill point, by value, what the next recovery returns and reports; per power cut
// (240 seeds, the twelve draws in turn), what it returns (R1's batches always, X never whole), the
// bytes past them (sector by sector: t-3's, zeros or, before the cut is durable, X's; in full mode
// nothing once the cut is synced and t-3 unwritten), the report those bytes make, and an append after it
// recovering in place. Then the cut or its sync failing, through each append path.
void owned_first_append(bool plain) {
	constexpr std::uint64_t seeds = 240;
	const std::string t2(1000, '2'), x_batch(1000, '3');
	const auto base = [&] { auto disk = settled_disk(plain); { Owned x(disk, true); x.append("t-1"); x.append(t2); } fl::io(disk).flush_device(); return disk; }();
	const auto end = base.view("own/" + owned_data).size();
	// A batch's bytes as an append at the end writes them.
	const auto appended = [&](const std::string& batch) { auto disk = base.snapshot(); { Owned x(disk, false); x.append(batch); } return std::string(disk.view("own/" + owned_data).substr(end)); };
	const std::string x_image = appended(x_batch).substr(0, 24 + 500) + std::string(500, '\0');
	auto torn = base.snapshot();
	{ auto file = directory(torn, "own")->open_existing(owned_data); file->write_at(end, x_image); file->sync(); }
	fl::io(torn).flush_device();
	const Batches whole{"t-1", t2}, with_x{"t-1", t2, x_batch};
	const j::Truncation none{}, tail{x_image.size(), 1}, header{24, 1};
	const auto recovered = [](fl::filesystem& disk, Batches& got) {
		j::Journal journal(directory(disk, "own"));
		return journal.recover([&](std::uint64_t, std::string_view batch) { got.emplace_back(batch); }).truncated;
	};
	// The bytes past R1's batches, sector by sector: each `image`'s bytes there, or zeros.
	const auto sectors_of = [&](std::string_view past, const std::string& image, bool zeros) {
		for (std::uint64_t at = end; at < end + past.size();) {
			const auto next = std::min<std::uint64_t>((at / fl::detail::sector + 1) * fl::detail::sector, end + past.size());
			const auto got = past.substr(at - end, next - at);
			const bool theirs = at - end + got.size() <= image.size() && got == std::string_view(image).substr(at - end, got.size());
			if (!theirs && !(zeros && got.find_first_not_of('\0') == std::string_view::npos)) { return false; }
			at = next;
		}
		return true;
	};
	// The report the bytes past R1's batches make: all of them, and a batch if a header verifies there.
	const auto report_of = [&](std::string_view past, const std::string& t3_image) {
		const bool header = past.size() >= 24 && (past.starts_with(std::string_view(x_image).substr(0, 24)) || past.starts_with(std::string_view(t3_image).substr(0, 24)));
		return j::Truncation{past.size(), header ? 1u : 0u};
	};
	std::size_t cuts = 0;
	for (const bool reported : {true, false}) {
		const auto& image = reported ? torn : base;
		for (const auto& [relation, t3] : std::vector<std::pair<std::string, std::string>>{{"t-3 extends X", std::string(10000, '3')}, {"t-3 does not extend X", std::string(10000, '4')}}) {
			const auto t3_image = appended(t3);
			const Batches three{"t-1", t2, t3};
			const auto name = std::string(reported ? "a reported tail" : "no tail") + ", " + relation + ", " + mode_name(plain);
			// The uncut first append: its mutations and syncs (A3: two barriers after a reported tail).
			std::uint64_t total = 0;
			{
				auto disk = image.snapshot(); Batches got; check(recovered(disk, got) == (reported ? tail : none) && got == whole, "R1 returns {t-1, t-2} and reports " + std::string(reported ? "X" : "nothing") + ": " + name);
				j::Journal journal(directory(disk, "own")); journal.recover([](std::uint64_t, std::string_view) {});
				const auto start = disk.mutations(), syncs = disk.syncs(), truncates = disk.operations(fl::op::truncate);
				journal.append_batch(t3);
				total = disk.mutations() - start;
				check(total == (reported ? 5u : 3u) && disk.syncs() - syncs == (reported ? 2u : 1u) && disk.operations(fl::op::truncate) - truncates == (reported ? 1u : 0u),
					"the first append is " + std::string(reported ? "the cut, its sync, " : "") + "its two writes and its barrier: " + std::to_string(total) + " mutations, " + std::to_string(disk.syncs() - syncs) + " syncs, " + name);
			}
			// Killed after each mutation (the page cache kept): the next recovery, by value.
			struct Point { Batches batches; j::Truncation report; };
			const std::vector<Point> points = reported
				? std::vector<Point>{{whole, tail}, {whole, none}, {whole, none}, {whole, header}, {three, none}, {three, none}}
				: std::vector<Point>{{whole, none}, {whole, header}, {three, none}, {three, none}};
			for (std::uint64_t kill = 0; kill <= total && kill < points.size(); ++kill) {
				auto killed = image.snapshot();
				{ j::Journal journal(directory(killed, "own")); journal.recover([](std::uint64_t, std::string_view) {}); killed.power_off_after(kill); try { journal.append_batch(t3); } catch (const std::exception&) {} }
				killed.power_on();
				const auto at = name + ", cut after " + std::to_string(kill) + " of " + std::to_string(total);
				{
					auto disk = killed.snapshot();
					try {
						Batches got; const auto report = recovered(disk, got);
						check(got == points[kill].batches && report == points[kill].report, "killed: the next recovery returns " + shown(points[kill].batches) + " and reports {" + std::to_string(points[kill].report.bytes) + ", " +
							std::to_string(points[kill].report.batches) + "}, got " + shown(got) + " and {" + std::to_string(report.bytes) + ", " + std::to_string(report.batches) + "}: " + at);
					} catch (const std::exception& error) { check(false, "killed: the next recovery threw " + std::string(error.what()) + ": " + at); }
				}
				// What a power loss keeps, per point: the cut (truncate), its sync, t-3's two writes, its barrier.
				const bool cut_made = reported && kill >= 1, cut_synced = !reported || kill >= 2, unwritten = kill <= (reported ? 2u : 0u);
				const bool written = kill >= (reported ? 4u : 2u), acknowledged = kill == total;
				for (std::uint64_t seed = 0; seed < seeds; ++seed) {
					++cuts;
					auto disk = killed.snapshot();
					crash_with(disk, seed * 7919 + 13, seed % draws);
					const auto where = at + ", seed " + std::to_string(seed);
					try {
						Batches got; j::Truncation report;
						{ Owned y(disk, false); got = y.recovered.batches; report = y.truncated; }
						check(got != with_x, "a power loss never returns the reported batch X whole: " + where);
						check(got == whole || (written && got == three), "a power loss returns {t-1, t-2}" + std::string(written ? " or with t-3" : "") + ", got " + shown(got) + ": " + where);
						check(!(acknowledged && !plain) || got == three, "full mode keeps the acknowledged t-3: " + where);
						const std::string past(disk.view("own/" + owned_data).substr(end));
						if (got == whole) {
							// Before the cut, X's bytes as they were; once it is made, X's sectors or zeros (the
							// cut, a size between); once its sync returned and before t-3's writes, nothing (plain: or
							// X's sectors or zeros, the cut ordered, not persisted); once t-3's writes began, t-3's sectors
							// or zeros (plain: or, the cut's epoch lost, X's sectors or zeros and nothing of t-3).
							const bool held = reported && !cut_made ? past == x_image
								: !cut_synced ? sectors_of(past, x_image, true)
								: unwritten ? past.empty() || (plain && reported && sectors_of(past, x_image, true))
								: sectors_of(past, t3_image, true) || (plain && reported && sectors_of(past, x_image, true));
							check(held, "the bytes past {t-1, t-2} are " + std::string(reported && !cut_made ? "X's" : !cut_synced ? "X's sectors or zeros" : unwritten ? "nothing" + std::string(plain && reported ? " or X's sectors or zeros" : "") : "t-3's sectors or zeros") +
								", got " + std::to_string(past.size()) + " bytes: " + where);
							check(report == report_of(past, t3_image), "the report is the bytes past {t-1, t-2}: " + told(report_of(past, t3_image)) + ", got " + told(report) + ": " + where);
						} else if (got == three) {
							check(past == t3_image && report == none, "t-3 whole, nothing past it, nothing reported: " + told(report) + ", " + where);
						}
						{ Owned y(disk, false); y.append("t-4"); }
						auto again = got; again.push_back("t-4");
						Owned z(disk, false);
						check(z.recovered.batches == again && z.truncated == none, "an append after it recovers in place: " + shown(z.recovered.batches) + ", " + where);
					} catch (const std::exception& error) { check(false, "the recovery after a power loss threw " + std::string(error.what()) + ": " + where); }
				}
			}
		}
	}
	// The cut or its sync failing, before or after its effect, through each append path: the append
	// throws EIO and fences before any write, and a later one is refused with no mutation; a power
	// loss right after returns R1's batches, never X; the same-boot recovery returns them and reports
	// the tail if the cut did not take effect, nothing if it did, and a power loss keeps both; an
	// append after it survives a power loss (plain: R1's batches, or with it).
	const auto t3 = std::string(10000, '3');
	using Path = std::function<void(Owned*, j::Journal*, const std::string&)>;
	const std::vector<std::pair<std::string, Path>> paths{
		{"Store::append", [](Owned* x, j::Journal*, const std::string& batch) { x->append(batch); }},
		{"Store::begin_append", [](Owned* x, j::Journal*, const std::string& batch) {
			auto operation = x->store.begin_append(std::move(*x->store.reserve_append(j::AdmissionClass::Normal, batch.size())), batch); j::drive_synchronously(*operation); operation->result(); }},
		{"Journal::append_batch", [](Owned*, j::Journal* journal, const std::string& batch) { journal->append_batch(batch); }},
		{"Journal::begin_append", [](Owned*, j::Journal* journal, const std::string& batch) {
			auto operation = journal->begin_append(batch); j::drive_synchronously(*operation); journal->finish_append(operation); }}};
	struct Failure { std::string what; fl::fault rule; j::Truncation report; };
	const std::vector<Failure> failures{
		{"the cut fails", fl::fault{fl::op::truncate, 1, EIO, false, false}, tail},
		{"the cut lands, then fails", fl::fault{fl::op::truncate, 1, EIO, true, false}, none},
		{"the cut's sync fails, bytes dropped", fl::fault{fl::op::sync, 1, EIO, false, false}, tail},
		{"the cut's sync fails, pages kept clean", fl::fault{fl::op::sync, 1, EIO, false, true}, none},
		{"the cut's sync runs, then fails", fl::fault{fl::op::sync, 1, EIO, true, false}, none}};
	for (const auto& [path, run] : paths) {
		for (const auto& [what, rule, report] : failures) {
			const auto at = path + ": " + what + ", " + mode_name(plain);
			auto disk = torn.snapshot();
			{
				const bool store_path = path.starts_with("Store");
				std::optional<Owned> x; std::optional<j::Journal> journal;
				if (store_path) { x.emplace(disk, false); } else { journal.emplace(directory(disk, "own")); journal->recover([](std::uint64_t, std::string_view) {}); }
				Owned* owned = x ? &*x : nullptr; j::Journal* raw = journal ? &*journal : nullptr;
				disk.add_fault(rule);
				const auto writes = disk.operations(fl::op::write);
				bool eio = false;
				try { run(owned, raw, t3); } catch (const std::system_error& error) { eio = error.code().value() == EIO; } catch (const std::exception& error) { check(false, "the append threw " + std::string(error.what()) + ": " + at); }
				const bool fenced = store_path ? x->store.fenced() : journal->fenced();
				check(eio && fenced && disk.operations(fl::op::write) == writes, "the append fails with EIO, fenced, before any write: " + at);
				disk.clear_faults();
				const auto mutations = disk.mutations();
				bool refused = false;
				try { run(owned, raw, "t-4"); } catch (const std::logic_error&) { refused = true; } catch (const std::exception& error) { check(false, "a later append threw " + std::string(error.what()) + ": " + at); }
				check(refused && disk.mutations() == mutations, "a later append is refused and changes nothing: " + at);
			}
			disk.power_on();
			for (std::size_t draw = 0; draw < draws; ++draw) {
				try {
					const auto kept = recovered_after_power_loss(disk, draw, draw * 7919 + 17);
					check(kept == whole, "a power loss right after the failed cut returns {t-1, t-2}, never X, got " + shown(kept) + ": " + at + ", draw " + std::to_string(draw));
				} catch (const std::exception& error) { check(false, "the recovery after a power loss threw " + std::string(error.what()) + ": " + at + ", draw " + std::to_string(draw)); }
			}
			try {
				{ Batches got; const auto r2 = recovered(disk, got); check(got == whole && r2 == report, "the same-boot recovery returns {t-1, t-2} and reports " + told(report) + ", got " + shown(got) + " and " + told(r2) + ": " + at); }
				for (std::size_t draw = 0; draw < draws; ++draw) {
					auto cut = disk.snapshot(); crash_with(cut, draw * 31 + 19, draw);
					Batches got; const auto r3 = recovered(cut, got);
					check(got == whole && r3 == report, "a power loss after it keeps its batches and report, got " + shown(got) + " and " + told(r3) + ": " + at + ", draw " + std::to_string(draw));
				}
				{ Owned y(disk, false); y.append("t-4"); }
				const Batches after{"t-1", t2, "t-4"};
				for (std::size_t draw = 0; draw < draws; ++draw) {
					const auto kept = recovered_after_power_loss(disk, draw, draw);
					check(kept == after || (plain && kept == whole), "a power loss after its append keeps " + shown(after) + std::string(plain ? " or {t-1, t-2}" : "") + ", got " + shown(kept) + ": " + at + ", draw " + std::to_string(draw));
				}
			} catch (const std::exception& error) { check(false, "the recovery after the failed cut threw " + std::string(error.what()) + ": " + at); }
		}
	}
	std::cout << "owned_first_append, " << mode_name(plain) << ": " << cuts << " power cuts\n";
}
void failed_barrier_with(bool plain, const std::string& failed) {
	// The session that appends t-2: it creates the journal and appends t-1, made durable.
	const auto session = [](fl::filesystem& disk) { auto x = std::make_unique<Owned>(disk, true); x->append("t-1"); fl::io(disk).flush_device(); return x; };
	const auto base = [&] { auto disk = settled_disk(plain); session(disk); return disk; }();
	const auto acknowledged_end = base.view("own/" + owned_data).size();
	const Batches one{"t-1"}, two{"t-1", failed};
	enum class Barrier { succeeded, dropped, kept, ran };
	struct Outcome { std::string what; Barrier barrier; std::optional<fl::fault> rule; };
	for (const auto& [what, barrier, rule] : std::vector<Outcome>{
			{"the barrier succeeded", Barrier::succeeded, std::nullopt},
			{"the barrier failed, its bytes dropped", Barrier::dropped, fl::fault{fl::op::sync, 1, EIO, false, false}},
			{"the barrier failed, its pages kept clean", Barrier::kept, fl::fault{fl::op::sync, 1, EIO, false, true}},
			{"the barrier ran, then failed", Barrier::ran, fl::fault{fl::op::sync, 1, EIO, true, false}}}) {
		const bool fails = barrier != Barrier::succeeded;
		const auto name = what + ", " + std::to_string(failed.size()) + "-byte batch, " + mode_name(plain);
		// The whole append: its writes, its barrier and, when that fails, the fence's truncate and sync.
		std::uint64_t writes = 0, total = 0;
		try {
			auto disk = settled_disk(plain);
			auto session_x = session(disk); auto& x = *session_x;
			if (rule) { disk.add_fault(*rule); }
			const auto mutations = disk.mutations(), wrote = disk.operations(fl::op::write), truncates = disk.operations(fl::op::truncate);
			bool threw = false;
			try { x.append(failed); } catch (const std::system_error& error) { threw = error.code().value() == EIO; }
			total = disk.mutations() - mutations; writes = disk.operations(fl::op::write) - wrote;
			check(threw == fails && x.store.fenced() == fails, "the append " + std::string(fails ? "fails with EIO and fences the store" : "is acknowledged") + ": " + name);
			if (fails) {
				check(total == writes + 3 && disk.operations(fl::op::truncate) - truncates == 1 && disk.view("own/" + owned_data).size() == acknowledged_end,
					"the fence truncates the data file to its last acknowledged batch, then syncs it: " + std::to_string(total) + " mutations, " + name);
				const std::string image(disk.view("own/" + owned_data));
				const auto fenced = disk.mutations();
				bool refused = false;
				try { x.append("t-3"); } catch (const std::logic_error&) { refused = true; }
				check(refused && disk.mutations() == fenced && std::string(disk.view("own/" + owned_data)) == image, "a later append is refused and writes nothing: " + name);
			} else { check(total == writes + 1, "an acknowledged append is its writes and one barrier: " + name); }
		} catch (const std::exception& error) { check(false, "the store: " + std::string(error.what()) + ", " + name); continue; }
		for (std::uint64_t kill = 0; kill <= total; ++kill) {
			auto killed = settled_disk(plain);
			{
				auto x = session(killed);
				if (rule) { killed.add_fault(*rule); }
				killed.power_off_after(kill);
				try { x->append(failed); } catch (const std::exception&) {}
			}
			killed.power_on(); killed.clear_faults();
			const auto at = name + ", killed at " + std::to_string(kill) + " of " + std::to_string(total);
			// What the page cache holds (the same-boot reopen) and what a power loss may keep, per
			// point: the writes cut; the barrier's call made; the fence's truncate made; its sync made.
			const bool written = kill >= writes, called = kill > writes, truncated = fails && kill > writes + 1, discarded = fails && kill == total;
			const Batches reopened = !written ? one : !called ? two : barrier == Barrier::dropped || truncated ? one : two;
			std::vector<Batches> lost;
			if (!written) { lost = {one}; }
			else if (!called) { lost = {one, two}; }
			else if (barrier == Barrier::dropped || barrier == Barrier::kept) { lost = {one}; }
			else if (plain) { lost = {one, two}; }
			else if (barrier == Barrier::succeeded) { lost = {two}; }
			else { lost = discarded ? std::vector<Batches>{one} : truncated ? std::vector<Batches>{one, two} : std::vector<Batches>{two}; }
			const auto allowed_lost = [&](const Batches& kept) { return std::find(lost.begin(), lost.end(), kept) != lost.end(); };
			for (std::size_t draw = 0; draw < draws; ++draw) {
				try {
					const auto kept = recovered_after_power_loss(killed, draw, kill * 7919 + draw);
					check(allowed_lost(kept), "a power loss recovers " + shown(kept) + ": " + at + ", draw " + std::to_string(draw));
				} catch (const std::exception& error) { check(false, "the recovery after a power loss threw " + std::string(error.what()) + ": " + at + ", draw " + std::to_string(draw)); }
			}
			// The same-boot reopen, then an append after it, cut after each of their mutations: the
			// reopen returns what the page cache holds; once it returned, a power loss keeps it in both
			// modes (D218) and, once acknowledged, the append (full mode; plain: or not).
			auto after = reopened; after.push_back("t-3");
			sweep("the reopen and an append, " + at, killed, nothing, [reopened, at](fl::filesystem& disk) {
				Owned y(disk, false);
				check(y.recovered.batches == reopened, "a same-boot reopen recovers " + shown(reopened) + ", got " + shown(y.recovered.batches) + ": " + at);
				++acked; y.append("t-3"); ++acked;
			}, [&](fl::filesystem& disk, const std::string& cut) {
				Batches kept;
				try { Owned z(disk, false); kept = z.recovered.batches; z.append("t-4"); }
				catch (const std::exception& error) { check(false, "the recovery after the cut threw " + std::string(error.what()) + ": " + cut); return; }
				// Once the reopen returned, its device flush keeps what it returned in both modes (D218);
				// plain mode orders t-3 without persisting it.
				const bool held = (acked == 0 && (allowed_lost(kept) || kept == reopened)) || (acked == 1 && (kept == reopened || kept == after))
					|| (acked == 2 && (kept == after || (plain && kept == reopened)));
				check(held, "the cut after " + std::to_string(acked) + " acknowledged steps recovers " + shown(kept) + ": " + cut);
				auto again = kept; again.push_back("t-4");
				try { Owned w(disk, false); check(w.recovered.batches == again, "an append after it recovers in place, " + shown(w.recovered.batches) + ": " + cut); }
				catch (const std::exception& error) { check(false, "the recovery after an append threw " + std::string(error.what()) + ": " + cut); }
			});
			// The reopen killed after each of its mutations: a second same-boot reopen recovers the
			// same, and an append after it survives a power loss (plain: the reopen's batches, or with it).
			std::uint64_t reopening = 0;
			{ auto disk = killed.snapshot(); const auto before = disk.mutations(); Owned y(disk, false); reopening = disk.mutations() - before; }
			for (std::uint64_t again = 0; again < reopening; ++again) {
				auto dead = killed.snapshot();
				{ dead.power_off_after(again); try { Owned y(dead, false); } catch (const std::exception&) {} }
				dead.power_on();
				const auto where = at + ", the reopen killed at " + std::to_string(again) + " of " + std::to_string(reopening);
				try {
					{ Owned y(dead, false); check(y.recovered.batches == reopened, "the second reopen recovers " + shown(reopened) + ", got " + shown(y.recovered.batches) + ": " + where); y.append("t-3"); }
					for (std::size_t draw = 0; draw < draws; ++draw) {
						const auto kept = recovered_after_power_loss(dead, draw, again * 7919 + draw);
						check(kept == after || (plain && kept == reopened), "a power loss after its append keeps " + shown(after) + std::string(plain ? " or " + shown(reopened) : "") + ", got " + shown(kept) + ": " + where + ", draw " + std::to_string(draw));
					}
				} catch (const std::exception& error) { check(false, "the second reopen threw " + std::string(error.what()) + ": " + where); }
			}
		}
	}
	std::cout << "owned_failed_barrier, " << std::to_string(failed.size()) << "-byte batch, " << mode_name(plain) << '\n';
}
// A 3-byte batch shares its page with the next append's start; a 10,000-byte one spans pages the
// next append never writes, so only the recovery's rewrite makes them durable.
void owned_failed_barrier(bool plain) { failed_barrier_with(plain, "t-2"); failed_barrier_with(plain, std::string(10000, '2')); }
// t-2's barrier fails with its pages kept clean in a reopened session and the process dies before
// the fence: t-2 was never acknowledged. The same-boot recovery's barrier then fails (pages kept
// clean, bytes dropped, or after it ran), or its rewrite of t-2 does, so it throws; or its first
// append fails and fences. Recovery writes t-2 again before its barrier (D217), so a barrier that
// runs makes it durable, and one that fails leaves it to the next recovery. Checked by value: the
// next recovery's batches and report, and an append after it surviving a power loss.
void owned_recovery_fails(bool plain) {
	for (const std::string failed : {std::string("t-2"), std::string(10000, '2')}) {
		const auto base = [&] { auto disk = settled_disk(plain); { Owned x(disk, true); x.append("t-1"); } fl::io(disk).flush_device(); return disk; }();
		const auto acknowledged_end = base.view("own/" + owned_data).size();
		const fl::fault kept_rule{fl::op::sync, 1, EIO, false, true};
		const auto name = std::to_string(failed.size()) + "-byte t-2, " + mode_name(plain);
		// The failed append: its writes, its barrier, the fence's truncate and sync.
		std::uint64_t total = 0;
		{
			auto disk = base.snapshot(); Owned x(disk, false); disk.add_fault(kept_rule);
			const auto before = disk.mutations();
			try { x.append(failed); } catch (const std::exception&) {}
			total = disk.mutations() - before;
		}
		// Killed after t-2's writes and its barrier's call, before the fence's truncate.
		auto killed = base.snapshot();
		{ Owned x(killed, false); killed.add_fault(kept_rule); killed.power_off_after(total - 2); try { x.append(failed); } catch (const std::exception&) {} }
		killed.power_on(); killed.clear_faults();
		check(killed.view("own/" + owned_data).size() == acknowledged_end + 24 + failed.size(), "the kill leaves t-2 in the page cache: " + name);
		const Batches one{"t-1"}, two{"t-1", failed};
		const j::Truncation none{};
		struct Failure { std::string what; fl::fault rule; Batches second; bool at_append; };
		for (const auto& [what, rule, second, at_append] : std::vector<Failure>{
				{"the recovery's barrier fails, pages kept clean", fl::fault{fl::op::sync, 1, EIO, false, true}, two, false},
				{"the recovery's barrier fails, bytes dropped", fl::fault{fl::op::sync, 1, EIO, false, false}, one, false},
				{"the recovery's barrier runs, then fails", fl::fault{fl::op::sync, 1, EIO, true, false}, two, false},
				{"the recovery's rewrite fails", fl::fault{fl::op::write, 1, EIO, false, false}, two, false},
				{"the first append's write fails", fl::fault{fl::op::write, 1, EIO, false, false}, two, true},
				{"the first append's barrier fails, pages kept clean", fl::fault{fl::op::sync, 1, EIO, false, true}, two, true}}) {
			const auto at = what + ", " + name;
			auto disk = killed.snapshot();
			bool threw = false;
			if (!at_append) {
				disk.add_fault(rule);
				try { Owned y(disk, false); } catch (const std::system_error& error) { threw = error.code().value() == EIO; } catch (const std::exception&) {}
				check(threw, "the first recovery fails with EIO: " + at);
			} else {
				try {
					Owned y(disk, false);
					check(y.recovered.batches == two, "the first recovery returns {t-1, t-2} from the page cache: " + at);
					disk.add_fault(rule);
					try { y.append("t-3"); } catch (const std::system_error& error) { threw = error.code().value() == EIO; }
					check(threw && y.store.fenced(), "its first append fails with EIO and fences: " + at);
				} catch (const std::exception& error) { check(false, "the first recovery threw " + std::string(error.what()) + ": " + at); }
			}
			disk.clear_faults();
			Batches got; j::Truncation reported;
			try { Owned z(disk, false); got = z.recovered.batches; reported = z.truncated; z.append("t-3"); }
			catch (const std::exception& error) { check(false, "the second recovery threw " + std::string(error.what()) + ": " + at); continue; }
			check(got == second, "the second recovery returns " + shown(second) + ", got " + shown(got) + ": " + at);
			check(reported == none, "the second recovery reports nothing, got {" + std::to_string(reported.bytes) + ", " + std::to_string(reported.batches) + "}: " + at);
			auto after = got; after.push_back("t-3");
			for (std::size_t draw = 0; draw < draws; ++draw) {
				try {
					const auto kept = recovered_after_power_loss(disk, draw, draw);
					check(kept == after || (plain && kept == got),
						"a power loss after the second recovery's append keeps " + shown(after) + std::string(plain ? " or " + shown(got) : "") + ", got " + shown(kept) + ": " + at + ", draw " + std::to_string(draw));
				} catch (const std::exception& error) { check(false, "the recovery after a power loss threw " + std::string(error.what()) + ": " + at + ", draw " + std::to_string(draw)); }
			}
		}
	}
	std::cout << "owned_recovery_fails, " << mode_name(plain) << '\n';
}
// What a recovery returns is durable (a consensus follower reports its last recovered index): for
// every recovery R1 that succeeds, a power cut before any append, then R2: every batch R1 returned
// is in R2 and nothing else, with R1's report, in both modes (D218: R1's barrier is a device
// flush; a batch a fence cut never comes back). R1 runs on each image the
// append of t-2 leaves when killed after each of its mutations and its fence's, per barrier outcome
// (succeeded; failed with its bytes dropped, its pages kept clean, or after it ran), with t-2
// appended in the session that created the journal or in a reopened one, 3 and 10,000 bytes.
void owned_returned_durable(bool plain) {
	enum class Barrier { succeeded, dropped, kept, ran };
	std::size_t images = 0, cuts = 0;
	for (const std::string failed : {std::string("t-2"), std::string(10000, '2')}) {
		for (const bool reopened : {false, true}) {
			// The disk and the session about to append t-2, behind its first append (creating) or not (reopened).
			const auto base = [&] { auto disk = settled_disk(plain); { Owned x(disk, true); x.append("t-1"); } fl::io(disk).flush_device(); return disk; }();
			const auto fresh = [&] { return reopened ? base.snapshot() : settled_disk(plain); };
			const auto ready = [&](fl::filesystem& disk) {
				if (reopened) { return std::make_unique<Owned>(disk, false); }
				auto x = std::make_unique<Owned>(disk, true); x->append("t-1"); fl::io(disk).flush_device(); return x;
			};
			// t-2's barrier is the last sync its append makes.
			std::uint64_t barrier_at = 0;
			{ auto disk = fresh(); auto x = ready(disk); const auto syncs = disk.operations(fl::op::sync); x->append(failed); barrier_at = disk.operations(fl::op::sync) - syncs; }
			for (const auto& [what, barrier] : std::vector<std::pair<std::string, Barrier>>{
					{"the barrier succeeded", Barrier::succeeded}, {"the barrier failed, its bytes dropped", Barrier::dropped},
					{"the barrier failed, its pages kept clean", Barrier::kept}, {"the barrier ran, then failed", Barrier::ran}}) {
				const auto rule = [&]() -> std::optional<fl::fault> {
					switch (barrier) {
						case Barrier::dropped: return fl::fault{fl::op::sync, barrier_at, EIO, false, false};
						case Barrier::kept: return fl::fault{fl::op::sync, barrier_at, EIO, false, true};
						case Barrier::ran: return fl::fault{fl::op::sync, barrier_at, EIO, true, false};
						default: return std::nullopt;
					}
				}();
				const auto name = what + ", " + std::to_string(failed.size()) + "-byte t-2, " + (reopened ? "reopened" : "creating") + " session, " + mode_name(plain);
				const auto append = [&](fl::filesystem& disk, std::optional<std::uint64_t> kill) {
					auto x = ready(disk);
					if (rule) { disk.add_fault(*rule); }
					const auto before = disk.mutations();
					if (kill) { disk.power_off_after(*kill); }
					try { x->append(failed); } catch (const std::exception&) {}
					return disk.mutations() - before;
				};
				std::uint64_t total = 0;
				{ auto disk = fresh(); total = append(disk, std::nullopt); }
				for (std::uint64_t kill = 0; kill <= total; ++kill) {
					auto killed = fresh();
					append(killed, kill);
					killed.power_on(); killed.clear_faults();
					const auto at = name + ", killed at " + std::to_string(kill) + " of " + std::to_string(total);
					Batches returned; j::Truncation report;
					try { Owned r1(killed, false); returned = r1.recovered.batches; report = r1.truncated; }
					catch (const std::exception& error) { check(false, "R1 threw " + std::string(error.what()) + ": " + at); continue; }
					++images;
					for (std::size_t draw = 0; draw < draws; ++draw) {
						++cuts;
						try {
							auto cut = killed.snapshot(); crash_with(cut, kill * 7919 + draw, draw);
							Owned r2(cut, false);
							check(r2.recovered.batches == returned && r2.truncated == report, "R2 after a power cut returns exactly what R1 returned " + shown(returned) + " " + told(report) +
								", got " + shown(r2.recovered.batches) + " " + told(r2.truncated) + ": " + at + ", draw " + std::to_string(draw));
						} catch (const std::exception& error) { check(false, "R2 threw " + std::string(error.what()) + ": " + at + ", draw " + std::to_string(draw)); }
					}
				}
			}
		}
	}
	std::cout << "owned_returned_durable, " << mode_name(plain) << ": " << images << " recovered images, " << cuts << " power cuts\n";
}
// Every way an owned append ends unacknowledged discards its bytes from the data file, durably,
// once nothing of it is in flight: Store::append, Store::begin_append, Journal::append_batch,
// begin_append then finish_append, and a fence while one of its writes is in flight. An append
// dropped unsettled leaves them to the next recovery, which writes them again. Each runs a
// 10,000-byte batch whose barrier fails with its pages kept clean, then checks by value: the
// file's size, the same-boot reopen, and an append after it surviving a power loss (plain: the
// reopen's batches, or with it).
void owned_fence_paths(bool plain) {
	const auto base = [&] { auto disk = settled_disk(plain); { Owned x(disk, true); x.append("t-1"); } fl::io(disk).flush_device(); return disk; }();
	const auto acknowledged_end = base.view("own/" + owned_data).size();
	const std::string failed(10000, '2');
	const fl::fault kept{fl::op::sync, 1, EIO, false, true};
	const auto expect = [&](fl::filesystem& disk, bool discarded, const std::string& what) {
		const auto at = what + ", " + mode_name(plain);
		check(discarded == (disk.view("own/" + owned_data).size() == acknowledged_end), std::string(discarded ? "the data file is cut to its last acknowledged batch" : "the data file keeps the batch") + ": " + at);
		disk.clear_faults();
		const Batches reopened = discarded ? Batches{"t-1"} : Batches{"t-1", failed};
		auto after = reopened; after.push_back("t-3");
		try {
			{ Owned y(disk, false); check(y.recovered.batches == reopened, "a same-boot reopen recovers " + shown(reopened) + ", got " + shown(y.recovered.batches) + ": " + at); y.append("t-3"); }
			for (std::size_t draw = 0; draw < draws; ++draw) {
				const auto kept_batches = recovered_after_power_loss(disk, draw, draw);
				check(kept_batches == after || (plain && kept_batches == reopened), "a power loss after the reopened append keeps " + shown(after) + std::string(plain ? " or " + shown(reopened) : "") + ", got " + shown(kept_batches) + ": " + at + ", draw " + std::to_string(draw));
			}
		} catch (const std::exception& error) { check(false, "the reopen threw " + std::string(error.what()) + ": " + at); }
	};
	const auto failing = [&](const std::string& what, bool discarded, const std::function<void(fl::filesystem&)>& run) {
		auto disk = base.snapshot();
		try { run(disk); } catch (const std::exception& error) { check(false, what + " threw " + error.what() + ", " + mode_name(plain)); return; }
		expect(disk, discarded, what);
	};
	const auto eio = [](const std::function<void()>& append) {
		try { append(); } catch (const std::system_error& error) { return error.code().value() == EIO; }
		return false;
	};
	failing("Store::append", true, [&](fl::filesystem& disk) {
		Owned x(disk, false); disk.add_fault(kept);
		check(eio([&] { x.append(failed); }) && x.store.fenced(), "Store::append fails with EIO and fences, " + mode_name(plain));
	});
	failing("Store::begin_append", true, [&](fl::filesystem& disk) {
		Owned x(disk, false); disk.add_fault(kept);
		auto operation = x.store.begin_append(std::move(*x.store.reserve_append(j::AdmissionClass::Normal, failed.size())), failed);
		j::drive_synchronously(*operation);
		check(eio([&] { operation->result(); }) && x.store.fenced(), "Store::begin_append fails with EIO and fences, " + mode_name(plain));
	});
	failing("Journal::append_batch", true, [&](fl::filesystem& disk) {
		j::Journal journal(directory(disk, "own")); journal.recover([](std::uint64_t, std::string_view) {}); disk.add_fault(kept);
		check(eio([&] { journal.append_batch(failed); }) && journal.fenced(), "Journal::append_batch fails with EIO and fences, " + mode_name(plain));
	});
	failing("begin_append then finish_append", true, [&](fl::filesystem& disk) {
		j::Journal journal(directory(disk, "own")); journal.recover([](std::uint64_t, std::string_view) {}); disk.add_fault(kept);
		auto operation = journal.begin_append(failed);
		j::drive_synchronously(static_cast<j::IOOperation&>(*operation));
		check(disk.view("own/" + owned_data).size() > acknowledged_end, "the failed append's bytes stay until it is finished, " + mode_name(plain));
		check(eio([&] { operation->result(); }) && journal.fenced(), "the append's barrier fails with EIO and fences, " + mode_name(plain));
		bool unavailable = false;
		try { journal.finish_append(operation); } catch (const std::logic_error&) { unavailable = true; }
		check(unavailable, "finish_append refuses the fenced append as unavailable, " + mode_name(plain));
	});
	failing("a fence while a write is in flight", true, [&](fl::filesystem& disk) {
		j::Journal journal(directory(disk, "own")); journal.recover([](std::uint64_t, std::string_view) {});
		auto operation = journal.begin_append(failed);
		const auto step = [&] { operation->complete(j::detail::execute_primitive(operation->io(), operation->request())); };
		// t-2's header write.
		while (!(operation->request().kind == j::PrimitiveKind::Write && operation->request().offset == acknowledged_end)) { operation->submitted(); step(); }
		operation->submitted();
		journal.fence_storage();  // the header's write is in flight: nothing is cut under it
		step();
		check(disk.view("own/" + owned_data).size() == acknowledged_end + 24, "the in-flight write lands after the fence, " + mode_name(plain));
		bool refused = false;
		try { journal.finish_append(operation); } catch (const std::exception&) { refused = true; }
		check(refused, "finish_append refuses the fenced append, " + mode_name(plain));
	});
	failing("an append dropped unsettled", false, [&](fl::filesystem& disk) {
		j::Journal journal(directory(disk, "own")); journal.recover([](std::uint64_t, std::string_view) {}); disk.add_fault(kept);
		auto operation = journal.begin_append(failed);
		j::drive_synchronously(static_cast<j::IOOperation&>(*operation));  // its barrier fails; it is never finished
		check(journal.fenced() && disk.view("own/" + owned_data).size() > acknowledged_end, "the dropped append fences and leaves its bytes, " + mode_name(plain));
	});
	std::cout << "owned_fence_paths, " << mode_name(plain) << '\n';
}
// O4: each append adds one sync, its barrier, and no mutation but its writes, through the Store,
// the Journal and the completion-driven mutation; in full mode that one barrier makes it durable.
// A session's first append after a recovery that kept a batch takes one too (D217); the first
// after a recovery that reported a torn tail takes two, its cut's sync and its barrier, and its
// cut, a truncate (D218), through each of the four paths.
void owned_barrier(bool plain) {
	auto disk = settled_disk(plain);
	const std::vector<std::string> batches{"", "x-1", std::string(150000, 'b')};  // the last takes three writes
	const auto counted_on = [](fl::filesystem& on, const std::string& what, std::uint64_t barriers, std::uint64_t truncates, const std::function<void()>& append) {
		const auto syncs = on.syncs(), files = on.operations(fl::op::sync), writes = on.operations(fl::op::write), cut = on.operations(fl::op::truncate), mutations = on.mutations();
		append();
		const auto wrote = on.operations(fl::op::write) - writes;
		check(on.syncs() - syncs == barriers && on.operations(fl::op::sync) - files == barriers, what + ": " + std::to_string(barriers) + " barriers, " + std::to_string(on.syncs() - syncs) + " syncs");
		check(on.operations(fl::op::truncate) - cut == truncates, what + ": " + std::to_string(truncates) + " truncates, " + std::to_string(on.operations(fl::op::truncate) - cut));
		check(wrote >= 1 && on.mutations() - mutations == wrote + barriers + truncates, what + ": its writes, the truncates and the barriers, " + std::to_string(on.mutations() - mutations) + " mutations");
	};
	const auto counted = [&](const std::string& what, const std::function<void()>& append) { counted_on(disk, what, 1, 0, append); };
	std::vector<std::string> recovered;
	const auto replay = [&](std::uint64_t, std::string_view bytes) { recovered.emplace_back(bytes); };
	{
		Owned x(disk, true);
		for (const auto& batch : batches) { counted("Store::append of " + std::to_string(batch.size()) + " bytes", [&] { x.append(batch); }); }
	}
	// A torn tail past the batches: 100 zero bytes, no header.
	auto torn = disk.snapshot();
	{ auto file = directory(torn, "own")->open_existing(owned_data); file->write_at(file->size(), std::string(100, '\0')); file->sync(); }
	{
		j::Journal journal(directory(disk, "own"));
		journal.recover(replay);
		check(recovered == batches, "the Store's batches recover");
		bool first = true;
		for (const auto& batch : batches) {
			counted("Journal::append_batch of " + std::to_string(batch.size()) + " bytes" + (first ? ", the session's first" : ""), [&] { journal.append_batch(batch); });
			first = false;
		}
		for (const auto& batch : batches) {
			counted("Journal::begin_append of " + std::to_string(batch.size()) + " bytes", [&] { auto operation = journal.begin_append(batch); j::drive_synchronously(*operation); journal.finish_append(operation); });
		}
	}
	// After a recovery that reported the tail, through each path: the first append two barriers
	// and the cut, the next one barrier.
	using Path = std::function<void(Owned*, j::Journal*, const std::string&)>;
	for (const auto& [path, run] : std::vector<std::pair<std::string, Path>>{
			{"Store::append", [](Owned* x, j::Journal*, const std::string& batch) { x->append(batch); }},
			{"Store::begin_append", [](Owned* x, j::Journal*, const std::string& batch) {
				auto operation = x->store.begin_append(std::move(*x->store.reserve_append(j::AdmissionClass::Normal, batch.size())), batch); j::drive_synchronously(*operation); operation->result(); }},
			{"Journal::append_batch", [](Owned*, j::Journal* journal, const std::string& batch) { journal->append_batch(batch); }},
			{"Journal::begin_append", [](Owned*, j::Journal* journal, const std::string& batch) {
				auto operation = journal->begin_append(batch); j::drive_synchronously(*operation); journal->finish_append(operation); }}}) {
		auto tail = torn.snapshot();
		const bool store_path = path.starts_with("Store");
		std::optional<Owned> x; std::optional<j::Journal> journal;
		j::Truncation reported;
		if (store_path) { x.emplace(tail, false); reported = x->truncated; }
		else { journal.emplace(directory(tail, "own")); reported = journal->recover([](std::uint64_t, std::string_view) {}).truncated; }
		check(reported == j::Truncation{100, 0}, path + ": the recovery reports the 100-byte tail");
		Owned* owned = x ? &*x : nullptr; j::Journal* raw = journal ? &*journal : nullptr;
		counted_on(tail, path + ", the first append after a reported tail", 2, 1, [&] { run(owned, raw, "x-2"); });
		counted_on(tail, path + ", the next append", 1, 0, [&] { run(owned, raw, "x-3"); });
	}
	if (!plain) { disk.crash(1, {fl::epoch_pick::none, fl::name_pick::durable, fl::size_pick::durable, fl::sector_pick::old}); }
	recovered.clear();
	j::Journal journal(directory(disk, "own"));
	journal.recover(replay);
	std::vector<std::string> expected;
	for (int i = 0; i < 3; ++i) { expected.insert(expected.end(), batches.begin(), batches.end()); }
	check(recovered == expected, "every batch recovers" + std::string(plain ? "" : " after a crash that keeps only durable state"));
	std::cout << "owned_barrier, " << mode_name(plain) << ": " << expected.size() << " appends\n";
}
// O1: a checkpoint's manifest after its generation file and artifacts.
void owned_checkpoint(bool plain) {
	sweep("owned_checkpoint, " + mode_name(plain), owned_base(plain), nothing, [](fl::filesystem& disk) { Owned x(disk, false); x.checkpoint("x-new"); ++acked; },
		owned_verify(plain, {x_state, State{"x-new", {}}}));
}
// O2: a checkpoint, then the reclaim of the generation and artifacts it superseded.
void owned_reclaim(bool plain) {
	sweep("owned_reclaim, " + mode_name(plain), owned_base(plain), nothing, [](fl::filesystem& disk) {
		Owned x(disk, false); x.checkpoint("x-new"); ++acked;
		check(x.reclaim() > 0, "the reclaim removes the old generation and artifacts"); ++acked;
	}, owned_verify(plain, {x_state, State{"x-new", {}}, State{"x-new", {}}}));
}
// Kill then power on the owned journal: an append, a checkpoint and its reclaim killed, then the
// restart's recover served.
void served_owned(bool plain) {
	served(plain, "served_owned", owned_base(plain), [](fl::filesystem& disk) { Owned x(disk, false); x.append("x-3"); x.checkpoint("x-new"); x.reclaim(); },
		[](fl::filesystem& disk) { return Served{{0, Owned(disk, false).recovered}}; });
}
}  // namespace

int main(int argc, char** argv) {
	const std::string only = argc > 1 ? argv[1] : "", mode = argc > 2 ? argv[2] : "";
	const std::vector<std::pair<std::string, void (*)(bool)>> cases{
		{"layout_new", layout_new}, {"layout_repartition", layout_repartition}, {"close", close_now}, {"commit_closes", commit_closes}, {"park", park},
		{"transition", transition}, {"block", block}, {"bounds", bounds}, {"lose", lose}, {"open_killed", open_killed}, {"killed_checkpoint", killed_checkpoint},
		{"killed_reclaim", killed_reclaim}, {"served_checkpoint", served_checkpoint}, {"served_append", served_append}, {"served_close", served_close},
		{"served_found", served_found}, {"served_owned", served_owned}, {"checkpoint", checkpoint}, {"sealed", sealed}, {"staged", staged}, {"segment", segment}, {"reclaim", reclaim},
		{"owned_create", owned_create}, {"owned_append", owned_append}, {"owned_barrier", owned_barrier}, {"owned_tail", owned_tail}, {"owned_killed_report", owned_killed_report}, {"owned_first_append", owned_first_append}, {"owned_failed_barrier", owned_failed_barrier}, {"owned_recovery_fails", owned_recovery_fails}, {"owned_returned_durable", owned_returned_durable}, {"owned_fence_paths", owned_fence_paths}, {"owned_checkpoint", owned_checkpoint}, {"owned_reclaim", owned_reclaim}};
	for (const auto& [name, run] : cases) {
		if (!only.empty() && only != name) { continue; }
		for (const bool plain : {true, false}) {
			if (!mode.empty() && mode != mode_name(plain)) { continue; }
			try { run(plain); } catch (const std::exception& error) { check(false, name + " (" + mode_name(plain) + "): " + error.what()); }
		}
	}
	std::cout << checks << " record-order checks, " << failures << " failures\n";
	return failures || !checks ? 1 : 0;
}
