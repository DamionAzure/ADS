# ADS / ADF: Agnostic Data Space

Agnostic Data Space / Agnostic Data Format: a standalone, language-agnostic
message-passing library over shared memory. Build it once, get `libads.so` /
`ads.dll`, and any language that can load a shared library can send and
receive through it.

> **Status: in development, not my current focus.**
> ADS works and is tested, but I'm not actively working on it right now. Some design decisions still need to be settled before I take it further. Expect the API and region layout to change, and expect the ABI version to bump when they do.

```
ads/
  include/ads.h        <- the entire public API. This is all another language needs.
  src/                  <- Region Manager, Allocator, State Table, Synchronizer, Dispatcher
  examples/             <- C + Python Hello World, ctypes binding
  tests/                <- tests, ABI golden test, run_all.py
  bench/                <- reproducible benchmarks
  docs/                 <- ARCHITECTURE.md, ABI.md, BENCHMARKS.md
  tools/abi_tools.py    <- export/ABI parity checks
  CMakeLists.txt
```

Current ABI version: **4** (see [docs/ABI.md](docs/ABI.md) for the history). Regions from
a different ABI refuse to attach.

Docs: [Architecture](docs/ARCHITECTURE.md) | [ABI rules](docs/ABI.md) | [Benchmarks](docs/BENCHMARKS.md)

## Hello World, two languages

C creates a region and greets; Python attaches (in either start order),
reads it and replies. About 20 lines each: `examples/hello_c.c`,
`examples/hello.py`.

```
bash examples/run_hello.sh
# C: sent greeting to 1:1
# C: got reply: Hello from Python
# Python: got: Hello from C      (line order may vary)
```

## Test and benchmark

```
python3 tests/run_all.py          # all tests (fails on nonzero exit, [FAIL] lines, sanitizer reports)
ctest --test-dir build            # same via CMake
bash bench/run_bench.sh quick     # ~5 s latency/throughput smoke run
```

CI (`.github/workflows/ci.yml`) runs gcc and clang builds, ASan+UBSan, TSan,
a benchmark smoke run and the Hello World. Reference latency on a 2-core VM:
about 2.2 µs median C-to-C round trip (see docs/BENCHMARKS.md).

## ABI safety

The region refuses to attach if the other side's ABI version or struct-layout
fingerprint differs, and `ADS_AbiVersion()` / `ADS_EventSize()` /
`ADS_*FieldOffset()` let FFI bindings verify their struct mirrors at load
time. Read [docs/ABI.md](docs/ABI.md) before writing a binding or changing a struct.

## Build

```
mkdir build && cd build
cmake .. && cmake --build .
```

or directly:

```
# Linux/macOS
gcc -std=c11 -shared -fPIC -DADS_BUILD_DLL -Iinclude -o libads.so src/*.c -lpthread

# Windows (MinGW)
gcc -std=c11 -shared -DADS_BUILD_DLL -Iinclude -o ads.dll src/*.c -lws2_32
```

## Using it from anywhere

`ads.h` is a plain C header with `extern "C"` exports — `ADS_Create`,
`ADS_Send`, `ADS_Receive`, `ADS_ReceiveByKey`, `ADS_ReceiveByTo`, `ADS_Ping`,
`ADS_Sweep`, `ADS_CheckTimeouts`, `ADS_MarkError`, `ADS_Destroy`,
`ADS_GetState`, `ADS_FreeMessage`. Load the library however your language
does FFI (ctypes, `dlopen`/`LoadLibrary`, a `.def`/import-lib linker step,
whatever) and call those. That's the entire integration surface.

```c
ADS_Create(573, ADS_MODE_STATIC, 5 * 1024 * 1024);
ADS_Send(573, 1, 0, 1, 1, "notify", "greet", "string", "Var1", "hi", 3);
ADSMessage m;
ADS_Receive(573, 1, 1, &m);
ADS_ReceiveByKey(573, "Var1", &m);
ADS_FreeMessage(&m);
```

No ADS region ever exists until `ADS_Create` is called for its id — there's
no implicit "region 0" anymore, and nothing spawns without an explicit call.

---

## Architecture

### Processes and shared memory

![Processes and shared memory](docs/diagrams/ads-containers.svg)

### Inside libads

![Inside libads](docs/diagrams/ads-components.svg)

### Life of one slot

![Life of one slot](docs/diagrams/ads-slot-states.svg)

### Send and receive

```mermaid
sequenceDiagram
    participant S as Sender
    participant R as Shared region
    participant V as Receiver
    S->>R: ADS_Send (lock, copy in, unlock)
    R-->>S: address, or an error
    V->>R: ADS_Receive (lock, copy out, free slot)
    R-->>V: message copy, or ADS_ERR_EMPTY
    V->>V: ADS_FreeMessage
```

### Where a value is stored

```mermaid
flowchart TD
    A[ADS_Send] --> B{Value over 398 bytes?}
    B -- No --> C[Copy into the slot]
    B -- Yes --> D{Free arena block fits?}
    D -- Yes --> E[Reuse it]
    D -- No --> F{Arena can take it?}
    F -- Yes --> G[Append, growing if needed]
    F -- No --> H[ADS_ERR_ARENA_FULL]
    E --> I[Slot holds a reference, POINTER bit set]
    G --> I
```

### Ping and pong

```mermaid
sequenceDiagram
    participant A as Process A
    participant R as Occupied slot
    participant B as Process B
    A->>R: ADS_Ping (sets PING)
    B->>R: ADS_GetState (sees PING)
    B->>R: ADS_Pong (sets PONG)
    A->>R: ADS_GetState (sees PONG)
```

Both flags stay set until the slot is freed, so this works once per message.

### Auto-addressing and reservations

```mermaid
flowchart TD
    A[ADS_Send] --> B{Explicit address?}
    B -- Yes --> C{Free?}
    C -- Yes --> D[Use it, even if reserved]
    C -- No --> E[ADS_ERR_INVALID_ADDR]
    B -- No --> F{Free address not reserved by another sender?}
    F -- Yes --> G[Use it]
    F -- No --> H[ADS_ERR_FULL]
```

### Leases and dead processes

```mermaid
sequenceDiagram
    participant P as Process
    participant R as Shared region
    participant H as Housekeeper
    P->>R: ADS_Create or ADS_Attach (take a lease)
    P->>R: any call (renews the lease)
    Note over P: Process dies without ADS_Destroy
    H->>R: ADS_SweepDeadAttachments
    R-->>H: number of stale leases reclaimed
```

### Housekeeping

![Housekeeping](docs/diagrams/ads-housekeeping.svg)

Note: `ADS_CheckTimeouts` only marks slots that are occupied but incomplete, and `ADS_Send` never leaves a slot in that state today.

---

## Design
### 1. State Table

DBID:DRID maps **1:1 directly to a physical slot**: 256×256 = 65,536
addresses, no ring buffer, no indirection. The table holds a **1-byte status
flag per address**. The byte at `state[i]` and the record at `slots[i]`
always describe the same address.

Bit layout:

| Binary      | Hex    | Meaning                                          |
|-------------|--------|---------------------------------------------------|
| `0000 0000` | `0x00` | FREE — completely free                             |
| `1000 0000` | `0x80` | OCCUPIED — occupied, clear of any states           |
| `1100 0000` | `0xC0` | OCCUPIED + COMPLETE                                |
| `1100 0100` | `0xC4` | OCCUPIED + COMPLETE + PING (1 ping pending)        |
| `1101 0100` | `0xD4` | OCCUPIED + COMPLETE + PING + PONG (ping answered)   |
| `1100 0010` | `0xC2` | OCCUPIED + COMPLETE + TIMEOUT                      |
| `...  ...1` | `+0x01`| CLEAN — sweep me: reclaim to `0x00` once truly done |

```
bit7 OCCUPIED   bit6 COMPLETE   bit5 reserved   bit4 PONG
bit3 POINTER*   bit2 PING       bit1 TIMEOUT    bit0 CLEAN
```

Two rules baked into the Dispatcher: **TIMEOUT always implies
COMPLETE** (a timed-out request is a completed one, just unhappily), and
**ERROR is the same bit as TIMEOUT** — `ADS_MarkError` sets exactly what
`ADS_CheckTimeouts` would have set. Bit 4 is PONG, set by `ADS_Pong` to
answer a ping. Bit 5 is unassigned (a natural
candidate for it is a per-address lock, so two hot addresses in the
same region stop contending on one region-wide spinlock).

`*` **bit3 (POINTER) is this implementation's own addition**, using one of
the reserved bits: it marks "this slot's Value field holds an arena
reference, not inline data" (see overflow, below). It's invisible outside
`ads_dispatcher.c` — `ADS_Receive`/`ADS_Peek` resolve it transparently.

### 2. Direct 1:1 addressing, no ring buffer

Each byte in the State Table *is* an address: `000:000` is one byte,
`255:255` is another. `ads_region.c` allocates the full 65,536-slot table up
front as one fixed-size mapping (~35.7 MB total: state table, indexes, lease
table, 32 MB of 512-byte slots). There is no head/tail/wraparound
bookkeeping. An address is either FREE or it isn't. Auto-assignment (when a
Send doesn't specify DBID:DRID) takes the next FREE address from a per-DBID
free index.

### 3. ADF wire format: 512 bytes, Type and Key as their own fields

```
512B:  to(1) from(1) dbid(1) drid(1) verb(20) fn(40) type(12) key(36) value_len(2) value(398)
```

Character capacities are 19/39/11/35 (verb/fn/type/key) and the inline value
is up to 398 bytes. Over-long verb, fn and type text is silently truncated;
over-long keys are hashed to a short form (see below).

Type and Key have **dedicated fields on the wire**, so Value is the value and
nothing else. Key is what `ADS_ReceiveByKey` matches against, for example
`ADS_ReceiveByKey(573, "Var1", &m)`.

### 4. Every address is usable

Almost every one of the 65,536 DBID:DRID combinations is addressable (`0:5`,
`7:0` are fine, and `0` is a valid participant id). The one exception: a Send
with both DBID and DRID `0` means "pick one for me" (auto-assign), so `0:0`
can't be addressed explicitly.

### 5. Overflow: values over 398 bytes

If `value_len > 398`, `ADS_Send` copies the value into the region's
**overflow arena** instead of the slot, sets the `POINTER` bit, and stores
a small `{magic, offset, length}` reference (well under 398 bytes) in the
slot's Value field. `ADS_Receive`/`ADS_Peek` check that bit and copy the
real payload back out transparently — callers never see the indirection.

Because ADS regions are OS shared memory, a *raw pointer* can't cross the
process boundary safely (a translator process in another language would
be dereferencing garbage). The reference is a **byte offset into the
arena's own mapping**, not a pointer — valid for every process that has
the same arena attached, exactly like the slot table itself.

### 6. `ADS_Create(id, mode, size)` — three allocation modes

The 65,536-slot table is **always** the same fixed ~35.7 MB, in every mode —
allocation mode only governs the **overflow arena**:

| Mode      | `size` meaning                                                   |
|-----------|--------------------------------------------------------------------|
| `Static`  | Arena is exactly `size` bytes, allocated once, never grows. Overflow beyond it is rejected (`ADS_ERR_ARENA_FULL`). |
| `Dynamic` | No `size` (pass `0`). Arena starts small (64 KB) and grows on demand (capped at 1 GB; 256 MB on Windows). |
| `Auto`    | `size` is a **ceiling**, not an up-front reservation. Arena starts small and grows like Dynamic, but rejects once it would exceed the ceiling. |

```c
ADS_Create(573,     ADS_MODE_STATIC,  5 * 1024 * 1024);
ADS_Create(3415232, ADS_MODE_DYNAMIC, 0);
ADS_Create(31,       ADS_MODE_AUTO,    6 * 1024 * 1024);
```

Growth never relocates the fixed slot table (a separate mapping from the
arena), and on POSIX it never relocates the arena's base pointer either —
the arena's full address-space ceiling is reserved sparsely up front (no
physical memory cost until touched), and growth just extends how much of
that reservation is committed.

---

## Runtime components

| Component        | File                  | Responsibility                                            |
|-------------------|-----------------------|-------------------------------------------------------------|
| Region Manager    | `src/ads_region.c`    | Opens/creates/attaches/destroys the N ADS regions; owns the shared-memory mapping and arena growth. |
| Allocator         | `src/ads_allocator.c` | Carves up the overflow arena (bump + first-fit free list) for values > 398 bytes. |
| State Table       | `src/ads_state_table.c` | The 1-byte-per-address status encoding described above.  |
| Synchronizer      | `src/ads_synchronizer.c` | Region-wide spinlock (TTAS + backoff). Deliberately simple — the seam for a future per-address lock (bit 5) is already there. |
| Dispatcher        | `src/ads_dispatcher.c` | Everything with actual message-routing logic: Send (explicit + auto-address), Receive by address/key/to, Ping, Sweep, timeout detection. |

`src/ads_api.c` is the thin glue that turns the public `ads.h` calls into
calls against the above — argument checks and region lookups, nothing else.

---

## Known simplifications / upgrade paths (flagged honestly, not hidden)

- **Key and `to` lookups are indexed** (hash table / per-recipient chains
  maintained under the region lock), not linear scans.
- **Long keys are hashed to a short form** (>35 chars: 18-char prefix + `~` + 64-bit hash), consistently on Send and lookups; verb/fn/type just truncate (19/39/11).
- **The Synchronizer is one spinlock per region.** Bit 5 of the State
  Table is reserved specifically so a future revision can add a per-address
  lock without changing the wire format.
- **The free-list allocator is first-fit, not size-class based.** Correct,
  not clever — overflow values are the exception path, not the common one.
- **`ADS_CheckTimeouts` / `ADS_Sweep` are pull-based**, not a background
  thread inside the library. Call them from whatever event loop owns
  cleanup (an application's main loop is a natural place) or from any
  participant on any cadence that suits it.

---
