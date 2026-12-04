#!/bin/sh
# Builds QuadCapture.driver (CoreAudio HAL plug-in, universal arm64 + x86_64) and the test tools.
set -e
cd "$(dirname "$0")"
ARCHS="-arch arm64 -arch x86_64"
B=build/QuadCapture.driver
rm -rf "$B"; mkdir -p "$B/Contents/MacOS" "$B/Contents/Resources"
cp Info.plist "$B/Contents/Info.plist"
cp ../pkg/uninstall.sh "$B/Contents/Resources/uninstall.sh"
clang -Wall -O2 $ARCHS -mmacosx-version-min=12.0 -bundle -o "$B/Contents/MacOS/QuadCapture" plugin.c engine.c \
    -framework CoreAudio -framework CoreFoundation -framework IOKit
codesign --force --sign - "$B"
echo "built $B"
clang -Wall -O2 -o build/test_engine test_engine.c engine.c -framework IOKit -framework CoreFoundation
clang -Wall -O2 -Wno-deprecated-declarations $ARCHS -mmacosx-version-min=12.0 -o build/qc-midid midid.c \
    -framework CoreMIDI -framework CoreFoundation -framework IOKit
codesign --force --sign - build/qc-midid
echo "built build/qc-midid"
