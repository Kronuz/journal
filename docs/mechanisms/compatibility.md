> Status: CURRENT (2026-12-14) how the journal judges each persisted format's version; design:
> Xapiand `docs/design/compatibility.md` (Xapiand:c0ffd7d3e), request R1, per Detent's D210 (4).

# Format versions within one major

Every format the journal persists reads its family and its version apart. A version outside the
window this build reads is refused as `Unsupported`, naming the magic found and the window, before
the reader truncates, replays, rolls over or writes anything. The code is `Format`, `Unsupported`
and `judge` in `include/journal/codec.h`, and one judge per format beside its reader.

## The rule

A magic is a family, then the version in a fixed count of ASCII decimal digits: `RFTW0002` is
family `RFTW`, version 2. A reader answers one of three things, in this order:

| Bytes | Answer |
|---|---|
| Another family, a non-digit where the version sits, or a failed check that seals the magic | damage: the format's own damage path, as before |
| The family, checks passing, a version outside `[oldest, newest]` (older or newer) | `Unsupported`, the bytes left as they are |
| A version in the window, checks passing, bytes malformed | the format's corrupt error |

`Unsupported` is a `std::runtime_error`, never a `Corruption`, so no catch of damage absorbs it: a
host never reads a shard of another version as a damaged shard, and reclamation never removes a
file of another version as an orphan (it keeps any file it cannot prove is its own).

## The formats

Each window's oldest version is the one release 1 writes and never moves within the major; every
decoder in a window is kept for the major.

| Format | Family, digits | Window | Envelope, frozen for the major |
|---|---|---|---|
| Turn log block (`turn_log_format.h`) | `RFTW`, 4 | 2-2 | 512-byte sectors of 504 data bytes and their trailer (the segment's low 32 bits, then a CRC-32C over the data, the 64-bit segment and the sector index); the block size; the block header's bytes 0-35: magic, identity, segment, block |
| Manifest (`journal.h`) | `KRNZJMC`, 1 | 1-2 | the magic at offset 0 and the CRC-32C over everything before the record's last 4 bytes |
| Data file header | `KNZJDTA`, 1 | 1-2 | the magic at offset 0 |
| Batch header | `KTB`, 1 | 1-1 | the 24-byte header's magic at 0 and its CRC-32C at 20, over the data file header's CRC, the batch's offset and bytes 0-19 |
| Artifact (`artifact.h`) | `KRNZART`, 1 | 1-2 | the magic at offset 0 |
| Seal of a `KRNZART2` artifact | `KNZSEAL`, 1 | 1-1 | the magic at offset 44 |
| Host layout (`host_table.h`) | `RJHL`, 4 | 1-1 | the magic at offset 0 and the CRC-32C over everything before the file's last 4 bytes |
| Group table shard | `RJGT`, 4 | 1-1 | as the layout |
| Framing block (`framing.h`), e.g. strata's `STRLOG01` | the stream magic's trailing digits are its version, the only one read | the stream's | the block header's bytes 0-35 (magic, identity, segment, block), the count at 56 and the CRC-32C at the header's end |

A later version may change anything past its envelope. A manifest or a layout is read whole to
judge it only up to 64 KiB (`judged_manifest_size`, `judged_bytes`): a sealed one of another
version larger than that reads as `Corruption`, so a later version keeps either within that size. The check in an envelope is the one that
seals the magic at any version: a version is judged only where it passes, so damage there stays
damage. The data file header, the artifact and the seal have no check at a place every version
shares (their header CRC moves with the header's size), so their magic alone decides, and a
damaged digit there refuses as unsupported, changing nothing.

Version 1 of the manifest and the data file is generation 1's shape (no checkpoint), version 2 a
checkpoint generation's; this build writes both. It reads `KRNZART1` artifacts and writes
`KRNZART2` ones.

## Where each reader judges

- **Turn log.** `scan_segment` judges a block header on a current sector whose identity, segment
  and block match, before any other field: an `RFTW0003` block laid out differently past byte 35
  still reaches the judge. The scan reads every block of every segment before `TurnLog` writes its
  open record, and `TurnLog::read` (a re-partition's) writes nothing. `RecordReader` judges each
  block it enters.
- **Fragments.** Fragment types and the reserved byte are closed within a version. A fragment
  header wholly inside one current sector under `RFTW0002` is all zeros (the data's end) or a
  fragment of type 1 to 4 with a zero reserved byte and a nonzero length; anything else is
  `Corruption`, never a gap. A header that spans two sectors is not judged so: a power cut can
  leave the old shared sector's zeros beside the next sector's new bytes, a tear that reads as
  length 0 and type 1, and its own parse ends the data there as before.
  In the framing the fragment's CRC covers its type and reserved byte, so an unknown one there
  whose CRC verifies is `Tail::damage`, never torn.
- **Host.** `Host::open` judges everything stored before it changes a name: the layout, every
  table shard (leftovers included), and every loop's log of the stored generation, each driver
  recovering without writing (`TurnLog::Deferred`), or, at a re-partition, each old log read
  whole. Only then does it remove pending files, stale shards and other generations' logs, and
  only then does any loop write its open record (`TurnDriver::start`), so a newer block in one
  loop leaves the directory as it was found.
- **Journal.** `recover` judges the manifest (before its size), the data file header, each
  artifact and seal it restores, and each batch header it meets, a sealed header past a torn batch
  included, before it writes the last batch again, syncs, or reports a tail for the first append
  to cut. A batch header verifies at any version of its family, so a sealed `KTB2` is judged,
  never taken for a torn tail. Replay callbacks build unpublished state (a later batch can still
  fail), so a refusal at a later batch discards what they built.
- **Admission.** `recover(replay, restore, admit)` (and the `Store`'s) calls `admit(frontier)` once
  the versions the frontier names are judged, before any artifact is read, any batch replayed or
  any byte written; `admit` refuses the frontier's identity by throwing. For a shared group
  closed into the table, every judge runs before the table changes: `admit` sees the table's
  checkpoint record, the checkpoint's `restore` reads its artifacts, and only then does
  `Host::reopen_group` reopen the entry and the record get staged again. A refusal from either
  leaves the entry closed and every file byte-identical, through later table commits and a Host
  restart (`journal_shared_store_test reopen_judged`; mutant `reopen-before-restore`).
- **Framing.** `parse_header` reads the envelope first: the count at 56 places the CRC, and a
  header that CRC seals, of the stream's segment and block, is judged before any rule of the
  version this build reads (bytes 44-55 zero without a manifest, a count only where the stream
  carries manifests, the size bound) and before it compares the magic. So `scan` refuses a newer
  block at block 0 or mid-log before the tail rule, and when the scan stops early it judges every
  later block header too. `RecordReader` judges each block it enters the same way.

## Writers

A writer writes only its own versions, and every reader above refuses another before a writer
runs, so no writer appends under a newer version or rewrites newer bytes at a lower one. The turn
log rolls over at its own version at every open: it writes a new segment, never a block an earlier
open wrote. The Journal appends `KTB1` batches under the frontier's declared version (1 or 2, both
its own); a checkpoint writes `KRNZJMC2`, `KNZJDTA2`, `KRNZART2` and `KNZSEAL1` whatever the
generation before it used. The host rewrites a layout or shard whole at its own version.

A release that changes stored bytes, or how recovery interprets them, raises that format's version
in two steps (Detent's D5): release K reads both versions and writes the old one, K + 1 writes the
new one. A writer that then meets an older declared version rolls the stream over at its own.

## Tests

`host_test compat_<case>` (`test/compat_cases.h`), on POSIX directories: one fixture per format
(`compat_rftw` with the count moved, `compat_rftw_host_loops`, `compat_manifest`,
`compat_data_file`, `compat_batch`, `compat_layout`, `compat_table`, `compat_framing` mid-stream,
`compat_artifacts`), each refused by name with the directory byte-identical; `compat_admit` and
`compat_shared_admit`; `compat_later_header`; `compat_fragment_type`, `_reserved` and `_end`;
`compat_fragment_split` (a header torn across sectors at each split recovers as a tear);
`compat_host_leftovers` (an `RFTW0003` log beside a pending layout, another generation's log, or a
stale shard, each left in place); `compat_shared_manifest` (a closed group's `KRNZJMC3` table
record); `compat_framing_shape` (`STRLOG02` differing past the envelope);
`compat_framing_fragment`; `compat_writers`; `compat_formats`. `test/mutants.py` holds a mutant per
judge and rule.
