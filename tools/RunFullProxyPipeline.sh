#!/usr/bin/env bash
# One-shot production entry point:
#   OSGB -> per-tile coarse/detail B3DM -> real-model top pyramid.
#
# Publication deliberately happens once, after every source root has completed.
# It is never invoked from FullProxyRunner's per-tile loop.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
INPUT=""
OUTPUT=""
RUNNER="$SCRIPT_DIR/../cmake-build-full-proxy-vs/Release/FullProxyRunner.exe"
RUNTIME="wine64"
WINE_PREFIX="${WINEPREFIX:-}"
JOBS="${JOBS:-2}"
THREADS="${THREADS_PER_RUNNER:-1}"
MAX_LEVEL=2147483647
MIN_FREE_GB="${MIN_FREE_GB:-20}"
TIMEOUT_MINUTES="${TIMEOUT_MINUTES:-45}"
BATCH_TIMEOUT_MINUTES="${BATCH_TIMEOUT_MINUTES:-720}"
MODE="${FULL_PROXY_MODE:-isolated}"
PROFILE=""
PUBLISH_ONLY=0

usage() {
  cat >&2 <<'EOF'
Usage:
  RunFullProxyPipeline.sh --input OSGB_ROOT --output OUTPUT_ROOT [options]

Options:
  --runner PATH          FullProxyRunner.exe (default: build Release output)
  --runtime COMMAND      wine64 by default; use none for a native executable
  --wineprefix PATH      Wine prefix used to execute the runner
  --jobs N               simultaneous tile processes (default: 2)
  --threads N            worker threads per runner (default: 1)
  --mode MODE            isolated (per-tile processes) or batch (one long-lived runner)
  --batch-timeout-minutes N
                         watchdog for batch mode (default: 720)
  --min-free-gb N        stop scheduling before this free-space floor (default: 20)
  --timeout-minutes N    per-tile conversion timeout (default: 45)
  --profile PATH         optional global publication profile JSON
  --publish-only         validate/publish an already-complete OUTPUT_ROOT
EOF
}

while (($#)); do
  case "$1" in
    --input) INPUT="$2"; shift 2 ;;
    --output) OUTPUT="$2"; shift 2 ;;
    --runner) RUNNER="$2"; shift 2 ;;
    --runtime) RUNTIME="$2"; shift 2 ;;
    --wineprefix) WINE_PREFIX="$2"; shift 2 ;;
    --jobs) JOBS="$2"; shift 2 ;;
    --threads) THREADS="$2"; shift 2 ;;
    --mode) MODE="$2"; shift 2 ;;
    --batch-timeout-minutes) BATCH_TIMEOUT_MINUTES="$2"; shift 2 ;;
    --min-free-gb) MIN_FREE_GB="$2"; shift 2 ;;
    --timeout-minutes) TIMEOUT_MINUTES="$2"; shift 2 ;;
    --profile) PROFILE="$2"; shift 2 ;;
    --publish-only) PUBLISH_ONLY=1; shift ;;
    -h|--help) usage; exit 0 ;;
    *) echo "Unknown option: $1" >&2; usage; exit 64 ;;
  esac
done

[[ -n "$INPUT" && -n "$OUTPUT" ]] || { usage; exit 64; }
[[ -d "$INPUT/Data" ]] || { echo "Missing source directory: $INPUT/Data" >&2; exit 66; }
[[ "$JOBS" =~ ^[1-9][0-9]*$ && "$THREADS" =~ ^[1-9][0-9]*$ && "$MIN_FREE_GB" =~ ^[0-9]+$ && "$TIMEOUT_MINUTES" =~ ^[1-9][0-9]*$ && "$BATCH_TIMEOUT_MINUTES" =~ ^[1-9][0-9]*$ ]] || {
  echo "jobs, threads and timeout values must be positive integers; min-free-gb must be non-negative" >&2; exit 64;
}
[[ "$MODE" == "isolated" || "$MODE" == "batch" ]] || { echo "mode must be isolated or batch" >&2; exit 64; }
[[ -f "$RUNNER" ]] || { echo "Runner not found: $RUNNER" >&2; exit 66; }
[[ "$RUNTIME" == "none" ]] || command -v "$RUNTIME" >/dev/null || { echo "Runtime not found: $RUNTIME" >&2; exit 69; }

mkdir -p "$OUTPUT"
LOG_DIR="${LOG_DIR:-$OUTPUT/logs/full-proxy-pipeline}"
mkdir -p "$LOG_DIR"
LOG_FILE="$LOG_DIR/pipeline.log"
log() { printf '%s %s\n' "$(date -Is)" "$*" | tee -a "$LOG_FILE"; }
free_gb() { df -BG --output=avail "$OUTPUT" | tail -1 | tr -dc '0-9'; }

mapfile -t TILES < <(find -L "$INPUT/Data" -mindepth 1 -maxdepth 1 -type d -name 'Tile_*' -printf '%f\n' | sort)
EXPECTED=${#TILES[@]}
(( EXPECTED > 0 )) || { echo "No Tile_* source directories under $INPUT/Data" >&2; exit 65; }

run_tile() {
  local tile="$1" stdout="$LOG_DIR/$1.out.log" stderr="$LOG_DIR/$1.err.log"
  local manifest="$OUTPUT/Manifests/$tile.json"
  if [[ "$RUNTIME" == "none" ]]; then
    timeout --kill-after=30s "${TIMEOUT_MINUTES}m" "$RUNNER" --input "$INPUT" --output "$OUTPUT" --threads "$THREADS" --tile "$tile" --max-level "$MAX_LEVEL" --manifest "$manifest" >"$stdout" 2>"$stderr"
  elif [[ -n "$WINE_PREFIX" ]]; then
    WINEPREFIX="$WINE_PREFIX" WINEDEBUG=-all timeout --kill-after=30s "${TIMEOUT_MINUTES}m" "$RUNTIME" "$RUNNER" --input "$INPUT" --output "$OUTPUT" --threads "$THREADS" --tile "$tile" --max-level "$MAX_LEVEL" --manifest "$manifest" >"$stdout" 2>"$stderr"
  else
    WINEDEBUG=-all timeout --kill-after=30s "${TIMEOUT_MINUTES}m" "$RUNTIME" "$RUNNER" --input "$INPUT" --output "$OUTPUT" --threads "$THREADS" --tile "$tile" --max-level "$MAX_LEVEL" --manifest "$manifest" >"$stdout" 2>"$stderr"
  fi
}

# Batch mode preserves the old high-throughput topology: Wine and the native
# runner stay alive, and the runner's own worker threads consume many roots.
# Unlike the historical direct run, it still emits a manifest so failed roots
# can be retried by the isolated path after the batch has drained.
run_batch() {
  local stdout="$LOG_DIR/batch.out.log" stderr="$LOG_DIR/batch.err.log"
  local manifest="$OUTPUT/Manifests/batch.json"
  if [[ "$RUNTIME" == "none" ]]; then
    timeout --kill-after=30s "${BATCH_TIMEOUT_MINUTES}m" "$RUNNER" --input "$INPUT" --output "$OUTPUT" --threads "$THREADS" --max-level "$MAX_LEVEL" --manifest "$manifest" >"$stdout" 2>"$stderr"
  elif [[ -n "$WINE_PREFIX" ]]; then
    WINEPREFIX="$WINE_PREFIX" WINEDEBUG=-all timeout --kill-after=30s "${BATCH_TIMEOUT_MINUTES}m" "$RUNTIME" "$RUNNER" --input "$INPUT" --output "$OUTPUT" --threads "$THREADS" --max-level "$MAX_LEVEL" --manifest "$manifest" >"$stdout" 2>"$stderr"
  else
    WINEDEBUG=-all timeout --kill-after=30s "${BATCH_TIMEOUT_MINUTES}m" "$RUNTIME" "$RUNNER" --input "$INPUT" --output "$OUTPUT" --threads "$THREADS" --max-level "$MAX_LEVEL" --manifest "$manifest" >"$stdout" 2>"$stderr"
  fi
}

if (( ! PUBLISH_ONLY )); then
  log "conversion-start expected_tiles=$EXPECTED mode=$MODE jobs=$JOBS threads_per_runner=$THREADS timeout_minutes=$TIMEOUT_MINUTES min_free_gb=$MIN_FREE_GB"
  if [[ "$MODE" == "batch" ]]; then
    if (( $(free_gb) < MIN_FREE_GB )); then
      log "conversion-stop-low-space free_gb=$(free_gb) failures=0"
      exit 75
    fi
    log "batch-start threads=$THREADS timeout_minutes=$BATCH_TIMEOUT_MINUTES"
    if ! run_batch; then
      log "batch-runner-nonzero; inspecting manifest for isolated retries"
    fi
    batch_manifest="$OUTPUT/Manifests/batch.json"
    [[ -f "$batch_manifest" ]] || { log "batch-manifest-missing"; exit 1; }
    mapfile -t FAILED_TILES < <(python3 - "$batch_manifest" <<'PY'
import json, pathlib, sys
for item in json.load(open(sys.argv[1], encoding="utf-8")).get("failed", []):
    name = pathlib.PurePosixPath(item.get("tile", "").replace("\\", "/")).stem
    if name.startswith("Tile_"):
        print(name)
PY
)
    if ((${#FAILED_TILES[@]})); then
      log "batch-retry-start failed_tiles=${#FAILED_TILES[@]} jobs=$JOBS"
      running=0
      failures=0
      wait_one() { if ! wait -n; then failures=$((failures + 1)); fi; running=$((running - 1)); }
      for tile in "${FAILED_TILES[@]}"; do
        while (( running >= JOBS )); do wait_one; done
        log "retry tile=$tile free_gb=$(free_gb)"
        run_tile "$tile" &
        running=$((running + 1))
      done
      while (( running > 0 )); do wait_one; done
      (( failures == 0 )) || log "conversion-partial failed_jobs=$failures; continuing-to-publication"
    fi
  else
  running=0
  failures=0
  wait_one() {
    if ! wait -n; then failures=$((failures + 1)); fi
    running=$((running - 1))
  }
  for tile in "${TILES[@]}"; do
    if (( $(free_gb) < MIN_FREE_GB )); then
      log "conversion-stop-low-space free_gb=$(free_gb) failures=$failures"
      exit 75
    fi
    while (( running >= JOBS )); do wait_one; done
    log "queue tile=$tile free_gb=$(free_gb)"
    run_tile "$tile" &
    running=$((running + 1))
  done
  while (( running > 0 )); do wait_one; done
  (( failures == 0 )) || log "conversion-partial failed_jobs=$failures; continuing-to-publication"
  fi
fi

COMPLETED=$(find "$OUTPUT/Tiles" -mindepth 2 -maxdepth 2 -name content-report.json 2>/dev/null | wc -l | tr -d ' ')
(( COMPLETED > 0 )) || {
  log "publication-refused completed_tiles=0 expected_tiles=$EXPECTED"
  exit 1
}

middle_args=(--input "$INPUT" --output "$OUTPUT" --build-middle-lods --middle-max-level 19)
log "middle-lod-start completed_tiles=$COMPLETED"
if [[ "$RUNTIME" == "none" ]]; then
  if ! "$RUNNER" "${middle_args[@]}" 2>&1 | tee -a "$LOG_FILE"; then log "middle-lod-partial; continuing-to-top-pyramid"; fi
elif [[ -n "$WINE_PREFIX" ]]; then
  if ! WINEPREFIX="$WINE_PREFIX" WINEDEBUG=-all "$RUNTIME" "$RUNNER" "${middle_args[@]}" 2>&1 | tee -a "$LOG_FILE"; then log "middle-lod-partial; continuing-to-top-pyramid"; fi
else
  if ! WINEDEBUG=-all "$RUNTIME" "$RUNNER" "${middle_args[@]}" 2>&1 | tee -a "$LOG_FILE"; then log "middle-lod-partial; continuing-to-top-pyramid"; fi
fi

top_args=(--input "$INPUT" --output "$OUTPUT" --build-top-pyramid)
[[ -n "$PROFILE" ]] && top_args+=(--profile "$PROFILE")
log "model-pyramid-start completed_tiles=$COMPLETED failed_tiles=$((EXPECTED - COMPLETED)) expected_tiles=$EXPECTED"
if [[ "$RUNTIME" == "none" ]]; then
  "$RUNNER" "${top_args[@]}" 2>&1 | tee -a "$LOG_FILE"
elif [[ -n "$WINE_PREFIX" ]]; then
  WINEPREFIX="$WINE_PREFIX" WINEDEBUG=-all "$RUNTIME" "$RUNNER" "${top_args[@]}" 2>&1 | tee -a "$LOG_FILE"
else
  WINEDEBUG=-all "$RUNTIME" "$RUNNER" "${top_args[@]}" 2>&1 | tee -a "$LOG_FILE"
fi
log "pipeline-complete entry=$OUTPUT/tileset.json"
