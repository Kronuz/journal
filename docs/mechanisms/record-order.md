> Status: CURRENT (2026-12-07) the order between every record the journal commits and the files
> it names, in both flush modes: `Host` (`include/journal/host.h`, `host_table.h`), the turn log
> and its driver (`turn_log.h`, `turn_driver.h`), and the owned and shared `Journal`
> (`journal.h`, `mutation.h`, `artifact.h`, `reclamation.h`).
> Consumers: strata and Xapiand open `plain`; Detent and consensus's tests open `full`.
> Format: none changes.

# Record order

A record is durable state that names other state: a table shard names its own bytes and, in a
closed entry, the checkpoint's artifacts; a checkpoint record names its artifacts; a manifest
names its generation file, its batches' bytes and its artifacts; the layout names its log
generation. In plain mode on macOS a sync only pushes bytes and names into the drive's cache
([sync-mode](sync-mode.md)): a power cut keeps any of them and drops any other, unless an
ordering point (`IO::order_files_and_directory`, `F_BARRIERFSYNC`) or a device flush stands
between them. In full mode each sync reaches the medium before the next call, so only state the
process never synced, which a process kill leaves in the cache, can be reordered.

Three orders keep every record's files whole under it, and a fourth step makes an acknowledged
one durable:

1. **Files before the record.** An ordering point between the syncs of the files a record names
   and the record's write or rename.
2. **The record before the removal of what it supersedes.** An ordering point between a record's
   barrier and the removal of files an earlier record named (old artifacts, old segments, an old
   generation's logs, a split shard's node).
3. **What an open read before what it changes.** After a process kill the open reads names and
   bytes the dead process never made durable; it acts on them (removes what they supersede, or
   writes a record naming them) only after an ordering point that covers them: an ordering point
   orders only what was synced and the files it is given (`IO::order_files_and_directory`).
   The same ordering points make what the open read durable before a recovered group serves it
   ([recovery-sync](recovery-sync.md)).
4. **A directory sync before an acknowledgement.** An ordering point promises order, not
   durability; an operation that returns durable (a close, a park, a layout) ends with
   `sync_directory()`, which makes everything ordered before it durable.

## The records

One row per record the journal commits, at journal:518a209. "Today" is the ordering point that
precedes the record and the one that follows it before a dependent removal. "Unsafe" names the
mode and the cut that leaves the record naming a missing or torn file.

### The host's table and layout

| # | Record | Names | Today | Unsafe |
|---|---|---|---|---|
| T1 | Layout, a new host (`Host::open`, host.h:685) | its bytes | `replace_file`: `sync_files` (host_table.h:176), rename, `sync_directory` (host.h:686) | plain: the rename kept over unpushed bytes, a torn layout: the host does not open |
| T2 | Layout, a re-partition (`repartition`, host.h:857) | its bytes, the new generation's logs | the same, then the old logs removed and `sync_directory` (host.h:867) | plain: the old logs' removal kept without the new layout, or the layout over its torn bytes or the new logs' unpushed turns: every group is lost |
| T3 | A close's shard (`close_group` now, `close_into_table`, host.h:485) | its bytes; the closed entry's manifest names the checkpoint's artifacts and supersedes the log's records | `commit(groups)`, `Order::none`: `sync_files`, renames, `sync_directory` (host.h:575, 584) | plain: a rename over torn bytes, every group of the slot `lost` (strata's close-cut, 10 of 64) |
| T4 | Staged closes (`commit_closes`, host.h:330) | as T3, for each staged group | as T3 | plain: as T3 |
| T5 | Parked groups (`park`, host.h:383) | as T3, for each idle group | as T3 | plain: as T3 |
| T6 | A create or reopen (`commit_transitions`, host.h:400, before the turn with the group's first record) | its bytes; the entry's incarnation names the group's artifacts | as T3 | plain: as T3 |
| T7 | A serial block (`next_artifact`, host.h:405, `update`) | its bytes; `high` covers the serials its artifacts take | as T3 | plain: as T3 |
| T8 | A stored bound (`mark_bounds`, host.h:783) | its bytes | as T3 | plain: as T3 |
| T9 | Lost ids marked (`mark_lost` first commit, host.h:796; `lose`) | its bytes; the artifacts that follow are removed after it | as T3 | plain: as T3 |
| T10 | Lost ids' artifacts gone (`mark_lost` second commit, host.h:806, lost ids only) | its bytes; `mark = high` | as T3 | plain: as T3 |
| T11 | A delete's two commits, and an open's commit finishing one (host.h:369, 375, 806) | its bytes; the `deleted` entry supersedes the group's records and artifacts | a device flush first, then `Order::ordered` (journal-delete-power-atomic D2) | safe |
| T12 | A found's commits (`founding_`, host.h:577, 585) | its bytes | a device flush before the renames and after the directory sync | safe |
| T13 | Any open, after a process kill (`Host::open`, host.h:677: stale split nodes, other generations' logs, `mark_lost`'s finishing removals) | what the dead process renamed and never synced | none: the open removes before anything orders what it read | both modes: N1, a kill right after a delete's rename, then a cut in the open that finishes it keeps the artifact removals and drops the rename: a closed group whose checkpoint names missing files (probes 261207-091123-949acf plain, 261207-091126-cca8f6 full) |

### The turn log

| # | Record | Names | Today | Unsafe |
|---|---|---|---|---|
| L1 | A batch (`start_append`, journal.h:397), and every turn after the previous one | itself, and the turns before it | the turn's barrier, `sync_data`: in full mode and on Linux durable; in macOS plain mode `fsync`, which orders nothing | plain: a later turn's sector kept, an earlier turn's dropped: recovery reads the gap as damage and loses every group the damaged block names, though its records were durable before the cut (strata's running cut; [below](#l1-a-turn-and-the-next-in-plain-mode)) |
| L2 | A create's first record, a checkpoint naming no artifact (`create_shared`, journal.h:609) | the table's create (T6) | T6's commit before the turn | safe once T6 is |
| L3 | A checkpoint publication (`start_checkpoint`, journal.h:470; staged by `enqueue_turn`) | its artifacts | the artifacts' `Sync` and `DirectorySync` (artifact.h:197, 201), then the turn's barrier; no ordering point between | plain: the record kept, an artifact's bytes or name dropped: a checkpoint naming a missing or torn artifact (strata's 748) |
| L4 | A closed group's record staged again by a recover (`recover_shared`, journal.h:645) | the artifacts T3's entry named | T3's commit | safe once T3 is |
| L5 | A segment released, recycled or removed (`TurnLog::reclaim`, turn_log.h:393) | removes the records a later checkpoint or a table forget superseded | an ordering point between two releases (turn_log.h:398), none before the first | plain: the first release kept, the superseding checkpoint's turn dropped: the group recovers batches with no checkpoint, or nothing |
| L6 | A shared group's artifacts reclaimed (`start_reclaim`, journal.h:541; `ReclaimMutation`) | removes the artifacts the previous checkpoint record named | none: the removals follow the new checkpoint's turn barrier | plain: the removals kept, the new checkpoint dropped: the old checkpoint names removed artifacts (strata's missing `artifact-…0003`) |
| L7 | The turn log's open record (`TurnLog` constructor, turn_log.h:69), after a process kill | the last turn it keeps, which a killed process may have written and never synced: recovery keeps it because it reads back whole | none: the open record is synced in a fresh segment; nothing orders the old one | both modes: the open record kept, the turn dropped: recovery counts the named turn missing as damage and loses every group its block names (the durability review's R1; a kill inside a checkpoint's turn, then a cut in the open) |
| L8 | A caller's checkpoint record, sealed (`TurnDriver::seal`) or staged with `stage`'s default order | the caller's files: strata's index checkpoint names its head at X, an edit synced with `sync_data` | none: `TurnOrder::none` | plain: the record kept, the file dropped or torn (the review's R2); strata then refuses the index and the batches the checkpoint superseded are gone |

### The owned journal (no host)

| # | Record | Names | Today | Unsafe |
|---|---|---|---|---|
| O1 | A manifest, by create (journal.h:228) or checkpoint (`CheckpointMutation`) | its bytes; the generation file and its start, the artifacts; the create's, the lock | `PublicationSteps`: `Sync` of the pending manifest, `Replace`, `DirectorySync` (mutation.h:56-66); the data, generation and artifact syncs before it. The create reserves `manifest` empty and syncs the directory before it publishes | plain: the rename kept over the manifest's torn bytes, or over a batch's or the generation's unpushed bytes: the journal does not recover. Both modes: a create cut after its reservation keeps an empty `manifest`, or one without the lock: the directory neither recovers nor takes a create (the review's R5) |
| O2 | Superseded files reclaimed (`start_reclaim`, `ReclaimMutation`) | removes the old generation and artifacts | none: the removals follow the manifest's `DirectorySync` | plain: the removals kept, the new manifest's rename dropped: the old manifest names removed files |
| O3 | The open's seal of what it read (`recover`) | what a dead process renamed, and the batch it wrote and never synced | the last batch kept written again in place, the data file's `SyncData`, then `sync_directory`; no truncate ([append](append.md), steps 5 and 6) | safe once O2 is: nothing removes before O2's ordering point |
| O4 | A batch (`AppendMutation`) | itself and the batches before it | its writes, then one `SyncData`: durable in full mode and on Linux; in macOS plain mode `F_BARRIERFSYNC`, ordered ahead of the next append's write. A session's first append first cuts the tail recovery reported. Recovery accepts it only whole ([append](append.md)) | safe |

## The fixes

| Rows | Order | Fix |
|---|---|---|
| T3-T10 | 1, 2, 4 | Every table commit is ordered: its `.pending` files' sync is an ordering point, and so is the directory after the renames where a sync may stay in the drive's cache (`IO::syncs_need_device_flush()`); then the directory is synced, so a returned close, `commit_closes` or park is durable. Elsewhere that sync persists the renames before any later write, which is the order the point would give. `Host::Order` goes; a found's commits still flush the device around the renames. |
| T1, T2 | 1, 2, 4 | The layout's `replace_file` orders its file and every earlier push ahead of its rename, orders the directory after it (where a sync may stay in the drive's cache), ahead of the old logs' removal, and syncs it. |
| T13 | 3 | `Host::open` begins with an ordering point, before its first removal. |
| L3, L8 | 1 | A checkpoint record's turn is ordered, staged or sealed, whatever order it was staged with (`turn_order`): the turn driver makes an ordering point before writing it, so a caller's files synced before the record precede it on the turn log's device. |
| L1 | 1 | In macOS plain mode a turn's barrier, `File::sync_data`, is `F_BARRIERFSYNC` (completion's `sync_call`, faultlab's `call_for`; D198): still one call per turn, now ordering the turn ahead of every later write. Full mode and Linux are unchanged: their barrier is durable. |
| L5 | 1, 2 | `TurnLog::reclaim` makes an ordering point before every release, the first included, and one after the last in place of its directory sync, so a recycled segment's rename precedes the next write into it. The calls are the same in full mode and on Linux, where the ordering point is the directory sync. |
| L6, O2 | 2 | `ReclaimMutation` makes an ordering point (`OrderFiles`) before its first removal. |
| L7 | 3 | Before it writes its open record, the turn log orders the segment holding the newest epoch's last item it read: one turn is in flight at a time, so that segment holds the only bytes the dead process may not have synced. |
| O1 | 1 | `PublicationSteps` orders the pending manifest (`OrderFiles`) in place of its `Sync`, so its bytes and every earlier push precede the rename. The create reserves nothing: the first manifest's rename is its commit point, after the data file and the lock are ordered. A directory without `manifest` holds no journal, and a create there takes an interrupted create's lock and data file over; one with it is never created over, damaged or not. |

In full mode each ordering point is `F_FULLFSYNC` with a directory `fsync`, so the fixes add a
directory `fsync` where they replace a sync and one device flush where they add a point; on Linux
an `fsync` of the files and the directory. A table commit in full mode makes two device flushes,
as before the fixes: the files' ordering point and the directory sync. The contract does not
promise that an ordering point is durable, so the commit keeps the sync; where a sync reaches the
medium (`IO::syncs_need_device_flush()` false), the sync alone orders the renames ahead of every
later write, and an ordering point before it would be a second `F_FULLFSYNC` whose cost varies
from 0 to a whole device flush ([host-delete](host-delete.md), "Cost").

## L1: a turn and the next, in plain mode

strata's running cut (`review-running-cut` of strata-close-flush-both-devices's review, finding
F2: a write, an ordinary checkpoint racing a second write at k 0, a trailing write, then a power
cut with each drive's cache kept by the coin, plain mode, two disks) reopens with "the turn log
lost this group" in seeds 3, 4 and 5 of 8. Dumped at the cut (job 261208-112537-3eec46; seed 3
below; seeds 4 and 5 lose it the same way, a few bytes apart), one segment of 1,024-byte blocks, two sectors
and 1,008 data bytes each:

| Step | What the turn log holds | After a power cut |
|---|---|---|
| strata's journal flush before its commit (`Host::flush_device`) | turns 1-14: group 5's records 1-15, checkpoint 12 | on the medium |
| turn 15, the racing write | record 16, data positions 1883-1979, in sector 3 (block 1) | in the drive's cache |
| the checkpoint record's ordering point (L8), then turn 16 | checkpoint 17, positions 1979-2259: the end of sector 3, then sector 4, which opens block 2 with a header whose manifest names block 1's group 5 through 17 | in the cache, after turn 15 |
| turns 17 and 18, the trailing write | records 18 and 19, in sector 4, which each turn writes again | in the cache, in no order with turn 16 |

The cut keeps sector 4 as turn 18 wrote it and sector 3 as turn 15 wrote it. Recovery reads turns
1-15 whole, turn 16 without its record (sector 3 ends at 1979) but with its end-of-turn record,
and turns 17 and 18 whole. An incomplete turn before a complete one is damage
([turn-log-damage](turn-log-damage.md), rule 6: a write starts only after every earlier write's
barrier returned, so a later turn proves the earlier write durable). Block 1's manifest names group
5 through 17, so the damage bounds group 5 at 17 with no checkpoint after it, and
`recover_shared` loses the group, although records 1-15 were on the medium before the cut.

The cut lands after turn 18's barrier, with turns 16, 17 and 18 in the drive's cache and no
ordering point between them: a turn's barrier is `File::sync_data`, which is `F_FULLFSYNC` in full
mode, a durable `fdatasync` on Linux, and on macOS plain a bare `fsync`, which pushes the turn into
the cache and orders it ahead of nothing. Recovery's damage rules assume each turn's barrier orders
it ahead of the next turn's write; macOS plain mode breaks that whenever two turns follow the last
ordering point. The probe finds it at k 0, where the racing write lands between strata's flush and
the checkpoint record; any two turns after an ordering point can do the same.

The ordering point that closes it: between each turn's barrier and the next turn's write, in
plain mode, so the drive persists the turns in order and a cut keeps a prefix of them, the
first one it drops torn at most. Full mode and Linux need none: their barrier is durable. The
barrier itself is that point (D198): in macOS plain mode `sync_data` issues `F_BARRIERFSYNC` in
place of `fsync`, still one call per turn, which recovery's rule 6 and the manifest rule assume.

### The class: what a plain cut may keep out of order after a flush

`journal_turn_log_power_flushed` reproduces the loss without strata: T9's workload in plain mode,
the device flushed before turn 30 of 60, then a power cut after each later mutation, each group
required to keep what it held at the flush with no damage reported. Each row is one job over 8
seeds and the four geometries, at journal:ac9d2ce or a scratch commit that adds the orderings
named (mode-blind, never landed):

| Ordering points added | Cuts | Lost a group or reported damage | Job |
|---|---|---|---|
| none (the head) | 2,951 | 1,693 | 261208-113114-a833dc |
| one after each turn's barrier | 3,911 | 14, all at 512-byte blocks | 261208-113117-dc8a90 |
| that, and one after a reclaim's renames | 4,076 | 0 | 261208-114154-ad0399 |

The 14 are the class's second member (dumped in 261208-113943-cefc2f, seeds 3, 6 and 7):
`TurnLog::reclaim` recycles the oldest segment by renaming it to the next segment's name, then
syncs the directory, which in plain mode orders nothing; a later turn writes into the renamed
file. A cut keeps the write and drops the rename, so the file holds the new segment's sectors under
the old segment's name, each sector reads as damage (it verifies under neither segment), no
manifest names its groups, and every group is lost. So two plain-mode writes need an ordering
point ahead of them:

1. A turn's write, after the previous turn's barrier (L1): the barrier orders it (D198, in
   completion and faultlab).
2. The first write into a recycled segment, after the reclaim's rename (L5): the reclaim ends
   with an ordering point in place of its directory sync, one per reclaim.

A fresh segment's creation (`preallocate`) needs no ordering point: a cut that drops the create
drops every write into the file with it, so recovery reads the log as ending at the segment before,
while a dropped rename leaves the writes under an older segment's name, where they read as damage.

`journal_turn_log_power_reclaim` runs the flushed sweep with each turn's barrier ordered by the
test's IO, so it isolates the second member at any completion and faultlab pin: it fails when
the reclaim ends with a directory sync and passes with its ordering point.

## The delete's ordering points, in order

`Host::delete_group` (host.h) makes these calls, in this order; faultfs counts an ordering point
as a `sync_directory` operation, and each file it orders as a `sync`.

1. `flush_device()`: the slot's earlier commits durable.
2. The deleted entry's commit (`update`): `order_files_and_directory` over the `.pending` shard
   files (ordering point 1, one faultfs `sync` per file), the renames,
   `order_files_and_directory({})` (ordering point 2), `sync_directory()`.
3. Only when the entry names serials past its mark (`mark != high`): the artifacts' removals,
   `sync_directory()` if one was removed, then the marks' commit (`update`), as step 2.

A commit whose slot holds a stale split node or an orphan adds a `sync_directory()` before its
`.pending` files (`remove_orphans`) and removes the split node after its last sync.

## Tests

`test/record_order_test.cc`, one CTest entry per case and mode (`journal_record_order_<case>_<mode>`).
Each case runs an operation on a disk whose device was flushed, cuts the power after each of its
mutations under twelve crash draws (eight sector-tearing seeds; nothing unflushed kept;
everything written kept; every name kept with unordered bytes old; durable names with every byte
fresh), reopens, and checks by value that every group recovers a state it held and reads every
file its records name. The operation counts its steps that returned before the cut: in full mode
each group holds what the last of them acknowledged or the step in flight's state, so a lost
acknowledged record fails (a closed group stays closed, a created one with an acknowledged batch
holds it); in plain mode a power loss keeps a prefix ([sync-mode](sync-mode.md), "What
survives"), so any state up to the step in flight's passes.

What a new group (`layout_new`, `transition`) may recover, per mode:

| Mode | Before its batch returned | After its batch returned |
|---|---|---|
| full | absent, created and empty, or with its batch | with its batch |
| plain | absent, created and empty, or with its batch | the same: a macOS power cut promises no acknowledged batch |

| Case | Rows | The operation |
|---|---|---|
| `layout_new` | T1 | a new host, then a group's first batch |
| `layout_repartition` | T2 | an open with two loops over a one-loop host |
| `close` | T3 | a's close |
| `commit_closes` | T4 | a's staged close, committed |
| `park` | T5 | a released, then parked |
| `transition` | T6 | a new group's first batch; closed c reopened with a batch |
| `block` | T7, L3 | the first checkpoint of a group with no serial block |
| `bounds` | T8 | the first open after damage bounds a group |
| `lose` | T9, T10 | the bounded group's reader loses it, with its artifacts |
| `open_killed` | T13 | a delete killed after each mutation, then the open that finishes it |
| `killed_checkpoint` | L7 | b's checkpoint killed after each mutation, then the open that recovers b |
| `killed_reclaim` | L7 | the same, the open also reclaiming b's old artifacts |
| `checkpoint` | L3 | a checkpoint of a group with a block |
| `sealed` | L8 | a sealer's checkpoint record naming a file written and synced in another directory |
| `staged` | L8 | the same record staged with `stage`'s default order |
| `segment` | L5 | a checkpoint whose turn releases the oldest segment |
| `reclaim` | L6 | a checkpoint, then the reclaim of the old artifacts |
| `owned_create` | O1 | an owned journal's create and first append; with no manifest left, a create succeeds |
| `owned_append` | O4 | an owned journal's appends: an empty batch, one spanning sectors, a small one; then an append after the recovery |
| `owned_barrier` | O4 | one sync per append, by faultfs's counters, through the Store, the Journal and the mutation; two (the cut's and its own) and one truncate for the first append after a reported tail, through each path (D218) |
| `owned_tail` | O4 | the tail rule's images: torn, damaged, and a payload holding a batch's bytes ([append](append.md)) |
| `owned_killed_report` | O3, O4 | the torn tail reported until the first append cuts it: a reader-only open rewrites its last batch in place and cuts nothing; a recovery killed or cut by power, and the first append killed or cut by power at each mutation |
| `owned_first_append` | O3, O4 | the first append after a reported torn tail (or none), its payload extending the torn batch or not, killed or cut by power at each mutation: the recovery's batches always, the torn batch never whole, the bytes past them sector by sector and the report they make; the cut or its sync failing, before or after its effect, through each append path (D218, R12) |
| `owned_failed_barrier` | O4 | a failed barrier's outcomes (bytes dropped, pages kept clean, ran then failed), killed at each mutation of the append and its fence; the same-boot reopen and the append after it |
| `owned_recovery_fails` | O3, O4 | after a failed barrier kept t-2's pages clean, the same-boot recovery's barrier fails (kept clean, dropped, ran then failed), or its rewrite does, or its first append fails: the next recovery's batches and report, and an append after it |
| `owned_returned_durable` | O3 | exactly the batches and report a recovery returned survive a power cut before any append, per failed-barrier outcome and kill point (D217) |
| `owned_fence_paths` | O4 | every way an owned append ends unacknowledged: the fence cuts its bytes, once nothing of it is in flight |
| `owned_checkpoint` | O1 | an owned journal's checkpoint |
| `owned_reclaim` | O2 | an owned checkpoint, then its reclaim |

`test/turn_log_power_test.cc` sweeps the turns after a device flush in plain mode ([the
class](#the-class-what-a-plain-cut-may-keep-out-of-order-after-a-flush)):
`journal_turn_log_power_flushed` (L1 and L5, with the pinned completion and faultlab) and
`journal_turn_log_power_reclaim` (L5 alone, each turn's barrier ordered by the test's IO).

## Cost

Each table commit orders its files' sync and the directory after its renames, and ends with a
directory sync. In plain mode an ordering point is `F_BARRIERFSYNC`, which reaches the drive's
cache; in full mode it is `F_FULLFSYNC`.

`journal_record_order_bench DIR full|plain [N]` times, per group on `PosixIO`: a create with its
first batch, a checkpoint (two 4 KiB artifacts and its publication), a second checkpoint's
reclaim of the first one's artifacts, and the close. On this macOS host (APFS), strict runs of 50
groups each, before (journal:22530b0, main plus the bench) and after (journal:8ffd0ea), each
median in ms (p90 in the job's log), runs interleaved under one boot (the host rebooted at
21:55):

| Operation, plain | Before: runs 3, 4 (`80230a`, `c48f0c`) | After: runs 1-4 (`0daa62`, `e3f3d0`, `090404`, `bda578`) | Median change |
|---|---|---|---|
| create | 0.572, 0.445 | 1.432, 1.661, 1.362, 1.447 | +0.93 ms, 2.8 times |
| checkpoint | 0.820, 0.678 | 1.335, 1.243, 1.208, 1.137 | +0.48 ms, 1.6 times |
| reclaim | 0.550, 0.551 | 0.928, 1.037, 0.999, 0.952 | +0.43 ms, 1.8 times |
| close | 0.408, 0.382 | 1.401, 1.370, 1.345, 1.389 | +0.98 ms, 3.5 times |

The change is the mean of the before medians against the median of the after medians. The runs
within a column differ by 0.3 ms or less; no after run reaches any before run. The two plain
before runs of 15:09 (close 0.435 and 0.467 ms, checkpoint 0.758 and 0.834 ms) ran before the
reboot and are not comparable with the post-reboot runs; they agree within 0.1 ms with the
post-reboot before runs.

| Operation, full | Before: one run (`1847a1`) | After: one run (`d4e046`) |
|---|---|---|
| create | 82.9 ms | 82.1 ms |
| checkpoint | 104.8 ms | 104.0 ms |
| reclaim | 21.2 ms | 21.2 ms |
| close | 41.8 ms | 41.9 ms |

In full mode the medians do not move: the changes are under 1 ms against p90 spreads of 20 ms or
more, from one run each, so the measurement shows no difference and cannot show a small one.

In plain mode a close takes about 1 ms more, about 3.5 times as long, the added directory sync
and ordering points of its one table commit. A close and a checkpoint are not on a write path. Linux is
not measured.
