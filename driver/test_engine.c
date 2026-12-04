// Emulates the HAL IO cycle against the engine, without CoreAudio.
// Plays a sine on all outputs, records all inputs, then checks the loopback
// channels (5/6) for discontinuities.  usage: ./test_engine [seconds] [buf] [out.wav]
#include "engine.h"
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <mach/mach_time.h>

#define PERIOD 16384
#define IN_SAFETY 256
#define OUT_SAFETY 512

int main(int argc, char **argv) {
    double secs = argc > 1 ? atof(argv[1]) : 10;
    int buf = argc > 2 ? atoi(argv[2]) : 512;
    const char *path = argc > 3 ? argv[3] : "engine_test.wav";
    extern void qc_debug_enable(void); extern void qc_debug_dump(const char*);
    if (getenv("QC_DEBUG")) qc_debug_enable();
    int r = qc_engine_start();
    if (r) { printf("start failed %d\n", r); return 1; }
    long total = (long)(secs * QC_RATE);
    float *rec = calloc((size_t)total * QC_IN_CH, sizeof(float));
    float *in = malloc(sizeof(float) * buf * QC_IN_CH), *out = malloc(sizeof(float) * buf * QC_OUT_CH);
    double zs; uint64_t zh; qc_get_zero_ts(PERIOD, &zs, &zh);
    double B = qc_host_ticks_per_frame();
    int64_t T = (int64_t)(zs + ((double)mach_absolute_time() - zh) / B);
    T = (T / buf + 1) * buf;
    int64_t firstIn = T - buf - IN_SAFETY;
    long recPos = 0; double ph = 0; long cycles = 0, lateWake = 0;
    while (recPos < total) {
        // host time for sample T according to the latest zero timestamp
        qc_get_zero_ts(PERIOD, &zs, &zh); B = qc_host_ticks_per_frame();
        uint64_t wake = (uint64_t)(zh + (T - zs) * B);
        uint64_t now = mach_absolute_time();
        if (now > wake + 1000 * 24) lateWake++;
        if (wake > now) mach_wait_until(wake);
        qc_read_input(T - buf - IN_SAFETY, buf, in);
        int64_t s0 = T - buf - IN_SAFETY - firstIn;
        for (int i = 0; i < buf && s0 + i < total; i++) if (s0 + i >= 0)
            for (int c = 0; c < QC_IN_CH; c++) rec[(s0 + i) * QC_IN_CH + c] = in[i * QC_IN_CH + c];
        recPos = s0 + buf;
        for (int i = 0; i < buf; i++) {
            float v = 0.1f * sinf(ph); ph += 2 * M_PI * 440.0 / QC_RATE; if (ph > 2 * M_PI) ph -= 2 * M_PI;
            for (int c = 0; c < QC_OUT_CH; c++) out[i * QC_OUT_CH + c] = v;
        }
        qc_write_output(T + OUT_SAFETY, buf, out);
        T += buf; cycles++;
        if (cycles % (QC_RATE / buf) == 0) {
            qc_stats st; qc_get_stats(&st);
            printf("t=%4.1fs ppm=%+7.2f lead=%+5.1f inMissing=%lld outLate=%lld resync=%lld fifoUnder=%lld inErr=%lld outErr=%lld lateWake=%ld\n",
                   (double)cycles * buf / QC_RATE, st.ppm, st.outLead, st.inMissing, st.outLate, st.outResyncs, st.fifoUnderruns, st.inErrors, st.outErrors, lateWake);
        }
    }
    qc_engine_stop();
    if (getenv("QC_DEBUG")) qc_debug_dump(getenv("QC_DEBUG"));
    // analyse loopback ch5 (index 4): skip first 0.5 s (output pipeline latency)
    long glitches = 0, first = QC_RATE / 2; double w = 2 * cos(2 * M_PI * 440.0 / QC_RATE); double peak = 0;
    for (long n = first + 2; n < total; n++) {
        double x0 = rec[(n - 2) * QC_IN_CH + 4], x1 = rec[(n - 1) * QC_IN_CH + 4], x2 = rec[n * QC_IN_CH + 4];
        if (fabs(x2) > peak) peak = fabs(x2);
        if (fabs(x2 - (w * x1 - x0)) > 0.002) { if (glitches < 10) printf("glitch at %.4f s\n", (double)n / QC_RATE); glitches++; }
    }
    printf("loopback peak %.1f dBFS, discontinuities %ld\n", 20 * log10(peak + 1e-12), glitches);
    double pk1 = 0; for (long n = first; n < total; n++) if (fabs(rec[n * QC_IN_CH]) > pk1) pk1 = fabs(rec[n * QC_IN_CH]);
    printf("input 1 peak %.1f dBFS\n", 20 * log10(pk1 + 1e-12));
    FILE *f = fopen(path, "wb");
    uint32_t data = (uint32_t)(total * QC_IN_CH * 4), v; uint16_t s;
    fwrite("RIFF", 1, 4, f); v = 36 + data; fwrite(&v, 4, 1, f); fwrite("WAVEfmt ", 1, 8, f);
    v = 16; fwrite(&v, 4, 1, f); s = 3; fwrite(&s, 2, 1, f); s = QC_IN_CH; fwrite(&s, 2, 1, f);
    v = QC_RATE; fwrite(&v, 4, 1, f); v = QC_RATE * QC_IN_CH * 4; fwrite(&v, 4, 1, f); s = QC_IN_CH * 4; fwrite(&s, 2, 1, f);
    s = 32; fwrite(&s, 2, 1, f); fwrite("data", 1, 4, f); fwrite(&data, 4, 1, f);
    fwrite(rec, 4, (size_t)total * QC_IN_CH, f); fclose(f);
    return 0;
}
