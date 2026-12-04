// CoreAudio AudioServerPlugIn for the Roland QUAD-CAPTURE (unofficial).
// Objects: plug-in (1), device (2), input stream (3), output stream (4).
// All USB work is done by engine.c; this file is the HAL object model.
#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/usb/IOUSBLib.h>
#include <os/log.h>
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>
#include "engine.h"

enum { kObjPlugIn = kAudioObjectPlugInObject, kObjDevice = 2, kObjStreamIn = 3, kObjStreamOut = 4 };

#define kDeviceUID      "QuadCapture:UA-55"
#define kModelUID       "QuadCapture:Model"
#define kZeroPeriod     16384
#define kInSafety       256
#define kOutSafety      512
#define kInLatency      24
#define kOutLatency     24

static os_log_t g_oslog;
static AudioServerPlugInHostRef g_host;
static pthread_mutex_t g_ioLock = PTHREAD_MUTEX_INITIALIZER;
static int g_ioCount;
static atomic_bool g_present;
static bool g_streamInActive = true, g_streamOutActive = true;
static UInt32 g_refCount = 1;
static IONotificationPortRef g_notifyPort;
static io_iterator_t g_addIter, g_remIter;

static void plog(const char *msg) { os_log(g_oslog, "%{public}s", msg); }

// ---------------- forward declarations ----------------
static HRESULT QC_QueryInterface(void *, REFIID, LPVOID *);
static ULONG QC_AddRef(void *);
static ULONG QC_Release(void *);
static OSStatus QC_Initialize(AudioServerPlugInDriverRef, AudioServerPlugInHostRef);
static OSStatus QC_CreateDevice(AudioServerPlugInDriverRef, CFDictionaryRef, const AudioServerPlugInClientInfo *, AudioObjectID *);
static OSStatus QC_DestroyDevice(AudioServerPlugInDriverRef, AudioObjectID);
static OSStatus QC_AddDeviceClient(AudioServerPlugInDriverRef, AudioObjectID, const AudioServerPlugInClientInfo *);
static OSStatus QC_RemoveDeviceClient(AudioServerPlugInDriverRef, AudioObjectID, const AudioServerPlugInClientInfo *);
static OSStatus QC_PerformDeviceConfigurationChange(AudioServerPlugInDriverRef, AudioObjectID, UInt64, void *);
static OSStatus QC_AbortDeviceConfigurationChange(AudioServerPlugInDriverRef, AudioObjectID, UInt64, void *);
static Boolean  QC_HasProperty(AudioServerPlugInDriverRef, AudioObjectID, pid_t, const AudioObjectPropertyAddress *);
static OSStatus QC_IsPropertySettable(AudioServerPlugInDriverRef, AudioObjectID, pid_t, const AudioObjectPropertyAddress *, Boolean *);
static OSStatus QC_GetPropertyDataSize(AudioServerPlugInDriverRef, AudioObjectID, pid_t, const AudioObjectPropertyAddress *, UInt32, const void *, UInt32 *);
static OSStatus QC_GetPropertyData(AudioServerPlugInDriverRef, AudioObjectID, pid_t, const AudioObjectPropertyAddress *, UInt32, const void *, UInt32, UInt32 *, void *);
static OSStatus QC_SetPropertyData(AudioServerPlugInDriverRef, AudioObjectID, pid_t, const AudioObjectPropertyAddress *, UInt32, const void *, UInt32, const void *);
static OSStatus QC_StartIO(AudioServerPlugInDriverRef, AudioObjectID, UInt32);
static OSStatus QC_StopIO(AudioServerPlugInDriverRef, AudioObjectID, UInt32);
static OSStatus QC_GetZeroTimeStamp(AudioServerPlugInDriverRef, AudioObjectID, UInt32, Float64 *, UInt64 *, UInt64 *);
static OSStatus QC_WillDoIOOperation(AudioServerPlugInDriverRef, AudioObjectID, UInt32, UInt32, Boolean *, Boolean *);
static OSStatus QC_BeginIOOperation(AudioServerPlugInDriverRef, AudioObjectID, UInt32, UInt32, UInt32, const AudioServerPlugInIOCycleInfo *);
static OSStatus QC_DoIOOperation(AudioServerPlugInDriverRef, AudioObjectID, AudioObjectID, UInt32, UInt32, UInt32, const AudioServerPlugInIOCycleInfo *, void *, void *);
static OSStatus QC_EndIOOperation(AudioServerPlugInDriverRef, AudioObjectID, UInt32, UInt32, UInt32, const AudioServerPlugInIOCycleInfo *);

static AudioServerPlugInDriverInterface g_interface = {
    NULL, QC_QueryInterface, QC_AddRef, QC_Release, QC_Initialize, QC_CreateDevice, QC_DestroyDevice,
    QC_AddDeviceClient, QC_RemoveDeviceClient, QC_PerformDeviceConfigurationChange, QC_AbortDeviceConfigurationChange,
    QC_HasProperty, QC_IsPropertySettable, QC_GetPropertyDataSize, QC_GetPropertyData, QC_SetPropertyData,
    QC_StartIO, QC_StopIO, QC_GetZeroTimeStamp, QC_WillDoIOOperation, QC_BeginIOOperation, QC_DoIOOperation, QC_EndIOOperation
};
static AudioServerPlugInDriverInterface *g_interfacePtr = &g_interface;
static AudioServerPlugInDriverRef g_driverRef = &g_interfacePtr;

// ---------------- factory / IUnknown ----------------
void *QC_Create(CFAllocatorRef alloc, CFUUIDRef type) {
    if (!CFEqual(type, kAudioServerPlugInTypeUUID)) return NULL;
    if (!g_oslog) g_oslog = os_log_create("local.quadcapture", "driver");
    return g_driverRef;
}

static HRESULT QC_QueryInterface(void *drv, REFIID uuid, LPVOID *out) {
    if (drv != g_driverRef || !out) return kAudioHardwareBadObjectError;
    CFUUIDRef req = CFUUIDCreateFromUUIDBytes(NULL, uuid);
    HRESULT r = E_NOINTERFACE;
    if (CFEqual(req, IUnknownUUID) || CFEqual(req, kAudioServerPlugInDriverInterfaceUUID)) {
        g_refCount++; *out = g_driverRef; r = S_OK;
    } else *out = NULL;
    CFRelease(req);
    return r;
}
static ULONG QC_AddRef(void *drv) { return drv == g_driverRef ? ++g_refCount : 0; }
static ULONG QC_Release(void *drv) { if (drv != g_driverRef) return 0; if (g_refCount > 0) g_refCount--; return g_refCount; }

// ---------------- device presence (hot-plug) ----------------
static void notify(AudioObjectID obj, AudioObjectPropertySelector sel) {
    if (!g_host) return;
    AudioObjectPropertyAddress a = { sel, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
    g_host->PropertiesChanged(g_host, obj, 1, &a);
}

static void presence_changed(void *ref, io_iterator_t it) {
    io_service_t s; while ((s = IOIteratorNext(it))) IOObjectRelease(s);   // drain to re-arm
    bool now = qc_device_present();
    bool was = atomic_exchange(&g_present, now);
    if (now == was) return;
    os_log(g_oslog, "QUAD-CAPTURE %{public}s", now ? "connected" : "disconnected");
    if (!now) notify(kObjDevice, kAudioDevicePropertyDeviceIsAlive);
    notify(kObjPlugIn, kAudioPlugInPropertyDeviceList);
    notify(kObjPlugIn, kAudioObjectPropertyOwnedObjects);
}

static CFMutableDictionaryRef match_dict(void) {
    CFMutableDictionaryRef m = IOServiceMatching("IOUSBHostDevice");
    int vid = QC_VID, pid = QC_PID;
    CFNumberRef v = CFNumberCreate(NULL, kCFNumberIntType, &vid), p = CFNumberCreate(NULL, kCFNumberIntType, &pid);
    CFDictionarySetValue(m, CFSTR("idVendor"), v); CFDictionarySetValue(m, CFSTR("idProduct"), p);
    CFRelease(v); CFRelease(p);
    return m;
}

static OSStatus QC_Initialize(AudioServerPlugInDriverRef drv, AudioServerPlugInHostRef host) {
    if (drv != g_driverRef) return kAudioHardwareBadObjectError;
    g_host = host;
    qc_set_logger(plog);
    atomic_store(&g_present, qc_device_present());
    os_log(g_oslog, "QUAD-CAPTURE driver loaded, device %{public}s", atomic_load(&g_present) ? "present" : "absent");
    g_notifyPort = IONotificationPortCreate(kIOMainPortDefault);
    IONotificationPortSetDispatchQueue(g_notifyPort, dispatch_queue_create("quadcapture.hotplug", NULL));
    IOServiceAddMatchingNotification(g_notifyPort, kIOFirstMatchNotification, match_dict(), presence_changed, NULL, &g_addIter);
    IOServiceAddMatchingNotification(g_notifyPort, kIOTerminatedNotification, match_dict(), presence_changed, NULL, &g_remIter);
    io_service_t s;
    while ((s = IOIteratorNext(g_addIter))) IOObjectRelease(s);
    while ((s = IOIteratorNext(g_remIter))) IOObjectRelease(s);
    return 0;
}

static OSStatus QC_CreateDevice(AudioServerPlugInDriverRef d, CFDictionaryRef desc, const AudioServerPlugInClientInfo *ci, AudioObjectID *out) { return kAudioHardwareUnsupportedOperationError; }
static OSStatus QC_DestroyDevice(AudioServerPlugInDriverRef d, AudioObjectID dev) { return kAudioHardwareUnsupportedOperationError; }
static OSStatus QC_AddDeviceClient(AudioServerPlugInDriverRef d, AudioObjectID dev, const AudioServerPlugInClientInfo *ci) { return 0; }
static OSStatus QC_RemoveDeviceClient(AudioServerPlugInDriverRef d, AudioObjectID dev, const AudioServerPlugInClientInfo *ci) { return 0; }
static OSStatus QC_PerformDeviceConfigurationChange(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt64 a, void *i) { return 0; }
static OSStatus QC_AbortDeviceConfigurationChange(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt64 a, void *i) { return 0; }

// ---------------- property helpers ----------------
static AudioStreamBasicDescription fmt(UInt32 ch) {
    AudioStreamBasicDescription f = {0};
    f.mSampleRate = QC_RATE; f.mFormatID = kAudioFormatLinearPCM;
    f.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagsNativeEndian | kAudioFormatFlagIsPacked;
    f.mBytesPerPacket = 4 * ch; f.mFramesPerPacket = 1; f.mBytesPerFrame = 4 * ch; f.mChannelsPerFrame = ch; f.mBitsPerChannel = 32;
    return f;
}

static bool is_stream(AudioObjectID o) { return o == kObjStreamIn || o == kObjStreamOut; }
static bool device_visible(void) { return atomic_load(&g_present); }

static const char *in_names[QC_IN_CH]  = { "Input 1", "Input 2", "Digital In L", "Digital In R", "Loopback L", "Loopback R" };
static const char *out_names[QC_OUT_CH] = { "Output 1", "Output 2", "Output 3", "Output 4" };

// Single implementation used for both size and data queries. When out == NULL only *outSize is set.
#define PUT(type, value) do { *outSize = sizeof(type); if (out) { if (inSize < sizeof(type)) return kAudioHardwareBadPropertySizeError; *(type *)out = (value); } return 0; } while (0)
#define PUT_IDS(arr, n) do { UInt32 _n = (n); *outSize = _n * sizeof(AudioObjectID); if (out) { UInt32 _m = inSize / sizeof(AudioObjectID); if (_m < _n) _n = _m; memcpy(out, arr, _n * sizeof(AudioObjectID)); *outSize = _n * sizeof(AudioObjectID); } return 0; } while (0)

static OSStatus prop(AudioObjectID obj, const AudioObjectPropertyAddress *a, UInt32 qSize, const void *qData,
                     UInt32 inSize, UInt32 *outSize, void *out) {
    AudioObjectPropertyScope sc = a->mScope;
    switch (obj) {
    case kObjPlugIn:
        switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: PUT(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass: PUT(AudioClassID, kAudioPlugInClassID);
        case kAudioObjectPropertyOwner: PUT(AudioObjectID, kAudioObjectUnknown);
        case kAudioObjectPropertyManufacturer: PUT(CFStringRef, CFSTR("QUAD-CAPTURE community driver"));
        case kAudioObjectPropertyOwnedObjects:
        case kAudioPlugInPropertyDeviceList: { AudioObjectID ids[1] = { kObjDevice }; PUT_IDS(ids, device_visible() ? 1 : 0); }
        case kAudioPlugInPropertyTranslateUIDToDevice: {
            AudioObjectID id = kAudioObjectUnknown;
            if (qSize == sizeof(CFStringRef) && qData && device_visible() &&
                CFStringCompare(*(CFStringRef *)qData, CFSTR(kDeviceUID), 0) == kCFCompareEqualTo) id = kObjDevice;
            PUT(AudioObjectID, id);
        }
        case kAudioPlugInPropertyResourceBundle: PUT(CFStringRef, CFSTR(""));
        case kAudioPlugInPropertyBoxList:
        case kAudioPlugInPropertyClockDeviceList: PUT_IDS((AudioObjectID *)NULL, 0);
        }
        break;

    case kObjDevice:
        switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: PUT(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass: PUT(AudioClassID, kAudioDeviceClassID);
        case kAudioObjectPropertyOwner: PUT(AudioObjectID, kObjPlugIn);
        case kAudioObjectPropertyName: PUT(CFStringRef, CFSTR("QUAD-CAPTURE"));
        case kAudioObjectPropertyManufacturer: PUT(CFStringRef, CFSTR("Roland (community driver)"));
        case kAudioObjectPropertyElementName: {
            UInt32 e = a->mElement;
            CFStringRef s = NULL;
            if (sc == kAudioObjectPropertyScopeInput && e >= 1 && e <= QC_IN_CH)
                s = CFStringCreateWithCString(NULL, in_names[e - 1], kCFStringEncodingUTF8);
            else if (sc == kAudioObjectPropertyScopeOutput && e >= 1 && e <= QC_OUT_CH)
                s = CFStringCreateWithCString(NULL, out_names[e - 1], kCFStringEncodingUTF8);
            if (!s) return kAudioHardwareUnknownPropertyError;
            if (!out) { CFRelease(s); *outSize = sizeof(CFStringRef); return 0; }
            PUT(CFStringRef, s);
        }
        case kAudioObjectPropertyOwnedObjects:
        case kAudioDevicePropertyStreams: {
            AudioObjectID ids[2]; UInt32 n = 0;
            if (sc == kAudioObjectPropertyScopeGlobal || sc == kAudioObjectPropertyScopeInput) ids[n++] = kObjStreamIn;
            if (sc == kAudioObjectPropertyScopeGlobal || sc == kAudioObjectPropertyScopeOutput) ids[n++] = kObjStreamOut;
            PUT_IDS(ids, n);
        }
        case kAudioObjectPropertyControlList: PUT_IDS((AudioObjectID *)NULL, 0);
        case kAudioDevicePropertyDeviceUID: PUT(CFStringRef, CFSTR(kDeviceUID));
        case kAudioDevicePropertyModelUID: PUT(CFStringRef, CFSTR(kModelUID));
        case kAudioDevicePropertyTransportType: PUT(UInt32, kAudioDeviceTransportTypeUSB);
        case kAudioDevicePropertyRelatedDevices: { AudioObjectID ids[1] = { kObjDevice }; PUT_IDS(ids, 1); }
        case kAudioDevicePropertyClockDomain: PUT(UInt32, 0);
        case kAudioDevicePropertyDeviceIsAlive: PUT(UInt32, device_visible() ? 1 : 0);
        case kAudioDevicePropertyDeviceIsRunning: { pthread_mutex_lock(&g_ioLock); UInt32 r = g_ioCount > 0; pthread_mutex_unlock(&g_ioLock); PUT(UInt32, r); }
        case kAudioDevicePropertyDeviceCanBeDefaultDevice: PUT(UInt32, 1);
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice: PUT(UInt32, 1);
        case kAudioDevicePropertyLatency: PUT(UInt32, sc == kAudioObjectPropertyScopeInput ? kInLatency : kOutLatency);
        case kAudioDevicePropertySafetyOffset: PUT(UInt32, sc == kAudioObjectPropertyScopeInput ? kInSafety : kOutSafety);
        case kAudioDevicePropertyNominalSampleRate: PUT(Float64, QC_RATE);
        case kAudioDevicePropertyAvailableNominalSampleRates: { AudioValueRange r = { QC_RATE, QC_RATE }; PUT(AudioValueRange, r); }
        case kAudioDevicePropertyIsHidden: PUT(UInt32, 0);
        case kAudioDevicePropertyPreferredChannelsForStereo: {
            *outSize = 2 * sizeof(UInt32);
            if (out) { if (inSize < 2 * sizeof(UInt32)) return kAudioHardwareBadPropertySizeError; ((UInt32 *)out)[0] = 1; ((UInt32 *)out)[1] = 2; }
            return 0;
        }
        case kAudioDevicePropertyZeroTimeStampPeriod: PUT(UInt32, kZeroPeriod);
        }
        break;

    case kObjStreamIn:
    case kObjStreamOut: {
        bool isIn = obj == kObjStreamIn; UInt32 ch = isIn ? QC_IN_CH : QC_OUT_CH;
        switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: PUT(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass: PUT(AudioClassID, kAudioStreamClassID);
        case kAudioObjectPropertyOwner: PUT(AudioObjectID, kObjDevice);
        case kAudioObjectPropertyOwnedObjects: PUT_IDS((AudioObjectID *)NULL, 0);
        case kAudioObjectPropertyName: PUT(CFStringRef, isIn ? CFSTR("QUAD-CAPTURE In") : CFSTR("QUAD-CAPTURE Out"));
        case kAudioStreamPropertyIsActive: PUT(UInt32, isIn ? g_streamInActive : g_streamOutActive);
        case kAudioStreamPropertyDirection: PUT(UInt32, isIn ? 1 : 0);
        case kAudioStreamPropertyTerminalType: PUT(UInt32, isIn ? kAudioStreamTerminalTypeMicrophone : kAudioStreamTerminalTypeHeadphones);
        case kAudioStreamPropertyStartingChannel: PUT(UInt32, 1);
        case kAudioStreamPropertyLatency: PUT(UInt32, 0);
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat: PUT(AudioStreamBasicDescription, fmt(ch));
        case kAudioStreamPropertyAvailableVirtualFormats:
        case kAudioStreamPropertyAvailablePhysicalFormats: {
            AudioStreamRangedDescription r = { fmt(ch), { QC_RATE, QC_RATE } };
            PUT(AudioStreamRangedDescription, r);
        }
        }
        break;
    }
    default:
        return kAudioHardwareBadObjectError;
    }
    return kAudioHardwareUnknownPropertyError;
}

static Boolean QC_HasProperty(AudioServerPlugInDriverRef d, AudioObjectID obj, pid_t pid, const AudioObjectPropertyAddress *a) {
    UInt32 size = 0;
    return prop(obj, a, 0, NULL, 0, &size, NULL) == 0;
}

static OSStatus QC_IsPropertySettable(AudioServerPlugInDriverRef d, AudioObjectID obj, pid_t pid, const AudioObjectPropertyAddress *a, Boolean *out) {
    UInt32 size = 0;
    OSStatus r = prop(obj, a, 0, NULL, 0, &size, NULL);
    if (r) return r;
    *out = (obj == kObjDevice && a->mSelector == kAudioDevicePropertyNominalSampleRate) ||
           (is_stream(obj) && (a->mSelector == kAudioStreamPropertyIsActive || a->mSelector == kAudioStreamPropertyVirtualFormat ||
                               a->mSelector == kAudioStreamPropertyPhysicalFormat));
    return 0;
}

static OSStatus QC_GetPropertyDataSize(AudioServerPlugInDriverRef d, AudioObjectID obj, pid_t pid, const AudioObjectPropertyAddress *a,
                                       UInt32 qs, const void *qd, UInt32 *outSize) {
    return prop(obj, a, qs, qd, 0, outSize, NULL);
}

static OSStatus QC_GetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID obj, pid_t pid, const AudioObjectPropertyAddress *a,
                                   UInt32 qs, const void *qd, UInt32 inSize, UInt32 *outSize, void *out) {
    if (!out) return kAudioHardwareIllegalOperationError;
    return prop(obj, a, qs, qd, inSize, outSize, out);
}

static OSStatus QC_SetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID obj, pid_t pid, const AudioObjectPropertyAddress *a,
                                   UInt32 qs, const void *qd, UInt32 size, const void *data) {
    if (obj == kObjDevice && a->mSelector == kAudioDevicePropertyNominalSampleRate) {
        if (size < sizeof(Float64)) return kAudioHardwareBadPropertySizeError;
        return *(const Float64 *)data == QC_RATE ? 0 : kAudioDeviceUnsupportedFormatError;
    }
    if (is_stream(obj)) {
        switch (a->mSelector) {
        case kAudioStreamPropertyIsActive:
            if (size < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            if (obj == kObjStreamIn) g_streamInActive = *(const UInt32 *)data != 0; else g_streamOutActive = *(const UInt32 *)data != 0;
            return 0;
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat: {
            if (size < sizeof(AudioStreamBasicDescription)) return kAudioHardwareBadPropertySizeError;
            const AudioStreamBasicDescription *f = data;
            AudioStreamBasicDescription want = fmt(obj == kObjStreamIn ? QC_IN_CH : QC_OUT_CH);
            return (f->mSampleRate == want.mSampleRate && f->mChannelsPerFrame == want.mChannelsPerFrame &&
                    f->mFormatID == want.mFormatID && f->mBitsPerChannel == want.mBitsPerChannel) ? 0 : kAudioDeviceUnsupportedFormatError;
        }
        }
    }
    return kAudioHardwareUnknownPropertyError;
}

// ---------------- IO ----------------
static OSStatus QC_StartIO(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt32 client) {
    if (dev != kObjDevice) return kAudioHardwareBadObjectError;
    OSStatus r = 0;
    pthread_mutex_lock(&g_ioLock);
    if (g_ioCount == 0) {
        int e = qc_engine_start();
        if (e) { os_log_error(g_oslog, "engine start failed: %d", e); r = kAudioHardwareNotRunningError; }
    }
    if (!r) g_ioCount++;
    pthread_mutex_unlock(&g_ioLock);
    return r;
}

static OSStatus QC_StopIO(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt32 client) {
    if (dev != kObjDevice) return kAudioHardwareBadObjectError;
    pthread_mutex_lock(&g_ioLock);
    if (g_ioCount > 0 && --g_ioCount == 0) qc_engine_stop();
    pthread_mutex_unlock(&g_ioLock);
    return 0;
}

static OSStatus QC_GetZeroTimeStamp(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt32 client,
                                    Float64 *sampleTime, UInt64 *hostTime, UInt64 *seed) {
    double st; uint64_t ht;
    if (!qc_get_zero_ts(kZeroPeriod, &st, &ht)) return kAudioHardwareNotRunningError;
    *sampleTime = st; *hostTime = ht; *seed = 1;
    return 0;
}

static OSStatus QC_WillDoIOOperation(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt32 client, UInt32 op, Boolean *will, Boolean *inPlace) {
    *will = op == kAudioServerPlugInIOOperationReadInput || op == kAudioServerPlugInIOOperationWriteMix;
    *inPlace = true;
    return 0;
}

static OSStatus QC_BeginIOOperation(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt32 client, UInt32 op, UInt32 frames, const AudioServerPlugInIOCycleInfo *ci) { return 0; }
static OSStatus QC_EndIOOperation(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt32 client, UInt32 op, UInt32 frames, const AudioServerPlugInIOCycleInfo *ci) { return 0; }

static OSStatus QC_DoIOOperation(AudioServerPlugInDriverRef d, AudioObjectID dev, AudioObjectID stream, UInt32 client, UInt32 op,
                                 UInt32 frames, const AudioServerPlugInIOCycleInfo *ci, void *mainBuf, void *secBuf) {
    if (op == kAudioServerPlugInIOOperationReadInput && stream == kObjStreamIn)
        qc_read_input((int64_t)ci->mInputTime.mSampleTime, frames, mainBuf);
    else if (op == kAudioServerPlugInIOOperationWriteMix && stream == kObjStreamOut)
        qc_write_output((int64_t)ci->mOutputTime.mSampleTime, frames, mainBuf);
    return 0;
}
