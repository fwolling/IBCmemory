# Transmitter (wristband)

Firmware for the wristband, an **ESP32-C6**. The band repeats one short
packet that identifies its colour (RED or BLUE). Every packet is sent as
on-off keyed (OOK) bursts of a 125 kHz carrier on one GPIO, which drives the
band's coupling electrode. The RMT peripheral times every edge and
generates the carrier in hardware. The CPU only prepares the next packet.

* Code walkthrough: [`main/README.md`](main/README.md)
* Shared configuration: [`../common/README.md`](../common/README.md)
* How the receiver decodes the signal: [`../receiver/README.md`](../receiver/README.md)

## Contents

1. [Hardware and pins](#1-hardware-and-pins)
2. [Build, flash, choose the colour](#2-build-flash-choose-the-colour)
3. [Packet format](#3-packet-format)
4. [Packet timing and the random pause](#4-packet-timing-and-the-random-pause)
5. [Signal generation with the RMT peripheral](#5-signal-generation-with-the-rmt-peripheral)
6. [Spectrum](#6-spectrum)
7. [Two bands on one field](#7-two-bands-on-one-field)
8. [Test mode: continuous carrier](#8-test-mode-continuous-carrier)
9. [Serial output](#9-serial-output)
10. [Configuration reference](#10-configuration-reference)

## 1. Hardware and pins

| Signal | GPIO | Setting in `common/ibc_config.h` |
|--------|------|----------------------------------|
| Carrier output to the electrode | 21 | `IBC_TX_GPIO` |
| Red team LED (lit on RED bands) | 0 | `IBC_RED_LED_GPIO` |
| Blue team LED (lit on BLUE bands) | 1 | `IBC_BLUE_LED_GPIO` |

The LED of the band's own colour is switched on at start-up and stays on,
so you can see at a glance how a band was flashed.

On the prototype, GPIO 21 drives an LC tank resonator (7.2 mH, 200 pF)
that boosts the 3.3 V carrier to about 12 V. The signal electrode touches
the skin, the ground electrode faces the environment (see the
[main README](../../../README.md); the schematics are not part of this
repository). The firmware only assumes that GPIO 21 driving a 125 kHz
square wave puts enough signal into the body for the receiver front-end.

## 2. Build, flash, choose the colour

Requires ESP-IDF 5.5 or newer (tested with 5.5.3). The target
(`esp32c6`) is set in `sdkconfig.defaults`.

```sh
cd transmitter
idf.py -B build_red  -DIBC_PLAYER_ID=1 -p PORT build flash monitor   # RED band
idf.py -B build_blue -DIBC_PLAYER_ID=0 -p PORT build flash monitor   # BLUE band
```

`IBC_PLAYER_ID` is passed to the compiler as `PLAYER_ID`
(`main/CMakeLists.txt`). Without it the firmware builds as **RED**.

> **Note:** CMake caches `IBC_PLAYER_ID` in the build directory. A later
> `idf.py build` *without* `-D…` keeps the old colour. Use one build
> directory per colour (as above) or pass the option every time.

`sdkconfig.defaults` also sets `CONFIG_FREERTOS_HZ=1000` and enables the
USB-Serial-JTAG console in addition to UART0.

## 3. Packet format

![Packet format](../docs/figures/tx_packet.png)

A packet has four logical slots and exactly **three** carrier bursts:

| Slot | Content | RED | BLUE |
|------|---------|-----|------|
| start marker | ON `IBC_MARKER_MS` + OFF `IBC_GAP_MS` | ON 0–10 ms | ON 0–10 ms |
| data slot 1 | "1" = ON `IBC_DATA_MS` + OFF `IBC_GAP_MS`, "0" = OFF for the whole slot | **1**: ON 20–30 ms | 0 |
| data slot 2 | same | 0 | **1**: ON 40–50 ms |
| end marker | ON `IBC_MARKER_MS` | ON 60–70 ms | ON 60–70 ms |
| final gap | OFF `IBC_GAP_MS` | 70–80 ms | 70–80 ms |
| random pause | OFF `IBC_PAUSE_MIN_MS`…`IBC_PAUSE_MAX_MS` | 40–50 ms | 40–50 ms |

The absolute burst positions are derived in
[`common/ibc_protocol.h`](../common/ibc_protocol.h)
(`IBC_BURST_START_MS` / `IBC_BURST_END_MS`). The same tables drive both the
transmitter and the receiver templates.

**Why this shape:**

* **Markers on both ends.** Every packet starts and ends with a burst at
  fixed positions, whatever the ID. The receiver gets two timing references
  per packet, and the total length (70 ms from the first to the last ON)
  is the same for both IDs.
* **One-hot data word (constant weight).** Each ID occupies exactly one data
  slot, so both IDs send the same carrier energy per packet (3 × 10 ms ON).
  Neither colour is easier to detect than the other. The duty cycle is
  30 ms / 120–130 ms ≈ 24 %.
* **Distance between the IDs.** RED and BLUE differ in both data slots:
  10 ms where one has carrier and the other must be quiet, twice per
  packet. The receiver checks both the ON and the OFF parts, so a RED packet
  never fits the BLUE template (see the template figure in the receiver
  README).
* **Superposition.** On the shared channel the two words combine by logical
  OR: `10 | 01 = 11`. A packet with both data slots occupied is neither RED
  nor BLUE. It is the signature of both bands at once, see
  [section 7](#7-two-bands-on-one-field).

## 4. Packet timing and the random pause

![Packet trains of two bands](../docs/figures/tx_packet_train.png)

After every packet, including its final 10 ms gap, the band waits an
**additional random pause**. The pause is drawn anew for every packet,
uniformly in 1 ms steps from `IBC_PAUSE_MIN_MS` to `IBC_PAUSE_MAX_MS`
(default 40–50 ms, `esp_random()`), so the packet period is uniform in
120–130 ms. The mean packet rate is 8 packets per second. The design rule
is a pause of at least half a frame (here 40 ms for the 80 ms frame).

An earlier version of the protocol used 20 ms bursts and gaps with a
60–70 ms pause (period 220–230 ms, "protocol v1"). A pause of half a frame
would have meant a period of at least 240 ms, too slow to show a colour
within 500–600 ms. The receiver README, section 13, compares both versions.

Why random:

* **Decorrelation.** Two bands with exactly equal periods would keep the
  same relative phase for as long as both touch. If that phase happened to
  be a hard case for the receiver, it would stay hard. With independent
  random pauses, the offset between the two bands changes by a random
  amount every period. The difference of two independent uniform 0–10 ms
  pauses gives a triangular step of ±10 ms, a random walk. Every hard
  phase is left again within a few packets.

Why at least 40 ms: at a pause of one data slot (20 ms), two consecutive
packets of one band line up exactly like a packet of the *other* band (RED
every 100 ms looks like BLUE). The pause must stay at least 20 ms above
that. The analysis is in the receiver README,
section [*Why the pause must be ≥ 40 ms*](../receiver/README.md#8-why-the-pause-must-be--40-ms).
`common/ibc_protocol.h` enforces this with a `_Static_assert`.

Longer pauses are safe for the decoder but cost reaction time: on average
the receiver waits half a period for the next complete packet.

## 5. Signal generation with the RMT peripheral

![Envelope and carrier](../docs/figures/tx_carrier.png)

The ESP32 RMT ("remote control") peripheral plays a list of
*symbols*. Each symbol has two halves, each a (level, duration) pair with a
15-bit duration (at most 32767 ticks). The transmitter uses it as a
hardware-timed envelope generator with a built-in carrier modulator:

| RMT setting | Value | Meaning |
|-------------|-------|---------|
| `resolution_hz` | 1 MHz | 1 tick = 1 µs, so every edge is placed with 1 µs resolution |
| carrier | 125 kHz, 50 % duty, `always_on = false` | the carrier is only output while the envelope level is 1 |
| `eot_level` | 0 | the pin idles LOW after a transmission |
| `mem_block_symbols` | 48 | RMT RAM per channel. Longer transmissions are refilled by the driver from the 128-symbol buffer `s_envelope` |
| encoder | copy encoder | the envelope is prepared as raw symbols in RAM |
| `trans_queue_depth` | 1 | one packet in flight at a time |

**Building a packet** (`ibc_build_frame`): the code walks through the
three bursts of the player's ID and appends constant-level segments:
gap, burst, gap, …, and finally the final gap *plus the random pause* as one
OFF segment. `ibc_append_segment` converts a segment into as many symbols
as needed:

* A segment of `T` µs needs `ceil(T / 65534)` symbols (two halves of at
  most 32767 ticks each).
* The ticks are distributed evenly over all halves, and the remainder is
  spread one tick at a time, so the total is exact to the microsecond.
* Both halves of a symbol carry the same level, so splitting never inserts
  an extra edge.

For the default RED packet this gives 6 symbols:
`ON 10 | OFF 10 | ON 10 | OFF 30 | ON 10 | OFF 50…60` (final gap + pause,
at most 65.5 ms per symbol).

**Sending loop** (`app_main`):

```
loop:
    pause = random 40..50 ms
    build packet + pause into s_envelope
    rmt_transmit()            # returns at once, hardware starts sending
    log one line              # runs while the packet is on air
    rmt_tx_wait_all_done()    # wait until packet AND pause are finished
```

Every edge inside a packet and the pause after it are timed by hardware
and do not depend on task scheduling or logging. The only software-timed
part is the short time between the end of one transmission and the start
of the next (wait returns, build, `rmt_transmit`). It slightly lengthens
every pause. This delay has not been measured, but it is expected to be
well below the 1 ms pause step and irrelevant for the receiver.

**Carrier.** During every ON segment the RMT modulates the output with a
125 kHz, 50 % square wave (period 8 µs). The receiver front-end only
detects whether the carrier is present. The carrier phase at a burst edge
and the exact edge shape are not used anywhere.

## 6. Spectrum

![Envelope spectrum and carrier harmonics](../docs/figures/tx_spectrum.png)

The transmitted signal is the envelope `e(t)` (0/1) multiplied by the
square-wave carrier `c(t)`:

* **Envelope** (left, Welch estimate of a simulated 600 s RED packet
  train). Lines at the packet rate (≈ 8 Hz) and its harmonics; the
  random pause smears the higher ones. The overall shape is the spectrum of
  one 10 ms burst, a sinc with nulls every 1/10 ms = 100 Hz. Almost all
  energy lies within ±100 Hz of the carrier, so the signal is extremely
  narrowband compared with the carrier frequency.
* **Carrier** (right). A 50 % square wave contains only odd harmonics with
  amplitudes 1/n: 375 kHz at −9.5 dB, 625 kHz at −14 dB, and so on. Each
  harmonic carries a copy of the envelope spectrum. Any duty-cycle error
  adds even harmonics. Whatever filtering the electrode, body and receiver
  front-end apply happens in the analog domain and is not modelled here.

## 7. Two bands on one field

![Superposition of two bands](../docs/figures/tx_superposition.png)

Both bands use the same carrier frequency and the same timing. If both
players touch the same field, the receiver front-end reports carrier
whenever **either** band sends. The digital channel is therefore the
logical OR of both envelopes:

* If the two packets start together, the result is a packet with both data
  slots occupied, word `11`.
* In general the two packets start at an arbitrary offset (left: 0 ms,
  right: 25 ms). The receiver then fits the *union* of a RED and a BLUE
  template at two independent phases, see receiver README section 6.

Because the random pauses keep the offset moving (section 4), no offset
persists.

## 8. Test mode: continuous carrier

Set `IBC_TEST_CONTINUOUS_CARRIER` to `1` in `common/ibc_config.h` for
hardware tests (oscilloscope, front-end tuning). The band then sends the
125 kHz carrier permanently: one 1 ms ON symbol, repeated forever by the
RMT hardware (`loop_count = -1`). No packets are sent, and a receiver will
not show a colour in this mode.

## 9. Serial output

UART0 and USB-Serial-JTAG at 115200 baud:

```
I (…) IBC_TX: PLAYER_ID=1 (RED), carrier=125000 Hz, GPIO=21, marker=10 ms
I (…) IBC_TX: Frame: 80 ms, 4 slots / 3 bursts, extra pause 40..50 ms
I (…) IBC_TX: ID=1 RED frame=1 pause=44 ms
I (…) IBC_TX: ID=1 RED frame=2 pause=40 ms
…
```

One line per packet with the running packet counter and the random pause
that follows the packet.

## 10. Configuration reference

All settings are in [`common/ibc_config.h`](../common/ibc_config.h). The
ones the transmitter uses:

| Setting | Default | Effect |
|---------|---------|--------|
| `IBC_MARKER_MS` | 10 | length of the start and end burst (10–60) |
| `IBC_DATA_MS` | 10 | length of the data burst (10–40) |
| `IBC_GAP_MS` | 10 | OFF time after every burst and in empty slots (10–60) |
| `IBC_PAUSE_MIN_MS` / `IBC_PAUSE_MAX_MS` | 40 / 50 | random pause after each frame, at least one data slot + 20 ms |
| `IBC_CARRIER_FREQUENCY_HZ` | 125000 | carrier frequency |
| `IBC_CARRIER_DUTY_CYCLE` | 0.50 | carrier duty cycle |
| `IBC_TX_GPIO` | 21 | carrier output |
| `IBC_RED_LED_GPIO` / `IBC_BLUE_LED_GPIO` | 0 / 1 | team LEDs |
| `IBC_TEST_CONTINUOUS_CARRIER` | 0 | 1 = permanent carrier for hardware tests |

The ranges are checked at compile time. **Any change to the packet timing
must be flashed to all bands and the receiver**, because the receiver
templates are built from the same constants.
