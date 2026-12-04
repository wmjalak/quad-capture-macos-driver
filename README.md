# QUAD-CAPTURE community driver for macOS (Apple Silicon)

Unofficial user-space driver for the Roland QUAD-CAPTURE (USB 0582:012f). Roland's last
driver (1.5.6) only supports Intel Macs on macOS 11/12.

The driver is a CoreAudio AudioServerPlugIn (`driver/`). It does the USB isochronous
streaming itself from inside coreaudiod, so it needs no kernel extension.

## Status
- 44.1 kHz, 6 inputs (1–2 analog, 3–4 digital, 5–6 loopback), 4 outputs
- 48/96 kHz not supported yet (needs an unknown Roland vendor command)
- MIDI not supported yet

## Build and install
    driver/build.sh
    sudo driver/install.sh      # copies to /Library/Audio/Plug-Ins/HAL, restarts coreaudiod
    sudo driver/uninstall.sh

## Layout
- `driver/engine.c`: USB streams, ring buffers, device-clock model
- `driver/plugin.c`: HAL object model (device, streams, IO)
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
