#!/usr/bin/env python3
"""Live view of the receiver's signal stream (A5 5C/5D, older A5 5B).

Works with both firmware modes: test mode streams all the time (460800
baud); the game firmware (game and colour display) streams while this
script asks for it (115200 baud, between its log lines, which are printed
here and shown in the window).

Default view: four panels, made for full screen. "Blue 1" follows the first
field touched with the blue band, "Blue 2" a second field touched with the
blue band at the same time; "Red 1" and "Red 2" do the same for the red band.
A field touched by both bands (purple) appears in a blue and in a red panel.
--all shows one lane per input instead.
"""
import argparse
from collections import deque
from functools import lru_cache
from itertools import islice
from pathlib import Path
import re
import threading
import time

try:
    import numpy as np
except ImportError as exc:
    raise SystemExit("Install dependencies: python3 -m pip install pyserial matplotlib") from exc

CONFIG = Path(__file__).resolve().parents[2] / "common" / "ibc_config.h"
SDKCONFIG = Path(__file__).resolve().parents[1] / "sdkconfig"

STREAM_REQUEST = b"IBC+STREAM\n"  # game firmware streams while this keeps coming
REQUEST_INTERVAL_S = 0.5         # firmware stops 2 s after the last request
BAUD_SWITCH_S = 2.5              # no packets for this long: try the other baud rate

SAMPLES = 100                    # samples per stream packet
BLUE, RED = 1, 2                 # detector output bits (DET_BLUE, DET_RED); 3 = purple
STATE_NAMES = ("off", "BLUE", "RED", "PURPLE")
STATE_COLOURS = ("#9aa1ab", "#1f5fd6", "#d62839", "#8b3fd9")
BAND_NAMES = {BLUE: "Blue", RED: "Red"}
PANEL_TINT = {BLUE: "#f3f6fd", RED: "#fdf3f4"}
HINTS = ("Touch a field with the {} band",
         "Second {} field:\ntouch two fields at the same time")

# Which field a panel follows (host side only, the firmware is not involved):
CLAIM_PACKETS = 2        # colour shown in this many packets in a row (40 ms) -> field gets a panel
QUIET_RELEASE_S = 0.2    # panel freed once its colour is gone and the field has been quiet this long
COLOUR_RELEASE_S = 1.0   # ... or once its colour has been gone this long (other band took over)
LIFT_S = 0.15            # no burst for this long: hand lifted (detector may still hold the colour),
                         # a newly touched field may take over the panel
TOUCH_GAP_S = 0.2        # silence before a touch, used to find its first burst (latency)
HISTORY_EXTRA_S = 3.0    # history kept beyond the visible window for that look-back

# Rows whose modules are counted from the other side on the board than in
# the firmware (field order = IBC_RX_GPIO_LIST). Only the names shown here
# change: board module = modules per row + 1 - firmware module.
MIRRORED_ROWS = (2, 4)

BURST_Y = (0.22, 0.92)   # panel coordinates of the signal bars
STRIP_Y = (0.02, 0.14)   # ... and of the detector output strip


@lru_cache(maxsize=1)
def config_text():
    return CONFIG.read_text() if CONFIG.exists() else ""


def config_int(name, fallback):
    match = re.search(r"^\s*#define\s+" + re.escape(name) + r"\s+(\d+)", config_text(), re.M)
    return int(match[1]) if match else fallback


def console_baud():
    text = SDKCONFIG.read_text() if SDKCONFIG.exists() else ""
    match = re.search(r"^CONFIG_ESP_CONSOLE_UART_BAUDRATE=(\d+)", text, re.M)
    return int(match[1]) if match else 115200


def packet_pattern():
    """ON intervals [ms from packet start] per band, frame length and pause
    range, as in common/ibc_protocol.h (IBC_BURST_START_MS / _END_MS)."""
    marker, data = config_int("IBC_MARKER_MS", 10), config_int("IBC_DATA_MS", 10)
    gap = config_int("IBC_GAP_MS", 10)
    slot = data + gap
    data1 = marker + gap
    data2 = data1 + slot
    end = data1 + 2 * slot
    signal = end + marker
    bursts = {BLUE: [(0, marker), (data2, data2 + data), (end, signal)],
              RED: [(0, marker), (data1, data1 + data), (end, signal)]}
    pause = config_int("IBC_PAUSE_MIN_MS", 40), config_int("IBC_PAUSE_MAX_MS", 50)
    return bursts, signal + gap, pause


def board_module(row, module, per_row):
    return per_row + 1 - module if row in MIRRORED_ROWS else module


def board_names(line, per_row):
    """Firmware log line with "row R module M" as counted on the board."""
    return re.sub(r"\b([Rr]ow) (\d+) module (\d+)", lambda m: f"{m[1]} {m[2]} module "
                  f"{board_module(int(m[2]), int(m[3]), per_row)}", line)


def config_gpios():
    match = re.search(r"^\s*#define\s+IBC_RX_GPIO_LIST\s+\{([^}]*)\}", config_text(), re.M)
    return [int(x) for x in match[1].split(",")] if match else [5, 4, 42, 2, 1]


class PacketReader:
    """Reassemble stream packets. Text between the packets (log lines of the
    game firmware, boot messages) comes out line by line."""
    def __init__(self):
        self.buffer = bytearray()
        self.text = bytearray()

    def feed(self, chunk):
        """Yields, in stream order, packets (seq, states, high, lag_ms) and
        log lines (str). states: detector output per input (0 off, 1 blue,
        2 red, 3 purple); high: pin levels as bool [sample, input]; lag_ms:
        decoder backlog (None for A5 5B)."""
        self.buffer.extend(chunk)
        while True:
            pos = self.buffer.find(b"\xa5")
            if pos < 0:
                yield from self._lines(self.buffer)
                self.buffer.clear()
                return
            if pos:
                yield from self._lines(self.buffer[:pos])
                del self.buffer[:pos]
            if len(self.buffer) < 6:
                return
            kind, count, n = self.buffer[1], self.buffer[3], self.buffer[4]
            edges = None
            if kind in (0x5C, 0x5D) and count == SAMPLES and 1 <= n <= 32:
                head, mb, sb = 6, (n + 3) // 4, (n + 7) // 8
                size = head + mb + SAMPLES * sb
                if kind == 0x5D:
                    at = head + mb + sb
                    if len(self.buffer) < at + 2:
                        return
                    edges = int.from_bytes(self.buffer[at:at + 2], "little")
                    size = at + 2 + 2 * edges + 1
                    if edges > SAMPLES * sb // 2:
                        del self.buffer[0]
                        continue
            elif kind == 0x5B and count == SAMPLES:
                n, head, mb, sb = 8, 4, 2, 1
                size = head + mb + SAMPLES * sb
            else:
                del self.buffer[0]
                continue
            if len(self.buffer) < size:
                return
            packet = bytes(self.buffer[:size])
            if edges is None:
                data = np.frombuffer(packet, np.uint8, SAMPLES * sb, head + mb).reshape(SAMPLES, sb)
                high = np.unpackbits(data, axis=1, bitorder="little")[:, :n].astype(bool)
            else:
                high = self._edges(packet, n, head + mb, sb, edges)
                if high is None:      # checksum or contents wrong: resynchronise
                    del self.buffer[0]
                    continue
            del self.buffer[:size]
            masks = int.from_bytes(packet[head:head + mb], "little")
            states = np.array([(masks >> (2 * k)) & 3 for k in range(n)], np.uint8)
            yield packet[2], states, high, packet[5] * 10 if kind != 0x5B else None

    @staticmethod
    def _edges(packet, n, start, sb, count):
        """A5 5D: levels of sample 0 plus edges -> pin levels, None if invalid."""
        if sum(packet[:-1]) & 0xFF != packet[-1]:
            return None
        first = np.frombuffer(packet, np.uint8, sb, start)
        level = np.unpackbits(first, bitorder="little")[:n].astype(bool)
        edges = np.frombuffer(packet, "<u2", count, start + sb + 2).astype(np.int64)
        sample, k = edges & 0x7F, edges >> 7
        if count and (sample.min() < 1 or sample.max() >= SAMPLES or k.max() >= n):
            return None
        toggles = np.zeros((SAMPLES, n), np.int64)
        np.add.at(toggles, (sample, k), 1)
        return level ^ (np.cumsum(toggles, axis=0) & 1).astype(bool)

    def _lines(self, data):
        """Collects bytes outside packets; yields complete printable lines."""
        self.text.extend(data)
        while True:
            end = self.text.find(b"\n")
            if end < 0:
                if len(self.text) > 4096:
                    self.text.clear()
                return
            line = self.text[:end].decode("ascii", "replace").strip()
            del self.text[:end + 1]
            if line and sum(c.isprintable() and c != "\ufffd" for c in line) >= 0.9 * len(line):
                yield line


class History:
    """The latest packets on one sample clock; lost packets leave gaps."""
    def __init__(self, hz, seconds, active_low):
        self.hz, self.active_low = hz, active_low
        self.packets = deque(maxlen=int(seconds * hz / SAMPLES) + 2)
        self.sample = 0          # sample number after the latest packet
        self.last_seq = None
        self.drops = 0
        self.lag_ms = self.max_lag_ms = 0

    @property
    def now(self):
        """Time at the end of the latest packet; its detector output belongs here."""
        return self.sample / self.hz

    def add(self, seq, states, high, lag_ms):
        """Stores one packet. Returns (board restarted, carrier [sample, input])."""
        restarted = False
        if self.last_seq is not None:
            delta = (seq - self.last_seq) & 255
            if delta == 0 or delta > 128:
                self.packets.clear()
                restarted = True
            elif delta > 1:
                self.sample += (delta - 1) * SAMPLES
                self.drops += delta - 1
        self.last_seq = seq
        if lag_ms is not None:
            self.lag_ms = lag_ms
            self.max_lag_ms = max(self.max_lag_ms, lag_ms)
        on = ~high if self.active_low else high
        if self.packets and self.packets[-1][1].shape != on.shape:
            self.packets.clear()
        self.packets.append((self.sample, on, states))
        self.sample += SAMPLES
        return restarted, on

    def arrays(self, seconds=None):
        """(sample numbers, carrier [sample, input], detector output [sample, input])
        of the last `seconds`, or None. The output of a packet is repeated over
        its samples."""
        count = len(self.packets)
        if not count:
            return None
        if seconds is not None:
            count = min(count, int(seconds * self.hz / SAMPLES) + 2)
        packets = list(islice(self.packets, len(self.packets) - count, None))
        idx = np.concatenate([np.arange(start, start + SAMPLES) for start, _, _ in packets])
        on = np.concatenate([p[1] for p in packets])
        states = np.repeat(np.stack([p[2] for p in packets]), SAMPLES, axis=0)
        return idx, on, states


def spans(idx, labels):
    """Runs of equal labels, split where samples are missing: (first, end, label)."""
    cut = np.flatnonzero((labels[1:] != labels[:-1]) | (idx[1:] != idx[:-1] + 1)) + 1
    first = np.r_[0, cut]
    return first, np.r_[cut, len(labels)], labels[first]


def rectangles(x0, x1, y0, y1):
    verts = np.empty((len(x0), 4, 2))
    verts[:, 0, 0] = verts[:, 3, 0] = x0
    verts[:, 1, 0] = verts[:, 2, 0] = x1
    verts[:, :2, 1] = y0
    verts[:, 2:, 1] = y1
    return verts


class Panel:
    """One graph of the band view: follows one field while the band is on it."""
    def __init__(self, band, number):
        self.band, self.number = band, number
        self.name = f"{BAND_NAMES[band]} {number}"
        self.clear()

    def clear(self):
        self.field = None        # input shown; kept after release until another field comes
        self.active = False      # the band is still on that field
        self.released = -np.inf  # when the band left the field
        self.touch = None        # time of the first burst of the touch
        self.latency = None      # first burst -> colour shown [s]


class Tracker:
    """Assigns fields to the four panels from the firmware's detector output."""
    def __init__(self):
        self.panels = {band: [Panel(band, 1), Panel(band, 2)] for band in (BLUE, RED)}
        self.reset(0)

    def reset(self, n=None):
        self.n = self.n if n is None else n
        for panels in self.panels.values():
            for panel in panels:
                panel.clear()
        self.streak = {band: np.zeros(self.n, int) for band in self.panels}
        self.first = {band: np.zeros(self.n) for band in self.panels}
        self.seen = {band: np.full(self.n, -np.inf) for band in self.panels}
        self.carrier = np.full(self.n, -np.inf)

    def update(self, history, states, on):
        """One packet: states = detector output at its end, on = its carrier."""
        if len(states) != self.n:
            self.reset(len(states))
        t = history.now
        self.carrier[on.any(axis=0)] = t
        for band, panels in self.panels.items():
            has = (states & band) != 0
            self.first[band][has & (self.streak[band] == 0)] = t
            self.streak[band] = np.where(has, self.streak[band] + 1, 0)
            self.seen[band][has] = t
            for panel in panels:
                k = panel.field
                if panel.active and not has[k] and (t - self.carrier[k] >= QUIET_RELEASE_S
                                                    or t - self.seen[band][k] >= COLOUR_RELEASE_S):
                    panel.active, panel.released = False, t
            touching = t - self.carrier < LIFT_S
            shown = {panel.field for panel in panels if panel.active}
            ready = [int(k) for k in np.flatnonzero((self.streak[band] >= CLAIM_PACKETS) & touching)
                     if k not in shown]
            for k in sorted(ready, key=lambda k: self.first[band][k]):
                # Panel 2 only while the field in panel 1 is still touched.
                open_ = [p for p in panels if not p.active or not touching[p.field]]
                if not open_:
                    continue  # a third field: listed in the footer only
                # Back on the field it just left (colour flicker): same panel.
                panel = next((p for p in open_ if not p.active and p.field == k
                              and t - p.released < COLOUR_RELEASE_S), open_[0])
                if panel.active:
                    panel.released = t
                touch = self.touch_start(history, k, self.first[band][k])
                if panel.field != k or touch is None or touch != panel.touch:
                    panel.latency = None if touch is None else self.first[band][k] - touch
                panel.field, panel.active, panel.touch = k, True, touch

    @staticmethod
    def touch_start(history, k, t_colour):
        """First burst of the touch that led to the colour at t_colour, or None
        if that touch began before the stored history."""
        idx, on, _ = history.arrays()
        t = idx[on[:, k]] / history.hz
        t = t[t < t_colour]
        if not len(t):
            return None
        gaps = np.flatnonzero(np.diff(t) >= TOUCH_GAP_S)
        if len(gaps):
            return t[gaps[-1] + 1]
        return t[0] if t[0] - idx[0] / history.hz >= TOUCH_GAP_S else None

    def extra_fields(self, states):
        """Inputs showing a colour without a panel for it (third field, crosstalk)."""
        extra = []
        for k in np.flatnonzero(states):
            for band, panels in self.panels.items():
                if states[k] & band and k not in {p.field for p in panels if p.active}:
                    extra.append(int(k))
                    break
        return extra


class BandView:
    """Blue 1 | Red 1 on top, Blue 2 | Red 2 below."""
    def __init__(self, fig, seconds, labels):
        from matplotlib.collections import PolyCollection
        from matplotlib.patches import Patch
        from matplotlib.ticker import FuncFormatter

        self.fig, self.seconds, self.labels = fig, seconds, labels
        grid = fig.add_gridspec(2, 2, left=0.06, right=0.985, top=0.72, bottom=0.14,
                                hspace=0.5, wspace=0.13)
        ticks = FuncFormatter(lambda x, _: "now" if abs(x) < 1e-9 else f"{x:.1f} s")
        step = 0.5 if seconds <= 4 else 1.0
        self.panels = {}
        for column, band in enumerate((BLUE, RED)):
            for number in (1, 2):
                ax = fig.add_subplot(grid[number - 1, column])
                ax.set_facecolor(PANEL_TINT[band])
                ax.set_xlim(-seconds, 0)
                ax.set_ylim(0, 1)
                ax.set_yticks([sum(STRIP_Y) / 2, sum(BURST_Y) / 2], labels=["detector", "signal"])
                ax.tick_params(labelsize=12, length=0)
                ax.set_xticks(np.arange(-seconds + (seconds % step), 1e-9, step))
                ax.xaxis.set_major_formatter(ticks)
                ax.grid(axis="x", alpha=0.3)
                for side in ("top", "right"):
                    ax.spines[side].set_visible(False)
                bursts = PolyCollection([], edgecolors="face", linewidths=0.6)
                strip = PolyCollection([], edgecolors="face", linewidths=0.6)
                ax.add_collection(bursts)
                ax.add_collection(strip)
                hint = ax.text(-seconds / 2, sum(BURST_Y) / 2, "", ha="center", va="center",
                               fontsize=17, color="#8a8f98")
                state = ax.text(0, 1.03, "", transform=ax.transAxes, fontsize=15)
                latency = ax.text(1, 1.03, "", transform=ax.transAxes, ha="right",
                                  fontsize=13, color="#555")
                self.panels[(band, number)] = ax, bursts, strip, hint, state, latency
        fig.suptitle("IBC receiver – what each band's field receives", fontsize=24,
                     fontweight="bold", y=0.985)
        fig.legend(handles=[Patch(color=c, label=l) for c, l in zip(
                       STATE_COLOURS, ("not recognised", "blue", "red", "purple = both"))],
                   loc="upper center", bbox_to_anchor=(0.5, 0.935), ncol=2, frameon=False,
                   fontsize=13, title="Bar colour = detector output",
                   title_fontsize=13)
        self.draw_patterns(fig)
        self.footer = fig.text(0.06, 0.022, "", fontsize=12, color="#555")
        self.event = fig.text(0.06, 0.06, "", fontsize=15, color="#222")
        fig.text(0.985, 0.022, "f full screen · space freeze · c clear · q quit",
                 ha="right", fontsize=12, color="#555")

    @staticmethod
    def draw_patterns(fig):
        """Header: the burst pattern the detector looks for, per band."""
        bursts, frame, (pause_min, pause_max) = packet_pattern()
        for band, left in ((BLUE, 0.06), (RED, 0.685)):
            ax = fig.add_axes((left, 0.85, 0.30, 0.065))
            colour = STATE_COLOURS[band]
            ax.broken_barh([(a, b - a) for a, b in bursts[band]], (0.1, 0.8), facecolors=colour)
            ax.axvspan(frame, frame + pause_max, color="#e6e8ec", hatch="///", ec="#c9cdd4",
                       lw=0)
            ax.text(frame + pause_max / 2, 0.5, f"random pause\n{pause_min}–{pause_max} ms",
                    ha="center", va="center", fontsize=10, color="#555")
            ax.set_xlim(0, frame + pause_max)
            ax.set_ylim(0, 1)
            ticks = sorted({0, frame} | {t for interval in bursts[band] for t in interval})
            ax.set_xticks(ticks, labels=[f"{t}" for t in ticks[:-1]] + [f"{ticks[-1]} ms"])
            ax.tick_params(labelsize=10, length=3)
            ax.set_yticks([])
            for side in ("top", "right", "left"):
                ax.spines[side].set_visible(False)
            starts = ", ".join(str(a) for a, _ in bursts[band])
            ax.set_title(f"{BAND_NAMES[band]} band sends bursts at {starts} ms",
                         loc="left", fontsize=13, color=colour, fontweight="bold", pad=4)

    def draw(self, history, tracker, footer, event=""):
        self.footer.set_text(footer)
        self.event.set_text(event)
        arrays = history.arrays(self.seconds)
        now, hz = history.now, history.hz
        for band, panels in tracker.panels.items():
            for panel in panels:
                ax, bursts, strip, hint, state, latency = self.panels[(band, panel.number)]
                gone = not panel.active and now - panel.released > self.seconds
                if panel.field is None or arrays is None or gone:
                    bursts.set_verts([])
                    strip.set_verts([])
                    hint.set_text(HINTS[panel.number - 1].format(BAND_NAMES[band].lower()))
                    ax.set_title(panel.name, loc="left", color=STATE_COLOURS[band],
                                 fontsize=18, fontweight="bold", pad=30)
                    state.set_text("")
                    latency.set_text("")
                    continue
                hint.set_text("")
                idx, on, states = arrays
                k = panel.field
                for collection, labels, y in ((bursts, on[:, k], BURST_Y),
                                              (strip, states[:, k], STRIP_Y)):
                    first, end, label = spans(idx, labels)
                    x0 = idx[first] / hz - now
                    x1 = (idx[end - 1] + 1) / hz - now
                    sel = (label != 0) & (x1 > -self.seconds)
                    colour = states[first[sel], k] if collection is bursts else label[sel]
                    collection.set_verts(rectangles(x0[sel], x1[sel], *y))
                    collection.set_facecolor([STATE_COLOURS[c] for c in colour])
                place, gpio = self.labels(k)
                ax.set_title(f"{panel.name}  ·  {place}  ({gpio})", loc="left",
                             color=STATE_COLOURS[band], fontsize=18, fontweight="bold", pad=30)
                text, style = self.status(panel, int(states[-1, k]), tracker)
                state.set_text(text)
                state.update({"fontweight": "normal", **style})
                latency.set_text("" if panel.latency is None or not panel.active
                                 else f"recognised after {panel.latency * 1000:.0f} ms")

    @staticmethod
    def status(panel, state, tracker):
        """Right-hand title: (text, text properties)."""
        if not panel.active:
            return "released (band left the field)", {"color": "#8a8f98"}
        if not state:
            return "nothing recognised right now", {"color": STATE_COLOURS[state]}
        if not state & panel.band:
            return f"shows {STATE_NAMES[state]} right now", {"color": STATE_COLOURS[state]}
        if state == BLUE | RED:
            other = RED if panel.band == BLUE else BLUE
            twin = [p.name for p in tracker.panels[other] if p.active and p.field == panel.field]
            text = "PURPLE = both bands" + (f" (also {twin[0]})" if twin else "")
        else:
            text = STATE_NAMES[state]
        return text, {"color": STATE_COLOURS[state], "fontweight": "bold"}


class LaneView:
    """One lane per input with the current detector output above it."""
    def __init__(self, fig, seconds, labels, channels):
        self.seconds, self.labels, self.fig = seconds, labels, fig
        self.axes = fig.subplots(channels, 1, sharex=True, squeeze=False)[:, 0]
        self.lines = []
        for k, ax in enumerate(self.axes):
            self.lines.append(ax.plot([], [], drawstyle="steps-post")[0])
            ax.set_ylim(-0.2, 1.3)
            ax.set_yticks([0, 1], labels=["OFF", "ON"])
            place, gpio = labels(k)
            ax.set_ylabel(f"{place.replace('module', 'mod.')}\n{gpio}", rotation=0,
                          ha="right", va="center", fontsize=8)
            ax.grid(True, alpha=0.3)
        self.axes[-1].set_xlabel("Time since stream start [s]")
        fig.tight_layout()

    def draw(self, history, tracker, footer, event=""):
        self.fig.suptitle(footer + (f"\n{event}" if event else ""))
        arrays = history.arrays(self.seconds)
        if arrays is None:
            return
        idx, on, states = arrays
        cut = np.flatnonzero(np.diff(idx) != 1) + 1    # lost packets: break the line
        x = np.insert(idx / history.hz, cut, np.nan)
        for k, (ax, line) in enumerate(zip(self.axes, self.lines)):
            if k >= on.shape[1]:
                continue
            line.set_data(x, np.insert(on[:, k].astype(float), cut, np.nan))
            state = int(states[-1, k])
            ax.set_title(("no signal", "Blue", "Red", "Purple")[state],
                         color=("gray", "royalblue", "crimson", "purple")[state],
                         loc="left", fontsize=8, pad=2)
        end = history.now
        self.axes[-1].set_xlim(max(0, end - self.seconds), max(self.seconds, end))


def open_without_reset(port):
    """Opens the port without resetting the ESP32. The board's auto-reset
    circuit pulls EN low only while RTS is on and DTR is off. The OS turns
    both on when opening; switching off DTR first (pyserial's order for
    dtr=rts=False) resets the board, so RTS goes off first."""
    port.dtr = port.rts = True
    port.open()
    port.rts = False
    port.dtr = False


def read_port(port, bauds, save, items, status, running):
    """Reader thread: drawing takes longer than the serial driver can buffer.
    Asks the game firmware for the stream, tries the baud rates in `bauds`
    until packets arrive and reconnects when the board drops off USB."""
    import serial
    reader = PacketReader()
    which = 0
    last_packet = last_request = switched = time.monotonic()
    while running.is_set():
        now = time.monotonic()
        try:
            if not port.is_open:
                open_without_reset(port)
                status["text"] = ""
                last_packet = switched = now
            if now - last_request >= REQUEST_INTERVAL_S:
                port.write(STREAM_REQUEST)
                last_request = now
            data = port.read(65536)
        except (serial.SerialException, OSError) as exc:
            status["text"] = f"port lost ({exc.__class__.__name__}), reconnecting …"
            port.close()
            time.sleep(1.0)
            continue
        if data:
            if save:
                save.write(data)
                save.flush()
            for item in reader.feed(data):
                if not isinstance(item, str):
                    last_packet = now
                    if status["text"].startswith("no stream"):
                        status["text"] = ""
                items.append(item)
        if len(bauds) > 1 and now - max(last_packet, switched) > BAUD_SWITCH_S:
            which = (which + 1) % len(bauds)
            port.baudrate = status["baud"] = bauds[which]
            reader = PacketReader()
            switched = now
            status["text"] = f"no stream yet, trying {bauds[which]} baud"
    port.close()


def play_file(path, start, hz, packets, status, running):
    """Replay thread: feeds a recording at its original speed."""
    data = Path(path).read_bytes()
    reader = PacketReader()
    skip = int(start * hz / SAMPLES)
    count, t0 = 0, None
    for i in range(0, len(data), 4096):
        for packet in reader.feed(data[i:i + 4096]):
            if isinstance(packet, str):     # log line: no pacing, skipped part dropped
                if count >= skip:
                    packets.append(packet)
                continue
            count += 1
            if count > skip:
                t0 = time.monotonic() if t0 is None else t0
                wait = t0 + (count - skip) * SAMPLES / hz - time.monotonic()
                if wait > 0:
                    time.sleep(wait)
            if not running.is_set():
                return
            packets.append(packet)
    status["text"] = "end of recording"


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument("--port", help="serial port of the receiver")
    source.add_argument("--replay", metavar="FILE",
                        help="play a recording written with --save instead of reading a port")
    parser.add_argument("--start", type=float, default=0.0,
                        help="with --replay: start at this time of the recording [s]")
    parser.add_argument("--all", action="store_true",
                        help="one lane per input instead of the four band panels")
    parser.add_argument("--fullscreen", action="store_true",
                        help="open in full screen (key f toggles it)")
    parser.add_argument("--hz", type=int, default=config_int("IBC_SAMPLE_HZ", 5000),
                        choices=(2000, 5000, 10000))
    gpios = config_gpios()
    parser.add_argument("--channels", type=int, default=len(gpios), choices=range(1, 33),
                        help="with --all: how many inputs to plot (default: all in ibc_config.h)")
    parser.add_argument("--baud", type=int,
                        help="serial baud rate (default: tries the console rate of the game "
                             "firmware, 115200, and IBC_STREAM_BAUD of test mode, 460800)")
    parser.add_argument("--seconds", type=float,
                        help="visible time window (default: 2 s, with --all 3 s)")
    parser.add_argument("--save", help="also write the raw serial bytes to this file "
                                       "(replay it with --replay or tools/replay_detector.c)")
    parser.add_argument("--active-high", action="store_true",
                        help="Override active-LOW config when using an active-HIGH frontend")
    args = parser.parse_args()
    seconds = args.seconds or (3.0 if args.all else 2.0)
    if seconds <= 0:
        parser.error("--seconds must be positive")
    if args.replay and args.save:
        parser.error("--save needs --port")
    try:
        import serial
        import matplotlib.pyplot as plt
        from matplotlib.animation import FuncAnimation
    except ImportError as exc:
        raise SystemExit("Install dependencies: python3 -m pip install pyserial matplotlib") from exc

    per_row = config_int("GAME_MODULES_PER_ROW", 5)

    def labels(k):
        gpio = f"GPIO{gpios[k]}" if k < len(gpios) else f"input {k + 1}"
        row = k // per_row + 1
        return f"row {row}, module {board_module(row, k % per_row + 1, per_row)}", gpio

    active_low = config_int("IBC_RX_ACTIVE_LOW", 1) and not args.active_high
    history = History(args.hz, seconds + HISTORY_EXTRA_S, active_low)
    tracker = Tracker()
    packets, status, running = deque(), {"text": ""}, threading.Event()
    running.set()
    save = None
    if args.port:
        bauds = [console_baud(), config_int("IBC_STREAM_BAUD", 460800)]
        if not config_int("IBC_GAME_MODE", 1):
            bauds.reverse()
        bauds = [args.baud] if args.baud else bauds
        status["baud"] = bauds[0]
        port = serial.Serial()
        port.port, port.baudrate, port.timeout = args.port, bauds[0], 0.05
        try:
            open_without_reset(port)
        except serial.SerialException as exc:
            raise SystemExit(f"Cannot open {args.port}: {exc}") from exc
        save = open(args.save, "wb") if args.save else None
        thread = threading.Thread(target=read_port, daemon=True,
                                  args=(port, bauds, save, packets, status, running))
        where = args.port
    else:
        thread = threading.Thread(target=play_file, daemon=True,
                                  args=(args.replay, args.start, args.hz, packets, status, running))
        where = f"replay {Path(args.replay).name}"
    print(f"Reading {where}: {args.hz} Hz, {1000000 / args.hz:g} us/sample")
    thread.start()

    plt.rcParams["keymap.back"] = [k for k in plt.rcParams["keymap.back"] if k != "c"]
    fig = plt.figure("IBC receiver", figsize=(16, 9) if not args.all
                     else (11, min(2 * args.channels, 13)))
    view = (LaneView(fig, seconds, labels, args.channels) if args.all
            else BandView(fig, seconds, labels))
    ui = {"frozen": False, "shown": False, "event": None}

    def on_key(event):
        if event.key in (" ", "space"):
            ui["frozen"] = not ui["frozen"]
        elif event.key == "c":
            tracker.reset()

    fig.canvas.mpl_connect("key_press_event", on_key)

    def update(_):
        while packets:
            item = packets.popleft()
            if isinstance(item, str):
                item = board_names(item, per_row)
                if "TIMER_EVENT:SYNC" not in item:     # once per second: not shown
                    print(item, flush=True)
                    if " game: " in item:
                        ui["event"] = history.now, item.split(" game: ", 1)[1]
                continue
            seq, states, high, lag_ms = item
            restarted, on = history.add(seq, states, high, lag_ms)
            if restarted:
                tracker.reset()
            tracker.update(history, states, on)
        if ui["frozen"] and ui["shown"]:
            return []
        ui["shown"] = ui["frozen"]
        clock = f" at {history.now:.1f} s" if args.replay else f" ({status['baud']} baud)"
        footer = (f"{where}{clock}  ·  {args.hz} Hz  ·  lost packets: {history.drops}"
                  f"  ·  decoder backlog: {history.lag_ms} ms (max {history.max_lag_ms} ms)")
        if not args.all and history.packets:
            extra = tracker.extra_fields(history.packets[-1][2])
            if extra:
                footer += "  ·  also active: " + ", ".join(
                    f"{labels(k)[0]} ({STATE_NAMES[history.packets[-1][2][k]]})" for k in extra)
        if status["text"]:
            footer += f"  ·  {status['text']}"
        if ui["frozen"]:
            footer += "  ·  FROZEN (space: continue)"
        event = ""
        if ui["event"]:
            age = max(0.0, history.now - ui["event"][0])
            event = f"Game: {ui['event'][1]}   ({age:.0f} s ago)"
        view.draw(history, tracker, footer, event)
        return []

    animation = FuncAnimation(fig, update, interval=50, blit=False, cache_frame_data=False)
    if args.fullscreen:
        # Toggle once the window exists; before plt.show() some backends ignore it.
        timer = fig.canvas.new_timer(interval=300)
        timer.single_shot = True
        timer.add_callback(fig.canvas.manager.full_screen_toggle)
        timer.start()
    plt.show()
    _ = animation  # Keep the animation alive until the window closes.
    running.clear()
    thread.join(timeout=1)
    if save:
        save.close()


if __name__ == "__main__":
    main()
