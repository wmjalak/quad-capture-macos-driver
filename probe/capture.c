// Phase 1 probe: record from Roland QUAD-CAPTURE capture interface (if1) to WAV.
// usage: ./capture [seconds] [rate: 44100|48000|96000] [out.wav]
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/usb/IOUSBLib.h>
#include <IOKit/IOCFPlugIn.h>

#define CH 6
#define BPS 4               // bytes per subframe
#define MAXPKT 312
#define UFRAMES 64          // microframes per transfer (8 ms)
#define NXFER 8

typedef IOUSBInterfaceInterface700 **Intf;
static Intf intf; static UInt8 pipeRef; static int pipeMax;
static FILE *out; static long totalFrames, targetFrames;
static int inflight; static UInt64 nextFrame;
static int32_t peak[CH]; static long lowByteNonZero, shortPkts, errPkts, pkts;
static UInt64 hist[MAXPKT/(CH*BPS)+2];

typedef struct { UInt8 *buf; IOUSBIsocFrame fl[UFRAMES]; } Xfer;
static Xfer xf[NXFER];
#define OCH 4
static Intf ointf; static UInt8 opipe; static int ofpp; static long oacc; static int orate; static double ophase; static int tone;
static Xfer oxf[NXFER]; static UInt64 onext; static int oinflight; static long opkts, oerr;
static void osubmit(Xfer *x);
static void odone(void *refcon, IOReturn res, void *arg0) {
    Xfer *x = refcon; oinflight--;
    for (int i = 0; i < UFRAMES; i++) { opkts++; if (x->fl[i].frStatus) oerr++; }
    if (totalFrames < targetFrames) osubmit(x);
}
static void osubmit(Xfer *x) {
    // fixed packet size: rate/8000 frames per microframe (exact for 48k/96k)
    int32_t *s = (int32_t*)x->buf;
    for (int i = 0; i < UFRAMES; i++) {
        oacc += orate; int nf = oacc / 8000; oacc -= nf * 8000L;
        x->fl[i].frReqCount = nf*OCH*BPS; x->fl[i].frActCount = 0; x->fl[i].frStatus = 0;
        for (int f = 0; f < nf; f++) {
            int32_t v = tone ? (int32_t)(sin(ophase) * 0.1 * 2147483647.0) : 0;
            ophase += 2*M_PI*440.0/orate; if (ophase > 2*M_PI) ophase -= 2*M_PI;
            for (int c = 0; c < OCH; c++) *s++ = v;
        }
    }
    IOReturn r = (*ointf)->WriteIsochPipeAsync(ointf, opipe, x->buf, onext, UFRAMES, x->fl, odone, x);
    if (r) { fprintf(stderr, "WriteIsochPipeAsync 0x%x\n", r); return; }
    onext += UFRAMES/8; oinflight++;
}

static void submit(Xfer *x);

static void done(void *refcon, IOReturn res, void *arg0) {
    Xfer *x = refcon; inflight--;
    if (res != kIOReturnSuccess && res != kIOReturnUnderrun && res != kIOReturnAborted) fprintf(stderr, "xfer result 0x%x\n", res);
    for (int i = 0; i < UFRAMES; i++) {
        pkts++;
        if (x->fl[i].frStatus != kIOReturnSuccess && x->fl[i].frStatus != kIOReturnUnderrun) { errPkts++; continue; }
        int n = x->fl[i].frActCount; UInt8 *p = x->buf + i*pipeMax;
        int frames = n / (CH*BPS);
        if (frames < (int)(sizeof hist/sizeof *hist)) hist[frames]++;
        if (n % (CH*BPS)) shortPkts++;
        if (totalFrames >= targetFrames) continue;
        for (int f = 0; f < frames; f++) for (int c = 0; c < CH; c++) {
            UInt8 *s = p + (f*CH + c)*BPS;
            int32_t v = (int32_t)(s[0] | s[1]<<8 | s[2]<<16 | (UInt32)s[3]<<24);
            if (s[0] != 0xff) lowByteNonZero++;
            s[0] = 0; v &= ~0xff;
            int32_t a = v == INT32_MIN ? INT32_MAX : abs(v);
            if (a > peak[c]) peak[c] = a;
        }
        fwrite(p, 1, frames*CH*BPS, out); totalFrames += frames;
    }
    if (totalFrames < targetFrames) submit(x);
    if (inflight == 0) CFRunLoopStop(CFRunLoopGetCurrent());
}

static void submit(Xfer *x) {
    for (int i = 0; i < UFRAMES; i++) { x->fl[i].frReqCount = pipeMax; x->fl[i].frActCount = 0; x->fl[i].frStatus = 0; }
    IOReturn r = (*intf)->ReadIsochPipeAsync(intf, pipeRef, x->buf, nextFrame, UFRAMES, x->fl, done, x);
    if (r) { fprintf(stderr, "ReadIsochPipeAsync 0x%x\n", r); return; }
    nextFrame += UFRAMES/8; inflight++;
}

static void wavhdr(FILE *f, int rate, long frames) {
    UInt32 data = frames*CH*BPS;
    fseek(f, 0, SEEK_SET);
    fwrite("RIFF", 1, 4, f); UInt32 v = 36 + data; fwrite(&v, 4, 1, f); fwrite("WAVEfmt ", 1, 8, f);
    v = 16; fwrite(&v, 4, 1, f); UInt16 s = 1; fwrite(&s, 2, 1, f); s = CH; fwrite(&s, 2, 1, f);
    v = rate; fwrite(&v, 4, 1, f); v = rate*CH*BPS; fwrite(&v, 4, 1, f); s = CH*BPS; fwrite(&s, 2, 1, f);
    s = 32; fwrite(&s, 2, 1, f); fwrite("data", 1, 4, f); fwrite(&data, 4, 1, f);
}

int main(int argc, char **argv) {
    double secs = argc > 1 ? atof(argv[1]) : 5; int rate = argc > 2 ? atoi(argv[2]) : 48000;
    const char *path = argc > 3 ? argv[3] : "capture.wav";
    int alt = rate == 44100 ? 1 : rate == 48000 ? 2 : rate == 96000 ? 3 : 0;
    if (!alt) { fprintf(stderr, "rate must be 44100/48000/96000\n"); return 1; }

    CFMutableDictionaryRef m = IOServiceMatching("IOUSBHostDevice");
    int vid = 0x0582, pid = 0x012f;
    CFDictionarySetValue(m, CFSTR("idVendor"), CFNumberCreate(NULL, kCFNumberIntType, &vid));
    CFDictionarySetValue(m, CFSTR("idProduct"), CFNumberCreate(NULL, kCFNumberIntType, &pid));
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, m);
    if (!svc) { fprintf(stderr, "device not found\n"); return 1; }
    IOCFPlugInInterface **plug; SInt32 score;
    IOCreatePlugInInterfaceForService(svc, kIOUSBDeviceUserClientTypeID, kIOCFPlugInInterfaceID, &plug, &score);
    IOUSBDeviceInterface650 **dev;
    (*plug)->QueryInterface(plug, CFUUIDGetUUIDBytes(kIOUSBDeviceInterfaceID650), (LPVOID*)&dev);
    UInt8 cfg = 0; (*dev)->GetConfiguration(dev, &cfg);
    printf("current configuration: %d\n", cfg);
    if (cfg == 0) {
        IOReturn r = (*dev)->USBDeviceOpen(dev); if (r) { fprintf(stderr, "USBDeviceOpen 0x%x\n", r); return 1; }
        r = (*dev)->SetConfiguration(dev, 1); if (r) { fprintf(stderr, "SetConfiguration 0x%x\n", r); return 1; }
    }

    IOUSBFindInterfaceRequest req = { kIOUSBFindInterfaceDontCare, kIOUSBFindInterfaceDontCare, kIOUSBFindInterfaceDontCare, kIOUSBFindInterfaceDontCare };
    io_iterator_t it; (*dev)->CreateInterfaceIterator(dev, &req, &it);
    io_service_t is;
    while ((is = IOIteratorNext(it))) {
        IOCFPlugInInterface **ip; IOCreatePlugInInterfaceForService(is, kIOUSBInterfaceUserClientTypeID, kIOCFPlugInInterfaceID, &ip, &score);
        Intf i; (*ip)->QueryInterface(ip, CFUUIDGetUUIDBytes(kIOUSBInterfaceInterfaceID700), (LPVOID*)&i);
        UInt8 num; (*i)->GetInterfaceNumber(i, &num);
        if (num == 1) intf = i;
        if (num == 0) ointf = i;
    }
    if (!intf || !ointf) { fprintf(stderr, "capture interface not found\n"); return 1; }
    IOReturn r = (*intf)->USBInterfaceOpen(intf); if (r) { fprintf(stderr, "USBInterfaceOpen 0x%x\n", r); return 1; }
    r = (*ointf)->USBInterfaceOpen(ointf); if (r) { fprintf(stderr, "out USBInterfaceOpen 0x%x\n", r); return 1; }
    r = (*ointf)->SetAlternateInterface(ointf, alt); if (r) { fprintf(stderr, "out SetAlternateInterface 0x%x\n", r); return 1; }
    { UInt8 n; (*ointf)->GetNumEndpoints(ointf, &n);
      for (UInt8 k = 1; k <= n; k++) { UInt8 dir, num, tt, iv; UInt16 mp; (*ointf)->GetPipeProperties(ointf, k, &dir, &num, &tt, &mp, &iv);
        printf("out pipe %d: ep %d dir %d type %d maxpkt %d\n", k, num, dir, tt, mp); if (dir == kUSBOut) opipe = k; } }
    orate = rate; ofpp = rate / 8000; tone = getenv("TONE") != NULL;
    r = (*intf)->SetAlternateInterface(intf, alt); if (r) { fprintf(stderr, "SetAlternateInterface 0x%x\n", r); return 1; }
    UInt8 neps; (*intf)->GetNumEndpoints(intf, &neps);
    for (UInt8 k = 1; k <= neps; k++) {
        UInt8 dir, num, tt, iv; UInt16 mp; (*intf)->GetPipeProperties(intf, k, &dir, &num, &tt, &mp, &iv);
        printf("pipe %d: ep %d dir %d type %d maxpkt %d interval %d\n", k, num, dir, tt, mp, iv);
        if (num == 5 && dir == kUSBIn) { pipeRef = k; pipeMax = mp; }
    }
    if (!pipeRef) { fprintf(stderr, "iso IN pipe not found\n"); return 1; }

    // UAC1 SET_CUR sampling frequency on endpoint 0x85 (harmless if device ignores it)
    int eps[2] = { 0x05, 0x85 };
    for (int e = 0; e < 2; e++) {
        UInt8 freq[3] = { rate & 0xff, (rate>>8)&0xff, (rate>>16)&0xff };
        IOUSBDevRequest dr = { .bmRequestType = 0x22, .bRequest = 0x01, .wValue = 0x0100, .wIndex = eps[e], .wLength = 3, .pData = freq };
        r = (*dev)->DeviceRequest(dev, &dr);
        UInt8 got[3] = {0}; IOUSBDevRequest gr = { .bmRequestType = 0xa2, .bRequest = 0x81, .wValue = 0x0100, .wIndex = eps[e], .wLength = 3, .pData = got };
        IOReturn r2 = (*dev)->DeviceRequest(dev, &gr);
        printf("ep 0x%02x SET_CUR %d: 0x%x, GET_CUR: 0x%x -> %d\n", eps[e], rate, r, r2, got[0] | got[1]<<8 | got[2]<<16);
    }

    CFRunLoopSourceRef src; (*intf)->CreateInterfaceAsyncEventSource(intf, &src);
    CFRunLoopAddSource(CFRunLoopGetCurrent(), src, kCFRunLoopDefaultMode);
    CFRunLoopSourceRef osrc; (*ointf)->CreateInterfaceAsyncEventSource(ointf, &osrc);
    CFRunLoopAddSource(CFRunLoopGetCurrent(), osrc, kCFRunLoopDefaultMode);

    out = fopen(path, "wb"); wavhdr(out, rate, 0);
    targetFrames = (long)(secs * rate);
    AbsoluteTime at; (*intf)->GetBusFrameNumber(intf, &nextFrame, &at);
    onext = nextFrame + 5; nextFrame += 10;
    for (int k = 0; k < NXFER; k++) { oxf[k].buf = calloc(1, UFRAMES*(ofpp+1)*OCH*BPS); osubmit(&oxf[k]); }
    if (getenv("CAPDELAY")) { double dl = atof(getenv("CAPDELAY")); printf("playback only for %.1f s\n", dl);
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, dl, false);
        (*intf)->GetBusFrameNumber(intf, &nextFrame, &at); nextFrame += 4; }
    for (int k = 0; k < NXFER; k++) { xf[k].buf = malloc(UFRAMES*MAXPKT); submit(&xf[k]); }
    printf("recording %.1f s at %d Hz...\n", secs, rate); fflush(stdout);
    UInt64 f0 = nextFrame;
    for (double t = 0; inflight && t < secs + 3; t += 0.5) {
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.5, false);
        UInt64 fn; (*intf)->GetBusFrameNumber(intf, &fn, &at);
        if (t == 0 || totalFrames == 0) printf("t=%.1f busframe=%llu (start %llu) inflight=%d frames=%ld pkts=%ld\n", t, fn, f0, inflight, totalFrames, pkts);
    }
    if (oinflight) { (*ointf)->AbortPipe(ointf, opipe); CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.3, false); }
    printf("out packets %ld, out errors %ld\n", opkts, oerr);
    if (inflight) { printf("timeout, aborting pipe\n"); (*intf)->AbortPipe(intf, pipeRef); CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.5, false); }

    wavhdr(out, rate, totalFrames); fclose(out);
    printf("wrote %ld frames (%.2f s) to %s\n", totalFrames, (double)totalFrames/rate, path);
    printf("packets %ld, errors %ld, misaligned %ld\n", pkts, errPkts, shortPkts);
    printf("frames-per-packet histogram:"); for (size_t k = 0; k < sizeof hist/sizeof *hist; k++) if (hist[k]) printf(" %zu:%llu", k, hist[k]); printf("\n");
    printf("samples with nonzero low byte: %ld (pad byte != 0xFF; expected 0)\n", lowByteNonZero);
    for (int c = 0; c < CH; c++) printf("ch%d peak %7.1f dBFS\n", c+1, peak[c] ? 20*log10(peak[c]/2147483648.0) : -999.0);
    (*intf)->SetAlternateInterface(intf, 0); (*intf)->USBInterfaceClose(intf);
    (*ointf)->SetAlternateInterface(ointf, 0); (*ointf)->USBInterfaceClose(ointf);
    return 0;
}
