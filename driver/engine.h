// QUAD-CAPTURE user-space USB audio engine.
// Runs the isochronous capture + playback streams, tracks the device clock and
// exposes ring buffers addressed by sample time (the HAL's sample-time domain).
#pragma once
#include <stdint.h>
#include <stdbool.h>

#define QC_VID      0x0582
#define QC_PID      0x012f
#define QC_RATE     44100
#define QC_IN_CH    6
#define QC_OUT_CH   4
#define QC_RING     16384      // frames in each ring buffer (power of two)

typedef void (*qc_log_fn)(const char *msg);

void qc_set_logger(qc_log_fn fn);
bool qc_device_present(void);

// Opens the device, starts both streams and waits until the device clock is locked.
// Returns 0 on success, otherwise an IOReturn / negative error code.
int  qc_engine_start(void);
void qc_engine_stop(void);
bool qc_engine_running(void);

// Device-clock model. Returns false until locked.
// Gives the most recent sample time that is a multiple of `period` and its host time.
bool qc_get_zero_ts(uint32_t period, double *sampleTime, uint64_t *hostTime);
// Ticks of mach_absolute_time per sample according to the current model.
double qc_host_ticks_per_frame(void);

// Ring access in sample-time units. Interleaved float32.
void qc_read_input(int64_t sampleTime, uint32_t frames, float *dst);         // QC_IN_CH channels
void qc_write_output(int64_t sampleTime, uint32_t frames, const float *src); // QC_OUT_CH channels

typedef struct {
    int64_t inFrames, outFrames;
    int64_t inPackets, inErrors, outErrors;
    int64_t inMissing;      // HAL asked for input that had not arrived yet
    int64_t outLate;        // HAL wrote samples that were already sent
    int64_t outResyncs;
    int64_t fifoUnderruns;
    double  ppm;            // device clock vs host clock
    double  outLead;        // outCounter - device position at send time (frames)
} qc_stats;
void qc_get_stats(qc_stats *s);
