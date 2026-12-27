/*
 * IBC transmitter: wristband firmware (ESP32-C6).
 *
 * Sends the player's ID into the body as on-off keyed bursts of a
 * 125 kHz carrier on IBC_TX_GPIO. One packet = start marker, two data
 * slots (exactly one occupied), end marker; RED = 10, BLUE = 01. After
 * every packet a fresh random pause of IBC_PAUSE_MIN_MS..IBC_PAUSE_MAX_MS
 * follows. All timing lives in common/ibc_config.h.
 *
 * The envelope of one packet plus its pause is written as RMT symbols;
 * the RMT peripheral times every edge and adds the carrier in hardware.
 * The CPU only prepares the next packet while the current one is sent.
 *
 * Player colour at build time (default RED):
 *   idf.py -DIBC_PLAYER_ID=0 build   -> BLUE
 *   idf.py -DIBC_PLAYER_ID=1 build   -> RED
 */
#ifndef PLAYER_ID
#define PLAYER_ID                    1
#endif

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "driver/gpio.h"
#include "driver/rmt_tx.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_random.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "ibc_protocol.h"

_Static_assert(PLAYER_ID == IBC_ID_BLUE || PLAYER_ID == IBC_ID_RED,
               "PLAYER_ID must be 0 (BLUE) or 1 (RED)");

#define IBC_RMT_RESOLUTION_HZ        1000000U /* 1 tick = 1 us */
#define IBC_RMT_TICKS_PER_US         (IBC_RMT_RESOLUTION_HZ / 1000000U)
#define IBC_RMT_MAX_DURATION         32767U   /* 15-bit duration field per half symbol */
#define IBC_RMT_MEM_BLOCK_SYMBOLS    48U
/* Reserve one symbol for the driver's end marker (only relevant for loops). */
#define IBC_MAX_LOOP_SYMBOLS         (IBC_RMT_MEM_BLOCK_SYMBOLS - 1U)
/*
 * One-shot transmissions may be longer than the RMT memory block;
 * the driver refills the block from this buffer while sending.
 */
#define IBC_ENVELOPE_CAPACITY        128U

_Static_assert(IBC_RMT_RESOLUTION_HZ >= 1000000U &&
               IBC_RMT_RESOLUTION_HZ % 1000000U == 0U,
               "RMT resolution must be an integer multiple of 1 MHz");

#if PLAYER_ID == IBC_ID_BLUE
#define PLAYER_NAME                  "BLUE"
#define PLAYER_LED_GPIO              IBC_BLUE_LED_GPIO
#define OTHER_LED_GPIO               IBC_RED_LED_GPIO
#else
#define PLAYER_NAME                  "RED"
#define PLAYER_LED_GPIO              IBC_RED_LED_GPIO
#define OTHER_LED_GPIO               IBC_BLUE_LED_GPIO
#endif

static const char *TAG = "IBC_TX";

static rmt_channel_handle_t s_tx_channel;
static rmt_encoder_handle_t s_copy_encoder;
static rmt_symbol_word_t s_envelope[IBC_ENVELOPE_CAPACITY];
static size_t s_envelope_symbols;

/*
 * Append one segment with constant level to the envelope.
 * Each symbol has two duration fields, each limited to 32767 ticks.
 * Split the segment over enough symbols and distribute all remaining ticks.
 * Both halves keep the same level, so splitting adds no envelope pauses.
 */
static esp_err_t ibc_append_segment(bool carrier_on, uint64_t duration_us)
{
    const uint64_t ticks = duration_us * IBC_RMT_TICKS_PER_US;
    ESP_RETURN_ON_FALSE(ticks >= 2U, ESP_ERR_INVALID_ARG, TAG,
                        "Every segment must have a positive duration");

    const uint64_t ticks_per_symbol = 2ULL * IBC_RMT_MAX_DURATION;
    const uint64_t symbols_needed =
        (ticks + ticks_per_symbol - 1U) / ticks_per_symbol;

    ESP_RETURN_ON_FALSE(
        symbols_needed <= IBC_ENVELOPE_CAPACITY - s_envelope_symbols,
        ESP_ERR_INVALID_SIZE, TAG,
        "Envelope buffer too small for this packet and pause");

    const uint32_t duration_count = (uint32_t)(2U * symbols_needed);
    const uint32_t base_ticks = (uint32_t)(ticks / duration_count);
    uint32_t extra_ticks = (uint32_t)(ticks % duration_count);

    for (size_t i = 0; i < (size_t)symbols_needed; ++i) {
        uint32_t duration0 = base_ticks;
        if (extra_ticks > 0U) {
            ++duration0;
            --extra_ticks;
        }
        uint32_t duration1 = base_ticks;
        if (extra_ticks > 0U) {
            ++duration1;
            --extra_ticks;
        }

        s_envelope[s_envelope_symbols++] = (rmt_symbol_word_t) {
            .duration0 = duration0,
            .level0 = carrier_on,
            .duration1 = duration1,
            .level1 = carrier_on,
        };
    }

    return ESP_OK;
}

/* Build one packet plus its pause: four logical slots, THREE carrier bursts.
 * Default RED:  ON10 OFF10 | ON10 OFF10 | OFF20 | ON10 OFF10.
 * Default BLUE: ON10 OFF10 | OFF20 | ON10 OFF10 | ON10 OFF10.
 * Marker=15 extends both boundary slots to 25 ms (ON15 OFF10).
 * All gaps, including the frame's final gap, are hardware timed.
 */
static esp_err_t ibc_build_frame(uint32_t pause_ms)
{
    s_envelope_symbols = 0;
    uint32_t cursor_ms = 0;
    for (unsigned k = 0; k < IBC_N_BURSTS; ++k) {
        const uint32_t a = IBC_BURST_START_MS[PLAYER_ID][k];
        const uint32_t b = IBC_BURST_END_MS[PLAYER_ID][k];
        if (a > cursor_ms) {
            ESP_RETURN_ON_ERROR(ibc_append_segment(false,
                (uint64_t)(a - cursor_ms) * 1000U), TAG, "Gap");
        }
        ESP_RETURN_ON_ERROR(ibc_append_segment(true,
            (uint64_t)(b - a) * 1000U), TAG, "Burst");
        cursor_ms = b;
    }
    /* Include the frame's final gap in addition to the random pause. */
    ESP_RETURN_ON_ERROR(ibc_append_segment(false,
        (uint64_t)(IBC_FRAME_MS - cursor_ms + pause_ms) * 1000U), TAG, "Pause");
    return ESP_OK;
}

static uint32_t ibc_random_pause_ms(void)
{
    return IBC_PAUSE_MIN_MS
         + esp_random() % (IBC_PAUSE_MAX_MS - IBC_PAUSE_MIN_MS + 1U);
}

static esp_err_t ibc_transmitter_init(void)
{
    const rmt_tx_channel_config_t tx_config = {
        .gpio_num = IBC_TX_GPIO,
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = IBC_RMT_RESOLUTION_HZ,
        .mem_block_symbols = IBC_RMT_MEM_BLOCK_SYMBOLS,
        .trans_queue_depth = 1,
        .flags = {
            .invert_out = false,
            .with_dma = false,
        },
    };
    ESP_RETURN_ON_ERROR(
        rmt_new_tx_channel(&tx_config, &s_tx_channel), TAG,
        "Could not create RMT TX channel");

    const rmt_carrier_config_t carrier_config = {
        .frequency_hz = IBC_CARRIER_FREQUENCY_HZ,
        .duty_cycle = IBC_CARRIER_DUTY_CYCLE,
        .flags = {
            .polarity_active_low = false,
            .always_on = false,
        },
    };
    ESP_RETURN_ON_ERROR(
        rmt_apply_carrier(s_tx_channel, &carrier_config), TAG,
        "Could not configure the carrier");

    const rmt_copy_encoder_config_t encoder_config = {};
    ESP_RETURN_ON_ERROR(
        rmt_new_copy_encoder(&encoder_config, &s_copy_encoder), TAG,
        "Could not create RMT copy encoder");

    ESP_RETURN_ON_ERROR(
        rmt_enable(s_tx_channel), TAG,
        "Could not enable RMT TX channel");

    return ESP_OK;
}

/* Test mode: the RMT hardware repeats a single carrier-on symbol forever. */
static esp_err_t ibc_start_continuous_carrier(void)
{
    s_envelope_symbols = 0;
    ESP_RETURN_ON_ERROR(ibc_append_segment(true, 1000U), TAG,
                        "Continuous carrier symbol");
    ESP_RETURN_ON_FALSE(s_envelope_symbols <= IBC_MAX_LOOP_SYMBOLS,
                        ESP_ERR_INVALID_SIZE, TAG,
                        "Loop pattern does not fit into RMT memory");

    const rmt_transmit_config_t transmit_config = {
        .loop_count = -1,
        .flags = {
            .eot_level = 0,
            .queue_nonblocking = false,
        },
    };
    return rmt_transmit(s_tx_channel, s_copy_encoder,
                        s_envelope, s_envelope_symbols * sizeof(s_envelope[0]),
                        &transmit_config);
}

/* Start sending one frame plus pause and return immediately. */
static esp_err_t ibc_send_frame(uint32_t pause_ms)
{
    ESP_RETURN_ON_ERROR(ibc_build_frame(pause_ms), TAG,
                        "Could not build IBC frame");

    const rmt_transmit_config_t transmit_config = {
        .loop_count = 0,
        .flags = {
            .eot_level = 0,
            .queue_nonblocking = false,
        },
    };
    return rmt_transmit(s_tx_channel, s_copy_encoder,
                        s_envelope, s_envelope_symbols * sizeof(s_envelope[0]),
                        &transmit_config);
}

void app_main(void)
{
    const gpio_config_t led_config = {
        .pin_bit_mask = (1ULL << IBC_RED_LED_GPIO)
                      | (1ULL << IBC_BLUE_LED_GPIO),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };

    ESP_ERROR_CHECK(gpio_config(&led_config));
    /* Only the LED of the own team color is lit. */
    ESP_ERROR_CHECK(gpio_set_level(OTHER_LED_GPIO, 0));
    ESP_ERROR_CHECK(gpio_set_level(PLAYER_LED_GPIO, 1));

    ESP_LOGI(TAG, "PLAYER_ID=%d (%s), carrier=%lu Hz, GPIO=%d, marker=%lu ms",
             PLAYER_ID, PLAYER_NAME,
             (unsigned long)IBC_CARRIER_FREQUENCY_HZ, IBC_TX_GPIO,
             (unsigned long)IBC_MARKER_MS);

    ESP_ERROR_CHECK(ibc_transmitter_init());

#if IBC_TEST_CONTINUOUS_CARRIER
    (void)ibc_send_frame;
    (void)ibc_random_pause_ms;
    ESP_LOGW(TAG, "TEST MODE: continuous carrier, no frames");
    ESP_ERROR_CHECK(ibc_start_continuous_carrier());
    while (true) {
        vTaskDelay(portMAX_DELAY);
    }
#else
    (void)ibc_start_continuous_carrier;
    ESP_LOGI(TAG, "Frame: %lu ms, 4 slots / 3 bursts, extra pause %u..%u ms",
             (unsigned long)IBC_FRAME_MS,
             IBC_PAUSE_MIN_MS, IBC_PAUSE_MAX_MS);

    uint32_t frame_counter = 0;
    while (true) {
        const uint32_t pause_ms = ibc_random_pause_ms();
        ESP_ERROR_CHECK(ibc_send_frame(pause_ms));
        ++frame_counter;

        /* Logging runs while the hardware is already sending. */
        ESP_LOGI(TAG, "ID=%d %s frame=%lu pause=%lu ms",
                 PLAYER_ID, PLAYER_NAME,
                 (unsigned long)frame_counter, (unsigned long)pause_ms);

        /* Wait until frame and pause are finished before reusing the buffer. */
        ESP_ERROR_CHECK(rmt_tx_wait_all_done(s_tx_channel, -1));
    }
#endif
}
