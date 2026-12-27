> Status: CURRENT (2026-12-26) how a Host deletes a closed or released group so its id starts
> empty again, `Host::delete_group` in `include/journal/host.h` and `Journal::create_shared` in
> `include/journal/journal.h`.
> Consumers: consensus (a replica removed from membership is released by `Driver::leave`, which
> deletes it at once, and rejoins later as a fresh learner) and strata's placement repair (a
> drain or replace that moves a replica off a node and later back).
> Format: `RJGT0001` gains state 4, `deleted`; nothing else changes.

# Deleting a group

A node that leaves a group must be able to rejoin it later with nothing of the old group left:
no checkpoint record, no artifacts, and no old record in the turn log that a recovery could read
back as the group's. `Host::delete_group(group)` does that for a closed or a released group, and
the next `create_group(group)` (a `Store::create`) starts the id empty.

## What a group leaves on the host

A group lives in three places:

1. **Its table entry**, in its slot's shard file: incarnation, serials `[mark, high)`, and, once
   closed, the checkpoint record (`base`, its sequence, and the manifest bytes).
2. **Its artifacts**, `g<group>-artifact-<incarnation><serial>` for the serials in `[mark, high)`.
3. **Its records in its loop's turn log.** The log is shared by every group of the loop, so its
   segments are not the group's to remove. A closed group's are dead already (the close's
   `TurnLog::forget`); a released group's are live from its last checkpoint record on. Either
   way they stay on disk until retention reclaims the segments that hold them, and recovery
   would read them as the group's if nothing superseded them.

A **released** group is one whose entry is open and that no Store holds: its Store closed or
ended without `close_group` (consensus's `Driver::leave`). Its records stay in the log after its
last checkpoint record, live, where the next Store would recover them. The driver keeps them in
one of three ways: indexed, until the loop's `settle` evicts them; evicted (`TurnLog::evict`,
positions only); or recovered by the host's open and never held since. Its last durable sequence
is `TurnDriver::sequence` in all three.

## Lifecycle

| State | `delete_group` | a power cut, then an open |
|---|---|---|
| open, held by a Store | `EWOULDBLOCK`, nothing written | the group as its log holds it |
| released, records staged or in flight | `EWOULDBLOCK`, nothing written; retried once the turn completes | the group as its log holds it |
| released, nothing staged | the steps below, floor `F = max(base, bound, sequence)` | see the steps |
| closed, held (a pin) | `EWOULDBLOCK`, nothing written | the closed group |
| closed | the steps below, floor `F = base` | see the steps |
| any, its loop's turn driver failed | `EIO`, nothing written, until the host reopens | the group as its log holds it, the failed turn's records included or not |
| in doubt (a failed close, or a failed first commit of a delete) | `EIO`, nothing written, until the host reopens | whichever entry the disk kept: the whole group or none of it |
| lost, deleted, unknown | `std::logic_error`, nothing written | unchanged |

`F` covers every record of the group in the log: a released group's last durable record is
`sequence`, nothing is staged or in flight, and a bounded group's log never holds less than its
bound. A failed driver is refused because it breaks the first premise: its failed turn's records
may be durable past `sequence`, and only the next open reads which are. The delete keeps the incarnation; the next create bumps it and starts at `F + 2`
(`TurnDriver::retired` is `F + 1`, the open record a writer may hold).

What an open finds after a power cut at each disk step of the delete, in either flush mode (the
delete flushes the device first where a sync may stay in the drive's cache, and orders its
commits; "Ordering" below):

| Cut | The shard holds | The open finds |
|---|---|---|
| before step 2's rename is durable | the entry as it was (open or closed) | the whole group: a released one recovers its checkpoint and every batch after it, a closed one its checkpoint record; every artifact |
| after it, before step 3's directory sync | `deleted`, floor `F`, `mark < high` | no group: the log ignores its records through `F`; `mark_lost` removes what artifacts are left and commits `mark = high` |
| after step 3, before step 4 is durable | `deleted`, `mark < high`, no artifacts | no group; `mark_lost` probes, finds nothing, commits `mark = high` |
| after step 4 | `deleted`, `mark = high` | no group |

In memory, after step 2 the loop's log forgets the group (`TurnDriver::forget`, as a close does):
its records stop being live, so retention reclaims them, and an indexed, evicted or recovered
group leaves the driver.

## The deleted entry

The delete replaces the entry with a `deleted` one: the same incarnation, the floor `F` as its
`base`, no manifest bytes and no bound. It is a filed entry, as a closed one is: it lives in the shard file only, so a deleted id
costs the live host no memory, and a commit of its slot carries it as it carries closed entries
(`host_detail::filed`). Its status is `GroupStatus::none`.

The `base` is the floor that keeps the old records dead. Each open passes it to the log
(`TurnLogGroups::base`), which ignores every record of the group at or below it, as it does for a
closed group; the floor also retires those sequences in the turn driver (`Host::retired_floor`).
Without it, a reopen while the log still held the old records would recover the old group from
its last checkpoint record: the delete would be undone. A released group's floor must pass its
last batch, not only its last checkpoint: a floor at the checkpoint leaves the batches after it
live, and recovery would hand them to the next incarnation.

The next `create_group` loads the deleted entry, removes any artifact its serials still name, and
starts incarnation + 1 with the same `base`. `Journal::create_shared` starts the group's records at
`TurnDriver::retired(group)` + 1, past the floor, so the new incarnation's records never share a
sequence with the old one's: recovery keeps them and supersedes the old ones. A group the host
never held has a floor of 0 and starts at 1, as before. The new incarnation's views list only its
own artifacts, since names carry the incarnation.

## The steps

On the group's loop, synchronously:

1. Refuse as the lifecycle table says: `std::logic_error` unless the group is closed, released or
   in doubt; `std::system_error` with `EIO` while it is in doubt or its loop's driver has failed;
   `std::system_error` with `EWOULDBLOCK` (the code `hold()` gives a busy group) while a hold of
   it is live or records of it are staged or in flight. Nothing is written.
2. Where a sync may stay in the drive's cache (`IO::syncs_need_device_flush()`, true on macOS
   plain), flush the device (a failure throws `EIO` and changes nothing: a staged close stays
   staged); withdraw the group's staged close, then commit the entry `deleted` with the floor `F` (`update`,
   ordered, as every table commit is): the shard is written to `.pending`, synced as an ordering point, renamed,
   and the directory synced as another. This is the delete's point of no return. The loop's log
   then forgets the group.
3. Remove the artifacts in `[mark, high)` and sync the directory.
4. Commit the entry with `mark = high` (ordered), so later opens probe no serial of it.

A power cut before step 2's rename is durable leaves the whole group: a closed one's record, a
released one's records in the log, the artifacts, the floor. After it, the group is gone, and every open finishes a recorded delete:
`mark_lost` removes the artifacts of every deleted entry whose `mark < high` with the lost ones',
syncs the directory, and commits their marks. The artifacts never go before the record: a cut
between them would leave a group whose checkpoint names missing files.

A failure in step 2's commit leaves the group in doubt, as a failed close does: the rename may have
reached the namespace, so the shard file may say `deleted` while memory holds the group as it
was. `update` restores the entry and the delete marks it in doubt; the log has not forgotten it.
Nothing holds or deletes it until the host reopens (`hold()` and `delete_group` fail with `EIO`),
so no Store acknowledges a record past `F` that the deleted entry would supersede; the open finds
the whole group or none of it. A later commit of its slot writes the entry as memory holds it,
which is the whole group again. A failure in step 3 or 4 leaves it deleted, and the next open or
create removes what is left.

## Ordering

A plain sync on macOS only pushes bytes and names into the drive's cache
([sync-mode](sync-mode.md)), so without an ordering point a power cut may keep any of them and
drop any other. Four orders matter to the delete. In plain mode it holds the first with one
device flush (`IO::flush_device`) before it writes anything; where every sync reaches the medium
(macOS full, Linux), the earlier commit's own syncs made it durable before the delete began, and
the delete makes no flush. It holds the others by making each of its commits' syncs an ordering
point (`IO::order_files_and_directory`), as every table commit's are ([record-order](record-order.md)):

| Order | Broken, a cut keeps | Held by |
|---|---|---|
| an earlier unflushed commit of the slot (a close, unflushed as strata's re-found leaves it) before the delete's rename | that commit's rename over its torn bytes: the shard is damaged and every group of its slot reads `lost` | in plain mode the flush, the delete's first mutation; elsewhere that commit's own syncs |
| a shard's bytes before its rename | the delete's rename over torn bytes, with the same loss | the `.pending` files' sync is an ordering point, in steps 2 and 4 and in the open's commit finishing a recorded delete (`mark_lost`) |
| step 2's rename before step 3's removals, and a split's children before the split node's removal | the old entry with its artifacts gone (a closed group recovers a checkpoint whose files are missing), or one child of a split without the other (its groups read `lost`) | the directory sync after the renames: in plain mode an ordering point precedes it; where a sync reaches the medium the sync itself persists the renames before any later write. Step 3's directory sync (or step 4's) makes the rename durable before the delete returns |
| step 3's removals before step 4's rename | `mark = high` with artifacts left that no open probes again | step 4's ordering point, device-wide, orders the removals too |

After a power cut the open reads what the disk kept, and its finishing commit orders its own
removals and rename as step 4 does. After a process kill step 2's rename may still be only in
the drive's cache, so the open begins with an ordering point ([record-order](record-order.md),
T13): its artifact removals never reach the disk ahead of that rename, in either mode.

Each ordering point is the platform's barrier: `F_BARRIERFSYNC` on macOS plain, `F_FULLFSYNC` on
macOS full (where every sync already flushes), and `fsync` of the files and the directory on
Linux and FreeBSD. The ordering point after a commit's renames is made only where a sync may
stay in the drive's cache (`IO::syncs_need_device_flush()`, macOS plain); elsewhere the directory
sync that follows persists the renames before any later write, and a point before it would only
repeat it. The flush is `F_FULLFSYNC`, made on macOS plain only: completion's
`IO::syncs_need_device_flush()` answers false for macOS full (every sync is already `F_FULLFSYNC`)
and for Linux (where `fsync` reaches the medium and the flush would be a whole-filesystem
`syncfs`), and an IO that does not say answers true, so it keeps the flush.

Every table commit is ordered ([record-order](record-order.md)); only the delete (in plain mode)
and the found flush the device. A flush makes everything the host wrote before it durable, the group's last
checkpoint record in the log included. Xapiand's strata re-found closes the old group while its
index's commit at that checkpoint waits, unflushed, for the marker's device flush; the delete
runs after the marker's flush, so its flush never moves the journal ahead of the index. Since
the close's commit is ordered too, a cut before the delete's first mutation keeps that close
whole, old or new, and the flush is no longer what holds the first order above.

## Threads and holds

The delete runs on the group's loop, the thread that owns the loop's range table
([host-ranges](host-ranges.md)): its commits publish the group's range there. Called right
after `close_group`, or after its Store ends, on that thread it needs no handoff and no `settle`:
the hold ended, and the group's queued release is harmless (evicting a forgotten group does
nothing). Escaped artifact readers keep their open descriptors; a view of the deleted group lists
nothing once the first commit publishes its range (a deleted entry publishes `[high, high)`).

## Cost

A device flush (macOS plain only), two ordered shard commits (each one 4 KiB-bounded write, its
files' sync as an ordering point, the directory after the renames as another in plain mode, and
a directory sync), one probe and unlink per serial in `[mark, high)`, and one more directory
sync. In full mode that is five `F_FULLFSYNC`s: two per commit and the artifacts' directory
sync. A delete without artifacts makes one commit. On disk the deleted entry takes 45 bytes of
its shard, less than the closed entry it replaces; in memory, nothing: a released group's open
entry and its log positions leave memory with the delete.

`journal_delete_bench DIR full|plain N` times one `Host::delete_group` on `PosixIO`: a group with
two 4 KiB artifacts, closed at its checkpoint, then deleted, beside a neighbor's batch. On this
macOS host (Intel, APFS, where the flush is `F_FULLFSYNC`), one exclusive job of five interleaved
rounds of 50 deletes per arm (261226-232348-f094d7) times this commit's code against
journal:d24d2f7, which also made the ordering point after the renames in full mode, and against
journal:1c7dab5, before the flush and the ordering points, run twice per round for its A/A band.
Each cell gives the median of the five runs' medians, the mean of their means with its range,
and the range of their p90s:

| Mode | journal:1c7dab5 | journal:1c7dab5 again | journal:d24d2f7 | This code |
|---|---|---|---|---|
| full | 106.1 ms, mean 112.6 (107.5-130.7), p90 110.1-164.3 | 105.2 ms, mean 107.7 (106.4-108.3), p90 110.0-121.3 | 110.0 ms, mean 121.6 (113.0-145.6), p90 126.0-151.8 | 106.6 ms, mean 107.7 (105.9-109.0), p90 109.0-111.2 |
| plain | | | 28.3 ms, mean 28.3 (27.4-29.0), p90 28.4-31.7 | 28.6 ms, mean 28.2 (27.3-28.9), p90 28.6-32.3 |

In full mode a delete costs what it did before the ordering points: its mean and p90 fall inside
journal:1c7dab5's A/A band (one of that arm's ten runs, at 130.7 ms, is the machine's noise), and
13.9 ms (11%) under journal:d24d2f7's mean. journal:d24d2f7's tail was each commit's ordering
point after its renames, a second `F_FULLFSYNC` of the directory right before the directory
sync's own. A trace of every sync call of 200 deletes there (strict 261226-224715-3739a8,
`PosixIO::replace_sync_calls`) shows seven `F_FULLFSYNC`s per delete. Five cost a device flush
every time (median 20.4-20.7 ms); the two directory syncs right after an ordering point cost
0.01 ms (median) and a whole flush in 86 and 78 of the 200: 89 deletes paid neither (median
106.2 ms), 58 one (127.8 ms) and 53 both (148.4 ms), 17.2 ms per delete on average. The flush
was not the cause: with it in full mode the tail stays (strict 261226-194959-609f73, p90
150-185 ms).

In plain mode a delete makes the same calls as before and costs about 27 ms more than with no
flush (1.47 ms at journal:1c7dab5, exclusive 261226-194312-68574e), about 20 times as long: the
flush (about 21 ms here, as each of the found's four) and the four ordering points
(`F_BARRIERFSYNC`). A delete runs once per deleted incarnation (strata's re-found, an
application's drop), never on a write path. Linux is not measured; there the delete makes no
flush, which would be a `syncfs` of the whole filesystem ([sync-mode](sync-mode.md)), and one
directory `fsync` less per commit.

## Tests

`test/host_delete_test.cc`, one CTest entry per case:

- `reopen_empty`: a deleted group reopens empty as its second incarnation, writes past its floor,
  and keeps what it writes across a reopen while the log still holds the old records; an open
  slot mate, a closed slot mate and a group of another slot keep every acknowledged record. The
  group is closed, then released with batches after its last checkpoint in each of the three
  ways: its floor is its last record, the log forgets it, a view of it lists nothing, and a
  recover in the same session or after a reopen reads only the new incarnation.
- `stays_deleted`: the group, closed or released, stays deleted across a reopen, a later commit
  of its slot, and a re-partition, which carries none of its records, and is created again after
  it.
- `crash`: for a closed group and a released one each way, a power cut after every mutation of
  the delete, under four crash draws each, leaves the whole group or none of it, and both occur;
  a group gone is created again with only its own records, and its slot mates stay intact. Three
  more kinds leave a table commit of the slot unflushed right before the delete, as strata's
  re-found does: the group's own close, its deferred close by `commit_closes`, and a slot mate's
  close; full mode makes no flush and sweeps them from cut 0, and every cut keeps the close.
- `crash_finish`: for each of those kinds, from every cut that leaves a recorded delete with
  artifacts on disk, a power cut after every mutation of the open that finishes it leaves the
  group gone.
- `crash_plain` and `crash_finish_plain`: the same sweeps in plain flush mode, the base flushed
  first, with ten crash draws per cut (eight seeds, the crash that keeps nothing unflushed, the
  one that keeps everything written). Every cut is whole or gone by value; each kind's 21 cuts
  give 148 whole and 62 gone (138 and 62 from cut 1 for the kinds with a late close: cut 0 is the
  close's own). Without the first flush the late closes read `lost` (mutant
  `delete-no-plain-flush`); without the ordering points every kind does.
- `crash_split_plain`: closed slot mates bring the root shard near a leaf and twelve groups
  created just before the delete join its first commit, which splits the shard; every cut in
  plain mode, ten draws, leaves the group (closed with artifacts, 25 cuts: 198 whole, 52 gone;
  released without, 15 cuts: 140 whole, 10 gone) whole or gone and every closed mate closed.
- `store_found_test delete_tear`, `power` and `power_one`: the delete then a found of the same
  id (strata's re-found, its journal half), every cut in both modes, on two devices and one: no
  cut tears the delete's shard.
- `refused`: a held open group, a released one with a record staged and then in flight, an
  unknown one, a deleted one, and a closed one with a live hold are refused with their errors
  and change nothing on disk; the record in flight at the refusal stays the group's. A first
  commit failing at its directory sync leaves a closed or released group in doubt (`hold()` and
  a second delete fail with `EIO`), and a clean restart finds it whole or gone, never lost. A
  released group on a failed driver is refused with `EIO`; the reopened host keeps it, deletes it,
  and creates it again empty. A failed first flush (plain mode) throws `EIO` and changes nothing:
  a closed group stays closed and a retry deletes it; a released group's deferred close stays
  staged, and `commit_closes` closes it.
- `flush_by_mode`: on faultfs's macOS full and plain, Linux and other models, the host's IO and a
  group's view answer `syncs_need_device_flush()` as the model does, the delete flushes the device
  once on macOS plain and never elsewhere, and where it makes no flush the returned delete
  survives a power cut that keeps only what persisted. The delete makes three directory syncs
  and ordering points per commit on macOS plain and two elsewhere, plus the artifacts' sync, and
  `replace_file` three and two: the ordering point after the renames is plain mode's alone.
- `loop_thread`: two loops' threads each create, write, close or release, and at once delete
  their group, three times, with no handoff and the range table's owner check on; a delete from
  a thread that does not own the loop aborts on that check.

## Limits

- A deleted entry stays in its shard until the id is created again. Dropping it once retention
  has reclaimed every segment that could hold the old records would need the log to say so.
- An older binary reads state 4 as a damaged entry and loses the shard's groups, as it would any
  shard it cannot decode. The table has no release, so no reader for the old one is kept.
