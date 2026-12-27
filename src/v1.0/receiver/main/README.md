# receiver/main – code walkthrough

Source of the game board firmware (ESP32-S3). The signal processing is
described in [`../README.md`](../README.md); this page maps it to the code.

## Files

| File | Purpose |
|------|---------|
| [`main.c`](main.c) | sampling ISR, ring buffer, decode task, LED output, serial stream and diagnostics, start-up |
| [`detector.h`](detector.h) / [`detector.c`](detector.c) | the detector for one input, platform independent (also compiled by the host tools) |
| [`game.h`](game.h) / [`game.c`](game.c) | memory game (only with `IBC_GAME_MODE 1`) |
| `CMakeLists.txt` | component registration, adds `../../common` to the include path |
| `idf_component.yml` | dependency on `espressif/led_strip` 3.0.1 |

## `main.c`

### Tasks and interrupts

| Context | Priority | Stack | Job |
|---------|----------|-------|-----|
| `on_sample()` (GPTimer ISR, IRAM) | interrupt level 2 | – | read `GPIO_IN_REG`/`GPIO_IN1_REG`, pack bit k = raw level of input k, write to `s_ring`, detect late calls |
| `decode_task` ×2 (`ibc_decode0` on core 0, `ibc_decode1` on core 1) | 3 | 8192 | read the ring, feed the detectors of one half of the inputs (`DECODE_SPLIT`: 0–12 / 13–24), publish `s_output[]`, leave a snapshot per stream packet; task 0 also the diagnostics. Lowest priority, so game, stream and output stay responsive if decoding falls behind |
| `game_task` (game.c) | 6 | 6144 | game mode: poll `s_output[]` every 10 ms, render LEDs, log events |
| `output_task` | 4 | 6144 | test mode: show `s_output[]` on the LEDs, send stream packets or print diagnostics |
| `stream_task` | 4 | 4096 | game mode (`IBC_GAME_STREAM`): watch UART0 for `IBC+STREAM`, send stream packets as A5 5D while requested |

### Data flow

| Object | Type | Writer → reader | Notes |
|--------|------|-----------------|-------|
| `s_ring[8192]`, `s_wr` | `uint32_t` | ISR → decode tasks, stream sender | power-of-two ring, release/acquire on `s_wr` |
| `s_timing_gaps` | counter | ISR → decode tasks | late ISR (> 5 sample periods since the last one) |
| `s_det[N_RX]` | `detector_t` | each decode task its own inputs | one detector per input |
| `s_output[N_RX]` | `volatile uint8_t` | decode tasks → game/output task | `DET_BLUE`, `DET_RED`, both or 0 |
| `s_snap[32]`, `s_done[2]` | `snapshot_t` | decode tasks → output_task / stream_task | per stream packet: detector output of both halves and the backlog; `stream_take()` joins them with the samples from the ring and skips packets that cannot be completed any more (gap in the sequence numbers) |
| `s_diagnostics` | queue of 1 `diagnostics_t` | decode task 0 → output_task | overwritten once per second |

### Functions

| Function | What it does |
|----------|--------------|
| `on_sample()` | ISR: sample all inputs, store one word, count timing gaps |
| `sampler_start()` | GPTimer at 1 MHz, alarm every `IBC_SAMPLE_US` with auto-reload |
| `leds_init()` | WS2812 strip on `IBC_LED_GPIO` through the RMT (10 MHz), `N_RX × IBC_LEDS_PER_RX` LEDs |
| `leds_show()` | test mode: colour every LED block from the detector output |
| `output_task()` | test mode consumer (see above) |
| `stream_task()`, `stream_encode()`, `stream_log_vprintf()` | game mode stream on request: request detection, A5 5C → A5 5D (edges), log lines in one piece through the UART driver while streaming |
| `stream_take()` | next complete stream packet (A5 5C) from the ring and the snapshots of both decode tasks |
| `decode_task()` | overrun/gap handling (reset the detectors of its inputs), per-sample `detector_feed()` for its inputs, snapshot at the end of every packet, 1 s diagnostics snapshot (task 0) |
| `app_main()` | configure the inputs (input only, optional pull-up), LEDs, queues, serial drivers (stream mode; UART0 driver and log hook for the game-mode stream), start game (and stream task) or output task, one decode task per core, then the sampling timer |

The sampling timer is started last, so no sample is taken before its
consumer exists.

## `detector.h` / `detector.c`

Public API:

```c
void    detector_reset(detector_t *d);
uint8_t detector_feed(detector_t *d, bool signal, uint32_t hold_samples);
```

Feed exactly one sample every `IBC_SAMPLE_US`; `signal` is `true` while
carrier is present (polarity already applied). The return value is the
colour to display now. The code is plain C11 without ESP-IDF dependencies, so
`tools/replay_detector.c` and `tools/simulate_detector.c` run the identical
code on a PC.

Internal structure, in call order:

| Function | Role (see receiver README section) |
|----------|------------------------------------|
| `detector_feed()` | per sample: raw statistics, quiet release, hold countdown and saturation freeze, 1 ms decimation, analysis every 10 ms, display decision incl. sticky colour (5, 6.6) |
| `raw_sample()` | run-length statistics for the diagnostics |
| `analyse()` | build prefix sums, collect candidates, single-colour confirmations, joint (purple) fits (6.1–6.5); pairs that cannot pass are skipped before testing (same result) |
| `collect()` / `positive_fit()` | ON evidence: phases where all three cores of an ID are covered (6.2) |
| `whole_fit()` / `off_region()` | OFF evidence over the whole window, for one template or the union of two (6.3) |
| `new_frame()` / `compatible_phase()` | phase tracking per ID (6.4) |
| `confirm()` | record a confirmed packet, set its hold, track the latest colour |
| `private_after()` | handoff protection: new private activity of the previous colour (6.5) |

Comments in `detector.c` name the recordings of the prototype board that
motivated each rule (not part of this repository). Check every change to
the detector against recordings of your own hardware with
`tools/replay_detector.c` (see [`../tools/README.md`](../tools/README.md)).

## `game.h` / `game.c`

`game_start(strip, inputs, field_count, leds_per_field)` starts the game
task and returns. The game reads the detector output per field
(`s_output[]` from `main.c`) and owns the LED strip.

| Part | Functions |
|------|-----------|
| LED helpers (only changed pixels are written; one refresh per frame) | `led_set_pixel`, `led_set_field_color`, `led_set_field_rainbow`, `led_transmit_if_changed` |
| Input | `game_read_inputs` (off / red / blue / purple per field; disabled fields read as off) |
| Round set-up | `game_randomize_board` (Fisher–Yates shuffle with `esp_random`), `game_prepare_round`, `game_start_new` |
| Rules | `game_solve_valid_pairs`, `game_try_complete_purple_challenge`, `game_maybe_start_purple_challenge`, rainbow handling in `game_task` |
| Timing | `game_start_timer`, `game_emit_timer_sync`, `game_log_completion_time` (`TIMER_EVENT` lines) |
| Effects | `game_play_start_effect` (green wave), `game_play_victory_effect` (rainbow) |
| Main loop | `game_task`: every `GAME_POLL_MS` read inputs, expire reveals, blink, check the purple timeout, detect new touches, apply rules, render |

A "touch" is a change of a field's input to a non-off colour, so holding a
finger on a field reveals it only once.
