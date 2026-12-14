> Status: CURRENT (2026-12-14) how the owned journal's append becomes durable and how recovery
> finds its end: `AppendMutation` (`include/journal/mutation.h`), `Journal::start_append` and
> `Journal::recover` (`journal.h`).
> Consumers: Xapiand's cluster found waits on one put (Xapiand msg-913); consensus and Detent
> through the pin chain.
> Format: the owned journal's manifest no longer names its batches, and a batch header's CRC
> covers its offset; greenfield (D43), no reader for the older layout.

# The owned append: one barrier

An owned journal (`Journal(std::shared_ptr<IO>)`, no host) keeps one data file per generation:
a file header, then batches back to back, each a 24-byte header (magic, payload length, sequence,
payload CRC-32C, header CRC-32C) and its payload. The header's CRC covers its 20 bytes of fields,
the data file header's CRC and the batch's offset in the file, none of them stored again: a header
verifies only in its own file, at the offset its append wrote it. The manifest names the
generation and its checkpoint; a create and a checkpoint publish it. An append writes a batch and
syncs it once: that barrier is the append's durability point, and recovery finds the log's end by
reading batches until one does not verify.

## The barriers

| | Before | After |
|---|---|---|
| The batch | header and payload writes, `Sync` (`IO::sync_files`) | the same writes, `SyncData` (`IO::sync_data_files`) |
| The manifest | create `manifest.pending-…`, write it, `OrderFiles`, rename over `manifest`, `DirectorySync` | none |
| Device calls, macOS full | `F_FULLFSYNC` three times: the data file, the ordering point, the directory | `F_FULLFSYNC` once |
| Device calls, macOS plain | `fsync` the data file; `fsync` the manifest and `F_BARRIERFSYNC`; `fsync` the directory | `F_BARRIERFSYNC` once |
| Linux | `fsync` the data file and the manifest, and the directory twice | `fdatasync` once |
| faultfs mutations after the writes | the sync; the manifest's create, write, ordering point, rename and directory sync | the sync |

The barrier is `File::sync_data`, the turn log's barrier: completion's `sync_call` makes it
`F_FULLFSYNC` in full mode (durable), `F_BARRIERFSYNC` in macOS plain mode (pushed to the drive's
cache, and ordered ahead of every later write, D198), and `fdatasync` on Linux, which syncs the
size an append grows. The data file's name is durable before its first append: the create and a
checkpoint sync it and the directory before the manifest that names it.

A shared journal's append is already one barrier: its batch is a record of the loop's turn, durable
at the turn's barrier ([record-order](record-order.md), L1), with no manifest. It does not change.

## Recovery: a batch is accepted only whole

The owned manifest's frontier is its generation's start: `offset` the file header's size,
`sequence` the generation's base. Recovery reads the data file from there:

1. A batch is **whole** when its 24 header bytes are in the file, its magic is the batch magic,
   its header's CRC verifies at its offset, its payload is in the file and its payload's CRC
   verifies. Recovery replays each whole batch in order.
2. A header that verifies with another sequence than the previous batch's plus one, or a length
   past the journal's batch bound, is `Corruption`: an append wrote it there, so no crash left it.
3. The first batch that is not whole ends the log, unless **a later header verifies**: recovery
   reads the rest of the file, and a batch header that verifies at its own offset anywhere past the
   end's start is `Corruption`, with nothing truncated. An append writes only after the previous
   append's barrier returned, so a header written later proves the batch at the end was durable
   whole (the turn log's rule 6, [turn-log-damage](turn-log-damage.md)). The offset in the CRC
   keeps a payload that holds journal bytes from faking one: a copied header verifies only where
   it was first written.
4. Otherwise the rest is the torn tail of the append in flight: recovery reports it, never
   silently (D213), and leaves it in the file (D216): the recovered frontier's `truncated`
   (`Truncation`) holds the tail's bytes and the batches among them whose header verified, at most
   one (a torn or damaged batch; zero when only zeros or a header's prefix were there). The
   session's first append cuts it ("The first append"), so every recovery until the session's
   first append starts reports the same tail, a killed recovery included, with two exceptions: a
   checkpoint published before any append starts a new generation, and the next recovery reports
   zero; and a tail on pages a failed barrier kept clean never reaches the disk, so after a power
   cut the next recovery reports what the disk kept of it (R16). A first append that made its
   cut and then died loses the report ("The first append"). A clean reopen reports zero. Every
   later frontier of the session keeps the report; a create and a shared group report zero (a
   group's batches are in the host's turn log).
5. Recovery ends with the data file's `SyncData`: the batch a killed process wrote and never
   synced is read back whole and replayed, so it reaches the device before the consumer acts on
   it ([recovery-sync](recovery-sync.md)). Then the directory sync seals a manifest a dead
   process renamed (O3), and a device flush (`IO::flush_device`, `F_FULLFSYNC` on macOS in either
   mode, D218) makes all of it durable: in plain mode the `SyncData` and the directory sync only
   order, and a power cut could otherwise keep an older ordering point, such as a failed
   barrier's that a fence cut since, in place of what the recovery returned and the appends
   acknowledged after it. So in both modes every batch a recovery returns survives a later power
   cut.
6. Before that `SyncData`, recovery **writes the last batch it kept again**, header and payload at
   its offset, from the bytes it read (D217), so what it returns is durable when it returns, a
   batch a failed barrier left on pages readable, clean and never written included ("A failed
   barrier"). A consumer that treats every recovered entry as durable, such as
   a consensus follower reporting its last index, can then rely on it. Recovery cuts nothing: the
   tail stays for the first append. The rewrite writes the bytes the file already holds, so under
   the whole-sector assumption below a sector it tears holds them old or new, which are the same:
   a crash during it leaves the file as it was.

What a cut can leave, in each mode. The table assumes the device writes a 512-byte sector whole,
old or new, as faultfs models it: an append's first write rewrites the sector that holds the
previous batch's tail, and a device that tears inside a sector damages that acknowledged batch,
which then reads as the torn tail (reported, then cut, or `Corruption` if a later header
survives).

| Cut | What the file holds after the last whole batch | Recovery |
|---|---|---|
| Before the batch's write | nothing | the batches before it |
| During the write, or after it and before the barrier returned | any prefix of the batch's sectors, each old or new | the batch if every sector reached the disk, else the batches before it, the tail reported |
| After the barrier returned | the whole batch: full mode and Linux | the batch |
| After the barrier returned, macOS plain | the batch, or none of it and nothing after it: the barrier orders but does not persist | every batch the session's recovery returned and a prefix of the batches acknowledged since, as for every plain-mode record ([sync-mode](sync-mode.md), "What survives") |

The rule cannot tell damage confined to the last batch from a torn append, nor a file cut short
at or before the last batch from a crash before it: nothing is written after either to testify.
Recovery reads both as the torn tail and reports them, and the first append cuts them, where the
manifest's frontier made both `Corruption` before. That is the price of the one barrier, and the turn log
pays the same for its last turn. A damaged byte, header or payload, before the last batch whose
header reached the disk is still `Corruption`, and so are the manifest's and the data file
header's. Damage followed only by batches whose headers were lost reads as the tail: with the
second of three batches damaged and the third's header lost, recovery returns the first and
reports both cut.

## The first append

Recovery leaves the cut to the session's first owned append (D216): when recovery reported a
tail, the append truncates the data file to the end of the last whole batch and syncs the cut
(`File::truncate`, then `SyncData`), synchronously, in `Journal::start_append`, before its first
write (D218; completion has no truncate primitive, and it runs once per session, only after a
crash left a tail). So that append takes two barriers, the cut's and its own, and every other
append one. The cut's barrier is what keeps the torn batch dead: its header and first sectors are
durable (recovery's device flush), and an append that wrote over them before its cut was durable
could, when its payload extends the torn batch's (a follower resending the same entries), have a
power cut keep the old header with new sectors completing its payload, bringing back whole a
batch recovery reported torn (review R12; probe 261214-130409-ac9b6d: 62 of 600 power losses in
full mode, 18 of 600 in plain, 0 of 600 with the cut synced first). Once the cut is durable (full
mode and Linux), the bytes past the batches read back as the new batch's sectors or zeros; in
plain mode the cut's barrier orders it ahead of the batch's writes, so a power cut keeps them only
with the cut. The batches recovery returned are already durable (its rewrite and device flush), so
nothing else is synced. A checkpoint published before any append starts a new generation: nothing
is left to cut, and the next recovery reports nothing. A cut, or its sync, that fails fences the store as any failed append does.

What the next recovery returns, with B the whole batches recovery R1 returned, X the torn batch it
reported (1,024 bytes, its header and half its payload durable) and t-3 the first append's batch,
whose payload extends X's or does not (the same values either way; "killed" keeps the page cache,
"power" is a power loss):

| R1 | Crash point | Killed: returns / reports | Power, full mode | Power, macOS plain |
|---|---|---|---|---|
| X reported | before the cut | B / X's tail | B / X's tail | B / X's tail |
| X reported | after the cut, before its sync | B / nothing | B; past it, X's sectors or zeros (the cut, at a size between) | the same |
| X reported | after the cut's sync, before t-3's writes | B / nothing | B / nothing | B; past it, nothing, or X's sectors or zeros at a size between (the cut ordered, not persisted) |
| X reported | t-3's header written, not its payload (or a write torn) | B / the header: 24 bytes, 1 batch | B; past it, t-3's sectors or zeros | the same, or X's sectors or zeros and nothing of t-3 |
| X reported | after t-3's writes, before its barrier | B and t-3 / nothing | B, or B and t-3; never X whole | the same |
| X reported | after t-3's barrier returned | B and t-3 / nothing | B and t-3 | B, or B and t-3 |
| no tail | before t-3's writes | B / nothing | B / nothing | B / nothing |
| no tail | t-3's header written, not its payload | B / the header | B | B |
| no tail | after t-3's writes, before its barrier | B and t-3 / nothing | B, or B and t-3 | the same |
| no tail | after t-3's barrier returned | B and t-3 / nothing | B and t-3 | B, or B and t-3 |

A reader-only open, or a recovery killed or cut by power after any of its mutations (its
rewrite's two writes, its two syncs, its device flush), leaves the next recovery B and the same
tail. The report survives until the session's first append starts: once that append made its
cut, a crash loses a report already returned to the opener (D216 accepts it). A tail that lay on
pages a failed barrier kept clean (Linux's writeback error, "A failed barrier") never reaches the
disk, since recovery rewrites only its last whole batch: after a power cut with no append between,
the next recovery reports what the disk kept of it, the same batches (review R16).

## A failed barrier

An append whose barrier fails (`EIO`, before or after the call ran) throws and is not
acknowledged, and the journal and its store are fenced: every later append is refused, writing
nothing, until the store is reopened by a recovery (D214). The caller treats the error as an
unknown outcome. No acknowledged batch is lost after it (D215), by two pieces:

1. **The fence discards the append.** When an owned append ends unacknowledged (its barrier or a
   write failed, or the journal was fenced while it was pending), the fence truncates the data
   file to the last acknowledged batch's end and makes that durable with `SyncData`, once none of
   the append's primitives is in flight (a write in flight lands first; the fence after its
   completion cuts it). `Journal::fence_storage` does it, so `Store::append`,
   `Store::begin_append`, `Journal::append_batch` and `finish_append` all reach it. It is best
   effort: a failure there, or a process killed before it, leaves the bytes to piece 2.
2. **Recovery writes the last batch again.** A recovery rewrites the last whole batch it kept,
   header and payload, at its offset, and makes it durable with its `SyncData` before it returns
   (Recovery, step 6; D217). On Linux a failed `fdatasync` leaves the batch's pages readable,
   clean and never written (faultfs's `keep`), and reports the error once: a same-boot recovery
   then reads the batch back whole and, without the rewrite, its own `fdatasync` would return 0
   without writing them, returning a batch a power cut then takes away. Rewritten, they are dirty
   again and the barrier writes them. Only the last batch can be in that state: a failed barrier
   fences the journal, and a failed recovery barrier fails the recovery, so every batch before the
   last had a barrier that returned.

Without piece 2, a recovery could return a batch a power cut then loses, and the next
acknowledged append would make durable only the pages it writes; a replayed batch spanning pages
it does not write stays off the media, and a power loss then leaves damage before a whole batch,
`Corruption`, losing the batches acknowledged after the reopen.

What recovery returns, per barrier outcome and crash point, with t-1 acknowledged and t-2 the
batch whose barrier ran (full mode and Linux; in macOS plain mode a power loss before the next
recovery may also keep less, or a state the kill left, the fenced t-2 included, sync-mode.md; once
a recovery returned, its device flush makes what it returned durable in both modes, D218):

| Barrier | Pages of t-2 after it | Killed before the fence's truncate: same-boot recovery / power loss | After the truncate, before its sync | After the fence |
|---|---|---|---|---|
| Succeeded (acknowledged) | durable | {t-1, t-2} / {t-1, t-2} | no fence | no fence |
| Failed before its effect, bytes dropped (faultfs's default) | reads see the durable bytes | {t-1} / {t-1} | {t-1} / {t-1} | {t-1} / {t-1} |
| Failed before its effect, pages kept clean (Linux's writeback error) | readable, clean, not durable | {t-1, t-2}, rewritten and synced by that recovery / {t-1} | {t-1} / {t-1} | {t-1} / {t-1} |
| Ran, then failed | durable | {t-1, t-2} / {t-1, t-2} | {t-1} / {t-1} or {t-1, t-2} | {t-1} / {t-1} |

A kill during the append's writes, before the barrier, leaves t-2 dirty or torn: the same-boot
recovery replays it whole (and its barrier makes it durable) or reports it as the tail, and a
power loss keeps it or not. A power cut during the same-boot recovery recovers what the kill's
power loss would, or what that recovery returned: its rewrite writes the bytes it read, so a
sector it tears holds them old or new. A kill during it leaves the page cache as it was, and the
next recovery returns the same. Once a recovery returned, a power loss keeps what it returned,
in both modes, and every append acknowledged after it (in plain mode, a prefix of them).

A same-boot recovery whose own barrier, or rewrite, fails throws (`EIO`), so it returns nothing
and t-2 stays unacknowledged. If the barrier ran, it wrote the rewritten t-2, and the next
recovery returns {t-1, t-2}; if the failure kept the pages clean, or the rewrite failed, the next
recovery replays t-2 from the page cache and rewrites it; if the failure dropped them, it returns
{t-1}, the outcome D214 allows an unacknowledged batch. A first append that fails fences like any
failed append; what the recovery before it returned is durable.

The scan reads the tail once: after a crash, the append in flight (at most the batch bound); after
a clean close, nothing. Each offset costs a 4-byte magic compare, and a CRC only where the magic
matches. Recovery writes the last batch again, at most the batch bound, under the `SyncData` it
already makes, and ends on one device flush (D218): in macOS plain mode the open's one
`F_FULLFSYNC`, about 20 ms on this host by the full-mode put below; in full mode and on Linux,
where the `SyncData` already persists, a second flush (`F_FULLFSYNC` on `owner.lock`, Linux
`syncfs`), since completion's `IO` does not say its mode (not measured). The session's first
append after a reported tail pays a truncate and the cut's barrier, run synchronously in
`start_append` (on the asynchronous path too, once per session after a crash); every other append
one barrier. On copy-on-write storage (APFS with snapshots, btrfs, ZFS) the rewrite allocates, so
on a full disk the open fails with `ENOSPC`, closed: it returns nothing, and a reader cannot open
the journal until space is freed. A failed append pays one truncate and
one `SyncData`, run synchronously by the fence on the failure path (`fence_storage`, also from
`StoreAppend`'s completion), so in full mode one blocking `F_FULLFSYNC` there.

## The record order

The rows of [record-order](record-order.md) this changes:

| # | Record | Names | Before | After |
|---|---|---|---|---|
| O1 | A manifest, by create or checkpoint | its bytes; the generation file, the artifacts; the create's, the lock | also by append, naming the data file's batches | by create and checkpoint only; it names the generation's start, not its batches |
| O3 | The open's seal of what it read | what a dead process renamed, and a batch it wrote and never synced | `sync_directory`; the data file truncated and synced after a tail | the last batch kept written again in place (step 6), the data file's `SyncData` always (step 5), then `sync_directory`, then a device flush (D218); no truncate |
| O4 | A batch (`AppendMutation`, new row) | itself, and the batches before it | (the manifest of O1 named it) | its writes, then the barrier; recovery accepts it only whole. A session's first append first cuts the tail recovery reported and syncs the cut (D218). Safe: full mode and Linux make it durable at the barrier; macOS plain orders it ahead of the next append, so a cut keeps what the last recovery returned and a prefix of the batches after it |

## Tests

- `journal_record_order_owned_append_{plain,full}` (`test/record_order_test.cc`): an owned journal
  with a checkpoint and a batch appends an empty batch, a 3,000-byte batch that spans sectors and
  a small one, cut after each mutation under the twelve crash draws. Recovery returns, by value,
  the checkpoint and a prefix of the batches: in full mode every acknowledged batch and at most the
  one in flight; in plain mode any prefix up to the one in flight; never a torn batch. An append
  after the recovery then recovers in place. The uncut run checks that the appends leave the
  manifest's bytes as the checkpoint wrote them.
- `journal_record_order_owned_barrier_{plain,full}`: each append, through `Store::append`,
  `Journal::append_batch` and `begin_append` driven state by state, adds exactly one sync to
  faultfs's counters (`filesystem::syncs()`, `operations(op::sync)`) and no mutation but its
  writes, the session's first `Journal::append_batch` after the recovery included; in full mode a
  crash that keeps only durable state then recovers every batch. After a recovery that reported a
  torn tail, through each of `Store::append`, `Store::begin_append`, `Journal::append_batch` and
  `Journal::begin_append`: the first append adds exactly two syncs and one truncate (the cut, its
  sync, its writes, its barrier), the next one sync (D218, A3).
- `journal_record_order_owned_tail_{plain,full}`: images of the tail rule. A third batch's payload
  half or last byte unwritten, its header half unwritten, its header alone, zeros, and a torn
  batch whose payload holds the first batch's bytes: each recovers the two whole batches, leaves
  the file's bytes as they were, and a second recovery reports the same; the first append cuts the
  tail (the file ends at its batch) and the next recovery returns it in place. A damaged second
  batch with the third after it is `Corruption` and changes nothing; the same damage with nothing
  after it reads as the tail, and so does damage before a lost header (t-2 damaged, t-3's header
  zeroed: `{t-1}`, 2,048 bytes and 1 batch reported). Each image checks the reported `Truncation`
  by value, and the clean reopen after an append reports zero.
- `journal_record_order_owned_killed_report_{plain,full}` ("The first append"'s table, D216's
  fails-without): on the torn image above, a reader-only open makes five mutations, the last
  batch's two writes again, its two syncs and the device flush, with no truncate and the file's
  bytes unchanged; a
  recovery killed after each of them leaves the next the same report, 1,024 bytes and 1 batch,
  and so does one cut by power at each under the twelve draws; the first append is five mutations
  (the cut, its sync, the batch's two writes and barrier), and killed after each, the next recovery's
  batches and report are checked by value per point; cut by power at each under the twelve
  draws, recovery returns the whole batches or the batch too (only the batch once acknowledged,
  in full mode), and an append after it recovers in place.
- `journal_record_order_owned_first_append_{plain,full}` ("The first append"'s table, cell by cell;
  R12's fails-without, the review's probe `review4_reported_batch_returns` made a check): R1
  reports X (the torn image above) or no tail; t-3, 10,000 bytes, extends X's payload or does not.
  The uncut first append's mutations and syncs (five and two after X, three and one without);
  killed after each mutation, the next recovery's batches and report by value; cut by power
  there under 240 seeds (the twelve draws in turn): R1's batches always, X never whole, t-3 only
  once written (in full mode always once acknowledged), and the bytes past R1's batches sector by
  sector as the table says (X's before the cut, X's or zeros before its sync, nothing once it is
  synced and before t-3's writes, then t-3's or zeros; in plain mode also X's or zeros and nothing
  of t-3 while the cut's epoch is lost), the report those bytes make (their
  size, and a batch if a header verifies there; nothing with t-3), then an append after it
  recovering in place. Then the cut failing (before or after its effect) and its sync failing
  (bytes dropped, pages kept clean, after it ran), through `Store::append`,
  `Store::begin_append`, `Journal::append_batch` and `Journal::begin_append`: the append throws
  `EIO` before any write and fences, and a later one is refused with no mutation; a power loss
  right after returns R1's batches; the same-boot recovery returns them and reports the tail (the
  cut undone) or nothing, by value, and a power loss keeps both; an append after it survives a
  power loss.
- `journal_record_order_owned_failed_barrier_{plain,full}`: the failed-barrier table, row by row,
  for a 3-byte `t-2` and a 10,000-byte one that spans pages the next append never writes. Per
  barrier outcome (succeeded; failed with its bytes dropped, its pages kept clean, or after it
  ran), t-2 appended in the session that created the journal and acknowledged t-1: the whole
  append (a failed one is its writes, the barrier, the fence's truncate and sync, the data file at
  t-1's end, the store fenced and a later append refused with no mutation); then the process
  killed after each mutation of the append and its fence, and from each kill, by value: a power
  loss under the twelve draws; the same-boot reopen (what the page cache holds) and its first
  append, the power cut after each of their mutations (the reopen's rewrite of the batch kept
  included) under every draw, each recovering what the kill's power loss would
  or what was acknowledged, then appending in place; and the reopen killed after each of its
  mutations, a second reopen returning the same and an append after it surviving a power loss.
  In plain mode too, once the reopen returned, a power loss keeps what it returned (the append
  after it, or not): never the batch the fence cut (review R13, D218).
- `journal_record_order_owned_recovery_fails_{plain,full}`: t-2's barrier fails with its pages
  kept clean in a reopened session and the process dies before the fence; then the same-boot
  recovery's barrier fails (pages kept clean, bytes dropped, or after it ran) or its rewrite does,
  or its first append's write or barrier fails. By value, for a 3-byte and a 10,000-byte t-2: the
  failure (`EIO`, and the store fenced at an append), the next recovery's batches (`{t-1}` only
  when the failure dropped the pages) and an empty `Truncation`, and an append after it surviving
  a power loss under the twelve draws (in plain mode, the recovery's batches, or with it).
- `journal_record_order_owned_returned_durable_{plain,full}` (D217's fails-without): what a
  recovery returns survives a power cut before any append. Per barrier outcome of t-2
  (succeeded; failed with its bytes dropped, its pages kept clean, or after it ran), appended in
  the session that created the journal or in a reopened one, 3 and 10,000 bytes, the process
  killed after each mutation of the append and its fence: a recovery R1, a power cut under the
  twelve draws, a recovery R2; R2 returns exactly R1's batches and report, in both modes (D218),
  so a batch R1 did not return, such as one a fence cut, never comes back.
- `journal_record_order_owned_fence_paths_{plain,full}`: every way an owned append ends
  unacknowledged, each with a 10,000-byte batch whose barrier fails with its pages kept clean:
  `Store::append`, `Store::begin_append`, `Journal::append_batch`, `begin_append` then
  `finish_append`, and a fence while the header's write is in flight (the write lands, and the
  fence after its completion cuts it) leave the data file at t-1's end and a same-boot reopen
  `{t-1}`; an append dropped unsettled leaves its bytes, and the reopen replays and rewrites them.
  Each then appends `t-3`, and a power loss keeps all of it in full mode, the reopen's batches
  with or without t-3 in plain.
- `journal_journal` (`corruption`): over two batches, every flipped byte of the manifest, the
  data file header and the first batch fails closed; every flipped byte of the last batch, and
  every truncation past the file header, recovers the whole batches before it, leaves the file as
  it was, and reports the tail's bytes and whether its batch's header verified, by value; a
  damaged second batch before a third whose header is lost recovers the first and reports both,
  and an append after it cuts them;
  `checkpoint_corruption` the same for a generation's one batch. `store_limits_and_pins`: a
  normal append is admitted exactly when the hard bytes leave its batch and header, and the entry
  limit never refuses it (it adds no name).
- `journal_completion`: the native queue runs the append as four writes and one `SyncData`, no
  composite operation; `journal_sync_seam`: an append makes one data barrier, and recovery one
  (its device flush is `IO::flush_device`, not a file sync).
- `journal_record_order_served_owned_{plain,full}`: an append killed after each mutation, then the
  restart's recover served and a power cut: the second restart serves what the first served.
- Mutants (`test/mutants.py`): `append-accepts-torn` (recovery skips the payload CRC),
  `damage-reads-as-tail` (no scan for a later header) and `header-unbound` (the header CRC without
  the offset), each killed by `owned_tail`; `recover-skips-barrier` (no `SyncData` at recovery's
  end), killed by `served_owned`; `recover-drops-report` (the truncation unreported), killed by
  `owned_tail`. `recover-at-manifest` reverts the recovery rule (recovery stops at the manifest's
  frontier and truncates the batches after it): `owned_append` fails at it, the rule's
  fails-without. `append-second-barrier` keeps the directory sync that published the manifest:
  `owned_barrier` fails at it, the one barrier's fails-without. D215's pieces: `fence-keeps-tail`
  (the fence truncates nothing), killed by `owned_failed_barrier`; `recover-skips-rewrite`
  (recovery does not write the last batch again), killed by `owned_returned_durable`, D217's
  fails-without; `fence-cuts-in-flight` (the fence cuts under a write in flight), killed by
  `owned_fence_paths`. D216: `cut-at-recovery` (recovery cuts the tail it reports) is killed by
  `owned_killed_report`, its fails-without; `append-skips-cut` (the first append writes over the
  tail without cutting it) by `owned_tail`. D218: `cut-skips-sync` (the first append writes before
  its cut is durable) is killed by `owned_first_append`, its fails-without (R12);
  `recover-skips-flush` (the owned recovery ends without the device flush) by
  `owned_failed_barrier` in plain mode (R13). `mutants.py` prints each run's whole output, and a run
  that hangs past 180 s fails the harness (exit 2), never counting as killed.

## Cost

`journal_bench plain|full --compare` (`bench/bench.cc`) appends 64 sequential batches through the
owned journal on `PosixIO`, then the same bytes through the raw loop: one write and one flush per
batch, no framing (in plain mode the raw flush is `fsync`, not a barrier). On this macOS host
(APFS), job 261214-003100-36c087 (exclusive) ran before (journal:c0e0e75) and after
(journal:bd74275) three times, interleaved, under one boot; each cell is the median of the three
runs' per-batch medians (p50) or p99s, in ms:

| One 256-byte put | Before p50 | After p50 | Before p99 | After p99 | Change in p50 |
|---|---|---|---|---|---|
| plain (runs) | 0.998 (1.037, 0.962, 0.998) | 0.268 (0.310, 0.242, 0.268) | 2.274 | 1.700 | -0.73 ms, 3.7 times faster |
| full (runs) | 62.98 (62.00, 62.98, 63.30) | 20.03 (20.03, 20.03, 20.85) | 98.50 | 21.93 | -42.95 ms, 3.1 times faster |

| Larger batches, p50 | Before | After |
|---|---|---|
| plain, 32 operations (8 KiB) | 1.173 | 0.636 |
| plain, 256 operations (64 KiB) | 1.093 | 0.530 |
| full, 32 operations | 62.93 | 20.98 |
| full, 256 operations | 63.02 | 21.06 |

The A/A noise: the raw loop is the same code in both builds, and its p50 over the six runs spans
0.038-0.047 ms plain and 20.05-20.93 ms full; the journal's own runs span 0.08 ms (plain) and
1.3 ms (full) within each arm. The plain change is about ten times the spread, the full change
about thirty. In full mode the append now costs what one `F_FULLFSYNC` costs: 20.03 ms against the
raw loop's 20.05-20.93, where it paid three (the data file, the manifest's ordering point, the
directory). A put makes one device cache flush instead of three. In plain mode it pays 0.23 ms
over the raw `fsync`: `F_BARRIERFSYNC`, the framing and the library's path, not separated here.
Xapiand's cluster found measured the put at 0.53 ms in plain mode before the change (job
261207-143746-fbaa2b, `write_until` and `append_batch`); this bench's before is 1.0 ms for its
64 sequential batches, of which the change removes 0.73 ms.
