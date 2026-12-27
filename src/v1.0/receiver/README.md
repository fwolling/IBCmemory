# IBC receiver (game board)

Firmware for the game board, an **ESP32-S3** with 25 receiver inputs (one per
field, 5 × 5) and a WS2812 LED strip. For every field it decides, from the
received carrier envelope, who is touching: nobody, the RED band, the BLUE
band, or both (PURPLE). The result drives a memory game, or, in test mode,
the LEDs directly plus a raw data stream for analysis.

* Code walkthrough: [`main/README.md`](main/README.md)
* Host tools (live plot, replay, simulation): [`tools/README.md`](tools/README.md)
* Recordings: [`rec/README.md`](rec/README.md)
* Shared configuration: [`../common/README.md`](../common/README.md)
* What the wristbands send: [`../transmitter/README.md`](../transmitter/README.md)

## Contents

1. [Hardware and pins](#1-hardware-and-pins)
2. [Build, flash, operating modes](#2-build-flash-operating-modes)
3. [Real-time architecture](#3-real-time-architecture)
4. [What the receiver input looks like](#4-what-the-receiver-input-looks-like)
5. [Sampling and decimation](#5-sampling-and-decimation)
6. [The detector](#6-the-detector)
7. [Performance](#7-performance)
8. [Why the pause must be ≥ 40 ms](#8-why-the-pause-must-be--40-ms)
9. [Serial output and diagnostics](#9-serial-output-and-diagnostics)
10. [The memory game](#10-the-memory-game)
11. [Known limitations and open points](#11-known-limitations-and-open-points)
12. [Configuration reference](#12-configuration-reference)
13. [Protocol history: 20 ms (v1) and 10 ms bursts](#13-protocol-history-20-ms-v1-and-10-ms-bursts)

## 1. Hardware and pins

Every field has its own electrode and analog front-end (not part of this
repository). The firmware expects one digital signal per field:

| Property | Expected | Setting |
|----------|----------|---------|
| Logic level | 3.3 V CMOS | – |
| Polarity | **LOW while carrier is present** | `IBC_RX_ACTIVE_LOW 1` |
| Pull-up | external (front-end drives the line), internal pull-up optional | `IBC_RX_PULLUP 0` |
| Content | carrier envelope: LOW during a 125 kHz burst, HIGH otherwise | – |

The input is therefore already demodulated. The firmware never sees the
125 kHz carrier itself, only the on/off envelope.

Field numbers and GPIOs (`IBC_RX_GPIO_LIST`, row by row, 5 fields per row).
The order of the list is also the order of the LED blocks on the strip:

| Row | Field 1 | Field 2 | Field 3 | Field 4 | Field 5 |
|-----|---------|---------|---------|---------|---------|
| 1 (fields 1–5)   | GPIO 5  | GPIO 4  | GPIO 42 | GPIO 2  | GPIO 1  |
| 2 (fields 6–10)  | GPIO 16 | GPIO 17 | GPIO 18 | GPIO 21 | GPIO 39 |
| 3 (fields 11–15) | GPIO 13 | GPIO 45 | GPIO 38 | GPIO 41 | GPIO 40 |
| 4 (fields 16–20) | GPIO 10 | GPIO 9  | GPIO 8  | GPIO 7  | GPIO 6  |
| 5 (fields 21–25) | GPIO 11 | GPIO 12 | GPIO 46 | GPIO 14 | GPIO 15 |

| Output / control | GPIO | Setting |
|--------|------|---------|
| WS2812 LED strip (GRB), 11 LEDs per field, 275 in total | 47 | `IBC_LED_GPIO`, `IBC_LEDS_PER_RX` |
| Mode button to GND (internal pull-up), game only, see section 10 | 3 | `GAME_BUTTON_GPIO` |

Free GPIOs for extensions: GPIO 3 is the only one without side effects. GPIO 0
is the BOOT button (held during reset = download mode), GPIO 19/20 are the
native USB port, GPIO 43/44 the UART used for flashing and the log, GPIO 48
drives the on-board RGB LED of some DevKitC-1 versions, GPIO 35–37 are used
by the PSRAM of modules with octal PSRAM.

Up to 32 inputs are supported (`main.c` packs one sample of all inputs into
a 32-bit word).

## 2. Build, flash, operating modes

Requires ESP-IDF 5.5 or newer (tested with 5.5.3). The target (`esp32s3`),
240 MHz CPU clock, `-O2` optimisation and an IRAM-resident, cache-safe
GPTimer ISR are set in `sdkconfig.defaults`. The `espressif/led_strip`
component (3.0.1) is fetched automatically (`main/idf_component.yml`,
`dependencies.lock`).

```sh
cd receiver
idf.py -p PORT build flash monitor
```

Three operating modes, selected in `common/ibc_config.h`:

| `IBC_GAME_MODE` | `IBC_RX_BINARY_STREAM` | What runs | Serial output |
|-----------------|------------------------|-----------|---------------|
| 1 (default) | 0 (forced) | memory game drives the LEDs | game log incl. `TIMER_EVENT` lines, 115200 baud; while `tools/plot_live.py` runs also the signal stream (A5/5D) |
| 0 | 1 (default in test mode) | LEDs show the detection per field | binary A5/5C stream at 460800 baud for `tools/plot_live.py` |
| 0 | 0 | LEDs show the detection per field | one diagnostic line per field and second, 115200 baud |

Game mode with the always-on test-mode stream is rejected at compile time
(`#error`); game mode has its own stream on request (`IBC_GAME_STREAM`,
section 9).

In test mode the LEDs of a field show red, blue, or red + blue (purple) at
brightness `IBC_LED_LEVEL`.

## 3. Real-time architecture

```mermaid
flowchart LR
    T[GPTimer<br/>1 MHz, alarm every 200 µs] --> ISR
    subgraph ISR[on_sample, IRAM, priority 2]
        RD[read GPIO_IN_REG + GPIO_IN1_REG] --> PK[pack bit k = input k]
    end
    PK --> RING[(ring buffer<br/>8192 × 32 bit<br/>1.64 s)]
    RING --> DEC
    subgraph DEC[decode_task, priority 10]
        F[detector_feed × 25] --> OUT[s_output per field]
    end
    OUT --> GAME[game task, priority 6<br/>polls every 10 ms]
    OUT --> OT[output_task, priority 4<br/>test mode]
    GAME --> LED[WS2812 via RMT]
    OT --> LED
    DEC -. 100-sample packets .-> OT
    OT -. A5/5C stream .-> UART[UART0 + USB-Serial-JTAG]
```

**Sampling by timer polling, not by edge interrupts.** A GPTimer fires every
`IBC_SAMPLE_US` (200 µs at 5 kHz). The ISR reads the two GPIO input
registers back to back, so **all 25 inputs are sampled practically at the
same instant**, and packs them into one 32-bit word. Polling gives a fixed, known sample grid and
a constant CPU load that does not depend on the signal. Glitches, flutter
and saturation (section 4) cannot cause interrupt storms.

**Lock-free single-producer/single-consumer ring.** The ISR is the only
writer of `s_ring` and `s_wr` (store with release semantics); `decode_task`
is the only reader (load with acquire semantics). 8192 entries of 32 bits
(32 KiB) buffer 1.64 s at 5 kHz, so the decoder can fall behind for a while
(for example while a task with higher priority runs) without losing samples.

**Integrity of the time base.** The detectors measure time by counting
samples, so a lost or late sample would distort every duration. Two
mechanisms protect against this:

* **Late ISR.** The ISR compares `esp_timer_get_time()` with its previous
  call. If more than 5 sample periods have passed, it increments
  `s_timing_gaps`.
* **Overrun.** If the decoder backlog exceeds `RING_SIZE - 16` samples, the
  oldest data would be overwritten.

In both cases `decode_task` discards the backlog, **resets all detectors**
and clears all outputs. It never decodes across a gap. The counters appear
in the diagnostics (`timing_resets`, `lateISR`, `overruns`), and the binary
stream reports the largest backlog per packet (`lag`).

**Decoding.** `decode_task` takes one word at a time and calls
`detector_feed()` for each of the 25 inputs, after applying the input
polarity. Each input has its own independent `detector_t` (1668 bytes, about
42 KB for all 25). The template fit runs inside `detector_feed()` once
every 10 ms of signal per input, in the task, never in the ISR.

**Consumers.** `s_output[k]` holds the current display colour of field `k`
(`DET_BLUE`, `DET_RED`, both, or 0). The game task polls it every
`GAME_POLL_MS` (10 ms). In test mode `output_task` refreshes the LEDs when
anything changes and sends the stream or the diagnostics.

## 4. What the receiver input looks like

All plots in this section come from real recordings in [`rec/`](rec/README.md)
(5 kHz samples, already inverted so that "ON" = carrier present). They were
made with **protocol v1 (20 ms bursts and gaps, 60–70 ms pause)**; there are
no recordings of the current 10 ms protocol yet (section 13). The front-end
effects below are absolute times, so with 10 ms bursts they are relatively
twice as large.

![Recorded RED and BLUE packets](../docs/figures/rx_packets.png)

Clean packets look exactly like the transmitted envelope, with one
systematic difference: **every burst is longer**. The front-end keeps
reporting carrier for a short time after the carrier stops (a decay or
hold time in the analog detection). Over all v1 recordings:

![ON and OFF run lengths](../docs/figures/rx_pulse_widths.png)

* **Bursts** (nominal 20 ms in v1): median **22.0 ms**, interquartile range
  21.2–23.0 ms (7840 bursts). The rising edge is accurate; the falling edge
  comes about 1–3 ms late.
* **Gaps** shrink by the same amount: 20 ms gaps appear as 17–19 ms,
  60 ms gaps (gap + empty slot) as 56–59 ms, and the pause between packets
  as 78–88 ms instead of 80–90 ms.
* **Short pulses** below 12 ms: noise spikes of a few milliseconds and a
  distinct cluster around 9 ms. Many of these appear on inputs that are not
  being touched, often at the same moment on two inputs, which suggests
  coupling on the board rather than a wristband signal.

The detector tolerates these with explicit limits instead of guessing
(section 6). Under firm contact the front-end shows three further effects:

![Tail and echo, saturation, flutter](../docs/figures/rx_artifacts.png)

* **Echo:** a short carrier pulse shortly after a packet. In 3284 packet
  ends of nine single-colour v1 recordings, 15 % are followed by a 3–15 ms
  pulse (median 3.6 ms, 90 % below 9 ms, 70 % within 20 ms after the last
  burst); the comments in
  `detector.c` describe 8–11 ms echoes about 30 ms after the packet in
  `rec/all25_red.bin`.
* **Saturation:** after a valid packet the output stays at "carrier" for
  hundreds of milliseconds up to several seconds. Nothing can be decoded
  during that time.
* **Flutter:** carrier chopped into 10–40 ms pieces separated by dropouts
  of 0.1–2 ms.

The comments in `main/detector.c` name the recordings in which each effect
was observed.

## 5. Sampling and decimation

![Sampling and 1 ms decimation](../docs/figures/rx_sampling.png)

**Why 5 kHz is enough.** The input is a binary envelope whose shortest
nominal feature is 10 ms, so this is not a Nyquist problem. The sample rate
only sets the **time quantisation** of the edges: 200 µs at 5 kHz, so every
10 ms burst is about 50 samples. That is fine compared with the 1–3 ms of
burst stretch the front-end adds anyway. `IBC_SAMPLE_HZ` accepts 2000, 5000
and 10000; the sample period must divide 1 ms.

**Decimation to a 1 ms grid.** The detector works on milliseconds.
`detector_feed()` counts how many of the samples in each millisecond carry
carrier and stores **1 if at least half** of them do (at 5 kHz: at least 3 of
5). This 1 ms boxcar followed by a threshold

* removes isolated glitches shorter than half a millisecond,
* places every edge on the 1 ms grid with at most ±0.5 ms error, and
* reduces the analysis input to 500 bits for 500 ms of signal.

All detector tolerances (`IBC_DET_*`) are in milliseconds and do not depend
on the sample rate.

## 6. The detector

`main/detector.c` is a **template-matching detector with explicit
tolerances**. It knows exactly what a RED and a BLUE packet look like
(`IBC_BURST_START_MS` / `IBC_BURST_END_MS`). It searches the recent signal
history for positions (phases) where a template fits, and it only accepts a
fit if the whole observed region agrees: carrier where the template has
bursts **and** quiet where it has gaps. There is no time-scale estimation
and no attempt to repair unknown waveforms. Anything that does not fit is
rejected.

### 6.1 History and analysis schedule

| Item | Value |
|------|-------|
| History | `DET_HISTORY_MS` = max(`IBC_EVIDENCE_WINDOW_MS`, 2 packets + 40 ms) = **500 ms** of 1 ms bits, ring buffer |
| Analysis | every `IBC_DET_ANALYSE_MS` = **10 ms** of signal |
| Prefix sums | rebuilt at every analysis, so the number of ON ms in any interval costs O(1) |
| Skipped | before 79 ms of signal, if the history is all ON or all OFF, and during saturation (carrier continuously ON for ≥ 76 ms) |

### 6.2 ON evidence: candidate phases

For each ID and every phase `s` on the 1 ms grid (419 phases in a 500 ms
history), `positive_fit()` measures the **core** of each of the three bursts:
the nominal burst shrunk by `IBC_DET_EDGE_MS` = 1 ms on both sides. The
coverage is the share of ON milliseconds in a core.

| Fit class | Condition (every core) | Used for |
|-----------|------------------------|----------|
| weak | ≥ `IBC_DET_WEAK_COVER_PCT` = 50 % | single colour only, with extra gap rules |
| strict | data core ≥ 80 %, marker cores ≥ 80 % (95 % if marker ≠ data length) | single colour and purple |

Weak fits exist because weak contact shrinks bursts (measured on
2026-11-18: 20 ms bursts arriving as 14–16 ms, 10 ms bursts as 5.8–9 ms).
RED and BLUE cores never overlap at the same phase,
so a half-covered core is still informative for a *single* ID. Up to
`IBC_DET_CANDIDATES` = 64 phases per ID are kept, oldest first (see
section 11).

### 6.3 OFF evidence: the whole-signal check

![Template fit on a recorded RED packet](../docs/figures/rx_template_fit.png)

(The figure shows a recorded v1 packet with the v1 template; the tolerances
are the same in milliseconds for the 10 ms protocol.)

`whole_fit()` checks the whole window around a candidate,
`[s − EDGE − GUARD, s + 70 + TAIL + EDGE + GUARD]` (70 ms = `IBC_SIGNAL_MS`). It divides the window
into regions where carrier is **allowed** and regions that must be **OFF**:

* **ON allowed:** every burst widened by 1 ms at the start (edge) and at the
  end by the edge plus a tail: `IBC_DET_INTERNAL_TAIL_MS` = 2 ms for the
  first two bursts, `IBC_DET_TAIL_MS` = 6 ms for the last one. This absorbs
  the front-end stretch from section 4.
* **Internal gaps** must be convincingly quiet:
  * at least one third of every gap is OFF (rejects flutter that fills a gap),
  * no ON run inside a gap is longer than `IBC_DET_MAX_ECHO_MS` = 6 ms
    (short echo spikes are tolerated, a misplaced burst is not),
  * weak fits allow at most `IBC_DET_WEAK_GAP_ON_MS` = 2 ms of carrier per gap,
  * overall at least 4 ms of OFF evidence, at least 2 ms quiet, and at least
    half of the OFF evidence quiet.
* **Leading edge** (`IBC_DET_GUARD_MS` = 2 ms before the packet): quiet. For
  single-ID fits one ON run that runs straight into the first burst is also
  accepted, because saturation can merge with the next packet.
* **Trailing edge:** at most 1 ms of carrier.

A RED packet fits the RED template with 100 % core coverage. The BLUE
template at the same phase covers the BLUE data core at 0 % and produces no
candidate at all. A permanent carrier can never pass, because it has no OFF
evidence.

### 6.4 Confirming a single colour

A candidate that passes `whole_fit()` becomes a **confirmed packet** of
that ID if it is consistent with the ID's phase history
(`new_frame()` / `compatible_phase()`):

* It is the same packet as the last confirmed one (start within ±6 ms;
  edge uncertainty), so nothing new is counted, or
* it starts a whole number of packet periods later:
  `n · (IBC_MIN_PERIOD_MS − 4) ≤ Δ ≤ n · (IBC_MAX_PERIOD_MS + 4)` for
  n = 1…4. This rules out relabelling a packet's own data or end burst as a
  new packet start.
* After the evidence window (500 ms) without a confirmation, the phase
  expires and any phase is accepted again.

**Echo shadow** (weak fits only): a weak single fit may not start inside the
other ID's last confirmed packet or within 60 ms after it. Echoes after a
RED packet together with the next RED bursts could otherwise spell a weak
BLUE. According to the replay noted in `detector.c`, this rule removed
1.2 s of false blue from `rec/all25_red.bin` without losses elsewhere.

A confirmed packet sets the **hold** of its ID to `IBC_DISPLAY_HOLD_MS`
(600 ms), counted from the end of the packet.

### 6.5 Purple: the joint fit

With both bands on one field the input is the OR of two packet trains at an
arbitrary offset (transmitter README, section 7). For every pair of
**strict** candidates (BLUE at `sb`, RED at `sr`):

1. Both phases must be compatible with their ID's phase history.
2. The two packets must really overlap: `|sb − sr| ≤ 70 − 10 = 60 ms`
   (`IBC_SIGNAL_MS − IBC_DATA_MS`). A sequential handoff (RED leaves, BLUE
   arrives) is not joint evidence. Because the packet period is at most
   130 ms, a band has a packet within ±65 ms of the other band's packet;
   offsets of 61–65 ms are skipped until the random pauses move the bands.
3. `whole_fit()` on the **union** of both templates. The OFF regions are
   only checked where neither band's previous or next packet can be, given
   the whole allowed pause range.
4. **Freshness:** at least one of the two packets must be new since the last
   accepted pair, so the same observation never counts twice.

**Handoff protection.** When a colour changes (for example a RED player
releases and a BLUE player touches the same field), the end of the old
packet train and the start of the new one can form one apparent joint
packet. Therefore, if a single colour was shown just before, the first joint
observation is only *pending*. Purple is confirmed only when the
**previous** colour shows new private activity: at least 8 ms of ON in its
own burst cores (with 10 ms bursts: one complete 8 ms core), at times when no packet of the other band (current,
previous or next, over the whole pause range) can be present
(`private_after()`). With `IBC_PAIR_CONFIRMATIONS = 2` both colours must
show this, which is safer and slower.

A confirmed pair confirms both single packets and sets the purple hold to
the smaller of the two single holds.

### 6.6 What is displayed

`detector_feed()` returns the colour to show **now**:

| Rule | Setting | Effect |
|------|---------|--------|
| Purple | `IBC_PURPLE_VOTE_COUNT` = 2, `IBC_PURPLE_VOTE_MS` = 800 | `DET_BLUE \| DET_RED` while a hold runs and EACH colour was confirmed at least twice within the last 800 ms (single packets or joint fits). With `IBC_PURPLE_VOTE_COUNT` = 0: while the joint hold runs (behaviour before 2026-11-23). See section 13 |
| Hold | `IBC_DISPLAY_HOLD_MS` = 600 | a colour stays for 600 ms after its last confirmed packet, so gaps of 2 lost packets are bridged |
| Latest colour | – | otherwise the ID whose confirmed packet ended last, as long as its hold runs |
| Sticky colour | `IBC_STICKY_COLOUR_MS` = 40 | if both single holds run, keep the colour that is shown, as long as it was confirmed within one max period + 40 ms. This prevents red/blue/red flicker while two bands are confirmed one by one before purple (replay noted in `detector.c`: 23 → 2 red↔blue changes in `rec/all25_purple2.bin`). |
| Quiet release | `IBC_QUIET_RELEASE_MS` = 250 | no carrier sample at all for 250 ms clears all holds at once. A touching band never leaves more than 60 ms without carrier (final gap + longest pause), so this clears much earlier than the 600 ms hold; the v1 replays showed no new dropouts |
| Saturation freeze | `IBC_SAT_*` | if ≥ 70 % of the last 60 ms carry carrier, the single-colour holds stop counting down, for at most 4 s per episode. Saturation is activity, but not new identity evidence: it never creates a colour, and purple always expires |

![Recorded touches, decoded](../docs/figures/rx_timeline.png)

Recordings of protocol v1, replayed with the current detector code
compiled for v1 timing. Top: one RED band. The colour appears with the
first complete packet and stays through irregular packets. Bottom: both bands on one field (a messy OR
of two packet trains). PURPLE appears after the joint fit and disappears
250 ms after the last carrier (quiet release).

## 7. Performance

**Simulation** with [`tools/simulate_detector.c`](tools/simulate_detector.c):
ideal OOK channel, bands sending exactly like the transmitter firmware at a
random phase, every burst stretched by 2 ms as measured, 2000 touches of 3 s
per scenario, real detector code, default configuration (10 ms protocol):

![Detection and release latency](../docs/figures/rx_latency.png)

| Scenario | Detected | Touch → colour, median / p90 / p99 / max | Release → off, median / max | Wrong colour |
|----------|----------|------------------------------------------|-----------------------------|--------------|
| RED | 100 % | 140 / 190 / 200 / 200 ms | 242 / 250 ms | 0 ms in 9000 s |
| BLUE | 100 % | 140 / 190 / 200 / 200 ms | 240 / 250 ms | 0 ms in 9000 s |
| PURPLE | 99.7 % | 210 / 910 / 2010 / 2940 ms | 250 / 250 ms | 0 ms in 9000 s |

(Single colours shown on the way to purple are expected and not counted as
wrong. "Detected" = colour shown within the 3 s touch. Without burst
stretch the single-colour numbers are within 10 ms of these; purple then
has median 270 ms, p90 1140 ms, and 99.2 % are detected.)

**Where the single-colour latency comes from.** A touch starts at a random
point of the band's packet cycle. The first complete packet starts on
average half a period (≈ 63 ms) later, at most one period (130 ms) later.
The packet takes 70 ms, the fit needs the tail and guard (≈ 9 ms) and runs
every 10 ms. A packet whose start marker is cut by a few ms at the start of
the touch still fits weakly. The sum is roughly 80–210 ms, which is what
the simulation shows.

**Purple takes longer, and has a long tail.** Two compatible strict
candidates must overlap, and the handoff protection may wait for renewed
private evidence of the colour shown first. With 10 ms bursts there is a
second effect: for some relative phases of the two bands (one band's
packet starting about 15–35 ms after the other's), bursts of *both* bands
together spell a complete packet of one ID at a wrong phase, for example
the previous RED end marker, the BLUE start marker and the RED start marker
form a BLUE packet. The detector confirms this single packet, anchors the
BLUE phase there, and then rejects the true pair as phase-incompatible
(section 6.4) until the anchor expires or the bands drift apart. In the
simulated trials that took longer than 1 s, about three quarters of the
analyses were blocked this way and one quarter by the handoff protection.
Relaxing both rules (no phase check for pairs, 7 ms private evidence)
brings purple to p99 370 ms in this ideal simulation, but with the echo
pulses measured in section 4 added to the simulated channel it raises the
false-purple time in single-colour touches more than tenfold, so the rules
were kept. See section 13.

**Release.** The quiet release clears the display 250 ms after the last
carrier sample. Since the last burst usually ends a little before the
finger leaves, the simulated release takes 190–250 ms.

## 8. Why the pause must be ≥ 40 ms

![Aliasing check](../docs/figures/rx_alias.png)

For a fixed pause `p`, two consecutive packets of one band are 80 + p ms
apart. The plot shows, for every `p`, the best coverage of the **other** ID's
three ON cores that a train of one ID can produce at any phase (bursts
stretched by 2 ms, both directions RED↔BLUE).

* At **p ≈ 16–24 ms** (period ≈ 100 ms) the coverage is 100 %. For example
  the end marker, the next start marker and the next data burst of RED land
  exactly on the three BLUE bursts, and the gaps are quiet as well. A RED
  band would *be* a BLUE band. No detector can separate this. In general
  this happens at a pause of one data slot (`IBC_DATA_MS + IBC_GAP_MS`).
* At **p ≈ 0–4 ms** the same happens with other bursts.
* From **p = 40 ms** on, at every phase at least one core of the other ID
  stays completely empty. In the configured range **40–50 ms** a single band therefore
  cannot alias. The simulation confirms it: 0 ms of wrong colour.

Hence `IBC_PAUSE_MIN_MS ≥ IBC_SLOT_MS + 20` (40 ms with the default
timing, 60 ms with protocol v1), enforced by a `_Static_assert`. The design
rule "pause ≥ half a frame" gives the same 40 ms.

This check covers one band. Two bands on one field can still combine into
a wrong-phase packet of one ID (section 7); that does not create a wrong
colour, but it delays purple.

## 9. Serial output and diagnostics

### Game mode (default)

ESP-IDF log lines at 115200 baud on UART0 and USB-Serial-JTAG, for example:

```
I (…) game: Round layout: 10 BLUE, 12 RED, 0 PURPLE, 2 RAINBOW
I (…) game: TIMER_EVENT:RESET
I (…) game: REVEAL touch on row 2 module 2
I (…) game: TIMER_EVENT:START
I (…) game: TIMER_EVENT:SYNC:1000
I (…) game: Pair solved: row 1 module 3 and row 4 module 3
I (…) game: TIMER_EVENT:FINISH:93512
```

Fields are named by their position on the board, "row R module M" (both
counted from 1). The boot log lists every input once, for example
`Row 5 module 3 (field 23) = GPIO13`. The field number is the position in
`IBC_RX_GPIO_LIST` (used by `GAME_DISABLED_FIELD_MASK`); it is not the net
name `IBC_n` of the main PCB schematic, whose numbering differs.

The `TIMER_EVENT` lines (`RESET`, `START`, `SYNC:<ms>` every second,
`FINISH:<ms>`) let an external display show the game time.

### Test mode, text (`IBC_GAME_MODE 0`, `IBC_RX_BINARY_STREAM 0`)

Once per second, one line per input:

```
I (…) IBC_RX: Row 1 module 1 GPIO5 raw=HIGH signal=0 ON=…% edges=… ONmin/max=…/…us OFFmin/max=…/…us run=…us shortON/OFF=…/… frames B/R=…/… pairs=…
I (…) IBC_RX: overruns=… timing_resets=… lateISR=… plot_drops=…
```

| Field | Meaning |
|-------|---------|
| `raw`, `signal` | current pin level and decoded carrier state |
| `ON` | share of samples with carrier in the last second |
| `edges` | level changes in the last second |
| `ONmin/max`, `OFFmin/max` | shortest/longest ON and OFF runs since reset |
| `run` | length of the current run |
| `shortON/OFF` | runs shorter than 5 ms since reset |
| `frames B/R`, `pairs` | confirmed packets and purple pairs since reset |
| `overruns`, `timing_resets`, `lateISR` | ring overruns, detector resets, late sampling interrupts |
| `plot_drops` | binary stream packets that could not be queued or sent |

### Test mode, binary stream (`IBC_GAME_MODE 0`, default)

Logging is switched off. UART0 and USB-Serial-JTAG carry a stream of
fixed-size packets at `IBC_STREAM_BAUD` (460800), one per 100 samples
(20 ms at 5 kHz):

| Offset | Size | Content |
|--------|------|---------|
| 0 | 2 | magic `A5 5C` |
| 2 | 1 | sequence number (wraps at 256), used to detect lost packets |
| 3 | 1 | samples per packet (100) |
| 4 | 1 | number of inputs N |
| 5 | 1 | decoder backlog `lag`: largest backlog during this packet in 10 ms units, 255 = 2.55 s or more |
| 6 | ceil(N/4) | detector output, 2 bits per input, little endian: 0 off, 1 blue, 2 red, 3 purple |
| 6 + ceil(N/4) | 100 × ceil(N/8) | raw samples, bit k = **raw pin level** of input k (not inverted), little endian |

With 25 inputs a packet is 6 + 7 + 400 = 413 bytes every 20 ms, about
20.7 kB/s (165 kbit/s at 460800 baud, about 45 % of the UART capacity
including start and stop bits). The stream is best effort: if the host
does not read, packets are dropped (`plot_drops`), but sampling and
detection are not affected.

Record and view it with [`tools/plot_live.py`](tools/README.md), and replay
recordings bit-exactly through the detector with
[`tools/replay_detector.c`](tools/README.md).

### Game mode, stream on request (`IBC_GAME_STREAM 1`, default)

In the game and in the colour display the same signal stream is available
on UART0, without switching to test mode. The receiver sends it only while
the host keeps sending the text `IBC+STREAM` (`tools/plot_live.py` does so
every 0.5 s). It stops 2 s after the last request. Without requests,
the serial output is plain log text as before (monitor, timer display).

- **Baud rate.** The stream uses the console baud rate (115200). Log lines
  continue between the packets. While the stream is on, each log line is
  written in one piece through the UART driver, so it never lands inside a
  packet. The lines `Signal stream on` / `Signal stream off` mark the
  switch. While the stream is on, log lines go to UART0 only, not to
  USB-Serial-JTAG.
- **Packet format.** To fit 115200 baud a packet carries only the edges of
  the raw signal:

  | Offset | Size | Content |
  |--------|------|---------|
  | 0 | 2 | magic `A5 5D` |
  | 2 | 4 | sequence number, 100, N, `lag` (as A5 5C) |
  | 6 | ceil(N/4) | detector output (as A5 5C) |
  | 6 + ceil(N/4) | ceil(N/8) | raw levels of sample 0 |
  | … | 2 | number of edges E |
  | … | 2 E | one edge each: bits 0–6 sample (1–99) where the level changes, bits 7–11 input |
  | … | 1 | checksum: sum of all previous bytes of the packet, mod 256 |

  All values are little endian. A packet with more edges than fit in the
  size of an A5 5C packet is sent as A5 5C.
- **Data rate.** The 10 ms recordings in `rec/` need 1.1–1.4 kB/s, about
  10–12 % of 115200 baud.
- **Dropped packets.** If the UART falls behind, packets are dropped
  rather than delaying log lines (the host sees gaps in the sequence
  numbers).

The encoding was checked by encoding every packet of the 10 ms recordings
with the firmware function and decoding it with `plot_live.py` and
`replay_detector.c`: identical samples, detector outputs and replay
results.

## 10. The memory game

`main/game.c` (only with `IBC_GAME_MODE 1`). The rules follow an earlier
version of the game that used NFC chips. Here a touch with a wristband
replaces placing a chip.

* **Board.** Every round the cards are shuffled onto the active fields:
  `GAME_RED_FIELD_COUNT` red, `GAME_BLUE_FIELD_COUNT` blue,
  `GAME_RAINBOW_FIELD_COUNT` rainbow fields. Remaining active fields stay
  empty. Fields in `GAME_DISABLED_FIELD_MASK` stay dark and are never needed.
* **Start.** A green wave runs over the board row by row. The game timer
  starts with the first reveal.
* **Reveal.** Touching a hidden field (any colour) shows its card for
  500 ms.
* **Pairs.** A pair is solved when **two unsolved fields of the same colour
  are touched at the same time with the matching band**: a red pair by the
  RED player with both hands, a blue pair by the BLUE player. Solved fields
  stay lit. "At the same time" means that the two touches overlap; the game
  sees a touch from the raw carrier (bit `GAME_INPUT_CARRIER`, set by
  `main.c`), before the colour is decoded. A field counts for a red pair
  while the RED band is *present*, i.e. the detector holds RED (bit
  `GAME_INPUT_RED_HELD`; blue likewise), whatever single colour it
  displays: with both players close together the other band couples in and
  the displayed colour flips between red, blue and purple
  (`rec/all25_10ms_red2.bin`, red band, blue player next to the board:
  RED displayed 74 % of the touch time, RED held 98 %). This presence may
  have ended up to `GAME_PAIR_WINDOW_MS` = 400 ms ago, so a field whose
  colour appears a little later, or drops out briefly, still counts. Carrier runs
  shorter than `GAME_TOUCH_MIN_MS` = 100 ms are ignored (crosstalk). Touching
  one field after the other with one hand does not overlap and does not log
  in; before 2026-11-25 it sometimes did, because a colour stays on for up to
  250 ms after release.
* **Rainbow.** A rainbow field reveals the whole board for 1.5 s when it
  detects both bands: at the same time (purple), or red and blue one after
  the other within `GAME_RAINBOW_WINDOW_MS` = 5 s (e.g. one player after the
  other). Each rainbow field works once per round.
* **Purple challenge.** After 4–6 and again after 16–18 solved fields
  (random thresholds), one unsolved red and one unsolved blue field turn
  purple and blink faster and faster (500 → 70 ms). Within 6 s both must be
  touched at the same time (overlapping touches, as for pairs) so that one
  field shows RED and the other BLUE, either way round: one player on each
  field, or both players on both fields (a field with both bands counts as
  either colour). Both fields are then solved together. If the time runs
  out, the board is reshuffled and the timer continues. (Until 2026-11-27
  both fields had to read purple.)
* **Victory.** When all red, blue and purple fields are solved, the game
  time is logged and a rainbow animation runs. Press the mode button
  briefly (or reset the board) for a new game.

**Mode button** (`GAME_BUTTON_GPIO` = 3, push button to GND, internal
pull-up; -1 = no button). After power-on the board runs the game.

| Action | In the game | In the colour display |
|---|---|---|
| short press (< 1 s) | new game (new board, `TIMER_EVENT:RESET`, green wave) | nothing |
| hold for 5 s | switch to the colour display: yellow wave, `TIMER_EVENT:RESET` | switch back to the game: new game, green wave |

The colour display shows on every field the colour its detector reports
(red, blue, purple), like test mode. In both, the game and the colour
display, `tools/plot_live.py` can show the signals (stream on request,
section 9). The switch happens after 5 s while the button is still held. Releasing a press
of 1–5 s does nothing.

All numbers are `GAME_*` settings in `common/ibc_config.h`.

## 11. Known limitations and open points

* **Candidate cap.** `collect()` keeps at most 64 phases per ID, scanning
  from the oldest phase. In long saturated or noisy stretches more phases
  fit, and the newest ones are dropped. In the current-protocol recordings
  this happens in 0–13 % of the candidate searches, depending on the
  recording (measured with an instrumented replay). Raising the cap changes the replay results
  of several recordings slightly, in both directions (some false colours
  disappear, some purple time is lost). It is a tuning question, not a
  clear bug, and was left unchanged. The cap also bounds the CPU time of
  the pair search (≤ 64 × 64 strict pairs per analysis).
* **Strapping pins.** GPIO 45 (field 12) and GPIO 46 (field 23) are
  strapping pins of the ESP32-S3. External levels on them during reset can
  change the boot configuration. On the prototype board field 23 does not
  work and is disabled in the game (`GAME_DISABLED_FIELD_MASK`). Some
  recordings also show input 11 (GPIO 13) stuck at "carrier".
* **Two carriers on one field.** Both bands use the same nominal 125 kHz.
  At the front-end their sum can beat at the small frequency difference of
  the two oscillators. The detector does not rely on the carrier, only on
  the envelope, and rejects waveforms that do not fit (for example partially
  cancelled bursts). Separating two bands by carrier frequency would be a
  hardware change.
* **Analog front-end.** Its schematic is not part of this repository. The
  burst stretch, echo, saturation and flutter described in section 4 are
  properties of the prototype front-end. The detector tolerances in
  `common/ibc_config.h` section 6 are tuned to it, with protocol v1 (20 ms
  bursts), and should be re-checked with recordings
  (`tools/plot_live.py --save`, `tools/replay_detector.c`) for the 10 ms
  protocol and on new hardware (section 13).

## 12. Configuration reference

Receiver settings in [`common/ibc_config.h`](../common/ibc_config.h). The
packet timing (section 1 of the file) is shared with the transmitter.

| Setting | Default | Effect |
|---------|---------|--------|
| `IBC_SAMPLE_HZ` | 5000 | sampling rate per input: 2000, 5000 or 10000 |
| `IBC_EVIDENCE_WINDOW_MS` | 500 | signal history considered by the detector |
| `IBC_DISPLAY_HOLD_MS` | 600 | display time after the last confirmed packet |
| `IBC_QUIET_RELEASE_MS` | 250 | clear after this long without any carrier (0 = off) |
| `IBC_STICKY_COLOUR_MS` | 40 | anti-flicker before purple (0 = off) |
| `IBC_PAIR_CONFIRMATIONS` | 1 | 2 = both colours must re-confirm before purple |
| `IBC_PURPLE_VOTE_COUNT` | 2 | purple needs this many confirmations of each colour (0 = joint fits only) |
| `IBC_PURPLE_VOTE_MS` | 800 | time window for the purple vote |
| `IBC_GAME_MODE` | 1 | 1 = game, 0 = test mode |
| `IBC_RX_BINARY_STREAM` | `!IBC_GAME_MODE` | test mode: 1 = binary stream, 0 = text |
| `IBC_STREAM_BAUD` | 460800 | baud rate of the binary stream |
| `IBC_GAME_STREAM` | 1 | game mode: signal stream while `tools/plot_live.py` asks for it (0 = never) |
| `IBC_RX_GPIO_LIST` | 25 GPIOs | inputs in field order (max 32) |
| `IBC_RX_ACTIVE_LOW` | 1 | input polarity |
| `IBC_RX_PULLUP` | 0 | internal pull-ups |
| `IBC_LED_GPIO`, `IBC_LEDS_PER_RX`, `IBC_LED_LEVEL` | 47, 11, 64 | LED strip |
| `IBC_DET_*` | see file | detector tolerances, section 6 above |
| `IBC_SAT_*` | 4000 / 60 / 70 | saturation freeze: max ms, window ms, dense % |
| `GAME_*` | see file | memory game |

## 13. Protocol history: 20 ms (v1) and 10 ms bursts

Until 2026-11-23 the protocol used 20 ms bursts and gaps with a 60–70 ms
pause ("v1"). The random pause should be at least half a packet long. With
20 ms bursts that means a pause of at least 80 ms and a period of at least
240 ms, which makes it hard to show a colour within 500–600 ms. The
default is therefore now 10 ms everywhere, with a 40–50 ms pause.

| | v1 (until 2026-11-23) | current |
|---|---|---|
| Burst / gap | 20 / 20 ms | 10 / 10 ms |
| Frame / period | 160 / 220–230 ms | 80 / 120–130 ms |
| Random pause | 60–70 ms (< half a frame) | 40–50 ms (≥ half a frame) |
| Packets per second | ≈ 4.4 | ≈ 8 |
| RED / BLUE, simulated median / max | 250 / 370 ms | 140 / 200 ms |
| PURPLE, simulated median / p90 / p99 | 320 / 560 / 880 ms | 210 / 910 / 2010 ms |
| Recorded touches, first colour | median 249 ms, p90 334 ms (466 touches) | see "First 10 ms recordings" below |

(Simulations: `tools/simulate 2000 2 1`, 2 ms burst stretch. The v1 row of
the recorded touches counts every first carrier burst after ≥ 1 s without
carrier, replayed with the detector compiled for v1.)

**What is not verified yet.** Everything about the 10 ms protocol is
simulated; the receiver hardware has only been recorded with v1. The
detector code is unchanged, and all its tolerances are absolute times that
were tuned on v1 recordings. With 10 ms bursts the front-end effects of
section 4 become relatively twice as large:

* **Echo pulses** of 7 ms or more (about 2 % of the v1 packet ends) can
  cover a complete 8 ms core of a 10 ms burst, so an echo can now form a
  *strict* fit, which the echo shadow (section 6.4) does not suppress. In
  a one-off simulation that adds the measured echo pulses to the channel,
  the wrong-colour time was about twice that of v1 for RED touches
  (≈ 0.4 % vs 0.2 % of the simulated time) and much higher for BLUE
  touches (≈ 0.14 % vs < 0.01 %), including some false purple, which v1
  did not show.
* **Weak contact** shrinks 10 ms bursts to 5.8–9 ms (measured with an
  earlier protocol); the weak fit needs 4 of 8 core milliseconds.
* **Flutter** pieces (10–40 ms) are now as long as a burst or longer.
* **Purple** has a long latency tail (section 7).

Before relying on the 10 ms protocol, record all fields with both bands
(`tools/plot_live.py --save`): single colours, purple and handoffs. Then
check the burst stretch and the echo statistics, and re-tune
`common/ibc_config.h` section 6, `ECHO_SHADOW_MS` and the private-evidence
threshold in `detector.c`. The quiet release could probably be shorter,
because a touching band now leaves at most 60 ms without carrier (90 ms
in v1). To go back to v1, set `IBC_MARKER_MS`, `IBC_DATA_MS` and
`IBC_GAP_MS` to 20 and the pause to 60–70 ms in `common/ibc_config.h`,
and reflash all wristbands and the receiver.

**First 10 ms recordings (2026-11-23).** `rec/all25_10ms_*.bin` were
recorded with the 10 ms protocol (replay them with the default build, not
the v1 flags): `tapseq` = BLUE band, all fields one after another;
`tapcheck` = BLUE band, unstructured, several fields at once near the end;
`red` = RED band, short taps on all fields; `purple` = both bands (one
person, red left, blue right) on every field. Replayed with the current
detector:

* Single colours are faster than with v1 (BLUE: first colour median
  80 ms, p90 170 ms in `tapseq`; v1 `all25_tap`: 254 / 304 ms) and drop out
  less while a field is held.
* The bursts arrive at full length: 88 % of the received pulses of
  touched fields are 9–12 ms long (`tapseq`, `red`). Purple from joint fits
  was still slow (median 0.56 s, p90 2.9 s; R1M1 alternated red/blue for
  6.7 s without purple): a joint fit must pass the phase, overlap,
  whole-signal and handoff checks for both bands at once, and most
  attempts fail there.
* Sporadic wrong colours appear with one band only, on the strongly
  saturating R1M1 and the noisy R1M5 and while many fields carry signal at
  once: an echo or a stretched burst completes the other colour's pattern.
  Example: a BLUE data and end burst plus the echo about 30 ms later form
  a RED packet (RED's end marker sits 30 ms after its data burst).
  Rejecting single fits whose bursts coincide with the other colour's
  confirmed packet and echo window was tried and removed nothing useful.

The purple vote (`IBC_PURPLE_VOTE_COUNT` = 2, `IBC_PURPLE_VOTE_MS` = 800)
replaces "one joint fit is enough". Replay, old → new:

| | 10 ms `purple` | false purple, 10 ms single-colour files | v1 files |
|---|---|---|---|
| purple reached (of 27 touches) | 23 → 25 | – | – |
| median / p75 / p90 time to purple | 556 / 1069 / 2912 → 465 / 599 / 1868 ms | – | purple median 0.4–0.5 → 0.6–0.7 s |
| false purple (s, summed over fields) | – | 1.4 → 0.8 (only `tapcheck`, several fields at once) | 0 → 0 |

The two touches without purple are no purple touches (R4M1 lost contact,
R5M1 picked up only the red forearm). With one vote, purple was faster
(median 0.26 s) but sporadic wrong singles became up to 7 s of false
purple per file. With `IBC_PURPLE_VOTE_COUNT` = 0 the replay output of all
34 recordings is bit-identical to the detector before the vote.

**Replaying v1 recordings.** All other files in `rec/` use v1. Compile the
host tools with the v1 timing, see [`tools/README.md`](tools/README.md).
