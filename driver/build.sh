#!/bin/sh
# Builds QuadCapture.driver (CoreAudio HAL plug-in) and the engine test tool.
set -e
cd "$(dirname "$0")"
B=build/QuadCapture.driver
rm -rf "$B"; mkdir -p "$B/Contents/MacOS"
cp Info.plist "$B/Contents/Info.plist"
clang -Wall -O2 -arch arm64 -bundle -o "$B/Contents/MacOS/QuadCapture" plugin.c engine.c \
    -framework CoreAudio -framework CoreFoundation -framework IOKit
codesign --force --sign - "$B"
clang -Wall -O2 -o build/test_engine test_engine.c engine.c -framework IOKit -framework CoreFoundation
echo "built $B"
clang -Wall -O2 -Wno-deprecated-declarations -o build/qc-midid midid.c -framework CoreMIDI -framework CoreFoundation -framework IOKit
codesign --force --sign - build/qc-midid
echo "built build/qc-midid"
