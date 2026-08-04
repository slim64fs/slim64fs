#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
mkdir -p "$ROOT/results"
docker build -f "$ROOT/tools/Dockerfile.xfstests" -t slim64fs-xfstests "$ROOT"
docker run --privileged --rm slim64fs-xfstests 2>&1 | tee "$ROOT/results/xfstests.log"
