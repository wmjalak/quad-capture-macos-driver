#!/bin/sh
# Installs the MIDI bridge as a per-user LaunchAgent (no sudo needed).
set -e
cd "$(dirname "$0")"
DIR="$HOME/Library/Application Support/QuadCapture"
PLIST="$HOME/Library/LaunchAgents/local.quadcapture.midi.plist"
mkdir -p "$DIR" "$HOME/Library/LaunchAgents"
launchctl bootout "gui/$(id -u)" "$PLIST" 2>/dev/null || true
cp build/qc-midid "$DIR/qc-midid"
cat > "$PLIST" <<PL
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>Label</key><string>local.quadcapture.midi</string>
	<key>ProgramArguments</key><array><string>$DIR/qc-midid</string></array>
	<key>RunAtLoad</key><true/>
	<key>KeepAlive</key><true/>
	<key>ProcessType</key><string>Interactive</string>
</dict>
</plist>
PL
launchctl bootstrap "gui/$(id -u)" "$PLIST"
echo "MIDI bridge installed and started"
