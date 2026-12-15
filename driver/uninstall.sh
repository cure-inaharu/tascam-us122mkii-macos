#!/bin/bash
set -euo pipefail

HAL_DST="/Library/Audio/Plug-Ins/HAL/TASCAM_US122mkII.driver"
BIN_DST="/usr/local/bin/us122mkii_daemon"
PLIST_DST="$HOME/Library/LaunchAgents/com.local.tascam.us122mkii.plist"

echo "Stopping LaunchAgent..."
launchctl bootout "gui/$(id -u)" "$PLIST_DST" 2>/dev/null || true
rm -f "$PLIST_DST"

echo "Removing daemon and HAL plugin..."
sudo rm -f "$BIN_DST"
sudo rm -rf "$HAL_DST"

echo "Restarting coreaudiod..."
sudo killall coreaudiod || true

echo "Uninstalled TASCAM US-122mkII custom driver."
