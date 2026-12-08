#!/usr/bin/env python3
"""bench_py.py -- Python <-> C round trip over ADS, via ctypes.

Python plays the "ping" side; a C pong process (bench_pingpong --role pong)
echoes. This is the cost a Python user actually pays: ctypes call overhead
is in the number, and it is reported honestly as such. It also uses the
ABI handshake (ADS_MessageSize / ADS_MessageFieldOffset) the way every
hand-written binding should: refuse to run if the mirrored ADSMessage
doesn't match the library.

  python3 bench/bench_py.py --lib build/libads.so --pong build/bench_pingpong [--rounds 20000]
"""
import argparse, ctypes, os, statistics, subprocess, sys, time

class ADSMessage(ctypes.Structure):          # mirror of include/ads.h ADSMessage
    _fields_ = [("to", ctypes.c_uint8), ("from_", ctypes.c_uint8),
                ("dbid", ctypes.c_uint8), ("drid", ctypes.c_uint8),
                ("verb", ctypes.c_char * 20), ("fn", ctypes.c_char * 40),
                ("type", ctypes.c_char * 12), ("key", ctypes.c_char * 36),
                ("value", ctypes.c_void_p), ("value_len", ctypes.c_uint32)]

def load(path):
    lib = ctypes.CDLL(os.path.abspath(path))
    lib.ADS_MessageSize.restype = ctypes.c_uint32
    lib.ADS_MessageFieldOffset.restype = ctypes.c_int32
    lib.ADS_MessageFieldOffset.argtypes = [ctypes.c_char_p]
    if lib.ADS_MessageSize() != ctypes.sizeof(ADSMessage):
        sys.exit(f"ABI mismatch: libads ADSMessage={lib.ADS_MessageSize()} bytes, ctypes={ctypes.sizeof(ADSMessage)}")
    for name, *_ in ADSMessage._fields_:
        c_name = "from" if name == "from_" else name
        if lib.ADS_MessageFieldOffset(c_name.encode()) != getattr(ADSMessage, name).offset:
            sys.exit(f"ABI mismatch: ADSMessage.{c_name} offset differs from libads")
    i64, u8, u32 = ctypes.c_int64, ctypes.c_uint8, ctypes.c_uint32
    lib.ADS_Create.argtypes = [i64, ctypes.c_int, ctypes.c_uint64]
    lib.ADS_Destroy.argtypes = [i64]
    lib.ADS_Send.argtypes = [i64, u8, u8, u8, u8, ctypes.c_char_p, ctypes.c_char_p,
                             ctypes.c_char_p, ctypes.c_char_p, ctypes.c_char_p, u32]
    lib.ADS_Receive.argtypes = [i64, u8, u8, ctypes.POINTER(ADSMessage)]
    lib.ADS_FreeMessage.argtypes = [ctypes.POINTER(ADSMessage)]
    return lib

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--lib", required=True); ap.add_argument("--pong", required=True)
    ap.add_argument("--rounds", type=int, default=20000); ap.add_argument("--warmup", type=int, default=1000)
    ap.add_argument("--id", type=int, default=424243)
    a = ap.parse_args()
    lib = load(a.lib)
    ADS_MODE_DYNAMIC = 1
    if lib.ADS_Create(a.id, ADS_MODE_DYNAMIC, 0) != 0: sys.exit("ADS_Create failed (stale region in /dev/shm?)")
    pong = subprocess.Popen([a.pong, "--role", "pong", "--pair", "0", "--id", str(a.id), "--wait", "yield", "--pairs", "1"])
    send, recv, free = lib.ADS_Send, lib.ADS_Receive, lib.ADS_FreeMessage
    m, ns, samples, fails, pc = ADSMessage(), a.id, [], 0, time.perf_counter_ns
    payload = b"x" * 16
    try:
        for i in range(a.warmup + a.rounds):
            t0 = pc()
            if send(ns, 1, 2, 1, 0, b"call", b"ping", b"string", b"k", payload, len(payload)) < 0: fails += 1; continue
            while recv(ns, 1, 1, ctypes.byref(m)) != 0: os.sched_yield()
            t1 = pc(); free(ctypes.byref(m))
            if i >= a.warmup: samples.append(t1 - t0)
        send(ns, 1, 2, 1, 0, b"stop", b"stop", b"string", b"k", b"", 0)
        pong.wait(timeout=10)
    finally:
        if pong.poll() is None: pong.kill()
        lib.ADS_Destroy(ns)
    s = sorted(samples); q = lambda p: s[min(len(s) - 1, int(p / 100 * len(s)))]
    print(f"ADS round trip, Python(ctypes) <-> C pong, payload 16 B, {len(s)} samples, failures {fails}")
    print(f"  min {s[0]:>8} ns   p50 {q(50):>8} ns   p90 {q(90):>8} ns")
    print(f"  p99 {q(99):>8} ns   p99.9 {q(99.9):>6} ns   max {s[-1]:>8} ns   mean {statistics.mean(s):.0f} ns")
    return 1 if fails else 0

sys.exit(main())
