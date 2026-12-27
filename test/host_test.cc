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

// One directory per host (A3): names by opaque group id, incarnation and serial, so groups never
// share a name and reclaiming one never touches another; reclamation and the admission census by
// name with no directory scan; a closed group reopened from the group table after retention
// recycled every segment that held it; a group whose first turn was lost created again as a new
// incarnation; a failed close that leaves the group open, in doubt: held by nothing until the
// host reopens, under power loss too; a failed reopen's table commit that fails its driver;
// two loops' table commits free of races under TSan; a close behind an acknowledged record
// refused; a close with a sealed open record in flight fails its wait, never acknowledging it,
// under power loss too; a second recovery on one host refused; one owner lock, the directory's
// own; group views that keep their range however many dead views the host sweeps around them, in
// a range table bounded by twice the live ids; a view taken while its group is closed, which
// lists none of the closed incarnation's artifacts while the view held across the close keeps its;
// and two loops that take views and commit their tables at once, free of races under TSan; a
// loop's table handed to another thread (adopt_loop), whose calls then pass the debug check while
// the old owner's abort, as a close on a thread other than the first does without the handoff;
// idle groups parked, woken, created and re-partitioned under power loss at every step, and
// parked groups that log damage never costs (journal-idle-groups A3); and every format's version
// window, compat_cases.h (journal-compat).
// `host_test [case]` runs one case.
#include "host_support.h"
#include "compat_cases.h"  // every format's version window (docs/mechanisms/compatibility.md)

struct RangesTag { friend constexpr auto steal(RangesTag); };
template struct Steal<RangesTag, &j::Host::ranges_>;
struct ShardsTag { friend constexpr auto steal(ShardsTag); };
template struct Steal<ShardsTag, &j::Host::shards_>;

int checks = 0, failures = 0;

namespace {

// Ids whose hexadecimal forms nest (1, 0x10, 0x100), as index paths would: every artifact is
// named by its own group's fixed-width id, incarnation and serial, and nothing else is in the
// directory but the layout, the table and the logs.
void names() {
	fl::filesystem disk;
	const std::vector<std::uint64_t> groups{1, 0x10, 0x100};
	{
		Node node(disk, 2);
		for (auto g : groups) { node.checkpoint(g, "bundle-" + std::to_string(g)); node.append(g, "batch-" + std::to_string(g)); }
		std::set<std::string> seen;
		for (const auto& name : listing(*node.io)) {
			const bool known = name == "layout" || hd::shard_of(name) || hd::log_name(name);
			std::uint64_t owners = 0;
			for (auto g : groups) { owners += name.starts_with(hd::group_prefix(g)); }
			check(known || owners == 1, "a name is the layout, a table shard, a log segment, or one group's artifact: " + name);
		}
		for (auto g : groups) {
			const auto names = node.artifacts(g);
			check(names.size() == 2, "a group's checkpoint holds its two artifacts: group " + std::to_string(g));
			const auto frontier = node.store(g).frontier();
			const auto bundle = hd::group_prefix(g) + j::artifact_name(*frontier.checkpoint);
			check(names.contains(bundle), "the bundle is named by the group, its incarnation and its serial");
			check(bundle == hd::artifact_name(g, 1, 1), "the first incarnation's second serial names the bundle");
			for (auto other : groups) { if (other != g) { for (const auto& name : names) { check(!node.artifacts(other).contains(name), "no two groups share a name"); } } }
		}
	}
	Node again(disk, 2);
	for (auto g : groups) {
		again.store(g);
		check(again.recovered[g].bundle == "bundle-" + std::to_string(g) && again.recovered[g].batches == std::vector<std::string>{"batch-" + std::to_string(g)}, "each group recovers its own state");
	}
}

// Reclaiming one group names only its own files, never lists the directory, and leaves the
// other's artifacts as they were.
void reclaim_isolation() {
	fl::filesystem disk;
	Node node(disk);
	for (int round = 0; round < 3; ++round) { node.checkpoint(1, "a" + std::to_string(round)); node.checkpoint(0x10, "b" + std::to_string(round)); }
	check(node.artifacts(1).size() == 6 && node.artifacts(0x10).size() == 6, "three checkpoints leave six artifacts each");
	const auto before = node.artifacts(0x10);
	node.io->names.clear(); node.io->scans = 0;
	const auto removed = node.reclaim(1);
	check(node.io->scans == 0, "reclamation probes names; it never lists the directory");
	bool own = true;
	for (const auto& name : node.io->names) { own &= name.starts_with(hd::group_prefix(1)); }
	check(own && !node.io->names.empty(), "reclaiming group 1 names only group 1's files");
	check(removed == 4 && node.artifacts(1).size() == 2, "the four replaced artifacts go, the published two stay");
	check(node.artifacts(0x10) == before, "the other group's artifacts are as they were");
	check(node.reclaim(0x10) == 4 && node.artifacts(0x10).size() == 2, "the other group reclaims its own");
}

// The admission census counts a group's artifacts by name, with no directory scan.
void census() {
	fl::filesystem disk;
	{ Node node(disk); node.checkpoint(3, std::string(5000, 'c')); node.checkpoint(3, std::string(7000, 'd')); }
	Node node(disk);
	node.io->scans = 0;
	auto store = std::make_unique<j::Store>(*node.host, 3, limits);
	store->recover([](std::uint64_t, std::string_view) {}, [](const j::Frontier&, j::ArtifactReader&, std::span<j::ArtifactReader>) {});
	j::InventoryStats census;
	do { census = store->inventory_step(64); } while (!census.complete);
	check(node.io->scans == 0, "the census never lists the directory");
	std::uint64_t bytes = 0; std::size_t count = 0;
	for (const auto& name : node.artifacts(3)) { bytes += node.io->entry_footprint(name)->logical_bytes; ++count; }
	check(census.entries == count && census.logical_bytes == bytes && count == 4, "the census counts the group's four artifacts and their bytes");
}

// A closed group lives in the table alone: once retention recycled every segment that held its
// records, the reopened host recovers it from the table without reading a turn log.
void closed_reopen() {
	fl::filesystem disk;
	{
		Node node(disk);
		node.checkpoint(7, "state"); node.append(7, "pending");
		bool refused = false;
		try { node.store(7).close(); } catch (const std::logic_error&) { refused = true; }
		check(refused, "a group with batches after its checkpoint does not close");
		node.checkpoint(7, "state");
		const auto held = node.turns(7).log().data_segments();
		node.store(7).close(); node.stores.erase(7);
		check(node.host->status(7) == j::GroupStatus::closed, "the table holds the group closed");
		for (int b = 0; b < 200; ++b) { node.append(8, std::string(900, 'x')); }
		const auto names = listing(*node.io);
		bool gone = true;
		for (auto segment : held) { gone &= !names.contains(hd::log_prefix(1, 0) + j::turn_log_detail::segment_name(segment)); }
		check(gone, "retention recycled every segment that held the closed group's records");
	}
	{
		Node node(disk);
		node.io->names.clear();
		auto store = std::make_unique<j::Store>(*node.host, 7, limits);
		std::string bundle;
		store->recover([](std::uint64_t, std::string_view) { check(false, "a closed group replays no batch"); },
			[&](const j::Frontier&, j::ArtifactReader& reader, std::span<j::ArtifactReader>) { bundle = read(reader); });
		bool logs = false;
		for (const auto& name : node.io->names) { logs |= hd::log_name(name).has_value(); }
		check(!logs && !node.io->names.empty(), "reopening reads the group's artifacts and no turn log");
		check(bundle == "state" && node.host->status(7) == j::GroupStatus::stored, "the reopened group has its checkpoint");
		node.stores[7] = std::move(store); node.commit(7);
		while (!node.stores[7]->inventory_step(64).complete) {}
		node.append(7, "after");
	}
	Node node(disk);
	node.store(7);
	check(node.recovered[7].bundle == "state" && node.recovered[7].batches == std::vector<std::string>{"after"}, "the reopened group keeps what it appended");
}

// A group whose first turn never became durable is created again as its next incarnation; the
// first one's artifacts go.
void recreate() {
	fl::filesystem disk;
	std::string first;
	{
		Node node(disk);
		auto store = std::make_unique<j::Store>(*node.host, 5, limits);
		store->create(identity(5));
		while (!store->inventory_step(64).complete) {}
		auto id = store->reserve_replacement(1024, 1u << 20);
		store->begin_artifact(*id, j::ArtifactPart::Application); store->write_chunk(*id, "orphan"); store->finish_artifact(*id);
		first = hd::artifact_name(5, 1, 0);
		check(node.artifacts(5).contains(first), "the first incarnation's artifact exists");
		store->cancel_replacement(*id); store.reset();
		node.host->driver(0).failed(std::make_exception_ptr(std::runtime_error("power lost")));
	}
	disk.crash(0, sector_cut);
	Node node(disk);
	check(node.host->status(5) == j::GroupStatus::none, "a group whose first turn was lost is created again");
	node.checkpoint(5, "second");
	check(node.host->entry(5)->incarnation == 2, "as its next incarnation");
	check(!node.artifacts(5).contains(first), "the first incarnation's artifacts are gone");
	check(node.artifacts(5).contains(hd::artifact_name(5, 2, 1)), "the new ones are named by the new incarnation");
}

// A close whose table write fails (a full disk) leaves the group open, in doubt, and its records
// live in the log: retention keeps them, and after a restart the group recovers, never offered
// for create.
void failed_close() {
	fl::filesystem disk;
	{
		Node node(disk);
		node.checkpoint(7, "state");
		node.append(8, "warm");
		node.io->full = true;
		bool threw = false;
		try { node.store(7).close(); } catch (const std::system_error&) { threw = true; }
		check(threw && !node.io->full, "the close's table write fails");
		check(node.host->status(7) == j::GroupStatus::stored && node.host->entry(7)->state == j::GroupState::open, "the table still holds the group open");
		node.stores.erase(7);
		bool refused = false;
		try { node.store(7); } catch (const std::system_error& error) { refused = error.code() == std::errc::io_error; }
		node.stores.erase(7);
		check(refused, "the close is in doubt: the live host refuses to hold the group");
		for (int b = 0; b < 200; ++b) { node.append(8, std::string(900, 'x')); }
	}
	Node node(disk);
	check(node.host->status(7) == j::GroupStatus::stored, "after a restart the group is stored, not offered for create");
	node.store(7);
	check(node.recovered[7].bundle == "state" && node.host->entry(7)->incarnation == 1, "it recovers its checkpoint in its first incarnation");
}

// A recover of a closed group whose table commit, made before the turn carrying its restaged
// record, fails at its directory sync: that turn never writes and the driver fails, as a failed
// turn does. After a restart the group recovers its checkpoint, whichever shard the disk kept.
void failed_reopen() {
	fl::filesystem disk;
	const std::uint64_t group = 7;
	{
		Node node(disk);
		node.append(group, "a1"); node.checkpoint(group, "bundle-a1");
		node.store(group).close(); node.stores.erase(group);
		const auto turns = node.turns(group).log().stats().turns;
		node.io->sync_fails = true;
		bool threw = false;
		try { node.store(group); } catch (const std::exception&) { threw = true; }
		node.stores.erase(group);
		check(threw && !node.io->sync_fails, "the wake's table commit fails at its directory sync");
		check(node.turns(group).failed() && node.turns(group).log().stats().turns == turns, "and fails the driver before its turn writes");
	}
	disk.crash(0, sector_cut);
	Node node(disk);
	const auto status = node.host->status(group);
	check(status == j::GroupStatus::closed || status == j::GroupStatus::stored, "after a restart the group is closed, or open from its table record");
	node.store(group);
	check(node.recovered[group].bundle == "bundle-a1" && node.recovered[group].batches.empty(), "it recovers its checkpoint");
}

// A close whose table commit fails at its directory sync, after its shard's replace: the shard
// on disk may say closed, so the closing Store is fenced and the live host refuses to hold the
// group, and no Store appends to it, until the host reopens. A later directory sync then makes the close durable, and the reopened
// host recovers the group closed with its checkpoint.
void close_in_doubt() {
	fl::filesystem disk;
	const std::uint64_t group = 7;
	std::uint64_t neighbor = group + 1;
	while (hd::slot(neighbor) == hd::slot(group)) { ++neighbor; }
	{
		Node node(disk);
		node.append(group, "a1"); node.checkpoint(group, "bundle-a1");
		node.io->sync_fails = true;
		bool threw = false;
		try { node.store(group).close(); } catch (const std::system_error&) { threw = true; }
		check(threw && !node.io->sync_fails, "the close's table commit fails at its directory sync");
		bool fenced = false;
		try { node.append(group, "x"); } catch (const std::exception&) { fenced = true; }
		node.stores.erase(group);
		check(fenced, "the Store whose close failed is fenced: it appends nothing");
		bool refused = false;
		try { node.append(group, "x"); } catch (const std::system_error& error) { refused = error.code() == std::errc::io_error; }
		node.stores.erase(group);
		check(refused, "the live host refuses to hold the group whose close is in doubt");
		node.store(neighbor);
		bool still = false;
		try { node.store(group); } catch (const std::system_error& error) { still = error.code() == std::errc::io_error; }
		node.stores.erase(group);
		check(still, "and still refuses after a later directory sync");
	}
	Node node(disk);
	check(node.host->status(group) == j::GroupStatus::closed, "after a restart the group is closed");
	node.store(group);
	check(node.recovered[group].bundle == "bundle-a1" && node.recovered[group].batches.empty(), "it recovers its checkpoint");
	node.append(group, "after");
}

// close_in_doubt's sweep: a close whose table commit fails at each of its operations, before or
// after the operation's effect; then a recovery of the group in the live host, appending if it
// is let; a create in the group's slot or another, whose commit syncs the directory; and a power
// cut. The reopened host recovers every record acknowledged: the checkpoint and any append.
bool failed_close_point(fl::op kind, bool after, bool same_slot, std::uint64_t seed) {
	fl::filesystem disk;
	const std::uint64_t group = 7;
	std::uint64_t neighbor = group + 1;
	while ((hd::slot(neighbor) == hd::slot(group)) != same_slot) { ++neighbor; }
	std::vector<std::string> acknowledged;
	const auto at = std::string(op_name(kind)) + (after ? " after" : " before") + (same_slot ? ", same slot" : ", other slot") + ", seed " + std::to_string(seed) + ": ";
	{
		Node node(disk);
		node.append(group, "a1"); node.checkpoint(group, "bundle-a1");
		disk.add_fault(fl::fault{kind, 1, EIO, after});
		bool threw = false;
		try { node.store(group).close(); } catch (const std::system_error&) { threw = true; }
		disk.clear_faults();
		node.stores.erase(group);
		if (!threw) { check(false, at + "the close fails"); return false; }
		try { node.append(group, "x"); acknowledged.push_back("x"); } catch (const std::system_error&) {}
		node.stores.erase(group);
		node.append(neighbor, "n");
	}
	disk.crash(seed);
	Node node(disk);
	try { node.store(group); } catch (const std::exception& error) { check(false, at + "recovery: " + error.what()); return false; }
	const auto& state = node.recovered[group];
	const bool kept = state.bundle == "bundle-a1" && state.batches == acknowledged;
	check(kept, at + "recovery keeps every acknowledged record: acknowledged " + std::to_string(acknowledged.size()) + " batches, recovered " + std::to_string(state.batches.size()));
	return kept;
}
void failed_close_crash() {
	std::size_t points = 0, lost = 0;
	for (auto kind : {fl::op::remove, fl::op::create, fl::op::write, fl::op::sync, fl::op::replace, fl::op::sync_directory}) {
		for (bool after : {false, true}) {
			for (bool same_slot : {false, true}) {
				for (std::uint64_t seed = 0; seed < 8; ++seed) { ++points; lost += !failed_close_point(kind, after, same_slot, seed); }
			}
		}
	}
	std::cout << "failed_close_crash: " << points << " points, " << lost << " lost\n";
}

// Two loops on their own threads commit table slots that share a 64-slot word: run under TSan,
// the slots' shard flags must not race. A real directory, as each loop's IO is.
void loop_slots() {
	const auto directory = std::filesystem::current_path() / ".scratch" / ("host-loop-slots-" + std::to_string(::getpid()));
	std::filesystem::remove_all(directory); std::filesystem::create_directories(directory);
	std::vector<std::uint64_t> side[2];
	for (std::uint64_t group = 1; side[0].size() < 40 || side[1].size() < 40; ++group) {
		const auto slot = hd::slot(group);
		if (slot < 1344 || slot > 1407) { continue; }  // one word across the loop 0 / loop 1 boundary of 3 loops
		const auto loop = hd::loop(slot, 3);
		if (loop < 2 && side[loop].size() < 40) { side[loop].push_back(group); }
	}
	{
		j::Host host(std::make_shared<j::PosixIO>(directory, j::PosixIOOptions{j::FlushMode::full}), host_identity, j::HostOptions{3, j::TurnLogOptions{64 * 1024, 1024, 1, 2, 4096}});
		std::thread threads[2];
		for (int loop = 0; loop < 2; ++loop) {
			threads[loop] = std::thread([&, loop] { for (auto group : side[loop]) { host.create_group(group); } host.commit_transitions(static_cast<std::uint32_t>(loop)); });
		}
		for (auto& thread : threads) { thread.join(); }
		bool open = true;
		for (const auto& groups : side) { for (auto group : groups) { auto entry = host.entry(group); open &= entry && entry->state == j::GroupState::open; } }
		check(open, "every group either loop created is open in the table");
	}
	std::filesystem::remove_all(directory);
}

// journal-host-ranges-race A1. Each of two loops' threads takes views of its groups, thousands
// of them so its range table sweeps, and creates some, each commit publishing to the views it
// holds, while the other does the same: under TSan neither loop's table races with the other's
// thread, and every held view of a created group lists its first artifact.
void loop_views() {
	const auto directory = std::filesystem::current_path() / ".scratch" / ("host-loop-views-" + std::to_string(::getpid()));
	std::filesystem::remove_all(directory); std::filesystem::create_directories(directory);
	constexpr std::size_t created = 20, viewed = 2000;  // each create is a full flush on macOS
	std::vector<std::uint64_t> made[2], seen[2];
	for (std::uint64_t group = 1; made[0].size() + seen[0].size() < created + viewed || made[1].size() + seen[1].size() < created + viewed; ++group) {
		const auto loop = hd::loop(hd::slot(group), 2);
		if (made[loop].size() < created) { made[loop].push_back(group); } else if (seen[loop].size() < viewed) { seen[loop].push_back(group); }
	}
	{
		j::Host host(std::make_shared<j::PosixIO>(directory, j::PosixIOOptions{j::FlushMode::full}), host_identity, j::HostOptions{2, j::TurnLogOptions{64 * 1024, 1024, 1, 2, 4096}});
		std::atomic<bool> go{false};
		std::atomic<int> done{0};
		std::vector<std::shared_ptr<j::IO>> views[2], held[2];
		std::thread threads[2];
		for (int loop = 0; loop < 2; ++loop) {
			threads[loop] = std::thread([&, loop] {
				while (!go) {}
				for (std::size_t i = 0; i < viewed || done < 2; ++i) {
					auto view = host.group_io(seen[loop][i % viewed]);
					if (i % 4 == 0 && held[loop].size() < viewed) { held[loop].push_back(std::move(view)); }
					if (i < created) { views[loop].push_back(host.group_io(made[loop][i])); host.create_group(made[loop][i]); host.next_artifact(made[loop][i]); }
					if (i + 1 == created) { ++done; }
				}
			});
		}
		go = true;
		for (auto& thread : threads) { thread.join(); }
		bool lists = true;
		for (int loop = 0; loop < 2; ++loop) {
			for (std::size_t i = 0; i < created; ++i) {
				host.io().create_exclusive(hd::artifact_name(made[loop][i], 1, 0));
				lists &= listing(*views[loop][i]) == std::set<std::string>{"artifact-" + hd::hex(1, 16) + hd::hex(0, 16)};
			}
		}
		check(lists, "every held view of a created group lists its first artifact");
	}
	std::filesystem::remove_all(directory);
}

// journal-host-guards A1. A close whose record is below the group's last acknowledged one, here
// the group's real checkpoint record with two batches acknowledged after it, is refused: the
// forget would drop those batches. The group stays open in the table and the log, retention
// keeps the batches, and recovery returns them. A reopened group's close below the table's
// earlier base is refused the same way.
void close_behind() {
	fl::filesystem disk;
	{ Node node(disk); node.checkpoint(7, "state"); }
	std::uint64_t last = 0;
	{
		Node node(disk);
		const auto records = node.turns(7).records(7);
		check(records.size() == 1 && records[0].kind == j::TurnRecordKind::Checkpoint, "the log holds the group's checkpoint record");
		const auto checkpoint = records[0];
		node.store(7); node.append(7, "a1"); node.append(7, "a2");
		last = node.turns(7).sequence(7);
		check(last == checkpoint.sequence + 2, "two batches are acknowledged after the checkpoint");
		std::string error;
		try { node.host->close_group(7, checkpoint.sequence, checkpoint.payload); }
		catch (const std::logic_error& refused) { error = refused.what(); }
		check(error == "a close behind the group's last acknowledged record", "a close at the checkpoint's sequence is refused: " + error);
		check(node.host->entry(7)->state == j::GroupState::open && node.host->entry(7)->manifest.empty(), "the table keeps the group open, with no record");
		check(node.turns(7).sequence(7) == last && node.host->status(7) == j::GroupStatus::stored, "the log keeps the group");
		node.stores.erase(7);
		for (int b = 0; b < 200; ++b) { node.append(8, std::string(900, 'x')); }
	}
	{
		Node node(disk);
		node.store(7);
		check(node.recovered[7].bundle == "state" && node.recovered[7].batches == std::vector<std::string>{"a1", "a2"}, "recovery keeps both acknowledged batches");
		node.checkpoint(7, "closing");
		const auto base = node.turns(7).sequence(7);
		node.store(7).close(); node.stores.erase(7);
		check(node.host->entry(7)->base == base, "the close at the last record is taken");
		node.host->reopen_group(7);
		bool refused = false;
		try { node.host->close_group(7, base - 1, node.host->entry(7)->manifest); } catch (const std::logic_error&) { refused = true; }
		check(refused && node.host->entry(7)->state == j::GroupState::open && node.host->entry(7)->base == base, "a reopened group's close below the table's base is refused");
		node.host->close_group(7, base, node.host->entry(7)->manifest);
		check(node.host->status(7) == j::GroupStatus::closed, "its close at the base is taken");
	}
	Node node(disk);
	node.store(7);
	check(node.recovered[7].bundle == "closing" && node.recovered[7].batches.empty(), "the closed group recovers its last checkpoint");
}

// A writer's wait on group 7's sealed open record, as a turn-seal consumer's: the record joins
// the group's next turn unless the group closes first.
struct Writer {
	j::TurnDriver& turns;
	std::optional<j::TurnRecord> open;
	std::vector<std::string> acknowledged;  // in the order their waits completed
	std::vector<std::string> closed;  // whose waits failed with group_closed
	std::vector<std::string> errors;  // any other failure
	j::TurnDriver::Sealer sealer() { return [this](std::uint64_t, bool) { return std::exchange(open, std::nullopt); }; }
	task::task<void> wait(std::uint64_t sequence, std::string batch) {
		try { co_await turns.durable(7, sequence); acknowledged.push_back(std::move(batch)); }
		catch (const j::group_closed& error) { closed.push_back(std::move(batch)); errors.emplace_back(error.what()); }
		catch (const std::exception& error) { errors.emplace_back(error.what()); }
	}
};
// The reopened group's checkpoint record, as Journal stages it: after the table's base and
// after every sequence the closed incarnation retired.
void restage(j::Host& host, std::uint64_t group, const std::string& manifest) {
	auto& turns = host.driver_of(group);
	const auto base = host.entry(group)->base;
	turns.stage({group, std::max(base, turns.retired(group)) + 1, j::TurnRecordKind::Checkpoint, manifest, base});
}

// The durability review's F1: a writer's transaction sits in group 7's sealed open record
// (sequence 2), its wait linked, when the group closes at its durable sequence. The close fails
// the wait with group_closed. The reopened group's records follow the retired sequence 2, so
// neither its checkpoint record nor a later wait for 2 acknowledges the dropped record, and
// recovery has no trace of it.
void sealer_close() {
	fl::filesystem disk;
	{
		Node node(disk);
		auto& host = *node.host;
		auto& turns = node.turns(7);
		host.create_group(7);
		turns.stage({7, 1, j::TurnRecordKind::Checkpoint, "m1", 0}); turns.commit();
		Writer writer{turns};
		writer.open = j::TurnRecord{7, 2, j::TurnRecordKind::Batch, "t1", 0};
		turns.seal(7, writer.sealer(), &writer);
		turns.wake();
		task::inline_scheduler loop;
		task::spawn(task::scheduler_ref::of(loop), writer.wait(2, "t1")); loop.run();
		check(writer.acknowledged.empty() && writer.errors.empty(), "the writer waits for its open record (sequence 2)");
		host.close_group(7, turns.sequence(7), "m1"); loop.run();
		check(writer.closed == std::vector<std::string>{"t1"} && writer.errors == std::vector<std::string>{"the group closed before record 2 was durable"},
			"the close fails the writer's wait with group_closed");
		check(writer.acknowledged.empty() && turns.retired(7) == 2, "the close acknowledges nothing and retires sequence 2");
		host.reopen_group(7);
		bool reused = false;
		try { turns.stage({7, 2, j::TurnRecordKind::Checkpoint, "m1", 1}); } catch (const std::logic_error&) { reused = true; }
		check(reused, "a record at the retired sequence 2 is refused");
		if (reused) { restage(host, 7, "m1"); }
		turns.commit(); loop.run();
		check(writer.acknowledged.empty(), "the reopen checkpoint does not acknowledge the dropped open record");
		task::spawn(task::scheduler_ref::of(loop), writer.wait(2, "late")); loop.run();
		check(writer.acknowledged.empty() && writer.closed == std::vector<std::string>{"t1", "late"}, "a later wait for sequence 2 fails with group_closed");
	}
	Node node(disk);
	const auto& records = node.turns(7).records(7);
	check(records.size() == 1 && records[0].sequence == 3 && records[0].payload == "m1", "recovery holds the reopen checkpoint record, after the retired sequence");
	for (const auto& record : records) { check(record.payload != "t1", "the dropped open record is nowhere"); }
}

std::vector<std::string> split(std::string_view text) {
	std::vector<std::string> batches;
	while (!text.empty()) { const auto comma = text.find(','); batches.emplace_back(text.substr(0, comma)); text.remove_prefix(comma == text.npos ? text.size() : comma + 1); }
	return batches;
}
bool prefix(const std::vector<std::string>& shorter, const std::vector<std::string>& longer) {
	return shorter.size() <= longer.size() && std::equal(shorter.begin(), shorter.end(), longer.begin());
}
// F1 under power loss: group 7's writer appends a batch to the sealed open record and waits; each
// round either commits it or closes the group at its durable sequence with the open record in
// flight, then reopens it from the table. Power is cut at every I/O operation: recovery holds
// every acknowledged batch, at most the one in flight besides, and never a closed one.
bool sealer_close_run(std::uint64_t cut) {
	fl::filesystem disk;
	task::inline_scheduler loop;
	std::optional<Node> node;
	std::optional<Writer> writer;
	std::string flight;
	bool reached = false;
	const auto at = "cut " + std::to_string(cut);
	try {
		host_io(disk);
		disk.power_off_after(cut - 1);
		node.emplace(disk);
		auto& host = *node->host;
		auto& turns = node->turns(7);
		writer.emplace(Writer{turns});
		host.create_group(7);
		turns.stage({7, 1, j::TurnRecordKind::Checkpoint, "", 0}); turns.commit();
		auto staged = turns.seal(7, writer->sealer(), &*writer);
		for (unsigned round = 0; round < 9; ++round) {
			const auto batch = "b" + std::to_string(round);
			writer->open = j::TurnRecord{7, staged + 1, j::TurnRecordKind::Batch, batch, 0}; turns.wake();
			task::spawn(task::scheduler_ref::of(loop), writer->wait(staged + 1, batch)); loop.run();
			if (round % 3 == 1) {
				host.close_group(7, turns.sequence(7), join(writer->acknowledged)); loop.run();
				check(writer->closed.size() == round / 3 + 1 && writer->closed.back() == batch, "the close fails the open record's wait: " + at);
				writer->open.reset();
				host.reopen_group(7); restage(host, 7, host.entry(7)->manifest); turns.commit(); loop.run();
				staged = turns.seal(7, writer->sealer(), &*writer);
			} else {
				flight = batch; turns.commit(); loop.run(); flight.clear();
				check(!writer->acknowledged.empty() && writer->acknowledged.back() == batch, "the committed open record is acknowledged: " + at);
				staged = turns.sequence(7);
			}
		}
		reached = true;
	} catch (const std::exception& error) { check(disk.powered_off(), "only the power cut fails the run, which threw " + std::string(error.what()) + ": " + at); }
	if (node) { node->turns(7).failed(std::make_exception_ptr(std::runtime_error("power lost"))); }
	loop.run();
	const auto acknowledged = writer ? writer->acknowledged : std::vector<std::string>{};
	const auto closed = writer ? writer->closed : std::vector<std::string>{};
	auto possible = acknowledged; if (!flight.empty()) { possible.push_back(flight); }
	writer.reset(); node.reset();
	disk.crash(cut, sector_cut);
	try {
		Node again(disk);
		std::vector<std::string> state;
		if (again.host->status(7) != j::GroupStatus::none) {
			auto& turns = again.turns(7);
			if (!turns.has_group(7)) { state = split(again.host->entry(7)->manifest); }
			else {
				const auto& records = turns.records(7);
				check(!records.empty() && records.front().kind == j::TurnRecordKind::Checkpoint, "the group's records start at its checkpoint: " + at);
				state = split(records.front().payload);
				for (std::size_t i = 1; i < records.size(); ++i) { state.push_back(records[i].payload); }
			}
		}
		check(prefix(acknowledged, state) && prefix(state, possible), "recovery keeps every acknowledged batch and at most the one in flight: " + at + ", recovered [" + join(state) + "], acknowledged [" + join(acknowledged) + "]");
		for (const auto& batch : closed) { check(std::find(state.begin(), state.end(), batch) == state.end(), "a batch whose wait the close failed is never recovered: " + at); }
	} catch (const std::exception& error) { check(false, "recovery threw " + std::string(error.what()) + ": " + at); }
	return reached;
}
void sealer_close_crash() {
	std::uint64_t cut = 1;
	while (!sealer_close_run(cut)) { ++cut; }
	std::cout << "sealer_close_crash: " << cut << " cuts\n";
}

// A group closed, reopened from the table, then recovered by a second Store of the same host
// (docs/mechanisms/group-lifetime.md): while the first Store lives the recovery is busy and
// changes nothing; once it ends, the second recovers the group's latest state from the log in
// the live host, the loop keeps running, and the reopened host recovers the same state.
void second_recovery() {
	fl::filesystem disk;
	{
		Node node(disk);
		node.checkpoint(7, "old");
		node.store(7).close(); node.stores.erase(7);
		node.store(7);
		node.checkpoint(7, "new"); node.append(7, "after-new");
		node.append(9, "neighbor");
		bool busy = false;
		try {
			j::Store store(*node.host, 7, limits);
			store.recover([](std::uint64_t, std::string_view) { check(false, "a busy recovery replays nothing"); },
				[](const j::Frontier&, j::ArtifactReader&, std::span<j::ArtifactReader>) { check(false, "a busy recovery restores nothing"); });
		} catch (const std::system_error& error) { busy = error.code() == std::errc::operation_would_block; }
		check(busy, "a second recovery while the first Store lives is busy");
		node.stores.erase(7);
		node.store(7);
		check(node.recovered[7].bundle == "new" && node.recovered[7].batches == std::vector<std::string>{"after-new"}, "the second recovery in the live host has the latest state");
		check(!node.host->driver(0).failed(), "the group's loop keeps running");
		node.append(9, "still");
	}
	Node node(disk);
	node.store(7); node.store(9);
	check(node.recovered[7].bundle == "new" && node.recovered[7].batches == std::vector<std::string>{"after-new"}, "the reopened host recovers the latest state");
	check(node.recovered[9].batches == std::vector<std::string>{"neighbor", "still"}, "the neighbor keeps both batches");
}

// Views of 100 groups, two each, taken before the groups exist, outlive 4,000 views that die at
// once: the range table holds one range per group, never more than twice the live ids (or the
// sweep floor), and each held view still lists its group's first artifact once the group is
// created. Once every view dies the table falls to the sweep floor.
void view_sweep() {
	fl::filesystem disk;
	Node node(disk);
	auto& host = *node.host;
	const auto& table = (host.*steal(RangesTag{}))[0].table;  // one loop: every group's
	constexpr std::uint64_t live = 100;
	const std::size_t bound = std::max<std::size_t>(2 * live, hd::sweep_floor);
	std::vector<std::shared_ptr<j::IO>> views;
	for (std::uint64_t g = 1; g <= live; ++g) { views.push_back(host.group_io(g)); views.push_back(host.group_io(g)); }
	check(table.size() == live, "two views of a group share its one range: " + std::to_string(table.size()));
	std::size_t largest = 0;
	std::uint64_t fresh = std::uint64_t{1} << 20;
	for (std::uint64_t round = 0; round < 10; ++round) {
		for (std::uint64_t i = 0; i < 4 * live; ++i) { host.group_io(fresh++); largest = std::max(largest, table.size()); }
		host.group_io(1 + round);
	}
	check(largest <= bound && largest > live, "dead views gather and are swept within twice the live ids: " + std::to_string(largest));
	const std::set<std::string> first{"artifact-" + hd::hex(1, 16) + hd::hex(0, 16)};
	for (std::uint64_t g = 1; g <= live; ++g) { host.create_group(g); host.next_artifact(g); node.io->create_exclusive(hd::artifact_name(g, 1, 0)); }
	for (std::size_t i = 0; i < views.size(); ++i) {
		check(listing(*views[i]) == first, "a held view lists its group's first artifact: group " + std::to_string(1 + i / 2));
	}
	views.clear();
	for (std::size_t i = 0; i < 2 * bound; ++i) { host.group_io(fresh++); }
	check(table.size() <= hd::sweep_floor, "once every view dies the table falls to the sweep floor: " + std::to_string(table.size()));
}

// A view held across its group's close keeps listing the closed incarnation's artifacts; a view
// taken while the group is closed lists none (its own range, as every view had before the table
// shared them); both list the reopened group's, then its next checkpoint's.
void closed_view() {
	fl::filesystem disk;
	Node node(disk);
	node.checkpoint(7, "state");
	auto held = node.host->group_io(7);
	check(listing(*held).size() == 2, "a view of an open group lists its artifacts: " + std::to_string(listing(*held).size()));
	node.store(7).close(); node.stores.erase(7);
	check(node.host->status(7) == j::GroupStatus::closed, "the table holds the group closed");
	check(listing(*held).size() == 2, "the view held across the close keeps its artifacts: " + std::to_string(listing(*held).size()));
	auto fresh = node.host->group_io(7);
	check(listing(*fresh).empty(), "a view taken while the group is closed lists none: " + std::to_string(listing(*fresh).size()));
	node.store(7);
	check(listing(*held).size() == 2 && listing(*fresh).size() == 2, "both views list the reopened group's artifacts: " + std::to_string(listing(*held).size()) + ", " + std::to_string(listing(*fresh).size()));
	node.append(7, "after"); node.checkpoint(7, "again");
	check(listing(*held).size() == 4 && listing(*fresh).size() == 4, "both views list the next checkpoint's: " + std::to_string(listing(*held).size()) + ", " + std::to_string(listing(*fresh).size()));
}

#ifdef NDEBUG
constexpr bool owner_checked = false;
#else
constexpr bool owner_checked = true;
#endif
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
// Runs `run` on a new thread; whether it returned.
bool on_thread(const std::function<void()>& run) {
	bool returned = false;
	std::thread([&] { try { run(); returned = true; } catch (const std::exception& error) { std::cerr << error.what() << '\n'; } }).join();
	return returned;
}

// journal-loop-handoff A1. A thread that adopts a loop owns its range table: its view and table
// commit pass the debug check, while the thread that owned the table before, or another, fails
// it; adopting the table back passes again. A loop the host lacks is refused.
void loop_handoff() {
	fl::filesystem disk;
	Node node(disk);
	auto& host = *node.host;
	auto first = host.group_io(1);  // this thread, the first, owns loop 0's table
	std::shared_ptr<j::IO> adopted;
	check(on_thread([&] { host.adopt_loop(0); adopted = host.group_io(2); host.create_group(2); }), "the adopting thread takes a view and creates a group");
	check(adopted && host.status(2) == j::GroupStatus::stored, "the adopting thread's group exists");
	if (owner_checked) {
		check(aborts([&] { host.group_io(3); }), "the old owner's view fails the debug check");
		check(aborts([&] { host.create_group(3); }), "the old owner's table commit fails the debug check");
		// A new thread may take the exited adopter's id, so two live ones, distinct, each take a view:
		// at least one is not the owner.
		check(aborts([&] {
			std::atomic<int> started{0};
			auto view = [&] { ++started; while (started < 2) {} host.group_io(3); };
			std::thread one(view), two(view); one.join(); two.join();
		}), "another thread's view fails the debug check");
	} else {
		std::cout << "loop_handoff: NDEBUG build, no owner check to fail\n";
	}
	host.adopt_loop(0);
	auto back = host.group_io(3); host.create_group(3);
	check(back && host.status(3) == j::GroupStatus::stored, "the thread that adopts the table back takes a view and creates a group");
	bool refused = false;
	try { host.adopt_loop(1); } catch (const std::out_of_range&) { refused = true; }
	check(refused, "a loop the host lacks is refused");
}

// journal-loop-handoff A1. The handoff takes effect at adopt_loop, before the adopter's first table
// call, and moves only the loop it names: on a 2-loop host a thread adopts loop 1 and makes no
// call; the first thread's loop-1 view then fails the debug check while its loop-0 view passes.
void handoff_scope() {
	fl::filesystem disk;
	Node node(disk, 2);
	auto& host = *node.host;
	std::uint64_t groups[2] = {0, 0};  // a group on each loop
	for (std::uint64_t group = 1; !groups[0] || !groups[1]; ++group) { if (!groups[host.loop(group)]) { groups[host.loop(group)] = group; } }
	auto zero = host.group_io(groups[0]), one = host.group_io(groups[1]);  // this thread owns both tables
	check(on_thread([&] { host.adopt_loop(1); }), "a thread adopts loop 1 and makes no table call");
	if (owner_checked) {
		check(aborts([&] { host.group_io(groups[1]); }), "the old owner's loop-1 view fails the debug check before the adopter calls");
		check(!aborts([&] { host.group_io(groups[0]); }), "the first thread's loop-0 view still passes");
	} else {
		std::cout << "handoff_scope: NDEBUG build, no owner check to fail\n";
	}
	check(host.group_io(groups[0]) != nullptr, "the first thread keeps loop 0's table");
}

// journal-loop-handoff A2, strata's t6w: a group created and checkpointed on this thread, its
// loop's table bound here, then closed on another thread, as strata's turn_sealer lets any thread
// call in under its turn mutex. Without a handoff the close aborts in a debug build; after
// adopt_loop it closes the group.
void handoff_close() {
	fl::filesystem disk;
	Node node(disk);
	node.checkpoint(7, "state");
	const auto loop = node.host->loop(7);
	if (owner_checked) {
		check(aborts([&] { on_thread([&] { node.store(7).close(); }); }), "a close on another thread without a handoff aborts");
	} else {
		std::cout << "handoff_close: NDEBUG build, no owner check to abort\n";
	}
	check(on_thread([&] { node.host->adopt_loop(loop); node.store(7).close(); }), "a close on another thread after adopt_loop returns");
	check(node.host->status(7) == j::GroupStatus::closed, "the table holds the group closed");
}

// Whether `run` aborts with `text` on stderr, run in a forked child (this process must hold no
// other thread); a child that returns exits 0.
bool aborts_saying(const std::function<void()>& run, const std::string& text) {
	std::cout.flush(); std::cerr.flush();
	int fds[2];
	if (::pipe(fds) != 0) { return false; }
	const auto child = ::fork();
	if (child == 0) {
		::close(fds[0]); ::dup2(fds[1], STDERR_FILENO);
		try { run(); } catch (...) { ::_exit(2); }
		::_exit(0);
	}
	::close(fds[1]);
	std::string said;
	char chunk[512];
	for (ssize_t got; (got = ::read(fds[0], chunk, sizeof chunk)) > 0;) { said.append(chunk, static_cast<std::size_t>(got)); }
	::close(fds[0]);
	int status = 0;
	return child > 0 && ::waitpid(child, &status, 0) == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT && said.find(text) != std::string::npos;
}

// hunt-host-outlives-journals A1. A Host destroyed while a Store holds a group aborts in a Debug
// build with a message naming the misorder, where it was a use-after-free when the Store ended;
// the right order, and a Host whose Stores all closed, destroy quietly.
void host_outlives() {
	fl::filesystem disk;
	if (owner_checked) {
		check(aborts_saying([&] {
			auto* node = new Node(disk);  // never destroyed: the child ends without the Store's use-after-free
			node->store(7);
			node->host.reset();
		}, "a Host outlives every Journal on it"), "a Host destroyed under a held group aborts naming the misorder");
	} else {
		std::cout << "host_outlives: NDEBUG build, no check to abort\n";
	}
	check(!aborts_saying([&] { Node node(disk); node.store(7); }, ""), "a Host destroyed after its Stores does not abort");
	check(!aborts_saying([&] { Node node(disk); node.checkpoint(7, "state"); node.store(7).close(); node.stores.clear(); node.host.reset(); }, ""), "a Host whose Stores all closed destroys quietly");
}

// One owner lock, the directory's own (what strata's cold tier takes): a second host on the
// directory is refused while the first holds it.
void lock() {
	fl::filesystem disk;
	auto io = std::make_shared<RecordingIO>(host_io(disk));
	{
		j::Host host(io, host_identity, j::HostOptions{1, turn_options});
		check(io->lock_mode == j::OwnerLockMode::directory, "the host takes the directory's lock");
		bool busy = false;
		try { j::Host other(host_io(disk), host_identity, j::HostOptions{1, turn_options}); }
		catch (const std::system_error&) { busy = true; }
		check(busy, "a second host on the directory is refused");
	}
	j::Host again(host_io(disk), host_identity, j::HostOptions{1, turn_options});
	check(again.loops() == 1, "the lock is released with the host");
}
// journal-clean-close (docs/mechanisms/clean-close.md). A test hard state, "T<term>-V<vote>" with
// the term zero-padded, so a later one sorts later, as the consumer's merge orders them.
std::string hard(unsigned term, unsigned vote = 1) {
	char text[24]; std::snprintf(text, sizeof text, "T%04u-V%u", term, vote); return text;
}
// The hard state a consumer recovers: the later of its bundle's, the record's closed one and each
// batch's (consensus's merge).
std::string recovered_hard(const State& state) {
	auto later = std::max(state.bundle, state.closed);
	for (const auto& batch : state.batches) { later = std::max(later, batch); }
	return later;
}
// A group's checkpoint (hard state 1) and its ballot (2), a batch of hard state only, closed over
// the ballot with the record staged (Close::deferred).
void stage_close(Node& node, std::uint64_t group) {
	node.checkpoint(group, hard(1)); node.append(group, hard(2));
	node.store(group).close(hard(2), j::Close::deferred); node.stores.erase(group);
}
std::uint64_t other_slot(std::uint64_t group, bool same) {
	auto other = group + 1;
	while ((hd::slot(other) == hd::slot(group)) != same) { ++other; }
	return other;
}

// A1. A close over batches of hard state only, with the closed hard state, closes into the table:
// the entry's base is the last batch's record, its record (the new manifest format) holds the
// closed hard state, and the log forgets the batches. Without a closed hard state such a close is
// refused, and a group closed so (a log mutation above the base) is released, its batches in the
// log. A group with no checkpoint closes so too. The old manifest format is refused.
void close_superseded() {
	fl::filesystem disk;
	const std::uint64_t group = 7, released = other_slot(group, false), bare = other_slot(released, false), old = other_slot(bare, false);
	{
		Node node(disk);
		node.checkpoint(group, hard(1)); node.append(group, hard(2)); node.append(group, hard(3));
		const auto last = node.turns(group).sequence(group);
		bool refused = false, bounded = false;
		try { node.store(group).close(); } catch (const std::logic_error&) { refused = true; }
		check(refused, "a close over batches with no closed hard state is refused");
		try { node.store(group).close(std::string(j::Journal::maximum_closed + 1, 'x')); } catch (const std::invalid_argument&) { bounded = true; }
		check(bounded, "a closed hard state past its bound is refused");
		node.store(group).close(hard(3)); node.stores.erase(group);
		const auto entry = node.host->entry(group);
		check(node.host->status(group) == j::GroupStatus::closed && entry && entry->base == last, "the group closes into the table at its last batch's record");
		check(entry && entry->manifest.starts_with("KRNZJMC2") && entry->manifest.find(hard(3)) != std::string::npos, "its record, in the new manifest format, holds the closed hard state");
		check(!node.turns(group).holds(group) && node.turns(group).retired(group) == last + 1, "the log forgets the superseded batches");

		node.checkpoint(released, hard(1)); node.append(released, "entry");
		bool kept = false;
		try { node.store(released).close(); } catch (const std::logic_error&) { kept = true; }
		node.stores.erase(released);
		check(kept && node.host->status(released) == j::GroupStatus::stored, "a close over a log mutation (no closed hard state) is refused and the group released");

		node.append(bare, hard(2));
		node.store(bare).close(hard(2)); node.stores.erase(bare);
		check(node.host->status(bare) == j::GroupStatus::closed, "a group with no checkpoint closes over its ballot");

		node.host->create_group(old);
		std::string manifest; j::put64(manifest, 0x31464d4a5a4e524bull); manifest.append(identity(old).data(), identity(old).size());
		j::put64(manifest, 1); j::put64(manifest, 28); j::put64(manifest, 0); j::put32(manifest, j::crc32c(manifest));
		node.turns(old).stage({old, 1, j::TurnRecordKind::Checkpoint, manifest, 0}); node.commit(old);
	}
	Node node(disk);
	node.store(group);
	const auto& state = node.recovered[group];
	check(state.bundle == hard(1) && state.batches.empty() && state.closed == hard(3) && recovered_hard(state) == hard(3), "the closed group recovers its checkpoint and the record's hard state: " + state.closed);
	const auto frontier = node.store(group).frontier();
	check(frontier.sequence == 2 && frontier.base_sequence == 0, "the superseded batches keep their sequences, the checkpoint its base");
	node.append(group, hard(4));
	check(node.store(group).frontier().sequence == 3, "the next batch follows them");
	node.store(released);
	check(node.recovered[released].bundle == hard(1) && node.recovered[released].batches == std::vector<std::string>{"entry"} && node.recovered[released].closed.empty(), "the released group replays its batch from the log");
	node.store(bare);
	check(node.recovered[bare].bundle.empty() && node.recovered[bare].closed == hard(2) && node.store(bare).frontier().sequence == 1, "the group with no checkpoint recovers the record's hard state");
	bool refused = false;
	auto store = std::make_unique<j::Store>(*node.host, old, limits);
	try { store->recover([](std::uint64_t, std::string_view) {}, [](const j::Frontier&, j::ArtifactReader&, std::span<j::ArtifactReader>) {}); }
	catch (const j::Corruption&) { refused = true; }
	check(refused, "a record in the old manifest format (KRNZJMF1) is refused");
}

// A2. Recovery from a record that closed over a ballot takes its later hard state: in the same
// process from the table, in a new one from the table, and after a kill that follows the reopen
// and comes before the next batch, from the log's restaged record. A second close writes its own
// hard state, not the one its frontier carried.
void closed_recovery() {
	fl::filesystem disk;
	const std::uint64_t group = 7;
	{
		Node node(disk);
		node.checkpoint(group, hard(1)); node.append(group, hard(2));
		node.store(group).close(hard(2)); node.stores.erase(group);
		node.store(group);
		const auto& state = node.recovered[group];
		check(state.bundle == hard(1) && state.batches.empty() && recovered_hard(state) == hard(2), "in the same process recovery takes the record's hard state: " + recovered_hard(state));
		node.store(group).close(hard(2)); node.stores.erase(group);
	}
	{
		Node node(disk);
		check(node.host->status(group) == j::GroupStatus::closed, "a new process finds the group closed");
		node.store(group);
		check(recovered_hard(node.recovered[group]) == hard(2), "in a new process recovery takes the record's hard state: " + recovered_hard(node.recovered[group]));
	}
	disk.crash(0, sector_cut);
	Node node(disk);
	check(node.host->status(group) == j::GroupStatus::stored, "killed after the reopen, the group is open");
	node.store(group);
	const auto& state = node.recovered[group];
	check(state.closed == hard(2) && state.batches.empty() && recovered_hard(state) == hard(2), "recovery from the log's restaged record takes its hard state: " + recovered_hard(state));
	node.append(group, hard(3));
	node.store(group).close(hard(3)); node.stores.erase(group);
	node.store(group);
	check(node.recovered[group].closed == hard(3) && recovered_hard(node.recovered[group]) == hard(3), "a second close writes its own hard state: " + node.recovered[group].closed);
}

// A3, the staged window (docs/mechanisms/clean-close.md). A staged close leaves the entry open
// and the log as it was; commit_closes closes it into the table.
void staged_commit() {
	fl::filesystem disk;
	const std::uint64_t group = 7;
	{
		Node node(disk);
		stage_close(node, group);
		check(node.host->staged_close(group) && node.host->status(group) == j::GroupStatus::stored && node.host->entry(group)->state == j::GroupState::open, "a staged close leaves the entry open");
		check(node.turns(group).holds(group), "and the log holds the group");
		check(node.host->commit_closes() == 1, "commit_closes closes the staged group");
		const auto entry = node.host->entry(group);
		check(node.host->status(group) == j::GroupStatus::closed && entry->manifest.find(hard(2)) != std::string::npos && !node.host->staged_close(group), "into the table, with its closed hard state");
		check(!node.turns(group).holds(group), "and the log forgets it");
	}
	Node node(disk);
	node.store(group);
	const auto& state = node.recovered[group];
	check(state.bundle == hard(1) && state.batches.empty() && state.closed == hard(2), "the reopened host recovers the closed record");
}

// Case 1: a reopen withdraws the staged close; the group continues open, and commit_closes leaves
// it so.
void staged_reopen() {
	fl::filesystem disk;
	const std::uint64_t group = 7;
	{
		Node node(disk);
		stage_close(node, group);
		node.store(group);
		const auto& state = node.recovered[group];
		check(!node.host->staged_close(group), "the new Store's hold withdraws the staged close");
		check(state.bundle == hard(1) && state.batches == std::vector<std::string>{hard(2)} && state.closed.empty(), "the group continues from its log");
		node.append(group, "after");
		check(node.host->commit_closes() == 0 && node.host->status(group) == j::GroupStatus::stored, "commit_closes leaves the reopened group open");
		node.append(group, "later");
	}
	Node node(disk);
	node.store(group);
	check(node.recovered[group].batches == std::vector<std::string>{hard(2), "after", "later"}, "every acknowledged batch recovers: " + join(node.recovered[group].batches));
}

// Case 2: park skips a group whose close is staged; commit_closes closes it with the staged
// record, not the log's.
void staged_park() {
	fl::filesystem disk;
	const std::uint64_t group = 7;
	Node node(disk);
	node.checkpoint(group, hard(1));
	node.store(group).close(hard(1), j::Close::deferred); node.stores.erase(group);
	check(node.host->park(node.host->loop(group)) == 0 && node.host->staged_close(group), "park skips the staged group");
	check(node.host->status(group) == j::GroupStatus::stored, "which stays open");
	check(node.host->commit_closes() == 1, "commit_closes closes it");
	const auto entry = node.host->entry(group);
	check(node.host->status(group) == j::GroupStatus::closed && entry->manifest.find(hard(1)) != std::string::npos, "with the staged record's closed hard state");
}

// Case 3: another group's commit of the same slot writes the staged group's entry open, so a crash
// before commit_closes recovers it from its log; commit_closes then closes it, the other open.
void staged_slot_commit() {
	const std::uint64_t group = 7, neighbor = other_slot(group, true);
	for (bool commit : {false, true}) {
		fl::filesystem disk;
		{
			Node node(disk);
			stage_close(node, group);
			node.checkpoint(neighbor, "other");
			check(node.host->entry(group)->state == j::GroupState::open && node.host->staged_close(group), "the slot's commit keeps the staged entry open and staged");
			if (commit) { check(node.host->commit_closes() == 1, "commit_closes closes it after the slot's commit"); }
		}
		if (!commit) { disk.crash(0, sector_cut); }
		Node node(disk);
		check(node.host->status(group) == (commit ? j::GroupStatus::closed : j::GroupStatus::stored), commit ? "the group is closed" : "a crash before commit_closes finds the group open");
		check(node.host->status(neighbor) == j::GroupStatus::stored, "the neighbor is open");
		node.store(group); node.store(neighbor);
		const auto& state = node.recovered[group];
		check(state.bundle == hard(1) && recovered_hard(state) == hard(2), "the group recovers its hard state either way: " + recovered_hard(state));
		check(commit ? state.batches.empty() : state.batches == std::vector<std::string>{hard(2)}, "from the table, or its ballot from the log");
		check(node.recovered[neighbor].bundle == "other", "the neighbor recovers its checkpoint");
	}
}

// Case 4: commit_closes after a reopen takes nothing: no forget reaches the reopened group, which
// appends and keeps it.
void staged_after_reopen() {
	fl::filesystem disk;
	const std::uint64_t group = 7;
	{
		Node node(disk);
		stage_close(node, group);
		node.store(group);
		check(node.host->commit_closes() == 0 && node.host->status(group) == j::GroupStatus::stored, "commit_closes takes nothing from a reopened group");
		bool appended = false;
		try { node.append(group, "after"); appended = true; } catch (const std::exception& error) { std::cerr << error.what() << '\n'; }
		check(appended, "the reopened group appends after commit_closes");
	}
	Node node(disk);
	check(node.host->status(group) == j::GroupStatus::stored, "the group is open after a restart");
	node.store(group);
	check(node.recovered[group].batches == std::vector<std::string>{hard(2), "after"}, "with every acknowledged batch: " + join(node.recovered[group].batches));
}

// Case 5: a delete withdraws the staged close.
void staged_delete() {
	fl::filesystem disk;
	const std::uint64_t group = 7;
	{
		Node node(disk);
		stage_close(node, group);
		node.host->delete_group(group);
		check(!node.host->staged_close(group) && node.host->status(group) == j::GroupStatus::none, "the delete withdraws the staged close");
		check(node.host->commit_closes() == 0 && node.host->status(group) == j::GroupStatus::none, "commit_closes takes nothing");
	}
	Node node(disk);
	check(node.host->status(group) == j::GroupStatus::none, "the group stays deleted");
}

// A sealer registered across the staged window seals a record that becomes durable: commit_closes
// leaves the group open, so the acknowledged record is never forgotten.
void staged_sealed() {
	fl::filesystem disk;
	{
		Node node(disk);
		auto& host = *node.host;
		auto& turns = node.turns(7);
		host.create_group(7);
		turns.stage({7, 1, j::TurnRecordKind::Checkpoint, "m1", 0}); turns.commit();
		host.close_group(7, 1, "m1", j::Close::deferred);
		Writer writer{turns};
		writer.open = j::TurnRecord{7, 2, j::TurnRecordKind::Batch, "t1", 0};
		turns.seal(7, writer.sealer(), &writer);
		turns.wake();
		task::inline_scheduler loop;
		task::spawn(task::scheduler_ref::of(loop), writer.wait(2, "t1")); loop.run();
		turns.commit(); loop.run();
		turns.unseal(7, &writer);
		check(writer.acknowledged == std::vector<std::string>{"t1"} && turns.sequence(7) == 2, "the sealed record is acknowledged in the window");
		check(host.commit_closes() == 0 && host.status(7) == j::GroupStatus::stored, "commit_closes leaves the group whose log moved open");
		check(writer.errors.empty(), "and fails no wait");
	}
	Node node(disk);
	const auto& records = node.turns(7).records(7);
	check(records.size() == 2 && records[1].payload == "t1", "the acknowledged record recovers");
}

// A failed commit_closes (a full disk) leaves each staged group open, in doubt: no Store holds it
// until the host reopens, none stays staged, and the reopened host recovers it from its log.
void staged_failed() {
	fl::filesystem disk;
	const std::uint64_t group = 7, other = other_slot(group, false);
	{
		Node node(disk);
		stage_close(node, group); stage_close(node, other);
		node.io->full = true;
		bool threw = false;
		try { node.host->commit_closes(); } catch (const std::system_error&) { threw = true; }
		check(threw && !node.io->full, "commit_closes's table write fails");
		for (auto id : {group, other}) {
			const auto entry = node.host->entry(id);
			check(entry->state == j::GroupState::open && entry->in_doubt && !node.host->staged_close(id), "each staged group is open, in doubt, and no longer staged");
			bool refused = false;
			try { node.store(id); } catch (const std::system_error& error) { refused = error.code() == std::errc::io_error; }
			node.stores.erase(id);
			check(refused, "the live host refuses to hold it");
		}
		check(node.host->commit_closes() == 0, "a second commit_closes takes nothing");
	}
	Node node(disk);
	for (auto id : {group, other}) {
		node.store(id);
		const auto& state = node.recovered[id];
		check(node.host->status(id) == j::GroupStatus::stored && state.batches == std::vector<std::string>{hard(2)} && recovered_hard(state) == hard(2), "after a restart it recovers from its log");
	}
}

// Review F2: a close made now of a staged group withdraws its staged close; commit_closes closes
// the other staged group and throws nothing.
void staged_then_now() {
	fl::filesystem disk;
	const std::uint64_t group = 7, other = other_slot(group, false);
	{
		Node node(disk);
		auto& host = *node.host;
		for (auto id : {group, other}) { host.create_group(id); node.turns(id).stage({id, 1, j::TurnRecordKind::Checkpoint, "m" + std::to_string(id), 0}); node.commit(id); }
		host.close_group(group, 1, "staged", j::Close::deferred);
		host.close_group(other, 1, "staged", j::Close::deferred);
		host.close_group(other, 1, "now");
		check(!host.staged_close(other) && host.status(other) == j::GroupStatus::closed, "a close made now withdraws the group's staged close");
		std::size_t taken = 0; std::string what;
		try { taken = host.commit_closes(); } catch (const std::exception& error) { what = error.what(); }
		check(what.empty() && taken == 1 && host.status(group) == j::GroupStatus::closed, "commit_closes closes the other staged group, throwing nothing: " + what);
	}
	Node node(disk);
	check(node.host->entry(group)->manifest == "staged" && node.host->entry(other)->manifest == "now", "each keeps its own close's record");
}

// Review F2: a bounded group's loss withdraws its staged close (its bound set in memory, as an
// open sets it). A loss whose table commit fails leaves the entry lost in memory and the close
// staged: commit_closes skips the entry that is no longer open and closes the other.
void staged_lose() {
	const std::uint64_t group = 7, other = other_slot(group, false);
	for (bool fails : {false, true}) {
		fl::filesystem disk;
		{
			Node node(disk);
			auto& host = *node.host;
			stage_close(node, group); stage_close(node, other);
			(host.*steal(ShardsTag{}))[hd::slot(other)].at(other).bound = 2;
			node.io->full = fails;
			bool threw = false;
			try { host.lose(other); } catch (const std::system_error&) { threw = true; }
			check(threw == fails && host.entry(other)->state == j::GroupState::lost, "the lose marks the entry lost in memory");
			check(host.staged_close(other) == fails, fails ? "a failed lose leaves the close staged" : "the lose withdraws the staged close");
			check(host.commit_closes() == 1 && host.status(group) == j::GroupStatus::closed, "commit_closes closes only the open group");
			check(host.entry(other)->state == j::GroupState::lost && !host.staged_close(other), "the lost group stays lost, no longer staged");
		}
		Node node(disk);
		check(node.host->status(group) == j::GroupStatus::closed && node.host->status(other) != j::GroupStatus::closed, "after a restart the open group is closed, the lost one is not");
	}
}

// Review F1: a commit_closes that fails before its commit (an EIO from the stat of the second
// group's artifact) leaves every staged group open, in doubt, never closed in memory: a later
// commit of the first group's slot writes it open, and after a restart it recovers from its log.
void staged_stat_eio() {
	fl::filesystem disk;
	const std::uint64_t group = 7, other = other_slot(group, false), neighbor = other_slot(group, true);
	{
		Node node(disk);
		stage_close(node, group); stage_close(node, other);
		node.io->stat_fails = hd::group_prefix(other);
		bool threw = false;
		try { node.host->commit_closes(); } catch (const std::system_error& error) { threw = error.code() == std::errc::io_error; }
		check(threw && node.io->stat_fails.empty(), "the stat of the second group's artifact fails commit_closes");
		for (auto id : {group, other}) {
			const auto entry = node.host->entry(id);
			check(entry->state == j::GroupState::open && entry->in_doubt && !node.host->staged_close(id), "each staged group is open, in doubt, and no longer staged");
			bool refused = false;
			try { node.store(id); } catch (const std::system_error& error) { refused = error.code() == std::errc::io_error; }
			node.stores.erase(id);
			check(refused, "the live host refuses to hold it");
		}
		node.checkpoint(neighbor, "other");
	}
	Node node(disk);
	for (auto id : {group, other}) {
		node.store(id);
		const auto& state = node.recovered[id];
		check(node.host->status(id) == j::GroupStatus::stored && state.batches == std::vector<std::string>{hard(2)} && recovered_hard(state) == hard(2), "after a restart it recovers from its log");
	}
}

// (d)'s crash points across commit_closes: a fault at each of its operations, before or after the
// operation's effect, then a power cut. A staged group recovers its hard state whether the cut
// left it closed (the record) or open (its log), and the crash before commit_closes is open. A
// fault at the second rename leaves one shard closed and the other open.
void staged_crash() {
	std::size_t points = 0, closed = 0, open = 0;
	const std::uint64_t group = 7, other = other_slot(group, false);
	auto recover = [&](fl::filesystem& disk, const std::string& at) {
		Node node(disk);
		for (auto id : {group, other}) {
			const auto status = node.host->status(id);
			try { node.store(id); } catch (const std::exception& error) { check(false, at + "recovery: " + error.what()); continue; }
			const auto& state = node.recovered[id];
			const bool table = status == j::GroupStatus::closed;
			closed += table; open += !table;
			check((table || status == j::GroupStatus::stored) && state.bundle == hard(1) && recovered_hard(state) == hard(2) &&
				(table ? state.batches.empty() && state.closed == hard(2) : state.batches == std::vector<std::string>{hard(2)}), at + "the group recovers its hard state");
		}
	};
	for (std::uint64_t seed = 0; seed < 4; ++seed) {
		fl::filesystem disk;
		{ Node node(disk); stage_close(node, group); stage_close(node, other); }
		disk.crash(seed, sector_cut); ++points;
		recover(disk, "before commit_closes, seed " + std::to_string(seed) + ": ");
	}
	for (auto kind : {fl::op::remove, fl::op::create, fl::op::write, fl::op::sync, fl::op::replace, fl::op::sync_directory}) {
		for (std::uint64_t occurrence = 1; occurrence <= (kind == fl::op::replace ? 2u : 1u); ++occurrence) {
			for (bool after : {false, true}) {
				for (std::uint64_t seed = 0; seed < 4; ++seed) {
					fl::filesystem disk;
					{
						Node node(disk);
						stage_close(node, group); stage_close(node, other);
						disk.add_fault(fl::fault{kind, occurrence, EIO, after});
						try { node.host->commit_closes(); } catch (const std::system_error&) {}
						disk.clear_faults();
					}
					disk.crash(seed); ++points;
					recover(disk, std::string(op_name(kind)) + " " + std::to_string(occurrence) + (after ? " after" : " before") + ", seed " + std::to_string(seed) + ": ");
				}
			}
		}
	}
	std::cout << "staged_crash: " << points << " points, " << closed << " groups recovered closed, " << open << " open\n";
	check(closed > 0 && open > 0, "the faults leave groups closed and groups open");
}
// Host::flush_device reaches IO::flush_device once per call and opens, creates and removes no
// name, a group's view forwards it the same way, and a failure propagates to the caller; the next
// call flushes again.
void flush_device() {
	fl::filesystem disk;
	Node node(disk);
	const auto before = node.io->names.size();
	check(node.io->flushes == 0, "a host that has not been asked flushes no device");
	node.host->flush_device();
	check(node.io->flushes == 1, "one Host::flush_device is one IO::flush_device");
	node.host->flush_device(); node.host->flush_device();
	check(node.io->flushes == 3, "each Host::flush_device is its own IO::flush_device");
	check(node.io->names.size() == before, "a device flush opens, creates and removes no name");
	node.io->flush_fails = true;
	bool threw = false;
	try { node.host->flush_device(); } catch (const std::system_error& e) { threw = e.code() == std::error_code(EIO, std::generic_category()); }
	check(threw && node.io->flushes == 4 && !node.io->flush_fails, "a failed device flush reaches the caller with its errno");
	node.host->flush_device();
	check(node.io->flushes == 5, "a flush after a failure flushes again");
	auto view = node.host->group_io(7);
	view->flush_device();
	check(node.io->flushes == 6, "a group view's flush_device is one IO::flush_device");
	node.io->flush_fails = true;
	threw = false;
	try { view->flush_device(); } catch (const std::system_error& e) { threw = e.code() == std::error_code(EIO, std::generic_category()); }
	check(threw && node.io->flushes == 7, "a failed flush through a view reaches the caller with its errno");
}
}  // namespace

int main(int argc, char** argv) {
	const std::string only = argc > 1 ? argv[1] : "";
	const std::vector<std::pair<std::string, void (*)()>> cases{
		{"flush_device", flush_device}, {"names", names}, {"reclaim_isolation", reclaim_isolation}, {"census", census},
		{"closed_reopen", closed_reopen}, {"recreate", recreate}, {"failed_close", failed_close}, {"failed_reopen", failed_reopen}, {"close_in_doubt", close_in_doubt}, {"failed_close_crash", failed_close_crash}, {"loop_slots", loop_slots}, {"close_behind", close_behind},
		{"sealer_close", sealer_close}, {"sealer_close_crash", sealer_close_crash}, {"second_recovery", second_recovery}, {"lock", lock}, {"host_outlives", host_outlives}, {"view_sweep", view_sweep}, {"closed_view", closed_view},
		{"loop_views", loop_views}, {"loop_handoff", loop_handoff}, {"handoff_close", handoff_close}, {"handoff_scope", handoff_scope},
		{"idle_crash", idle_crash}, {"idle_damage", idle_damage},
		{"split_crash", split_crash}, {"table_damage", table_damage}, {"park_mid_turn", park_mid_turn}, {"split_stale_node", split_stale_node},
		{"idle_unmanifested", idle_unmanifested}, {"split_orphan", split_orphan}, {"missing_shard", missing_shard}, {"first_split_crash", first_split_crash},
		{"park_unheld", park_unheld},
		{"close_superseded", close_superseded}, {"closed_recovery", closed_recovery}, {"staged_commit", staged_commit}, {"staged_reopen", staged_reopen},
		{"staged_park", staged_park}, {"staged_slot_commit", staged_slot_commit}, {"staged_after_reopen", staged_after_reopen}, {"staged_delete", staged_delete},
		{"staged_sealed", staged_sealed}, {"staged_failed", staged_failed}, {"staged_then_now", staged_then_now}, {"staged_lose", staged_lose},
		{"staged_stat_eio", staged_stat_eio}, {"staged_crash", staged_crash},
		{"compat_rftw", compat_rftw}, {"compat_rftw_host_loops", compat_rftw_host_loops}, {"compat_manifest", compat_manifest}, {"compat_data_file", compat_data_file},
		{"compat_batch", compat_batch}, {"compat_layout", compat_layout}, {"compat_table", compat_table}, {"compat_framing", compat_framing},
		{"compat_artifacts", compat_artifacts}, {"compat_admit", compat_admit}, {"compat_shared_admit", compat_shared_admit}, {"compat_later_header", compat_later_header},
		{"compat_fragment_type", compat_fragment_type}, {"compat_fragment_reserved", compat_fragment_reserved}, {"compat_fragment_end", compat_fragment_end},
		{"compat_framing_fragment", compat_framing_fragment}, {"compat_writers", compat_writers},
		{"compat_host_leftovers", compat_host_leftovers}, {"compat_shared_manifest", compat_shared_manifest}, {"compat_framing_shape", compat_framing_shape},
		{"compat_fragment_split", compat_fragment_split}, {"compat_formats", compat_formats}};
	bool ran = false;
	for (const auto& [name, run] : cases) {
		if (!only.empty() && only != name) { continue; }
		ran = true;
		try { run(); } catch (const std::exception& error) { check(false, name + ": " + error.what()); }
	}
	check(ran, "a host case named " + only);
	std::cout << checks << " host checks, " << failures << " failures\n";
	return failures ? 1 : 0;
}
