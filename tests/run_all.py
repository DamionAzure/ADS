#!/usr/bin/env python3
"""run_all.py -- build and run every ADS test, with a pass/fail that MEANS
something. Most of the tests print "[FAIL]" lines but historically returned
0 regardless, so a plain exit-code loop (or CI) would pass a broken build.
A test passes here only if it exits 0, does not time out, AND prints no
line starting with "[FAIL]".

  python3 tests/run_all.py                         # gcc -O1, white-box build
  python3 tests/run_all.py --cc clang
  python3 tests/run_all.py --cflags="-fsanitize=thread -O1 -g"
  python3 tests/run_all.py --only abi_layout_test,lifecycle
Tests are compiled together with src/*.c (so internal-symbol tests work too).
"""
import argparse, glob, os, re, shutil, subprocess, sys, tempfile, threading, time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
TESTS = ROOT / "tests"

# Tests that must run as two separate processes, in order (fork() would
# inherit the first process's in-memory region table; see the .c headers).
PAIRS = {
    "abi_mismatch_version":     [("abi_mismatch_setup", ["version"]),     ("abi_mismatch_attach", ["version"])],
    "abi_mismatch_fingerprint": [("abi_mismatch_setup", ["fingerprint"]), ("abi_mismatch_attach", ["fingerprint"])],
    "crash_survivor":           [("crash_sim", []),                        ("survivor", [])],
}
# Windows (and `--win-pairs`, which forces this on any OS so it can be tried elsewhere): a named region only
# lives while some process holds it, so the first half runs as a background KEEPER (3rd field True) that prints
# READY and stays alive; the runner stops it when the job ends.
PAIRS_NT = {
    "abi_mismatch_version":     [("abi_mismatch_setup", ["version", "hold"], True),     ("abi_mismatch_attach", ["version"], False)],
    "abi_mismatch_fingerprint": [("abi_mismatch_setup", ["fingerprint", "hold"], True), ("abi_mismatch_attach", ["fingerprint"], False)],
    "crash_survivor":           [("crash_sim", ["keep"], True), ("crash_sim", ["attach"], False), ("survivor", ["keeper"], False)],
}
PAIRED_SOURCES = {"abi_mismatch_setup", "abi_mismatch_attach", "crash_sim", "survivor"}

def clean_shm():
    for p in glob.glob("/dev/shm/ads_*"):
        try: os.unlink(p)
        except OSError: pass

def build(cc, cflags, name, outdir):
    exe = outdir / name
    cmd = [cc, "-std=gnu11", "-Wall", "-Wextra", "-Wno-unused-parameter", *cflags,
           f"-I{ROOT/'include'}", f"-I{ROOT/'src'}", f"-I{TESTS}",
           "-o", str(exe), str(TESTS / f"{name}.c"), *map(str, sorted((ROOT/'src').glob("*.c"))), "-lpthread", "-lm"]
    r = subprocess.run(cmd, capture_output=True, text=True)
    return exe, r

def run(exe, args, timeout):
    env = dict(os.environ, ASAN_OPTIONS="detect_leaks=0")
    t0 = time.time()
    try:
        r = subprocess.run([str(exe), *args], capture_output=True, text=True, timeout=timeout, env=env)
        out, rc = r.stdout + r.stderr, r.returncode
    except subprocess.TimeoutExpired as e:
        out, rc = (e.stdout or b"").decode(errors="replace") if isinstance(e.stdout, bytes) else (e.stdout or ""), "TIMEOUT"
    return rc, out, time.time() - t0

FAIL_LINE = re.compile(r"^\s*\[FAIL\]", re.M)
SAN_LINE = re.compile(r"ERROR: AddressSanitizer|runtime error:|WARNING: ThreadSanitizer")

def start_keeper(exe, args, timeout=30):
    """Start a long-lived helper; returns (process, became_ready, captured_lines). Keeps draining its output."""
    p = subprocess.Popen([str(exe), *args], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                         env=dict(os.environ, ASAN_OPTIONS="detect_leaks=0"))
    ready, lines = threading.Event(), []
    def pump():
        for line in p.stdout:
            lines.append(line)
            if line.strip() == "READY": ready.set()
    threading.Thread(target=pump, daemon=True).start()
    return p, ready.wait(timeout), lines

def verdict(rc, out):
    if rc == "TIMEOUT": return "TIMEOUT"
    if rc != 0: return f"exit {rc}"
    if FAIL_LINE.search(out): return "[FAIL] line in output"
    if SAN_LINE.search(out): return "sanitizer report"
    return None

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--cc", default=os.environ.get("CC", "gcc"))
    ap.add_argument("--cflags", default="-O1 -g")
    ap.add_argument("--only", default="")
    ap.add_argument("--timeout", type=int, default=180)
    ap.add_argument("--win-pairs", action="store_true", help="run the two-process tests the Windows way (background keeper)")
    ap.add_argument("-v", "--verbose", action="store_true")
    a = ap.parse_args()
    cflags = a.cflags.split()
    use_nt = os.name == "nt" or a.win_pairs
    if os.name == "nt" and "-DADS_BUILD_DLL" not in cflags: cflags.append("-DADS_BUILD_DLL")   # sources are compiled in, not imported
    only = {x for x in a.only.split(",") if x}
    skip = {"demo_receiver", "demo_sender"}                      # Python demos, not tests
    names = sorted(p.stem for p in TESTS.glob("*.c") if p.stem not in skip and p.stem not in PAIRED_SOURCES)
    pairs = PAIRS_NT if use_nt else {k: [(s, ar, False) for s, ar in v] for k, v in PAIRS.items()}
    jobs = [(n, [(n, [], False)]) for n in names] + list(pairs.items())
    if only: jobs = [j for j in jobs if j[0] in only]

    out_dir = Path(tempfile.mkdtemp(prefix="ads_tests_"))
    results, built = [], {}
    # Build everything up front: lazily building a pair's second half after
    # its first half has run adds compile time between the two processes
    # and can hide timing-sensitive failures.
    for label, steps in jobs:
        for src, *_ in steps:
            if src not in built: built[src] = build(a.cc, cflags, src, out_dir)
    for label, steps in jobs:
        clean_shm()
        bad, tail = None, ""
        keepers = []
        try:
            for src, args, background in steps:
                if src not in built:
                    built[src] = build(a.cc, cflags, src, out_dir)
                exe, br = built[src]
                if br.returncode != 0:
                    bad, tail = "build failed", br.stderr[-1500:]; break
                if background:
                    p, ok, lines = start_keeper(exe, args)
                    keepers.append(p)
                    if not ok: bad, tail = "keeper never became ready", "".join(lines)[-1500:]; break
                    continue
                rc, out, dt = run(exe, args, a.timeout)
                v = verdict(rc, out)
                if v: bad, tail = v, out[-1500:]; break
        finally:
            for p in keepers:
                p.kill()
                try: p.wait(10)
                except Exception: pass
        results.append((label, bad, tail))
        print(f"{'FAIL' if bad else ' ok '}  {label}" + (f"   <- {bad}" if bad else ""), flush=True)
        if bad and a.verbose: print(tail)
    clean_shm(); shutil.rmtree(out_dir, ignore_errors=True)
    failed = [r for r in results if r[1]]
    print(f"\n{len(results)-len(failed)}/{len(results)} passed")
    for label, bad, tail in failed:
        print(f"\n--- {label}: {bad}\n{tail}")
    return 1 if failed else 0

sys.exit(main())
