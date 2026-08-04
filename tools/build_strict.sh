#!/usr/bin/env bash
set -euo pipefail

CC="${CC:-gcc}" "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/build_phase9.sh"
