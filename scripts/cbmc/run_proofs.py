#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0
"""Verify source files of a Zephyr build with the CBMC bounded model checker.

The units under verification and the proof harness are translated with
goto-cc using the compiler flags recorded in the build directory's
compile_commands.json, linked into one program, and each proof function is
then checked with cbmc. Inline functions of a header are verified through the
harness that calls them; naming the header makes the coverage report include
it.

A proof passes if cbmc verifies every property and every function reachable
from the proof has a body, so that nothing is silently treated as returning an
arbitrary value.

Usage:
    run_proofs.py --build-dir build --unit kernel/sem.c --harness proofs/sem.c \\
        --proof proof_k_sem_give [--unwind 5] [--unwindset LOOP:N ...] [--coverage]
"""

import argparse
import json
import re
import shlex
import shutil
import subprocess
import sys
from pathlib import Path

# Checks cbmc does not enable by default.
EXTRA_CHECKS = [
    "--pointer-overflow-check",
    "--unsigned-overflow-check",
]

CBMC_PASS = 0
CBMC_FAIL = 10


def parse_args():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0], allow_abbrev=False)
    parser.add_argument("--build-dir", required=True, type=Path, help="Zephyr build directory")
    parser.add_argument("--output-dir", type=Path, help="default: <build-dir>/cbmc")
    parser.add_argument("--unit", nargs="*", default=[], type=Path, help="files to verify")
    parser.add_argument(
        "--header",
        nargs="*",
        default=[],
        type=Path,
        help="headers whose inline functions the harness verifies",
    )
    parser.add_argument("--harness", required=True, nargs="+", type=Path, help="proof harness")
    parser.add_argument("--proof", required=True, nargs="+", help="proof functions to check")
    parser.add_argument("--unwind", type=int, default=1, help="loop unwinding bound")
    parser.add_argument(
        "--unwindset",
        nargs="+",
        default=[],
        metavar="LOOP:N",
        help="unwinding bound of single loops, named as cbmc --show-loops lists them",
    )
    parser.add_argument(
        "--coverage", action="store_true", help="report the unit lines no proof reaches"
    )
    return parser.parse_args()


def find_tools():
    tools = {name: shutil.which(name) for name in ("goto-cc", "cbmc")}
    missing = [name for name, path in tools.items() if path is None]
    if missing:
        sys.exit(f"error: {', '.join(missing)} not found in PATH; install CBMC")
    return tools


def compile_commands(build_dir):
    path = build_dir / "compile_commands.json"
    try:
        with open(path, encoding="utf-8") as fh:
            entries = json.load(fh)
    except FileNotFoundError:
        sys.exit(f"error: {path} not found")
    return {Path(entry["file"]).resolve(): entry for entry in entries}


def goto_compile(goto_cc, entry, output):
    """Translate one compile_commands.json entry into a goto binary."""
    argv = shlex.split(entry["command"]) if "command" in entry else list(entry["arguments"])
    cmd = [goto_cc]
    skip = False
    for arg in argv[1:]:
        if skip:
            skip = False
        elif arg == "-o":
            skip = True
        else:
            cmd.append(arg)
    cmd += ["-o", str(output)]
    proc = subprocess.run(cmd, cwd=entry["directory"], capture_output=True, text=True)
    if proc.returncode != 0:
        sys.exit(f"error: goto-cc failed for {entry['file']}:\n{proc.stdout}{proc.stderr}")


def unwind_options(args):
    options = ["--unwind", str(args.unwind)]
    if args.unwindset:
        options += ["--unwindset", ",".join(args.unwindset)]
    return options


def check_proof(cbmc, program, proof, unwind, log):
    """Run one proof. Return (passed, summary)."""
    cmd = [cbmc, str(program), "--function", proof, *unwind, *EXTRA_CHECKS]
    proc = subprocess.run(cmd, capture_output=True, text=True)
    output = proc.stdout + proc.stderr
    log.write_text(output, encoding="utf-8")

    no_body = sorted(set(re.findall(r"no body for (?:function|callee) (\w+)", output)))
    if no_body:
        return False, "no model for " + ", ".join(no_body)
    if proc.returncode not in (CBMC_PASS, CBMC_FAIL):
        return False, f"cbmc exited with {proc.returncode}"

    match = re.search(r"\*\* (\d+) of (\d+) failed", output)
    if match is None:
        return False, "no verification result"
    failed, total = int(match.group(1)), int(match.group(2))
    if failed != 0 or proc.returncode != CBMC_PASS:
        failures = re.findall(r"^\[(\S+)\] (.*): FAILURE$", output, flags=re.MULTILINE)
        detail = "".join(f"\n      {name}: {text}" for name, text in failures)
        return False, f"{failed} of {total} properties failed{detail}"
    return True, f"{total} properties"


def cover_proof(cbmc, program, proof, unwind, units):
    """Return ({(file, line)} reachable, {(file, line)} reached) within the units."""
    cmd = [cbmc, str(program), "--function", proof, *unwind]
    cmd += ["--cover", "location", "--json-ui"]
    proc = subprocess.run(cmd, capture_output=True, text=True)
    goals = []
    for item in json.loads(proc.stdout):
        goals += item.get("goals", [])

    lines, reached = set(), set()
    for goal in goals:
        for name, functions in goal.get("basicBlockLines", {}).items():
            path = Path(goal["sourceLocation"].get("workingDirectory", "."), name).resolve()
            if path not in units:
                continue
            for spec in functions.values():
                block = set()
                for part in spec.split(","):
                    first, _, last = part.partition("-")
                    block.update((path, n) for n in range(int(first), int(last or first) + 1))
                lines |= block
                if goal["status"] == "satisfied":
                    reached |= block
    return lines, reached


def report_coverage(cbmc, program, args, units):
    lines, reached = set(), set()
    for proof in args.proof:
        proof_lines, proof_reached = cover_proof(cbmc, program, proof, unwind_options(args), units)
        lines |= proof_lines
        reached |= proof_reached

    for unit in sorted(units):
        total = sorted(n for path, n in lines if path == unit)
        missed = sorted(n for path, n in lines - reached if path == unit)
        print(f"coverage {unit.name}: {len(total) - len(missed)}/{len(total)} lines reached")
        if missed:
            print("  not reached: " + ", ".join(str(n) for n in missed))


def main():
    args = parse_args()
    tools = find_tools()
    commands = compile_commands(args.build_dir)
    output_dir = args.output_dir or args.build_dir / "cbmc"
    output_dir.mkdir(parents=True, exist_ok=True)

    units = [path.resolve() for path in args.unit]
    objects = []
    for index, source in enumerate(units + [path.resolve() for path in args.harness]):
        if source not in commands:
            sys.exit(f"error: {source} is not compiled in {args.build_dir}")
        objects.append(output_dir / f"{index}-{source.stem}.goto")
        goto_compile(tools["goto-cc"], commands[source], objects[-1])

    program = output_dir / "proofs.goto"
    proc = subprocess.run(
        [tools["goto-cc"], *map(str, objects), "-o", str(program)], capture_output=True, text=True
    )
    if proc.returncode != 0:
        sys.exit(f"error: linking the proofs failed:\n{proc.stdout}{proc.stderr}")

    failed = 0
    for proof in args.proof:
        log = output_dir / (proof + ".log")
        passed, summary = check_proof(tools["cbmc"], program, proof, unwind_options(args), log)
        print(f"{'PASS' if passed else 'FAIL'}  {proof}: {summary}")
        if not passed:
            failed += 1
            print(f"      log: {log}")

    if args.coverage:
        headers = [path.resolve() for path in args.header]
        report_coverage(tools["cbmc"], program, args, set(units + headers))

    print(f"{len(args.proof) - failed} of {len(args.proof)} proofs passed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
