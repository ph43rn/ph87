# PH-87: Local Cache Covert-Channel Research Harness

PH-87 is a safe, local-only research harness for demonstrating a microarchitectural covert channel between two processes on the same host. It is designed for red-team research, control validation, and expo demos where the goal is to show measurable isolation risk without building malware, persistence, credential theft, or network exfiltration.

The demo proves a simple claim:

- `TX_OFF` should produce BER near `50%`, meaning the receiver is seeing noise.
- `TX_ON` should produce BER below `1-2%`, meaning the receiver recovers bits through cache behavior.

## Why Red Teams Care

This is useful when assessing environments where untrusted workloads share CPU/cache resources:

- Containers on the same worker node.
- Sandboxes running on shared physical cores.
- Multi-tenant lab systems.
- Endpoint isolation assumptions.
- SMT and core-pinning hardening.
- Detection blind spots where no file, socket, pipe, or network channel is used.

PH-87 does not steal secrets. It demonstrates that a local covert communication path exists when two cooperating processes share microarchitectural resources.

## Supported Architecture

PH-87 targets **Linux on x86_64** CPUs with invariant TSC and the x86 cache-timing instructions used by the harness:

- `rdtscp` / `rdtsc` for cycle-level timing.
- `clflush` for the strong Flush+Reload-style channel.
- Shared LLC/L3 behavior for the Prime+Probe-style channel.
- `sched_setaffinity(2)` for pinning TX/RX to selected CPU cores.

The default L3 parameters were tuned on an Intel x86_64 laptop CPU with shared L3 cache. Other Intel/AMD x86_64 systems may need timing adjustments through `PH87_HALF_CYCLES`, `PH87_SAMPLES_PER_HALF`, `PH87_L3_PROBE_KB`, `PH87_L3_EVICT_MB`, and `PH87_L3_CHUNK_KB`.

This is not portable to ARM/macOS as-is because it relies on x86 intrinsics from `<x86intrin.h>` and Linux scheduling/memory APIs.

## Build

```bash
make
```

Equivalent manual build:

```bash
gcc -O3 -march=native ph87.c -lm -Wall -Wextra -o ph87
```

## Quick Demo

```bash
scripts/run_redteam_demo.sh
```

Outputs are written under `results/` as both `.log` and `.csv`.

## Individual Runs

Validate the strong `clflush` channel:

```bash
PH87_VALIDATE=1 PH87_VERBOSE_BITS=0 ./ph87
```

Validate the L3 Prime+Probe channel:

```bash
PH87_CHANNEL=l3 PH87_VALIDATE=1 PH87_VERBOSE_BITS=0 ./ph87
```

Sweep receiver cores:

```bash
PH87_CHANNEL=l3 PH87_SWEEP_CORES=1 PH87_VERBOSE_BITS=0 ./ph87
```

Run with synthetic CPU load:

```bash
PH87_CHANNEL=l3 PH87_VALIDATE=1 PH87_LOAD_WORKERS=4 PH87_VERBOSE_BITS=0 ./ph87
```

Write CSV evidence:

```bash
PH87_CHANNEL=l3 PH87_VALIDATE=1 PH87_VERBOSE_BITS=0 PH87_CSV=results/l3.csv ./ph87
```

Reconstruct a synthetic demo payload:

```bash
printf 'heyyou123\n' > ~/Desktop/ph87_demo_secret.txt
PH87_INPUT_FILE=~/Desktop/ph87_demo_secret.txt PH87_VERBOSE_BITS=0 ./ph87
PH87_CHANNEL=l3 PH87_INPUT_FILE=~/Desktop/ph87_demo_secret.txt PH87_VERBOSE_BITS=0 ./ph87
```

Payload mode uses repetition and majority voting by default (`PH87_PAYLOAD_REPEAT=5`) so a short expo string can be reconstructed cleanly even when the raw channel has occasional bit errors.

## Important Environment Variables

| Variable | Default | Purpose |
| --- | ---: | --- |
| `PH87_CHANNEL` | `clflush` | Use `clflush` or `l3`. |
| `PH87_VALIDATE` | `0` | Run TX_OFF then TX_ON validation. |
| `PH87_TX_OFF` | `0` | Disable transmitter for baseline run. |
| `PH87_SWEEP_CORES` | `0` | Test TX core against all RX cores. |
| `PH87_LOAD_WORKERS` | `0` | Add synthetic CPU load workers. |
| `PH87_VERBOSE_BITS` | `1` | Print first TX/RX bits. |
| `PH87_CSV` | unset | Append per-run results to CSV. |
| `PH87_INPUT_FILE` | unset | Read a small synthetic text payload and print expected vs reconstructed bytes. |
| `PH87_PAYLOAD_REPEAT` | `5` | Odd repetition factor for payload reconstruction demos. |
| `PH87_TX_CORE` | `0` | CPU for transmitter. |
| `PH87_RX_CORE` | `1` | CPU for receiver. |
| `PH87_RUNS` | `3` | Number of runs, max 16. |
| `PH87_HALF_CYCLES` | channel-specific | Bit timing knob. |
| `PH87_SAMPLES_PER_HALF` | channel-specific | Majority/differential samples. |
| `PH87_L3_PROBE_KB` | `64` | Probe buffer size for L3 mode. |
| `PH87_L3_EVICT_MB` | `64` | Eviction buffer size for L3 mode. |
| `PH87_L3_CHUNK_KB` | `1024` | Eviction chunk size for TX timing. |

## Interpretation

- `~50% BER`: no usable channel.
- `<20% BER`: weak signal.
- `<10% BER`: real signal.
- `<5% BER`: strong signal.
- `<1-2% BER`: expo-grade signal on this hardware.

The `ASSESSMENT` line summarizes this automatically.

## Defensive Controls To Discuss

- Disable SMT where threat model requires strong co-residency isolation.
- Use CPU pinning or cpusets to separate trust zones.
- Avoid colocating high-trust and low-trust workloads on the same physical host.
- Use dedicated nodes for sensitive workloads.
- Add noisy-neighbor testing to platform hardening validation.
- Review container isolation claims: namespaces and cgroups do not isolate LLC.

## Safety Boundary

This project is intentionally scoped to local, cooperating processes and synthetic random bits. It does not include payload exfiltration, credential access, persistence, privilege escalation, or remote exploitation.
