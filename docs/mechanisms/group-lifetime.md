> Status: CURRENT (2026-12-02) how a Host hands a group to one Store at a time and takes it back,
> `Host::hold`, `Host::settle`, `TurnDriver::evict` and `TurnLog::live` in `include/journal/`, and
> how `Store::found` starts a group whose first record is its first publication.
> Consumers: consensus's Driver (a group's Worker owns its Store) and Xapiand's index pool, which
> evicts idle indexes and reopens them in the same process.
> Format: unchanged (`RFTW0001`, `RJGT0001`); everything here is in memory.

# A group's lifetime in a live Host

A shared Store (`Store(Host&, group, ...)`) holds its group from its `create`, `found` or `recover`
until it closes. Then the same Host can hand the group to a new Store, with exactly the records that were
durable, and without reopening the Host.

## The rule

1. **One holder.** `create`, `found` and `recover` take the group's hold (`Host::hold`) before
   anything else. While another Store holds it, they throw `std::system_error` with `EWOULDBLOCK`, as a held
   owner lock does, and change nothing. Busy is transient: the caller retries after the holder
   ends. After a failed `Store::close` the group is in doubt: that Store is fenced, and `create`
   and `recover` of the id in the same Host throw `std::system_error` with `EIO` until the Host
   reopens.
2. **A hold ends at close or at the Journal's end.** `Store::close` (a checkpoint covering every
   batch, or a closed hard state superseding them, durable; [clean-close](clean-close.md)) closes
   the group into the host's table, or stages its record there, and ends the hold at once. A Store that
   cannot close, fenced or with batches no checkpoint covers, ends its hold when its Journal ends:
   when the Store and every operation that holds the Journal are gone. Escaped readers do not
   extend it; they read immutable artifacts.
3. **Records settle first.** While records a Store staged are still pending or in flight in the
   group's turn driver, the group is busy too, even after its hold ended (a `create` whose first
   record is staged leaves such a record with no operation behind it). Once the turn completes,
   those records are durable and the next Store recovers them; a failed turn fails the driver,
   and the group recovers when the Host reopens.
5. **A failed loop changes no group until the Host reopens.** A turn whose write or barrier fails
   fails its loop's driver, and its records may be durable past what the loop acknowledged
   (`sequence()`), so the loop's view of each group may be behind the disk: `status` may read
   `none` for a group whose first record is on disk. On that loop `create` and `found` throw
   `std::system_error` with `EIO` before removing anything, `Host::close_group` and
   `Host::delete_group` (as [host-delete](host-delete.md) states) throw the same and write
   nothing, and `Host::park` parks nothing. A reopened Host reads which records the disk kept.
   `store_found_test failed_loop` fails a publication's barrier after its bytes are durable and
   checks each refusal, then that both reopens find every group whole.
4. **What a recover reads.** A group the Host's open recovered and no Store has held since reads
   the records the open kept (`TurnDriver::records`). A group closed into the table restarts from
   the table's checkpoint record. A group an earlier Store of this Host held and released reads
   its live records back from the log by position (`TurnLog::live`): its latest checkpoint record
   and every record after it, as a reopened Host would recover them.

## Founding: a group whose first record is its first publication

`Store::create` stages the group's first record at once: an empty checkpoint record naming its
identity, written by the loop's next turn. A consumer that builds a new group from a capture
(consensus's re-found) writes the capture's artifacts first and publishes them as the group's
checkpoint; with `create`, a cut between the two turns reopens the group `stored` with only the
empty record, which recovers as a fresh group at sequence 0. `Store::found(identity, sequence)`
removes that window:

1. **The same entry and hold, no record.** `found` takes the hold and a new incarnation's table
   entry (`create_group`, which removes an earlier incarnation's artifacts first) exactly as
   `create` does, and stages nothing. The frontier stands at `sequence`, with no checkpoint.
2. **The first publication is the first record.** The caller reserves a replacement, writes the
   application and bundle artifacts, and publishes at `sequence` (`publish` or
   `begin_publication`, `expected_sequence == sequence`). The checkpoint record is staged as
   `create`'s first record is: after the retired floor (`TurnDriver::retired`), covering nothing
   (`covers` is the floor; [turn-seal](turn-seal.md) admits a new group's first record as a
   checkpoint at any sequence). Its manifest is version 2, its `sequence` and `base_sequence` both
   the founding sequence, so the group's first batch after it is `sequence + 1`.
3. **One commit point.** That record's turn barrier is the only step that makes the group exist.
   Before it the table holds an open entry with no record and no manifest, which a reopen reports
   as `GroupStatus::none`; its artifacts are orphans, under serials the entry reserved durably
   before naming them, and the id's next `create` or `found` (or `delete_group`) removes them.
   After it the group recovers whole. When the open finds damage anywhere in the log, it loses
   every open entry it holds no record of, so a founding whose entry is durable reopens `lost`
   on a damaged medium (a flipped byte), its artifacts removed and its id refused, as a created
   group whose first turn was lost does; a power cut alone never leaves it so (item 4).
4. **The device flushed, in every flush mode.** A plain sync on macOS only pushes bytes and names
   into the drive's cache ([sync-mode](sync-mode.md)), so a power cut keeps any of them, in any
   order. The found settles its own steps with `IO::flush_device`, whatever the mode:
   - Each table commit of a slot that holds a founding (the entry's, a serial block's, a
     neighbor's in the same slot) flushes after its shard files' sync, before their renames, and
     again after the directory sync (`Host::commit`): a cut keeps the shard old or new, never torn
     (a torn shard loses every group of its slot), and the entry is durable before any artifact
     it reserves is named.
   - The turn carrying the publication flushes before its write and after its barrier
     (`TurnDriver::stage(..., flush)`): the artifacts, their names and every earlier turn are
     durable before the record can be, and the record is durable before the publication
     returns: the flush after the barrier is there for the return, since the next turn's
     barrier already orders the record ahead of any later turn. So a cut leaves the record
     whole or as the log's torn tail, which is no damage; nothing later in the log can make it
     damage.
   The flags clear when the publication settles (`Host::founded`) or the founding is released. A
   found costs four device flushes over `create` plus checkpoint (two per founding table commit,
   two around the publication's turn); the cost is under "Cost".
5. **Refusals.** `found` of an id that is stored, closed or lost throws `std::logic_error` ("the
   group exists, is closed, or is lost") and changes nothing; of an id a live Store holds, or
   whose records are unsettled, `std::system_error` with `EWOULDBLOCK`; on an owned Store,
   `std::logic_error` ("only a shared group is founded"); on a failed loop, `EIO` (the rule's
   item 5). Before the publication is staged, an append and a close throw `std::logic_error` ("a
   founded group's first record is its first publication"), and a publication at another sequence
   `std::invalid_argument`: none stages a record or fences the Store, which can still publish.
6. **A founding released before its publication is absent at once.** `Host::status` reads an open
   entry as `stored` when its group has a record (recovered, in the log, or staged) or a table
   manifest, or while it is created or recovered and its hold has not ended. A released founding
   has none of these, so it reads `none` in the same Host, as it would after a reopen, before
   `settle` takes it, and `recover` refuses it.

`store_found_test cut` cuts the power at every mutation of the found path, from three layouts (an
id never used; a deleted earlier incarnation, whose records the log retired; a released founding,
whose artifact is orphaned), and ends each cut 18 ways (16 crash seeds, the crash that keeps
nothing unsynced, the one that keeps everything written). `store_found_test trace` names the
operations:

A cut at `k` lets the first `k` operations happen and fails the next.

| Cut (fresh layout) | Step | The operation the cut fails | Reopen |
|---|---|---|---|
| 0-7 | the first artifact's serial block: the table commit of the new entry | remove, create, write, sync, flush_device, replace, sync_directory, flush_device | absent |
| 8-14 | the application artifact | create, write, sync, write, write, sync, sync_directory | absent; orphaned artifact |
| 15-16 | a neighbor's batch turn | write, sync | absent |
| 17-23 | the bundle artifact | create, write, sync, write, write, sync, sync_directory | absent; orphaned artifacts |
| 24-25 | the publication's turn: the flush before it, its write | flush_device, write | absent |
| 26 | the turn's barrier, the commit point | sync | absent, or whole when the crash keeps the write |
| 27 | the flush after the barrier | flush_device | absent, or whole when the crash keeps the write |
| 28 | none: the uncut run | | whole |

The deleted layout has the same 28 operations; the released founding adds the removal of its
artifact and a directory sync at `found` (cuts 0-1). Of 1,602 outcomes, 1,457 reopen absent and
145 whole; every absent one founds again whole, leaving only its own two artifacts. The mutant
`found-stages-first` (`test/mutants.py`: `found` stages the empty record as `create` does) reopens
`stored` without the checkpoint from the first turn after `found` on, and fails the case.

`store_found_test power` and `power_one` run the re-found's journal half (strata's
`group_refound` crash): an old group closed at its checkpoint and the device flushed, then its
`delete_group` and the found, with and without a neighbor's batch between the artifacts and after
the found, the old id distinct from the founded one or equal to it. `power` puts the journal on a
device of its own, which nothing else flushes (strata's two devices); `power_one` shares the
device with strata's index, so the run is strata's whole re-found: the marker written and the
device flushed, the delete and the found, then the device flushed and the marker removed. Each
cuts every mutation in each flush mode and ends each cut 18 ways. The table lists distinct ids;
equal ids give the same mutations and whole counts, and absent counts lower by the torn ones,
which there are the founded id's own (663, 706, 762 and 807 in plain mode):

| Devices | Mode | Neighbor | Mutations | Outcomes | Absent | Whole | Torn by the delete |
|---|---|---|---|---|---|---|---|
| two | full | no | 43 | 792 | 710 | 82 | 0 |
| two | full | yes | 45 | 828 | 749 | 79 | 0 |
| two | plain | no | 43 | 792 | 720 | 72 | 57 |
| two | plain | yes | 45 | 828 | 763 | 65 | 57 |
| one | full | no | 52 | 954 | 817 | 137 | 0 |
| one | full | yes | 54 | 990 | 857 | 133 | 0 |
| one | plain | no | 52 | 954 | 824 | 130 | 62 |
| one | plain | yes | 54 | 990 | 869 | 121 | 62 |

In plain mode without the flushes (the parent commit), 412 checks of the founded group failed
between cuts 5 and 39 of 39: the founded id reopened
`lost` (its new shard renamed over torn bytes), a re-found hit its own orphaned artifact names
(`create: File exists`, their entry's rename lost while their names survived), a recover found a
publication record without its artifacts, and the uncut run reopened absent (nothing flushed
after it returned). With them every outcome is absent or whole by value, and the uncut run is
whole. On one device the marker's flush and the final one do not stand in for the found's: they
settle what precedes the delete and what the found left, not the order of the found's own steps.

The last column is the delete's own plain-mode outcome, not the found's: a cut between
`delete_group`'s table commit and the found's first device flush may keep that shard's rename
over torn bytes, which loses every group of its slot (the old id reads `lost`, its entry
incarnation 0). The cases admit it only before the found's first flush, which settles it, and
only in plain mode. With equal ids the torn id is the one the found takes, so the re-found leaves
the host without it under strata's marker: `store_found_test delete_tear` runs the equal ids in
plain mode without admitting the tear and fails at cuts 5-19 of 43 (two devices) and 11-25 of
52 (one device), 119 checks. ctest expects it to fail until `Host::delete_group`'s commit orders
its shard (journal-delete-power-atomic).

## Release: what the Host keeps for a released group

A hold's end queues the group for its loop (`Host::unhold`, any thread, under the holds' mutex).
`Host::settle(loop)`, run on the loop by every `hold()` and callable by the loop's owner, takes
each queued group whose records settled and evicts it (`TurnDriver::evict`, `TurnLog::evict`):

- the turn log drops the group's sequence entry and its index map, and keeps one compact entry:
  its first live sequence and each live record's position (segment, epoch, offset, kind);
- the driver drops any records the Host's open still kept for it, and its refusal of the group:
  refused records never reached the log, and no waiter of the old holder remains, so the next
  holder appends from the last durable record;
- the Host drops the group from its per-loop set of created or recovered groups.

The records stay live for retention: the per-segment live counts do not change, and
`forward_slice` copies an evicted group's records out of the oldest segment like any other group's,
updating its evicted positions. `TurnLog::sequence` answers for an evicted group from its entry, so
`holds()` and `status()` still see it as stored. An evicted group stages nothing; `live()` restores it.

`Host::park(loop)` takes the next step for a group no consumer has open (no hold, no sealer)
whose only live record is a checkpoint: it closes the group into the table, as `Store::close`
would, so the log and memory forget it ([idle-groups](../design/idle-groups.md) D2). A released group with batches after its
checkpoint stays in the log until a holder checkpoints it. It runs on the loop's thread, costs one
table commit, and is safe mid-turn: the turn's groups are skipped (D10 there).

A released group's table entry stays in memory while it is open: `next_artifact` and the serial
range its views scan read it there.

## Closing: what the Host keeps for a closed group

Nothing. `close_group` commits the entry closed, with its checkpoint record, then drops it from
memory; `Host::entry` and `status` read a closed entry back from its slot's shard file, and
`reopen_group` loads it again. `commit` writes a slot's shard as the entries in memory plus the
closed ones only the file holds, so an entry out of memory is never dropped from disk. A commit
that fails restores the entry it changed in memory, a closed one too: the file may already hold
the reopened entry open, and only memory wins over the file, so the next commit of the slot
writes it closed again. A slot whose commit succeeds keeps no closed entry in memory. A failed close is the other way
round: its shard may already say closed while memory restores the entry open, so the entry stays
open, in doubt, and no Store holds the group until the Host reopens and reads the disk
([host-layout](../design/host-layout.md#the-group-table)). The open
loads every shard (the logs' recovery needs each closed group's base) and then drops the closed
entries. Open and lost entries stay in memory.

The turn driver's retired floor goes with it. A closed group's stale writer must not reuse a
sequence its incarnation could have handed out, and a stale `durable()` wait at or below it fails
with `group_closed`. `TurnDriver::forget` used to keep that floor per group forever. A Host's
drivers now ask the table (`TurnDriver::retire_with`, `Host::retired_floor`): a group closed at
sequence `s` retires through `s + 1`, the open record a writer may still hold, and its reopened
incarnation keeps that floor until its own close. `forget` keeps an entry only for a floor past
`s + 1` (a waiter on a later sequence, or refused records), so an ordinary close leaves none. A
bare `TurnDriver` with no host keeps every floor, as before.

## Why the old guard existed

Before this, a group whose records the log had handed to a Store could not be recovered again
until the Host reopened (`recover_shared`'s Corruption guard). The log's in-memory index still
knew where every live record was, but nothing could read them back, and nothing stopped a second
Store while the first was live. The hold answers the second; `TurnLog::live` answers the first.

## Cost

`journal_test reopen_heap` releases 10,000 groups, each with its first checkpoint record and one
batch, and reports the host's heap per group before and after `settle()`; `reopen_churn` runs
10,000 close-and-recover cycles over 1,000 groups and reports the host's heap after the first pass
and after the last; `reopen_distinct` closes 10,000 distinct groups once each and reports the
host's heap after 1,000, 5,000 and 10,000. All three read a heap counter that leaves out the memory
disk's own allocations. Under TSan, whose runtime defines `operator new`, nothing is counted and the
three say they skip their heap checks.

`journal_found_bench DIR full|plain N` times one `Store::found` on `PosixIO`, from `found` to its
publication's return (two 4 KiB artifacts, a neighbor's batch before each found). On this macOS
host (APFS, where `IO::flush_device` is `F_FULLFSYNC`), two strict runs of 50 founds per mode,
before the found's flushes (journal:76f7c2e, job 261206-220831-2eae16) and after
(journal:69207c1, 261206-220827-30a428):

| Mode | Before: median, p90 | After: median, p90 |
|---|---|---|
| plain | 1.10 ms, 1.43 ms (1.20, 1.49) | 83.8 ms, 86.5 ms (84.7, 88.9) |
| full | 146 ms, 168 ms (186, 207) | 166 ms, 188 ms (167, 250) |

In plain mode a found costs about 83 ms more, about 75 times as long, all of it the four device
flushes (about 21 ms each here). In full mode the difference is within the run-to-run spread:
its syncs already reach the media. Founding is rare (a re-found from a capture), so the found
pays this once per group and no other path pays it. The numbers do not cover Linux, where each
flush is a `syncfs` of the whole filesystem, which writes every other writer's dirty data too
([sync-mode](sync-mode.md)); that cost is not measured here.
