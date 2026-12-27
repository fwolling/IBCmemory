# receiver/tools – host tools

Three tools for looking at and testing the receiver signal processing on a
PC. The two C tools compile `../main/detector.c` unchanged, so their
results are bit-exact with the firmware.

| Tool | Purpose |
|------|---------|
| [`plot_live.py`](plot_live.py) | live view of the binary stream: two graphs per band (full screen) or all inputs; records and replays |
| [`replay_detector.c`](replay_detector.c) | run a recording through the current detector, print every output change |
| [`simulate_detector.c`](simulate_detector.c) | synthetic wristband signals through the detector: latency, release, wrong colours |

## `plot_live.py` – live view and recording

Works with every firmware mode except test mode with text output:

| Firmware | Stream | Baud |
|---|---|---|
| game mode, game and colour display (`IBC_GAME_STREAM 1`, default) | A5 5D, only while the script runs: it sends `IBC+STREAM` every 0.5 s | 115200 |
| test mode (`IBC_GAME_MODE 0`, `IBC_RX_BINARY_STREAM 1`) | A5 5C, always | 460800 |

- **Baud rate.** The script starts at the baud rate of the mode set in
  `common/ibc_config.h`. If no packets arrive for 2.5 s, it tries the
  other rate (`--baud` fixes one).
- **Game log.** In game mode the log lines of the game come between the
  packets. The script prints them in the terminal (except the
  once-per-second `TIMER_EVENT:SYNC`) and shows the latest game event in
  the window.
- **No reset.** Opening the port does not reset the board, so a running
  game continues. RTS is switched off before DTR; the other order pulls EN
  low through the auto-reset circuit.

```sh
python3 -m venv .venv && .venv/bin/pip install pyserial matplotlib
.venv/bin/python plot_live.py --port /dev/ttyACM0 --fullscreen            # band view, full screen
.venv/bin/python plot_live.py --port /dev/ttyACM0 --save ../rec/touch.bin # view and record
.venv/bin/python plot_live.py --port /dev/ttyACM0 --all                   # one lane per input
.venv/bin/python plot_live.py --replay ../rec/touch.bin                   # play a recording
```

Keep own recordings in `receiver/rec/` (create the folder first). The
folder is ignored by git, and the replay examples below use it.

| Option | Default | Meaning |
|--------|---------|---------|
| `--port` | – | serial port of the receiver (USB-Serial-JTAG or UART0) |
| `--replay FILE` | – | play a recording at its original speed instead of reading a port |
| `--start` | 0 | with `--replay`: start at this time of the recording [s] |
| `--all` | – | one lane per input instead of the band view |
| `--fullscreen` | – | open in full screen (key `f` toggles it) |
| `--seconds` | 2 (3 with `--all`) | visible time window |
| `--hz` | `IBC_SAMPLE_HZ` from `common/ibc_config.h` | sample rate, must match the firmware |
| `--baud` | automatic, see above | fixes the baud rate (UART0) |
| `--channels` | all inputs in `IBC_RX_GPIO_LIST` | with `--all`: how many inputs to plot |
| `--save FILE` | – | also write all received bytes to `FILE` |
| `--active-high` | – | override the configured active-LOW polarity |

`--port` or `--replay` is required.

### Band view (default)

Four graphs, laid out for a full screen:

| | blue band | red band |
|---|---|---|
| first field touched | Blue 1 | Red 1 |
| second field, touched at the same time | Blue 2 | Red 2 |

- **Which field a graph shows.** A field gets a graph once the firmware
  shows its colour in two stream packets in a row (40 ms). Graph 1 takes
  the first field. Graph 2 takes a field only while the field in graph 1
  is still touched (a burst within the last 150 ms), so tapping one field
  after another stays in graph 1. A graph is free again when the band has
  left its field (colour gone and no burst for 200 ms, or colour gone for
  1 s). It keeps scrolling until another field takes it. A field that
  only flickers away and comes back gets its old graph again.
- **Names.** Fields are named "row R, module M" as counted on the board.
  In rows 2 and 4 the board counts the modules from the other side than
  the firmware (`MIRRORED_ROWS` in the script: module 1 there is the last
  GPIO of the row in `IBC_RX_GPIO_LIST`). The script uses these names
  everywhere, also in the game log lines it prints and shows. The
  firmware's own log keeps the firmware order.
- **Purple.** A field touched by both bands appears in a blue and a red
  graph at the same time, and the status line says
  `PURPLE = both bands (also Red 1)`. Both graphs show the same signal.
  The receiver gets the sum (OR) of both bands and cannot split it.
- **Header:** the burst pattern each band sends and the detector looks
  for (blue 0, 40, 60 ms; red 0, 20, 60 ms; then a random pause). The
  timing is taken from `common/ibc_config.h`.
- **Bars** are the carrier at the field (ON samples), coloured by the
  detector output at that moment: grey = not recognised (yet), blue,
  red, purple. The **strip** below shows the detector output itself,
  including the hold between bursts.
- **Status line:** the current output, and `recognised after N ms` from
  the first burst of the touch until the colour was shown. The
  resolution is one stream packet (20 ms).
- **Footer:**
  - fields that show a colour without a graph (a third field, crosstalk);
  - lost packets;
  - decoder backlog.
- **Keys:**
  - `f`: full screen;
  - `space`: freeze (data is still read and saved);
  - `c`: clear the graphs;
  - `q`: quit.

The graphs are assigned on the PC from the detector output in the
stream. The firmware does not know about them.

### Lane view (`--all`)

One lane per input ("ON" = carrier present) and, above every lane, the
current detector output of the firmware. The title shows lost stream
packets (sequence gaps) and the decoder backlog reported by the firmware.

### Both views

- Serial reading runs in its own thread, so drawing does not make the
  host drop data.
- If the board drops off USB, the script reconnects to the same port
  name.

## `replay_detector.c` – bit-exact replay

The detector is compiled with the packet timing of `common/ibc_config.h`,
so the replay tool must be built with the timing the recording was made
with:

```sh
cd receiver
cc -O2 -I main -I ../common -o tools/replay tools/replay_detector.c main/detector.c
tools/replay rec/touch.bin              # all inputs
tools/replay rec/touch.bin 5            # only input index 5 (field 6)
```

For recordings of protocol v1 (20 ms bursts and gaps, 60–70 ms pause, see
the receiver README, section 13), add the v1 timing:

```sh
V1="-DIBC_MARKER_MS=20 -DIBC_DATA_MS=20 -DIBC_GAP_MS=20 -DIBC_PAUSE_MIN_MS=60 -DIBC_PAUSE_MAX_MS=70"
cc -O2 $V1 -I main -I ../common -o tools/replay tools/replay_detector.c main/detector.c
```

(In zsh write `${=V1}` instead of `$V1`.)

Output: one line per change of the detector output, then a summary per
input:

```
t=  16.730s ch24 -> RED
t=  17.216s ch24 -> off
…
ch24: frames B/R=0/10 pairs=0  shown off/B/R/P = 68.3/0.0/3.1/0.0 s
```

`frames` are confirmed packets, `pairs` confirmed purple observations, and
`shown` is the total time each colour was displayed. Readable formats:
A5 5D (game mode), A5 5C (test mode), A5 5B (5 inputs) and A5 5A (2 inputs). Channels are
0-based input indices (field number − 1).

**Use it as a regression test.** Before and after any change to the
detector or its tolerances, replay all recordings and compare:

```sh
for f in rec/*.bin; do tools/replay "$f" > "/tmp/before_$(basename $f).txt"; done
# … change the code, rebuild tools/replay …
for f in rec/*.bin; do tools/replay "$f" | diff -q - "/tmp/before_$(basename $f).txt" > /dev/null || echo "changed: $f"; done
```

## `simulate_detector.c` – synthetic signals

The simulator uses the configured timing (10 ms protocol by default); add
the `$V1` flags from above to simulate protocol v1.

```sh
cd receiver
cc -O2 -I main -I ../common -o tools/simulate tools/simulate_detector.c main/detector.c
tools/simulate                 # 2000 trials, no burst stretch, seed 1
tools/simulate 2000 2 1        # 2 ms burst stretch (like the real front-end)
tools/simulate 2000 2 1 --csv  # one line per trial: scenario,latency_ms,release_ms,wrong_ms
```

Model: each band sends exactly like the transmitter firmware (packet +
uniform random pause, random phase). The receiver input is the logical OR of
all touching bands, each burst optionally stretched at its end. A touch
lasts 3 s after 1 s of silence, followed by 1.5 s of observation. Three
scenarios: RED, BLUE, both (PURPLE). Reported per scenario: detection rate,
latency (touch → correct colour) and release (touch end → display off)
percentiles, and the total time a wrong colour was shown. A single colour
shown on the way to purple does not count as wrong.

The channel is ideal apart from the stretch: no noise, echoes, saturation or
flutter. Use recordings of real hardware and the replay tool for those.

## Recording formats

All tools read the stream packets described in the receiver README,
section 9: A5 5C (test mode) with N inputs and ceil(N/8) bytes per
sample, and A5 5D (game mode, edges only, with a checksum). Recordings
of early prototype firmware use A5 5B (5 inputs, 1 byte per sample) or
A5 5A (2 inputs, 4-bit samples). A recording is the raw byte stream, so it can
also contain boot messages and, in game mode, the log lines; the readers
resynchronise on the `A5` magic byte.
