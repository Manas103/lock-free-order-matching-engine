# Design notes

How the engine is put together, why each structure looks the way it does, and
what broke while building it. The README covers results and how to run
everything; this file covers the reasoning.

## Core structures

### Ingest: per-gateway rings instead of one shared queue

A bounded MPMC queue needs at least one CAS per push and puts every producer
on the same contended cursor. Giving each gateway its own SPSC ring removes
the CAS entirely: push and pop become a relaxed load, a plain store, and one
release/acquire store, which makes both **wait-free** rather than merely
lock-free.

Each side also caches the other's index privately and only re-reads the real
atomic when the cached value claims full/empty, so the shared cache line is
touched once per lap instead of once per item. Producer state (`head_`,
`cached_tail_`) and consumer state (`tail_`, `cached_head_`) sit on separate
cache lines; without that split every push would invalidate the consumer's
line and the caching would buy nothing.

The cost is real and worth naming: the consumer must now poll N rings, and
global arrival ordering becomes the matcher's polling policy rather than
something inherited free from a single atomic cursor. The matcher drains at
most 64 requests per gateway per pass, so a busy gateway can delay a quiet
one by a bounded amount instead of starving it.

### The pool: ABA, and why indices instead of pointers

Gateways allocate and fill the order node *before* handing the request over;
the matcher returns it when the order is filled, cancelled, or discarded.
That keeps allocation entirely off the matching path and makes pool
exhaustion the system's natural backpressure signal: a gateway running
ahead of the matcher simply cannot get a node.

It also makes the free list genuinely contended (N gateways popping, the
matcher pushing), which is where ABA bites: a thread can read `head == X`,
stall, and wake to find `head == X` again after X has been popped, reused and
pushed back, and its CAS succeeds and installs a stale `next`. The fix is a
32-bit generation tag packed alongside the 32-bit slot index in one
`uint64_t`, so "same slot, later generation" is a different 64-bit value and
the CAS correctly fails. A pointer-based Treiber stack cannot do this in 64
bits without a double-width CAS or hazard pointers; addressing nodes by index
makes it free, which is why every structure here uses indices.

One subtlety worth calling out: `acquire()` reads `free_next_[idx]` for a
slot it has not yet claimed, and that slot may be concurrently recycled. The
tagged CAS makes the *algorithm* correct regardless of what value is read,
but the read is still a data race unless the location is atomic. Those
entries are `std::atomic<uint32_t>` accessed relaxed: no extra instructions
on x86, well-defined by the standard, and TSan-clean.

### The book: flat levels, bitmap, intrusive lists

| Operation | Cost |
|---|---|
| Level lookup | O(1), direct index into a flat array |
| Best bid / best ask | O(1), two-level bitmap + hardware bit scan |
| Rest an order | O(1), push to intrusive list tail |
| Cancel / reduce | O(1), hash index → node, unlink via `prev`/`next` |
| Fill | O(1) per resting order consumed |

None of it allocates. The two-level bitmap means "best ask" is at most two
summary-word loads plus a `countr_zero`, instead of scanning 128 words.

The trade is memory: level arrays are sized for the whole price band up front
(~400 KB at 8192 levels) whether or not it is occupied, and an order priced
outside the band must be **rejected** rather than silently mis-placed. Real
books do stay in a bounded band (exchanges halt or widen limits long before
price moves thousands of ticks), but the rejection path is real, is exercised
by ~0.1% of generated orders, and is accounted for in the conservation
checks.

The `order_id → node` table uses linear probing with **backward-shift
deletion** rather than tombstones. A matching engine does one insert and one
erase per resting order forever, so tombstones would accumulate until the
table degraded into a linear scan and needed periodic rehashing. Backward
shifting keeps probe sequences as compact as a freshly built table.

## One matcher, not shards

Matching is a serialisation point: "which resting order does this aggressor
hit first" only has an answer once events have a fixed order. There are two
ways to get more throughput out of that. One is to shard by instrument and run
one matcher per shard, which scales the venue but leaves each matcher exactly
as fast as before. The other, taken here, is to keep one matching thread and
ask how much can be moved *off* it: allocation (the preallocated pool),
market-data publication (the seqlock, gated on top-of-book change), and
producer contention (one wait-free ring per gateway instead of one shared MPMC
queue). Sharding is the right next step for a multi-instrument venue, and it
composes with everything here, but it would hide the per-matcher costs this
project set out to measure.

## Exchange-simulator extensions

### Session protocol, latency model and deterministic replay

Three things an exchange *simulator*, as opposed to a matching core, needs
that `lock-free-order-matching-engine`'s base matcher deliberately does not
have: a session layer that can tell a well-formed client from a broken one,
a way to inject network-like delay in a way that is still reproducible, and
a way to prove that replaying a captured session reproduces the exact same
outcome.

**The session layer.** Every frame is `[len:4][type:1][seq:8][payload][crc32:4]`
-- self-delimiting by its own length field, so a capture file is just frames
concatenated back to back with nothing else needed to parse it. `ServerSession`
tracks the sequence number it expects next: a sequence above that is a gap
(rejected, not silently skipped), a sequence at or below the highest one
already accepted is a duplicate (rejected, never re-applied to the book), and
every `NewOrder` is checked for a valid side byte, a nonzero bounded quantity,
and an in-band price before it is allowed anywhere near `IntrusiveBook::submit`.
`ClientSession` keeps every frame it has ever sent, in order, which is what
makes **resend on reconnect** possible: when the harness learns of a gap (the
server's `GapDetected` verdict), it resends exactly `[server.expected_seq(),
last_frame_before_the_gap]` from the client's own log, and the server accepts
them and resumes; see `docs/session_reconnect_output.txt` for a full traced
run.

**Why single-threaded.** The exchange in `exchange_simulator.hpp` reuses the
unmodified `OrderPool` and `IntrusiveBook` but not the concurrent gateway
rings or matching thread above. Concurrency is not the question this
extension is answering (it is already measured and validated against real
contention in the base matcher), and a second thread would only add
non-determinism to a test whose entire point is that two independent runs of
the same input produce the identical final state. "The network" is modeled
inside the single thread instead, by a min-heap that reorders accepted
requests by a sampled release time.

**The latency model.** `LatencyModel::sample()` draws from a configurable
fixed, uniform, or normal distribution using its own seeded RNG, independent
of whatever RNG generated the order flow, so turning the model on or off
never perturbs the flow it is delaying. Each accepted request is pushed onto
a `DelayQueue` keyed by `enqueue_time + sample()`; the exchange only applies
a request to the book once virtual time has advanced past its release time.
Because every sample is a pure function of the seed and the draw sequence, two
runs with the same seed produce the same release times and therefore the same
application order, even though that order is not the order requests arrived
in.

**Deterministic replay.** A "captured session" is the literal byte stream a
client sent, written to a file; `exchange_sim_bench replay` writes it, reads
it back, and feeds the bytes through two independently constructed
`SimulatedExchange` instances (the "live" run and the "replay" run), each with
its own fresh pool, book, and server session, seeded identically. The final
state (every trade plus every occupied price level's count and quantity on
both sides) is serialized into a canonical byte string and hashed with
SHA-256. If the two runs ever disagreed, on a timing-sensitive system this
would be the first place it would show up.

### Fill-model calibration

An exchange simulator that wants to answer "would this resting order have
filled?" has two options: replay the whole book event by event (expensive,
and exactly what this repo already does), or predict it from a cheap
summary. The cheapest possible summary is to ignore queue position
entirely and predict from price alone, which is the trade-through
assumption this extension measures the cost of.

The mechanism is deliberately simple, because the point is to isolate one
variable (queue rank) rather than build a general simulator:

1. `IntrusiveBook::count_at(side, price)` is read immediately before
   submitting a New limit order. That is exactly the number of orders
   already resting ahead of it at that price; queue rank is read directly
   off the book's own FIFO list, not estimated or inferred.
2. If, after `submit()`, the level's count grew by one, this order is the
   one that just rested, and it rested at the rank just read. (A marketable
   order that fully trades away never rests and contributes no observation,
   since it was never exposed to queue risk.)
3. Every `Trade` the matcher emits marks its `resting_order_id` as filled.
   At the end of the session, every tracked order resolves to a `rank,
   filled` pair, the `FillObservation` in `queue_fill_model.hpp`.
4. A **training** set of sessions fits two models: the **calibrated** model
   (each of 5 rank-quintile buckets predicts its own training-set fill
   rate) and the **trade-through** model (every bucket predicts the same
   training-set overall average, i.e. the model that does not use rank at
   all). A disjoint **held-out** set of sessions, replayed with different
   seeds, supplies the ground truth both models are scored against, bucketed
   with the training set's own quintile edges.

This is the same validation posture the base matcher already uses, where
"ground truth" is the real book and not an assumption, pointed at a
different question: not "does the engine match orders correctly" but "how
wrong is a simulator that does not model queue position".

## What broke, and what it taught

### The checksum test caught an initialization bug

The seqlock property test failed on its first run: **15,330 torn snapshots**
out of 1.3M accepted. The seqlock algorithm was fine. The bug was that the
zero-initialised payload carried `checksum == 0`, which is *not* the checksum
of an all-zero snapshot, so any reader attaching before the first published
event accepted a state that failed validation.

The fix is a one-line constructor that publishes a valid empty book, and it
is correct on its own terms too: a market-data client connecting to an idle
venue should see a well-formed empty book, not garbage. After the fix, 0 torn
out of 860,358 accepted.

The point is the method. A structural check ("is the book uncrossed? are
prices descending?") would have passed this the whole time. A checksum over
every field is what turned a silent wrong-state bug into a hard failure.

### The textbook seqlock is undefined behaviour, and x86 hides it

Every description of a seqlock, including the Linux kernel's, stores the
payload in plain, non-atomic memory. Under the C++ memory model that is a
data race between writer and readers with no happens-before edge, i.e.
undefined behaviour, regardless of what the hardware does.

`src/seqlock_race_demo.cpp` implements exactly that version. Under TSan it
reports the race reliably: 2 warnings on every one of 5 consecutive runs
([`docs/tsan_seqlock_race.txt`](docs/tsan_seqlock_race.txt)):

```
WARNING: ThreadSanitizer: data race (pid=11496)
  Write of size 8 at 0x7fffffffdf08 by main thread:
    #0 publish   src/seqlock_race_demo.cpp:44
  Previous read of size 8 at 0x7fffffffdf08 by thread T1:
    #0 try_read  src/seqlock_race_demo.cpp:52
```

**And it produced zero torn reads in every run.** That is the interesting
part, and it is why the sanitizer matters: on x86's strongly-ordered memory
model the broken version behaves correctly in testing. You cannot find this
bug by looking at output. It would sit in the codebase until someone
recompiled at a higher optimisation level or ported to ARM.

The fix keeps the identical algorithm but makes the payload relaxed atomics
with explicit fences: no extra instructions on x86, well-defined by the
standard, TSan-clean. The fence placement is documented per-fence in
`seqlock_snapshot.hpp`: a release fence is a StoreStore barrier, so it pins
the odd-sequence store ahead of the payload writes and the payload writes
ahead of the even-sequence store; on the read side an acquire fence is a
LoadLoad barrier, without which the compiler could hoist the validating
sequence re-read above the payload copy and validate nothing.

*(A first pass at measuring this reported the naive version tearing 68% of
the time. That was wrong: the demo had the same initialization bug described
above, and once the two versions were made comparable the tearing vanished
entirely. The corrected result is less dramatic and considerably more
interesting.)*

### A hand-computed byte offset was wrong by four bytes

Building the `InvalidSide` defect case meant hand-editing one byte of an
already-encoded frame (the side field, which the public codec has no setter
for by design). The first version wrote that byte at offset 17, computed as
"13-byte header + 4 bytes in". That is the offset of the *last four bytes of
the client-order-ID field*, not the side byte: the client-order-ID is 8
bytes, not 4, so the side byte actually sits at offset 21. The test still
"passed" at offset 17, because corrupting an arbitrary byte inside a
checksummed frame reliably fails the checksum check regardless of which byte
it is: `ServerSession` rejected the frame either way, just for `BadChecksum`
instead of `InvalidSide`. The corpus's own criterion ("was it rejected",
documented above) could not tell the difference.

What actually caught it was reasoning through the frame layout field by
field while writing this README, not a test failure. The fix is the offset
correction in `protocol_conformance.hpp`, plus the explicit comment there
spelling out why offset 21 is correct. The honest lesson: a hand-computed
byte offset is exactly the kind of error a checksummed, self-validating
format will mask rather than surface, because almost any single-byte
corruption anywhere in the frame produces the same observable symptom.

### The queue-rank signal is not small, and it is not linear

The first run of the calibration (below) answered a question this project
did not originally set out to ask: is queue position even a *first-order*
effect here, or a second-order correction on top of price? The front-rank
bucket filled essentially every time (99.4%) and the back-rank bucket filled
about one time in five (21.1%), a 78-point spread driven by rank alone, at
fixed price. That is larger than this synthetic flow's own cancel rate
(18%), which means a simulator that scores fills by price alone is not
making a small approximation here; it is modeling the dominant effect of
*something else* and calling it noise. The relationship is also not close
to linear in rank (it drops steeply from rank 0 to the second bucket, then
flattens), which is exactly why a single global average, the trade-through
model, cannot track it from any one bucket's rate.
