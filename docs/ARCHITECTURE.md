# ADS architecture

Everything below was checked against the source and, where it states a
number, against a running build. Where a number comes from your own
documentation instead, it says so.

## What ADS is, and is not

ADS is a **shared-memory mailbox** library: a C shared library
(`libads.so` / `ads.dll`) that lets separate processes, written in any
language that can call C, exchange small messages through a region of OS
shared memory. Send puts a message at an address; receive takes it out.

It is **not** a broker (no thread answers requests; each caller runs the
library code itself, under a lock), **not** a lock-free structure (almost
every call serializes on one region-wide spinlock), and **not** a
shared-variable store (receive consumes; `ADS_Peek` reads without
consuming but still takes the lock).

## A region

`ADS_Create(id, mode, size)` makes a region named by a 64-bit `id`. On
Linux a region is up to three POSIX shared-memory objects under
`/dev/shm`, created with mode `0600` (so only the same user can attach):

| Object | Contents | Size |
|---|---|---|
| `ads_<id>_hdr` | the whole fixed-size region: header, state table, indexes, 65,536 slots | 35.7 MB (sparse: pages cost memory only when touched) |
| `ads_<id>_arena` | overflow storage for values that don't fit inline | starts at 64 KB, grows by mode |
| `ads_<id>_events` | observer event ring | only exists once someone calls `ADS_ObserverAttach` |

Every other process joins with `ADS_Attach(id)`, which returns
`ADS_ERR_NOT_FOUND` until the creator has finished initializing. That makes
`while (ADS_Attach(id) == ADS_ERR_NOT_FOUND) sleep();` the correct way to
wait for a region, in any start order.

## Addressing: `dbid:drid`

An address is two bytes, `dbid` (0-255) and `drid` (0-255): 65,536
addresses. The address *is* the slot index (`dbid * 256 + drid`); there is
no lookup table and no ring buffer. One byte of status per address says
what the slot holds. `ADS_Send` to `dbid=0, drid=0` means "pick any free
address for me" (auto-assign) and returns the address it chose, packed as
`(dbid << 8) | drid`. That is why `0:0` can never be used explicitly.

## The slot: 512 bytes, fixed

```
to(1) from(1) dbid(1) drid(1)   verb(20) fn(40) type(12) key(36)   value_len(2)  value(398)
```

| Field | Capacity | Notes |
|---|---|---|
| `to`, `from` | 0-255 | participant ids; yours to assign |
| `verb` | 19 chars | e.g. `call`, `reply`, `notify` |
| `fn` | 39 chars | function / topic name |
| `type` | 11 chars | a type tag for the receiver, e.g. `string`, `uint16` |
| `key` | 35 chars | variable name; what `ADS_ReceiveByKey` matches |
| `value` | 398 bytes inline | larger values spill to the arena transparently |

**Over-long `verb`, `fn` and `type` are truncated** (cosmetic). **A `key`
over 35 characters is hashed to a short form**: first 18 characters, `~`, then
16 hex digits of a 64-bit FNV-1a hash of the whole name (35 characters).
Send and every by-key lookup apply the same mapping, so a long name always
finds itself and two long names differing only at the end don't collide
(verified in `tests/long_key_test.c`). The key a receiver sees is the short
form; put the full name in the value if it is needed. `ADS_ShortenKey(name, out)` returns the stored form, so receivers and bindings can compare a received key with a long name without re-implementing the hash. The layout ABI is unchanged.

## The state byte

One byte per address:

```
bit7 OCCUPIED  bit6 COMPLETE  bit5 reserved  bit4 PONG
bit3 POINTER   bit2 PING      bit1 TIMEOUT   bit0 CLEAN
```

`0x00` free, `0xC0` occupied and complete, `0xC4` plus a pending ping,
`0xD4` ping answered (`ADS_Pong` sets bit 4), `0xC2` timed out. TIMEOUT always implies COMPLETE; `ADS_MarkError` sets the
same bit as a timeout. POINTER means the slot's value field holds an
arena reference instead of data (callers never see this; receive and peek
resolve it). Bit 5 is reserved for a future per-address lock.

## Life of a message

1. **Send** claims the address (or auto-assigns one), copies the fields
   in, spills the value to the arena if it exceeds 398 bytes, then marks
   the slot OCCUPIED+COMPLETE. Sending to an occupied address fails with
   `ADS_ERR_INVALID_ADDR`.
2. **Receive** (by address, by key, or by `to`) returns a copy and frees
   the slot. A slot that is occupied but not yet complete reads as
   `ADS_ERR_EMPTY`. `ADS_Peek*` copies without freeing.
3. **Free the copy.** `ADS_Receive` and `ADS_Peek` allocate the
   `ADSMessage.value` buffer inside the library; call `ADS_FreeMessage`
   (not your own `free`; on Windows the two heaps differ).
4. **Ping / Pong / timeouts** are advisory flags on the slot.
   `ADS_CheckTimeouts(id, timeout_ns)` marks requests that stayed
   non-complete too long; `ADS_Sweep` reclaims slots flagged CLEAN.

Lookups by key and by `to` are indexed (a hash table and per-recipient
chains maintained under the same lock), so they no longer scan the 65,536
addresses. Older text in the repo describing them as linear scans is out
of date.

## Overflow arena

Values over 398 bytes are copied into the arena and the slot stores an
offset (not a pointer, since pointers don't mean anything across
processes). Three modes set the arena's limit; the slot table is the same
35.7 MB in all of them:

| Mode | `size` | Behavior |
|---|---|---|
| `ADS_MODE_STATIC` | exact bytes | fixed; overflow beyond it fails with `ADS_ERR_ARENA_FULL` |
| `ADS_MODE_DYNAMIC` | `0` | starts at 64 KB, grows on demand (capped at 1 GB, or 256 MB on Windows) |
| `ADS_MODE_AUTO` | ceiling | grows like dynamic, fails past `size` |

On Linux the arena's address range is reserved up front (sparse, free until
touched) so growth never moves its base pointer.

## Concurrency

One **region-wide spinlock** (`ads_synchronizer.c`), a test-and-test-and-set
lock with exponential backoff that ends in `sched_yield()`. The backoff
exists because the first, plain spinlock was measurably unfair: under a
multi-thread stress test some threads got hundreds of turns while others
got one. The lock word sits alone on its own 64-byte cache line (ABI 4).

Two facts worth knowing:

- **Every API call takes the lock twice**: once inside region lookup, to
  renew the calling process's attachment lease, and once for the real
  operation. Making the renewal lock-free was tried and measured *worse*
  at 32 threads (about 2.3M vs 5.5M ops/s on the 2-core test box), so it
  stays as is; a comment at the site says not to change it without
  multi-core numbers.
- Because of the lock, concurrent readers and writers on the same region
  never see a torn message. The cost is that unrelated addresses contend.
  The planned remedy (per-address locking using state bit 5) is not built.

Measured latency (`bench/run_bench.sh`, 2-core Xeon VM; full method and
numbers in [BENCHMARKS.md](BENCHMARKS.md)): median round trip about 2.2 µs
between two C processes with `sched_yield` polling.

## Participants, leases and the reaper

Each `ADS_Create`/`ADS_Attach` takes one of 128 **lease slots**, a
timestamp renewed automatically by every call that process makes (using
the region is the heartbeat). `ADS_Destroy` does not destroy a region you
share: it **detaches** (gives the lease back), and the last process out
unlinks the shared memory.

A process that dies without calling `ADS_Destroy` keeps its lease, so the
region can never be fully released. Whoever already runs your housekeeping
calls `ADS_SweepDeadAttachments(id, timeout_ns)` periodically to reclaim
leases nobody has renewed. Pick `timeout_ns` well above the longest gap
between calls from a healthy but idle process, or the reaper will treat it
as dead.

**Reservations (RTP).** `ADS_ReserveRange(id, dbid, drid_start, drid_end,
owner)` claims addresses so *auto-assign* by others skips them. It does not
block explicit sends to them, and it is not access control. Reservations
are also leases: the owner re-reserves to renew;
`ADS_SweepReservations(id, timeout_ns)` frees stale ones.

## Housekeeping is pull-based

Nothing runs in the background inside the library. Something you own calls,
on whatever cadence suits you: `ADS_CheckTimeouts`, `ADS_Sweep`,
`ADS_SweepReservations`, `ADS_SweepDeadAttachments`.

## Observer

`ADS_ObserverAttach` turns on recording into the events ring;
`ADS_ObserverReadEvents` reads `ADSEvent` records (send, receive, reclaim,
with the value truncated to a 398-byte snapshot). Events can be dropped if
the ring wraps before you read; the call reports how many. Because `ADSEvent` is a struct *you* must mirror, read
[ABI.md](ABI.md) first.

## Limits and sharp edges

- `verb`/`fn`/`type` truncate at 19/39/11; keys over 35 chars are hashed to a short form (above).
- `0:0` can't be sent to explicitly (it means auto-assign).
- No access control beyond the `0600` object permissions (same user only).
- No cross-version compatibility: every process on a region must come from
  the same build. The region now enforces this itself (see ABI.md).
- Lease timeouts and the reaper need a caller to drive them.

## Source map

| File | Role |
|---|---|
| `include/ads.h` | the whole public API |
| `src/ads_region.c` | create/attach/destroy, shared-memory mapping, layout fingerprint |
| `src/ads_synchronizer.c` | the region spinlock |
| `src/ads_state_table.c` | the state byte |
| `src/ads_allocator.c` | overflow arena allocator |
| `src/ads_dispatcher.c` | send/receive/peek/ping/sweep/reservation/observer logic |
| `src/ads_api.c` | public entry points; ABI introspection |
| `src/ads_internal.h` | private layout (`ADSRegionHeader`, `ADSSlot`) |
