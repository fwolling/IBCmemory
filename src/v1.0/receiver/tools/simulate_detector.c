/* Host simulation: synthetic wristband signals through main/detector.c.
 * Measures how long a touch takes until the correct colour is shown, how
 * long the colour stays after release, and whether a wrong colour appears.
 *
 * Channel model: ideal on-off keying. Every wristband sends exactly like
 * transmitter/main/main.c (packet + random pause of IBC_PAUSE_MIN_MS ..
 * IBC_PAUSE_MAX_MS in 1 ms steps) with a random phase. The receiver sees the
 * logical OR of all touching bands; each burst can be stretched at its end
 * by `stretch_ms` (the real front-end adds about 1..3 ms).
 *
 * Build and run from receiver/:
 *   cc -O2 -I main -I ../common -o tools/simulate tools/simulate_detector.c main/detector.c
 *   tools/simulate [trials=2000] [stretch_ms=0] [seed=1] [--csv]
 * --csv prints one line per trial: scenario,latency_ms,release_ms,wrong_ms
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "detector.h"

#define HOLD_SAMPLES (IBC_DISPLAY_HOLD_MS * 1000U / IBC_SAMPLE_US)
#define WARMUP_US    1000000LL /* silence before the touch */
#define TOUCH_US     3000000LL /* touch duration */
#define AFTER_US     1500000LL /* observation after the release */

static uint64_t rng_state;
static uint32_t rng(void) /* xorshift64*, reproducible on every host */
{
    rng_state ^= rng_state >> 12;
    rng_state ^= rng_state << 25;
    rng_state ^= rng_state >> 27;
    return (uint32_t)((rng_state * 2685821657736338717ULL) >> 32);
}

typedef struct {
    int id;
    int64_t start_us; /* start of the current packet */
    int64_t next_us;  /* start of the next packet */
} band_t;

static void band_init(band_t *b, int id)
{
    b->id = id;
    /* Random phase: the band has been sending for a while already. */
    b->start_us = -(int64_t)(rng() % (IBC_MAX_PERIOD_MS * 1000U));
    b->next_us = b->start_us + (int64_t)(IBC_FRAME_MS + IBC_PAUSE_MIN_MS +
                 rng() % (IBC_PAUSE_MAX_MS - IBC_PAUSE_MIN_MS + 1U)) * 1000;
}

static bool band_on(band_t *b, int64_t t_us, int64_t stretch_us)
{
    while (t_us >= b->next_us) {
        b->start_us = b->next_us;
        b->next_us = b->start_us + (int64_t)(IBC_FRAME_MS + IBC_PAUSE_MIN_MS +
                     rng() % (IBC_PAUSE_MAX_MS - IBC_PAUSE_MIN_MS + 1U)) * 1000;
    }
    const int64_t rel = t_us - b->start_us;
    for (unsigned k = 0; k < IBC_N_BURSTS; ++k)
        if (rel >= (int64_t)IBC_BURST_START_MS[b->id][k] * 1000 &&
            rel < (int64_t)IBC_BURST_END_MS[b->id][k] * 1000 + stretch_us)
            return true;
    return false;
}

typedef struct { double latency_ms, release_ms, wrong_ms; bool detected; } result_t;

static result_t run_trial(uint8_t expected, int64_t stretch_us)
{
    static detector_t d;
    detector_reset(&d);
    band_t bands[2];
    int n_bands = 0;
    if (expected & DET_BLUE) band_init(&bands[n_bands++], IBC_ID_BLUE);
    if (expected & DET_RED) band_init(&bands[n_bands++], IBC_ID_RED);
    /* Random touch start relative to the sample grid. */
    const int64_t touch_on = WARMUP_US + rng() % IBC_SAMPLE_US;
    const int64_t touch_off = touch_on + TOUCH_US;
    result_t r = {-1.0, -1.0, 0.0, false};
    for (int64_t t = 0; t < touch_off + AFTER_US; t += IBC_SAMPLE_US) {
        bool signal = false;
        for (int i = 0; i < n_bands; ++i) {
            const bool on = band_on(&bands[i], t, stretch_us); /* keeps every band running */
            signal |= on && t >= touch_on && t < touch_off;
        }
        const uint8_t m = detector_feed(&d, signal, HOLD_SAMPLES);
        if (t >= touch_on && !r.detected && m == expected) {
            r.detected = true;
            r.latency_ms = (double)(t - touch_on) / 1000.0;
        }
        /* Wrong colour: anything that is neither off nor the expected colour.
         * For two bands a single colour before purple is expected and not
         * counted (the two packets are first confirmed one by one). */
        const bool partial = expected == (DET_BLUE | DET_RED) && m != 0 && (m & expected) == m;
        if (m != 0 && m != expected && !partial) r.wrong_ms += IBC_SAMPLE_US / 1000.0;
        if (t >= touch_off && r.release_ms < 0.0 && m == 0)
            r.release_ms = (double)(t - touch_off) / 1000.0;
    }
    return r;
}

static int cmp_double(const void *a, const void *b)
{
    const double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static double pct(const double *v, int n, double p)
{
    return n ? v[(int)(p / 100.0 * (n - 1) + 0.5)] : -1.0;
}

int main(int argc, char **argv)
{
    bool csv = false;
    int pos[3] = {2000, 0, 1}, n_pos = 0;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--csv")) csv = true;
        else if (n_pos < 3) pos[n_pos++] = atoi(argv[i]);
    }
    const int trials = pos[0] > 0 ? pos[0] : 1;
    const int64_t stretch_us = (int64_t)pos[1] * 1000;
    rng_state = 0x9E3779B97F4A7C15ULL ^ (uint64_t)(uint32_t)pos[2];
    double *lat = malloc(sizeof(double) * (size_t)trials);
    double *rel = malloc(sizeof(double) * (size_t)trials);
    if (!lat || !rel) return 1;

    static const struct { const char *name; uint8_t mask; } scenarios[] = {
        {"RED", DET_RED}, {"BLUE", DET_BLUE}, {"PURPLE", DET_BLUE | DET_RED},
    };
    if (!csv) {
        printf("%d trials per scenario, sampling %u Hz, burst stretch %d ms, hold %u ms, quiet release %u ms\n",
               trials, IBC_SAMPLE_HZ, pos[1], IBC_DISPLAY_HOLD_MS, IBC_QUIET_RELEASE_MS);
        printf("%-7s %9s | %27s | %27s | %s\n", "", "detected",
               "latency ms p50/p90/p99/max", "release ms p50/p90/p99/max", "wrong colour");
    }
    for (unsigned s = 0; s < sizeof(scenarios) / sizeof(scenarios[0]); ++s) {
        int n_lat = 0, n_rel = 0;
        double wrong = 0.0;
        for (int i = 0; i < trials; ++i) {
            const result_t r = run_trial(scenarios[s].mask, stretch_us);
            if (csv) printf("%s,%.1f,%.1f,%.1f\n", scenarios[s].name, r.latency_ms, r.release_ms, r.wrong_ms);
            if (r.detected) lat[n_lat++] = r.latency_ms;
            if (r.release_ms >= 0.0) rel[n_rel++] = r.release_ms;
            wrong += r.wrong_ms;
        }
        if (csv) continue;
        qsort(lat, (size_t)n_lat, sizeof(double), cmp_double);
        qsort(rel, (size_t)n_rel, sizeof(double), cmp_double);
        printf("%-7s %8.1f%% | %6.0f %6.0f %6.0f %6.0f | %6.0f %6.0f %6.0f %6.0f | %.1f ms in %d s\n",
               scenarios[s].name, 100.0 * n_lat / trials,
               pct(lat, n_lat, 50), pct(lat, n_lat, 90), pct(lat, n_lat, 99), pct(lat, n_lat, 100),
               pct(rel, n_rel, 50), pct(rel, n_rel, 90), pct(rel, n_rel, 99), pct(rel, n_rel, 100),
               wrong, (int)(trials * (TOUCH_US + AFTER_US) / 1000000));
    }
    free(lat);
    free(rel);
    return 0;
}
