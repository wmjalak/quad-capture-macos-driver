#!/bin/sh
# Removes the QUAD-CAPTURE community driver. Run with:
#   sudo /Library/Audio/Plug-Ins/HAL/QuadCapture.driver/Contents/Resources/uninstall.sh
if [ "$(id -u)" != 0 ]; then echo "run with sudo"; exit 1; fi
rm -rf /Library/Audio/Plug-Ins/HAL/QuadCapture.driver
pkgutil --forget local.quadcapture.driver >/dev/null 2>&1 || true
killall coreaudiod 2>/dev/null || true
echo "QUAD-CAPTURE driver removed"
