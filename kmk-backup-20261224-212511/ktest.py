#!/usr/bin/env python3
"""ktest - zero-dependency automated TUI/behavior tests for kmk.

Usage: python ktest.py [--kmk PATH] [--case NAME] [--verbose] [--keep]
Each case creates its own temporary project and drives the real kmk.exe.
"""
import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile

ANSI = re.compile(rb"\x1b\[[0-9;?]*[ -/]*[@-~]")


def run_case(kmk, root, makefile, args, env_extra=None, timeout=25):
    work = tempfile.mkdtemp(prefix="ktest-", dir=root)
    with open(os.path.join(work, "Makefile"), "w", encoding="utf-8", newline="\n") as f:
        f.write(makefile)
    env = os.environ.copy()
    env.update({"KMK_TUI": "1", "KMK_COLS": "100", "KMK_LINES": "32"})
    env.pop("KMK_PLAIN", None)
    if env_extra:
        env.update(env_extra)
    cmd = [kmk, "-MakeMode"] + args
    p = subprocess.run(cmd, cwd=work, env=env, stdout=subprocess.PIPE,
                       stderr=subprocess.PIPE, timeout=timeout)
    out = p.stdout
    frames = [ANSI.sub(b"", x).decode("utf-8", "replace")
              for x in out.split(b"\x1b[H") if x.strip()]
    return p.returncode, out, p.stderr, frames, work


def case_success(kmk, root, verbose):
    mf = "all:\n\t@echo KTEST_ONE\n\t@echo KTEST_TWO\n\t@echo KTEST_THREE\n"
    rc, raw, err, frames, _ = run_case(
        kmk, root, mf, ["-Target", "all", "-Process", "1", "-Delay", "60",
                        "-Refresh", "20"])
    final = frames[-1] if frames else ""
    checks = {
        "exit=0": rc == 0,
        "ANSI frames captured": len(frames) >= 2,
        "rounded border": "╭" in final and "╰" in final,
        "SUCCESS in final frame": "SUCCESS" in final,
        "command output visible": "KTEST_ONE" in final,
        "command history retained": "Commands" in final,
        "color escapes present": b"\x1b[" in raw and len(set(re.findall(rb"\x1b\[([0-9;]+)m", raw))) >= 2,
        "no stderr": not err.strip(),
    }
    if verbose:
        print(final[-2000:])
    return checks


def case_failure(kmk, root, verbose):
    mf = "all:\n\t@echo BEFORE_FAIL\n\t@exit 7\n\t@echo NEVER>marker.txt\n"
    rc, raw, err, frames, work = run_case(
        kmk, root, mf, ["-Target", "all", "-Process", "1", "-Refresh", "20"])
    final = frames[-1] if frames else ""
    if verbose:
        print(final[-2000:])
    return {
        "nonzero exit": rc != 0,
        "FAILED in final frame": "FAILED" in final,
        "prior output shown": "BEFORE_FAIL" in final,
        "later recipe line not run": not os.path.exists(os.path.join(work, "marker.txt")),
        "rounded border": "╭" in final and "╰" in final,
    }


def case_incremental(kmk, root, verbose):
    mf = "out.txt: in.txt\n\t@echo making\n\t@echo data>out.txt\n"
    work = tempfile.mkdtemp(prefix="ktest-incremental-", dir=root)
    with open(os.path.join(work, "Makefile"), "w", encoding="utf-8", newline="\n") as f:
        f.write(mf)
    with open(os.path.join(work, "in.txt"), "w", encoding="utf-8") as f:
        f.write("x\n")
    env = os.environ.copy()
    env.update({"KMK_PLAIN": "1"})
    cmd = [kmk, "-MakeMode", "-Target", "out.txt", "-Process", "1"]
    a = subprocess.run(cmd, cwd=work, env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=20)
    b = subprocess.run(cmd, cwd=work, env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=20)
    ta = a.stdout.decode("utf-8", "replace")
    tb = b.stdout.decode("utf-8", "replace")
    return {
        "first build success": a.returncode == 0 and "[run ]" in ta and "SUCCESS" in ta,
        "output created": os.path.exists(os.path.join(work, "out.txt")),
        "second build success": b.returncode == 0 and "SUCCESS" in tb,
        "second build no-op": "[run ]" not in tb,
    }


def case_parallel(kmk, root, verbose):
    mf = "all:\n\t@echo J1\n\t@echo J2\n\t@echo J3\n\t@echo J4\n"
    rc, raw, err, frames, _ = run_case(
        kmk, root, mf, ["-Target", "all", "-Process", "4", "-Delay", "50",
                        "-Refresh", "20"])
    final = frames[-1] if frames else ""
    if verbose:
        print(final[-2500:])
    return {
        "exit=0": rc == 0,
        "jobs 1 title because Delay is serial pacing": "jobs 1" in final,
        "all outputs visible": all(x in final for x in ("J1", "J2", "J3", "J4")),
        "final SUCCESS": "SUCCESS" in final,
        "multiple frames": len(frames) >= 2,
    }


CASES = {
    "success": case_success,
    "failure": case_failure,
    "incremental": case_incremental,
    "parallel": case_parallel,
}


def main():
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    except Exception:
        pass
    here = os.path.dirname(os.path.abspath(__file__))
    ap = argparse.ArgumentParser(description="Automated TUI/behavior tests for kmk")
    ap.add_argument("--kmk", default=os.path.join(here, "kmk.exe"))
    ap.add_argument("--case", action="append", choices=sorted(CASES),
                    help="run only this case (repeatable)")
    ap.add_argument("--verbose", action="store_true")
    ap.add_argument("--keep", action="store_true", help="keep generated temp projects")
    args = ap.parse_args()
    kmk = os.path.abspath(args.kmk)
    if not os.path.isfile(kmk):
        print("ktest: kmk executable not found: " + kmk)
        return 2
    root = tempfile.mkdtemp(prefix="ktest-root-")
    selected = args.case or list(CASES)
    failed = 0
    try:
        for name in selected:
            try:
                checks = CASES[name](kmk, root, args.verbose)
            except Exception as exc:
                checks = {"no exception": False}
                print("EXCEPTION: %r" % (exc,))
            bad = [k for k, ok in checks.items() if not ok]
            print("[%s] %s" % ("PASS" if not bad else "FAIL", name))
            for k, ok in checks.items():
                print("  %s %s" % ("ok  " if ok else "FAIL", k))
            if bad:
                failed += 1
    finally:
        if args.keep:
            print("kept:", root)
        else:
            shutil.rmtree(root, ignore_errors=True)
    print("\n%d passed, %d failed" % (len(selected) - failed, failed))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
