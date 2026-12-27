# TurnLog pools

> `TurnLog::trim` in `include/journal/turn_log.h`; `Host::commit` in `host.h`.

A turn reuses its buffers: the stage vector of notes, its byte buffer, the spare map nodes the turn path frees
(`Nodes`) and the forward-copy vector. They keep a turn at a stable group count from allocating.

They follow the live groups, not a past peak:

1. `groups_` is the group count the pools were last sized for; every `completed`, `forget` and
   `evict` compares it with `sequences_.size()`.
2. Once the live groups are a quarter of what they were sized for (or fewer), each pool keeps the
   same share of what it held (`held * groups / groups_`) and `groups_` takes the new count. At zero
   groups every pool is freed.
   While a turn is in flight the pools are inside it: `trim` does nothing and leaves `groups_` as it
   was, so the leaves since are owed to `completed`, whose trim then sees the drop.
3. Between trims nothing is trimmed, so a pool sized by the group count (the stage vector, the spare
   map nodes) is at most four times its live share, and a steady turn allocates nothing. A trim at a
   quarter, not a half, is the hysteresis: a host cycling between k and 2k groups never trims, so its
   join cycles allocate only the joining groups' own entries (1 <-> 2 groups with 128 KiB a turn: 3
   allocations, 184 B a cycle; a trim at a half made 7 and 133,496 B, and 2 more on the steady turn
   after). The byte buffer follows the largest turn's payload, not the group count: each trim cuts it
   to its share and the next large turn grows it again, so only a cycle across a quarter (k <-> 4k)
   regrows it, once per cycle, never on a steady turn. The forward-copy vector follows the largest slice the same way: it keeps its capacity
   between forwarding runs, so a turn that starts one does not regrow it. Nor does it open a file:
   `begin_segment` keeps the filled segment's writer as its reader (`readers_`, one descriptor per
   data segment until `reclaim` releases it), so the forwarded copies read through it. Growth is the vectors' and maps' own.
4. A shrink is best-effort: one whose smaller buffer cannot be allocated keeps the old one until the next
   trim, and `trim` is `noexcept`, so `forget`, `evict` and `completed` never throw after taking effect.

The pools are the stage vector, its byte buffer (`Staged::bytes`, sized by the largest turn's
payload), the spare map nodes and the forward-copy vector. Not trimmed: `Host::commit`'s `nodes_[slot]`, which holds the stored shards. `Host::commit` frees
each slot's `orphans_` vector once its orphans are removed, so a slot holds no capacity between
commits.

## TurnDriver's buffers

> `TurnDriver::trim` in `include/journal/turn_driver.h`.

The driver's own buffers hold the records of a turn: `pending_` (staged and sealed records), `flight_`
(the turn in flight), `records_` (the records `start` hands the log) and `order_` (the sealers' round).
A turn of N records leaves each at N slots of capacity, so a 4,096-record peak left about 1 MB per loop.
They follow the log's live groups (`TurnLog::groups`) by the same halving rule as the pools:

1. `groups_` is the group count the buffers were last sized for; `completed`, `forget` and `evict` compare
   it with the log's count.
2. Once the live groups are a quarter of it (or fewer), each buffer keeps the same share of its capacity
   (`capacity * groups / groups_`, never below what it holds now) and `groups_` takes the new count. At zero
   groups each is freed. Between trims nothing is trimmed, so a capacity is at most four times its live
   share, and a steady turn at a stable group count allocates nothing (a k <-> 2k cycle never trims).
3. A turn in flight (`flight_` and `records_` are inside it) and a sealer's call (`order_`, and `pending_`
   under its loop) own the buffers: `trim` does nothing and leaves `groups_`, so the leaves since are owed to
   the turn's `completed`.
4. A shrink is best-effort and `trim` is `noexcept`, as the pools': one that cannot allocate keeps its buffer
   until the next trim.

Test: `turn_buffers_test warm` (its `trim` part: a 4,096-group peak, leaving between turns and during one);
the steady turns that allocate nothing are `warm`, `seal` and `recycle`.

An evicted group's own state is not a pool. `evict` keeps the positions of the group's live records
(`evicted_`, `turn_log.h:104-116`, `Evicted` at `:336`), so retention keeps and forwards them and
`live()` restores the group (`:145-150`). Each costs one 72 B map node plus 32 B per live record (a
group with 3 live records: 168 B) until `forget` frees it (`:94-96`), which `Host::park` does once
the table holds the group (`close_into_table`, `host.h:503`). `trim` leaves it: it is a live need.

Test: `turn_log_test steady_turns_allocate_nothing` (with `oscillation_keeps_pools`), `pools_shrink_as_groups_leave`, `evict_trims_pools`, `leaves_during_a_turn`,
`pools_keep_their_share` (with `lasting_drop_trims`), `forwarding_starts_reuse_copies`, `trim_is_best_effort`.
