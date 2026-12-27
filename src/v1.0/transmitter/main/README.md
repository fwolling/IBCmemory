# transmitter/main – code walkthrough

The whole wristband firmware is one file, [`main.c`](main.c). Protocol
constants come from [`../../common/`](../../common/README.md). For the
signal-level description see [`../README.md`](../README.md).

## Files

| File | Purpose |
|------|---------|
| `main.c` | packet builder, RMT set-up, sending loop, test mode |
| `CMakeLists.txt` | registers the component, adds `../../common` to the include path, maps `-DIBC_PLAYER_ID=…` to the `PLAYER_ID` macro |

## `main.c`

### Compile-time selection

| Macro | Source | Meaning |
|-------|--------|---------|
| `PLAYER_ID` | `idf.py -DIBC_PLAYER_ID=…`, default 1 | `IBC_ID_BLUE` (0) or `IBC_ID_RED` (1), checked by `_Static_assert` |
| `PLAYER_NAME`, `PLAYER_LED_GPIO`, `OTHER_LED_GPIO` | derived | log text and team LED |
| `IBC_RMT_RESOLUTION_HZ` | 1 MHz | RMT tick = 1 µs |
| `IBC_RMT_MAX_DURATION` | 32767 | 15-bit duration field of one symbol half |
| `IBC_RMT_MEM_BLOCK_SYMBOLS` | 48 | RMT channel memory |
| `IBC_ENVELOPE_CAPACITY` | 128 | symbol buffer for one packet + pause |

### Functions

| Function | What it does |
|----------|--------------|
| `ibc_append_segment(carrier_on, duration_us)` | Appends a constant-level segment to `s_envelope`. It splits the segment into `ceil(ticks / 65534)` symbols, distributes the ticks evenly (remainder one tick at a time) and gives both halves the same level, so no extra edge appears. Fails with `ESP_ERR_INVALID_SIZE` if the buffer would overflow. |
| `ibc_build_frame(pause_ms)` | Builds one packet of `PLAYER_ID` from `IBC_BURST_START_MS/END_MS`: OFF gaps and ON bursts in order, then one OFF segment for the final gap **plus** the random pause. |
| `ibc_random_pause_ms()` | Uniform integer pause in `[IBC_PAUSE_MIN_MS, IBC_PAUSE_MAX_MS]` from the hardware RNG (`esp_random`). |
| `ibc_transmitter_init()` | Creates the RMT TX channel on `IBC_TX_GPIO`, applies the carrier (frequency, duty, modulation only while the level is 1), creates a copy encoder and enables the channel. |
| `ibc_send_frame(pause_ms)` | Builds the packet and starts a one-shot `rmt_transmit`. It returns at once, so the hardware sends in the background. |
| `ibc_start_continuous_carrier()` | Test mode: one 1 ms ON symbol with `loop_count = -1`, so the RMT repeats it forever. |
| `app_main()` | Configures the two team LEDs (own colour on), logs the configuration, initialises the RMT, then either starts the test carrier or runs the sending loop. |

### Sending loop and buffer ownership

```c
while (true) {
    pause_ms = ibc_random_pause_ms();
    ibc_send_frame(pause_ms);              // hardware starts sending
    ESP_LOGI(...);                         // runs during transmission
    rmt_tx_wait_all_done(s_tx_channel, -1);
}
```

`s_envelope` is read by the RMT driver while it sends. The loop only
rebuilds it after `rmt_tx_wait_all_done()` has returned. Because the random
pause is part of the transmission, this wait also implements the pause
without any software timer.

### Error handling

All ESP-IDF calls are checked. Initialisation and transmit errors abort
via `ESP_ERROR_CHECK`. With the default panic configuration the chip prints
the error and reboots, so a band never keeps running in a half-working
state.
