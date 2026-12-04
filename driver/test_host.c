// Loads the built plug-in like coreaudiod would and exercises it.
#include <CoreAudio/AudioServerPlugIn.h>
#include <dlfcn.h>
#include <stdio.h>
#include <math.h>
#include <mach/mach_time.h>
static OSStatus pc(AudioServerPlugInHostRef h, AudioObjectID o, UInt32 n, const AudioObjectPropertyAddress *a) {
    printf("  host: PropertiesChanged obj %u sel '%.4s'\n", o, (char*)&(UInt32){__builtin_bswap32(a[0].mSelector)}); return 0; }
static AudioServerPlugInHostInterface host = { .PropertiesChanged = pc };
static void s(AudioServerPlugInDriverRef d, AudioObjectID o, AudioObjectPropertySelector sel, AudioObjectPropertyScope sc) {
    AudioObjectPropertyAddress a = { sel, sc, 0 }; UInt8 buf[512]; UInt32 sz = 0;
    Boolean has = (*d)->HasProperty(d, o, 0, &a);
    OSStatus r = (*d)->GetPropertyData(d, o, 0, &a, 0, NULL, sizeof buf, &sz, buf);
    printf("obj %u '%.4s' has=%d r=%d size=%u", o, (char*)&(UInt32){__builtin_bswap32(sel)}, has, (int)r, sz);
    if (!r && sz == sizeof(CFStringRef) && (sel == 'lnam' || sel == 'lmak' || sel == 'uid ' || sel == 'muid')) { char c[128]; CFStringGetCString(*(CFStringRef*)buf, c, 128, 0); printf(" \"%s\"", c); }
    else if (!r && sz == 4) printf(" = %u", *(UInt32*)buf);
    else if (!r && sz == 8 && sel == 'nsrt') printf(" = %.0f", *(Float64*)buf);
    printf("\n");
}
int main(void) {
    void *h = dlopen("build/QuadCapture.driver/Contents/MacOS/QuadCapture", RTLD_NOW);
    if (!h) { printf("dlopen: %s\n", dlerror()); return 1; }
    void *(*create)(CFAllocatorRef, CFUUIDRef) = dlsym(h, "QC_Create");
    AudioServerPlugInDriverRef d = create(NULL, kAudioServerPlugInTypeUUID);
    printf("Initialize: %d\n", (int)(*d)->Initialize(d, &host));
    s(d, 1, kAudioPlugInPropertyDeviceList, kAudioObjectPropertyScopeGlobal);
    s(d, 2, kAudioObjectPropertyName, kAudioObjectPropertyScopeGlobal);
    s(d, 2, kAudioDevicePropertyDeviceUID, kAudioObjectPropertyScopeGlobal);
    s(d, 2, kAudioDevicePropertyStreams, kAudioObjectPropertyScopeInput);
    s(d, 2, kAudioDevicePropertyStreams, kAudioObjectPropertyScopeGlobal);
    s(d, 2, kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal);
    s(d, 2, kAudioDevicePropertySafetyOffset, kAudioObjectPropertyScopeOutput);
    s(d, 3, kAudioStreamPropertyDirection, kAudioObjectPropertyScopeGlobal);
    s(d, 3, kAudioStreamPropertyVirtualFormat, kAudioObjectPropertyScopeGlobal);
    s(d, 2, 'zzzz', kAudioObjectPropertyScopeGlobal);
    printf("StartIO: %d\n", (int)(*d)->StartIO(d, 2, 1));
    Float64 st; UInt64 ht, seed;
    float in[512 * 6], out[512 * 4] = {0};
    for (int k = 0; k < 20; k++) {
        OSStatus r = (*d)->GetZeroTimeStamp(d, 2, 1, &st, &ht, &seed);
        AudioServerPlugInIOCycleInfo ci = {0}; ci.mInputTime.mSampleTime = st; ci.mOutputTime.mSampleTime = st + 1024;
        (*d)->DoIOOperation(d, 2, 3, 1, kAudioServerPlugInIOOperationReadInput, 512, &ci, in, NULL);
        (*d)->DoIOOperation(d, 2, 4, 1, kAudioServerPlugInIOOperationWriteMix, 512, &ci, out, NULL);
        if (k % 5 == 0) printf("zts r=%d sample=%.0f host=%llu now=%llu\n", (int)r, st, ht, mach_absolute_time());
        mach_wait_until(mach_absolute_time() + 24000000ULL / 10);
    }
    printf("StopIO: %d\n", (int)(*d)->StopIO(d, 2, 1));
    return 0;
}
