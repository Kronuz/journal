cmake_minimum_required(VERSION 3.16)
project(journal LANGUAGES CXX)

# Durable record storage over completion I/O: the journal, artifacts, mutations,
# reclamation, inventory, and storage admission. Header-only; no Asio or reactor.
include(FetchContent)
# The coroutine drivers run on task (blocking_scheduler, the wheel). Declared first, so this pin
# wins over the one completion declares (task:18eb516, an ancestor of this pin); no Asio.
FetchContent_Declare(task GIT_REPOSITORY https://github.com/Kronuz/task.git GIT_TAG 477a7d3f15a8951f2047616b834753177d838a8b)
set(TASK_ASIO OFF)
# completion::task: completion_ref, InlineCompletion and HeldCompletion over task.hh.
set(COMPLETION_TASK ON)
set(COMPLETION_ASIO OFF)
FetchContent_Declare(completion GIT_REPOSITORY https://github.com/Kronuz/completion.git GIT_TAG 9289796612910bf2cb95d2cfa98094e46ae6a85e)
# Fixed-vector reservation accounting shared with managed local storage.
FetchContent_Declare(allocators GIT_REPOSITORY https://github.com/Kronuz/allocators.git GIT_TAG 51da477219510c1aed1eb395099e644493304841)
# CRC-32C: one implementation, header-only, no dependencies.
FetchContent_Declare(crc32c GIT_REPOSITORY https://github.com/Kronuz/crc32c.git GIT_TAG 52889db30c9902c3ca42c932a4e6f4ca4f8da87b)
FetchContent_MakeAvailable(completion allocators crc32c)

add_library(journal INTERFACE)
target_include_directories(journal INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_compile_features(journal INTERFACE cxx_std_20)
target_link_libraries(journal INTERFACE completion::task allocators::resources crc32c::crc32c)
add_library(journal::journal ALIAS journal)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
	enable_testing()
	file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/.scratch")  # the tests' state
	# faultlab's faultfs, the crash model the power-loss tests and fuzzers run on; test-only. It
	# reuses the completion target declared above.
	FetchContent_Declare(faultlab GIT_REPOSITORY https://github.com/Kronuz/faultlab.git GIT_TAG b3f13880c6a5e9c5a1d14d49683563dd0b4e90e8)
	FetchContent_MakeAvailable(faultlab)
	set(faultfs_tests journal framing turn_log turn_log_power shared_store driver host host_delete placement turn_seal sync_seam lost_bound store_found)
	foreach(t journal inventory admission framing turn_log turn_log_power shared_store crc_fixture driver host host_delete placement turn_seal sync_seam lost_bound store_found)
		add_executable(journal_${t}_test test/${t}_test.cc)
		target_link_libraries(journal_${t}_test PRIVATE journal::journal)
		if(t IN_LIST faultfs_tests)
			target_link_libraries(journal_${t}_test PRIVATE faultlab::faultlab)
		endif()
		if(NOT t STREQUAL "placement" AND NOT t STREQUAL "turn_seal" AND NOT t STREQUAL "host" AND NOT t STREQUAL "host_delete" AND NOT t STREQUAL "store_found" AND NOT t STREQUAL "shared_store")
			add_test(NAME journal_${t} COMMAND journal_${t}_test)
			set_tests_properties(journal_${t} PROPERTIES TIMEOUT 30)
			if(t STREQUAL "lost_bound")
				set_tests_properties(journal_${t} PROPERTIES TIMEOUT 120)  # first_open: 92 cuts x 18 crash outcomes
			endif()
		endif()
	endforeach()
	target_sources(journal_host_test PRIVATE test/host_idle_test.cc)  # host_test's idle-group cases
	target_sources(journal_journal_test PRIVATE test/journal_artifact_test.cc test/journal_store_test.cc test/journal_reopen_test.cc)  # journal_test's other topics
	# Host runs one entry per case, read from host_test.cc's case list, so each has its own time
	# under the sanitizers and the cases run in parallel.
	set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/test/host_test.cc)
	file(READ ${CMAKE_CURRENT_SOURCE_DIR}/test/host_test.cc host_source)
	string(REGEX MATCHALL "\\{\"[a-z_]+\", [a-z_]+\\}" host_cases "${host_source}")
	foreach(entry ${host_cases})
		string(REGEX REPLACE "^\\{\"([a-z_]+)\".*" "\\1" c "${entry}")
		add_test(NAME journal_host_${c} COMMAND journal_host_test ${c})
		set_tests_properties(journal_host_${c} PROPERTIES TIMEOUT 600)
	endforeach()
	# Store::found runs one entry per case: cut and the power cases cut every mutation x 18 crash
	# outcomes; delete_tear, the equal ids in plain mode, where an unordered delete tore its shard.
	foreach(c whole cut refused abandoned failed_loop power power_one delete_tear)
		add_test(NAME journal_store_found_${c} COMMAND journal_store_found_test ${c})
		set_tests_properties(journal_store_found_${c} PROPERTIES TIMEOUT 600)
	endforeach()
	# crash_plain, crash_finish_plain and crash_split_plain cut the delete in plain flush mode.
	foreach(c reopen_empty stays_deleted crash crash_finish crash_plain crash_finish_plain crash_split_plain refused loop_thread)
		add_test(NAME journal_host_delete_${c} COMMAND journal_host_delete_test ${c})
		set_tests_properties(journal_host_delete_${c} PROPERTIES TIMEOUT 600)
	endforeach()
	# The record order (docs/mechanisms/record-order.md): one power-cut sweep per unsafe row, each
	# case in plain and in full flush mode.
	add_executable(journal_record_order_test test/record_order_test.cc)
	target_link_libraries(journal_record_order_test PRIVATE journal::journal faultlab::faultlab)
	foreach(c layout_new layout_repartition close commit_closes park transition block bounds lose open_killed killed_checkpoint killed_reclaim served_checkpoint served_append served_close served_found served_owned checkpoint sealed staged segment reclaim owned_create owned_append owned_barrier owned_tail owned_killed_report owned_first_append owned_failed_barrier owned_recovery_fails owned_returned_durable owned_fence_paths owned_checkpoint owned_reclaim)
		foreach(m plain full)
			add_test(NAME journal_record_order_${c}_${m} COMMAND journal_record_order_test ${c} ${m})
			set_tests_properties(journal_record_order_${c}_${m} PROPERTIES TIMEOUT 600)
		endforeach()
	endforeach()
	# Placement runs one entry per case, and remap's crash points in eight shards that together
	# cut every durable step: each entry stays well inside its timeout under TSan.
	foreach(c map repartition_lost repartition_damaged retention damaged_absent)
		add_test(NAME journal_placement_${c} COMMAND journal_placement_test ${c})
		set_tests_properties(journal_placement_${c} PROPERTIES TIMEOUT 600)
	endforeach()
	foreach(s RANGE 7)
		add_test(NAME journal_placement_remap_${s} COMMAND journal_placement_test remap ${s} 8)
		set_tests_properties(journal_placement_remap_${s} PROPERTIES TIMEOUT 600)
	endforeach()
	foreach(c crash sequence budget full_size staged_room bound forget_in_flight forget_from_sealer forget_threads trigger supersede unseal_owner lock_order wake_threads wake_refused wake_after_run unseal_threads repeat repeat_turns repeat_throw repeat_latent repeat_unseal repeat_threads)
		add_test(NAME journal_turn_seal_${c} COMMAND journal_turn_seal_test ${c})
		set_tests_properties(journal_turn_seal_${c} PROPERTIES TIMEOUT 600)
	endforeach()
	add_executable(journal_turn_bound_test test/turn_bound_test.cc)
	target_link_libraries(journal_turn_bound_test PRIVATE journal::journal faultlab::faultlab)
	foreach(c wave wave_run bound oversize owed forget crash)
		add_test(NAME journal_turn_bound_${c} COMMAND journal_turn_bound_test ${c})
		set_tests_properties(journal_turn_bound_${c} PROPERTIES TIMEOUT 600)
	endforeach()
	# The turn path's buffers: main's bytes, no allocation in a warm turn, forward copies in place.
	add_executable(journal_turn_buffers_test test/turn_buffers_test.cc)
	target_link_libraries(journal_turn_buffers_test PRIVATE journal::journal faultlab::faultlab)
	foreach(c bytes turns warm seal recycle forward power)
		add_test(NAME journal_turn_buffers_${c} COMMAND journal_turn_buffers_test ${c})
		set_tests_properties(journal_turn_buffers_${c} PROPERTIES TIMEOUT 600)
	endforeach()
	add_executable(journal_turn_buffers_probe test/turn_buffers_probe.cc)  # main vs. branch; not a test
	target_link_libraries(journal_turn_buffers_probe PRIVATE journal::journal faultlab::faultlab)
	target_compile_definitions(journal_crc_fixture_test PRIVATE JOURNAL_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures/crc32c")
	target_compile_definitions(journal_framing_test PRIVATE JOURNAL_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures/framing")
	set_tests_properties(journal_turn_log PROPERTIES TIMEOUT 120)  # a full flush per turn on macOS
	set_tests_properties(journal_framing PROPERTIES TIMEOUT 120)  # about 27 s under ASan and UBSan at -O0
	set_tests_properties(journal_crc_fixture PROPERTIES TIMEOUT 120)  # 217 full flushes on macOS: 12-21 s on a busy host
	set_tests_properties(journal_turn_log_power PROPERTIES TIMEOUT 600)
	# T9 in plain mode: a process crash loses nothing, a power loss only states a group was in.
	add_test(NAME journal_turn_log_power_plain COMMAND journal_turn_log_power_test plain)
	set_tests_properties(journal_turn_log_power_plain PROPERTIES TIMEOUT 600)
	# Plain mode, a power cut after a device flush: every group keeps what the flush made durable.
	add_test(NAME journal_turn_log_power_flushed COMMAND journal_turn_log_power_test flushed)
	set_tests_properties(journal_turn_log_power_flushed PROPERTIES TIMEOUT 600)
	# The same, each turn's barrier ordered by the test's IO: the turn log's own ordering points alone.
	add_test(NAME journal_turn_log_power_reclaim COMMAND journal_turn_log_power_test reclaim)
	set_tests_properties(journal_turn_log_power_reclaim PROPERTIES TIMEOUT 600)
	# The shared store's crash points, one entry per driver, so each has its own time under ASan.
	foreach(d sync tasks)
		add_test(NAME journal_shared_store_${d} COMMAND journal_shared_store_test 3 ${d})
		set_tests_properties(journal_shared_store_${d} PROPERTIES TIMEOUT 600)
	endforeach()
	# A closed group's refused recovery leaves the table and files as they were (reopen after the judges).
	add_test(NAME journal_shared_store_reopen_judged COMMAND journal_shared_store_test reopen_judged)
	set_tests_properties(journal_shared_store_reopen_judged PROPERTIES TIMEOUT 120)
	# T8: the shared journal's decoders, replayed over seeded inputs; libFuzzer with JOURNAL_FUZZ.
	add_executable(journal_fuzz_replay fuzz/fuzz_turn_log.cc fuzz/replay.cc)
	target_link_libraries(journal_fuzz_replay PRIVATE journal::journal faultlab::faultlab)
	add_test(NAME journal_fuzz_replay COMMAND journal_fuzz_replay)
	# The growing-log reader and its tail rule, replayed over the framing fixtures and their mutations.
	add_executable(journal_fuzz_framing_replay fuzz/fuzz_framing.cc fuzz/replay_framing.cc)
	target_link_libraries(journal_fuzz_framing_replay PRIVATE journal::journal faultlab::faultlab)
	target_compile_definitions(journal_fuzz_framing_replay PRIVATE JOURNAL_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures/framing")
	add_test(NAME journal_fuzz_framing_replay COMMAND journal_fuzz_framing_replay)
	option(JOURNAL_FUZZ "Build the libFuzzer target (Clang)" OFF)
	if(JOURNAL_FUZZ)
		add_executable(journal_fuzz fuzz/fuzz_turn_log.cc)
		target_link_libraries(journal_fuzz PRIVATE journal::journal faultlab::faultlab)
		target_compile_options(journal_fuzz PRIVATE -fsanitize=fuzzer,address,undefined -fno-sanitize-recover=all)
		target_link_options(journal_fuzz PRIVATE -fsanitize=fuzzer,address,undefined)
		set(JOURNAL_FUZZ_DECODER "" CACHE STRING "pin journal_fuzz to one decoder: segment or checkpoint; empty picks by the first byte")
		if(JOURNAL_FUZZ_DECODER STREQUAL "segment")
			target_compile_definitions(journal_fuzz PRIVATE JOURNAL_FUZZ_DECODER=0)
		elseif(JOURNAL_FUZZ_DECODER STREQUAL "checkpoint")
			target_compile_definitions(journal_fuzz PRIVATE JOURNAL_FUZZ_DECODER=1)
		elseif(NOT JOURNAL_FUZZ_DECODER STREQUAL "")
			message(FATAL_ERROR "JOURNAL_FUZZ_DECODER must be empty, segment or checkpoint, not '${JOURNAL_FUZZ_DECODER}'")
		endif()
		add_executable(journal_fuzz_framing fuzz/fuzz_framing.cc)
		target_link_libraries(journal_fuzz_framing PRIVATE journal::journal faultlab::faultlab)
		target_compile_options(journal_fuzz_framing PRIVATE -fsanitize=fuzzer,address,undefined -fno-sanitize-recover=all)
		target_link_options(journal_fuzz_framing PRIVATE -fsanitize=fuzzer,address,undefined)
	endif()
	if(APPLE OR CMAKE_SYSTEM_NAME STREQUAL "FreeBSD" OR CMAKE_SYSTEM_NAME STREQUAL "Linux")
		# Q3 (b): the descriptors idle groups hold on one host, on PosixIO.
		add_executable(journal_idle_cost bench/idle_cost.cc)
		target_link_libraries(journal_idle_cost PRIVATE journal::journal)
		add_executable(journal_completion_test test/completion_test.cc)
		target_link_libraries(journal_completion_test PRIVATE journal::journal)
		add_test(NAME journal_completion COMMAND journal_completion_test)
		set_tests_properties(journal_completion PROPERTIES TIMEOUT 30)
		# The flush mode through completion's sync seam: a host's turns and checkpoint, the full-mode
		# refusal, and the recorded calls against faultlab's model.
		add_executable(journal_sync_mode_test test/sync_mode_test.cc)
		target_link_libraries(journal_sync_mode_test PRIVATE journal::journal faultlab::faultlab)
		foreach(c host refusal table)
			add_test(NAME journal_sync_mode_${c} COMMAND journal_sync_mode_test ${c})
			set_tests_properties(journal_sync_mode_${c} PROPERTIES TIMEOUT 120)
		endforeach()
	endif()
	if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
		add_executable(journal_linux_completion_test test/linux_completion_test.cc)
		target_link_libraries(journal_linux_completion_test PRIVATE journal::journal)
		add_test(NAME journal_linux_completion COMMAND journal_linux_completion_test)
		set_tests_properties(journal_linux_completion PROPERTIES TIMEOUT 30)
		add_executable(journal_completion_bench bench/completion_bench.cc)
		target_link_libraries(journal_completion_bench PRIVATE journal::journal)
	endif()
	foreach(b bench checkpoint_bench found_bench reclaim_bench turn_bench)
		add_executable(journal_${b} bench/${b}.cc)
		target_link_libraries(journal_${b} PRIVATE journal::journal)
	endforeach()
	add_executable(journal_delete_bench test/delete_bench.cc)
	target_link_libraries(journal_delete_bench PRIVATE journal::journal)
	add_executable(journal_record_order_bench test/record_order_bench.cc)
	target_link_libraries(journal_record_order_bench PRIVATE journal::journal)
	add_executable(journal_group_io_bench bench/group_io_bench.cc)
	target_link_libraries(journal_group_io_bench PRIVATE journal::journal faultlab::faultlab)
	add_executable(journal_demo examples/demo.cc)
	target_link_libraries(journal_demo PRIVATE journal::journal)
endif()
