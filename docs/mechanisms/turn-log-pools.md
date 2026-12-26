# TurnLog pools

> `TurnLog::trim` in `include/journal/turn_log.h`; `Host::commit` in `host.h`.

A turn reuses its buffers: the stage vector of notes, its byte buffer, the spare map nodes the turn path frees
(`Nodes`) and the forward-copy vector. They keep a turn at a stable group count from allocating.

They follow the live groups, not a past peak:

1. `groups_` is the group count the pools were last sized for; every `completed`, `forget` and
   `evict` compares it with `sequences_.size()`.
2. Once the live groups are half the size they were sized for (or fewer), each pool keeps the same
   share of what it held (`held * groups / groups_`) and `groups_` takes the new count. At zero
   groups every pool is freed.
3. Between halvings nothing is trimmed, so a retained pool is at most twice its live share and a
   steady turn allocates nothing. Growth is the vectors' and maps' own.
4. A turn that forwards nothing releases the forward-copy vector (`forward_slice`).

The pools are the stage vector, its byte buffer (`Staged::bytes`, sized by the largest turn's
payload), the spare map nodes and the forward-copy vector. Not trimmed: `Host::commit`'s `nodes_[slot]`, which holds the stored shards. `Host::commit` frees
each slot's `orphans_` vector once its orphans are removed, so a slot holds no capacity between
commits.

Test: `turn_log_test steady_turns_allocate_nothing`, `pools_shrink_as_groups_leave`.
