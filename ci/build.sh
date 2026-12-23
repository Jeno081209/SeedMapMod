#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT/.ci-ws/_work/SeedMapMod"
SKIP_GAME_VERIFY=1 bash build.sh --package
mkdir -p "$ROOT/release"
cp dist/*.levipack "$ROOT/release/"
