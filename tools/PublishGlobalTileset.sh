#!/usr/bin/env bash
# Run this after FullProxyRunner has written OUTPUT/Tiles.  It publishes the
# global three-level entry point without re-decoding any OSGB source files.
set -euo pipefail

if [ "$#" -lt 1 ] || [ "$#" -gt 3 ]; then
  echo "Usage: $0 OUTPUT_DIR [PROFILE_JSON] [EXPECTED_TILE_COUNT]" >&2
  exit 64
fi

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
args=(--output "$1" --overview-builder "$SCRIPT_DIR/BuildRealOverview.py")
if [ "$#" -eq 2 ]; then
  args+=(--profile "$2")
fi
if [ "$#" -eq 3 ]; then
  args+=(--profile "$2" --expected-tiles "$3")
fi
python3 "$SCRIPT_DIR/PublishGlobalTileset.py" "${args[@]}"
