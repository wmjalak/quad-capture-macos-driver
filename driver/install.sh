#!/bin/sh
# Installs the driver and restarts CoreAudio. Run with sudo.
set -e
cd "$(dirname "$0")"
rm -rf /Library/Audio/Plug-Ins/HAL/QuadCapture.driver
cp -R build/QuadCapture.driver /Library/Audio/Plug-Ins/HAL/
killall coreaudiod || true
echo "installed; coreaudiod restarted"
