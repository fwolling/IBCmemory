# common – shared configuration and protocol

Both firmware projects include this directory (`INCLUDE_DIRS "../../common"`
in their `main/CMakeLists.txt`). There is exactly one copy of the protocol,
so transmitter and receiver can never disagree about the timing.

| File | Content | Edit? |
|------|---------|-------|
| [`ibc_config.h`](ibc_config.h) | every setting: packet timing, pins, receiver modes, detector tolerances, game | **yes, this is the place** |
| [`ibc_protocol.h`](ibc_protocol.h) | values derived from the config, burst tables, compile-time checks | no |

`receiver/tools/plot_live.py` and `docs/make_figures.py` also read
`ibc_config.h`, so the host tools follow the firmware automatically.

## Sections of `ibc_config.h`

| Section | Used by | Content |
|---------|---------|---------|
| 1. Packet format | transmitter + receiver | `IBC_MARKER_MS`, `IBC_DATA_MS`, `IBC_GAP_MS`, `IBC_PAUSE_MIN_MS`, `IBC_PAUSE_MAX_MS` |
| 2. Transmitter | transmitter | carrier frequency and duty cycle, TX and LED pins, continuous-carrier test mode |
| 3. Receiver: sampling and detection | receiver | sample rate, evidence window, display hold, quiet release, sticky colour, pair confirmations |
| 4. Receiver: mode and serial output | receiver | game / test mode, binary stream, baud rate |
| 5. Receiver: hardware | receiver | input GPIO list (= field order), polarity, pull-ups, LED strip |
| 6. Receiver: detector tolerances | receiver | edge, tail, guard, coverage limits, echo limit, saturation freeze |
| 7. Game | receiver | card counts, disabled fields, durations, brightness |

Settings wrapped in `#ifndef` (packet timing, sample rate, pair
confirmations, modes) can also be overridden from the compiler command
line.

> **After changing section 1, rebuild and reflash all wristbands and the
> receiver.** The receiver's templates are built from the same constants;
> a band with a different timing will not be recognised.

The default changed on 2026-11-23 from 20 ms to 10 ms bursts and gaps
(pause 60–70 → 40–50 ms). The design rule is a random pause of at least
half a frame. The recordings in `receiver/rec/` use the old timing
("protocol v1"); the host tools build it with
`-DIBC_MARKER_MS=20 -DIBC_DATA_MS=20 -DIBC_GAP_MS=20 -DIBC_PAUSE_MIN_MS=60 -DIBC_PAUSE_MAX_MS=70`
(receiver README, section 13).

## Derived values (`ibc_protocol.h`)

With the defaults (marker = data = gap = 10 ms, pause 40–50 ms):

| Macro | Formula | Default |
|-------|---------|---------|
| `IBC_SAMPLE_US` | 10⁶ / `IBC_SAMPLE_HZ` | 200 µs |
| `IBC_SLOT_MS` | data + gap | 20 ms |
| `IBC_DATA1_MS` | marker + gap | 20 ms |
| `IBC_DATA2_MS` | data1 + slot | 40 ms |
| `IBC_END_MARKER_MS` | data1 + 2 · slot | 60 ms |
| `IBC_SIGNAL_MS` | end marker + marker (first ON to last ON) | 70 ms |
| `IBC_FRAME_MS` | signal + gap | 80 ms |
| `IBC_MIN_PERIOD_MS` / `IBC_MAX_PERIOD_MS` | frame + pause min/max | 120 / 130 ms |

Burst tables (`[IBC_ID_BLUE = 0 / IBC_ID_RED = 1][burst]`, ms from the
packet start, end exclusive):

| ID | Burst 1 | Burst 2 | Burst 3 |
|----|---------|---------|---------|
| BLUE (0) | 0–10 | 40–50 | 60–70 |
| RED (1) | 0–10 | 20–30 | 60–70 |

## Compile-time checks

| Check | Why |
|-------|-----|
| marker 10–60 ms, data 10–40 ms, gap 10–60 ms | range the detector was designed and tested for |
| sample rate 2000, 5000 or 10000 Hz, and the sample period divides 1 ms | the detector decimates to whole milliseconds |
| pause min ≤ max, period ≤ 2 s | sane random pause |
| pause min ≥ slot + 20 ms (40 ms by default) | at a pause of one data slot one ID aliases as the other (receiver README, section 8) |
| pair confirmations 1 or 2 | only these are implemented |
| evidence window ≥ one packet + 20 ms, ≤ 2 s | the history must hold a complete packet |
| analysis interval ≥ 1 ms | – |
