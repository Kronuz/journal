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

// Every persisted format's version window (docs/mechanisms/compatibility.md): one fixture per
// format at a version this build does not read, its checks passing, each refused as Unsupported
// naming the version and the window with the directory byte-identical; recovery's admission of the
// frontier; the turn log's closed fragment types and reserved byte; and the writers' versions.
// host_test.cc includes it and lists its cases (`host_test compat_<case>`), so each is its own
// test entry; on POSIX directories under .scratch/.
#pragma once
#include "host_support.h"
#include <fstream>
#include <map>
#include <optional>

namespace compat {
namespace d = kronuz::journal::turn_log_detail;
namespace f = kronuz::journal::framing;
namespace fs = std::filesystem;

const j::Identity identity{'C', 'O', 'M', 'P', 'A', 'T'};
const j::TurnLogOptions small{8 * 512, 512, 1};  // 512-byte blocks, 4 KiB segments
const j::TurnLogOptions host_turns{16 * 1024, 1024, 1, 4, 4096};
const j::PosixIOOptions full{j::FlushMode::full};

struct Directory {
	fs::path path;
	explicit Directory(const std::string& name) : path(fs::current_path() / ".scratch" / ("compat-" + name)) {
		fs::remove_all(path); fs::create_directories(path); fs::permissions(path, fs::perms::owner_all);
	}
	~Directory() { fs::remove_all(path); }
	fs::path operator/(const std::string& name) const { return path / name; }
};
std::string slurp(const fs::path& path) { std::ifstream file(path, std::ios::binary); return {std::istreambuf_iterator<char>(file), {}}; }
void spit(const fs::path& path, std::string_view bytes) { std::ofstream file(path, std::ios::binary | std::ios::trunc); file.write(bytes.data(), static_cast<std::streamsize>(bytes.size())); }
std::string le32(std::uint32_t value) { std::string bytes; j::put32(bytes, value); return bytes; }
// Seals bytes [begin, end) again: the CRC-32C over them but their last 4 bytes, stored in those.
void reseal_end(std::string& bytes, std::size_t end, std::size_t begin = 0) { bytes.replace(end - 4, 4, le32(j::crc32c(std::string_view(bytes).substr(begin, end - 4 - begin)))); }
// The first file whose name starts with `prefix`, in name order.
std::string first(const Directory& directory, std::string_view prefix) {
	std::optional<std::string> found;
	for (const auto& entry : fs::directory_iterator(directory.path)) {
		auto name = entry.path().filename().string();
		if (name.starts_with(prefix) && (!found || name < *found)) { found = name; }
	}
	if (!found) { throw std::runtime_error("no file starts with " + std::string(prefix)); }
	return *found;
}

// The directory's names and bytes.
using Snapshot = std::map<std::string, std::string>;
Snapshot snapshot(const Directory& directory) {
	Snapshot files;
	for (const auto& entry : fs::recursive_directory_iterator(directory.path)) {
		if (entry.is_regular_file()) { files[fs::relative(entry.path(), directory.path).string()] = slurp(entry.path()); }
	}
	return files;
}
// `open` refuses as Unsupported naming `family`, the version found and the window, and leaves the
// directory byte-identical.
template <class Open> void refuses(const Directory& directory, Open&& open, std::string_view family, std::uint32_t found, std::uint32_t oldest, std::uint32_t newest, const std::string& what) {
	const auto before = snapshot(directory);
	std::optional<j::Unsupported> caught; std::string other = "nothing";
	try { open(); } catch (const j::Unsupported& error) { caught = error; } catch (const std::exception& error) { other = error.what(); }
	const j::Format window{family, static_cast<unsigned>(family == "RFTW" || family == "RJHL" || family == "RJGT" ? 4 : family == "STRLOG" ? 2 : 1), oldest, newest};
	const auto message = "unsupported " + window.magic(found) + ": this build reads " + window.magic(oldest) + " through " + window.magic(newest);
	check(caught && caught->family() == family && caught->found() == found && caught->oldest() == oldest && caught->newest() == newest && caught->what() == message,
		what + ": refused as \"" + message + "\" (got " + (caught ? std::string(caught->what()) : other) + ")");
	check(snapshot(directory) == before, what + ": the directory is byte-identical after the refusal");
}

// A turn log in `directory` holding `turns` turns of one 300-byte record each.
void write_turns(const Directory& directory, unsigned turns) {
	j::PosixIO io(directory.path, full); auto owner = io.acquire_owner(!fs::exists(directory / "owner.lock"));
	j::TurnRecovery recovered; j::TurnLog log(io, identity, recovered, small);
	for (unsigned t = 0; t < turns; ++t) {
		const auto sequence = log.sequence(1) + 1;
		log.append(std::vector{j::TurnRecord{1, sequence, j::TurnRecordKind::Batch, std::string(300, static_cast<char>('a' + t % 26)), sequence - 1}});
	}
}
void open_turns(const Directory& directory) {
	j::PosixIO io(directory.path, full); auto owner = io.acquire_owner(false);
	j::TurnRecovery recovered; j::TurnLog log(io, identity, recovered, small);
}
std::uint64_t segment_of(const std::string& name) { return *d::segment_number(name); }
// Rewrites sector `index` of segment `name` with `edit`, then seals it again as current.
template <class Edit> void edit_sector(const Directory& directory, const std::string& name, std::uint64_t index, Edit&& edit) {
	auto bytes = slurp(directory / name);
	auto* sector = bytes.data() + index * d::sector_bytes;
	if (d::verdict(sector, segment_of(name), index) != d::Sector::current) { throw std::runtime_error("the fixture's sector is not current"); }
	edit(sector);
	d::seal(sector, segment_of(name), index);
	spit(directory / name, bytes);
}

// A1: RFTW0003 with its header laid out differently past the envelope (the count moved), mid-segment.
void rftw0003() {
	Directory directory("rftw0003");
	write_turns(directory, 20);
	const auto name = first(directory, "turns-");
	edit_sector(directory, name, 2, [](char* sector) {
		if (std::string_view(sector, 8) != d::magic) { throw std::runtime_error("block 2 has no header"); }
		std::copy_n("RFTW0003", 8, sector); f::store(sector + 56, 0x7ff0, 2);  // no RFTW0002 reader could parse this count
	});
	refuses(directory, [&] { open_turns(directory); }, "RFTW", 3, 2, 2, "RFTW0003 at a turn log's open");
	refuses(directory, [&] {
		j::PosixIO io(directory.path, full); auto owner = io.acquire_owner(false); j::TurnLog::read(io, identity, small);
	}, "RFTW", 3, 2, 2, "RFTW0003 at a read without writing (a re-partition's)");
	// The record reader judges a block it enters too: a read from block 2's start enters it first.
	j::PosixIO io(directory.path, full); auto file = io.open_existing(name);
	const auto stream = d::stream(identity, small.block_bytes, segment_of(name), 1);
	refuses(directory, [&] { d::read_record(*file, stream, 2 * d::data_bytes(small.block_bytes)); }, "RFTW", 3, 2, 2, "RFTW0003 at the record reader");
}

// A1, the host: loop 1's log holds RFTW0003; loop 0's must not write its open record first.
void rftw0003_host() {
	Directory directory("rftw0003-host");
	{
		auto io = std::make_shared<j::PosixIO>(directory.path, full);
		j::Host host(io, identity, j::HostOptions{2, host_turns});
	}
	std::string name;
	for (const auto& entry : fs::directory_iterator(directory.path)) {
		const auto log = j::host_detail::log_name(entry.path().filename().string());
		if (log && log->loop == 1 && (name.empty() || entry.path().filename().string() < name)) { name = entry.path().filename().string(); }
	}
	const auto segment = *d::segment_number(j::host_detail::log_name(name)->inner);
	auto bytes = slurp(directory / name);
	if (d::verdict(bytes.data(), segment, 0) != d::Sector::current) { throw std::runtime_error("loop 1's first sector is not current"); }
	std::copy_n("RFTW0003", 8, bytes.data()); d::seal(bytes.data(), segment, 0); spit(directory / name, bytes);
	refuses(directory, [&] {
		auto io = std::make_shared<j::PosixIO>(directory.path, full); j::Host host(io, identity, j::HostOptions{2, host_turns});
	}, "RFTW", 3, 2, 2, "RFTW0003 in a host's second loop");
}

// An owned journal with `batches` batches.
void write_journal(const Directory& directory, unsigned batches) {
	j::PosixIO io(directory.path, full); j::Journal journal(io); journal.create(identity);
	for (unsigned b = 0; b < batches; ++b) { journal.append_batch("batch-" + std::to_string(b)); }
}
std::size_t recover_journal(const Directory& directory) {
	j::PosixIO io(directory.path, full); j::Journal journal(io); std::size_t replayed = 0;
	journal.recover([&](std::uint64_t, std::string_view) { ++replayed; });
	return replayed;
}

// A1: KRNZJMC3, its CRC good.
void krnzjmc3() {
	Directory directory("krnzjmc3");
	write_journal(directory, 2);
	auto manifest = slurp(directory / "manifest");
	manifest[7] = '3'; reseal_end(manifest, manifest.size()); spit(directory / "manifest", manifest);
	refuses(directory, [&] { recover_journal(directory); }, "KRNZJMC", 3, 1, 2, "KRNZJMC3 at recovery");
	// A larger manifest of another version is judged before its size refuses it.
	manifest.insert(manifest.size() - 4, std::string(500, 'x')); reseal_end(manifest, manifest.size()); spit(directory / "manifest", manifest);
	refuses(directory, [&] { recover_journal(directory); }, "KRNZJMC", 3, 1, 2, "a KRNZJMC3 larger than any KRNZJMC2");
}

// A1: KNZJDTA3, its header's CRC good.
void knzjdta3() {
	Directory directory("knzjdta3");
	write_journal(directory, 2);
	const auto name = "journal-0000000000000001";
	auto data = slurp(directory / name);
	data[7] = '3'; reseal_end(data, 28); spit(directory / name, data);
	refuses(directory, [&] { recover_journal(directory); }, "KNZJDTA", 3, 1, 2, "KNZJDTA3 at recovery");
}

// A KTB batch header at `offset` of a data file whose header's CRC is `seal`.
std::string batch(std::string_view magic, std::uint32_t seal, std::uint64_t offset, std::uint64_t sequence, std::string_view payload) {
	std::string header(magic); j::put32(header, static_cast<std::uint32_t>(payload.size())); j::put64(header, sequence); j::put32(header, j::crc32c(payload));
	std::string bound; j::put32(bound, seal); j::put64(bound, offset); bound += header;
	j::put32(header, j::crc32c(bound));
	return header + std::string(payload);
}
// Appends a KTB2 batch past the frontier of a journal with three batches.
void ktb2_fixture(const Directory& directory) {
	write_journal(directory, 3);
	const auto name = directory / "journal-0000000000000001";
	auto data = slurp(name);
	std::string_view seal(data.data() + 24, 4);
	data += batch("KTB2", j::get32(seal), data.size(), 4, "four");
	spit(name, data);
}

// A1: a KTB2 batch past the frontier, its header's check good.
void ktb2() {
	Directory directory("ktb2");
	ktb2_fixture(directory);
	refuses(directory, [&] { recover_journal(directory); }, "KTB", 2, 1, 1, "a KTB2 batch past the frontier");
}

// A host with group 7 created and its table shard committed.
void write_host(const Directory& directory) {
	auto io = std::make_shared<j::PosixIO>(directory.path, full);
	j::Host host(io, identity, j::HostOptions{1, host_turns});
	j::Store store(host, 7, limits);
	store.create(identity);
	auto& turns = host.driver_of(7);
	while (!turns.idle()) { turns.commit(); }
}
void open_host(const Directory& directory) {
	auto io = std::make_shared<j::PosixIO>(directory.path, full); j::Host host(io, identity, j::HostOptions{1, host_turns});
}

// A1: RJHL0002, its CRC good.
void rjhl0002() {
	Directory directory("rjhl0002");
	write_host(directory);
	auto layout = slurp(directory / "layout");
	layout[7] = '2'; reseal_end(layout, layout.size()); spit(directory / "layout", layout);
	refuses(directory, [&] { open_host(directory); }, "RJHL", 2, 1, 1, "RJHL0002 at a host's open");
}

// A1: RJGT0002, its CRC good.
void rjgt0002() {
	Directory directory("rjgt0002");
	write_host(directory);
	const auto name = first(directory, "groups-");
	auto shard = slurp(directory / name);
	shard[7] = '2'; reseal_end(shard, shard.size()); spit(directory / name, shard);
	refuses(directory, [&] { open_host(directory); }, "RJGT", 2, 1, 1, "RJGT0002 at a host's open");
}

// A1: a newer framing block in the middle of a stream, its header's CRC good.
void strlog02() {
	Directory directory("strlog02");
	const f::Stream stream{"STRLOG01", identity, 512, 7, 1, false};
	f::Emitter emitter(stream, 0);
	std::vector<std::uint64_t> offsets;
	for (int r = 0; r < 12; ++r) { offsets.push_back(emitter.record(std::string(150 + r, static_cast<char>('a' + r)))); }
	auto bytes = std::string(emitter.bytes());
	const auto header = f::header_bytes(f::no_manifest);
	if (bytes.size() < 5 * 512) { throw std::runtime_error("the stream is shorter than five blocks"); }
	auto newer = bytes;
	newer[2 * 512 + 7] = '2'; reseal_end(newer, 2 * 512 + header, 2 * 512);
	spit(directory / "manifest-1", newer);
	j::PosixIO io(directory.path, full);
	auto read = [&] { auto file = io.open_existing("manifest-1"); return f::scan(f::read_file(*file), stream); };
	refuses(directory, read, "STRLOG", 2, 1, 1, "STRLOG02 mid-stream at the scan");
	std::optional<std::uint64_t> crossing;
	for (const auto& record : f::scan(bytes, stream).records) { if (record.offset < 2 * 512 && record.end > 2 * 512) { crossing = record.offset; } }
	if (!crossing) { throw std::runtime_error("no record crosses into block 2"); }
	refuses(directory, [&] { auto file = io.open_existing("manifest-1"); f::read_record(*file, stream, *crossing); }, "STRLOG", 2, 1, 1, "STRLOG02 at the record reader");
	// Damage before it stops the scan early: the later block is judged all the same.
	newer[512 + header + 30] ^= 0x5a;
	spit(directory / "manifest-1", newer);
	refuses(directory, read, "STRLOG", 2, 1, 1, "STRLOG02 after a damaged fragment");
	// The same stream at its own version reads whole.
	spit(directory / "manifest-1", bytes);
	auto clean = read();
	check(clean.tail == f::Tail::clean && clean.records.size() == offsets.size(), "the stream at its own version reads every record");
}

// A checkpointed owned journal; returns its checkpoint's artifact name.
std::string write_checkpoint(const Directory& directory) {
	j::PosixIO io(directory.path, full); j::Journal journal(io); journal.create(identity);
	journal.append_batch("before");
	auto build = [&](std::string_view bytes) { auto builder = journal.prepare_artifact(); builder.append_chunk(bytes); return builder.finish(); };
	auto bundle = build("bundle"); auto application = build("application");
	const auto frontier = journal.publish_checkpoint(bundle, std::array{application}, 1);
	journal.append_batch("after");
	return j::artifact_name(*frontier.checkpoint);
}
void recover_checkpoint(const Directory& directory) {
	j::PosixIO io(directory.path, full); j::Journal journal(io);
	journal.recover([](std::uint64_t, std::string_view) {}, [](const j::Frontier&, j::ArtifactReader&, std::span<j::ArtifactReader>) {});
}

// The table's other rows: KRNZART3 and a KNZSEAL2 seal at restore.
void artifacts() {
	{
		Directory directory("krnzart3");
		const auto name = write_checkpoint(directory);
		auto artifact = slurp(directory / name);
		check(artifact.substr(0, 8) == "KRNZART2" && artifact.substr(44, 8) == "KNZSEAL1", "a checkpoint writes KRNZART2 sealed by KNZSEAL1");
		artifact[7] = '3'; spit(directory / name, artifact);
		refuses(directory, [&] { recover_checkpoint(directory); }, "KRNZART", 3, 1, 2, "KRNZART3 at restore");
	}
	Directory directory("knzseal2");
	const auto name = write_checkpoint(directory);
	auto artifact = slurp(directory / name);
	artifact[44 + 7] = '2'; spit(directory / name, artifact);
	refuses(directory, [&] { recover_checkpoint(directory); }, "KNZSEAL", 2, 1, 1, "KNZSEAL2 at restore");
}

// A2: the caller refuses the frontier's identity before anything is read past it or written: no
// batch replayed, no rewrite, no cut of the torn tail recovery would report.
void admit() {
	Directory directory("admit");
	write_journal(directory, 2);
	{ std::ofstream data(directory / "journal-0000000000000001", std::ios::binary | std::ios::app); data << std::string(10, 'z'); }
	const auto before = snapshot(directory);
	std::optional<j::Identity> seen; std::size_t replayed = 0; bool refused = false;
	try {
		j::PosixIO io(directory.path, full); j::Journal journal(io);
		journal.recover([&](std::uint64_t, std::string_view) { ++replayed; }, [](const j::Frontier&, j::ArtifactReader&, std::span<j::ArtifactReader>) {},
			[&](const j::Frontier& frontier) { seen = frontier.identity; throw std::runtime_error("refused identity"); });
	} catch (const std::runtime_error& error) { refused = std::string(error.what()) == "refused identity"; }
	check(refused && seen == identity, "admit sees the frontier's identity and its refusal is recover's");
	check(replayed == 0, "admit refuses before any batch is replayed");
	check(snapshot(directory) == before, "admit refuses before any byte is written: the torn tail is not cut");
	j::PosixIO io(directory.path, full); j::Journal journal(io); std::size_t again = 0;
	const auto frontier = journal.recover([&](std::uint64_t, std::string_view) { ++again; });
	check(again == 2 && frontier.truncated == j::Truncation{10, 0}, "a later recovery still finds both batches and reports the tail");
}

// A2, a shared group: the caller refuses a closed group's table record before the reopen changes
// the table, and a held group's checkpoint record before any batch is replayed.
void shared_admit() {
	Directory directory("shared-admit");
	{
		auto io = std::make_shared<j::PosixIO>(directory.path, full);
		j::Host host(io, identity, j::HostOptions{1, host_turns});
		j::Store store(host, 7, limits);
		store.create(identity);
		auto& turns = host.driver_of(7);
		while (!turns.idle()) { turns.commit(); }
		while (!store.inventory_step(64).complete) {}
		store.close();
	}
	auto io = std::make_shared<j::PosixIO>(directory.path, full);
	j::Host host(io, identity, j::HostOptions{1, host_turns});
	check(host.status(7) == j::GroupStatus::closed, "the table holds the group closed");
	const auto before = snapshot(directory);
	std::optional<j::Identity> seen; bool refused = false;
	try {
		j::Store store(host, 7, limits);
		store.recover([](std::uint64_t, std::string_view) {}, [](const j::Frontier&, j::ArtifactReader&, std::span<j::ArtifactReader>) {},
			[&](const j::Frontier& frontier) { seen = frontier.identity; throw std::runtime_error("refused identity"); });
	} catch (const std::runtime_error& error) { refused = std::string(error.what()) == "refused identity"; }
	check(refused && seen == identity, "a closed group's table record is admitted by its identity");
	check(host.status(7) == j::GroupStatus::closed && snapshot(directory) == before, "the refusal leaves the group closed and the table unchanged");
}

// A2: recovery judges a batch header past a torn batch before it calls the log damaged or cuts it.
void later_header() {
	Directory directory("later-header");
	write_journal(directory, 2);
	const auto name = directory / "journal-0000000000000001";
	auto data = slurp(name);
	std::string_view sealed(data.data() + 24, 4);
	const auto seal = j::get32(sealed);
	const auto torn = batch("KTB1", seal, data.size(), 3, "three");
	data += torn.substr(0, torn.size() - 2);  // the third batch's payload is short: torn
	data += batch("KTB2", seal, data.size(), 4, "four");
	spit(name, data);
	refuses(directory, [&] { recover_journal(directory); }, "KTB", 2, 1, 1, "a KTB2 header after a torn batch");
}

// A3: a fragment header on a current sector, under RFTW0002, is all zeros or a fragment of this
// version: an unknown type, a nonzero reserved byte, or a zero length with either set is corrupt.
// The position of block 0's first fragment and of its data's end (one turn: the open record and
// the turn's records), in segment `name`.
std::pair<std::size_t, std::size_t> fragments(const Directory& directory, const std::string& name) {
	const auto bytes = slurp(directory / name);
	std::size_t position = d::header_fixed, start = position;
	if (f::get16(std::string_view(bytes).substr(56)) != d::no_manifest) { throw std::runtime_error("block 0 carries a manifest"); }
	while (f::get16(std::string_view(bytes).substr(position))) { position += d::fragment_header + f::get16(std::string_view(bytes).substr(position)); }
	if (position + d::fragment_header > d::sector_data) { throw std::runtime_error("block 0's data does not end inside it"); }
	return {start, position};
}
void corrupt_fragment(const std::string& what, bool at_end, std::size_t byte, char value) {
	Directory directory("fragment-" + what);
	write_turns(directory, 1);
	const auto name = first(directory, "turns-");
	const auto [start, end] = fragments(directory, name);
	edit_sector(directory, name, 0, [&](char* sector) { sector[(at_end ? end : start) + byte] = value; });
	const auto before = snapshot(directory);
	std::string got = "nothing";
	bool corrupt = false;
	try { open_turns(directory); } catch (const j::Corruption& error) { corrupt = true; got = error.what(); } catch (const std::exception& error) { got = error.what(); }
	check(corrupt && got == "unknown log fragment type or reserved byte", what + ": corrupt on a current sector, not a gap (got " + got + ")");
	check(snapshot(directory) == before, what + ": the open writes nothing");
}
void fragment_type() { corrupt_fragment("type", false, 2, 5); }
void fragment_reserved() { corrupt_fragment("reserved", false, 3, 1); }
void fragment_end() { corrupt_fragment("end", true, 2, static_cast<char>(f::Full)); }

// A3: the framing's fragment CRC covers its type and reserved byte, so an unknown one there whose
// CRC verifies is damage, never a torn tail.
void framing_fragment() {
	const f::Stream stream{"STRLOG01", identity, 512, 7, 1, false};
	f::Emitter emitter(stream, 0);
	emitter.record("first"); const auto second = emitter.record("second");
	for (auto [byte, value] : {std::pair{6, 5}, std::pair{7, 1}}) {
		auto bytes = std::string(emitter.bytes());
		bytes[second + byte] = static_cast<char>(value);
		bytes.replace(second, 4, le32([&] { j::Checksum sum; sum.update(std::string_view(bytes).substr(second + 4, f::fragment_header - 4)); sum.update(std::string_view(bytes).substr(second + f::fragment_header, 6)); return sum.value(); }()));
		const auto scan = f::scan(bytes, stream);
		check(scan.tail == f::Tail::damage && scan.records.size() == 1 && scan.at == second, std::string(byte == 6 ? "an unknown framing fragment type" : "a nonzero framing reserved byte") + " is damage");
	}
}

// A3: the writers write their own versions only. The turn log rolls over at every open into a new
// segment, never a block an earlier open wrote; the Journal appends KTB1 under the frontier's
// declared version and a checkpoint writes its own; after a refusal nothing appends.
void writer_versions() {
	{
		Directory directory("writer-turns");
		write_turns(directory, 3);
		const auto name = first(directory, "turns-");
		const auto old = slurp(directory / name);
		write_turns(directory, 2);
		check(slurp(directory / name) == old, "a reopened turn log writes nothing into a segment an earlier open wrote");
		std::string newest;
		for (const auto& entry : fs::directory_iterator(directory.path)) {
			const auto file = entry.path().filename().string();
			if (file.starts_with("turns-") && file > newest && slurp(entry.path()).substr(0, 8) != std::string(8, '\0')) { newest = file; }
		}
		check(newest != name && slurp(directory / newest).substr(0, 8) == "RFTW0002", "the reopened log's blocks are RFTW0002");
	}
	{
		Directory directory("writer-journal");
		write_journal(directory, 1);
		auto data = slurp(directory / "journal-0000000000000001");
		check(slurp(directory / "manifest").substr(0, 8) == "KRNZJMC1" && data.substr(0, 8) == "KNZJDTA1" && data.substr(28, 4) == "KTB1", "generation 1 is KRNZJMC1 and KNZJDTA1, its batches KTB1");
		{
			j::PosixIO io(directory.path, full); j::Journal journal(io); journal.recover([](std::uint64_t, std::string_view) {});
			journal.append_batch("under the declared version");
		}
		data = slurp(directory / "journal-0000000000000001");
		check(slurp(directory / "manifest").substr(0, 8) == "KRNZJMC1" && data.substr(0, 8) == "KNZJDTA1" && data.find("KTB1", 28 + 24) != std::string::npos, "an append after recovery stays under the declared KRNZJMC1 and KNZJDTA1, in KTB1");
	}
	{
		Directory directory("writer-checkpoint");
		write_checkpoint(directory);
		const auto generation = first(directory, "generation-");
		const auto data = slurp(directory / generation);
		check(slurp(directory / "manifest").substr(0, 8) == "KRNZJMC2" && data.substr(0, 8) == "KNZJDTA2" && data.substr(60, 4) == "KTB1", "a checkpoint generation is KRNZJMC2 and KNZJDTA2, its batches KTB1");
	}
	Directory directory("writer-refuses");
	ktb2_fixture(directory);
	const auto before = snapshot(directory);
	j::PosixIO io(directory.path, full); j::Journal journal(io);
	bool unsupported = false, appended = false;
	try { journal.recover([](std::uint64_t, std::string_view) {}); } catch (const j::Unsupported&) { unsupported = true; }
	try { journal.append_batch("over the newer batch"); appended = true; } catch (const std::exception&) {}
	check(unsupported && !appended && snapshot(directory) == before, "no append follows a refused recovery: the KTB2 batch is never cut or written over");
}

// The window's values: magics, versions read apart, and the error's name.
void formats() {
	check(d::format.magic(2) == d::magic && j::host_detail::layout_format.magic(1) == j::host_detail::layout_magic && j::host_detail::table_format.magic(1) == j::host_detail::table_magic,
		"each format's write version spells the magic its writer writes");
	check(d::format.version("RFTW0003") == 3u && !d::format.version("RFTX0002") && !d::format.version("RFTW00x2") && !d::format.version("RFTW"), "a version is the family's digits, read apart");
	const auto strlog = j::Format::of("STRLOG01");
	check(strlog.family == "STRLOG" && strlog.digits == 2 && strlog.oldest == 1 && strlog.newest == 1, "a stream's magic names its family and its one version");
	bool refused = false;
	try { j::judge(d::format, "RFTW0001"); } catch (const j::Unsupported& error) { refused = std::string(error.what()) == "unsupported RFTW0001: this build reads RFTW0002 through RFTW0002"; }
	check(refused && j::judge(d::format, "RFTW0002") == 2u && !j::judge(d::format, "XXXX0001"), "an older version is outside the window too; another family is not judged");
	check(!std::is_base_of_v<j::Corruption, j::Unsupported>, "Unsupported is never damage");
}
}  // namespace compat

namespace {
void compat_rftw() { compat::rftw0003(); }
void compat_rftw_host_loops() { compat::rftw0003_host(); }
void compat_manifest() { compat::krnzjmc3(); }
void compat_data_file() { compat::knzjdta3(); }
void compat_batch() { compat::ktb2(); }
void compat_layout() { compat::rjhl0002(); }
void compat_table() { compat::rjgt0002(); }
void compat_framing() { compat::strlog02(); }
void compat_artifacts() { compat::artifacts(); }
void compat_admit() { compat::admit(); }
void compat_shared_admit() { compat::shared_admit(); }
void compat_later_header() { compat::later_header(); }
void compat_fragment_type() { compat::fragment_type(); }
void compat_fragment_reserved() { compat::fragment_reserved(); }
void compat_fragment_end() { compat::fragment_end(); }
void compat_framing_fragment() { compat::framing_fragment(); }
void compat_writers() { compat::writer_versions(); }
void compat_formats() { compat::formats(); }
}  // namespace
