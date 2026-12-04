#!/bin/sh
# Builds dist/QuadCapture-<version>.pkg from driver/build/QuadCapture.driver.
# Unsigned unless SIGN_APP / SIGN_INSTALLER are set to Developer ID identities.
set -e
cd "$(dirname "$0")/.."
driver/build.sh
VER=$(/usr/libexec/PlistBuddy -c "Print CFBundleShortVersionString" driver/Info.plist)
WORK=pkg/work; rm -rf "$WORK"; mkdir -p "$WORK/root/Library/Audio/Plug-Ins/HAL" dist
cp -R driver/build/QuadCapture.driver "$WORK/root/Library/Audio/Plug-Ins/HAL/"
if [ -n "$SIGN_APP" ]; then
    codesign --force --options runtime --timestamp --sign "$SIGN_APP" "$WORK/root/Library/Audio/Plug-Ins/HAL/QuadCapture.driver"
fi
pkgbuild --analyze --root "$WORK/root" "$WORK/component.plist" >/dev/null
/usr/libexec/PlistBuddy -c "Add :0:BundleIsRelocatable bool false" "$WORK/component.plist"
pkgbuild --root "$WORK/root" --component-plist "$WORK/component.plist" --scripts pkg/scripts \
    --identifier local.quadcapture.driver --version "$VER" --install-location / "$WORK/QuadCaptureDriver.pkg"
mkdir -p "$WORK/res"; cp pkg/welcome.html "$WORK/res/"; cp LICENSE "$WORK/res/LICENSE.txt"
cat > "$WORK/distribution.xml" <<XML
<?xml version="1.0" encoding="utf-8"?>
<installer-gui-script minSpecVersion="2">
    <title>QUAD-CAPTURE community driver $VER</title>
    <welcome file="welcome.html" mime-type="text/html"/>
    <license file="LICENSE.txt" mime-type="text/plain"/>
    <options customize="never" require-scripts="false" hostArchitectures="arm64,x86_64"/>
    <domains enable_localSystem="true"/>
    <os-version min="12.0"/>
    <choices-outline><line choice="default"><line choice="local.quadcapture.driver"/></line></choices-outline>
    <choice id="default"/>
    <choice id="local.quadcapture.driver" visible="false"><pkg-ref id="local.quadcapture.driver"/></choice>
    <pkg-ref id="local.quadcapture.driver" version="$VER" onConclusion="none">QuadCaptureDriver.pkg</pkg-ref>
</installer-gui-script>
XML
OUT="dist/QuadCapture-$VER.pkg"
if [ -n "$SIGN_INSTALLER" ]; then SIGNARG="--sign $SIGN_INSTALLER"; else SIGNARG=""; fi
productbuild --distribution "$WORK/distribution.xml" --resources "$WORK/res" --package-path "$WORK" $SIGNARG "$OUT"
rm -rf "$WORK"
echo "built $OUT"
