#!/bin/sh
# Stops and removes the MIDI bridge LaunchAgent.
PLIST="$HOME/Library/LaunchAgents/local.quadcapture.midi.plist"
launchctl bootout "gui/$(id -u)" "$PLIST" 2>/dev/null || true
rm -f "$PLIST"
rm -rf "$HOME/Library/Application Support/QuadCapture"
echo "MIDI bridge removed"
