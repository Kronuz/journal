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

Three orders keep every record's files whole under it:

1. **Files before the record.** An ordering point between the syncs of the files a record names
   and the record's write or rename.
2. **The record before the removal of what it supersedes.** An ordering point between a record's
   barrier and the removal of files an earlier record named (old artifacts, old segments, an old
   generation's logs, a split shard's node).
3. **What an open read before what it changes.** After a process kill the open reads names and
   bytes the dead process never made durable; it acts on them (removes what they supersede) only
   after an ordering point.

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
| L1 | A batch (`start_append`, journal.h:397) | itself | the turn's barrier, `sync_data` | safe: plain keeps a prefix of each group's log ([sync-mode](sync-mode.md), "What survives") |
| L2 | A create's first record, a checkpoint naming no artifact (`create_shared`, journal.h:609) | the table's create (T6) | T6's commit before the turn | safe once T6 is |
| L3 | A checkpoint publication (`start_checkpoint`, journal.h:470; staged by `enqueue_turn`) | its artifacts | the artifacts' `Sync` and `DirectorySync` (artifact.h:197, 201), then the turn's barrier; no ordering point between | plain: the record kept, an artifact's bytes or name dropped: a checkpoint naming a missing or torn artifact (strata's 748) |
| L4 | A closed group's record staged again by a recover (`recover_shared`, journal.h:645) | the artifacts T3's entry named | T3's commit | safe once T3 is |
| L5 | A segment released, recycled or removed (`TurnLog::reclaim`, turn_log.h:393) | removes the records a later checkpoint or a table forget superseded | an ordering point between two releases (turn_log.h:398), none before the first | plain: the first release kept, the superseding checkpoint's turn dropped: the group recovers batches with no checkpoint, or nothing |
| L6 | A shared group's artifacts reclaimed (`start_reclaim`, journal.h:541; `ReclaimMutation`) | removes the artifacts the previous checkpoint record named | none: the removals follow the new checkpoint's turn barrier | plain: the removals kept, the new checkpoint dropped: the old checkpoint names removed artifacts (strata's missing `artifact-…0003`) |

### The owned journal (no host)

| # | Record | Names | Today | Unsafe |
|---|---|---|---|---|
| O1 | A manifest, by create (journal.h:228), append (`AppendMutation`) or checkpoint (`CheckpointMutation`) | its bytes; the data file's batches, the generation file, the artifacts | `PublicationSteps`: `Sync` of the pending manifest, `Replace`, `DirectorySync` (mutation.h:56-66); the data, generation and artifact syncs before it | plain: the rename kept over the manifest's torn bytes, or over a batch's or the generation's unpushed bytes: the journal does not recover |
| O2 | Superseded files reclaimed (`start_reclaim`, `ReclaimMutation`) | removes the old generation and artifacts | none: the removals follow the manifest's `DirectorySync` | plain: the removals kept, the new manifest's rename dropped: the old manifest names removed files |
| O3 | The open's seal of the manifest it read (`recover`, journal.h:332) | what a dead process renamed | `sync_directory` | safe once O2 is: nothing removes before O2's ordering point |

## The fixes

| Rows | Order | Fix |
|---|---|---|
| T3-T10 | 1, 2 | Every table commit is ordered: its `.pending` files' sync and its directory sync after the renames are ordering points. `Host::Order` goes; a found's commits still flush the device around the renames. |
| T1, T2 | 1, 2 | The layout's `replace_file` orders its file and every earlier push ahead of its rename, and the directory sync after it is an ordering point, ahead of the old logs' removal. |
| T13 | 3 | `Host::open` begins with an ordering point, before its first removal. |
| L3 | 1 | A checkpoint publication's turn is ordered: the turn driver makes an ordering point before writing a turn that carries one. |
| L5 | 2 | `TurnLog::reclaim` makes an ordering point before every release, the first included. |
| L6, O2 | 2 | `ReclaimMutation` makes an ordering point (`OrderFiles`) before its first removal. |
| O1 | 1 | `PublicationSteps` orders the pending manifest (`OrderFiles`) in place of its `Sync`, so its bytes and every earlier push precede the rename. |

In full mode each ordering point is `F_FULLFSYNC` with a directory `fsync`, so the fixes add a
directory `fsync` where they replace a sync and one device flush where they add a point; on Linux
an `fsync` of the files and the directory.

## Tests

`test/record_order_test.cc`, one CTest entry per case and mode (`journal_record_order_<case>_<mode>`).
Each case runs an operation on a disk whose device was flushed, cuts the power after each of its
mutations under twelve crash draws (eight sector-tearing seeds; nothing unflushed kept;
everything written kept; every name kept with unordered bytes old; durable names with every byte
fresh), reopens, and checks by value that every group recovers a state it held, its every
acknowledged record and the operation whole or absent, and reads every file its records name.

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
| `checkpoint` | L3 | a checkpoint of a group with a block |
| `segment` | L5 | a checkpoint whose turn releases the oldest segment |
| `reclaim` | L6 | a checkpoint, then the reclaim of the old artifacts |
| `owned_append` | O1 | an owned journal's append |
| `owned_checkpoint` | O1 | an owned journal's checkpoint |
| `owned_reclaim` | O2 | an owned checkpoint, then its reclaim |
