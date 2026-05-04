# PH-87 Technical Architecture

## Platform

PH-87 is built for Linux x86_64 systems. It uses x86 intrinsics and Linux APIs directly:

- `rdtscp` / `rdtsc` for ordered cycle timing.
- `clflush` for explicit cache-line invalidation in the `clflush` channel.
- `mmap(MAP_SHARED | MAP_ANONYMOUS)` for local shared state between forked processes.
- `sched_setaffinity(2)` to pin transmitter and receiver processes to selected logical CPUs.
- Shared LLC/L3 cache behavior for the `l3-prime-probe` channel.

The code is intentionally low-level because the demo is about microarchitectural behavior. It is not expected to compile on non-x86 architectures without porting the timing and cache primitives.

## Process Model

The harness forks two cooperating local processes:

- `TX`: transmitter process pinned to `PH87_TX_CORE`.
- `RX`: receiver process pinned to `PH87_RX_CORE`.

Both processes coordinate start time through shared memory, then communicate by modulating cache state. No sockets, pipes, files, network calls, or normal IPC channels carry the transmitted bits.

## Encoding

PH-87 uses Manchester-style encoding:

- Bit `1`: active first half, quiet second half.
- Bit `0`: quiet first half, active second half.

This makes each bit self-clocking and lets the receiver compare two half-bit windows instead of relying on a single absolute timing sample.

## Channel Modes

### `clflush`

The strong sanity-check channel. `TX` repeatedly flushes a shared cache line during active half-bits. `RX` reloads and measures whether the line was evicted.

This mode is useful for validating timing, synchronization, and BER calculations.

### `l3-prime-probe`

The more red-team-relevant channel. `RX` primes a probe buffer into cache, `TX` creates LLC pressure by touching chunks of an eviction buffer, and `RX` measures probe latency. The receiver decodes bits by comparing the first and second Manchester half-bit scores.

Default L3 parameters:

- `PH87_HALF_CYCLES=4000000`
- `PH87_SAMPLES_PER_HALF=3`
- `PH87_L3_PROBE_KB=64`
- `PH87_L3_EVICT_MB=64`
- `PH87_L3_CHUNK_KB=1024`

These defaults are tuned for a typical shared-L3 x86_64 laptop/server CPU. Different CPUs, governors, virtualization layers, and noisy workloads may require retuning.

## Validation Logic

`PH87_VALIDATE=1` runs two experiments:

- `TX_OFF_BASELINE`: transmitter disabled. Expected BER is near `50%`.
- `TX_ON_SIGNAL`: transmitter enabled. Strong signal is expected below `1-2%` BER on tuned hardware.

The final `ASSESSMENT` line classifies the run as `FUERTE`, `UTIL`, `DEBIL`, or `NO CONFIABLE`.

## Portability Notes

PH-87 is not architecture-neutral C. Porting to another architecture requires replacing:

- Cycle counter reads.
- Cache flush or eviction primitives.
- Memory-ordering fences.
- Possibly the calibration strategy.

For expo and research use, build from source on the target host:

```bash
make
```
