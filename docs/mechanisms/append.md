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
   session's first append cuts it ("The first append"), so every recovery until an append
   succeeds reports the same tail, a killed recovery included. A clean reopen reports zero. Every
   later frontier of the session keeps the report; a create and a shared group report zero (a
   group's batches are in the host's turn log).
5. Recovery ends with the data file's `SyncData`: the batch a killed process wrote and never
   synced is read back whole and replayed, so it reaches the device (or, in plain mode, is ordered
   ahead of the next append) before the consumer acts on it ([recovery-sync](recovery-sync.md)).
   Then the directory sync seals a manifest a dead process renamed (O3). Recovery writes nothing:
   no write and no truncate, so an open that never appends (a reader, or a full disk) leaves the
   data file's bytes as it found them.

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
| After the barrier returned, macOS plain | the batch, or none of it and nothing after it: the barrier orders but does not persist | a prefix of the acknowledged batches, as for every plain-mode record ([sync-mode](sync-mode.md), "What survives") |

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

Recovery leaves two things to the session's first owned append (D216), which does them before its
batch, in `Journal::start_append` and `AppendMutation`:

1. **The cut.** When recovery reported a tail, the append truncates the data file to the end of
   the last whole batch, synchronously (`File::truncate`: completion has no truncate primitive,
   and it changes only the size), before its first write. Its barrier makes the cut durable with
   its batch: until then a power cut keeps the tail or not, and either reads back the same.
2. **The rewrite.** When recovery kept a batch past the generation's start, the append writes it
   again, header and payload at its offset, from the bytes recovery read (`detail::BatchRewrite`),
   then makes it durable with a `SyncData` of its own before its batch's first write ("A failed
   barrier", piece 2). The batch's writes wait for that barrier: written under one barrier with
   the rewrite, a power cut could keep the new batch and lose the rewrite's pages, damage before a
   whole batch, `Corruption`.

A checkpoint published before any append starts a new generation: nothing is left to cut or
rewrite. An append that fails here fences the store as any failed append does.

| Crash point (killed: the page cache kept; power: twelve draws) | The next recovery returns | It reports |
|---|---|---|
| A reader-only open, or a recovery killed after any mutation (its two syncs) | the whole batches | the same tail |
| The first append killed before its cut | the whole batches | the same tail |
| Killed after the cut, during the rewrite or after its barrier | the whole batches | nothing: a report already returned to the opener is lost |
| Killed after the batch's header, before its payload | the whole batches | the header: 24 bytes, 1 batch |
| Killed after the batch's writes, before its barrier | the whole batches and the batch | nothing |
| Power cut at any of those points | the whole batches, or with the batch (full mode: only once acknowledged) | what reached the disk |
| Power cut after the first append's barrier | the whole batches and the batch | nothing |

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
2. **The first append writes the last batch again.** The session's first append rewrites the last
   whole batch its recovery kept, header and payload, at its offset, and makes it durable on its
   own barrier before it writes its batch ("The first append"). On Linux a failed `fdatasync`
   leaves the batch's pages readable, clean and never written (faultfs's `keep`), and reports the
   error once: a same-boot recovery then reads the batch back whole and its own `fdatasync`
   returns 0 without writing them. Rewritten, they are dirty again and the barrier writes them,
   before any append is acknowledged. Only the last batch can be in that state: a failed barrier
   fences the journal, and a failed recovery barrier fails the recovery, so every batch before the
   last had a barrier that returned. Until that first append, a power loss may drop such a
   replayed batch, as it may any unacknowledged one (D214).

Without piece 2, the next acknowledged append would make durable only the pages it writes; a
replayed batch spanning pages it does not write stays off the media, and a power loss then leaves
damage before a whole batch, `Corruption`, losing the batches acknowledged after the reopen.

What recovery returns, per barrier outcome and crash point, with t-1 acknowledged and t-2 the
batch whose barrier ran (full mode and Linux; macOS plain mode keeps a prefix of what it ordered,
so any row's power loss may also keep less, or a state the kill left: sync-mode.md):

| Barrier | Pages of t-2 after it | Killed before the fence's truncate: same-boot recovery / power loss | After the truncate, before its sync | After the fence |
|---|---|---|---|---|
| Succeeded (acknowledged) | durable | {t-1, t-2} / {t-1, t-2} | no fence | no fence |
| Failed before its effect, bytes dropped (faultfs's default) | reads see the durable bytes | {t-1} / {t-1} | {t-1} / {t-1} | {t-1} / {t-1} |
| Failed before its effect, pages kept clean (Linux's writeback error) | readable, clean, not durable | {t-1, t-2}, rewritten and synced by the first append / {t-1} | {t-1} / {t-1} | {t-1} / {t-1} |
| Ran, then failed | durable | {t-1, t-2} / {t-1, t-2} | {t-1} / {t-1} or {t-1, t-2} | {t-1} / {t-1} |

A kill during the append's writes, before the barrier, leaves t-2 dirty or torn: the same-boot
recovery replays it whole (and its barrier makes it durable) or reports it as the tail, and a
power loss keeps it or not. A power cut during the same-boot recovery recovers what the kill's
power loss would, or what that recovery returned; a kill during it leaves the page cache as it
was, and the next recovery returns the same. Once a recovery returned, a power loss keeps what it
returned (but a t-2 replayed from pages kept clean, until the first append's rewrite reaches its
barrier), and every append acknowledged after it. A power cut during that rewrite keeps t-2 or
not: the rewrite writes the bytes recovery read, so a sector it tears holds them old or new, and
t-2 is whole or reads as the torn tail, with nothing after it until the rewrite's barrier returned.

A same-boot recovery whose own barrier fails throws (`EIO`), so it returns nothing and t-2 stays
unacknowledged. Recovery writes nothing, so its barrier never writes t-2's pages kept clean: if
the failure keeps them clean, the next recovery replays t-2 from the page cache; if it drops them,
or the barrier ran and then failed (the size reaches the disk, the pages do not), the next
recovery returns {t-1} and, after a full-mode sync that ran, reports t-2's extent, zeros, as the
tail (a plain-mode barrier persists no size).
Either is the outcome D214 allows an unacknowledged batch. A first append whose rewrite, or its
barrier, fails fences like any failed append; the next recovery replays t-2 from the page cache
and its first append rewrites it.

The scan reads the tail once: after a crash, the append in flight (at most the batch bound); after
a clean close, nothing. Each offset costs a 4-byte magic compare, and a CRC only where the magic
matches. Recovery writes nothing. The session's first append pays for the rest, once: the cut, a
truncate, when there was a tail; and the rewrite, the last batch's bytes again (at most the batch
bound) and one more `SyncData` (in full mode one more `F_FULLFSYNC`, about 20 ms here), when
recovery kept a batch; every later append pays one barrier. On copy-on-write storage (APFS with
snapshots, btrfs, ZFS) the rewrite allocates, so on a full disk that first append fails, with
`ENOSPC`, and fences: the open succeeds and serves reads. A failed append pays one truncate and
one `SyncData`, run synchronously by the fence on the failure path (`fence_storage`, also from
`StoreAppend`'s completion), so in full mode one blocking `F_FULLFSYNC` there.

## The record order

The rows of [record-order](record-order.md) this changes:

| # | Record | Names | Before | After |
|---|---|---|---|---|
| O1 | A manifest, by create or checkpoint | its bytes; the generation file, the artifacts; the create's, the lock | also by append, naming the data file's batches | by create and checkpoint only; it names the generation's start, not its batches |
| O3 | The open's seal of what it read | what a dead process renamed, and a batch it wrote and never synced | `sync_directory`; the data file truncated and synced after a tail | the data file's `SyncData` always (step 5), then `sync_directory`; no write, no truncate |
| O4 | A batch (`AppendMutation`, new row) | itself, and the batches before it | (the manifest of O1 named it) | its writes, then the barrier; recovery accepts it only whole. A session's first append first cuts the tail and writes the last batch kept again, under a `SyncData` of its own. Safe: full mode and Linux make it durable at the barrier; macOS plain orders it ahead of the next append, so a cut keeps a prefix |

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
  writes, except the session's first `Journal::append_batch` after the recovery, which adds two
  (its rewrite's barrier, then its own); in full mode a crash that keeps only durable state then
  recovers every batch.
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
  fails-without): on the torn image above, a reader-only open makes two mutations, its two syncs,
  with no write or truncate and the file's bytes unchanged; a recovery killed after each of them
  leaves the next the same report, 1,024 bytes and 1 batch; the first append is seven mutations
  (the cut, the rewrite's two writes and barrier, the batch's two writes and barrier), and killed
  after each, the next recovery's batches and report are checked by value per point; cut by power
  at each under the twelve draws, recovery returns the whole batches or the batch too (only the
  batch once acknowledged, in full mode), and an append after it recovers in place.
- `journal_record_order_owned_failed_barrier_{plain,full}`: the failed-barrier table, row by row,
  for a 3-byte `t-2` and a 10,000-byte one that spans pages the next append never writes. Per
  barrier outcome (succeeded; failed with its bytes dropped, its pages kept clean, or after it
  ran), t-2 appended in the session that created the journal and acknowledged t-1: the whole
  append (a failed one is its writes, the barrier, the fence's truncate and sync, the data file at
  t-1's end, the store fenced and a later append refused with no mutation); then the process
  killed after each mutation of the append and its fence, and from each kill, by value: a power
  loss under the twelve draws; the same-boot reopen (what the page cache holds) and its first
  append, the power cut after each of their mutations (that append's rewrite of the batch kept
  and its barrier included) under every draw, each recovering what the kill's power loss would
  or what was acknowledged, then appending in place; and the reopen killed after each of its
  mutations, a second reopen returning the same and an append after it surviving a power loss (a
  prefix in plain mode).
- `journal_record_order_owned_recovery_fails_{plain,full}`: t-2's barrier fails with its pages
  kept clean in a reopened session (its first append rewrote t-1) and the process dies before the
  fence; then the same-boot recovery's barrier fails (pages kept clean, bytes dropped, or after it
  ran), or its first append's rewrite write or rewrite barrier fails. By value, for a 3-byte and a
  10,000-byte t-2: the failure (`EIO`, and the store fenced at an append), the next recovery's
  batches and `Truncation` (`{t-1}` and, in full mode, t-2's extent of zeros reported after a sync that ran),
  and an append after it surviving a power loss under the twelve draws (a prefix in plain mode).
- `journal_record_order_owned_fence_paths_{plain,full}`: every way an owned append ends
  unacknowledged, each with a 10,000-byte batch whose barrier fails with its pages kept clean:
  `Store::append`, `Store::begin_append`, `Journal::append_batch`, `begin_append` then
  `finish_append`, and a fence while the header's write is in flight (the write lands, and the
  fence after its completion cuts it) leave the data file at t-1's end and a same-boot reopen
  `{t-1}`; an append dropped unsettled leaves its bytes, the reopen replays them and its first
  append rewrites them.
  Each then appends `t-3`, and a power loss keeps all of it in full mode, a prefix in plain.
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
  composite operation; `journal_sync_seam`: an append makes one data barrier, and recovery one.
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
  (the fence truncates nothing) and `append-skips-rewrite` (the first append does not write the
  last batch again), each killed by `owned_failed_barrier`; `fence-cuts-in-flight` (the fence cuts
  under a write in flight), killed by `owned_fence_paths`. D216: `cut-at-recovery` (recovery cuts
  the tail it reports, as before D216) is killed by `owned_killed_report`, its fails-without;
  `append-skips-cut` (the first append writes over the tail without cutting it) by `owned_tail`;
  `rewrite-skips-barrier` (the batch written before the rewrite's barrier) by
  `owned_failed_barrier`; `recover-rewrites` (recovery writes the last batch again before its
  barrier, as D215 did) by `owned_recovery_fails`. `mutants.py` prints each run's whole output, and a run that hangs past
  180 s fails the harness (exit 2), never counting as killed.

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
