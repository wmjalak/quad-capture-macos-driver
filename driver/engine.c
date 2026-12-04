// QUAD-CAPTURE user-space USB audio engine. See engine.h.
//
// Device facts (from descriptor dump + probing):
//   interface 0 = playback, iso OUT ep 0x05, 4 ch, 4-byte subframes
//   interface 1 = capture,  iso IN  ep 0x85, 6 ch, 4-byte subframes (implicit feedback source)
//   alt 1 = 44.1 kHz (the only rate that streams without an unknown vendor command)
//   subframe layout: byte0 = pad (0xFF on capture), bytes1..3 = 24-bit little-endian sample
//   capture only delivers data while playback is streaming (Roland "playback first").
#include "engine.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <math.h>
#include <pthread.h>
#include <unistd.h>
#include <stdatomic.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/usb/IOUSBLib.h>
#include <IOKit/IOCFPlugIn.h>

#define ALT        1
#define IN_FRAME_BYTES  (QC_IN_CH * 4)
#define OUT_FRAME_BYTES (QC_OUT_CH * 4)
#define IN_MAXPKT  168     // alt 1 capture max packet
#define OUT_MAXPKT 112     // alt 1 playback max packet
#define UF_IN      16      // microframes per IN transfer (2 ms)
#define UF_OUT     16      // microframes per OUT transfer (2 ms)
#define NX_IN      8
#define NX_OUT     4
#define LOCK_OBS   400     // observations before the clock is reported locked (~50 ms)
#define FIFO_N     2048

typedef IOUSBInterfaceInterface700 **Intf;
typedef IOUSBDeviceInterface650 **Dev;

typedef struct { uint8_t *buf; uint64_t frame; IOUSBIsocFrame fl[UF_IN > UF_OUT ? UF_IN : UF_OUT]; } Xfer;
typedef struct { double C0, H0, B; } Model;

static qc_log_fn g_log;
static double *dbgAF, *dbgAH; static int dbgAN;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

// --- USB handles (owned by start/stop) ---
static Dev  g_dev; static bool g_devOpened;
static Intf g_in, g_out;
static UInt8 g_inPipe, g_outPipe;
static pthread_t g_thread; static CFRunLoopRef g_rl;
static atomic_bool g_running, g_stopping, g_failed;
static atomic_int g_threadReady;

// --- USB thread state ---
static Xfer g_ix[NX_IN], g_ox[NX_OUT];
static int g_inInflight, g_outInflight;
static uint64_t g_inNext, g_outNext;
static long g_oacc;
static bool g_inStarted;
static int64_t g_C;                       // capture frame counter (USB thread)
static uint8_t g_fifo[FIFO_N]; static int g_fh, g_ft;
static bool g_outActive;
static int64_t g_outCounter;
static int g_inXferCount;
static double g_ticksPerSec, g_nominalB;

// --- shared with HAL threads ---
static float g_inRing[QC_RING * QC_IN_CH];
static float g_outRing[QC_RING * QC_OUT_CH];
static _Atomic int64_t g_inWritten;
static _Atomic int64_t g_outRead;
static _Atomic uint32_t g_mseq; static Model g_model; static atomic_bool g_locked;
static int64_t g_nobs; static bool g_mInit;
static _Atomic double g_lastZ;
static _Atomic int64_t st_inMissing, st_inPackets, st_inErrors, st_outErrors, st_outLate, st_outResyncs, st_fifoUnder;
static _Atomic double st_outLead;

static void logf_(const char *fmt, ...) {
    char b[512]; va_list ap; va_start(ap, fmt); vsnprintf(b, sizeof b, fmt, ap); va_end(ap);
    if (g_log) g_log(b); else fprintf(stderr, "[qc] %s\n", b);
}
void qc_set_logger(qc_log_fn fn) { g_log = fn; }

static io_service_t find_device(void) {
    CFMutableDictionaryRef m = IOServiceMatching("IOUSBHostDevice");
    int vid = QC_VID, pid = QC_PID;
    CFNumberRef v = CFNumberCreate(NULL, kCFNumberIntType, &vid), p = CFNumberCreate(NULL, kCFNumberIntType, &pid);
    CFDictionarySetValue(m, CFSTR("idVendor"), v); CFDictionarySetValue(m, CFSTR("idProduct"), p);
    CFRelease(v); CFRelease(p);
    return IOServiceGetMatchingService(kIOMainPortDefault, m);
}

bool qc_device_present(void) {
    io_service_t s = find_device(); if (!s) return false; IOObjectRelease(s); return true;
}

// ---------------- clock model ----------------
static void model_write(const Model *m) {
    atomic_fetch_add_explicit(&g_mseq, 1, memory_order_acq_rel);
    atomic_thread_fence(memory_order_release);
    g_model = *m;
    atomic_thread_fence(memory_order_release);
    atomic_fetch_add_explicit(&g_mseq, 1, memory_order_acq_rel);
}
static Model model_read(void) {
    Model m; uint32_t s1, s2;
    do {
        s1 = atomic_load_explicit(&g_mseq, memory_order_acquire);
        atomic_thread_fence(memory_order_acquire);
        m = g_model;
        atomic_thread_fence(memory_order_acquire);
        s2 = atomic_load_explicit(&g_mseq, memory_order_acquire);
    } while ((s1 & 1) || s1 != s2);
    return m;
}

// The bus frame counter only ticks once per 1 ms frame and the time returned with it
// is the time of the call, not of the frame start. So h - f*1ms is a sawtooth whose
// lower envelope is the frame-start offset. Track that envelope, with a slow upward
// leak so it can follow a small drift between the USB and host clocks.
static double g_busT0; static uint64_t g_busFref; static double g_env, g_ticksPerFrame; static bool g_envInit;
#define ENV_LEAK 0.5   // ticks per sample (~0.02 us; ~500 samples/s -> follows up to ~10 ppm)

static inline double uf_host(uint64_t uf) {   // host time at the start of bus microframe uf
    return g_busT0 + g_env + ((double)uf / 8.0 - (double)g_busFref) * g_ticksPerFrame;
}

static void bus_sample(void) {
    UInt64 f; AbsoluteTime at;
    if ((*g_in)->GetBusFrameNumberWithTime(g_in, &f, &at) != kIOReturnSuccess) return;
    double h = (double)*(uint64_t *)&at;
    if (!g_envInit) { g_busT0 = h; g_busFref = f; g_ticksPerFrame = g_ticksPerSec / 1000.0; g_env = 0; g_envInit = true; }
    if (dbgAF && dbgAN < 1000) { dbgAF[dbgAN] = (double)f; dbgAH[dbgAN] = h; dbgAN++; }
    double o = h - g_busT0 - ((double)f - (double)g_busFref) * g_ticksPerFrame;
    g_env += ENV_LEAK;
    if (o < g_env) g_env = o;
}

static void bus_calibrate(void) {
    g_envInit = false;
    for (int i = 0; i < 48; i++) { bus_sample(); usleep(230); }
}

#define DBG_N 200000
static double *dbgC, *dbgH; static int dbgN;
void qc_debug_enable(void) { dbgC = calloc(DBG_N, 8); dbgH = calloc(DBG_N, 8); dbgAF = calloc(1000, 8); dbgAH = calloc(1000, 8); }
void qc_debug_dump(const char *path) {
    FILE *f = fopen(path, "w"); if (!f) return;
    for (int i = 0; i < dbgN; i++) fprintf(f, "o %.0f %.3f\n", dbgC[i], dbgH[i]);
    for (int i = 0; i < dbgAN; i++) fprintf(f, "a %.0f %.3f\n", dbgAF[i], dbgAH[i]);
    fclose(f);
}
static void model_obs(double C, double H) {
    if (dbgC && dbgN < DBG_N) { dbgC[dbgN] = C; dbgH[dbgN] = H; dbgN++; }
    static Model m;
    if (!g_mInit) { m.C0 = C; m.H0 = H; m.B = g_nominalB; g_mInit = true; g_nobs = 0; model_write(&m); return; }
    double pred = m.H0 + (C - m.C0) * m.B;
    double e = H - pred;
    if (fabs(e) > g_ticksPerSec * 0.002) {            // >2 ms off: re-anchor phase
        logf_("clock model re-anchor, error %.0f us", e / g_ticksPerSec * 1e6);
        m.C0 = C; m.H0 = H; model_write(&m); return;
    }
    double a = g_nobs < 200 ? 0.05 : g_nobs < 4000 ? 0.01 : 0.002;
    double k = a * a / (4.0 * (QC_RATE / 8000.0));
    m.H0 = pred + a * e; m.C0 = C; m.B += k * e;
    g_nobs++;
    model_write(&m);
    if (g_nobs == LOCK_OBS) atomic_store(&g_locked, true);
}

static double sample_at_host(double h) { Model m = model_read(); return m.C0 + (h - m.H0) / m.B; }

bool qc_get_zero_ts(uint32_t period, double *sampleTime, uint64_t *hostTime) {
    if (!atomic_load(&g_locked)) return false;
    Model m = model_read();
    double now = (double)mach_absolute_time();
    double S = m.C0 + (now - m.H0) / m.B;
    double Z = floor(S / period) * period;
    double last = atomic_load(&g_lastZ);
    if (Z < last) Z = last;
    atomic_store(&g_lastZ, Z);
    *sampleTime = Z;
    *hostTime = (uint64_t)llround(m.H0 + (Z - m.C0) * m.B);
    return true;
}

double qc_host_ticks_per_frame(void) { return atomic_load(&g_locked) ? model_read().B : g_nominalB; }

// ---------------- ring access ----------------
void qc_read_input(int64_t t, uint32_t n, float *dst) {
    int64_t w = atomic_load_explicit(&g_inWritten, memory_order_acquire);
    for (uint32_t i = 0; i < n; i++) {
        int64_t s = t + i; float *d = dst + i * QC_IN_CH;
        if (s >= w && s >= 0) atomic_fetch_add(&st_inMissing, 1);
        if (s < 0 || s >= w || s < w - (QC_RING - 64)) { memset(d, 0, sizeof(float) * QC_IN_CH); continue; }
        memcpy(d, &g_inRing[(s & (QC_RING - 1)) * QC_IN_CH], sizeof(float) * QC_IN_CH);
    }
}

void qc_write_output(int64_t t, uint32_t n, const float *src) {
    int64_t oc = atomic_load_explicit(&g_outRead, memory_order_acquire);
    for (uint32_t i = 0; i < n; i++) {
        int64_t s = t + i;
        if (s < oc) { atomic_fetch_add(&st_outLate, 1); continue; }
        if (s >= oc + QC_RING - 64) continue;
        memcpy(&g_outRing[(s & (QC_RING - 1)) * QC_OUT_CH], src + i * QC_OUT_CH, sizeof(float) * QC_OUT_CH);
    }
}

// ---------------- USB streaming (runs on g_thread) ----------------
static bool fatal(IOReturn r) {
    return r == kIOReturnAborted || r == kIOReturnNoDevice || r == kIOReturnNotResponding || r == kIOReturnNotOpen
        || r == kIOReturnOffline;
}

static void in_submit(Xfer *x);
static void out_submit(Xfer *x);

static void in_done(void *refcon, IOReturn res, void *arg0) {
    Xfer *x = refcon; g_inInflight--;
    if (atomic_load(&g_stopping)) return;
    if (fatal(res)) { logf_("capture stream ended: 0x%x", res); atomic_store(&g_failed, true); return; }
    bus_sample();
    for (int i = 0; i < UF_IN; i++) {
        st_inPackets++;
        IOReturn fs = x->fl[i].frStatus;
        if (fs != kIOReturnSuccess && fs != kIOReturnUnderrun) { st_inErrors++; }
        int nf = x->fl[i].frActCount / IN_FRAME_BYTES;
        if (!g_inStarted) { if (nf == 0) continue; g_inStarted = true; logf_("capture data started"); }
        model_obs((double)g_C, uf_host(x->frame * 8 + i));
        const uint8_t *p = x->buf + i * IN_MAXPKT;
        for (int f = 0; f < nf; f++) {
            float *d = &g_inRing[((g_C + f) & (QC_RING - 1)) * QC_IN_CH];
            for (int c = 0; c < QC_IN_CH; c++, p += 4) {
                int32_t v = (int32_t)((uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24);
                d[c] = (float)v * (1.0f / 2147483648.0f);
            }
        }
        g_C += nf;
        atomic_store_explicit(&g_inWritten, g_C, memory_order_release);
        int fill = (g_fh - g_ft + FIFO_N) % FIFO_N;
        if (fill > 256) g_ft = (g_ft + 1) % FIFO_N;
        g_fifo[g_fh] = (uint8_t)nf; g_fh = (g_fh + 1) % FIFO_N;
    }
    in_submit(x);
}

static void in_submit(Xfer *x) {
    for (int attempt = 0; attempt < 2; attempt++) {
        for (int i = 0; i < UF_IN; i++) { x->fl[i].frReqCount = IN_MAXPKT; x->fl[i].frActCount = 0; x->fl[i].frStatus = 0; }
        x->frame = g_inNext;
        IOReturn r = (*g_in)->ReadIsochPipeAsync(g_in, g_inPipe, x->buf, g_inNext, UF_IN, x->fl, in_done, x);
        if (r == kIOReturnSuccess) { g_inNext += UF_IN / 8; g_inInflight++; return; }
        if (r == kIOReturnIsoTooOld && attempt == 0) {
            UInt64 f; AbsoluteTime at; (*g_in)->GetBusFrameNumber(g_in, &f, &at);
            uint64_t lostUf = (f + 2 - g_inNext) * 8;
            logf_("capture fell behind, skipping %llu microframes", lostUf);
            if (g_inStarted) {   // keep sample time continuous with the bus clock: zero-fill the gap
                int64_t lost = (int64_t)llround(lostUf * (QC_RATE / 8000.0));
                for (int64_t s = 0; s < lost; s++) memset(&g_inRing[((g_C + s) & (QC_RING - 1)) * QC_IN_CH], 0, sizeof(float) * QC_IN_CH);
                g_C += lost; atomic_store_explicit(&g_inWritten, g_C, memory_order_release);
            }
            g_inNext = f + 2; continue;
        }
        logf_("ReadIsochPipeAsync failed 0x%x", r); atomic_store(&g_failed, true); return;
    }
}

static void out_done(void *refcon, IOReturn res, void *arg0) {
    Xfer *x = refcon; g_outInflight--;
    if (atomic_load(&g_stopping)) return;
    if (fatal(res)) { logf_("playback stream ended: 0x%x", res); atomic_store(&g_failed, true); return; }
    for (int i = 0; i < UF_OUT; i++) if (x->fl[i].frStatus != kIOReturnSuccess) st_outErrors++;
    out_submit(x);
}

static void out_fill(Xfer *x) {
    double expected = 0;
    if (atomic_load(&g_locked)) {
        expected = sample_at_host(uf_host(x->frame * 8));
        if (!g_outActive) {
            g_outCounter = (int64_t)llround(expected); g_outActive = true;
            atomic_store_explicit(&g_outRead, g_outCounter, memory_order_release);
            logf_("playback aligned to sample time %lld", g_outCounter);
        } else {
            double lead = (double)g_outCounter - expected;
            atomic_store(&st_outLead, lead);
            if (fabs(lead) > 32) {
                st_outResyncs++; logf_("playback resync (off by %.1f frames)", lead);
                g_outCounter = (int64_t)llround(expected);
            }
        }
    }
    uint8_t *p = x->buf;
    for (int i = 0; i < UF_OUT; i++) {
        int nf;
        if (g_fh != g_ft) { nf = g_fifo[g_ft]; g_ft = (g_ft + 1) % FIFO_N; g_oacc = 0; }
        else { if (g_inStarted) st_fifoUnder++; g_oacc += QC_RATE; nf = (int)(g_oacc / 8000); g_oacc -= nf * 8000L; }
        if (nf * OUT_FRAME_BYTES > OUT_MAXPKT) nf = OUT_MAXPKT / OUT_FRAME_BYTES;
        x->fl[i].frReqCount = nf * OUT_FRAME_BYTES; x->fl[i].frActCount = 0; x->fl[i].frStatus = 0;
        for (int f = 0; f < nf; f++) {
            if (g_outActive) {
                float *s = &g_outRing[(g_outCounter & (QC_RING - 1)) * QC_OUT_CH];
                for (int c = 0; c < QC_OUT_CH; c++) {
                    float v = s[c]; s[c] = 0;
                    if (v > 1.0f) v = 1.0f; else if (v < -1.0f) v = -1.0f;
                    uint32_t u = (uint32_t)(int32_t)lrintf(v * 8388607.0f) << 8;
                    p[0] = 0; p[1] = u >> 8; p[2] = u >> 16; p[3] = u >> 24; p += 4;
                }
                g_outCounter++;
            } else { memset(p, 0, OUT_FRAME_BYTES); p += OUT_FRAME_BYTES; }
        }
        if (g_outActive) atomic_store_explicit(&g_outRead, g_outCounter, memory_order_release);
    }
}

static void out_submit(Xfer *x) {
    for (int attempt = 0; attempt < 2; attempt++) {
        x->frame = g_outNext;
        out_fill(x);
        IOReturn r = (*g_out)->WriteIsochPipeAsync(g_out, g_outPipe, x->buf, g_outNext, UF_OUT, x->fl, out_done, x);
        if (r == kIOReturnSuccess) { g_outNext += UF_OUT / 8; g_outInflight++; return; }
        if (r == kIOReturnIsoTooOld && attempt == 0) {
            UInt64 f; AbsoluteTime at; (*g_out)->GetBusFrameNumber(g_out, &f, &at);
            logf_("playback fell behind, skipping to frame %llu", f + 2);
            g_outNext = f + 2; continue;
        }
        logf_("WriteIsochPipeAsync failed 0x%x", r); atomic_store(&g_failed, true); return;
    }
}

static void set_rt_priority(void) {
    mach_timebase_info_data_t tb; mach_timebase_info(&tb);
    double ticksPerMs = 1e6 * tb.denom / tb.numer;
    thread_time_constraint_policy_data_t pol = {
        .period = (uint32_t)(2 * ticksPerMs), .computation = (uint32_t)(0.3 * ticksPerMs),
        .constraint = (uint32_t)(1 * ticksPerMs), .preemptible = 1 };
    thread_policy_set(pthread_mach_thread_np(pthread_self()), THREAD_TIME_CONSTRAINT_POLICY,
                      (thread_policy_t)&pol, THREAD_TIME_CONSTRAINT_POLICY_COUNT);
}

static void *usb_thread(void *arg) {
    pthread_setname_np("QUAD-CAPTURE USB");
    set_rt_priority();
    g_rl = CFRunLoopGetCurrent();
    CFRunLoopSourceRef s1, s2;
    (*g_in)->CreateInterfaceAsyncEventSource(g_in, &s1);
    (*g_out)->CreateInterfaceAsyncEventSource(g_out, &s2);
    CFRunLoopAddSource(g_rl, s1, kCFRunLoopDefaultMode);
    CFRunLoopAddSource(g_rl, s2, kCFRunLoopDefaultMode);

    bus_calibrate();
    UInt64 f; AbsoluteTime at; (*g_in)->GetBusFrameNumber(g_in, &f, &at);
    g_outNext = f + 4; g_inNext = f + 4;
    for (int k = 0; k < NX_OUT; k++) out_submit(&g_ox[k]);
    for (int k = 0; k < NX_IN; k++) in_submit(&g_ix[k]);
    atomic_store(&g_threadReady, 1);

    int spins = 0;
    while (!(atomic_load(&g_stopping) && g_inInflight == 0 && g_outInflight == 0)) {
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, true);
        if (atomic_load(&g_stopping)) {
            if (++spins > 40) { logf_("stop: transfers did not drain"); break; }
        }
    }
    CFRunLoopRemoveSource(g_rl, s1, kCFRunLoopDefaultMode);
    CFRunLoopRemoveSource(g_rl, s2, kCFRunLoopDefaultMode);
    return NULL;
}

// ---------------- open / close ----------------
static void release_handles(void) {
    if (g_in)  { (*g_in)->SetAlternateInterface(g_in, 0);  (*g_in)->USBInterfaceClose(g_in);  (*g_in)->Release(g_in);  g_in = NULL; }
    if (g_out) { (*g_out)->SetAlternateInterface(g_out, 0); (*g_out)->USBInterfaceClose(g_out); (*g_out)->Release(g_out); g_out = NULL; }
    if (g_dev) { if (g_devOpened) (*g_dev)->USBDeviceClose(g_dev); (*g_dev)->Release(g_dev); g_dev = NULL; g_devOpened = false; }
}

static int open_handles(void) {
    io_service_t svc = find_device();
    if (!svc) { logf_("device not found"); return -1; }
    IOCFPlugInInterface **plug; SInt32 score;
    IOReturn r = IOCreatePlugInInterfaceForService(svc, kIOUSBDeviceUserClientTypeID, kIOCFPlugInInterfaceID, &plug, &score);
    IOObjectRelease(svc);
    if (r || !plug) { logf_("device plugin failed 0x%x", r); return r ? r : -1; }
    (*plug)->QueryInterface(plug, CFUUIDGetUUIDBytes(kIOUSBDeviceInterfaceID650), (LPVOID *)&g_dev);
    IODestroyPlugInInterface(plug);
    if (!g_dev) return -1;
    UInt8 cfg = 0; (*g_dev)->GetConfiguration(g_dev, &cfg);
    if (cfg == 0) {
        r = (*g_dev)->USBDeviceOpen(g_dev); if (r) { logf_("USBDeviceOpen 0x%x", r); return r; }
        g_devOpened = true;
        r = (*g_dev)->SetConfiguration(g_dev, 1); if (r) { logf_("SetConfiguration 0x%x", r); return r; }
        // release the exclusive device open so the MIDI daemon can use interface 2
        (*g_dev)->USBDeviceClose(g_dev); g_devOpened = false;
    }
    IOUSBFindInterfaceRequest req = { kIOUSBFindInterfaceDontCare, kIOUSBFindInterfaceDontCare, kIOUSBFindInterfaceDontCare, kIOUSBFindInterfaceDontCare };
    io_iterator_t it; r = (*g_dev)->CreateInterfaceIterator(g_dev, &req, &it); if (r) return r;
    io_service_t is;
    while ((is = IOIteratorNext(it))) {
        IOCFPlugInInterface **ip = NULL;
        if (IOCreatePlugInInterfaceForService(is, kIOUSBInterfaceUserClientTypeID, kIOCFPlugInInterfaceID, &ip, &score) == 0 && ip) {
            Intf i = NULL; (*ip)->QueryInterface(ip, CFUUIDGetUUIDBytes(kIOUSBInterfaceInterfaceID700), (LPVOID *)&i);
            IODestroyPlugInInterface(ip);
            UInt8 num = 0xff; if (i) (*i)->GetInterfaceNumber(i, &num);
            if (num == 0 && !g_out) g_out = i; else if (num == 1 && !g_in) g_in = i; else if (i) (*i)->Release(i);
        }
        IOObjectRelease(is);
    }
    IOObjectRelease(it);
    if (!g_in || !g_out) { logf_("audio interfaces not found"); return -1; }
    if ((r = (*g_out)->USBInterfaceOpen(g_out))) { logf_("open playback interface 0x%x", r); (*g_out)->Release(g_out); g_out = NULL; return r; }
    if ((r = (*g_in)->USBInterfaceOpen(g_in)))   { logf_("open capture interface 0x%x", r); (*g_in)->Release(g_in); g_in = NULL; return r; }
    if ((r = (*g_out)->SetAlternateInterface(g_out, ALT))) { logf_("playback alt 0x%x", r); return r; }
    if ((r = (*g_in)->SetAlternateInterface(g_in, ALT)))   { logf_("capture alt 0x%x", r); return r; }
    g_inPipe = g_outPipe = 0;
    UInt8 n, dir, num, tt, iv; UInt16 mp;
    (*g_in)->GetNumEndpoints(g_in, &n);
    for (UInt8 k = 1; k <= n; k++) { (*g_in)->GetPipeProperties(g_in, k, &dir, &num, &tt, &mp, &iv); if (dir == kUSBIn && tt == kUSBIsoc) g_inPipe = k; }
    (*g_out)->GetNumEndpoints(g_out, &n);
    for (UInt8 k = 1; k <= n; k++) { (*g_out)->GetPipeProperties(g_out, k, &dir, &num, &tt, &mp, &iv); if (dir == kUSBOut && tt == kUSBIsoc) g_outPipe = k; }
    if (!g_inPipe || !g_outPipe) { logf_("iso pipes not found"); return -1; }
    return 0;
}

static void reset_state(void) {
    g_inInflight = g_outInflight = 0; g_oacc = 0; g_inStarted = false; g_C = 0; g_fh = g_ft = 0;
    g_outActive = false; g_outCounter = 0; g_inXferCount = 0; g_mInit = false; g_nobs = 0;
    atomic_store(&g_inWritten, 0); atomic_store(&g_outRead, 0); atomic_store(&g_locked, false);
    atomic_store(&g_lastZ, 0.0); atomic_store(&g_failed, false); atomic_store(&g_stopping, false);
    atomic_store(&g_threadReady, 0);
    st_inMissing = st_inPackets = st_inErrors = st_outErrors = st_outLate = st_outResyncs = st_fifoUnder = 0; st_outLead = 0;
    memset(g_inRing, 0, sizeof g_inRing); memset(g_outRing, 0, sizeof g_outRing);
    mach_timebase_info_data_t tb; mach_timebase_info(&tb);
    g_ticksPerSec = 1e9 * tb.denom / tb.numer;
    g_nominalB = g_ticksPerSec / QC_RATE;
    Model m = { 0, 0, g_nominalB }; model_write(&m);
}

static void stop_locked(void) {
    if (!atomic_load(&g_running)) return;
    atomic_store(&g_stopping, true);
    if (g_in)  (*g_in)->AbortPipe(g_in, g_inPipe);
    if (g_out) (*g_out)->AbortPipe(g_out, g_outPipe);
    pthread_join(g_thread, NULL);
    release_handles();
    atomic_store(&g_running, false); atomic_store(&g_locked, false);
    logf_("engine stopped");
}

static int start_once(void);

// Right after the device (re)enumerates it rejects playback transfers for a few hundred ms
// (WriteIsochPipeAsync -> kIOReturnBadArgument), so retry for a while before giving up.
int qc_engine_start(void) {
    int r = -1;
    for (int attempt = 1; attempt <= 8; attempt++) {
        r = start_once();
        if (r == 0) { if (attempt > 1) logf_("engine started on attempt %d", attempt); return 0; }
        if (!qc_device_present()) break;
        usleep(250000);
    }
    return r;
}

static int start_once(void) {
    pthread_mutex_lock(&g_lock);
    if (atomic_load(&g_running)) { pthread_mutex_unlock(&g_lock); return 0; }
    reset_state();
    if (!g_ix[0].buf) {
        for (int k = 0; k < NX_IN; k++)  g_ix[k].buf = calloc(UF_IN, IN_MAXPKT);
        for (int k = 0; k < NX_OUT; k++) g_ox[k].buf = calloc(UF_OUT, OUT_MAXPKT);
    }
    int r = open_handles();
    if (r) { release_handles(); pthread_mutex_unlock(&g_lock); return r; }
    pthread_attr_t a; pthread_attr_init(&a);
    pthread_create(&g_thread, &a, usb_thread, NULL);
    atomic_store(&g_running, true);
    // wait for the device clock to lock (capture data flowing)
    for (int i = 0; i < 300 && !atomic_load(&g_locked) && !atomic_load(&g_failed); i++) usleep(5000);
    if (!atomic_load(&g_locked)) {
        logf_("device clock did not lock (failed=%d)", atomic_load(&g_failed));
        stop_locked(); pthread_mutex_unlock(&g_lock); return -2;
    }
    logf_("engine running, clock locked");
    pthread_mutex_unlock(&g_lock);
    return 0;
}

void qc_engine_stop(void) { pthread_mutex_lock(&g_lock); stop_locked(); pthread_mutex_unlock(&g_lock); }
bool qc_engine_running(void) { return atomic_load(&g_running) && !atomic_load(&g_failed); }

void qc_get_stats(qc_stats *s) {
    s->inFrames = atomic_load(&g_inWritten); s->outFrames = atomic_load(&g_outRead);
    s->inPackets = st_inPackets; s->inErrors = st_inErrors; s->outErrors = st_outErrors;
    s->outLate = st_outLate; s->outResyncs = st_outResyncs; s->fifoUnderruns = st_fifoUnder;
    double B = qc_host_ticks_per_frame();
    s->ppm = (g_ticksPerSec / B / QC_RATE - 1.0) * 1e6;
    s->outLead = st_outLead; s->inMissing = st_inMissing;
}
