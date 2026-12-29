#!/usr/bin/env bash
# snowfox-yuki — install.sh (for SnowFox stash & standalone)
set -euo pipefail

SRC_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# Standalone run without root: sudo asks for the password.
if [[ $EUID -ne 0 ]]; then
    echo "Root rights are needed to install packages and the binary."
    exec sudo -- bash "$SRC_DIR/install.sh" "$@"
fi
BIN_DIR="${SNOWFOX_BIN_DIR:-/usr/local/bin}"

PKGS=(build-essential pkg-config libx11-dev libcairo2-dev libpango1.0-dev
      libcurl4-openssl-dev libcjson-dev
      ca-certificates libgomp1 libssl3 mpv pulseaudio-utils espeak-ng fonts-inter pkexec lxpolkit)
missing=()
for p in "${PKGS[@]}"; do
    dpkg-query -W -f='${Status}' "$p" 2>/dev/null | grep -q 'ok installed' || missing+=("$p")
done
if (( ${#missing[@]} )); then
    echo "Installing: ${missing[*]}"
    apt-get update -qq
    apt-get install -y "${missing[@]}"
fi
# SnowFoxOS ships a current yt-dlp in /usr/local/bin; only fall back to apt.
command -v yt-dlp >/dev/null 2>&1 || apt-get install -y yt-dlp

"$SRC_DIR/build.sh"
install -Dm0755 "$SRC_DIR/snowfox-yuki" "$BIN_DIR/snowfox-yuki"
install -Dm0644 /dev/stdin /usr/local/share/applications/snowfox-yuki.desktop <<'DESK'
[Desktop Entry]
Type=Application
Name=Yuki
Comment=Offline AI companion
Exec=snowfox-yuki
Icon=face-smile
Terminal=false
Categories=Utility;
StartupWMClass=SnowFoxYuki
DESK
echo "Done. Start with:  snowfox yuki"
