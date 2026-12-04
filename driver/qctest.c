// Plays a 440 Hz tone on QUAD-CAPTURE through CoreAudio and records its inputs at the same time.
#include <AudioToolbox/AudioToolbox.h>
#include <stdio.h>
#include <math.h>
#include <unistd.h>
#define UID CFSTR("QuadCapture:UA-55")
static double ph; static double peak[6]; static long recFrames; static FILE *wav;
static void outcb(void *u, AudioQueueRef q, AudioQueueBufferRef b) {
    float *p = b->mAudioData; int n = b->mAudioDataBytesCapacity / 8;
    for (int i = 0; i < n; i++) { float v = 0.1f * sinf(ph); ph += 2 * M_PI * 440 / 44100.0; p[2*i] = p[2*i+1] = v; }
    b->mAudioDataByteSize = n * 8; AudioQueueEnqueueBuffer(q, b, 0, NULL);
}
static void incb(void *u, AudioQueueRef q, AudioQueueBufferRef b, const AudioTimeStamp *t, UInt32 np, const AudioStreamPacketDescription *d) {
    float *p = b->mAudioData; int n = b->mAudioDataByteSize / 24;
    for (int i = 0; i < n; i++) for (int c = 0; c < 6; c++) { double v = fabs(p[i*6+c]); if (v > peak[c]) peak[c] = v; }
    fwrite(p, 24, n, wav); recFrames += n;
    AudioQueueEnqueueBuffer(q, b, 0, NULL);
}
int main(int argc, char **argv) {
    double secs = argc > 1 ? atof(argv[1]) : 5; int tone = argc > 2 ? atoi(argv[2]) : 1;
    wav = fopen(argc > 3 ? argv[3] : "qctest.raw", "wb");
    AudioStreamBasicDescription fo = { 44100, kAudioFormatLinearPCM, kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked, 8, 1, 8, 2, 32, 0 };
    AudioStreamBasicDescription fi = { 44100, kAudioFormatLinearPCM, kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked, 24, 1, 24, 6, 32, 0 };
    AudioQueueRef qo = NULL, qi; OSStatus r;
    if (tone) {
        r = AudioQueueNewOutput(&fo, outcb, NULL, NULL, NULL, 0, &qo); printf("NewOutput %d\n", (int)r);
        CFStringRef uid = UID; r = AudioQueueSetProperty(qo, kAudioQueueProperty_CurrentDevice, &uid, sizeof uid); printf("set out device %d\n", (int)r);
        for (int k = 0; k < 3; k++) { AudioQueueBufferRef b; AudioQueueAllocateBuffer(qo, 4096 * 8, &b); outcb(NULL, qo, b); }
    }
    r = AudioQueueNewInput(&fi, incb, NULL, NULL, NULL, 0, &qi); printf("NewInput %d\n", (int)r);
    CFStringRef uid = UID; r = AudioQueueSetProperty(qi, kAudioQueueProperty_CurrentDevice, &uid, sizeof uid); printf("set in device %d\n", (int)r);
    for (int k = 0; k < 4; k++) { AudioQueueBufferRef b; AudioQueueAllocateBuffer(qi, 2048 * 24, &b); AudioQueueEnqueueBuffer(qi, b, 0, NULL); }
    if (qo) { r = AudioQueueStart(qo, NULL); printf("start out %d\n", (int)r); }
    r = AudioQueueStart(qi, NULL); printf("start in %d\n", (int)r);
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, secs, false);
    AudioQueueStop(qi, true); if (qo) AudioQueueStop(qo, true); fclose(wav);
    printf("recorded %ld frames (%.2f s)\n", recFrames, recFrames / 44100.0);
    for (int c = 0; c < 6; c++) printf("in%d peak %.1f dBFS\n", c + 1, 20 * log10(peak[c] + 1e-12));
}
