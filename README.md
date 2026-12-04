# QUAD-CAPTURE community driver for macOS (Apple Silicon)

Unofficial user-space driver for the Roland QUAD-CAPTURE (USB 0582:012f). Roland's last
driver (1.5.6) only supports Intel Macs on macOS 11/12.

The driver is a CoreAudio AudioServerPlugIn (`driver/`). It does the USB isochronous
streaming itself from inside coreaudiod, so it needs no kernel extension.

## Status
- 44.1 kHz, 6 inputs (1–2 analog, 3–4 digital, 5–6 loopback), 4 outputs
- 48/96 kHz not supported yet (needs an unknown Roland vendor command)
- MIDI via a small CoreMIDI bridge (`qc-midid`), ports named "QUAD-CAPTURE"

## Install
Download `QuadCapture-<version>.pkg` from [Releases](../../releases) and open it.
The package is not signed with an Apple Developer ID, so macOS blocks it the first time.
Allow it in **System Settings → Privacy & Security → Open Anyway**, then run the installer again.
The installer restarts CoreAudio, so audio stops for a moment.

To uninstall:

    sudo /Library/Audio/Plug-Ins/HAL/QuadCapture.driver/Contents/Resources/uninstall.sh

Requires macOS 12 or later. The binary is universal (Apple Silicon and Intel); only Apple Silicon has been tested.

## Build from source
    driver/build.sh
    sudo driver/install.sh      # copies to /Library/Audio/Plug-Ins/HAL, restarts coreaudiod
    sudo driver/uninstall.sh
    pkg/package.sh              # builds dist/QuadCapture-<version>.pkg
    driver/install-midi.sh      # MIDI bridge as a per-user LaunchAgent (no sudo)
    driver/uninstall-midi.sh

## Layout
- `driver/engine.c`: USB streams, ring buffers, device-clock model
- `driver/plugin.c`: HAL object model (device, streams, IO)
- `driver/midid.c`: MIDI bridge (USB interface 2 <-> virtual CoreMIDI source/destination)
- `driver/test_engine.c`: engine loopback test without CoreAudio
- `driver/test_host.c`: loads the plug-in like coreaudiod and exercises it
- `driver/qctest.c`: plays and records through CoreAudio
- `probe/`: first experiments (descriptor dump, raw capture)

## Device notes
- Interfaces are vendor class (0xff) but use UAC1-style descriptors.
  Interface 0 is playback (ep 0x05 OUT), 1 is capture (ep 0x85 IN, implicit feedback) and 2 is MIDI.
- Each subframe is 4 bytes: byte 0 is padding (0xFF on capture), bytes 1–3 hold the 24-bit sample.
- Capture only delivers data while playback is streaming ("playback first", as in Linux).
- The playback packet sizes mirror the capture packet sizes (implicit feedback).
- `GetBusFrameNumber*` return the time of the call, not the frame start, and the frame number
  ticks once per 1 ms. The engine therefore tracks the lower envelope of (time - frame*1 ms).
- MIDI (interface 2, alt 0): standard USB-MIDI 1.0 packets on bulk eps 0x06/0x86. Cable 0 carries
  MIDI IN/OUT, and cable 1 carries Roland DT1 status SysEx (`F0 41 10 00 00 56 12 addr4 data sum F7`)
  sent when the controls change. The bridge drops cable 1.

## License
MIT, see [LICENSE](LICENSE). This project has no affiliation with Roland Corporation and
Roland does not endorse it. "Roland" and "QUAD-CAPTURE" are trademarks of their owner.
