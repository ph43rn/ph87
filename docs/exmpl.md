# PH-87 Expo Brief

## One-Liner

PH-87 demonstrates that two local processes can communicate through shared CPU cache behavior without using network, files, sockets, pipes, or standard IPC.

## Red-Team Story

In a shared-compute environment, traditional isolation controls may prevent obvious communication paths while still allowing microarchitectural resource sharing. PH-87 validates this class of risk by measuring whether a receiver can reconstruct bits from cache timing when a transmitter is active.

## Demo Flow

1. Run `TX_OFF` baseline.
2. Show BER near `50%`.
3. Run `TX_ON`.
4. Show BER below `1-2%`.
5. Switch to `PH87_CHANNEL=l3`.
6. Repeat validation using Prime+Probe-like LLC pressure.
7. Sweep cores.
8. Add synthetic CPU load.
9. Export CSV evidence for later review.

## Command

```bash
scripts/run_redteam_demo.sh
```

## Evidence To Show

- `TX_OFF_BASELINE` around `50% BER`.
- `TX_ON_SIGNAL` below `1-2% BER`.
- `ASSESSMENT baseline_off=OK`.
- CSV generated in `results/`.

## Risk Framing

This is not a remote exploit and not a credential theft tool. It is a controlled demonstration that co-resident workloads can create a covert timing channel through shared cache resources.

## Mitigation Conversation

- Separate workloads by trust zone.
- Pin sensitive workloads away from untrusted workloads.
- Consider disabling SMT for high-security tiers.
- Use dedicated worker nodes for regulated or sensitive processing.
- Treat shared LLC as a residual risk in threat models.
