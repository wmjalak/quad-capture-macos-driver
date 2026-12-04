#!/bin/sh
# Removes the driver and restarts CoreAudio. Run with sudo.
rm -rf /Library/Audio/Plug-Ins/HAL/QuadCapture.driver
killall coreaudiod || true
echo "removed; coreaudiod restarted"
