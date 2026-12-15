> Status: CURRENT (2026-12-08) what a restart after a process kill reads that the dead process
> never made durable, and what makes it durable before a recovered group serves: `Host::open`
> (`include/journal/host.h`), the `TurnLog` constructor (`turn_log.h`) and the owned journal's
> recover (`journal.h`).
> Consumers: every journal consumer; strata's re-found found the hazard (strata job
> 261208-073236-710122 at journal:a2f10bf).
> Format: none changes.

# Recovery sync

A process kill keeps every byte the process wrote, synced or not: the page cache outlives the
process. The next process's recovery reads those bytes as a power cut never would, so before a
recovered group serves, what recovery read must reach the device, or a later power cut drops a
record the group already served. A database syncs its files after a crash for the same reason.

## What a kill leaves unsynced, and what makes it durable

The journal syncs every file a record names before the record ([record-order](record-order.md),
order 1), and one turn is in flight at a time. So a dead process leaves exactly two kinds of state
no sync reached:

| Left unsynced | Read by | Made durable by | Row |
|---|---|---|---|
| The turn in flight: its write returned, its barrier did not. A turn never crosses a segment, so its bytes are in one segment, the one holding the newest epoch's last item | `TurnLog::recover`, which keeps the turn when it reads back whole | The `TurnLog` constructor's ordering point over that segment, before the open record; then the new segment's `sync_file` and `sync_directory` and the open record's barrier | L7 |
| Namespace changes after the last directory sync: a table commit's renames, a segment's recycle, a delete's or a reclaim's removals | `Host::open`'s scan, `read_table`, the turn log's scan | `Host::open`'s first ordering point, then the open's directory syncs: the new segment's preallocation (`sync_file`, `sync_directory`), and a closed group's reopen commit | T13 |
| An owned journal's manifest rename | the owned `recover` | its `sync_directory` before `recover` returns (a consumer acts on what `replay` and `restore` passed only after) | O3 |
| An owned journal's append in flight: its write returned, its barrier did not or failed | the owned `recover`, which replays the batch when it reads back whole ([append](append.md)) | the data file's `SyncData`, before that `sync_directory`; the last batch kept written again before it, so a batch replayed from pages a failed barrier kept clean is durable when `recover` returns (append.md, "A failed barrier", D217); then a device flush, so plain mode's syncs, which only order, persist too (D218) | O3, O4 |

A table shard's, an artifact's or an owned manifest's bytes are never in this list: each is
ordered or synced before the rename or the record that makes recovery read it (T3, L3, O1), so
recovery reads them only once they are as durable as the name.

In full mode the ordering points are `F_FULLFSYNC`, and the directory sync after them makes
everything ordered before it durable ([record-order](record-order.md), order 4): when
`Host::open` returns, every record a group will serve is on the medium. In plain mode they push
the bytes and names into the drive's cache, ordered, as every acknowledged record is: a consumer
that needs a power-loss promise calls `Host::flush_device()` after the open, which settles them
([sync-mode](sync-mode.md), "Flushing the device on demand"). Without that flush, plain mode
promises what it promises for any record: a prefix of each group's log.

## The minimum

Recovery adds no sync of its own: the segment's ordering point and the open's directory syncs are
the ones the record order already needs before the open writes its open record or removes anything
(orders 3 and 4). A clean reopen makes the same calls: the newest segment's ordering point finds a
clean file, and the directory's finds no pending name. No sync names a segment other than the
newest, a table shard or an artifact.

## Tests

`test/record_order_test.cc`, one CTest entry per case and mode
(`journal_record_order_served_<case>_<mode>`). Each kills an operation after each of its
mutations (`power_off_after`, then `power_on`: the process dies and every byte stays), restarts and
serves every group (a closed one by its status: opening it would reopen it with a commit of its
own; in plain mode then flushes the device, as a consumer does), cuts the power
under the twelve crash draws, and restarts again: each group must serve exactly what the first
restart served.

| Case | The operation killed |
|---|---|
| `served_checkpoint` | b's checkpoint: its artifacts and its publication's turn |
| `served_append` | a new group's create and batch, then b's batch |
| `served_close` | a's close: the table commit, served as a's closed status |
| `served_found` | a found: its table commits and its first publication |
| `served_owned` | an owned journal's append, checkpoint and reclaim |

Mutants (`test/mutants.py`):

| Mutant | Removes | Fails |
|---|---|---|
| `served-turn-unordered` | the segment's ordering point (L7) | `served_checkpoint`, `served_append`, `served_found`, both modes; strata's `crash full\|plain kill later` sweep as at journal:a2f10bf (full 16 FAIL; plain 14 FAIL, 6 BLOCKED) |
| `served-manifest-unsealed` | the owned recover's `sync_directory` (O3) | `served_owned`, both modes |
| `recover-skips-barrier` | the owned recover's data `SyncData` (O3, O4) | `served_owned`, both modes (kill 3: the batch in flight served, then lost) |
| `recover-skips-flush` | the owned recover's device flush (O3, D218) | `owned_failed_barrier`, plain mode (a batch the fence cut returns after the reopen) |
| `served-names-unsealed` | `Host::open`'s first ordering point (T13), L7 and the preallocation's `sync_directory` | `served_close`, both modes (kill 11: a's close served, then lost) |

The names have no single sync point: without any one of T13, L7 or the preallocation's
`sync_directory`, `served_close` still passes, since another ordering point or directory sync of
the same open makes the table's renames durable; `served-names-unsealed` removes all three.
