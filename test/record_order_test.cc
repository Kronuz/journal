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
// under twelve crash draws, reopens, and checks by value: every group recovers a state it held
// (every acknowledged record, the operation's effect whole or absent), and no record names a
// missing or torn file. `record_order_test [case [plain|full]]`; with no mode, both.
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
const auto ids = slot_mates(6);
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
std::uint64_t sweep(const std::string& name, const fl::filesystem& base, const Act& prepare, const Act& act, const Verify& verify) {
	std::uint64_t total = 0;
	{
		auto disk = base.snapshot();
		prepare(disk);
		const auto start = disk.mutations();
		act(disk);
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

// Group `id` recovers one of `allowed`, so its every record and every file its records name read
// back; with `none` it may also be absent.
void expect(Node& node, std::uint64_t id, const std::vector<State>& allowed, const std::string& at, bool none = false) {
	const auto status = node.host->status(id);
	if (status == j::GroupStatus::none) { check(none, "group " + std::to_string(id) + " is not absent: " + at); return; }
	check(status != j::GroupStatus::lost && status != j::GroupStatus::bounded, "group " + std::to_string(id) + " is not lost (" + std::to_string(static_cast<int>(status)) + "): " + at);
	State state;
	try { node[id].open(); state = node[id].recovered; } catch (const std::exception& error) { state.bundle = std::string("recover failed: ") + error.what(); }
	check(std::find(allowed.begin(), allowed.end(), state) != allowed.end(), "group " + std::to_string(id) + " recovers a state it held: " + show(state) + ", " + at);
}

// The host's base: a ready to close (its last record a checkpoint), b open with a batch after
// its checkpoint, c closed, all in one shard; the device flushed, so a cut loses only what the
// operation writes.
const State a_state{"a-state", {}}, b_state{"b-state", {"b-1"}}, c_state{"c-state", {}};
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

// T3: a close's table commit.
void close_now(bool plain) {
	sweep("close, " + mode_name(plain), host_base(plain), nothing, [](fl::filesystem& disk) { Node node(disk); node[a].close(); },
		[](fl::filesystem& disk, const std::string& at) { Node node(disk); expect_mates(node, at); });
}
// T4: the staged closes' commit.
void commit_closes(bool plain) {
	sweep("commit_closes, " + mode_name(plain), host_base(plain), nothing, [](fl::filesystem& disk) {
		Node node(disk); node[a].close(j::Close::deferred);
		check(node.host->commit_closes() == 1, "commit_closes closes a");
	}, [](fl::filesystem& disk, const std::string& at) { Node node(disk); expect_mates(node, at); });
}
// T5: the park's commit of an idle group.
void park(bool plain) {
	sweep("park, " + mode_name(plain), host_base(plain), nothing, [](fl::filesystem& disk) {
		Node node(disk); node[a].open(); node[a].store.reset();
		check(node.host->park(0) >= 1, "the park closes a");
	}, [](fl::filesystem& disk, const std::string& at) { Node node(disk); expect_mates(node, at); });
}
// T6: a create's and a reopen's commits, before the turn with each group's first record. A new
// group may recover created and empty: its create is a record of its own, its batch unacknowledged.
void transition(bool plain) {
	sweep("transition, " + mode_name(plain), host_base(plain), nothing, [](fl::filesystem& disk) {
		Node node(disk); node[n].append("n-1"); node[c].append("c-1");
	}, [](fl::filesystem& disk, const std::string& at) {
		Node node(disk);
		expect(node, n, {State{}, State{"", {"n-1"}}}, at, true);
		expect(node, c, {c_state, State{"c-state", {"c-1"}}}, at);
		expect_mates(node, at, c);
	});
}
// T7 and L3: a checkpoint of a group with no serial block yet: the block's commit, the artifacts,
// then the checkpoint record.
void block(bool plain) {
	auto base = host_base(plain);
	{ Node node(base); node[d].append("d-1"); }
	fl::io(base).flush_device();
	sweep("block, " + mode_name(plain), base, nothing, [](fl::filesystem& disk) { Node node(disk); node[d].checkpoint("d-state"); },
		[](fl::filesystem& disk, const std::string& at) {
			Node node(disk);
			expect(node, d, {State{"", {"d-1"}}, State{"d-state", {}}}, at);
			expect_mates(node, at);
		});
}
// L3: a checkpoint record after its artifacts.
void checkpoint(bool plain) {
	sweep("checkpoint, " + mode_name(plain), host_base(plain), nothing, [](fl::filesystem& disk) { Node node(disk); node[b].checkpoint("b-new"); },
		[](fl::filesystem& disk, const std::string& at) {
			Node node(disk);
			expect(node, b, {b_state, State{"b-new", {}}}, at);
			expect_mates(node, at, b);
		});
}
// L6: a checkpoint, then the reclaim of the artifacts it superseded.
void reclaim(bool plain) {
	sweep("reclaim, " + mode_name(plain), host_base(plain), nothing, [](fl::filesystem& disk) {
		Node node(disk); node[b].checkpoint("b-new");
		check(node[b].reclaim() > 0, "the reclaim removes the old checkpoint's artifacts");
	}, [](fl::filesystem& disk, const std::string& at) {
		Node node(disk);
		expect(node, b, {b_state, State{"b-new", {}}}, at);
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
		node[a].checkpoint("s-new");
		check(released() > start, "the checkpoint's turn releases a segment");
	}, [before](fl::filesystem& disk, const std::string& at) { Node node(disk); expect(node, a, {before, State{"s-new", {}}}, at); });
}
// T1: a new host's layout, then its first group (absent, created and empty, or with its batch).
void layout_new(bool plain) {
	sweep("layout_new, " + mode_name(plain), settled_disk(plain), nothing, [](fl::filesystem& disk) { Node node(disk); node[a].append("a-1"); },
		[](fl::filesystem& disk, const std::string& at) { Node node(disk); expect(node, a, {State{}, State{"", {"a-1"}}}, at, true); });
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
		check(node.host->status(d) == j::GroupStatus::lost && node.files(d).empty(), "d is lost with its artifacts");
	}, [](fl::filesystem& disk, const std::string& at) {
		Node node(disk);
		const auto status = node.host->status(d);
		check(status == j::GroupStatus::lost || status == j::GroupStatus::bounded, "d is lost or bounded: " + at);
		if (status == j::GroupStatus::lost) { check(node.files(d).empty(), "a lost d's artifacts are gone once the host opens: " + at); }
		expect_mates(node, at);
	});
}

// The owned journal: x creates, appends, checkpoints and appends again, in its own directory.
struct Owned {
	std::shared_ptr<j::IO> io;
	j::Store store;
	State recovered;
	Owned(fl::filesystem& disk, bool create) : io(directory(disk, "own")), store(io, limits) {
		if (create) { store.create(identity(7)); }
		else {
			store.recover([&](std::uint64_t, std::string_view bytes) { recovered.batches.emplace_back(bytes); },
				[&](const j::Frontier&, j::ArtifactReader& bundle, std::span<j::ArtifactReader>) { recovered.bundle = read(bundle); });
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
Verify owned_verify(std::vector<State> allowed) {
	return [allowed](fl::filesystem& disk, const std::string& at) {
		State state;
		try { Owned x(disk, false); state = x.recovered; } catch (const std::exception& error) { state.bundle = std::string("recover failed: ") + error.what(); }
		check(std::find(allowed.begin(), allowed.end(), state) != allowed.end(), "the owned journal recovers a state it held: " + show(state) + ", " + at);
	};
}
// O1: an append's manifest after the batch.
void owned_append(bool plain) {
	sweep("owned_append, " + mode_name(plain), owned_base(plain), nothing, [](fl::filesystem& disk) { Owned x(disk, false); x.append("x-3"); },
		owned_verify({x_state, State{"x-state", {"x-2", "x-3"}}}));
}
// O1: a checkpoint's manifest after its generation file and artifacts.
void owned_checkpoint(bool plain) {
	sweep("owned_checkpoint, " + mode_name(plain), owned_base(plain), nothing, [](fl::filesystem& disk) { Owned x(disk, false); x.checkpoint("x-new"); },
		owned_verify({x_state, State{"x-new", {}}}));
}
// O2: a checkpoint, then the reclaim of the generation and artifacts it superseded.
void owned_reclaim(bool plain) {
	sweep("owned_reclaim, " + mode_name(plain), owned_base(plain), nothing, [](fl::filesystem& disk) {
		Owned x(disk, false); x.checkpoint("x-new");
		check(x.reclaim() > 0, "the reclaim removes the old generation and artifacts");
	}, owned_verify({x_state, State{"x-new", {}}}));
}
}  // namespace

int main(int argc, char** argv) {
	const std::string only = argc > 1 ? argv[1] : "", mode = argc > 2 ? argv[2] : "";
	const std::vector<std::pair<std::string, void (*)(bool)>> cases{
		{"layout_new", layout_new}, {"layout_repartition", layout_repartition}, {"close", close_now}, {"commit_closes", commit_closes}, {"park", park},
		{"transition", transition}, {"block", block}, {"bounds", bounds}, {"lose", lose}, {"open_killed", open_killed}, {"checkpoint", checkpoint},
		{"segment", segment}, {"reclaim", reclaim}, {"owned_append", owned_append}, {"owned_checkpoint", owned_checkpoint}, {"owned_reclaim", owned_reclaim}};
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
