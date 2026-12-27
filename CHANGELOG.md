# Changelog

Notable changes to `journal`, newest first. The format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/); the library has no releases, so
entries are dated.

Upgrading a pin from before 2026-10-30: [the consumer upgrade note](https://github.com/Kronuz/cpp-libraries/blob/main/docs/UPGRADING-2026-10.md#journal) lists what changes for callers, how to find affected inputs, the commits not to pin, and the speedup.

## 2026-12-27

### Changed

- `TurnLog` trims its pools once the live groups fall to a quarter of what they were sized for, not
  a half, so a host cycling between k and 2k groups keeps them: a 1 <-> 2 cycle with 128 KiB a turn
  allocates 3 times (184 B), where it made 7 (133,496 B) and 2 more on the next steady turn. Between
  trims a pool holds at most four times its live share ([docs/mechanisms/turn-log-pools.md](docs/mechanisms/turn-log-pools.md)).
- A Debug build aborts in `~Host` while a Store still holds a group, naming the misorder: a Host
  outlives every Journal on it ([docs/mechanisms/group-lifetime.md](docs/mechanisms/group-lifetime.md)).
  A Journal that ended after its Host was a use-after-free in `Host::unhold`. Release builds are
  unchanged.

## 2026-12-26

### Changed

- A table commit and the layout's `replace_file` order the directory after their renames only
  where a sync may stay in the drive's cache (`IO::syncs_need_device_flush()`, macOS plain);
  elsewhere the directory sync right after persists the renames itself. In macOS full mode the
  point was a second `F_FULLFSYNC` that cost a whole device flush in about two commits of five:
  a full-mode `Host::delete_group` makes five flushes again, as before its ordering points, and
  loses its one-in-five ~150 ms tail ([docs/mechanisms/host-delete.md](docs/mechanisms/host-delete.md), "Cost").
- `Host::delete_group` flushes the device first only where a sync may stay in the drive's cache,
  as completion's `IO::syncs_need_device_flush()` answers (macOS plain): macOS full mode, whose
  syncs are already `F_FULLFSYNC`, and Linux, where the flush was a whole-filesystem `syncfs`,
  make none. Every crash case keeps the group whole or gone in both modes
  ([docs/mechanisms/host-delete.md](docs/mechanisms/host-delete.md), "Ordering" and "Cost").
- Pins completion:202429c (`IO::syncs_need_device_flush`) and faultlab:0159c48 (faultfs
  models the query, faultlab:4f2664b; it pins completion:202429c).

## 2026-12-16

### Fixed

- A shared `Store::recover` of a closed group reopens it in the table only after `admit` and the
  checkpoint's `restore` accept it: a `restore` refusal (an `Unsupported` artifact version, a
  `Corruption`) used to leave the group reopened ([docs/mechanisms/compatibility.md](docs/mechanisms/compatibility.md)).

## 2026-12-15

### Changed

- Pins completion at c4d6fab and faultlab at b07c702: completion's `LinuxCompletionPolicy` is now
  `CompletionPolicy { Automatic, RequireNative, Fallback }`, and the bench and tests use the new name.

## 2026-12-14

### Added

- Format versions within one major ([docs/mechanisms/compatibility.md](docs/mechanisms/compatibility.md)):
  every persisted format reads its family and version apart (`Format`), and a version outside the
  window this build reads throws `Unsupported` (not a `Corruption`), naming the magic found and the
  window, before anything is truncated, replayed, rolled over or written. This covers the turn log
  (`RFTW`, 2), the manifest (`KRNZJMC`, 1-2), the data file (`KNZJDTA`, 1-2), the batch (`KTB`, 1),
  the artifact (`KRNZART`, 1-2) and its seal (`KNZSEAL`, 1), the host layout (`RJHL`, 1), the group
  table (`RJGT`, 1) and the framing (the stream magic's own version, e.g. strata's `STRLOG01`).
- `Journal::recover` and `Store::recover` take a third callback, `admit(const Frontier&)`, called once
  the frontier's versions are judged and before any artifact read, replay or write; it refuses the
  frontier's identity by throwing.

### Changed

- Under `RFTW0002`, a fragment header on a current sector with an unknown type, a nonzero reserved
  byte, or a zero length with either set is `Corruption`; it read as a gap.
- A newer block in a turn log, a framing stream, or a batch past the frontier reads as unsupported;
  it read as a gap, a torn or damaged tail, or a torn batch the first append cut.
- `Host::open` judges the layout and every table shard before it removes a leftover, and recovers
  every loop's log before any loop writes its open record (`TurnLog::Deferred`,
  `TurnDriver::start`). A re-partition reads every old log before it writes a new one.

## 2026-12-09

### Changed

- An owned journal's append is durable on one barrier (in macOS plain mode ordered, not
  persisted: a power loss keeps what the session's recovery returned and a prefix of the batches
  acknowledged since): it writes its batch and makes one `File::sync_data`
  (`F_FULLFSYNC` in full mode, `F_BARRIERFSYNC` in macOS plain mode, `fdatasync` on Linux) where it
  also published a manifest naming the batch (a pending file, an ordering point, a rename and a
  directory sync). Recovery reads whole batches from the generation's start and reports the torn
  tail, cutting nothing; the session's first append cuts it and syncs the cut before it writes
  (two barriers, once per session after a crash left a tail). The owned recovery ends on a device
  flush (`IO::flush_device`) in every mode, so every batch it returns survives a power cut in
  plain mode too. A batch header that verifies past a
  damaged batch makes it `Corruption`. Damage confined to
  the last batch, or a file cut short, now reads as that torn tail instead of `Corruption`
  ([docs/mechanisms/append.md](docs/mechanisms/append.md)).
- Added `Frontier::truncated` (`Truncation`): the torn tail the owned recovery found past the last
  whole batch, its bytes and the batches among them whose header verified; zero on a clean reopen.
  Every recovery reports it until the session's first append starts, except after a checkpoint
  (a new generation, nothing to report) or a power cut that lost a tail kept on clean pages by a
  failed barrier (it reports what the disk kept); see "The first append" in
  [docs/mechanisms/append.md](docs/mechanisms/append.md).
- An append whose barrier fails fences the journal: every later append is refused until a
  recovery reopens it, and the failed batch's outcome is indeterminate. The fence truncates the
  data file to the last acknowledged batch and syncs it, and a recovery writes the last batch it
  kept again, in place, before its `SyncData`, so what it returns is durable and pages a failed
  `fdatasync` left clean and never written (Linux) cannot cost a returned or acknowledged batch. On
  a full copy-on-write disk that rewrite fails the open with `ENOSPC`.
- Format: the owned manifest names its generation's start, not its last batch, and a batch
  header's CRC also covers the data file header's CRC and the batch's offset. No reader for the
  older layout (greenfield).
- `Journal::append_footprint` and `append_plan` count the batch alone: an append makes no
  pending manifest.

## 2026-12-08

### Changed

- Pins completion at 9289796 and faultlab at 1704d84, where macOS plain `sync_data` is
  `F_BARRIERFSYNC`: a turn's barrier orders it ahead of the next turn, so a plain cut no longer
  keeps a later turn's sector and drops an earlier one, which recovery read as damage and lost
  every group the block named ([docs/mechanisms/record-order.md](docs/mechanisms/record-order.md), L1).

- A plain-mode power cut after a turn-log segment is recycled no longer loses every group. The
  reclaim renamed the segment and synced the directory, which on macOS plain orders nothing, so a
  cut could keep the next turn's write into the segment and drop the rename: no sector verified,
  every group was lost. The reclaim now ends with an ordering point in place of that directory
  sync, the same call in full mode and on Linux
  ([docs/mechanisms/record-order.md](docs/mechanisms/record-order.md), L5).

- No power cut in any flush mode leaves a journal record naming a missing or torn file
  ([docs/mechanisms/record-order.md](docs/mechanisms/record-order.md)). In plain mode on macOS a
  sync only pushes into the drive's cache, so a cut could keep a record and drop what it names: an
  unordered table commit's rename over its torn bytes (a close, a staged close, a park, a create
  or reopen, a serial block, a stored bound, a lost mark: every group of the slot read `lost`),
  the layout's rename over its bytes or ahead of a re-partition's new logs, a checkpoint record
  ahead of its artifacts, a segment release or an artifact reclaim ahead of the record that
  superseded what it removes, and an owned manifest's rename ahead of its bytes or files. After a
  process kill, in either mode, the open removed a delete's artifacts before the delete's rename
  was durable, and wrote its open record before the previous process's last segment was durable.
  Now every table commit and the layout's replacement are ordered and end with a directory sync
  (`Host::Order` goes), a checkpoint record's turn is ordered before its write (`turn_order`, in
  place of `TurnDriver::stage`'s flush flag), every segment release and a reclaim's first removal
  follow an ordering point, an owned journal's create is committed by its first manifest's rename
  and takes an interrupted create's leftovers over, and `Host::open` begins with an ordering
  point. On macOS APFS a plain-mode close takes 1.38 ms (median) where it took 0.40 ms, a
  checkpoint 1.23 ms where it took 0.75 ms, a create 1.44 ms where it took 0.51 ms; full mode is
  within noise ([docs/mechanisms/record-order.md](docs/mechanisms/record-order.md#cost)).
  `record_order_test` cuts every mutation of each operation, in both modes.

## 2026-12-07

### Changed

- `Host::delete_group` leaves the group whole or gone under a power cut in every flush mode. Plain
  mode on macOS only pushes a sync into the drive's cache, so a cut could keep the delete's shard
  rename without its bytes, keep the rename of an earlier unflushed commit of its slot (a close,
  as strata's re-found leaves it) over torn bytes, or keep a split node's removal without one of
  its children: the id, and its slot mates, reopened `lost`. Now the delete flushes the device
  before its first write, and its two table commits (and the open's commit finishing a recorded
  delete) make their files' sync and directory sync ordering points. On macOS APFS a plain-mode
  delete takes 27.5 ms (median) where it took 1.40 ms; full mode 128 ms where it took 106 ms
  ([docs/mechanisms/host-delete.md](docs/mechanisms/host-delete.md#cost)). No other commit gains
  a flush or an ordering point. `host_delete_test crash_plain`, `crash_finish_plain` and
  `crash_split_plain` cut every mutation in plain mode, ten draws per cut; three of their kinds
  leave the slot's close unflushed right before the delete.

## 2026-12-02

### Changed

- `Store::found` is absent or whole under a power cut in every flush mode, and durable when its
  publication returns. Plain mode on macOS only pushes a sync into the drive's cache, so a cut
  could keep a founding's table rename without its bytes (the id reopened `lost`), its
  publication record without its artifacts (`recover` failed), or its artifacts without its
  entry (the next `found` hit their names). Now each table commit of a slot holding a founding
  flushes the device before its renames and after its directory sync, and the publication's
  turn flushes before its write and after its barrier (`TurnDriver::stage(..., flush)`): four
  device flushes per found. On macOS APFS a plain-mode found takes 83.8 ms (median) where it
  took 1.10 ms, about 83 ms more; full mode is within noise
  ([docs/mechanisms/group-lifetime.md](docs/mechanisms/group-lifetime.md#cost)). Founding is
  rare: once per re-founded group.
  `store_found_test power` and `power_one` cut the re-found's journal half in both modes, on
  two devices and on one, with distinct and equal ids.

## 2026-12-01

### Added

- `Store::found(identity, sequence)`: a shared group's new incarnation whose first record is its
  first publication. It takes the hold and table entry `create` takes and stages nothing; the
  checkpoint published at `sequence` is the group's first record and single commit point, so a
  power cut leaves the group absent (`GroupStatus::none`, its artifacts orphaned until the id's
  next `create` or `found`) or whole. An append or close before it is refused. `store_found_test`
  cuts every mutation of the path 18 ways
  ([docs/mechanisms/group-lifetime.md](docs/mechanisms/group-lifetime.md#founding-a-group-whose-first-record-is-its-first-publication)).
- `Host::flush_device()` forwards to `IO::flush_device()`, in any flush mode: `F_FULLFSYNC` on
  macOS, `syncfs` on Linux, a directory `fsync` on FreeBSD with no cache flush guaranteed on UFS. A
  failure reaches the caller as the IO throws it. `PrefixIO` forwards it too
  ([docs/mechanisms/sync-mode.md](docs/mechanisms/sync-mode.md)).
- `Store::close(closed, mode)`: a shared group closes into the table over batches of hard state
  only when `closed`, the caller's closed hard state (at most 64 opaque bytes), supersedes them;
  the record carries it as `Frontier::closed`, and every recovery returns it for the consumer's
  later-wins merge. `Close::deferred` stages the record on the host, and `Host::commit_closes()`
  closes every staged group with one table commit; a reopen, park, delete or a moved log keeps a
  staged group open, and a close made now or a loss withdraws its staged close. A failed table
  close, at its commit or before it, leaves each group open, in doubt
  ([docs/mechanisms/clean-close.md](docs/mechanisms/clean-close.md)).

### Changed

- `Host::status` reads a released group with no record and no table manifest as `none` at once,
  before `settle` takes it: a founding released before its publication is absent, as after a
  reopen. A created group not yet released still reads `stored`; one whose first turn failed
  reads `none` after its release, until the Host reopens.
- On a loop whose turn failed, `Store::create` and `Store::found` throw `std::system_error` with
  `EIO` before removing any artifact, `Host::close_group` throws the same and writes nothing, and
  `Host::park` parks nothing, as `Host::delete_group` already did: the failed turn's records may
  be durable past what the loop acknowledged. Before, a `found` retried after a failed
  publication removed that publication's artifacts, which the reopen then named, and a park
  closed a group behind its failed batch, which the reopen then lost
  ([docs/mechanisms/group-lifetime.md](docs/mechanisms/group-lifetime.md), rule 5).
- `host_test` names faultfs operations with `op_name`, a `switch` over `fl::op`, instead of an
  array indexed by the enum: faultlab:0d1d33d inserts `op::flush_device` mid-enum, which read
  past the array under ASan.
- `lost_bound_test first_open` cuts the power at every mutation of the first open after damage past
  the newest epoch's last kept turn, each cut ended 18 ways, and checks the reopen's status and bound
  by value; the mutant `open-record-before-table` fails it. Plain flush mode's measured outcome (262
  of 3,312 reopens differ, 260 louder and 2 a shorter prefix) is in
  [docs/mechanisms/lost-bound.md](docs/mechanisms/lost-bound.md).
- The manifest format carries the closed hard state: `KRNZJMC1` and `KRNZJMC2` replace
  `KRNZJMF1` and `KRNZJMF2`, which are refused (no reader for the old format). A manifest is 4
  bytes longer plus its closed hard state, for owned journals too. Only a shared group's record
  carries a closed hard state: an owned manifest that does is refused, and
  `Journal::append_footprint(n)` grows by those 4 bytes, to `24 + n + 336`.

- `Host::delete_group(group)` also deletes a released group: an open one no Store holds, whose
  records stay in the turn log after its last checkpoint (consensus's `Driver::leave`). The
  deleted entry's floor passes its last record, so recovery supersedes them, and the log forgets
  the group; the crash contract is unchanged, the whole group or none
  ([docs/mechanisms/host-delete.md](docs/mechanisms/host-delete.md)). A group a Store holds, or
  one with records staged or in flight, is refused with `EWOULDBLOCK`, a transient refusal to
  retry (an open held one was `std::logic_error`). A group in doubt, or one whose loop's turn
  driver failed, is refused with `EIO` until the host reopens; a delete whose first commit fails
  leaves the group in doubt, as a failed close does.

## 2026-11-24

### Changed

- The flush mode is the caller's: completion is pinned at `b4600a8`, whose `PosixIO` takes a
  required `PosixIOOptions::flush_mode` (`FlushMode::plain` or `FlushMode::full`) with no
  default, so `PosixIO(directory)` no longer compiles; pass `{FlushMode::full}` for what the
  journal promised before on macOS. Every sync the journal makes follows that `PosixIO`'s mode,
  the turn barrier included. On macOS `plain` makes `fsync` (survives a crash, not power loss)
  and `full` makes `F_FULLFSYNC` everywhere, ordering points included; Linux and FreeBSD make
  the same calls in both ([docs/mechanisms/sync-mode.md](docs/mechanisms/sync-mode.md)).
- faultlab is pinned at `83fbde7`, whose faultfs models plain and full syncs; T9 runs in both
  modes (`journal_turn_log_power`, `journal_turn_log_power_plain`).
- `journal_bench` takes the mode (`journal_bench plain|full [--compare]`), and its comparator,
  now the raw loop, flushes as the mode does; `journal_demo` takes it as its first argument.

### Added

- `test/sync_mode_test.cc`: a host's turn barrier and checkpoint follow its mode, the full-mode
  refusal fails without weakening, and completion's recorded calls match faultlab's model.

## 2026-11-23

### Changed

- The turn log's format is `RFTW0002`: every 512-byte sector holds 504 data bytes, the segment's
  low 32 bits and a CRC-32C over the data, the full segment and the sector's index; fragment
  headers are 4 bytes and block headers carry no CRC
  ([docs/mechanisms/turn-log-damage.md](docs/mechanisms/turn-log-damage.md)). Each sector reads
  alone as current, stale (a recycled file's earlier segment), never written, or damage, so damage
  to the newest turn is reported instead of dropping it as a torn tail: 36 of 201 newest-tail
  cases in the cut-header probe dropped silently under `RFTW0001`. A log reads only `RFTW0002`;
  `RFTW0001` segments do not open. `TurnLogOptions::block_bytes` is a multiple of 512.

### Fixed

- Turn log recovery reports damage to an acknowledged turn that later turns of its block follow
  ([docs/mechanisms/turn-log-damage.md](docs/mechanisms/turn-log-damage.md), rule 6). Damage that
  the sector rules could not prove ended its block's scan, so the damaged turn and every later
  turn of the block dropped as the torn tail without a report: 23 of 4807 earlier-turn cases in
  the cut-header probe. A record of a later turn, read after the failure or past it in its block,
  now proves the failing write durable. Only the newest turn can still drop silently, until a
  per-sector check. The on-disk format (`RFTW0001`) is unchanged.

## 2026-11-22

### Added

- `Host::delete_group(group)` deletes a closed group no Store holds, so a node that left a group
  can rejoin it empty ([docs/mechanisms/host-delete.md](docs/mechanisms/host-delete.md)). The
  group's table entry commits `deleted` (`GroupState::deleted`, the shard's state 4) before its
  artifacts go, and every open finishes a recorded delete. The deleted entry keeps the group's
  floor, so its old records in the turn log stay superseded; the next `create_group` starts the
  next incarnation empty, and a shared `Store::create` starts its records after
  `TurnDriver::retired(group)`. Refused with `std::logic_error` unless the group is closed, and
  with `std::system_error` (`EWOULDBLOCK`) while a hold of it is live.

## 2026-11-21

### Changed

- Damage to a turn log bounds a group's loss instead of losing the group
  ([docs/mechanisms/lost-bound.md](docs/mechanisms/lost-bound.md)). A group the damaged blocks'
  manifests name keeps its records from a checkpoint it kept after the damage, as if undamaged;
  without one, recovery reports it in `TurnRecovery::bounded` with its bound (the highest
  sequence the damage could hold) and its records after it. `Host::open` stores the bound in the
  group's table entry (`GroupEntry::bound`; the shard's state byte carries `bounded_state`) and
  keeps the group, which reports `GroupStatus::bounded`. A reader holding the group through
  `Host::bound(group)` continues it from the records after the bound; one that does not calls
  `Host::lose(group)`. A `Journal` Store loses a bounded group on recover.
- A damaged gap that runs on into later blocks costs each of their manifests, through the last
  block whose bytes may begin a lost record, and is `unknown` when one of them is missing. It
  cost only its first block's manifest: past the newest epoch's last kept turn, a group a later
  block named lost a record silently.

### Added

- `TurnLogGroups::bound`, `TurnLog::keep(group, bound)`, `TurnLog::refuse(group)`,
  `TurnDriver::keep(group)`, `Host::bound(group)`, `Host::lose(group)`.
- `lost_bound_test bounds`, `crash`, `second`, `retention` and `spans`.
- `JOURNAL_FUZZ_DECODER` (`segment` or `checkpoint`) pins `journal_fuzz` to one decoder, so each gets
  fuzzing time of its own; empty keeps the choice by the input's first byte, which is consumed either way.

### Fixed

- `TurnLog` recovery reports damage in a fragment that crosses into a sector where a later
  fragment of its segment verifies, when its own header, or a header of its write before it,
  proves its first sector. Both sectors are then written, so the failure is damage, not a torn
  tail: a damaged byte in such a fragment's second sector, in the last turn, no longer drops
  that acknowledged turn unreported. A fragment that fills the next sector, is the last written
  there, or has a header the sector boundary cuts with no header of its write before it still
  reads as a tear ([docs/mechanisms/turn-log-damage.md](docs/mechanisms/turn-log-damage.md)).
- `TurnLog` recovery no longer reads a tear as damage where the old sector holds another
  segment's record whose group and sequence equal this segment and epoch. A failing fragment's
  header proves its sector only with a type and reserved byte a writer emits; one with a bad type
  or reserved byte is damage only when its checksum verifies with that byte corrected.
- `TurnLog` recovery no longer reads a tear as damage where the old sector's last bytes equal the
  first bytes of a fragment whose header the sector boundary cuts, one stale byte in 256 when a
  single checksum byte lies in the sector. A fragment proves its sector only with its header whole
  there, for a failing block header and a failing fragment alike.

## 2026-11-20

### Added

- `Host::adopt_loop(loop)` hands a loop's range table to the calling thread, for a caller that
  serializes the loop itself, as strata's `turn_sealer` does under its turn mutex. Debug builds
  check a table's calls against one owner thread; after the handoff they check against the
  adopting thread, so a close on a thread other than the first no longer aborts.
- `Host::park(loop)` parks the loop's idle groups: every group no consumer has open (no hold,
  no sealer), with nothing staged and one live record, a checkpoint, closes into the table with
  one commit for them all. A parked group is a closed entry: no log record, no heap, 45 bytes plus
  its checkpoint in its shard ([docs/design/idle-groups.md](docs/design/idle-groups.md)).
- `TurnDriver::before_turn(hook)`: a host's table commit, run before each turn with records.
- `TurnLog::peek(group)` reads a group's live records without restoring it; `TurnLog::idle()`
  lists the groups whose only live record is a checkpoint.
- `host_test split_crash`, `split_stale_node`, `table_damage`, `park_mid_turn`,
  `idle_unmanifested` (review F3's unmanifested damage of a woken group's turn), `split_orphan`,
  `missing_shard`, `first_split_crash` and `park_unheld`.
- `TurnLogStats::forward_scanned` counts the live records `forward_slice` visits.

### Changed

- The group table is bounded: each slot's table is a trie of shard files
  `groups-<slot:3x>-<node:9x>`, split once one passes 4 KiB, so a create, wake, park or block
  reservation rewrites one file of at most 4 KiB instead of its whole slot (15 KB at 1M groups).
  The old `groups-<slot:3x>` files are not read.
- A damaged or missing table shard no longer fails the host's open: every id it could hold is
  lost, the shard is never rewritten, and the log forgets its groups. A slot's first commit
  writes its root whole; only a stored shard splits.
- A closed or parked group leaves the host's record of groups a consumer opened, so strata's
  groups, which take no hold, cost no heap once closed.
- The in-memory release step is renamed evict: `TurnDriver::evict`, `TurnDriver::evicted`,
  `TurnLog::evict` and `TurnLog::evicted` replace `park` and `parked`, which now name the durable
  table state alone (`Host::park`).
- `Host::create_group` and `Host::reopen_group` no longer commit their shard when they return:
  the loop's changed slots commit before its next turn with records, so each transition is
  durable before the turn carrying the group's first record, and a turn pays one batched file
  sync and one directory sync for all of them. A failed commit there fails the driver, as a
  failed turn does. A created group's first serial block is reserved, durably, by its first
  artifact.
- A table commit syncs every shard it replaces with one `sync_files` call, then renames them and
  syncs the directory once.
- A re-partition streams one old log at a time into the new generation, so its memory is one
  log's live records and one turn per new loop, not every log's records.

### Fixed

- `TurnLog` recovery no longer drops acknowledged records silently when a damaged block is
  followed by a block whose header, the damaged block's manifest, is damaged too. A header or
  fragment that fails while its 512-byte sector holds bytes bound to its segment is damage,
  which no crash leaves: past the last kept turn it is reported instead of read as a torn tail,
  and the turns dropped there cost every group with a record in them. Damage that no manifest
  names now costs every group, where it cost only those that wrote nothing after it: a
  forwarded copy after the damage read as such a write and kept a group whose newer records the
  damage held. A byte-granular cut inside a sector, which the sector crash model never leaves,
  now reads as damage.
- `TurnLog` recovery reports damage that reads as a segment's unwritten end: a tail gap holding
  a header or fragment that fails while its sector holds bytes bound to its segment costs what
  its block's manifest names, or every group. Before, in the oldest segment it cost nothing, so
  a group whose records were all there vanished unreported, and before an incomplete
  acknowledged turn it lost its charge to an earlier segment's empty tail.
- A fragment whose damaged length makes it cross its sector, read as a tear before, is damage
  when its checksum verifies at a length its sector holds whole: a flipped length byte in the
  last turn no longer drops that acknowledged turn as the torn tail.

## 2026-11-19

### Changed

- `TurnDriver::Hold` takes its loop as a required parameter with no default, and throws
  `std::logic_error` at construction when the loop is empty, before it holds the driver, as
  `durable()` refuses a scheduler without `post_call`. A holder without a loop could not be
  woken by `wake()`; code that built a `Hold` without one no longer compiles.

### Fixed

- A `TurnDriver::durable()` wait cancelled from another thread no longer unlinks its waiter on
  the cancelling thread, racing the loop's list. Any `durable()` wait that suspends on a
  scheduler that declares no `post_call` now throws `std::logic_error` before it links, whatever
  its token, even none; the token's callback always hops to the caller's loop.
- A `TurnDriver::wake()` from another thread ends the blocking entry's sleep toward a deadline
  at once, as it resumes `run()`: the woken turn commits on the entry's next pass instead of when
  the deadline fires. `TurnDriver::Hold` takes the holder's loop, where `wake()` posts.
- A `Store::close` whose table commit fails no longer leaves its group appendable in the live
  Host while the shard on disk may say closed, which a later directory sync and a power cut
  turned into a lost group. The Store is fenced and the group is in doubt: `create` and `recover`
  of the id in the same Host throw `std::system_error` with `EIO` until the Host reopens and
  reads whichever state the disk kept. See
  [group lifetime](docs/mechanisms/group-lifetime.md#the-rule).

## 2026-11-17

### Changed

- Every durable file sync goes through the IO seam: the host table's commit, the turn log's
  segment preparation and turn barrier, and the journal's header and torn-tail syncs call
  `IO::sync_files` or `IO::sync_data_files` instead of `File::sync`, so a host that counts or skips
  syncs sees them. Pins completion at `f4c19b1`; `PrefixIO` forwards `sync_data_files`;
  `TurnLog::flush(write)` is a turn's barrier for a driver that writes it itself.
- `TurnDriver` writes the oldest pending records that encode in one segment as a turn and leaves
  the rest for the next, so a wave of staged records larger than a segment commits over several
  turns instead of failing every operation with "turn exceeds a segment"; a load that fit one turn
  still takes one. A record that does not encode alone in a segment fails with
  `std::length_error`, together with its group's later records and the `durable()` waits on them;
  the driver and other groups carry on. `TurnLog::fitting` returns how many records, from the
  first, one turn encodes in an empty segment. The turn format is unchanged.
  See [the turn-seal note](docs/mechanisms/turn-seal.md#staged-records-one-segment-per-turn).
- `TurnDriver` calls a sealer again in the same turn while it returns records, with the room left
  after each record's `record_cost` and `first = false`, until it returns nothing or less than
  `record_cost(0)` is left, so one turn carries a group's backlog. A sealer returns nothing when it
  has no more. A repeat call that throws or returns a refused record leaves the earlier records in
  the turn; once that turn completes and acknowledges them, the driver fails with the error and
  `completed()`, `commit()` and `run()` throw it. The rotation still starts the next turn at the
  group the last one left waiting; there is no per-group cap. See
  [the turn-seal note](docs/mechanisms/turn-seal.md).
- `TurnDriver::unseal(group, owner)` from another thread waits for all of the group's calls in the
  turn being sealed, not only the one in progress.
- A `durable()` waiter whose record a turn made durable is answered even if the driver fails
  right after that turn; waiters the failure resolves still throw it.
- `Host::close_group(group, sequence, manifest)` throws `std::logic_error` when `sequence` is
  below the group's last acknowledged record, the log's durable sequence or the table's earlier
  `base`, and writes nothing: the forget would drop the records after it. `Journal::close` always
  passes its last record and is unaffected.
- `TurnDriver::run` throws `std::logic_error` before it holds the driver when its loop's scheduler
  declares no `post_call`, where `wake()` reaches it, so a wake is never refused while `run()`
  serves. A `wake()` from another thread needs that `post_call` to be thread-safe (task's
  `asio_scheduler` and `blocking_scheduler`; not `inline_scheduler`).
- `TurnDriver::forget` (behind `Host::close_group`) fails every `durable()` waiter of the group
  with the new `group_closed`, whose record is never written, and retires the group's sequences
  through its durable sequence + 1 and every waited one (`TurnDriver::retired`): a `durable()` at
  or below them fails with `group_closed`, `stage()` refuses a record there, and `Journal` reopens
  the group after them. A close with a sealed open record in flight no longer acknowledges it
  at the reopen.

## 2026-11-16

### Added

- `TurnDriver::seal(group, fn, owner)`: a group's sealer, `fn(room, first)`, returns at most one
  record per turn, its open record at the group's last staged sequence + 1, called after the
  turn's pending records and before encoding, so every group's record shares the turn's one write
  and data barrier. Registering again replaces it; `unseal(group, owner)`, from any thread,
  removes it only for its owner and returns once it is not running and never will be. `wake()`, from any thread, asks for a turn when an open record takes its first
  transaction; sealers run under no driver lock. The first
  sealed record of a turn may fill an empty segment; later ones share `segment_bytes / 2`, and a
  sealer the budget leaves out is called first next turn. A record out of sequence or past its
  budget fails the turn. A `durable()` waiter above a sealed group's staged sequence asks for a
  turn, so `idle()` is false while one is owed. `forget(group)` unregisters the sealer. No format
  change. `TurnLog::options()` and the turn bound (`turn_log_detail::turn_bound`, `turn_room`) are
  new too. [docs/mechanisms/turn-seal.md](docs/mechanisms/turn-seal.md) has the contract.

- `TurnRecord::covers`: a checkpoint's covered sequence, carried by every checkpoint record.
  `TurnLog::stage` and `append` refuse a checkpoint that covers less than the record before it,
  which it would drop when it lands; 0 (the default) covers nothing, so only a group's first
  record may leave it unset. Not stored, so no format change. `Journal` sets it on each
  checkpoint it stages; a caller building checkpoint records itself must set it too.

### Changed

- `commit()` with nothing pending calls the sealers and writes what they return; it throws "no
  records to write" only when nothing was pending, owed, or sealed.

## 2026-11-02

### Changed

- Pins completion at `576618d`, its `main` head, where
  `AsioCompletionDriver` returns `task::task<void>`. journal's headers and tests do not use the
  driver, and `completion::completion` is unchanged: no API of journal changes.
- Pins completion at `e2c6474`, its head, which moves completion's own metrics and allocators
  pins to their heads (docs-only changes past the previous pins).

## 2026-11-01

### Changed

- The README follows the family README standard: the description as its first sentence,
  Quick start before Installation (one program that creates, appends and recovers), a
  pinned FetchContent tag, and "Not for" limits. The notes on `grow_replacement` and on
  shared reservation accounting move to `ARCHITECTURE.md`. The Highlights no longer quote
  the 64 ms checkpoint publication sample, a single October measurement of an earlier
  revision that `docs/MEASUREMENTS.md` keeps.

### Removed

- The README diagram (`docs/journal.d2`, `docs/journal.svg`), an 811 x 851 layer list of
  `Store`, the two backends and completion I/O that the pitch states in one sentence.

## 2026-10-31

### Changed

- allocators is pinned at `2fc537f`.

## Before 2026-10-31

### Added

- `Store::grow_replacement(id, minimum_bundle_cap)` and `Admission::grow_replacement`
  raise an existing protected checkpoint reservation without I/O, keeping the same permit,
  ticket and replacement identity. Durable settlement and uncertain-I/O fencing are
  unchanged.

### Changed

- Checked resource arithmetic and the committed and reserved counters moved to
  `allocators::resources`. The shared aliases keep their C++ source names, but their
  canonical type identities and some internal object layouts changed: rebuild C++
  dependents together and do not mix precompiled objects from before and after the move.
  No disk format or I/O backend changed.
- CRC-32C moved to [crc32c](https://github.com/Kronuz/crc32c): `journal::crc32c` forwards
  to `crc32c::crc32c` and `journal::Checksum` is its `Crc32c`. Persisted bytes are
  unchanged; `test/fixtures/crc32c` holds a journal directory and a turn log written by the
  earlier byte-table CRC, and they keep verifying.
