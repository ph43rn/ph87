#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
RESULTS_DIR="$ROOT_DIR/results"
STAMP="$(date +%Y%m%d_%H%M%S)"
CSV="$RESULTS_DIR/ph87_$STAMP.csv"
LOG="$RESULTS_DIR/ph87_$STAMP.log"

mkdir -p "$RESULTS_DIR"

cd "$ROOT_DIR"
make ph87

{
  echo "[DEMO] PH-87 red-team validation"
  echo "[DEMO] results_csv=$CSV"
  echo

  echo "[STEP 1] clflush sanity check: TX_OFF ~= 50%, TX_ON < 1-2%"
  PH87_VALIDATE=1 PH87_VERBOSE_BITS=0 PH87_CSV="$CSV" ./ph87
  echo

  echo "[STEP 2] L3 Prime+Probe check: shared LLC covert channel"
  PH87_CHANNEL=l3 PH87_VALIDATE=1 PH87_VERBOSE_BITS=0 PH87_CSV="$CSV" ./ph87
  echo

  echo "[STEP 3] L3 core sweep: TX core 0 vs all RX cores"
  PH87_CHANNEL=l3 PH87_SWEEP_CORES=1 PH87_VERBOSE_BITS=0 PH87_CSV="$CSV" ./ph87
  echo

  echo "[STEP 4] L3 under CPU noise: 4 synthetic workers"
  PH87_CHANNEL=l3 PH87_VALIDATE=1 PH87_LOAD_WORKERS=4 PH87_VERBOSE_BITS=0 PH87_CSV="$CSV" ./ph87
} | tee "$LOG"

echo
echo "[DONE] log=$LOG"
echo "[DONE] csv=$CSV"
