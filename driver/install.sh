#!/bin/bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
HAL_DST="/Library/Audio/Plug-Ins/HAL/TASCAM_US122mkII.driver"
BIN_DST="/usr/local/bin/us122mkii_daemon"
PLIST_DST="$HOME/Library/LaunchAgents/com.local.tascam.us122mkii.plist"

echo "1. Installing CoreAudio HAL plugin to $HAL_DST ..."
sudo rm -rf "$HAL_DST"
sudo cp -R "$SCRIPT_DIR/build/TASCAM_US122mkII.driver" "$HAL_DST"
sudo chown -R root:wheel "$HAL_DST"
sudo chmod -R 755 "$HAL_DST"

echo "2. Installing USB bridge daemon to $BIN_DST ..."
sudo mkdir -p /usr/local/bin
sudo cp "$SCRIPT_DIR/build/us122mkii_daemon" "$BIN_DST"
sudo chmod 755 "$BIN_DST"

echo "3. Registering LaunchAgent ($PLIST_DST) ..."
mkdir -p "$HOME/Library/LaunchAgents"
cat > "$PLIST_DST" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>Label</key>
    <string>com.local.tascam.us122mkii</string>
    <key>ProgramArguments</key>
    <array>
        <string>$BIN_DST</string>
    </array>
    <key>RunAtLoad</key>
    <true/>
    <key>KeepAlive</key>
    <true/>
    <key>StandardErrorPath</key>
    <string>/tmp/us122mkii_daemon.log</string>
</dict>
</plist>
EOF

launchctl bootout "gui/$(id -u)" "$PLIST_DST" 2>/dev/null || true
launchctl bootstrap "gui/$(id -u)" "$PLIST_DST"

echo "4. Restarting coreaudiod ..."
sudo killall coreaudiod || true

echo "Done! Check Sound settings or Audio MIDI Setup for 'TASCAM US-122mkII'."
