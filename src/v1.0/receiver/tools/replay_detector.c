/* Host replay: feed a plot_live.py recording through main/detector.c,
 * bit-exact as on the receiver. Build and run from receiver/:
 *   cc -O2 -I main -I ../common -o tools/replay tools/replay_detector.c main/detector.c
 *   tools/replay rec/all25_red.bin [channel]
 * Prints every change of the detector output and a per-channel summary.
 * Reads the packet formats
 *   A5 5D: edges only (game firmware, stream on request; see main/main.c),
 *   v3 A5 5C: N inputs, ceil(N/8) bytes per sample (current firmware),
 *   v2 A5 5B: 5 inputs, 1 byte per sample (ch0..4 = GPIO5, 4, 42, 2, 1),
 *   v1 A5 5A: 2 inputs, 4-bit samples (ch0 = GPIO42, ch1 = GPIO5).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "detector.h"

#define NCH 32
#define HOLD_SAMPLES (IBC_DISPLAY_HOLD_MS * 1000U / IBC_SAMPLE_US)

int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "usage: %s file.bin [channel]\n", argv[0]); return 1; }
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror(argv[1]); return 1; }
    fseek(f, 0, SEEK_END);
    const long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char *b = malloc(len > 0 ? (size_t)len : 1U);
    if (!b || fread(b, 1, (size_t)len, f) != (size_t)len) {
        fprintf(stderr, "%s: read error\n", argv[1]);
        fclose(f);
        free(b);
        return 1;
    }
    fclose(f);
    const int only = argc > 2 ? atoi(argv[2]) : -1;
    static detector_t det[NCH];
    uint8_t out[NCH] = {0};
    uint32_t on_samples[NCH][4] = {{0}};
    uint32_t t = 0;
    int nch = 0;
    for (long i = 0; i + 6 <= len;) {
        const int full = b[i + 4] >= 1 && b[i + 4] <= NCH && b[i + 3] == 100;
        const int v3 = b[i + 1] == 0x5C && full;
        const int v2 = b[i + 1] == 0x5B && b[i + 3] == 100;
        const int v1 = b[i + 1] == 0x5A && b[i + 3] == 50;
        int edges = b[i + 1] == 0x5D && full;
        const int n3 = v3 || edges ? b[i + 4] : 0, sb = (n3 + 7) / 8, mb = (n3 + 3) / 4;
        long pkt = v3 ? 6 + mb + 100 * sb : v2 ? 106 : 55;
        uint32_t toggles[100] = {0}, first = 0;
        if (edges && i + 6 + mb + sb + 2 <= len) {
            /* A5 5D: levels of sample 0, E edges, checksum; checked like plot_live.py */
            const long at = i + 6 + mb + sb;
            const int count = b[at] | b[at + 1] << 8;
            pkt = 6 + mb + sb + 2 + 2L * count + 1;
            unsigned sum = 0;
            if (count > 50 * sb || i + pkt > len) edges = 0;
            for (long j = i; edges && j < i + pkt - 1; ++j) sum += b[j];
            if (edges && (uint8_t)sum != b[i + pkt - 1]) edges = 0;
            for (int e = 0; edges && e < count; ++e) {
                const int edge = b[at + 2 + 2 * e] | b[at + 3 + 2 * e] << 8;
                const int n = edge & 0x7F, ch = edge >> 7;
                if (n < 1 || n > 99 || ch >= n3) edges = 0;
                else toggles[n] ^= 1U << ch;
            }
            for (int k = 0; k < sb; ++k) first |= (uint32_t)b[i + 6 + mb + k] << (8 * k);
        } else {
            edges = 0;
        }
        if (b[i] != 0xA5 || !(v1 || v2 || v3 || edges) || i + pkt > len) { ++i; continue; }
        if (!nch) nch = v3 || edges ? n3 : v2 ? 5 : 2;
        for (int n = 0; n < 100; ++n) {
            uint32_t lvl = 0;
            if (edges) lvl = first ^= toggles[n];
            else if (v3) for (int k = 0; k < sb; ++k) lvl |= (uint32_t)b[i + 6 + mb + n * sb + k] << (8 * k);
            else lvl = v2 ? b[i + 6 + n] : (n & 1) ? b[i + 5 + n / 2] >> 4 : b[i + 5 + n / 2] & 15;
            for (int ch = 0; ch < nch; ++ch) {
                if (only >= 0 && ch != only) continue;
                const bool high = (lvl >> ch) & 1U;
                const uint8_t m = detector_feed(&det[ch], IBC_RX_ACTIVE_LOW ? !high : high,
                                                HOLD_SAMPLES);
                ++on_samples[ch][m & 3];
                if (m != out[ch]) {
                    printf("t=%8.3fs ch%d -> %s\n", t * IBC_SAMPLE_US / 1e6, ch,
                           (const char *[]){"off", "BLUE", "RED", "PURPLE"}[m & 3]);
                    out[ch] = m;
                }
            }
            ++t;
        }
        i += pkt;
    }
    for (int ch = 0; ch < nch; ++ch) {
        if (only >= 0 && ch != only) continue;
        printf("ch%d: frames B/R=%u/%u pairs=%u  shown off/B/R/P = %.1f/%.1f/%.1f/%.1f s\n",
               ch, det[ch].frames[0], det[ch].frames[1], det[ch].pairs,
               on_samples[ch][0] * IBC_SAMPLE_US / 1e6, on_samples[ch][1] * IBC_SAMPLE_US / 1e6,
               on_samples[ch][2] * IBC_SAMPLE_US / 1e6, on_samples[ch][3] * IBC_SAMPLE_US / 1e6);
    }
    free(b);
    return 0;
}
