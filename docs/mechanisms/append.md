> Status: CURRENT (2026-12-09) how the owned journal's append becomes durable and how recovery
> finds its end: `AppendMutation` (`include/journal/mutation.h`), `Journal::start_append` and
> `Journal::recover` (`journal.h`).
> Consumers: Xapiand's cluster found waits on one put (Xapiand msg-913); consensus and Detent
> through the pin chain.
> Format: the owned journal's manifest no longer names its batches; greenfield (D43), no reader
> for the older layout.

# The owned append: one barrier

An owned journal (`Journal(std::shared_ptr<IO>)`, no host) keeps one data file per generation:
a file header, then batches back to back, each a 24-byte header (magic, payload length, sequence,
payload CRC-32C, header CRC-32C) and its payload. The manifest names the generation and its
checkpoint; a create and a checkpoint publish it. An append writes a batch and syncs it once:
that barrier is the append's durability point, and recovery finds the log's end by reading
batches until one does not verify.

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

1. A batch is **whole** when its 24 header bytes are in the file, the header's CRC verifies, its
   magic is the batch magic, its sequence is the previous batch's plus one, its length is within
   the journal's batch bound and the file, and its payload's CRC verifies. Recovery replays each
   whole batch in order.
2. The first batch that is not whole ends the log: recovery truncates the file there.
3. **Damage, not a tail:** when that batch's header verifies, so its extent is known, and a whole
   batch with the next sequence begins where it ends, recovery throws `Corruption` and truncates
   nothing. An append writes only after the previous append's barrier returned, so a whole later
   batch proves the earlier one was durable (the turn log's rule 6,
   [turn-log-damage](turn-log-damage.md)). The check reads at that one offset, never inside a
   payload, so a payload holding journal bytes cannot fake it.
4. Recovery ends with the data file's `SyncData`, after the truncation if any: the batch a killed
   process wrote and never synced is read back whole and replayed, so it reaches the device (or,
   in plain mode, is ordered ahead of the next append) before the consumer acts on it
   ([recovery-sync](recovery-sync.md)), and a dropped truncation never leaves a torn tail after
   the next append. Then the directory sync seals a manifest a dead process renamed (O3).

What a cut can leave, in each mode:

| Cut | What the file holds after the last whole batch | Recovery |
|---|---|---|
| Before the batch's write | nothing | the batches before it |
| During the write, or after it and before the barrier returned | any prefix of the batch's sectors, each old or new | the batch if every sector reached the disk, else truncated |
| After the barrier returned | the whole batch: full mode and Linux | the batch |
| After the barrier returned, macOS plain | the batch, or none of it and nothing after it: the barrier orders but does not persist | a prefix of the acknowledged batches, as for every plain-mode record ([sync-mode](sync-mode.md), "What survives") |

The rule cannot tell a damaged last batch, or a damaged header, from a torn one: neither has a
whole batch after it at a known offset. Recovery truncates either, where the manifest's frontier
made both `Corruption` before. That is the price of the one barrier; the turn log pays the same for
its last turn. Damage anywhere before the last batch, in a payload, is still `Corruption`.

## The record order

The rows of [record-order](record-order.md) this changes:

| # | Record | Names | Before | After |
|---|---|---|---|---|
| O1 | A manifest, by create or checkpoint | its bytes; the generation file, the artifacts; the create's, the lock | also by append, naming the data file's batches | by create and checkpoint only; it names the generation's start, not its batches |
| O3 | The open's seal of what it read | what a dead process renamed, and a batch it wrote and never synced | `sync_directory`; the data file synced only after a truncation | the data file's `SyncData` always (step 4), then `sync_directory` |
| O4 | A batch (`AppendMutation`, new row) | itself, and the batches before it | (the manifest of O1 named it) | its writes, then the barrier; recovery accepts it only whole. Safe: full mode and Linux make it durable at the barrier; macOS plain orders it ahead of the next append, so a cut keeps a prefix |

## Tests

- `journal_record_order_owned_append_{plain,full}` (`test/record_order_test.cc`): an owned journal
  with a checkpoint and a batch appends an empty batch, a 3,000-byte batch that spans sectors and
  a small one, cut after each mutation under the twelve crash draws. Recovery returns, by value,
  the checkpoint and a prefix of the batches: in full mode every acknowledged batch and at most the
  one in flight; in plain mode any prefix up to the one in flight; never a torn batch. An append
  after the recovery then recovers in place. The uncut run checks that the appends leave the
  manifest's bytes as the checkpoint wrote them.
- `journal_record_order_owned_barrier_{plain,full}`: each append, through `Journal::append_batch`,
  `Store::append` and a completion-driven `begin_append`, adds exactly one sync to faultfs's
  counter (`filesystem::syncs()`) and no other mutation than its writes.
- `journal_record_order_served_owned_{plain,full}`: an append killed after each mutation, then the
  restart's recover served and a power cut: the second restart serves what the first served.
- Mutants (`test/mutants.py`): `append-accepts-torn` (recovery skips the payload CRC) and
  `recover-skips-barrier` (no `SyncData` at recovery's end), each killed by the sweeps above.

## Cost

Measured in A4; filled in with the jobs.
