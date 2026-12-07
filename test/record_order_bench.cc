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

// The wall time of the operations record-order.md orders, on PosixIO: per group, a create with
// its first batch, a checkpoint (two 4 KiB artifacts and its publication), a batch, a second
// checkpoint, the reclaim of the first one's artifacts, and the close. `journal_record_order_bench
// DIR full|plain [N]` (default 50 groups); prints each operation's median, p90 and mean in ms.
#include "completion/posix.h"
#include "journal/store.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <map>
#include <string>
#include <sys/stat.h>
#include <vector>

namespace j = kronuz::journal;

namespace {
void commit(j::Host& host) { while (!host.driver(0).idle()) { host.driver(0).commit(); } }
void ready(j::Store& store) { while (!store.inventory_step(64).complete) {} }
j::Identity identity(std::uint64_t group) { j::Identity id{'R'}; for (unsigned i = 0; i < 8; ++i) { id[1 + i] = static_cast<char>(group >> (8 * i)); } return id; }
}  // namespace

int main(int argc, char** argv) {
	if (argc < 3) { std::fprintf(stderr, "usage: journal_record_order_bench DIR full|plain [N]\n"); return 2; }
	const std::filesystem::path directory = std::filesystem::path(argv[1]) / ("record-order-bench-" + std::string(argv[2]));
	const auto mode = std::string(argv[2]) == "plain" ? j::FlushMode::plain : j::FlushMode::full;
	const std::size_t count = argc > 3 ? std::stoull(argv[3]) : 50;
	std::filesystem::remove_all(directory); std::filesystem::create_directories(directory); ::chmod(directory.c_str(), 0700);
	const j::AdmissionLimits limits{{64u << 20, 4096}, {1u << 20, 8}, {8u << 20, 8}, 64, 3};
	const std::string artifact(4096, 'a');
	std::map<std::string, std::vector<double>> wall;
	const std::vector<std::string> order{"create", "checkpoint", "reclaim", "close"};
	auto timed = [&](const std::string& name, const std::function<void()>& run) {
		const auto begin = std::chrono::steady_clock::now();
		run();
		wall[name].push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count());
	};
	{
		j::Host host(std::make_shared<j::PosixIO>(directory, j::PosixIOOptions{mode}), {'R', 'B', 'E', 'N', 'C', 'H'}, j::HostOptions{1, {1u << 20, 32u << 10, 1, 4, 256u << 10}});
		for (std::size_t i = 0; i < count; ++i) {
			const std::uint64_t group = 1 + i;
			j::Store store(host, group, limits);
			auto append = [&](const char* batch) {
				auto operation = store.begin_append(std::move(*store.reserve_append(j::AdmissionClass::Normal, 5)), batch);
				commit(host); operation->result();
			};
			auto checkpoint = [&] {
				auto id = store.reserve_replacement(artifact.size(), artifact.size());
				store.begin_artifact(*id, j::ArtifactPart::Application); store.write_chunk(*id, artifact); store.finish_artifact(*id);
				store.begin_artifact(*id, j::ArtifactPart::Bundle); store.write_chunk(*id, artifact); store.finish_artifact(*id);
				auto publication = store.begin_publication(*id, store.frontier().sequence);
				commit(host); publication->result();
			};
			timed("create", [&] { store.create(identity(group)); commit(host); ready(store); append("batch"); });
			checkpoint();
			append("again");
			timed("checkpoint", checkpoint);
			timed("reclaim", [&] { while (store.reclaim_step(64).removed) {} });
			timed("close", [&] { store.close(); });
		}
	}
	std::filesystem::remove_all(directory);
	for (const auto& name : order) {
		auto& times = wall[name];
		std::sort(times.begin(), times.end());
		double total = 0; for (auto w : times) { total += w; }
		std::printf("%s %s: %zu, median %.3f ms, p90 %.3f ms, mean %.3f ms\n", name.c_str(), argv[2], times.size(), times[times.size() / 2], times[times.size() * 9 / 10], total / static_cast<double>(times.size()));
	}
	return 0;
}
