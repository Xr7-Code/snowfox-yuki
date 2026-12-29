#!/usr/bin/env bash
# snowfox-yuki — build.sh (builds only; dependencies are handled by install.sh)
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")"
make clean >/dev/null
make -j"$(nproc)"
