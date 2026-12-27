/*
 * IBC receiver: game board firmware (ESP32-S3).
 *
 * Signal path (all settings in common/ibc_config.h):
 *   on_sample()   GPTimer ISR at IBC_SAMPLE_HZ. Reads all receiver GPIOs at
 *                 once and stores one 32-bit word per sample (bit k = raw
 *                 level of input k) in a lock-free ring buffer.
 *   decode_task   Two instances, one per CPU core, each for one half of the
 *                 inputs (DECODE_SPLIT). Feeds every sample of its inputs to
 *                 each input's own detector (detector.c) and publishes the
 *                 result per field in s_output[] (DET_BLUE, DET_RED or both
 *                 = purple). The detectors are independent, so the result
 *                 is the same as with one task; two cores double the
 *                 capacity when many fields are busy at once.
 *   game task     IBC_GAME_MODE 1: memory game, drives the LEDs (game.c).
 *   stream_task   IBC_GAME_MODE 1: sends the signal stream while
 *                 tools/plot_live.py asks for it (IBC_GAME_STREAM).
 *   output_task   IBC_GAME_MODE 0: shows the detection on the LEDs and writes
 *                 the binary stream or diagnostic text.
 * Stream packets are put together by their sender (output_task or
 * stream_task, see stream_take()): samples from the ring, detector outputs
 * from the snapshot each decode task leaves at the end of every packet.
 *
 * Binary stream (read by tools/plot_live.py), one packet per 100 samples:
 *   A5 5C seq 100 N lag | ceil(N/4) mask bytes | 100 x ceil(N/8) sample bytes
 * mask: 2 bits per input (1 blue, 2 red, 3 purple); sample: raw GPIO levels,
 * bit k = input k, little endian. "lag" is the largest decoder backlog
 * during the packet in 10 ms units (255 = 2.55 s or more); at RING_SIZE
 * samples of backlog the ring overflows and all detectors are reset.
 * Test mode (IBC_RX_BINARY_STREAM 1): always, on UART0 and USB-Serial-JTAG
 * at IBC_STREAM_BAUD.
 * Game mode (IBC_GAME_STREAM 1): only while the host sends STREAM_REQUEST
 * (at least every STREAM_TIMEOUT_MS), on UART0 at the console baud rate,
 * between the log lines. To fit 115200 baud a packet carries only the edges:
 *   A5 5D seq 100 N lag | mask | ceil(N/8) bytes: levels of sample 0 |
 *   E (2 bytes) | E x 2 bytes: sample (bits 0-6, 1..99) + input (bits 7-11) |
 *   checksum (sum of all previous bytes of the packet, mod 256)
 * all little endian. A packet with more edges than fit in the A5 5C size is
 * sent as A5 5C instead.
 *
 * The receiver GPIOs are inputs only. No pull-down on the active-low
 * receiver outputs; the internal pull-up is optional (IBC_RX_PULLUP).
 */
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "driver/gpio.h"
#include "driver/gptimer.h"
#include "driver/uart.h"
#include "driver/usb_serial_jtag.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "detector.h"
#include "game.h"
#include "led_strip.h"
#include "soc/gpio_reg.h"
#include "soc/soc.h"

/* All timing, pins and output options are in common/ibc_config.h. */
#define RX_GPIO_LIST IBC_RX_GPIO_LIST
#define RX_ACTIVE_LOW IBC_RX_ACTIVE_LOW
#define RX_PULLUP IBC_RX_PULLUP
#define LED_GPIO IBC_LED_GPIO
#define LEDS_PER_RX IBC_LEDS_PER_RX
#define LED_LEVEL IBC_LED_LEVEL
#define HOLD_MS IBC_DISPLAY_HOLD_MS
#define HOLD_SAMPLES (HOLD_MS * 1000U / IBC_SAMPLE_US)
#define SAMPLES_PER_PACKET 100U
#define RING_SIZE 8192U /* 32-bit samples: 32 KB, 1.6 s at 5 kHz */
#define STREAM_BAUD IBC_STREAM_BAUD

#if IBC_GAME_MODE && IBC_RX_BINARY_STREAM
#error "The binary stream needs the test mode: set IBC_GAME_MODE to 0"
#endif
/* Packets are built in test mode with the binary stream and in game mode
 * with the stream on request. */
#define STREAM_BUILD (IBC_RX_BINARY_STREAM || (IBC_GAME_MODE && IBC_GAME_STREAM))
#if IBC_GAME_MODE && IBC_GAME_STREAM
#define STREAM_REQUEST "IBC+STREAM"   /* sent by tools/plot_live.py */
#define STREAM_TIMEOUT_MS 2000U       /* stream stops without a request */
#define STREAM_TX_BUFFER 4096U        /* UART0 driver TX ring buffer */
#define STREAM_LOG_RESERVE 1024U      /* TX space kept free for log lines */
#define LOG_LINE_MAX 192U             /* longer log lines are cut */
#endif
#define DECODE_TASKS 2U               /* one per CPU core */
#define DECODE_SPLIT ((N_RX + 1U) / 2U) /* task 0: inputs 0..SPLIT-1, task 1: the rest */
#define DECODE_PRIORITY 3             /* below game, stream and output tasks, so they
                                       * stay responsive when decoding falls behind */
#define DECODE_BREAK_SAMPLES (IBC_SAMPLE_HZ / 2U) /* behind for this many samples in a
                                       * row: 1 tick pause, so the idle task can run */
#define SNAP_SLOTS 32U                /* packets of detector output kept for the sender */
#define DIAGNOSTICS (!IBC_GAME_MODE && !IBC_RX_BINARY_STREAM)

static const DRAM_ATTR int RX_GPIO[] = RX_GPIO_LIST;
#define N_RX (sizeof(RX_GPIO) / sizeof(RX_GPIO[0]))
#define MODULES_PER_ROW GAME_MODULES_PER_ROW /* logs name inputs as "row R module M" */
_Static_assert(N_RX > 0 && N_RX <= 32, "1..32 receiver inputs");
#if IBC_GAME_MODE
_Static_assert(GAME_BUTTON_GPIO != IBC_LED_GPIO, "mode button and LED strip on the same GPIO");
#endif
#define MASK_BYTES ((N_RX + 3U) / 4U)
#define SAMPLE_BYTES ((N_RX + 7U) / 8U)
#define HEADER_BYTES 6U
#define PACKET_BYTES (HEADER_BYTES + MASK_BYTES + SAMPLES_PER_PACKET * SAMPLE_BYTES)
_Static_assert((RING_SIZE & (RING_SIZE - 1U)) == 0, "Ring must be power of two");
static const char *TAG = "IBC_RX";
static DRAM_ATTR volatile uint32_t s_ring[RING_SIZE];
static DRAM_ATTR uint32_t s_wr, s_timing_gaps;
static DRAM_ATTR int64_t s_last_sample_us;
#if !IBC_GAME_MODE
static uint32_t s_usb_partial_packets;
#endif
static volatile uint8_t s_output[N_RX]; /* detector output per RX, written by decode_task */
static detector_t s_det[N_RX];
static led_strip_handle_t s_strip;
static QueueHandle_t s_diagnostics;
static uint32_t s_overruns[DECODE_TASKS], s_resets[DECODE_TASKS];
#if IBC_GAME_MODE && IBC_GAME_STREAM
static volatile bool s_logs_via_driver; /* log lines go through the UART driver */
static vprintf_like_t s_console_vprintf;
#endif

typedef struct { uint8_t bytes[PACKET_BYTES]; } packet_t;
#if STREAM_BUILD
/* Detector output at the end of packet p (samples 100p .. 100p+99) in slot
 * p % SNAP_SLOTS. Each decode task writes its inputs, then packet[task]. */
typedef struct {
    uint8_t out[N_RX];
    uint32_t packet[DECODE_TASKS];      /* p + 1 */
    uint32_t lag[DECODE_TASKS];         /* largest backlog during the packet, samples */
} snapshot_t;
static snapshot_t s_snap[SNAP_SLOTS];
static uint32_t s_done[DECODE_TASKS];   /* latest packet + 1 per decode task */
static uint32_t s_stream_drops;
typedef struct { uint32_t next; bool started; } stream_cursor_t;
#endif
typedef struct {
    uint32_t on, samples, edges, min_on, min_off, max_on, max_off;
    uint32_t run, short_on, short_off, blue, red, pairs;
    bool signal;
} channel_diag_t;
typedef struct {
    channel_diag_t ch[N_RX];
    uint32_t overruns, timing_resets, timing_gaps, stream_drops;
} diagnostics_t;

#define PIN_BIT(pin, lo, hi) ((((pin) < 32 ? (lo) : (hi)) >> ((pin) & 31)) & 1U)
static bool IRAM_ATTR on_sample(gptimer_handle_t timer,
                               const gptimer_alarm_event_data_t *edata, void *arg)
{
    (void)timer; (void)edata; (void)arg;
    const int64_t now = esp_timer_get_time();
    if (s_last_sample_us && now - s_last_sample_us > 5 * IBC_SAMPLE_US)
        __atomic_fetch_add(&s_timing_gaps, 1U, __ATOMIC_RELAXED);
    s_last_sample_us = now;
    const uint32_t lo = REG_READ(GPIO_IN_REG), hi = REG_READ(GPIO_IN1_REG);
    uint32_t v = UINT32_MAX;
    for (unsigned k = 0; k < N_RX; ++k)
        if (!PIN_BIT(RX_GPIO[k], lo, hi)) v &= ~(1UL << k);
    const uint32_t wr = __atomic_load_n(&s_wr, __ATOMIC_RELAXED);
    s_ring[wr & (RING_SIZE - 1U)] = v;
    __atomic_store_n(&s_wr, wr + 1U, __ATOMIC_RELEASE);
    return false;
}

static void sampler_start(void)
{
    gptimer_handle_t timer;
    const gptimer_config_t cfg = {
        .clk_src = GPTIMER_CLK_SRC_DEFAULT, .direction = GPTIMER_COUNT_UP,
        .resolution_hz = 1000000, .intr_priority = 2,
    };
    ESP_ERROR_CHECK(gptimer_new_timer(&cfg, &timer));
    const gptimer_event_callbacks_t callbacks = {.on_alarm = on_sample};
    ESP_ERROR_CHECK(gptimer_register_event_callbacks(timer, &callbacks, NULL));
    const gptimer_alarm_config_t alarm = {
        .alarm_count = IBC_SAMPLE_US, .reload_count = 0,
        .flags.auto_reload_on_alarm = true,
    };
    ESP_ERROR_CHECK(gptimer_set_alarm_action(timer, &alarm));
    ESP_ERROR_CHECK(gptimer_enable(timer));
    ESP_ERROR_CHECK(gptimer_start(timer));
}

static void leds_init(void)
{
    const led_strip_config_t cfg = {
        .strip_gpio_num = LED_GPIO, .max_leds = N_RX * LEDS_PER_RX,
        .led_model = LED_MODEL_WS2812,
        .color_component_format = LED_STRIP_COLOR_COMPONENT_FMT_GRB,
        .flags.invert_out = false,
    };
    const led_strip_rmt_config_t rmt = {
        .clk_src = RMT_CLK_SRC_DEFAULT, .resolution_hz = 10000000,
        .mem_block_symbols = 0, .flags.with_dma = false,
    };
    ESP_ERROR_CHECK(led_strip_new_rmt_device(&cfg, &rmt, &s_strip));
    ESP_ERROR_CHECK(led_strip_clear(s_strip));
}

#if STREAM_BUILD
/* Next complete stream packet (A5 5C) for the sender, false if none is
 * ready. Packets that cannot be completed any more (ring already
 * overwritten, a decode task was reset) are skipped; the host sees the gap
 * in the sequence numbers. A new cursor starts at the newest packet. */
static bool stream_take(stream_cursor_t *cursor, packet_t *packet)
{
    uint32_t done = UINT32_MAX;   /* packets before `done` are complete in every task */
    for (unsigned t = 0; t < DECODE_TASKS; ++t) {
        const uint32_t d = __atomic_load_n(&s_done[t], __ATOMIC_ACQUIRE);
        if (d < done) done = d;
    }
    if (done == 0U) return false;
    if (!cursor->started || done - cursor->next > SNAP_SLOTS / 2U) {
        if (cursor->started)
            __atomic_fetch_add(&s_stream_drops, done - 1U - cursor->next, __ATOMIC_RELAXED);
        cursor->next = done - 1U;
        cursor->started = true;
    }
    while (cursor->next != done) {
        const uint32_t p = cursor->next++;
        const snapshot_t *snap = &s_snap[p % SNAP_SLOTS];
        const uint32_t start = p * SAMPLES_PER_PACKET;
        bool ok = true;
        for (int pass = 0; ok && pass < 2; ++pass) {   /* check before and after copying */
            if (pass == 1) __atomic_thread_fence(__ATOMIC_ACQUIRE);  /* copy done first */
            ok = __atomic_load_n(&s_wr, __ATOMIC_ACQUIRE) - start
                 <= RING_SIZE - 2U * SAMPLES_PER_PACKET;
            for (unsigned t = 0; t < DECODE_TASKS; ++t)
                ok = ok && __atomic_load_n(&snap->packet[t], __ATOMIC_ACQUIRE) == p + 1U;
            if (!ok || pass == 1) break;
            uint32_t lag = 0;
            for (unsigned t = 0; t < DECODE_TASKS; ++t)
                if (snap->lag[t] > lag) lag = snap->lag[t];
            const uint32_t lag10 = lag * IBC_SAMPLE_US / 10000U;
            uint8_t *b = packet->bytes;
            b[0] = 0xA5; b[1] = 0x5C; b[2] = (uint8_t)p; b[3] = SAMPLES_PER_PACKET;
            b[4] = (uint8_t)N_RX; b[5] = (uint8_t)(lag10 > 255U ? 255U : lag10);
            memset(&b[HEADER_BYTES], 0, MASK_BYTES);
            for (unsigned k = 0; k < N_RX; ++k)
                b[HEADER_BYTES + k / 4U] |= (uint8_t)((snap->out[k] & 3U) << (2U * (k % 4U)));
            for (unsigned n = 0; n < SAMPLES_PER_PACKET; ++n) {
                const uint32_t level = s_ring[(start + n) & (RING_SIZE - 1U)];
                for (unsigned i = 0; i < SAMPLE_BYTES; ++i)
                    b[HEADER_BYTES + MASK_BYTES + n * SAMPLE_BYTES + i] = (uint8_t)(level >> (8U * i));
            }
        }
        if (ok) return true;
        __atomic_fetch_add(&s_stream_drops, 1U, __ATOMIC_RELAXED);
    }
    return false;
}
#endif

#if !IBC_GAME_MODE
static void leds_show(const uint8_t *out)
{
    for (unsigned rx = 0; rx < N_RX; ++rx) {
        const unsigned m = out[rx] & 3U;
        for (unsigned i = 0; i < LEDS_PER_RX; ++i)
            ESP_ERROR_CHECK(led_strip_set_pixel(s_strip, rx * LEDS_PER_RX + i,
                (m & DET_RED) ? LED_LEVEL : 0, 0, (m & DET_BLUE) ? LED_LEVEL : 0));
    }
    ESP_ERROR_CHECK(led_strip_refresh(s_strip));
}

static void output_task(void *arg)
{
    (void)arg;
    uint8_t shown[N_RX], now[N_RX];
    memset(shown, 0xFF, sizeof(shown));
    while (true) {
        for (unsigned k = 0; k < N_RX; ++k) now[k] = s_output[k];
        if (memcmp(now, shown, sizeof(now)) != 0) { leds_show(now); memcpy(shown, now, sizeof(now)); }
#if IBC_RX_BINARY_STREAM
        static stream_cursor_t cursor;
        static packet_t packet;
        while (stream_take(&cursor, &packet)) {
            uart_write_bytes(UART_NUM_0, packet.bytes, sizeof(packet.bytes));
            /* Plot packets may drop under host backpressure; sampling remains independent. */
            const int written = usb_serial_jtag_write_bytes(packet.bytes, sizeof(packet.bytes), 0);
            if (written != (int)sizeof(packet.bytes))
                __atomic_fetch_add(&s_usb_partial_packets, 1U, __ATOMIC_RELAXED);
        }
        vTaskDelay(pdMS_TO_TICKS(2));
#else
        diagnostics_t snap;
        if (xQueueReceive(s_diagnostics, &snap, pdMS_TO_TICKS(20)) == pdTRUE) {
            for (unsigned k = 0; k < N_RX; ++k) {
                const channel_diag_t *c = &snap.ch[k];
                const unsigned on_pct = c->samples ? 100U * c->on / c->samples : 0;
                const bool raw_high = RX_ACTIVE_LOW ? !c->signal : c->signal;
                ESP_LOGI(TAG, "Row %u module %u GPIO%d raw=%s signal=%u ON=%u%% edges=%lu "
                    "ONmin/max=%lu/%luus OFFmin/max=%lu/%luus run=%luus "
                    "shortON/OFF=%lu/%lu frames B/R=%lu/%lu pairs=%lu",
                    k / MODULES_PER_ROW + 1U, k % MODULES_PER_ROW + 1U,
                    RX_GPIO[k], raw_high ? "HIGH" : "LOW", c->signal, on_pct,
                    (unsigned long)c->edges,
                    (unsigned long)c->min_on * IBC_SAMPLE_US,
                    (unsigned long)c->max_on * IBC_SAMPLE_US,
                    (unsigned long)c->min_off * IBC_SAMPLE_US,
                    (unsigned long)c->max_off * IBC_SAMPLE_US,
                    (unsigned long)c->run * IBC_SAMPLE_US,
                    (unsigned long)c->short_on, (unsigned long)c->short_off,
                    (unsigned long)c->blue, (unsigned long)c->red,
                    (unsigned long)c->pairs);
            }
            ESP_LOGI(TAG, "overruns=%lu timing_resets=%lu lateISR=%lu plot_drops=%lu",
                (unsigned long)snap.overruns, (unsigned long)snap.timing_resets,
                (unsigned long)snap.timing_gaps, (unsigned long)snap.stream_drops);
        }
#endif
    }
}
#endif /* !IBC_GAME_MODE */

#if IBC_GAME_MODE && IBC_GAME_STREAM
/* Log output while the stream is on: the whole line in one UART driver
 * write, so it never lands inside a packet. Otherwise the normal console. */
static int stream_log_vprintf(const char *format, va_list args)
{
    if (!__atomic_load_n(&s_logs_via_driver, __ATOMIC_ACQUIRE))
        return s_console_vprintf(format, args);
    char line[LOG_LINE_MAX];
    int len = vsnprintf(line, sizeof(line), format, args);
    if (len < 0) return len;
    if (len >= (int)sizeof(line)) { len = (int)sizeof(line) - 1; line[len - 1] = '\n'; }
    uart_write_bytes(UART_NUM_0, line, (size_t)len);
    return len;
}

/* A5 5C packet -> A5 5D (edges only), or the A5 5C packet itself if that
 * is shorter. Returns the number of bytes in out. */
static size_t stream_encode(const packet_t *packet, uint8_t *out)
{
    const uint8_t *samples = &packet->bytes[HEADER_BYTES + MASK_BYTES];
    const size_t max_edges = SAMPLES_PER_PACKET * SAMPLE_BYTES / 2U;
    size_t len = HEADER_BYTES + MASK_BYTES;
    memcpy(out, packet->bytes, len);
    out[1] = 0x5D;
    memcpy(&out[len], samples, SAMPLE_BYTES);   /* levels of sample 0 */
    len += SAMPLE_BYTES + 2U;                    /* edge count follows */
    uint32_t previous = 0, edges = 0;
    for (unsigned i = 0; i < SAMPLE_BYTES; ++i) previous |= (uint32_t)samples[i] << (8U * i);
    for (unsigned n = 1; n < SAMPLES_PER_PACKET; ++n) {
        uint32_t level = 0;
        for (unsigned i = 0; i < SAMPLE_BYTES; ++i)
            level |= (uint32_t)samples[n * SAMPLE_BYTES + i] << (8U * i);
        for (uint32_t changed = level ^ previous; changed; changed &= changed - 1U) {
            if (edges == max_edges) {
                memcpy(out, packet->bytes, sizeof(packet->bytes));
                return sizeof(packet->bytes);
            }
            const uint16_t edge = (uint16_t)(n | ((unsigned)__builtin_ctz(changed) << 7));
            out[len++] = (uint8_t)edge;
            out[len++] = (uint8_t)(edge >> 8);
            ++edges;
        }
        previous = level;
    }
    out[HEADER_BYTES + MASK_BYTES + SAMPLE_BYTES] = (uint8_t)edges;
    out[HEADER_BYTES + MASK_BYTES + SAMPLE_BYTES + 1U] = (uint8_t)(edges >> 8);
    uint8_t sum = 0;
    for (size_t i = 0; i < len; ++i) sum += out[i];
    out[len++] = sum;
    return len;
}

/* Game mode: listens on UART0 for STREAM_REQUEST and sends the stream until
 * the requests stop. Without requests the serial output is plain log text. */
static void stream_task(void *arg)
{
    (void)arg;
    static packet_t packet;
    static uint8_t out[PACKET_BYTES + SAMPLE_BYTES + 3U];
    _Static_assert(HEADER_BYTES + MASK_BYTES + SAMPLE_BYTES + 2U
                   + SAMPLES_PER_PACKET * SAMPLE_BYTES + 1U <= sizeof(out), "stream buffer");
    uint8_t rx[32];
    unsigned matched = 0;
    TickType_t last_request = 0;
    bool on = false;
    stream_cursor_t cursor = {0};
    for (;;) {
        const int got = uart_read_bytes(UART_NUM_0, rx, sizeof(rx), 0);
        for (int i = 0; i < got; ++i) {
            if (rx[i] == (uint8_t)STREAM_REQUEST[matched]) ++matched;
            else matched = rx[i] == (uint8_t)STREAM_REQUEST[0] ? 1U : 0U;
            if (matched < sizeof(STREAM_REQUEST) - 1U) continue;
            matched = 0;
            last_request = xTaskGetTickCount();
            if (!on) {
                on = true;
                __atomic_store_n(&s_logs_via_driver, true, __ATOMIC_RELEASE);
                vTaskDelay(pdMS_TO_TICKS(20));   /* console lines already started */
                ESP_LOGI(TAG, "Signal stream on (A5 5D, for tools/plot_live.py)");
                cursor.started = false;          /* start at the newest packet */
            }
        }
        if (on && xTaskGetTickCount() - last_request > pdMS_TO_TICKS(STREAM_TIMEOUT_MS)) {
            on = false;
            ESP_LOGI(TAG, "Signal stream off (no request for %u ms)", (unsigned)STREAM_TIMEOUT_MS);
            uart_wait_tx_done(UART_NUM_0, pdMS_TO_TICKS(500));
            __atomic_store_n(&s_logs_via_driver, false, __ATOMIC_RELEASE);
        }
        while (on && stream_take(&cursor, &packet)) {
            const size_t len = stream_encode(&packet, out);
            size_t free_bytes = 0;
            uart_get_tx_buffer_free_size(UART_NUM_0, &free_bytes);
            /* Too slow (host or noise): drop the packet, never block log lines.
             * The host sees the gap in the sequence numbers. */
            if (free_bytes >= len + STREAM_LOG_RESERVE) uart_write_bytes(UART_NUM_0, out, len);
        }
        vTaskDelay(pdMS_TO_TICKS(5));
    }
}
#endif

/* One decode task per CPU core; arg = task number (0 or 1). */
static void decode_task(void *arg)
{
    const unsigned task = (unsigned)(uintptr_t)arg;
    const unsigned first = task ? DECODE_SPLIT : 0U, last = task ? N_RX : DECODE_SPLIT;
    uint32_t rd = __atomic_load_n(&s_wr, __ATOMIC_ACQUIRE), seen_gaps = 0, busy = 0;
#if STREAM_BUILD
    uint32_t max_lag = 0;
#endif
#if DIAGNOSTICS
    uint32_t report = 0;
    uint32_t previous_samples[N_RX] = {0}, previous_on[N_RX] = {0}, previous_edges[N_RX] = {0};
#endif
    for (;;) {
        const uint32_t wr = __atomic_load_n(&s_wr, __ATOMIC_ACQUIRE);
        const uint32_t gaps = __atomic_load_n(&s_timing_gaps, __ATOMIC_RELAXED);
        if (wr - rd > RING_SIZE - 16U || gaps != seen_gaps) {
            if (wr - rd > RING_SIZE - 16U) __atomic_fetch_add(&s_overruns[task], 1U, __ATOMIC_RELAXED);
            if (gaps != seen_gaps) __atomic_fetch_add(&s_resets[task], 1U, __ATOMIC_RELAXED);
            seen_gaps = gaps; rd = wr;
            for (unsigned k = first; k < last; ++k) {
                detector_reset(&s_det[k]);
                s_output[k] = 0;
            }
#if DIAGNOSTICS
            for (unsigned k = 0; k < N_RX; ++k)
                previous_samples[k] = previous_on[k] = previous_edges[k] = 0;
#endif
        }
        if (rd == wr) { busy = 0; vTaskDelay(1); continue; }
        const uint32_t level = s_ring[rd & (RING_SIZE - 1U)];
#if STREAM_BUILD
        if (wr - rd > max_lag) max_lag = wr - rd;
#endif
        ++rd;
        for (unsigned k = first; k < last; ++k) {
            const bool high = ((level >> k) & 1U) != 0;
            uint8_t out = detector_feed(&s_det[k], RX_ACTIVE_LOW ? !high : high, HOLD_SAMPLES);
#if IBC_GAME_MODE
            /* The game needs to know when a field is touched, before the
             * colour is decoded (two-hand login, see GAME_PAIR_WINDOW_MS). */
            if (s_det[k].quiet_samples < GAME_INPUT_CARRIER_MS * 1000U / IBC_SAMPLE_US)
                out |= GAME_INPUT_CARRIER;
            if (s_det[k].hold[IBC_ID_RED]) out |= GAME_INPUT_RED_HELD;
            if (s_det[k].hold[IBC_ID_BLUE]) out |= GAME_INPUT_BLUE_HELD;
#endif
            s_output[k] = out;
        }
#if STREAM_BUILD
        if (rd % SAMPLES_PER_PACKET == 0U) {   /* rd - 1 was the last sample of a packet */
            const uint32_t packet = (rd - 1U) / SAMPLES_PER_PACKET;
            snapshot_t *snap = &s_snap[packet % SNAP_SLOTS];
            __atomic_store_n(&snap->packet[task], 0U, __ATOMIC_RELAXED);  /* being written */
            __atomic_thread_fence(__ATOMIC_RELEASE);  /* ... before the new contents */
            for (unsigned k = first; k < last; ++k) snap->out[k] = s_output[k] & 3U;
            snap->lag[task] = max_lag;
            max_lag = 0;
            __atomic_store_n(&snap->packet[task], packet + 1U, __ATOMIC_RELEASE);
            __atomic_store_n(&s_done[task], packet + 1U, __ATOMIC_RELEASE);
        }
#endif
        if (++busy == DECODE_BREAK_SAMPLES) { busy = 0; vTaskDelay(1); }
#if DIAGNOSTICS
        if (task == 0U && ++report == 1000000U / IBC_SAMPLE_US) {
            report = 0;
            diagnostics_t snap = {.timing_gaps = gaps,
                .stream_drops = __atomic_load_n(&s_usb_partial_packets, __ATOMIC_RELAXED)};
            for (unsigned t = 0; t < DECODE_TASKS; ++t) {
                snap.overruns += __atomic_load_n(&s_overruns[t], __ATOMIC_RELAXED);
                snap.timing_resets += __atomic_load_n(&s_resets[t], __ATOMIC_RELAXED);
            }
            /* Inputs of the other task are read while it runs: counters only. */
            for (unsigned k = 0; k < N_RX; ++k) {
                const detector_t *d = &s_det[k];
                snap.ch[k] = (channel_diag_t){
                    .on = d->raw_on - previous_on[k], .samples = d->now - previous_samples[k],
                    .edges = d->raw_edges - previous_edges[k],
                    .min_on = d->raw_min_on, .min_off = d->raw_min_off,
                    .max_on = d->raw_max_on, .max_off = d->raw_max_off,
                    .run = d->raw_run, .signal = d->raw_level,
                    .short_on = d->raw_short_on, .short_off = d->raw_short_off,
                    .blue = d->frames[0], .red = d->frames[1], .pairs = d->pairs,
                };
                previous_on[k] = d->raw_on; previous_samples[k] = d->now;
                previous_edges[k] = d->raw_edges;
            }
            xQueueOverwrite(s_diagnostics, &snap);
        }
#endif
    }
}

void app_main(void)
{
    uint64_t pins = 0;
    for (unsigned k = 0; k < N_RX; ++k) {
        pins |= 1ULL << RX_GPIO[k];
        ESP_LOGI(TAG, "Row %u module %u (field %u) = GPIO%d (input, active %s)",
                 k / MODULES_PER_ROW + 1U, k % MODULES_PER_ROW + 1U, k + 1U, RX_GPIO[k],
                 RX_ACTIVE_LOW ? "LOW" : "HIGH");
#if IBC_GAME_MODE && GAME_BUTTON_GPIO >= 0
        configASSERT(RX_GPIO[k] != GAME_BUTTON_GPIO); /* button pin must be free */
#endif
    }
    const gpio_config_t cfg = {
        .pin_bit_mask = pins, .mode = GPIO_MODE_INPUT,
        .pull_up_en = RX_PULLUP ? GPIO_PULLUP_ENABLE : GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&cfg));
    leds_init();
    ESP_LOGI(TAG, "marker=%u ms frame=%u ms pause=%u..%u ms; binary=%d; stream on request=%d",
        (unsigned)IBC_MARKER_MS, (unsigned)IBC_FRAME_MS,
        (unsigned)IBC_PAUSE_MIN_MS, (unsigned)IBC_PAUSE_MAX_MS, IBC_RX_BINARY_STREAM,
        IBC_GAME_MODE && IBC_GAME_STREAM);
    ESP_LOGI(TAG, "Sampling=%u Hz (%u us); signal=%u ms; data=%u ms; hold=%u ms",
        (unsigned)IBC_SAMPLE_HZ, (unsigned)IBC_SAMPLE_US, (unsigned)IBC_SIGNAL_MS,
        (unsigned)IBC_DATA_MS, (unsigned)HOLD_MS);
    s_diagnostics = xQueueCreate(1, sizeof(diagnostics_t));
    configASSERT(s_diagnostics);
#if IBC_RX_BINARY_STREAM
    esp_log_level_set("*", ESP_LOG_NONE);
    ESP_ERROR_CHECK(uart_driver_install(UART_NUM_0, 256, 4096, 0, NULL, 0));
    ESP_ERROR_CHECK(uart_set_baudrate(UART_NUM_0, STREAM_BAUD));
    usb_serial_jtag_driver_config_t usb = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
    usb.tx_buffer_size = 4096;
    ESP_ERROR_CHECK(usb_serial_jtag_driver_install(&usb));
#endif
#if IBC_GAME_MODE
#if IBC_GAME_STREAM
    /* UART0 driver for the stream requests and the stream itself; the log
     * text keeps using the console until a stream is requested. */
    ESP_ERROR_CHECK(uart_driver_install(UART_NUM_0, 256, STREAM_TX_BUFFER, 0, NULL, 0));
    s_console_vprintf = esp_log_set_vprintf(stream_log_vprintf);
    ESP_ERROR_CHECK(xTaskCreate(stream_task, "ibc_stream", 4096, NULL, 4, NULL)
                    == pdPASS ? ESP_OK : ESP_ERR_NO_MEM);
#endif
    /* Memory game: the game drives the LEDs and logs its events (including
     * TIMER_EVENT lines) at 115200 baud. */
    ESP_ERROR_CHECK(game_start(s_strip, s_output, N_RX, LEDS_PER_RX));
#else
    ESP_ERROR_CHECK(xTaskCreate(output_task, "ibc_output", 6144, NULL, 4, NULL)
                    == pdPASS ? ESP_OK : ESP_ERR_NO_MEM);
#endif
    for (unsigned t = 0; t < DECODE_TASKS; ++t)
        ESP_ERROR_CHECK(xTaskCreatePinnedToCore(decode_task, t ? "ibc_decode1" : "ibc_decode0",
                                                8192, (void *)(uintptr_t)t, DECODE_PRIORITY,
                                                NULL, (BaseType_t)t)
                        == pdPASS ? ESP_OK : ESP_ERR_NO_MEM);
    sampler_start();
}
