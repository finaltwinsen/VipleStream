#!/usr/bin/env bash
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
OUT="${OUTDIR:-$HERE/../../../temp/desk_lossrate_sim}"
"$OUT/test_desk_lossrate_sim.exe" "$@"
