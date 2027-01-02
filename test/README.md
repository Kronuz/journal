# test/

`ctest` runs the tests here. Their seeded faults (mutants) are held apart, and the
`journal_mutants_apply` test checks that each one still applies to the sources.

## Mutants

`test/mutants.py NAME` applies one mutant to the checkout, builds the test that must kill it,
runs it, restores the source and exits with the verdict:

| Exit | Meaning |
|---|---|
| 0 | killed: the test failed at the mutant |
| 1 | survived: the test passed at the mutant, a failure |
| 2 | the test hung past 180 s, which proves nothing |
| 126 | the mutant did not apply (its search text no longer occurs once) or did not build |

So a job that runs `mutants.py NAME` passes only when the mutant is killed.
The one exception to the hang row is a mutant in `HANG_KILLS` (`entry-waits-without-deadline`), whose
defect is a hang: its test waits forever at it, so a hang past 30 s is a kill.

- `mutants.py --all` runs every mutant in turn at `.scratch/m-all`, prints `NAME: applied, KILLED`
  (or `SURVIVED`, `HUNG`, `NOT APPLIED or BUILT`, with the run's output) for each, and exits 0
  only when all are killed; otherwise it exits with the worst verdict (126, then 2, then 1).
  `--all=I/N` runs the I-th of N interleaved shares (I from 0), for jobs that split the run.
- `mutants.py --harmless` runs a control that changes a comment only: it must exit 1.
- `mutants.py --build NAME` only builds the mutant at `.scratch/m-NAME/` and prints the test
  command, for a `--fails-without` job that runs that test plainly.

`admission_mutants.py` and `turn_seal_mutants.sh` keep their own exit codes, named in their headers.
