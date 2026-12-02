/*
 * Checks that soxr can be used from several threads at once (scripts/build-deps.sh runs it on the soxr it built):
 * 8 threads start resamplers at the same moment, at different ratios, so soxr's shared FFT table cache grows while
 * others read it, and every output must equal the same resampling done alone. With SOXR_USE_SIMD=0 (which the build
 * sets) soxr takes its plain-C engines, the ones that use that cache. Unpatched soxr 0.1.3 without OpenMP crashes or
 * gives wrong output in most runs; each run is a process of its own, as the cache lasts for the process.
 *
 *   check_soxr reference ref.bin          the outputs, one resampling at a time, into ref.bin
 *   check_soxr ref.bin                    the outputs, all at once, compared: exit 0 when equal
 * (A file, not stdout: Windows writes stdout in text mode, which changes the bytes.)
 */
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <soxr.h>

#define N 32768
#define JOBS 8
static const double rates[JOBS][2] = { {44100, 48000}, {48000, 44100}, {44100, 96000}, {96000, 44100},
                                       {192000, 48000}, {22050, 48000}, {48000, 8000}, {88200, 48000} };
static float in[N];
static float ref[JOBS][4 * N], out[JOBS][4 * N];
static size_t ref_n[JOBS], out_n[JOBS];

// A start line for all threads (macOS has no pthread_barrier_t)
static pthread_mutex_t gate_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t gate_cond = PTHREAD_COND_INITIALIZER;
static int waiting, open_gate;

// ffaudio's resampling: precision 28 (soxr's 64-bit engine), mono float
static size_t resample(const int k, float *dst) {
    soxr_error_t err;
    soxr_quality_spec_t q = soxr_quality_spec(SOXR_VHQ, 0);
    q.precision = 28;
    const soxr_io_spec_t io = soxr_io_spec(SOXR_FLOAT32_I, SOXR_FLOAT32_I);
    soxr_t s = soxr_create(rates[k][0], rates[k][1], 1, &err, &io, &q, NULL);
    if (!s) return 0;
    size_t used = 0, made = 0, more = 0;
    soxr_process(s, in, N, &used, dst, 4 * N, &made);
    soxr_process(s, NULL, 0, NULL, dst + made, 4 * N - made, &more);   // the tail
    soxr_delete(s);
    return made + more;
}

static void *job(void *arg) {
    const int k = (int)(size_t)arg;
    pthread_mutex_lock(&gate_lock);
    if (++waiting == JOBS) {
        open_gate = 1;
        pthread_cond_broadcast(&gate_cond);
    }
    while (!open_gate) pthread_cond_wait(&gate_cond, &gate_lock);
    pthread_mutex_unlock(&gate_lock);
    out_n[k] = resample(k, out[k]);
    return NULL;
}

int main(int argc, char **argv) {
    if (argc < 2) return 2;
    for (int i = 0; i < N; i++) in[i] = (float)(0.5 * sin(i * 0.01) + 0.25 * sin(i * 0.37));
    if (!strcmp(argv[1], "reference")) {
        FILE *o = argc > 2 ? fopen(argv[2], "wb") : NULL;
        if (!o) return 2;
        for (int k = 0; k < JOBS; k++) {
            ref_n[k] = resample(k, ref[k]);
            fwrite(&ref_n[k], sizeof(size_t), 1, o);
            fwrite(ref[k], sizeof(float), ref_n[k], o);
        }
        return fclose(o) == 0 ? 0 : 2;
    }
    FILE *f = fopen(argv[1], "rb");
    if (!f) return 2;
    for (int k = 0; k < JOBS; k++)
        if (fread(&ref_n[k], sizeof(size_t), 1, f) != 1 || ref_n[k] > 4 * N ||
            fread(ref[k], sizeof(float), ref_n[k], f) != ref_n[k]) return 2;
    fclose(f);
    pthread_t t[JOBS];
    for (int k = 0; k < JOBS; k++) pthread_create(&t[k], NULL, job, (void *)(size_t)k);
    int wrong = 0;
    for (int k = 0; k < JOBS; k++) {
        pthread_join(t[k], NULL);
        if (out_n[k] != ref_n[k] || memcmp(out[k], ref[k], ref_n[k] * sizeof(float))) wrong++;
    }
    if (wrong) fprintf(stderr, "check_soxr: %d of %d resamplings differ from their reference\n", wrong, JOBS);
    return wrong ? 1 : 0;
}
