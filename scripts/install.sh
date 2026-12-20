#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
ASI="$ROOT/dist/framewarp.asi"

if [[ $# -lt 1 ]]; then
  echo "usage: $0 </path/to/Deadlock/game/bin/win64/OptiScaler/plugins>" >&2
  exit 1
fi

if [[ ! -f "$ASI" ]]; then
  echo "error: $ASI not built; run ./scripts/build.sh first" >&2
  exit 1
fi

DEST="$1"
mkdir -p "$DEST"
cp -f "$ASI" "$DEST/framewarp.asi"
echo "installed: $DEST/framewarp.asi"
echo "Reminder: merge config/OptiScaler.framewarp.ini into OptiScaler.ini and use -vulkan."
