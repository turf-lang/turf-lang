#!/usr/bin/env python3
"""The 2.0 compatibility corpus (V-4, ROADMAP_v3.0.0.md 5.5.1, TDP-2-003).

tests/compat/2.0/ is the 2.0.0 test tree, copied from the v2.0.0 tag, with the
output each program that compiled on 2.0.0 gave then. Every 2.x compiler must
still accept those programs and print the same bytes: a minor that rejects or
changes one has broken a program that compiled on 2.0, which only a major may
do. This script is the CI gate for that. It fails when

  1. the corpus was edited. A file changed, added or removed against
     SHA256SUMS: a minor that edits a test to make it pass is a 3.0 change.
     Add a new test under tests/<NN_topic>/, never here;
  2. `turfc --test` fails on the tree (a program that compiled stops
     compiling, a rejected one is accepted, a marker no longer holds). A
     `fail_*` program is held to the codes its `EXPECT-DIAG` lines name, not
     to their message text (`TURF_TEST_DIAG_CODES_ONLY=1`): the promise
     covers codes and exit statuses, never wording (D-6, FREEZE.md 6.9), so a
     minor may reword a message the corpus quotes;
  3. a program that compiled and ran on 2.0.0 exits with another status or
     prints other bytes (RUNS lists the programs and their exit statuses;
     <program>.tr.expected holds the output, absent when it was empty);
  4. a RELAXED.txt entry is stale: it names a program 2.0.0 rejected that
     this compiler still rejects (the line must go), or one that is not in
     the corpus; or, for an entry that names codes, the program is accepted,
     still reports a code the entry names, or no longer reports another code
     its `EXPECT-DIAG` lines name;
  5. a REWORDED.txt entry names a program that did not compile and run on
     2.0.0, or is malformed.

Each program is compiled once. Check 3 asks more of a program than the runner
does (the same exit status and the same bytes, not only a pass), so check 2
leaves out the programs of RUNS that hold nothing else for the runner to judge:
no `fail_` name, no marker (`EXPECT-*`, `RUNTIME_ABORT_EXPECTED`, `LINT:`) and
no `@test`.

There are two registers of exceptions, each line the owner's decision with its
commit and reason, and each only ever changes by review:

  - RELAXED.txt: a program 2.0.0 REJECTED that a later minor deliberately
    accepts. That is not a program that stopped compiling, so it does not
    break the promise, but it is still a change to what the corpus says. It
    can only name a fail_* program. A line that names codes after the path
    (`<path> E108 # ...`) is narrower: the program is still rejected, and the
    one thing relaxed is that part of it 2.0.0 rejected with those codes is
    now accepted (a 2.0 lambda that was a parse error, say, next to another
    error that still is one).
  - REWORDED.txt: a program that compiled and ran on 2.0.0 whose output a
    later minor deliberately rewords (RT-6's stack-overflow panic now says how
    deep the recursion was). Each line is a substitution, `s/<regex>/<text>/`,
    applied to this compiler's output, after which it must still be 2.0.0's
    output byte for byte: everything the substitution does not touch, and the
    exit status, stay pinned. No line is checked for being stale, because a
    reworded message may legitimately keep its 2.0.0 form somewhere (RT-6
    prints the depth only where it can walk the stack).

Output is compared byte for byte (stdout and stderr in one stream, as
`turfc --test` sees it) except for one thing: the line number in a panic's
`<...>/lib/std/<file>.tr:<line>:` location is the standard library's own source
line, which moves whenever lib/std is edited, so both sides are normalised to
`<std>/<file>.tr:<line>:`.

Usage: scripts/check/compat_corpus_check.py [-O0|-O1|-O2|-O3|-Os] [-g] [--compiler PATH]
       scripts/check/compat_corpus_check.py --record --compiler <turfc 2.0.0>

--record (re)writes SHA256SUMS, RUNS and the .expected files by running the
programs with a 2.0.0 compiler; it refuses any other compiler, so the corpus
can never be re-blessed with the compiler it is meant to judge. Its use is to
prove provenance: with the corpus copied unedited from `git archive v2.0.0
tests`, `--record` with a 2.0.0 `turfc` must leave `git status` clean.

Run from anywhere. Exit: 0 = the corpus holds; 1 = at least one problem.
Environment: TURF_TEST_JOBS (parallel programs, default every processor),
TURF_TEST_TIMEOUT_SEC (one program's run, default 20; the corpus's own
`turfc --test` pass keeps the runner's default of 5 unless this is set).
"""
from __future__ import annotations

import argparse
import concurrent.futures
import hashlib
import os
import re
import signal
import subprocess
import sys
import tempfile
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
CORPUS = REPO / "tests" / "compat" / "2.0"
SUMS = CORPUS / "SHA256SUMS"
RUNS = CORPUS / "RUNS"
RELAXED = CORPUS / "RELAXED.txt"
REWORDED = CORPUS / "REWORDED.txt"
COMPILE_TIMEOUT_SEC = 300

# Files in the corpus directory that are not the frozen tree.
OWN_FILES = {"SHA256SUMS", "RUNS", "RELAXED.txt", "REWORDED.txt", "README.md"}

STD_LOCATION = re.compile(rb"(?:[^\s:]*/)?lib/std/([^\s:]+):\d+:")


def normalise(out: bytes) -> bytes:
    return STD_LOCATION.sub(lambda m: b"<std>/" + m.group(1) + b":<line>:", out)


def sha256(p: Path) -> str:
    return hashlib.sha256(p.read_bytes()).hexdigest()


def frozen_files() -> list[Path]:
    """Every file of the frozen tree: the programs and their .expected output."""
    return sorted(
        p for p in CORPUS.rglob("*")
        if p.is_file() and p.relative_to(CORPUS).as_posix() not in OWN_FILES)


def rel(p: Path) -> str:
    return p.relative_to(CORPUS).as_posix()


def read_sums() -> dict[str, str]:
    sums = {}
    for line in SUMS.read_text().splitlines():
        digest, _, name = line.partition("  ")
        if digest and name:
            sums[name] = digest
    return sums


def read_runs() -> dict[str, int]:
    runs = {}
    for line in RUNS.read_text().splitlines():
        status, _, name = line.partition(" ")
        if status and name:
            runs[name] = int(status)
    return runs


CODE = re.compile(r"E\d{3}")


def read_relaxed() -> dict[str, list[str]]:
    """Each entry's path, mapped to the codes it relaxes (empty: the whole program)."""
    out = {}
    for n, line in enumerate(RELAXED.read_text().splitlines(), 1):
        s = line.strip()
        if not s or s.startswith("#"):
            continue
        head, _, why = s.partition("#")
        name, *codes = head.split()
        if not why.strip():
            sys.exit(f"{RELAXED}:{n}: an entry needs `# <commit>: <reason>` after the path")
        if not all(CODE.fullmatch(c) for c in codes):
            sys.exit(f"{RELAXED}:{n}: after the path, only codes (`E108`) may come before the `#`")
        out[name] = codes
    return out


def expected_codes(p: Path) -> set[str]:
    return set(re.findall(r"^// EXPECT-DIAG: (E\d{3})\s*$", p.read_text(), re.M))


def read_reworded() -> dict[str, list[tuple[re.Pattern, bytes]]]:
    """{program: [(regex, replacement)]}. A line is
    `<path>  s<d><regex><d><replacement><d>  # <commit>: <reason>`, with any
    delimiter <d> that occurs in neither part."""
    out: dict[str, list[tuple[re.Pattern, bytes]]] = {}
    if not REWORDED.exists():
        return out
    for n, line in enumerate(REWORDED.read_text().splitlines(), 1):
        s = line.strip()
        if not s or s.startswith("#"):
            continue
        body, _, why = s.partition("  # ")
        parts = body.split(None, 1)
        if not why.strip() or len(parts) != 2:
            sys.exit(f"{REWORDED}:{n}: an entry is `<path>  s/<regex>/<text>/  # <commit>: <reason>`")
        name, sub = parts[0], parts[1].strip()
        fields = sub[2:].split(sub[1]) if len(sub) > 2 and sub[0] == "s" else []
        if len(fields) != 3 or fields[2] != "":
            sys.exit(f"{REWORDED}:{n}: `{sub}` is not a substitution s/<regex>/<text>/")
        try:
            rx = re.compile(fields[0].encode())
        except re.error as e:
            sys.exit(f"{REWORDED}:{n}: bad regex `{fields[0]}`: {e}")
        out.setdefault(name, []).append((rx, fields[1].encode()))
    return out


def programs() -> list[Path]:
    """What `turfc --test` would discover: every .tr that is not a companion."""
    return sorted(p for p in CORPUS.rglob("*.tr") if not p.name.endswith("_module.tr"))


def exit_status(returncode: int) -> int:
    """A signal is reported the way a shell does: SIGABRT is 134."""
    return 128 - returncode if returncode < 0 else returncode


def run_group(cmd: list[str], cwd: Path, timeout: int):
    """Run cmd with stdin from /dev/null, stdout and stderr in one stream, in its
    own process group; on a timeout kill the whole group (a program that leaves
    a child holding the pipe would otherwise block us, as it would block the
    runner). (status, output); a timeout is status 124."""
    proc = subprocess.Popen(cmd, cwd=cwd, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, start_new_session=True)
    try:
        out, _ = proc.communicate(timeout=timeout)
    except subprocess.TimeoutExpired:
        os.killpg(proc.pid, signal.SIGKILL)
        out, _ = proc.communicate()
        return 124, b"<timed out after %ds>" % timeout
    return exit_status(proc.returncode), out


def run_program(compiler: str, flags: list[str], p: Path, tmp: Path, index: int,
                run_timeout: int, repeat: int):
    """Compile one program once and run it `repeat` times. (None, output) if it
    does not compile, else a list of (exit status, normalised output)."""
    exe = tmp / f"p{index}"
    status, out = run_group([compiler, p.name, "-o", str(exe), *flags], p.parent, COMPILE_TIMEOUT_SEC)
    if status != 0:
        return None, out
    runs = []
    for _ in range(repeat):
        status, out = run_group([str(exe)], p.parent, run_timeout)
        runs.append((status, normalise(out)))
    return runs


def run_all(compiler: str, flags: list[str], progs: list[Path], jobs: int,
            run_timeout: int, repeat: int = 1):
    """{program: [(status, output)] * repeat, or (None, compiler output)}"""
    with tempfile.TemporaryDirectory(prefix="turf-compat-") as t:
        tmp = Path(t)
        with concurrent.futures.ThreadPoolExecutor(jobs) as pool:
            futs = {p: pool.submit(run_program, compiler, flags, p, tmp, i, run_timeout, repeat)
                    for i, p in enumerate(progs)}
            return {p: f.result() for p, f in futs.items()}


def compiler_version(compiler: str) -> str:
    out = subprocess.run([compiler, "--version"], capture_output=True, text=True).stdout
    return out.splitlines()[0].strip() if out else ""


# ── --record ────────────────────────────────────────────────────────────────

def record(compiler: str, jobs: int, run_timeout: int) -> int:
    version = compiler_version(compiler)
    if version != "turfc 2.0.0":
        print(f"--record refuses `{version or compiler}`: the corpus is what a 2.0.0 "
              "compiler did, and only a 2.0.0 `turfc` may say so.", file=sys.stderr)
        return 1
    for p in CORPUS.rglob("*.expected"):
        p.unlink()
    relaxed = read_relaxed() if RELAXED.exists() else {}
    progs = [p for p in programs() if rel(p) not in relaxed]
    # Run each program twice: output that differs between two runs is not
    # something a later compiler can be held to.
    results = run_all(compiler, ["--allow-unsafe-modules"], progs, jobs, run_timeout, repeat=2)
    runs, unstable = [], []
    for p in progs:
        res = results[p]
        if isinstance(res, tuple):
            continue  # rejected by 2.0.0: the runner's fail_* rule covers it
        (status, out), again = res
        if (status, out) != again:
            unstable.append(rel(p))
        runs.append(f"{status} {rel(p)}")
        if out:
            (p.parent / (p.name + ".expected")).write_bytes(out)
    if unstable:
        print("output differs between two runs, so it cannot be pinned:", file=sys.stderr)
        for u in unstable:
            print(f"  {u}", file=sys.stderr)
        return 1
    RUNS.write_text("".join(line + "\n" for line in sorted(runs, key=lambda l: l.split(" ", 1)[1])))
    SUMS.write_text("".join(f"{sha256(p)}  {rel(p)}\n" for p in frozen_files()))
    print(f"recorded {len(runs)} programs, {len(frozen_files())} frozen files")
    return 0


# ── check ───────────────────────────────────────────────────────────────────

def check_frozen(problems: list[str]) -> None:
    sums = read_sums()
    present = {rel(p): p for p in frozen_files()}
    for name, digest in sums.items():
        if name not in present:
            problems.append(f"removed: {name} is in SHA256SUMS but not in the corpus")
        elif sha256(present[name]) != digest:
            problems.append(f"edited: {name} no longer matches SHA256SUMS")
    for name in present:
        if name not in sums:
            problems.append(f"added: {name} is not in SHA256SUMS")


# Anything in a program that the runner judges and check_outputs() does not.
RUNNER_ONLY = re.compile(r"EXPECT-|RUNTIME_ABORT_EXPECTED|LINT:|@test")


def judged_by_output() -> list[str]:
    """The RUNS programs check_outputs() covers completely."""
    return [name for name in sorted(read_runs())
            if not Path(name).name.startswith("fail_")
            and not RUNNER_ONLY.search((CORPUS / name).read_text(errors="replace"))]


def check_runner(compiler: str, flags: list[str], relaxed: dict[str, list[str]],
                 problems: list[str]) -> None:
    by_output = judged_by_output()
    cmd = [compiler, "--test", str(CORPUS)]
    for name in [*relaxed, *by_output]:
        cmd += ["--exclude", name]
    env = dict(os.environ, TURF_TEST_DIAG_CODES_ONLY="1")
    r = subprocess.run(cmd + flags, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                       stderr=subprocess.STDOUT, text=True, errors="replace", env=env)
    if r.returncode != 0:
        tail = re.sub(r"\x1b\[[0-9;]*m", "", r.stdout)
        failed = tail.split("Failed Tests Details:", 1)[-1] if "Failed Tests Details:" in tail else tail[-4000:]
        problems.append("`turfc --test tests/compat/2.0` failed:\n" + failed.rstrip())
    else:
        total = re.search(r"Total Tests: (\d+)", r.stdout)
        print(f"  runner: {total.group(1) if total else '?'} programs, all as 2.0.0 had them "
              f"({len(by_output)} more are judged by their output alone)")


def check_relaxed(compiler: str, relaxed: dict[str, list[str]], problems: list[str]) -> None:
    for name, codes in relaxed.items():
        p = CORPUS / name
        if not p.is_file() or not p.name.startswith("fail_") or name in read_runs():
            problems.append(f"RELAXED.txt: {name} is not a fail_* program of the corpus")
            continue
        r = subprocess.run([compiler, p.name, "--check", "--allow-unsafe-modules"], cwd=p.parent,
                           stdin=subprocess.DEVNULL, capture_output=True, text=True,
                           errors="replace")
        if not codes:
            if r.returncode != 0:
                problems.append(f"RELAXED.txt: {name} is still rejected, so it is not a "
                                "relaxation; delete the line")
            continue
        # Only part of the program is relaxed: the rest must still be rejected
        # with the codes 2.0.0 gave it.
        expected = expected_codes(p)
        stray = [c for c in codes if c not in expected]
        if stray:
            problems.append(f"RELAXED.txt: {name} relaxes {', '.join(stray)}, which its "
                            "EXPECT-DIAG lines never name")
        seen = set(re.findall(r"\[(E\d{3})\]", re.sub(r"\x1b\[[0-9;]*m", "", r.stdout + r.stderr)))
        if r.returncode == 0:
            problems.append(f"RELAXED.txt: {name} is now accepted as a whole; drop the codes "
                            "from its line")
        still = sorted(set(codes) & seen)
        if still:
            problems.append(f"RELAXED.txt: {name} still reports {', '.join(still)}, so that "
                            "part is not relaxed; take it off the line")
        lost = sorted(expected - set(codes) - seen)
        if lost:
            problems.append(f"RELAXED.txt: {name} no longer reports {', '.join(lost)}, which "
                            "the line does not relax: a program 2.0.0 rejected for it must "
                            "still be")


def check_outputs(compiler: str, flags: list[str], jobs: int, run_timeout: int,
                  reworded: dict[str, list[tuple[re.Pattern, bytes]]],
                  problems: list[str]) -> None:
    runs = read_runs()
    for name in reworded:
        if name not in runs:
            problems.append(f"REWORDED.txt: {name} is not a program that compiled and ran on 2.0.0 "
                            "(RUNS); a rejected one belongs in RELAXED.txt")
    progs = [CORPUS / name for name in sorted(runs)]
    results = run_all(compiler, flags, progs, jobs, run_timeout)
    broken = 0
    for p in progs:
        name = rel(p)
        res = results[p]
        if isinstance(res, tuple):
            problems.append(f"no longer compiles: {name}\n" + res[1].decode(errors="replace")[-1500:])
            broken += 1
            continue
        status, out = res[0]
        for rx, text in reworded.get(name, []):
            out = rx.sub(text, out)
        want_file = p.parent / (p.name + ".expected")
        want = want_file.read_bytes() if want_file.exists() else b""
        if status != runs[name]:
            problems.append(f"exit status changed: {name}: was {runs[name]}, now {status}")
            broken += 1
        elif out != want:
            problems.append(f"output changed: {name}\n--- 2.0.0\n{want.decode(errors='replace')}"
                            f"--- now\n{out.decode(errors='replace')}")
            broken += 1
    print(f"  output: {len(progs) - broken} of {len(progs)} programs print what 2.0.0 printed")


def drop_windows_path() -> None:
    """What scripts/check/wsl_path.sh does, for the links this script starts."""
    if os.environ.get("WSL_DISTRO_NAME"):
        os.environ["PATH"] = ":".join(d for d in os.environ.get("PATH", "").split(":")
                                      if not re.match(r"/mnt/[a-zA-Z](/|$)", d))


def main() -> int:
    drop_windows_path()
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--compiler", default=os.environ.get("TURF_COMPILER") or str(REPO / "build" / "turfc"))
    ap.add_argument("--record", action="store_true")
    args, flags = ap.parse_known_args()
    args.flags = flags
    for f in args.flags:
        if f not in ("-O0", "-O1", "-O2", "-O3", "-Os", "-g"):
            ap.error(f"unknown argument {f!r} (expected -O0|-O1|-O2|-O3|-Os and/or -g)")
    args.compiler = str(Path(args.compiler).resolve())  # programs run in their own directory
    if not Path(args.compiler).is_file():
        print(f"Compiler not found at {args.compiler}. Please build Turf first.", file=sys.stderr)
        return 1
    jobs = int(os.environ.get("TURF_TEST_JOBS") or os.cpu_count() or 2)
    run_timeout = int(os.environ.get("TURF_TEST_TIMEOUT_SEC") or 20)

    if args.record:
        return record(args.compiler, jobs, run_timeout)

    problems: list[str] = []
    print("tests/compat/2.0: the 2.0.0 test tree and what it printed")
    check_frozen(problems)
    if problems:
        # An edited corpus proves nothing about the compiler; say so first.
        print("\nThe corpus is immutable (ROADMAP_v3.0.0.md 5.5.1): a minor that edits a test "
              "to make it pass is a 3.0 change. A new test goes under tests/<NN_topic>/.\n")
        print("\n".join(problems))
        return 1
    relaxed = read_relaxed()
    reworded = read_reworded()
    check_relaxed(args.compiler, relaxed, problems)
    check_runner(args.compiler, args.flags, relaxed, problems)
    check_outputs(args.compiler, args.flags, jobs, run_timeout, reworded, problems)
    if problems:
        print(f"\n{len(problems)} problem(s): a program that compiled on 2.0.0 no longer "
              "compiles or no longer prints the same. A minor cannot do that (V-4).\n")
        print("\n".join(problems))
        return 1
    partly = sum(1 for c in relaxed.values() if c)
    print(f"  relaxed: {len(relaxed) - partly} program(s) 2.0.0 rejected that are now accepted, "
          f"and {partly} rejected now for fewer codes, on the register")
    print(f"  reworded: {len(reworded)} program(s) whose output is deliberately reworded, on the register")
    print("compat corpus holds")
    return 0


if __name__ == "__main__":
    sys.exit(main())
