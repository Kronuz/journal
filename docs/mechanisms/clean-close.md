> Status: CURRENT (2026-12-01) a shared group's close over hard-state-only batches, and closes
> staged for one table commit: `Store::close(closed, mode)`, `Journal::close`,
> `Host::close_group(..., Close)`, `Host::commit_closes` and `Frontier::closed` in `include/journal/`.
> Consumers: consensus's `close_store` (a lone voter closes over its ballot) and Xapiand's pool,
> whose shutdown stages every close and commits them once.
> Format: the manifest (`KRNZJMC1`, `KRNZJMC2`) carries the closed hard state; `KRNZJMF1` and
> `KRNZJMF2` are refused.

# Clean close

Xapiand's design (Xapiand `docs/mechanisms/clean-close.md` at `fb31d5454`, sections (b), (c)
and (d)) has two parts in the journal: a close that keeps the closed hard state in the table, so
a group whose only batches after its checkpoint are hard state (a ballot) closes instead of being
released, and closes staged on the host so a shutdown's table records commit once.

## The close over superseded batches

`Store::close(closed)` closes a shared group into the host's table when its checkpoint covers
every batch, as before, or when `closed`, the caller's closed hard state, supersedes the batches
after the checkpoint. The journal cannot read a batch, so "supersedes" is the caller's claim:
those batches hold only hard state that `closed` carries. A close with no closed hard state and
batches after the checkpoint is refused (`std::logic_error`); the Store then releases the group
when it ends, its batches durable in the log, and recovery replays them.

The record is the frontier's manifest with `Frontier::closed` set. Its `base_sequence` stays the
checkpoint's (the bundle names it), and its `sequence` counts the superseded batches, so the next
batch follows them. The host's table entry takes the record at the group's last record sequence
(its `base`), and the log forgets every record through it, the superseded batches with it.

`closed` is opaque, at most `Journal::maximum_closed` (64) bytes. A record with
`sequence > base_sequence` must carry one; recovery refuses one that does not.

Every manifest has the field: 4 bytes of length, then the closed hard state. Only a shared group's
record carries a closed hard state, so an owned manifest file is at most 336 bytes (112 plus 8
dependencies of 28) and recovery refuses one that carries any. `Journal::append_footprint(n)`,
an owned append's peak, is `24 + n + 336` bytes: 365 for `n = 5`.

## Recovery takes the later hard state

`Frontier::closed` reaches the consumer on every path a record takes: from the table (a reopen in
the same process or a new one), and from the log's restaged record after a kill that follows a
reopen and precedes the next batch (`recover_shared` stages the table's manifest as the group's
first log record). `Store::recover` returns it in the frontier, and the restore callback sees it.

The bundle's hard state is the consumer's, so the merge is too: take the later of the bundle's,
the record's and each replayed batch's (consensus: the higher term, at equal terms the record's
vote). A later checkpoint carries the closed hard state on, harmless under that merge; a second
close writes its own.

## Staged closes

`Store::close(closed, Close::deferred)` runs the close's checks, then stages the record on the
host instead of committing it: the entry stays open in memory and in the table, the log keeps the
group, and the Store releases it. `Host::commit_closes()` closes every record still staged into
the table with one commit (one sync call over the touched shard files, one directory sync), then
the log forgets them. The pool calls it once, after its loops stop, on a thread that owns them
(`adopt_loop`).

What each event does to a group whose close is staged:

| Event | Staged list | Table entry | Log | Rule |
|---|---|---|---|---|
| `Store::close(..., deferred)` | adds the record | open | keeps the group | the close's checks run as today |
| A new Store's `hold` (reopen) | withdraws it | open | the Store recovers its live records | 1 |
| `Host::park` | unchanged | open: park skips the group | unchanged | 2 |
| Another group's commit of the slot | unchanged | written open, kept in memory | unchanged | 3 |
| `commit_closes` | takes it, clears the list | closed, base the record's | forgets the group | 4 |
| `Host::delete_group` | withdraws it | deleted | forgets the group | 5 |
| `Host::close_group(..., Close::now)` | withdraws it | closed, base the close's | forgets the group | review F2 |
| `Host::lose` | withdraws it | lost | forgets the group | review F2 |
| A failed `Host::lose` | unchanged; `commit_closes` skips it | lost in memory | unchanged | review F2 |
| A sealer's record made durable in the window | `commit_closes` leaves it | open | keeps the record | ruling |
| A failed `commit_closes`, before or during its commit | cleared | open, in doubt | keeps every record | as a failed close; review F1 |
| Crash before `commit_closes` | gone with memory | open on disk | keeps every record | (d) |

A close made now supersedes the staged one, as a delete does. A loss withdraws the staged close
once the loss is durable; a Store never reaches it (a bounded group's recover loses it), but
`Host::close_group` and `Host::lose` are public. A loss whose table commit fails leaves the
entry lost in memory with the close staged.

`commit_closes` takes a staged record only while its entry is resident, open and not in doubt,
and its group's log is where the close left it: nothing staged or sealed, and no record durable
past the close's. A sealer left registered across the window could make a record durable there;
closing then would forget an acknowledged record. Any other record it skips without touching the
rest.

The table close builds every closed entry before it changes one, so a failure anywhere in it, a
stat of an artifact as much as the commit, leaves each taken entry open, in doubt; none is closed
in memory while its shard holds it open.

## Crash points

| Crash point | Table | Log | What an open finds |
|---|---|---|---|
| After a staged close, before `commit_closes` | open | the checkpoint and the ballot | recovery replays the ballot: its hard state |
| During `commit_closes`'s table commit | per shard, open or closed | not forgotten until the commit is durable | the row above or below |
| After the table record | closed, base at the ballot | forgotten | the record's closed hard state |
| After a reopen from the table, before the next batch | open | the table's manifest restaged as the first record | the same closed hard state, from the log |

A failed commit leaves each entry open in memory, in doubt: no Store holds the group until the
host reopens and reads which way each shard went.

## Tests

`journal_host_test`: `close_superseded` (A1: the close, its record, the forgotten batches, the
refusal, a group with no checkpoint, the old format refused), `closed_recovery` (A2: same
process, new process, kill after reopen, a second close), and the staged window, one case per
row: `staged_commit`, `staged_reopen`, `staged_park`, `staged_slot_commit`, `staged_after_reopen`,
`staged_delete`, `staged_then_now`, `staged_lose` (the loss and the failed loss),
`staged_sealed`, `staged_failed`, `staged_stat_eio` (a stat failure before the commit),
`staged_crash` (a fault at each of the commit's operations, and at its second rename, before and
after it, then a power cut; some groups recover closed and some open). `journal_sync_seam_test
commit_closes` (A4) counts the syncs of 16 staged closes against 16 made now. `test/mutants.py`
names a mutant for each rule and the case that kills it.
