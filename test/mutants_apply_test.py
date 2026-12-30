#!/usr/bin/env python3
"""Applies every seeded fault of the mutant files to this checkout, with no build, and fails naming
each whose search text no longer occurs exactly once (a mutant that does not apply proves nothing).

The files named below are the whole set: a new test/*mutants* file missing from it fails the check."""

import importlib.util
import pathlib
import subprocess
import sys

sys.dont_write_bytecode = True
ROOT = pathlib.Path(__file__).resolve().parent.parent


def load(name):
    spec = importlib.util.spec_from_file_location(name, ROOT / "test" / f"{name}.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def check(label, name, edits, problems):
    """edits: [(path, search, replace)], applied in order to the checkout's text."""
    print(f"{label}: {name}")
    texts = {}
    for path, search, replace in edits:
        text = texts.setdefault(path, (ROOT / path).read_text())
        found = text.count(search)
        if found != 1:
            problems.append(f"{label}: {name}: its search text occurs {found} times in {path}, not 1")
            return
        if search == replace:
            problems.append(f"{label}: {name}: its replacement is its search text")
            return
        texts[path] = text.replace(search, replace)


def main():
    problems = []
    for name, (path, old, new, _target, _args) in load("mutants").MUTANTS.items():
        check("test/mutants.py", name, path if isinstance(path, list) else [(path, old, new)], problems)
    admission = load("admission_mutants")
    for name, (old, new) in admission.MUTANTS.items():
        check("test/admission_mutants.py", name, [(admission.HEADER, old, new)], problems)
    script = ROOT / "test" / "turn_seal_mutants.sh"
    names = subprocess.run(["sh", str(script), "--list"], capture_output=True, text=True, check=True, cwd=ROOT).stdout.split()
    if not names:
        problems.append("test/turn_seal_mutants.sh: lists no mutants")
    for name in names:
        print(f"test/turn_seal_mutants.sh: {name}")
        run = subprocess.run(["sh", str(script), "--check", name], capture_output=True, text=True, check=False, cwd=ROOT)
        if run.returncode:
            problems.append(f"test/turn_seal_mutants.sh: {name}: {(run.stdout + run.stderr).strip()}")
    listed = {p.relative_to(ROOT).as_posix() for p in (ROOT / "test").glob("*mutants*")}
    known = {"test/mutants.py", "test/admission_mutants.py", "test/turn_seal_mutants.sh", "test/mutants_apply_test.py"}
    for extra in sorted(listed - known):
        problems.append(f"{extra}: not checked by test/mutants_apply_test.py")
    if problems:
        sys.exit("\n".join(problems))
    print("every mutant applies")


if __name__ == "__main__":
    main()
