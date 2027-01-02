#!/usr/bin/env python3
# Applies one named mutant to the checkout, builds the test that must kill it, runs it, and exits
# with the verdict: 0 when the test fails (the mutant is killed), 1 when it passes (the mutant
# survived), 2 when it hangs past the time limit (a hang proves nothing, except at a mutant listed
# in HANG_KILLS, whose defect is a hang: that one is killed), 126 when the mutant does
# not apply or build. A survivor is a failure, so a job running this reads the exit directly. It
# prints the run's whole output. test/mutants_apply_test.py checks that every mutant applies.
# `mutants.py NAME [cmake flags]`.
# `mutants.py --all [cmake flags]` runs every mutant in turn at one build directory, prints a line
# each (applied, then KILLED or SURVIVED), and exits 0 only when every one is killed (otherwise the
# worst verdict: 126, then 2, then 1). `--all=I/N` runs the I-th of N interleaved shares (I from 0).
# `mutants.py --harmless [cmake flags]` runs a control that changes a comment only, so it must
# survive: exit 1 proves the harness reports a survivor.
# `mutants.py --build NAME [cmake flags]` only builds it at .scratch/m-NAME/ and restores the
# source: a fails-without job's --build, whose command runs that test plainly. A mutant whose path
# is a list applies each (path, old, new) in it.
import os, subprocess, sys

MUTANTS = {
    # A turn acknowledged after its write alone: power loss then loses acknowledged batches.
    "no-sync-data": ("include/journal/turn_driver.h",
        "request_.kind = PrimitiveKind::SyncData; request_.token.step = 2; request_.bytes = {}; request_.offset = 0;\n\t\t\t\treturn true;",
        "done_ = true;\n\t\t\t\treturn true;",
        "journal_shared_store_test", ["1", "tasks"]),
    # A shared append that does not wait for its barrier.
    "no-barrier-wait": ("include/journal/store.h",
        "if (shared()) { co_await journal_->turns()->durable(journal_->group(), sequence, std::move(token)); }",
        "if (shared()) { co_return; }",
        "journal_shared_store_test", ["1", "tasks"]),
    # The entry returns once the task finishes, before committing what it staged.
    "entry-skips-commit": ("include/journal/blocking.h",
        "\t\tif (!turns.idle()) {\n\t\t\ttry { turns.commit(); }",
        "\t\tif (!result.finished && !turns.idle()) {\n\t\t\ttry { turns.commit(); }",
        "journal_driver_test", ["entry_staged_cancelled"]),
    # The entry sleeps with no deadline armed: a lost wake hangs instead of throwing.
    "entry-waits-without-deadline": ("include/journal/blocking.h",
        "scheduler.drive([&] { return result.finished || !turns.idle(); });",
        "scheduler.drive([&] { return result.finished || !turns.idle(); }, [] { return true; });",
        "journal_driver_test", ["entry_live_token"]),
    # stalled names no group.
    "stalled-without-groups": ("include/journal/blocking.h",
        "throw stalled(turns.waiting_groups());", "throw stalled({});",
        "journal_driver_test", ["entry_lost_wake"]),
    # The barrier resumes a waiter whose claim the cancel won: a second resume.
    "wake-ignores-claim": ('include/journal/turn_driver.h',
        'if (waiter->claim(outcome)) { waiter->home.post(waiter->handle); }',
        'waiter->claim(outcome); waiter->home.post(waiter->handle);',
        'journal_driver_test', ['cancel_races_barrier']),
    # The cancel callback unlinks on the requesting thread instead of hopping to the loop (TSan).
    "cancel-without-hop": ("include/journal/turn_driver.h",
        "waiter->home.post_call(&hop, waiter);", "hop(waiter);",
        "journal_driver_test", ["cancel_hops"]),
    # The table's lost ids never reach the logs: a lost id appends again once the damage is gone.
    "remap-forget": ("include/journal/host.h",
        "if (entry.state == GroupState::lost) { loop.lost.insert(id); continue; }", "if (false) { loop.lost.insert(id); continue; }",
        "journal_placement_test", ["lost_retention"]),
    # A re-partition that does not mark recovery's lost ids before it writes the new generation.
    "repartition-skips-mark": ("include/journal/host.h",
        "\t\tmark_lost(lost);\n\t\thost_detail::replace_file", "\t\thost_detail::replace_file",
        "journal_placement_test", ["repartition_damaged"]),
    # An open that does not mark the lost ids: retention then forgets them.
    "open-skips-mark": ("include/journal/host.h",
        "\t\tfor (auto id : mark_bounds(bounded)) { lost.erase(id); }\n\t\tmark_lost(lost);\n\t}",
        "\t\tfor (auto id : mark_bounds(bounded)) { lost.erase(id); }\n\t}",
        "journal_placement_test", ["lost_retention"]),
    # A multi-loop open that marks no lost id of its last loop: a one-loop host still marks all.
    "settle-skips-last-loop": ("include/journal/host.h",
        "\t\tfor (auto id : mark_bounds(bounded)) { lost.erase(id); }\n\t\tmark_lost(lost);\n\t}",
        "\t\tfor (auto id : mark_bounds(bounded)) { lost.erase(id); }\n\t\tstd::erase_if(lost, [&](std::uint64_t id) { return loops_ > 1 && loop(id) == loops_ - 1; });\n\t\tmark_lost(lost);\n\t}",
        "journal_placement_test", ["multi_loop_lost"]),
    # Artifact names that drop the group's id: two groups collide.
    "group-blind-names": ('include/journal/host_table.h',
        'inline std::string group_prefix(std::uint64_t group) { return "g" + hex(group, 16) + "-"; }',
        'inline std::string group_prefix(std::uint64_t) { return "g-"; }',
        'journal_host_test', ['reclaim_isolation']),
    # A group's census and reclamation list the directory instead of probing its names.
    "group-scans": ("include/journal/host.h",
        "\t\t\tstd::uint64_t incarnation, serial, high;\n",
        "\t\t\tif (group) { return io->scan_directory(); }\n\t\t\tstd::uint64_t incarnation, serial, high;\n",
        "journal_host_test", ["census"]),
    # A closed group reopened in the table before its checkpoint's restore judges it: a refused
    # restore leaves the group open.
    "reopen-before-restore": ("include/journal/journal.h",
        "\t\t\t\trestore_checkpoint(entry->manifest, restore);\n\t\t\t\tif (status == GroupStatus::closed) { host_->reopen_group(group_); }\n",
        "\t\t\t\tif (status == GroupStatus::closed) { host_->reopen_group(group_); }\n\t\t\t\trestore_checkpoint(entry->manifest, restore);\n",
        "journal_shared_store_test", ["reopen_judged"]),
    # A closed group recovered from its loop's log, not the table.
    "reopen-from-log": ('include/journal/journal.h',
        '\t\t\tif (!turns_->has_group(group_) && !released) {',
        '\t\t\tif (false) {',
        'journal_host_test', ['closed_reopen']),
    # A group created again keeps its first incarnation's name space.
    "same-incarnation": ("include/journal/host.h",
        "entry = GroupEntry{entry.incarnation + 1, GroupState::open,", "entry = GroupEntry{1, GroupState::open,",
        "journal_host_test", ["recreate"]),
    # A damaged log keeps quiet about an open group it holds nothing of: create takes its id (F1).
    "damaged-keeps-absent": ('include/journal/turn_log.h',
        '\tif (damaged) {\n\t\tfor (auto group : known.open) {',
        '\tif (false) {\n\t\tfor (auto group : known.open) {',
        'journal_placement_test', ['damaged_absent']),
    # The log forgets a closing group before its table write is durable (F2).
    "close-forgets-first": ('include/journal/host.h',
        '\t\t\tswapped = true;\n\t\t\tcommit(groups);',
        '\t\t\tswapped = true;\n\t\t\tfor (const auto& record : records) { driver_of(record.group).forget(record.group, record.sequence + 1); }\n\t\t\tcommit(groups);',
        'journal_host_test', ['failed_close']),
    # A failed table write keeps its change in memory (F4).
    "update-keeps-change": ('include/journal/host.h',
        '\t\t\tif (before) { entry = std::move(*before); } else { shard.erase(group); }\n\t\t\tthrow;',
        '\t\t\tthrow;',
        'journal_host_delete_test', ['refused']),
    # A failed close restores the group to open, not in doubt: a live recovery appends past a
    # close the disk may hold.
    "close-restores-open": ('include/journal/host.h',
        '\t\t\t\tif (auto found = shard.find(record.group); found != shard.end()) { found->second.in_doubt = true; }\n',
        '',
        'journal_host_test', ['close_in_doubt']),
    # The Store whose close failed is not fenced: it appends past a close the disk may hold.
    "close-unfenced": ("include/journal/journal.h",
        "catch (...) { owner_->failed = true; throw; }\n\t\thold_.reset();", "catch (...) { throw; }\n\t\thold_.reset();",
        "journal_host_test", ["close_in_doubt"]),
    # The host holds a group whose close is in doubt.
    "hold-ignores-doubt": ("include/journal/host.h",
        "if (const auto* found = resident(group); found && found->in_doubt) {", "if (const auto* found = resident(group); found && false) {",
        "journal_host_test", ["close_in_doubt"]),
    # A second recovery on one host takes the table's stale checkpoint (F3).
    "recover-twice-from-table": ('include/journal/journal.h',
        'const bool released = !turns_->has_group(group_) && turns_->holds(group_);',
        'const bool released = false;',
        'journal_host_test', ['second_recovery']),
    # journal-idle-groups: a parked (closed) group counted open, as D10 item 3 wrote it: any
    # damage then loses every parked group (review F3).
    "parked-as-open": ("include/journal/host.h",
        "if (entry.state == GroupState::open) { loop.open.push_back(id); }", "loop.open.push_back(id);",
        "journal_host_test", ["idle_damage"]),
    # A wake whose table flip never commits before its turn: a crash then reads the group parked
    # and drops its acknowledged post-wake records.
    "wake-skips-commit": ("include/journal/host.h",
        "\t\t\tdrivers_.back()->before_turn([this, loop] { commit_transitions(loop); });\n", "",
        "journal_host_test", ["idle_crash"]),
    # A create's first serial block, undurable until its first turn: an artifact named by it
    # leaks once a crash loses the create.
    "create-with-block": ('include/journal/host.h',
        'entry = GroupEntry{entry.incarnation + 1, GroupState::open, 0, 0, entry.base, {}, 0};',
        'entry = GroupEntry{entry.incarnation + 1, GroupState::open, 0, host_detail::serial_block, entry.base, {}, 0};',
        'journal_host_test', ['recreate']),
    # Park ignores the log: a parked group keeps its checkpoint live, so the log never shrinks.
    "park-keeps-log": ("include/journal/host.h",
        "{ driver_of(record.group).forget(record.group, record.sequence + 1); opened_", "{ opened_",
        "journal_journal_test", ["park_count"]),
    # A damaged table shard fails the host's open instead of its own groups.
    "damaged-shard-fails-open": ("include/journal/host.h",
        "} catch (const Corruption&) { read.damaged.push_back(node); }", "} catch (const Corruption&) { throw; }",
        "journal_host_test", ["table_damage"]),
    # A split node whose children cover it wins at open: the split's changes revert.
    "split-keeps-parent": ('include/journal/host_table.h',
        '\tif (!rest.empty() && covered(rest.first(split), 2 * node) && covered(rest.subspan(split), 2 * node + 1)) {',
        '\tif (!stored && !rest.empty() && covered(rest.first(split), 2 * node) && covered(rest.subspan(split), 2 * node + 1)) {',
        'journal_host_test', ['split_stale_node']),
    # A split node removed before its children are durable: a crash loses its entries.
    "split-removes-early": ('include/journal/host.h',
        '\t\tio_->sync_directory();\n\t\tif (founding) { io_->flush_device(); }\n\t\tfor (auto slot : slots) { std::vector<std::uint64_t>().swap(orphans_[slot]); }',
        '\t\tif (founding) { io_->flush_device(); }\n\t\tfor (auto slot : slots) { std::vector<std::uint64_t>().swap(orphans_[slot]); }',
        'journal_host_test', ['split_crash']),
    # Review F1: a failed split's children are never removed: they cover their node at open
    # and shadow the slot's later commits, so an acknowledged create reads none.
    "no-orphans": ("include/journal/host.h",
        "\t\tremove_orphans(slots);\n", "",
        "journal_host_test", ["split_orphan"]),
    # Review F2: open deletes a slot's shards when one file is missing: their groups read none.
    "missing-shard-stale": ('include/journal/host_table.h',
        '\tif (rest.empty() || depth(node) == max_depth) { kept.push_back(node); missing.push_back(node); return; }\n\tresolve(rest.first(split), 2 * node, kept, stale, missing);\n\tresolve(rest.subspan(split), 2 * node + 1, kept, stale, missing);\n}',
        '\tstale.insert(stale.end(), rest.begin(), rest.end());\n}',
        'journal_host_test', ['missing_shard']),
    # Review F2: a slot's first commit splits its unstored root: a power cut then leaves children
    # that do not cover it, which open reads as a missing shard, so unacknowledged creates are lost.
    "split-unstored": ("include/journal/host.h",
        "if (stored(shard)) { host_detail::partition(", "if (true) { host_detail::partition(",
        "journal_host_test", ["missing_shard"]),
    # Review F3: park skips the groups a consumer created or attached without a hold (strata's).
    "park-skips-opened": ("include/journal/host.h",
        "if (holding(group) || turns.staged(group) || turns.sealed(group) || closes_[at].contains(group)) { continue; }",
        "if (holding(group) || opened_[at].contains(group) || turns.staged(group) || turns.sealed(group) || closes_[at].contains(group)) { continue; }",
        "journal_host_test", ["park_unheld"]),
    # Review F3: a closed or parked group keeps its opened_ entry: heap per closed group.
    "close-keeps-opened": ('include/journal/host.h',
        ' opened_[loop(record.group)].erase(record.group); founding_',
        ' founding_',
        'journal_host_test', ['park_unheld']),
    # Review F3: park takes a group whose consumer has it open by its sealer (strata's index).
    "park-ignores-sealer": ("include/journal/host.h",
        "if (holding(group) || turns.staged(group) || turns.sealed(group) || closes_[at].contains(group)) { continue; }",
        "if (holding(group) || turns.staged(group) || closes_[at].contains(group)) { continue; }",
        "journal_host_test", ["park_unheld"]),
    # journal-clean-close A1: the close writes its frontier, not the record with the closed hard state.
    "close-drops-closed": ("include/journal/journal.h",
        "encode_manifest(record), mode)", "encode_manifest(frontier_), mode)",
        "journal_host_test", ["close_superseded"]),
    # A1/A2: recovery refuses a record whose closed hard state supersedes batches after its checkpoint.
    "restore-refuses-superseded": ("include/journal/journal.h",
        "if (frontier_.sequence != frontier_.base_sequence && frontier_.closed.empty()) { throw Corruption(\"checkpoint record covers an unaligned sequence\"); }",
        "if (frontier_.sequence != frontier_.base_sequence) { throw Corruption(\"checkpoint record covers an unaligned sequence\"); }",
        "journal_host_test", ["closed_recovery"]),
    # A2: recovery takes the checkpoint's hard state, dropping the record's closed one.
    "recovery-takes-checkpoint": ("include/journal/journal.h",
        "if (frontier_.sequence != frontier_.base_sequence && frontier_.closed.empty()) { throw Corruption(",
        "const bool superseded = !frontier_.closed.empty(); frontier_.closed.clear();\n\t\tif (frontier_.sequence != frontier_.base_sequence && !superseded) { throw Corruption(",
        "journal_host_test", ["closed_recovery"]),
    # A2: a second close writes the closed hard state its frontier carried, not its own.
    "close-keeps-carried": ("include/journal/journal.h",
        "if (!closed.empty()) { record.closed = closed; }", "if (record.closed.empty()) { record.closed = closed; }",
        "journal_host_test", ["closed_recovery"]),
    # A3 case 1/4: a reopen's hold leaves the staged close, so commit_closes closes a held group.
    "reopen-keeps-staged": ("include/journal/host.h",
        "\t\tcloses_[at].erase(group);  // a staged close is withdrawn: the group continues open\n", "",
        "journal_host_test", ["staged_after_reopen"]),
    # A3 case 2: park takes a group whose close is staged, with the log's record.
    "park-takes-staged": ("include/journal/host.h",
        "|| turns.sealed(group) || closes_[at].contains(group)) { continue; }", "|| turns.sealed(group)) { continue; }",
        "journal_host_test", ["staged_park"]),
    # A3 case 5: a delete leaves the staged close, so commit_closes closes a deleted group.
    "delete-keeps-staged": ("include/journal/host.h",
        "\t\tcloses_[loop(group)].erase(group);  // the delete supersedes a staged close; a failed flush keeps it\n", "",
        "journal_host_test", ["staged_delete"]),
    # journal-delete-flush-by-mode A2: the delete drops its plain-mode flush, so a late close's
    # commit, still in the drive's cache, can tear under the delete's rename.
    "delete-no-plain-flush": ("include/journal/host.h",
        "\t\tif (io_->syncs_need_device_flush()) { io_->flush_device(); }\n", "",
        "journal_host_delete_test", ["crash_plain"]),
    # A3: commit_closes forgets a record a sealer made durable in the window.
    "commit-ignores-moved-log": ("include/journal/host.h",
        " || turns.sequence(group) > record.sequence) { continue; }", ") { continue; }",
        "journal_host_test", ["staged_sealed"]),
    # Review F1: close_into_table closes each entry as it builds it, so a later throw leaves the
    # earlier ones closed in memory while the disk holds them open.
    "close-before-built": ("include/journal/host.h",
        "groups.insert(record.group); slots.insert(host_detail::slot(record.group));\n\t\t\t}\n\t\t\tfor (std::size_t i = 0; i < entries.size(); ++i) { std::swap(*entries[i], closed[i]); }  // noexcept: from here only the commit throws\n",
        "groups.insert(record.group); slots.insert(host_detail::slot(record.group));\n\t\t\t\tstd::swap(*entries.back(), closed.back());\n\t\t\t}\n",
        "journal_host_test", ["staged_stat_eio"]),
    # Review F2: a close made now leaves the group's staged close for commit_closes.
    "now-keeps-staged": ("include/journal/host.h",
        "\t\tcloses_[loop(group)].erase(group);  // a close made now supersedes a staged close\n", "",
        "journal_host_test", ["staged_then_now"]),
    # Review F2: a loss leaves the group's staged close.
    "lose-keeps-staged": ("include/journal/host.h",
        "\t\tcloses_[loop(group)].erase(group);  // a lost group's staged close is withdrawn\n", "",
        "journal_host_test", ["staged_lose"]),
    # Review F2: commit_closes closes a staged entry that is no longer open (a failed lose).
    "commit-trusts-staged": ("include/journal/host.h",
        "\t\t\t\tif (!found || found->state != GroupState::open || found->in_doubt) { continue; }\n", "",
        "journal_host_test", ["staged_lose"]),
    # A4: commit_closes commits each staged close on its own.
    "commit-closes-each": ("include/journal/host.h",
        "if (!closing.empty()) { close_into_table(closing); }",
        "for (auto& record : closing) { std::vector<TurnRecord> one{record}; close_into_table(one); }",
        "journal_sync_seam_test", ["commit_closes"]),
    # An owned manifest carrying a closed hard state recovers instead of failing closed.
    "owned-accepts-closed": ("include/journal/journal.h",
        "\t\t\tif (!frontier_.closed.empty()) { throw Corruption(\"an owned manifest carries no closed hard state\"); }\n", "",
        "journal_journal_test", ["checkpoint_corruption"]),
    # The table commit after the open record: a cut between them reopens past the damage with no
    # bound stored (rule 5).
    "open-record-before-table": ([('include/journal/turn_log.h',
        '\t\tif (known.settle) { known.settle(recovered); }\n\t\tepoch_ = recovered.epoch;',
        '\t\tepoch_ = recovered.epoch;'),
        ('include/journal/turn_log.h',
        'header(turn_log_detail::open_record, turn_, 0, 0)), {}, 0, 0); });\n\t}\n',
        'header(turn_log_detail::open_record, turn_, 0, 0)), {}, 0, 0); });\n\t\tif (known.settle) { known.settle(recovered); }\n\t}\n')], None, None,
        'journal_lost_bound_test', ['first_open']),
    # Store::found stages the empty first record at once, as create does: a cut before the
    # publication's turn reopens the group stored with no checkpoint.
    "found-stages-first": ("include/journal/journal.h",
        "\t\t\tif (!founding_) {", "\t\t\tif (true) {",
        "journal_store_found_test", ["cut"]),
    # create_group on a failed loop: a found retried after a failed publication removes the
    # artifacts its durable record names.
    "create-on-failed-loop": ("include/journal/host.h",
        "\t\tif (driver_of(group).failed()) { throw std::system_error(EIO, std::generic_category(), \"the group's loop failed: it is created once the host reopens\"); }\n", "",
        "journal_store_found_test", ["failed_loop"]),
    # park on a failed loop: a group closes into the table behind its failed batch, and is lost.
    "park-on-failed-loop": ("include/journal/host.h",
        "\t\tif (turns.failed()) { return 0; }", "",
        "journal_store_found_test", ["failed_loop"]),
    # Recovery sync (docs/mechanisms/recovery-sync.md): the killed process's last turn served
    # without its segment's ordering point (L7); a power cut then drops a served record.
    "served-turn-unordered": ("include/journal/turn_log.h",
        "\t\tif (newest_segment_) { File* files[1]{&reader(*newest_segment_)}; io_.order_files_and_directory(files); }\n", "",
        "journal_record_order_test", ["served_append", "full"]),
    # The owned recover serves the manifest a dead process renamed without its directory sync (O3).
    "served-manifest-unsealed": ("include/journal/journal.h",
        "\t\t\t// barrier never ran. Seal that selected namespace before using it.\n\t\t\tio_.sync_directory();\n",
        "\t\t\t// barrier never ran. Seal that selected namespace before using it.\n",
        "journal_record_order_test", ["served_owned", "full"]),
    # Every ordering point and directory sync of the open's namespace (T13, L7, the preallocation's
    # sync_directory): a close the kill left in the table is served, then lost. One alone survives.
    "served-names-unsealed": ([
        ("include/journal/host.h", "\t\tio_->order_files_and_directory({});\n\t\tauto names = scan();\n", "\t\tauto names = scan();\n"),
        ("include/journal/turn_log.h", "\t\tif (newest_segment_) { File* files[1]{&reader(*newest_segment_)}; io_.order_files_and_directory(files); }\n", ""),
        ("include/journal/turn_log.h", "detail::sync_file(io_, *file); io_.sync_directory(); ++stats_.segments_prepared;",
            "detail::sync_file(io_, *file); ++stats_.segments_prepared;"),
        ], None, None, "journal_record_order_test", ["served_close", "full"]),
    # The owned recover accepts a batch whose payload does not verify: a torn tail (append.md).
    "append-accepts-torn": ("include/journal/journal.h",
        "return crc32c(payload) == checksum ? offset + batch_header_size + length : 0;", "return offset + batch_header_size + length;",
        "journal_record_order_test", ["owned_tail", "full"]),
    # The owned recover reads a damaged batch with a later one after it as a torn tail (append.md, step 3).
    "damage-reads-as-tail": ("include/journal/journal.h",
        "\t\t\tif (later_header(*data_, size, seal, frontier_.offset + 1)) { throw Corruption(\"a damaged batch before a later one\"); }\n", "",
        "journal_record_order_test", ["owned_tail", "full"]),
    # A batch header's CRC not bound to its offset: a payload holding a batch's bytes reads as damage.
    "header-unbound": ("include/journal/journal.h",
        "put32(bound, seal); put64(bound, offset); bound.append", "put32(bound, seal); (void)offset; bound.append",
        "journal_record_order_test", ["owned_tail", "full"]),
    # The owned recover serves a batch a dead process never synced without its barrier (append.md, step 5).
    "recover-skips-barrier": ("include/journal/journal.h",
        "\t\t\tdetail::sync_data_file(io_, *data_);\n\t\t\t// A process restart", "\t\t\t// A process restart",
        "journal_record_order_test", ["served_owned", "full"]),
    # The owned recover truncates without reporting what it cut (D213).
    "recover-drops-report": ("include/journal/journal.h",
        "frontier_.truncated = {size - frontier_.offset, batches};", "(void)batches;",
        "journal_record_order_test", ["owned_tail", "full"]),
    # The recovery rule reverted: the owned recover stops at the manifest's frontier and truncates
    # the batches after it, as the manifest-per-append layout did (R6's fails-without).
    "recover-at-manifest": ([
        ("include/journal/journal.h", "\t\t\t\tif (!end) { break; }\n", "\t\t\t\tif (end || !end) { break; }\n"),
        ("include/journal/journal.h", "\t\t\tif (later_header(*data_, size, seal, frontier_.offset + 1)) { throw Corruption(\"a damaged batch before a later one\"); }\n", ""),
        ], None, None, "journal_record_order_test", ["owned_append", "full"]),
    # The append keeps a second barrier, the directory sync that published the manifest naming its
    # batch (A3's fails-without).
    "append-second-barrier": ("include/journal/journal.h",
        "\t\tfrontier_ = std::move(*append_target_); append_target_.reset(); unacknowledged_ = false;",
        "\t\tio_.sync_directory(); frontier_ = std::move(*append_target_); append_target_.reset(); unacknowledged_ = false;",
        "journal_record_order_test", ["owned_barrier", "full"]),
    # The fenced store keeps a failed append's bytes: a same-boot reopen replays it (D215, piece 1).
    "fence-keeps-tail": ("include/journal/journal.h",
        "\t\ttry { data_->truncate(frontier_.offset); detail::sync_data_file(io_, *data_); } catch (...) {}\n", "",
        "journal_record_order_test", ["owned_failed_barrier", "full"]),
    # The recovery does not write the last batch it keeps again: a batch it returned from pages a
    # failed barrier kept clean is lost to a power cut before any append (D217's fails-without).
    "recover-skips-rewrite": ("include/journal/journal.h",
        "\t\t\tif (frontier_.sequence != frontier_.base_sequence) {\n\t\t\t\twrite_all(", "\t\t\tif (false) {\n\t\t\t\twrite_all(",
        "journal_record_order_test", ["owned_returned_durable", "full"]),
    # Recovery cuts the torn tail it reports: a recovery killed after the cut leaves the next one
    # nothing to report (review R7; D216's fails-without).
    "cut-at-recovery": ("include/journal/journal.h",
        "\t\t\t\tfrontier_.truncated = {size - frontier_.offset, batches};\n",
        "\t\t\t\tfrontier_.truncated = {size - frontier_.offset, batches};\n\t\t\t\tdata_->truncate(frontier_.offset);\n",
        "journal_record_order_test", ["owned_killed_report", "full"]),
    # The first append writes over the tail recovery reported without cutting it: what lies past its
    # batch reads as a new tail at the next recovery (D216).
    "append-skips-cut": ("include/journal/journal.h",
        "\t\tif (cut_tail_) {\n", "\t\tif (false) {\n",
        "journal_record_order_test", ["owned_tail", "full"]),
    # The first append writes over the reported tail before its cut is durable: its bytes can
    # complete the torn batch, which then returns whole (R12; D218's fails-without).
    "cut-skips-sync": ("include/journal/journal.h",
        "try { data_->truncate(frontier_.offset); detail::sync_data_file(io_, *data_); } catch (...) { owner_->failed = true; throw; }",
        "try { data_->truncate(frontier_.offset); } catch (...) { owner_->failed = true; throw; }",
        "journal_record_order_test", ["owned_first_append", "full"]),
    # The owned recovery ends on barriers that only order in plain mode: a power cut can bring back
    # a batch a fence cut, in place of what the recovery returned (R13, D218).
    "recover-skips-flush": ("include/journal/journal.h",
        "\t\t\tio_.flush_device();\n", "",
        "journal_record_order_test", ["owned_failed_barrier", "plain"]),
    # The fence cuts the data file under a write in flight, which then lands past the cut.
    "fence-cuts-in-flight": ("include/journal/journal.h",
        "operation && operation->in_flight()) { return; }", "operation && false) { return; }",
        "journal_record_order_test", ["owned_fence_paths", "full"]),
    # journal-compat (docs/mechanisms/compatibility.md). Each format's judge removed: its newer
    # version reads as a gap, damage or a torn tail again (A1).
    "rftw-unjudged": ("include/journal/turn_log_format.h",
        "\t\tif (fixed == Sector::current) { judge_block(view, identity, segment, index); }\n", "",
        "journal_host_test", ["compat_rftw"]),
    "manifest-unjudged": ("include/journal/journal.h",
        "== checksum_at_end(bytes)) { judge(manifest_format, bytes); }", "== checksum_at_end(bytes)) {}",
        "journal_host_test", ["compat_manifest"]),
    "data-file-unjudged": ("include/journal/journal.h",
        "\t\t\t\tjudge(file_format, std::string_view(magic.data(), magic.size()));\n", "",
        "journal_host_test", ["compat_data_file"]),
    "batch-unjudged": ("include/journal/journal.h",
        "return batch_format.version(header) && batch_header_checksum", "return batch_format.version(header) == 1u && batch_header_checksum",
        "journal_host_test", ["compat_batch"]),
    "layout-unjudged": ("include/journal/host_table.h",
        "\tjudge_sealed(layout_format, bytes);\n", "",
        "journal_host_test", ["compat_layout"]),
    "table-unjudged": ("include/journal/host_table.h",
        "\tjudge_sealed(table_format, bytes);\n", "",
        "journal_host_test", ["compat_table"]),
    "framing-unjudged": ("include/journal/framing.h",
        "if (verifies) { judge_block(block, stream, index); }", "",
        "journal_host_test", ["compat_framing"]),
    # Each loop starts as it recovers: loop 0 writes its open record before loop 1's newer log refuses.
    "host-loops-not-deferred": ([("include/journal/host.h", "groups[loop], TurnLog::deferred));", "groups[loop]));"),
        ("include/journal/host.h", "\t\tfor (std::uint32_t loop = 0; loop < loops_; ++loop) { drivers_[loop]->start(groups[loop]); }\n", "")], None, None,
        "journal_host_test", ["compat_rftw_host_loops"]),
    # A2: the frontier is admitted only after the batches replay and the last one is written again.
    "admit-after-rewrite": ([("include/journal/journal.h", "\t\t\tadmit(std::as_const(frontier_));\n", ""),
        ("include/journal/journal.h", "\t\t\tdetail::sync_data_file(io_, *data_);\n\t\t\t// A process restart", "\t\t\tadmit(std::as_const(frontier_));\n\t\t\tdetail::sync_data_file(io_, *data_);\n\t\t\t// A process restart")], None, None,
        "journal_host_test", ["compat_admit"]),
    # A2: a closed group is reopened in the table before its record is admitted.
    "shared-admit-after-reopen": ([('include/journal/journal.h',
        '\t\t\t\tadmit(std::as_const(frontier_ = decode_manifest(entry->manifest)));\n',
        '\t\t\t\tif (status == GroupStatus::closed) { host_->reopen_group(group_); }\n\t\t\t\tadmit(std::as_const(frontier_ = decode_manifest(entry->manifest)));\n'),
        ('include/journal/journal.h',
        "\t\t\t\tif (status == GroupStatus::closed) { host_->reopen_group(group_); }\n\t\t\t\t// The table's record",
        "\t\t\t\t// The table's record")], None, None,
        'journal_host_test', ['compat_shared_admit']),
    # A2: a sealed header past a torn batch counts as damage whatever its version.
    "later-header-unjudged": ("include/journal/journal.h",
        "if (header_verifies(seal, at + i, header)) { judge(batch_format, header); return true; }", "if (header_verifies(seal, at + i, header)) { return true; }",
        "journal_host_test", ["compat_later_header"]),
    # A3: an unknown fragment type, a nonzero reserved byte, or a typed zero length reads as a gap.
    "fragment-type-gap": ("include/journal/turn_log_format.h",
        "type < framing::Full || type > framing::Last || header[3]", "header[3]",
        "journal_host_test", ["compat_fragment_type"]),
    "fragment-reserved-gap": ("include/journal/turn_log_format.h",
        "|| type > framing::Last || header[3]) {", "|| type > framing::Last) {",
        "journal_host_test", ["compat_fragment_reserved"]),
    "fragment-end-gap": ("include/journal/turn_log_format.h",
        "if (!framing::get16(header) || type < framing::Full", "if (type < framing::Full",
        "journal_host_test", ["compat_fragment_end"]),
    # A3: a fragment header split across sectors is judged: a power-cut tear reads as corrupt.
    "fragment-split-judged": ("include/journal/turn_log_format.h",
        "check == Sector::current && within_sector(position)", "check == Sector::current",
        "journal_host_test", ["compat_fragment_split"]),
    # A1: the host removes its leftovers before it judges every loop's log.
    "leftovers-before-judge": ([("include/journal/host.h", "\t\tremove_leftovers(names, table);\n", ""),
        ("include/journal/host.h", "\t\tadopt_table(table);\n", "\t\tremove_leftovers(names, table);\n\t\tadopt_table(table);\n")], None, None,
        "journal_host_test", ["compat_host_leftovers"]),
    # A1: the framing applies its version's shape rules before it judges the version.
    "framing-shape-first": ([("include/journal/framing.h", "if (verifies) { judge_block(block, stream, index); }", ""),
        ("include/journal/framing.h", "if (!verifies || !names_block(block, stream, index)) { header.check = Check::bad; return header; }",
         "if (!verifies) { header.check = Check::bad; return header; }\n\tjudge_block(block, stream, index);\n\tif (!names_block(block, stream, index)) { header.check = Check::bad; return header; }")], None, None,
        "journal_host_test", ["compat_framing_shape"]),
    # A3: writers at a version other than their own.
    "turn-log-writes-older": ("include/journal/turn_log_format.h",
        "std::copy_n(magic.data(), 8, fixed);", "std::copy_n(\"RFTW0001\", 8, fixed);",
        "journal_host_test", ["compat_writers"]),
    "append-under-newer": ("include/journal/journal.h",
        "\t\tif (!header_verifies(seal, offset, header)) { return 0; }\n\t\tjudge(batch_format, header);\n", "\t\tif (!header_verifies(seal, offset, header) || !batch_format.reads(*batch_format.version(header))) { return 0; }\n",
        "journal_host_test", ["compat_writers"]),
    # A1: a Host destroyed under a held group goes unchecked: its Journal's end then unholds on freed memory.
    "host-skips-outlive-check": ("include/journal/host.h",
        "~Host() { assert(holds_.empty() &&", "~Host() { assert(true &&",
        "journal_host_test", ["host_outlives"]),
}

# The control: a comment changed, nothing else, so its test passes and the mutant survives.
HARMLESS = ("include/journal/blocking.h",
    "scheduler.drive([&] { return result.finished || !turns.idle(); });",
    "scheduler.drive([&] { return result.finished || !turns.idle(); });  // a harmless note",
    "journal_driver_test", ["entry_live_token"])

# Mutants whose defect is a hang: the test waits forever at them, so a hang past the limit (in
# seconds) kills them. Every other hang proves nothing.
HANG_KILLS = {"entry-waits-without-deadline": 30}

class Unbuilt(Exception):
    pass

def build(name, flags, out=None):
    path, old, new, target, args = MUTANTS[name] if name != "harmless" else HARMLESS
    edits = path if isinstance(path, list) else [(path, old, new)]
    originals = {path: open(path).read() for path, _, _ in edits}
    texts = dict(originals)
    for path, old, new in edits:
        if texts[path].count(old) != 1:
            raise Unbuilt(f"mutant {name}: the original text occurs {texts[path].count(old)} times in {path}")
        texts[path] = texts[path].replace(old, new)
    shared = out is not None
    out = out or f".scratch/m-{name}"
    os.makedirs(".scratch", exist_ok=True)
    try:
        for path, text in texts.items():
            open(path, "w").write(text)
        with open(out + ".log", "a" if shared else "w") as log:
            for step in (["cmake", "-S", ".", "-B", out, "-DCMAKE_BUILD_TYPE=Debug", *flags],
                         ["cmake", "--build", out, "--target", target, "-j4"]):
                if subprocess.run(step, stdout=log, stderr=log).returncode:
                    raise Unbuilt(f"mutant {name}: build failed, see {out}.log")
    finally:
        for path, text in originals.items():
            open(path, "w").write(text)
    return [f"{out}/{target}", *args]

def run(name, flags, out=None):
    """Applies and runs one mutant: (verdict, output). Verdicts are the exit codes."""
    try:
        command = build(name, flags, out)
    except Unbuilt as failure:
        return 126, str(failure)
    try:
        result = subprocess.run(command, timeout=HANG_KILLS.get(name, 180), capture_output=True, text=True, errors="replace")
    except subprocess.TimeoutExpired as hang:
        if name in HANG_KILLS:
            return 0, f"TIMED OUT after {HANG_KILLS[name]} s: this mutant's defect is a hang\nKILLED"
        streams = [s if isinstance(s, str) else s.decode(errors="replace") for s in (hang.stdout, hang.stderr) if s]
        return 2, "\n".join(streams + ["TIMED OUT: the test hangs past 180 s; the harness fails, the mutant is not killed"])
    output = "\n".join(["", result.stdout, result.stderr])
    return (0, output + "\nKILLED") if result.returncode else (1, output + "\nSURVIVED")

def run_all(share, flags):
    index, count = map(int, share.split("/")) if share else (0, 1)
    worst = 0
    severity = {0: 0, 1: 1, 2: 2, 126: 3}
    for name in list(MUTANTS)[index::count]:
        code, output = run(name, flags, ".scratch/m-all")
        label = {0: "applied, KILLED", 1: "applied, SURVIVED", 2: "applied, HUNG", 126: "NOT APPLIED or BUILT"}[code]
        print(f"{name}: {label}", flush=True)
        if code:
            print(output, flush=True)
        if severity[code] > severity[worst]:
            worst = code
    print("every mutant killed" if not worst else f"not every mutant killed (exit {worst})")
    return worst

def main():
    if sys.argv[1] == "--build":
        try:
            print(" ".join(build(sys.argv[2], sys.argv[3:])))
        except Unbuilt as failure:
            print(failure)
            return 126
        return 0
    if sys.argv[1].split("=")[0] == "--all":
        return run_all(sys.argv[1].partition("=")[2], sys.argv[2:])
    code, output = run("harmless" if sys.argv[1] == "--harmless" else sys.argv[1], sys.argv[2:])
    print(output)
    return code

if __name__ == "__main__":
    sys.exit(main())
