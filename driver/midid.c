// qc-midid: CoreMIDI bridge for the QUAD-CAPTURE MIDI port (USB interface 2).
//
// Interface 2 is vendor class with a Roland descriptor (24 f1 02 01 01): one cable in,
// one cable out, standard USB-MIDI 1.0 event packets. The device also sends Roland DT1
// status SysEx (F0 41 10 00 00 56 12 ...) on cable 1 when controls change; those are dropped.
// Standard packets on bulk endpoints 0x06 (OUT) and
// 0x86 (IN) in alt setting 0. The daemon publishes a virtual CoreMIDI source and
// destination named "QUAD-CAPTURE" while the device is connected.
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMIDI/CoreMIDI.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/usb/IOUSBLib.h>
#include <IOKit/IOCFPlugIn.h>
#include <os/log.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define VID 0x0582
#define PID 0x012f
#define MIDI_IF 2
#define RXBUF 512
#define UID_SRC 0x51434D49   // stable unique IDs so apps remember the ports
#define UID_DST 0x51434D4F

typedef IOUSBInterfaceInterface700 **Intf;

static os_log_t lg;
static MIDIClientRef client;
static MIDIEndpointRef src, dst;
static Intf intf; static UInt8 pipeIn, pipeOut;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;   // guards intf/pipeOut for the MIDI thread
static UInt8 rx[RXBUF];
static bool verbose;

#define LOG(...) do { char _b[256]; snprintf(_b, sizeof _b, __VA_ARGS__); os_log(lg, "%{public}s", _b); if (verbose) fprintf(stderr, "%s\n", _b); } while (0)

// ---------------- USB-MIDI packet <-> MIDI bytes ----------------
static const int cinLen[16] = { 0, 0, 2, 3, 3, 1, 2, 3, 3, 3, 3, 3, 2, 2, 3, 1 };

static void usb_to_midi(const UInt8 *p, int n) {
    UInt8 buf[RXBUF]; int m = 0;
    if (getenv("QC_RAW")) { fprintf(stderr, "RAW:"); for (int i = 0; i + 4 <= n; i += 4) fprintf(stderr, " [%02x %02x %02x %02x]", p[i], p[i+1], p[i+2], p[i+3]); fprintf(stderr, "\n"); }
    for (int i = 0; i + 4 <= n; i += 4) {
        int cin = p[i] & 0x0f;
        if (p[i] == 0 && p[i + 1] == 0) continue;   // padding
        if (p[i] >> 4) continue;                      // cable 1 = device status SysEx (knobs etc.), not MIDI IN
        for (int k = 0; k < cinLen[cin]; k++) buf[m++] = p[i + 1 + k];
    }
    if (!m) return;
    if (verbose) { fprintf(stderr, "USB->MIDI:"); for (int i = 0; i < m; i++) fprintf(stderr, " %02x", buf[i]); fprintf(stderr, "\n"); }
    Byte plbuf[RXBUF + 64]; MIDIPacketList *pl = (MIDIPacketList *)plbuf;
    MIDIPacket *pk = MIDIPacketListInit(pl);
    pk = MIDIPacketListAdd(pl, sizeof plbuf, pk, 0, m, buf);
    if (pk && src) MIDIReceived(src, pl);
}

// encoder state for MIDI bytes -> USB-MIDI packets (persists across CoreMIDI packets for SysEx)
static UInt8 runStatus, msg[3]; static int msgLen, msgNeed;
static UInt8 sx[3]; static int sxLen; static bool inSysex;

static int emit(UInt8 *out, int o, UInt8 cin, UInt8 a, UInt8 b, UInt8 c) {
    out[o] = cin; out[o + 1] = a; out[o + 2] = b; out[o + 3] = c; return o + 4;
}

static int midi_to_usb(const UInt8 *d, int n, UInt8 *out) {
    int o = 0;
    for (int i = 0; i < n; i++) {
        UInt8 b = d[i];
        if (b >= 0xf8) { o = emit(out, o, 0x0f, b, 0, 0); continue; }            // real-time, may interleave
        if (inSysex && b != 0xf7 && b < 0x80) {
            sx[sxLen++] = b;
            if (sxLen == 3) { o = emit(out, o, 0x04, sx[0], sx[1], sx[2]); sxLen = 0; }
            continue;
        }
        if (b == 0xf7 && inSysex) {
            sx[sxLen++] = b;
            o = emit(out, o, (UInt8)(0x04 + sxLen), sx[0], sxLen > 1 ? sx[1] : 0, sxLen > 2 ? sx[2] : 0);
            sxLen = 0; inSysex = false; continue;
        }
        if (b == 0xf0) { inSysex = true; sx[0] = b; sxLen = 1; runStatus = 0; continue; }
        if (b >= 0x80) {
            inSysex = false; sxLen = 0;
            if (b >= 0xf0) {                                                       // system common
                runStatus = 0;
                if (b == 0xf6) { o = emit(out, o, 0x05, b, 0, 0); continue; }
                if (b == 0xf1 || b == 0xf3) { msg[0] = b; msgLen = 1; msgNeed = 2; continue; }
                if (b == 0xf2) { msg[0] = b; msgLen = 1; msgNeed = 3; continue; }
                continue;                                                          // f4/f5 undefined
            }
            runStatus = b; msg[0] = b; msgLen = 1;
            msgNeed = ((b & 0xf0) == 0xc0 || (b & 0xf0) == 0xd0) ? 2 : 3;
            continue;
        }
        // data byte
        if (msgLen == 0) { if (!runStatus) continue; msg[0] = runStatus; msgLen = 1;
                           msgNeed = ((runStatus & 0xf0) == 0xc0 || (runStatus & 0xf0) == 0xd0) ? 2 : 3; }
        msg[msgLen++] = b;
        if (msgLen == msgNeed) {
            UInt8 cin = msg[0] >= 0xf0 ? (msgNeed == 2 ? 0x02 : 0x03) : (msg[0] >> 4);
            o = emit(out, o, cin, msg[0], msg[1], msgNeed > 2 ? msg[2] : 0);
            msgLen = 0;
        }
    }
    return o;
}

static void dst_read(const MIDIPacketList *pl, void *refCon, void *srcRef) {
    const MIDIPacket *pk = &pl->packet[0];
    UInt8 out[1024];
    for (UInt32 i = 0; i < pl->numPackets; i++, pk = MIDIPacketNext(pk)) {
        int n = midi_to_usb(pk->data, pk->length, out);
        if (!n) continue;
        pthread_mutex_lock(&lock);
        if (intf) {
            IOReturn r = (*intf)->WritePipeTO(intf, pipeOut, out, n, 200, 500);
            if (r) LOG("MIDI write failed 0x%x", r);
        }
        pthread_mutex_unlock(&lock);
        if (verbose) { fprintf(stderr, "MIDI->USB:"); for (int k = 0; k < n; k++) fprintf(stderr, " %02x", out[k]); fprintf(stderr, "\n"); }
    }
}

// ---------------- USB ----------------
static void read_done(void *ref, IOReturn r, void *arg0);
static void read_submit(void) {
    IOReturn r = (*intf)->ReadPipeAsync(intf, pipeIn, rx, RXBUF, read_done, NULL);
    if (r) LOG("ReadPipeAsync 0x%x", r);
}
static void read_done(void *ref, IOReturn r, void *arg0) {
    if (r == kIOReturnAborted || r == kIOReturnNoDevice || r == kIOReturnNotResponding) { LOG("MIDI input ended 0x%x", r); return; }
    if (r == kIOUSBPipeStalled) { (*intf)->ClearPipeStallBothEnds(intf, pipeIn); read_submit(); return; }
    if (r == kIOReturnSuccess) usb_to_midi(rx, (int)(uintptr_t)arg0);
    read_submit();
}

static io_service_t find_device(void) {
    CFMutableDictionaryRef m = IOServiceMatching("IOUSBHostDevice");
    int v = VID, p = PID;
    CFNumberRef nv = CFNumberCreate(NULL, kCFNumberIntType, &v), np = CFNumberCreate(NULL, kCFNumberIntType, &p);
    CFDictionarySetValue(m, CFSTR("idVendor"), nv); CFDictionarySetValue(m, CFSTR("idProduct"), np);
    CFRelease(nv); CFRelease(np);
    return IOServiceGetMatchingService(kIOMainPortDefault, m);
}

static CFRunLoopSourceRef asyncSrc;

static void close_usb(void) {
    pthread_mutex_lock(&lock);
    if (intf) {
        if (asyncSrc) { CFRunLoopRemoveSource(CFRunLoopGetMain(), asyncSrc, kCFRunLoopDefaultMode); asyncSrc = NULL; }
        (*intf)->USBInterfaceClose(intf); (*intf)->Release(intf); intf = NULL;
    }
    pthread_mutex_unlock(&lock);
}

static int open_usb(void) {
    io_service_t svc = find_device(); if (!svc) return -1;
    IOCFPlugInInterface **plug = NULL; SInt32 sc;
    IOReturn r = IOCreatePlugInInterfaceForService(svc, kIOUSBDeviceUserClientTypeID, kIOCFPlugInInterfaceID, &plug, &sc);
    IOObjectRelease(svc); if (r || !plug) return -1;
    IOUSBDeviceInterface650 **dev = NULL;
    (*plug)->QueryInterface(plug, CFUUIDGetUUIDBytes(kIOUSBDeviceInterfaceID650), (LPVOID *)&dev);
    IODestroyPlugInInterface(plug); if (!dev) return -1;
    UInt8 cfg = 0; (*dev)->GetConfiguration(dev, &cfg);
    if (cfg == 0) {
        if ((r = (*dev)->USBDeviceOpen(dev))) { (*dev)->Release(dev); return r; }   // audio driver may be configuring it
        r = (*dev)->SetConfiguration(dev, 1);
        (*dev)->USBDeviceClose(dev);
        if (r) { (*dev)->Release(dev); return r; }
    }
    IOUSBFindInterfaceRequest req = { kIOUSBFindInterfaceDontCare, kIOUSBFindInterfaceDontCare, kIOUSBFindInterfaceDontCare, kIOUSBFindInterfaceDontCare };
    io_iterator_t it; (*dev)->CreateInterfaceIterator(dev, &req, &it);
    io_service_t is; Intf found = NULL;
    while ((is = IOIteratorNext(it))) {
        IOCFPlugInInterface **ip = NULL;
        if (!found && IOCreatePlugInInterfaceForService(is, kIOUSBInterfaceUserClientTypeID, kIOCFPlugInInterfaceID, &ip, &sc) == 0 && ip) {
            Intf i = NULL; (*ip)->QueryInterface(ip, CFUUIDGetUUIDBytes(kIOUSBInterfaceInterfaceID700), (LPVOID *)&i);
            IODestroyPlugInInterface(ip);
            UInt8 num = 0xff; if (i) (*i)->GetInterfaceNumber(i, &num);
            if (num == MIDI_IF) found = i; else if (i) (*i)->Release(i);
        }
        IOObjectRelease(is);
    }
    IOObjectRelease(it); (*dev)->Release(dev);
    if (!found) return -1;
    if ((r = (*found)->USBInterfaceOpen(found))) { (*found)->Release(found); return r; }
    (*found)->SetAlternateInterface(found, 0);
    UInt8 n, dir, num, tt, iv; UInt16 mp; pipeIn = pipeOut = 0;
    (*found)->GetNumEndpoints(found, &n);
    for (UInt8 k = 1; k <= n; k++) {
        (*found)->GetPipeProperties(found, k, &dir, &num, &tt, &mp, &iv);
        if (tt == kUSBBulk && dir == kUSBIn) pipeIn = k;
        if (tt == kUSBBulk && dir == kUSBOut) pipeOut = k;
    }
    if (!pipeIn || !pipeOut) { (*found)->USBInterfaceClose(found); (*found)->Release(found); return -1; }
    (*found)->CreateInterfaceAsyncEventSource(found, &asyncSrc);
    CFRunLoopAddSource(CFRunLoopGetMain(), asyncSrc, kCFRunLoopDefaultMode);
    pthread_mutex_lock(&lock); intf = found; pthread_mutex_unlock(&lock);
    read_submit();
    return 0;
}

// ---------------- CoreMIDI endpoints ----------------
static void create_ports(void) {
    if (src) return;
    MIDISourceCreate(client, CFSTR("QUAD-CAPTURE"), &src);
    MIDIDestinationCreate(client, CFSTR("QUAD-CAPTURE"), dst_read, NULL, &dst);
    MIDIObjectSetIntegerProperty(src, kMIDIPropertyUniqueID, UID_SRC);
    MIDIObjectSetIntegerProperty(dst, kMIDIPropertyUniqueID, UID_DST);
    MIDIObjectSetStringProperty(src, kMIDIPropertyManufacturer, CFSTR("Roland (community driver)"));
    MIDIObjectSetStringProperty(dst, kMIDIPropertyManufacturer, CFSTR("Roland (community driver)"));
}
static void remove_ports(void) {
    if (src) { MIDIEndpointDispose(src); src = 0; }
    if (dst) { MIDIEndpointDispose(dst); dst = 0; }
}

// ---------------- hot-plug ----------------
static int attempts;
static void try_connect(CFRunLoopTimerRef t, void *info) {
    if (intf) return;
    io_service_t s = find_device();
    if (!s) return;
    IOObjectRelease(s);
    int r = open_usb();
    if (r == 0) { create_ports(); LOG("QUAD-CAPTURE MIDI connected"); attempts = 0; }
    else if (++attempts % 20 == 1) LOG("MIDI interface not ready yet (0x%x), retrying", r);
}

static void on_added(void *ref, io_iterator_t it) {
    io_service_t s; while ((s = IOIteratorNext(it))) IOObjectRelease(s);
    try_connect(NULL, NULL);
}
static void on_removed(void *ref, io_iterator_t it) {
    io_service_t s; while ((s = IOIteratorNext(it))) IOObjectRelease(s);
    if (!intf) return;
    close_usb(); remove_ports(); LOG("QUAD-CAPTURE MIDI disconnected");
}

static CFMutableDictionaryRef match(void) {
    CFMutableDictionaryRef m = IOServiceMatching("IOUSBHostDevice");
    int v = VID, p = PID;
    CFNumberRef nv = CFNumberCreate(NULL, kCFNumberIntType, &v), np = CFNumberCreate(NULL, kCFNumberIntType, &p);
    CFDictionarySetValue(m, CFSTR("idVendor"), nv); CFDictionarySetValue(m, CFSTR("idProduct"), np);
    CFRelease(nv); CFRelease(np);
    return m;
}

int main(int argc, char **argv) {
    verbose = argc > 1 && strcmp(argv[1], "-v") == 0;
    lg = os_log_create("local.quadcapture", "midi");
    OSStatus s = MIDIClientCreate(CFSTR("QUAD-CAPTURE MIDI"), NULL, NULL, &client);
    if (s) { LOG("MIDIClientCreate failed %d", (int)s); return 1; }
    IONotificationPortRef np = IONotificationPortCreate(kIOMainPortDefault);
    CFRunLoopAddSource(CFRunLoopGetMain(), IONotificationPortGetRunLoopSource(np), kCFRunLoopDefaultMode);
    io_iterator_t ai, ri;
    IOServiceAddMatchingNotification(np, kIOFirstMatchNotification, match(), on_added, NULL, &ai);
    IOServiceAddMatchingNotification(np, kIOTerminatedNotification, match(), on_removed, NULL, &ri);
    io_service_t x; while ((x = IOIteratorNext(ai))) IOObjectRelease(x);
    while ((x = IOIteratorNext(ri))) IOObjectRelease(x);
    // retry timer: covers the device not being ready right after enumeration
    CFRunLoopTimerRef t = CFRunLoopTimerCreate(NULL, CFAbsoluteTimeGetCurrent() + 0.1, 0.5, 0, 0, try_connect, NULL);
    CFRunLoopAddTimer(CFRunLoopGetMain(), t, kCFRunLoopDefaultMode);
    LOG("qc-midid started");
    CFRunLoopRun();
    return 0;
}
