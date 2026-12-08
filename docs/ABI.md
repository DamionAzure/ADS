# ADS ABI: what is protected, and how

ADS shares raw memory between processes, and often between languages. If
two parties disagree about a struct's layout, nothing errors: one writes
where the other isn't looking and memory is silently corrupted. (This
actually happened: a client's Python mirror of `ADSEvent` was 8 bytes
short, the library wrote 552 bytes into a 544-byte buffer, and the server
crashed with heap corruption.) So the layout is defended in layers.

## The layers

| # | Guard | Catches | Where |
|---|---|---|---|
| 1 | `libads.so.<ABI>` soname | a program linked against one ABI loading another | CMake reads the version from `ads_internal.h` |
| 2 | `ADS_ABI_VERSION` stamped in the region | two builds meeting on one region that deliberately differ | `ADS_Attach` -> `ADS_ERR_VERSION_MISMATCH` |
| 3 | **layout fingerprint** stamped in the region | the layout changed but nobody bumped the number | same check; computed from real `offsetof`/`sizeof` values |
| 4 | `ADS_AbiVersion()`, `ADS_EventSize()`, `ADS_MessageSize()`, `ADS_*FieldOffset()`, `ADS_LayoutFingerprint()` | a hand-written binding whose struct mirror drifted | binding checks at load time (examples below) |
| 5 | `tests/abi_golden.h` + `tests/abi_layout_test.c` | an accidental layout change, and a layout change without a version bump | CI fails until a person updates both |
| 6 | `tools/abi_tools.py` | exports out of step with `ads.h`; stale `ads.def` | CI |
| 7 | `_Static_assert`s on slot, event, lease and message sizes | compile-time slips | `ads_api.c`, `ads_region.c` |

The fingerprint is an FNV-1a hash of: pointer size, `sizeof` of the region
header, slot, event, message and lease structs, the array-dimension
constants, **every region-header member's offset**, and a byte-order probe.
It was verified identical across gcc and clang at `-O0`, `-O2`, ASan/UBSan
and TSan. A region created by a build with a different fingerprint is
refused even if the version number matches.

`ADS_Attach` distinguishes the two failure meanings: `ADS_ERR_NOT_FOUND`
also covers "creator still initializing" (retry), while
`ADS_ERR_VERSION_MISMATCH` means permanently incompatible (never retry).

## If you change a layout

1. Change it.
2. `python3 tests/run_all.py --only abi_layout_test` fails and prints the new
   fingerprint.
3. Bump `ADS_ABI_VERSION` in `src/ads_internal.h` with a note saying why.
4. Put the new version and fingerprint in `tests/abi_golden.h`.
5. Update every binding that mirrors an affected struct: any hand-written
   `ADSEvent` mirror, `examples/ads_ctypes.py`, and JNI structs.
6. Regenerate `ads.def` (`python3 tools/abi_tools.py gen-def`) and rebuild
   every shipped DLL/binary from the same tree.

The test cannot see *semantic* changes with an identical layout (a flag
bit that now means something else). Those need a manual bump.

## Binding authors: the handshake

Any binding that mirrors `ADSMessage` or `ADSEvent` must verify the mirror
at load, before the first call that writes into it. Python:

```python
if lib.ADS_MessageSize() != ctypes.sizeof(ADSMessage):
    raise RuntimeError("ADSMessage mirror is stale")
for name, *_ in ADSMessage._fields_:
    c = "from" if name == "from_" else name
    if lib.ADS_MessageFieldOffset(c.encode()) != getattr(ADSMessage, name).offset:
        raise RuntimeError(f"ADSMessage.{c} offset mismatch")
```

`examples/ads_ctypes.py` is a complete, working version. `ADSEvent` is the
same with `ADS_EventSize` / `ADS_EventFieldOffset`. In C, compare
`ADS_EventSize()` with `sizeof(ADSEvent)` at startup (as a C client should) in case header and library came from different builds.

## History

| ABI | Change |
|---|---|
| 1 | initial versioned layout |
| 2 | added `last_send_seq[]` for `ADSEvent.send_seq` |
| 3 | per-DBID free-address index (`free_bucket_head[]`, `free_chain_next/prev[]`): O(1) auto-assign. This is the author's original ABI 3, recovered from `ADS_ABI3_and_XABI4.zip` |
| 4 | cache-line isolation of the lock and each lease; layout fingerprint; introspection exports |

The sharded-lock experiment (`XABI 4` in the author's bundle) stamps
`9000 + shard_count` as its version so it can never attach to a canonical
region. If it is ever adopted it would be ABI 5 on this numbering, since
this tree's 4 now exists.

## Not covered

- Windows: the code path exists, but no Windows build or test was run
  while writing this. The CI job is `continue-on-error` until it is.
- 32-bit builds: the fingerprint includes pointer size so they cannot
  silently mix with 64-bit, but 32-bit isn't tested.
- There is no cross-version compatibility story, by design.
