#!/usr/bin/env bash
# snowfox-yuki — uninstall.sh
set -euo pipefail
BIN_DIR="${SNOWFOX_BIN_DIR:-/usr/local/bin}"
rm -f "$BIN_DIR/snowfox-yuki" /usr/local/share/applications/snowfox-yuki.desktop
echo "Kept settings (~/.config/snowfox/yuki.conf) and models (~/.local/share/snowfox-yuki)."
