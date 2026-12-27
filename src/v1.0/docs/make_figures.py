#!/usr/bin/env python3
"""Generate the documentation figures in docs/figures/.

Run from anywhere:
    python3 docs/make_figures.py

Needs numpy, matplotlib and a C compiler (cc). The protocol timing is read
from common/ibc_config.h. The receiver figures run the real detector
through receiver/tools/replay_detector.c and
receiver/tools/simulate_detector.c, so every figure matches the code it
documents.

The figures of recorded signals (rx_packets, rx_sampling, rx_template_fit,
rx_artifacts, rx_pulse_widths, rx_timeline) need the development
recordings in receiver/rec/, which are not part of the published source;
without them these figures are kept as they are. The recordings were made
with protocol v1 (20 ms bursts, 60..70 ms pause), so these figures use the
v1 timing (V1 below) and a detector compiled for v1. The transmitter,
alias and latency figures use the timing configured in common/ibc_config.h.
"""
from pathlib import Path
import re
import subprocess
import tempfile
from types import SimpleNamespace

import numpy as np
import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "docs" / "figures"
REC = ROOT / "receiver" / "rec"
CONFIG = (ROOT / "common" / "ibc_config.h").read_text()

# Colours: the wristband colours are the data's own identity; the trio passes
# the colour-vision-deficiency checks, and every series is also labelled.
RED, BLUE, PURPLE = "#e34948", "#2a78d6", "#a8329a"
INK, INK2, MUTED = "#0b0b0b", "#52514e", "#8a8984"
GRID, LIGHT = "#e6e5e0", "#d9d8d3"
ID_COLOR = {"RED": RED, "BLUE": BLUE, "PURPLE": PURPLE}


def cfg(name):
    match = re.search(r"^\s*#define\s+" + name + r"\s+(\d+)", CONFIG, re.M)
    if not match:
        raise SystemExit(f"{name} not found in common/ibc_config.h")
    return int(match[1])


MARKER, DATA, GAP = cfg("IBC_MARKER_MS"), cfg("IBC_DATA_MS"), cfg("IBC_GAP_MS")
PAUSE_MIN, PAUSE_MAX = cfg("IBC_PAUSE_MIN_MS"), cfg("IBC_PAUSE_MAX_MS")
CARRIER_HZ, SAMPLE_HZ = cfg("IBC_CARRIER_FREQUENCY_HZ"), cfg("IBC_SAMPLE_HZ")
DUTY = float(re.search(r"#define\s+IBC_CARRIER_DUTY_CYCLE\s+([\d.]+)", CONFIG)[1])
EDGE, TAIL, ITAIL, GUARD = (cfg("IBC_DET_EDGE_MS"), cfg("IBC_DET_TAIL_MS"),
                            cfg("IBC_DET_INTERNAL_TAIL_MS"), cfg("IBC_DET_GUARD_MS"))
WEAK_PCT, STRICT_PCT = cfg("IBC_DET_WEAK_COVER_PCT"), cfg("IBC_DET_DATA_COVER_PCT")


def protocol(marker, data, gap, pause_min, pause_max):
    """Packet timing derived exactly like common/ibc_protocol.h."""
    slot, data1 = data + gap, marker + gap
    data2, end_marker = data1 + slot, data1 + 2 * slot
    signal = end_marker + marker
    return SimpleNamespace(
        MARKER=marker, DATA=data, GAP=gap, PAUSE_MIN=pause_min, PAUSE_MAX=pause_max,
        SLOT=slot, DATA1=data1, DATA2=data2, END_MARKER=end_marker, SIGNAL=signal,
        FRAME=signal + gap,
        BURSTS={"BLUE": [(0, marker), (data2, data2 + data), (end_marker, signal)],
                "RED": [(0, marker), (data1, data1 + data), (end_marker, signal)]},
        DEFINES=[f"-DIBC_MARKER_MS={marker}", f"-DIBC_DATA_MS={data}", f"-DIBC_GAP_MS={gap}",
                 f"-DIBC_PAUSE_MIN_MS={pause_min}", f"-DIBC_PAUSE_MAX_MS={pause_max}"])


CUR = protocol(MARKER, DATA, GAP, PAUSE_MIN, PAUSE_MAX)  # configured timing
V1 = protocol(20, 20, 20, 60, 70)                         # timing of every recording
SLOT, DATA1, DATA2, END_MARKER = CUR.SLOT, CUR.DATA1, CUR.DATA2, CUR.END_MARKER
SIGNAL, FRAME, BURSTS = CUR.SIGNAL, CUR.FRAME, CUR.BURSTS
SPS = SAMPLE_HZ // 1000  # samples per millisecond


def style():
    plt.rcParams.update({
        "figure.dpi": 110, "savefig.dpi": 160, "font.size": 8.5,
        "axes.edgecolor": LIGHT, "axes.linewidth": 0.6, "axes.labelcolor": INK2,
        "xtick.color": INK2, "ytick.color": INK2,
        "xtick.major.width": 0.6, "ytick.major.width": 0.6,
        "axes.grid": True, "axes.axisbelow": True, "grid.color": GRID, "grid.linewidth": 0.6, "grid.linestyle": "-",
        "axes.spines.top": False, "axes.spines.right": False,
        "axes.titlesize": 9.5, "axes.titleweight": "bold", "axes.titlelocation": "left",
        "axes.titlecolor": INK, "legend.frameon": False,
        "figure.facecolor": "white", "axes.facecolor": "white",
        "savefig.bbox": "tight", "savefig.pad_inches": 0.08,
    })


def save(fig, name):
    OUT.mkdir(parents=True, exist_ok=True)
    fig.savefig(OUT / name)
    plt.close(fig)
    print("wrote", (OUT / name).relative_to(ROOT))


# ---------------------------------------------------------------- data access
def load_recording(path):
    """signal[samples, channels] (bool, True = carrier) of an A5 5C or A5 5B file."""
    b = Path(path).read_bytes()
    i, rows, n = 0, [], None
    while i + 6 <= len(b):
        if b[i] == 0xA5 and b[i + 1] == 0x5C and b[i + 3] == 100 and 1 <= b[i + 4] <= 32:
            nn = b[i + 4]
            mb, sb = (nn + 3) // 4, (nn + 7) // 8
            size = 6 + mb + 100 * sb
            if i + size > len(b):
                break
            d = b[i + 6 + mb:i + size]
            rows.extend(int.from_bytes(d[s * sb:(s + 1) * sb], "little") for s in range(100))
            n, i = nn, i + size
        elif b[i] == 0xA5 and b[i + 1] == 0x5B and b[i + 3] == 100:  # older: 5 inputs, 1 byte/sample
            if i + 106 > len(b):
                break
            rows.extend(b[i + 6:i + 106])
            n, i = 5, i + 106
        else:
            i += 1
    raw = np.array(rows, dtype=np.uint64)
    bits = ((raw[:, None] >> np.arange(n, dtype=np.uint64)[None, :]) & 1).astype(bool)
    return ~bits if cfg("IBC_RX_ACTIVE_LOW") else bits


def runs(x):
    """(value, start, length) for every run of equal values."""
    x = np.asarray(x).astype(np.int8)
    edges = np.flatnonzero(np.diff(x)) + 1
    starts, ends = np.r_[0, edges], np.r_[edges, len(x)]
    return [(bool(x[s]), int(s), int(e - s)) for s, e in zip(starts, ends)]


_TOOLS = {}


def tool(name, proto=CUR):
    """Compile a receiver host tool once per protocol (replay_detector / simulate_detector)."""
    key = (name, tuple(proto.DEFINES))
    if key not in _TOOLS:
        exe = Path(tempfile.mkdtemp()) / name
        subprocess.run(["cc", "-O2", *proto.DEFINES, "-I", str(ROOT / "receiver" / "main"),
                        "-I", str(ROOT / "common"), "-o", str(exe),
                        str(ROOT / "receiver" / "tools" / f"{name}.c"),
                        str(ROOT / "receiver" / "main" / "detector.c")], check=True)
        _TOOLS[key] = exe
    return _TOOLS[key]


def replay_states(path, ch):
    """Output of the current detector code (compiled for v1) as [(t_start_s, t_end_s, state)]."""
    out = subprocess.run([tool("replay_detector", V1), str(path), str(ch)],
                         capture_output=True, text=True, check=True).stdout
    changes = [(float(m[1]), m[2]) for m in re.finditer(r"t=\s*([\d.]+)s ch\d+ -> (\w+)", out)]
    spans, last_t, last_s = [], 0.0, "off"
    for t, s in changes + [(1e9, "off")]:
        if last_s != "off":
            spans.append((last_t, t, last_s))
        last_t, last_s = t, s
    return spans


def envelope(id_name, t_ms, start=0.0, stretch=0.0):
    on = np.zeros_like(t_ms, dtype=bool)
    for a, b in CUR.BURSTS[id_name]:
        on |= (t_ms >= start + a) & (t_ms < start + b + stretch)
    return on


def packet_train(id_name, t_ms, rng, first_start):
    """Envelope of a band that sends packets + random pauses from first_start."""
    on = np.zeros_like(t_ms, dtype=bool)
    starts, s = [], first_start
    while s < t_ms[-1]:
        on |= envelope(id_name, t_ms, s)
        starts.append(s)
        s += FRAME + rng.integers(PAUSE_MIN, PAUSE_MAX + 1)
    return on, starts


def bars(ax, intervals, y, h, color, **kw):
    ax.broken_barh([(a, b - a) for a, b in intervals], (y, h), color=color, lw=0, **kw)


def lane_axes(ax, labels, ylim):
    ax.set_ylim(*ylim)
    ax.set_yticks([y for y, _ in labels], [name for _, name in labels])
    ax.tick_params(axis="y", length=0)
    ax.grid(axis="y", visible=False)


# --------------------------------------------------------------- transmitter
def fig_tx_packet():
    fig, ax = plt.subplots(figsize=(9, 2.9))
    period = FRAME + PAUSE_MAX
    for row, (name, word) in enumerate((("RED", "10"), ("BLUE", "01"))):
        y = 1.5 - 1.3 * row
        bars(ax, BURSTS[name], y, 0.8, ID_COLOR[name])
        for k, (a, b) in enumerate(BURSTS[name]):
            ax.text((a + b) / 2, y + 0.4, f"{b - a}", color="white", ha="center", va="center",
                    fontsize=8, fontweight="bold")
        for bit, x0 in zip(word, (DATA1, DATA2)):
            ax.text(x0 + SLOT / 2, y - 0.12, f"bit {bit}", color=INK2, ha="center",
                    va="center", fontsize=8)
        ax.broken_barh([(FRAME, PAUSE_MIN)], (y + 0.3, 0.2), color=GRID, lw=0)
        ax.broken_barh([(FRAME + PAUSE_MIN, PAUSE_MAX - PAUSE_MIN)], (y + 0.3, 0.2),
                       color=LIGHT, lw=0, hatch="////", edgecolor=MUTED)
    lane_axes(ax, [(1.9, "RED\n(ID 1, data 10)"), (0.6, "BLUE\n(ID 0, data 01)")], (-0.3, 2.75))
    edges = [0, DATA1, DATA2, END_MARKER, FRAME]
    names = ["start marker", "data slot 1", "data slot 2", "end marker", ""]
    for x0, x1, label in zip(edges, edges[1:] + [None], names):
        ax.axvline(x0, color=LIGHT, lw=0.8, zorder=0)
        if x1 is not None:
            ax.text((x0 + x1) / 2, 2.55, label, ha="center", color=INK, fontsize=8.5)
    ax.text(FRAME + (PAUSE_MAX) / 2, 2.55, f"random pause\n{PAUSE_MIN}–{PAUSE_MAX} ms",
            ha="center", color=INK, fontsize=8.5, va="center")
    ax.text(SIGNAL + GAP / 2, 2.25, "final\ngap", ha="center", color=INK2, fontsize=7.5, va="center")
    ax.set_xlim(-5, period + 3)
    ax.set_xticks(range(0, period + 1, 2 * min(MARKER, DATA, GAP)))
    ax.set_xlabel("time from packet start [ms]   (filled = 125 kHz carrier ON, numbers = burst length in ms)")
    ax.set_title(f"Packet format: 3 bursts in 4 slots, frame {FRAME} ms + random pause "
                 f"→ period {FRAME + PAUSE_MIN}–{FRAME + PAUSE_MAX} ms")
    save(fig, "tx_packet.png")


def fig_tx_carrier():
    fig, (a1, a2) = plt.subplots(2, 1, figsize=(9, 4.2), gridspec_kw={"height_ratios": [1, 1.2]})
    t = np.linspace(-10, FRAME + 10, 20001)
    env = envelope("RED", t)
    a1.fill_between(t, 0, env, step="post", color=RED, lw=0)
    a1.plot(t, env, color=RED, lw=0.8, drawstyle="steps-post")
    a1.set_xlim(t[0], t[-1])
    a1.set_yticks([0, 1], ["OFF", "ON"])
    a1.set_xlabel("time [ms]")
    a1.set_title("RED packet: envelope (carrier ON / OFF)")
    a1.axvspan(DATA1 - 0.6, DATA1 + 0.6, color=GRID, lw=0)
    a1.annotate("zoom below", xy=(DATA1, 1.0), xytext=(DATA1 + 12, 1.12), color=INK2, fontsize=8,
                arrowprops=dict(arrowstyle="-", color=MUTED, lw=0.6), annotation_clip=False)
    a1.set_ylim(-0.1, 1.25)

    period_us = 1e6 / CARRIER_HZ
    tu = np.linspace(-40, 60, 20001)  # us around the start of data burst 1
    carrier = ((tu % period_us) < period_us * DUTY).astype(float)
    out = np.where(tu >= 0, carrier, 0.0)
    a2.plot(tu, out, color=RED, lw=1.2, drawstyle="steps-post")
    a2.plot(tu, (tu >= 0).astype(float), color=INK2, lw=0.8, drawstyle="steps-post")
    a2.text(-38, 1.08, "envelope (RMT level)", color=INK2, fontsize=8)
    a2.text(2, 1.18, f"output pin: {CARRIER_HZ / 1000:.0f} kHz carrier, period {period_us:.0f} µs, "
            f"{DUTY * 100:.0f} % duty", color=RED, fontsize=8)
    a2.set_ylim(-0.15, 1.35)
    a2.set_yticks([0, 1], ["0", "1"])
    a2.set_xlim(tu[0], tu[-1])
    a2.set_xlabel(f"time relative to the start of data burst 1 ({DATA1} ms) [µs]   (idealised)")
    a2.set_title("On-off keying: the RMT peripheral gates the carrier with the envelope")
    fig.tight_layout()
    save(fig, "tx_carrier.png")


def fig_tx_train():
    rng = np.random.default_rng(4)
    mean_period = FRAME + (PAUSE_MIN + PAUSE_MAX) / 2
    t = np.arange(0, round(6.2 * mean_period), 0.1)
    red, red_starts = packet_train("RED", t, rng, 0.07 * mean_period)
    blue, blue_starts = packet_train("BLUE", t, rng, 0.42 * mean_period)
    fig, ax = plt.subplots(figsize=(9, 2.8))
    for y, sig, color in ((2.2, red, RED), (1.1, blue, BLUE), (0.0, red | blue, INK2)):
        ax.fill_between(t, y, y + 0.8 * sig, step="post", color=color, lw=0)
    for s0, s1 in zip(red_starts, red_starts[1:]):
        ax.annotate("", xy=(s1, 3.12), xytext=(s0, 3.12),
                    arrowprops=dict(arrowstyle="<->", color=MUTED, lw=0.6))
        ax.text((s0 + s1) / 2, 3.2, f"{s1 - s0:.0f} ms", ha="center", color=INK2, fontsize=7.5)
    lane_axes(ax, [(2.6, "RED band"), (1.5, "BLUE band"), (0.4, "receiver input\n(both touching)")],
              (-0.15, 3.5))
    ax.set_xlim(0, t[-1])
    ax.set_xlabel("time [ms]")
    ax.set_title("Packet trains: every pause is drawn anew, so the two bands drift against each other")
    save(fig, "tx_packet_train.png")


def fig_tx_spectrum():
    rng = np.random.default_rng(1)
    fs = 2000.0
    t = np.arange(0, 600_000, 1000.0 / fs)  # 600 s in ms
    env, _ = packet_train("RED", t, rng, 0.0)
    x = env.astype(float) - env.mean()
    seg = 1 << 14
    win = np.hanning(seg)
    psd = np.zeros(seg // 2 + 1)
    count = 0
    for i in range(0, len(x) - seg, seg // 2):
        psd += np.abs(np.fft.rfft(x[i:i + seg] * win)) ** 2
        count += 1
    psd /= count
    f = np.fft.rfftfreq(seg, 1 / fs)
    db = 10 * np.log10(psd / psd.max() + 1e-12)
    fig, (a1, a2) = plt.subplots(1, 2, figsize=(9, 3.1), gridspec_kw={"width_ratios": [1.5, 1]})
    f_max = 5 * 1000 / DATA
    sel = (f > 0.3) & (f <= f_max)
    a1.plot(f[sel], db[sel], color=RED, lw=0.8)
    for k in range(1, 6):
        a1.axvline(1000 * k / DATA, color=LIGHT, lw=0.8, zorder=0)
    a1.text(0.56 * f_max, -6, f"nulls every {1000 // DATA} Hz:\nspectrum of one {DATA} ms burst (sinc)",
            color=INK2, fontsize=7.5, va="top")
    mean_period = FRAME + (PAUSE_MIN + PAUSE_MAX) / 2
    a1.annotate(f"packet rate ≈ {1000 / mean_period:.1f} Hz\n(mean period {mean_period:.0f} ms)",
                xy=(1000 / mean_period, -1), xytext=(0.21 * f_max, -2), color=INK2, fontsize=7.5, va="top",
                arrowprops=dict(arrowstyle="-", color=MUTED, lw=0.6))
    a1.set_ylim(-60, 3)
    a1.set_xlim(0, f_max)
    a1.set_xlabel("frequency offset from the carrier [Hz]")
    a1.set_ylabel("power [dB re. peak]")
    a1.set_title("Envelope spectrum (RED packet train, Welch)")
    harmonics = np.arange(1, 10, 2)
    fh = harmonics * CARRIER_HZ / 1000
    level = -20 * np.log10(harmonics)
    a2.vlines(fh, -40, level, color=RED, lw=2)
    a2.plot(fh, level, "o", color=RED, ms=5)
    for x, y, n in zip(fh, level, harmonics):
        a2.text(x, y + 2, f"{n}×\n{y:.1f} dB" if n > 1 else "fundamental", ha="center",
                fontsize=7.5, color=INK2)
    a2.set_ylim(-40, 12)
    a2.set_xlim(0, fh[-1] + 125)
    a2.set_xlabel("frequency [kHz]")
    a2.set_title("50 % square-wave carrier: odd harmonics")
    fig.tight_layout()
    save(fig, "tx_spectrum.png")


def fig_superposition():
    fig, axes = plt.subplots(1, 2, figsize=(9, 2.9), sharey=True)
    t = np.arange(-MARKER / 2, FRAME + 3.5 * DATA, 0.05)
    for ax, delta in zip(axes, (0, round(2.5 * DATA))):
        red = envelope("RED", t, 0)
        blue = envelope("BLUE", t, delta)
        for y, sig, color in ((2.2, red, RED), (1.1, blue, BLUE), (0.0, red | blue, PURPLE)):
            ax.fill_between(t, y, y + 0.8 * sig, step="post", color=color, lw=0)
        ax.set_xlim(t[0], t[-1])
        ax.set_xlabel("time [ms]")
        ax.set_title(f"BLUE starts {delta} ms after RED" +
                     (" → data word 11 (purple)" if delta == 0 else " → union of both templates"))
    lane_axes(axes[0], [(2.6, "RED"), (1.5, "BLUE"), (0.4, "receiver\n(OR)")], (-0.2, 3.2))
    axes[1].tick_params(axis="y", length=0)
    axes[1].grid(axis="y", visible=False)
    fig.suptitle("Two bands on one field: the receiver sees the logical OR of both envelopes",
                 x=0.01, ha="left", fontsize=9.5, fontweight="bold", color=INK)
    fig.tight_layout()
    save(fig, "tx_superposition.png")


# ------------------------------------------------------------------ receiver
def first_rise(sig, t0_s, search_ms=5):
    i = int(t0_s * SAMPLE_HZ)
    seg = sig[i - search_ms * SPS:i + search_ms * SPS]
    return i - search_ms * SPS + int(np.argmax(seg))


def packet_excerpt(file, ch, t0_s, before=10, after=170):
    """Excerpt of a recording (protocol v1) around the first rising edge near t0_s."""
    sig = load_recording(REC / file)[:, ch]
    i0 = first_rise(sig, t0_s)
    seg = sig[i0 - before * SPS:i0 + after * SPS]
    t = (np.arange(len(seg)) - before * SPS) / SPS
    return t, seg, sig, i0


def fig_rx_packets():
    fig, axes = plt.subplots(2, 1, figsize=(9, 3.6), sharex=True)
    for ax, (name, file, ch, t0) in zip(axes, (("RED", "all25_red.bin", 24, 40.377),
                                              ("BLUE", "all25_hold.bin", 4, 68.825))):
        t, seg, _, _ = packet_excerpt(file, ch, t0)
        ax.fill_between(t, 0.35, 0.35 + seg, step="post", color=INK2, lw=0)
        bars(ax, V1.BURSTS[name], 0.0, 0.22, ID_COLOR[name])
        for v, s, l in runs(seg):
            if v and l >= 5 * SPS:
                ax.text(t[s] + l / SPS / 2, 1.42, f"{l / SPS:.1f}", ha="center", fontsize=7.5, color=INK2)
        lane_axes(ax, [(0.85, "recorded"), (0.11, f"nominal\n{name} (v1)")], (-0.05, 1.6))
        ax.set_title(f"{name} packet, receiver input {ch + 1} ({file}); numbers = measured ON length in ms")
    axes[-1].set_xlabel(f"time from first rising edge [ms]   (raw samples at {SAMPLE_HZ} Hz; "
                        f"protocol v1, {V1.DATA} ms bursts)")
    axes[-1].set_xlim(-10, 170)
    fig.tight_layout()
    save(fig, "rx_packets.png")


def fig_rx_sampling():
    t, seg, sig, i0 = packet_excerpt("all25_red.bin", 24, 40.377, before=0, after=60)
    lo, hi = 16, 26
    sel = (t >= lo) & (t < hi)
    fig, ax = plt.subplots(figsize=(9, 2.6))
    ax.plot(t[sel], seg[sel] + 0.0, "o", color=INK2, ms=3, label=f"raw samples ({1000 / SAMPLE_HZ * 1000:.0f} µs)")
    # 1 ms majority bins as in detector_feed(): ON if >= half of the samples
    edges = np.arange(lo, hi + 1)
    bins = [seg[(t >= a) & (t < a + 1)].mean() >= 0.5 for a in edges[:-1]]
    ax.step(edges, list(bins) + [bins[-1]], where="post", color=RED, lw=1.6, label="1 ms history bins")
    ax.axvline(V1.MARKER, color=INK, lw=0.8)
    ax.text(V1.MARKER + 0.1, 0.55, "nominal end\nof the start marker", fontsize=7.5, color=INK)
    fall = next((t[s] for v, s, l in runs(seg) if not v and t[s] > 5), None)
    if fall is not None:
        ax.text(fall + 0.1, 0.15, f"recorded end {fall:.1f} ms\n(front-end tail +{fall - V1.MARKER:.1f} ms)",
                fontsize=7.5, color=INK2)
    ax.set_xlim(lo, hi)
    ax.set_ylim(-0.15, 1.2)
    ax.set_yticks([0, 1], ["OFF", "ON"])
    ax.set_xlabel("time from first rising edge [ms]")
    ax.legend(loc="upper right", ncol=2)
    ax.set_title(f"Sampling and decimation: {SPS} samples per ms → majority vote → 1 bit per ms "
                 f"(recording, protocol v1)")
    save(fig, "rx_sampling.png")


def fig_rx_template_fit():
    t, seg, sig, i0 = packet_excerpt("all25_red.bin", 24, 40.377, before=20, after=180)
    ms = np.arange(-20, 180)
    hist = np.array([seg[(t >= a) & (t < a + 1)].mean() >= 0.5 for a in ms])
    s = 0  # fitted phase = first rising edge (1 ms grid)
    fig, (a1, a2) = plt.subplots(2, 1, figsize=(9, 4.4), sharex=True,
                                 gridspec_kw={"height_ratios": [1.5, 1]})
    for ax in (a1, a2):
        ax.bar(ms + 0.5, hist * 0.8, width=1.0, bottom=2.2, color=INK2, lw=0)
    lo_win = s - EDGE - GUARD
    hi_win = s + V1.SIGNAL + TAIL + EDGE + GUARD
    cores = [(s + a + EDGE, s + b - EDGE) for a, b in V1.BURSTS["RED"]]
    allowed = [(s + a - EDGE, s + b + (TAIL if k == 2 else ITAIL) + EDGE)
               for k, (a, b) in enumerate(V1.BURSTS["RED"])]
    bars(a1, cores, 1.45, 0.45, RED)
    bars(a1, allowed, 0.8, 0.45, RED, alpha=0.35)
    off, cur = [], lo_win
    for a, b in allowed:
        off.append((cur, a))
        cur = b
    off.append((cur, hi_win))
    bars(a1, off, 0.15, 0.45, LIGHT, hatch="////", edgecolor=MUTED)
    lane_axes(a1, [(2.6, "1 ms history"), (1.67, "ON cores"), (1.02, "ON allowed\n(edge, tail)"),
                   (0.37, "OFF evidence")], (0, 3.15))
    for (a, b), (ca, cb) in zip(V1.BURSTS["RED"], cores):
        cov = hist[(ms >= ca) & (ms < cb)].mean() * 100
        a1.text((ca + cb) / 2, 3.05, f"{cov:.0f} %", ha="center", fontsize=7.5, color=INK2)
    a1.set_title(f"RED template (v1) at the fitted phase: cores covered, gaps quiet → valid RED packet "
                 f"(edge ±{EDGE} ms, tail {ITAIL}/{TAIL} ms, guard {GUARD} ms)")
    bcores = [(s + a + EDGE, s + b - EDGE) for a, b in V1.BURSTS["BLUE"]]
    bars(a2, bcores, 1.2, 0.6, BLUE)
    for ca, cb in bcores:
        cov = hist[(ms >= ca) & (ms < cb)].mean() * 100
        a2.text((ca + cb) / 2, 3.05, f"{cov:.0f} %", ha="center", fontsize=7.5,
                color=INK if cov < WEAK_PCT else INK2, fontweight="bold" if cov < WEAK_PCT else None)
    lane_axes(a2, [(2.6, "1 ms history"), (1.5, "BLUE cores")], (0.9, 3.25))
    ca, cb = bcores[1]
    data_cov = hist[(ms >= ca) & (ms < cb)].mean() * 100
    a2.set_title(f"BLUE template at the same phase: data core {data_cov:.0f} % covered "
                 f"(< {WEAK_PCT} %) → no BLUE candidate")
    a2.set_xlabel("history time relative to the fitted packet start [ms]")
    a2.set_xlim(-15, 175)
    fig.tight_layout()
    save(fig, "rx_template_fit.png")


def fig_rx_artifacts():
    examples = (
        ("Front-end tail and a short echo after the packet", "all25_hold.bin", 4, 68.143, -10, 200),
        ("Saturation: continuous carrier right after a valid packet", "touch_seq_1120.bin", 2, 25.975, -10, 700),
        ("Flutter: chopped carrier with sub-2 ms dropouts", "touch_seq_1120.bin", 2, 27.70, -10, 450),
    )
    fig, axes = plt.subplots(len(examples), 1, figsize=(9, 4.8))
    for ax, (title, file, ch, t0, a, b) in zip(axes, examples):
        sig = load_recording(REC / file)[:, ch]
        i0 = first_rise(sig, t0)
        seg = sig[i0 + a * SPS:i0 + b * SPS]
        t = np.arange(len(seg)) / SPS + a
        ax.fill_between(t, 0, seg, step="post", color=INK2, lw=0)
        ax.set_xlim(a, b)
        ax.set_ylim(-0.05, 1.15)
        ax.set_yticks([0, 1], ["OFF", "ON"])
        ax.set_title(f"{title}  ({file}, input {ch + 1})")
    axes[-1].set_xlabel("time [ms]")
    fig.tight_layout()
    save(fig, "rx_artifacts.png")


def v1_recordings():
    return sorted(REC.glob("all25_*.bin")) + sorted(REC.glob("touch_seq_*.bin")) + \
        [REC / "test25fw_10boards.bin", REC / "blue_freeze4000.bin"]


def fig_rx_pulse_widths():
    on_len, off_len = [], []
    for path in v1_recordings():
        sig = load_recording(path)
        for ch in range(sig.shape[1]):
            if sig[:, ch].mean() > 0.5:  # stuck input
                continue
            r = runs(sig[:, ch])
            for v, s, l in r[1:-1]:
                (on_len if v else off_len).append(l / SPS)
    on_len, off_len = np.array(on_len), np.array(off_len)
    fig, (a1, a2) = plt.subplots(2, 1, figsize=(9, 4.2))
    a1.hist(on_len[on_len <= 40], bins=np.arange(0, 40.2, 1000 / SAMPLE_HZ), color=INK2, lw=0)
    a1.axvline(V1.DATA, color=RED, lw=1)
    a1.text(V1.DATA - 0.4, a1.get_ylim()[1] * 0.85, f"nominal {V1.DATA} ms", color=INK, ha="right", fontsize=8)
    bursts = on_len[(on_len >= 17) & (on_len <= 27)]
    a1.set_title(f"ON run lengths (all v1 recordings): bursts median {np.median(bursts):.1f} ms "
                 f"(IQR {np.percentile(bursts, 25):.1f}–{np.percentile(bursts, 75):.1f} ms), "
                 f"n = {len(bursts)}; short spikes and echoes below 12 ms")
    a1.set_xlim(0, 40)
    a1.set_ylabel("count")
    a2.hist(off_len[off_len <= 110], bins=np.arange(0, 110.2, 1000 / SAMPLE_HZ), color=INK2, lw=0)
    top = a2.get_ylim()[1]
    for x, label in ((V1.GAP, "gap"), (V1.GAP + V1.SLOT, "gap + empty slot")):
        a2.axvline(x, color=RED, lw=1)
        a2.text(x + 0.6, top * 0.85, f"{label}\n{x} ms", color=INK, fontsize=7.5)
    a2.axvspan(V1.GAP + V1.PAUSE_MIN, V1.GAP + V1.PAUSE_MAX, color=RED, alpha=0.15, lw=0)
    a2.text(V1.GAP + V1.PAUSE_MAX + 0.6, top * 0.85,
            f"final gap + pause\n{V1.GAP + V1.PAUSE_MIN}–{V1.GAP + V1.PAUSE_MAX} ms",
            color=INK, fontsize=7.5)
    a2.set_xlim(0, 110)
    a2.set_ylabel("count")
    a2.set_xlabel("run length [ms]")
    a2.set_title("OFF run lengths: every gap is shortened by the burst tail")
    fig.tight_layout()
    save(fig, "rx_pulse_widths.png")


def fig_rx_timeline():
    examples = (("all25_red.bin", 24, 39.45, 41.45, "one RED band"),
                ("all25_purple3_sticky.bin", 2, 28.55, 30.05, "RED and BLUE band at once"))
    fig, axes = plt.subplots(len(examples), 1, figsize=(9, 3.6))
    for ax, (file, ch, t0, t1, what) in zip(axes, examples):
        sig = load_recording(REC / file)[:, ch]
        i0, i1 = int(t0 * SAMPLE_HZ), int(t1 * SAMPLE_HZ)
        t = np.arange(i0, i1) / SAMPLE_HZ
        ax.fill_between(t, 0.6, 0.6 + 0.8 * sig[i0:i1], step="post", color=INK2, lw=0)
        for a, b, state in replay_states(REC / file, ch):
            a, b = max(a, t0), min(b, t1)
            if b > a:
                ax.broken_barh([(a, b - a)], (0.05, 0.35), color=ID_COLOR[state], lw=0)
                ax.text((a + b) / 2, 0.225, state, color="white", ha="center", va="center",
                        fontsize=8, fontweight="bold")
        lane_axes(ax, [(1.0, "receiver\ninput"), (0.225, "displayed")], (0, 1.5))
        ax.set_xlim(t0, t1)
        ax.set_title(f"{what}: input {ch + 1} of {file} (protocol v1), decoded by the current detector")
    axes[-1].set_xlabel("recording time [s]")
    fig.tight_layout()
    save(fig, "rx_timeline.png")


def fig_rx_latency():
    out = subprocess.run([tool("simulate_detector"), "2000", "2", "1", "--csv"],
                         capture_output=True, text=True, check=True).stdout
    rows = [line.split(",") for line in out.split()]
    fig, (a1, a2) = plt.subplots(1, 2, figsize=(9, 3.0))
    for name in ("RED", "BLUE", "PURPLE"):
        lat = np.sort([float(r[1]) for r in rows if r[0] == name and float(r[1]) >= 0])
        rel = np.sort([float(r[2]) for r in rows if r[0] == name and float(r[2]) >= 0])
        y = np.arange(1, len(lat) + 1) / len(lat) * 100
        a1.plot(lat, y, color=ID_COLOR[name], lw=2,
                label=f"{name}: median {np.median(lat):.0f}, max {lat[-1]:.0f} ms")
        a2.plot(rel, np.arange(1, len(rel) + 1) / len(rel) * 100, color=ID_COLOR[name], lw=2,
                label=f"{name}: median {np.median(rel):.0f} ms")
    a1.set_xlabel("touch → correct colour shown [ms]")
    a1.set_ylabel("trials [%]")
    lat_max = max(float(r[1]) for r in rows)
    a1.set_xlim(0, max(1500, 500 * np.ceil(lat_max / 500)))
    a1.legend(loc="lower right")
    a1.set_title("Detection latency (simulated, 2000 touches each)")
    a2.set_xlabel("release → display off [ms]")
    a2.set_xlim(0, 300)
    a2.legend(loc="upper left")
    a2.set_title(f"Release latency (quiet release {cfg('IBC_QUIET_RELEASE_MS')} ms)")
    fig.tight_layout()
    save(fig, "rx_latency.png")


def fig_rx_alias():
    """Best coverage of the other ID's cores by a periodic train of one ID."""
    res = 0.1
    p_max = max(100, 2 * PAUSE_MAX)
    pauses = np.arange(0, p_max + 0.5, 0.5)
    stretch = 2.0
    best = []
    for p in pauses:
        period = FRAME + p
        t = np.arange(-period, 3 * period, res)
        worst_over_dirs = 0.0
        for src, dst in (("RED", "BLUE"), ("BLUE", "RED")):
            on = np.zeros_like(t, dtype=bool)
            for n in range(-1, 4):
                on |= envelope(src, t, n * period, stretch)
            cores = [(a + EDGE, b - EDGE) for a, b in BURSTS[dst]]
            prefix = np.r_[0, np.cumsum(on)]
            phases = np.arange(-SIGNAL, period, res)
            cov = np.ones_like(phases)
            for a, b in cores:
                i0 = np.round((phases + a - t[0]) / res).astype(int)
                i1 = np.round((phases + b - t[0]) / res).astype(int)
                cov = np.minimum(cov, (prefix[i1] - prefix[i0]) / (i1 - i0))
            worst_over_dirs = max(worst_over_dirs, cov.max())
        best.append(worst_over_dirs * 100)
    fig, ax = plt.subplots(figsize=(9, 2.8))
    ax.axvspan(PAUSE_MIN, PAUSE_MAX, color=GRID, lw=0)
    ax.text((PAUSE_MIN + PAUSE_MAX) / 2, 104, "configured\npause", ha="center", fontsize=7.5, color=INK2)
    ax.plot(pauses, best, color=PURPLE, lw=2)
    for y, label in ((WEAK_PCT, "weak-fit limit"), (STRICT_PCT, "strict-fit limit")):
        ax.axhline(y, color=MUTED, lw=0.8)
        ax.text(p_max - 1, y + 1.5, label, ha="right", fontsize=7.5, color=INK2)
    ax.set_xlim(0, p_max)
    ax.set_ylim(0, 115)
    ax.set_xlabel("random pause [ms]  (period = frame + pause)")
    ax.set_ylabel("worst core coverage [%]")
    best = np.array(best)
    ax.annotate(f"full alias at pause = one data slot ({SLOT} ms):\n"
                f"RED every {FRAME + SLOT} ms looks exactly like BLUE", xy=(SLOT, 100),
                xytext=(PAUSE_MAX + 0.05 * p_max, 92), color=INK, fontsize=7.5, va="center",
                arrowprops=dict(arrowstyle="-", color=MUTED, lw=0.6))
    i = int(np.argmax((pauses > SLOT) & (best < (WEAK_PCT + STRICT_PCT) / 2)))
    ax.annotate("partial overlap only: the OFF-evidence\ncheck (whole_fit) rejects these phases",
                xy=(pauses[i], best[i]), xytext=(PAUSE_MAX + 0.05 * p_max, 66), color=INK,
                fontsize=7.5, va="center", arrowprops=dict(arrowstyle="-", color=MUTED, lw=0.6))
    ax.set_title(f"Why the pause must be ≥ {SLOT + 20} ms (one data slot + 20 ms): best coverage of the\n"
                 "OTHER ID's three ON cores by two consecutive packets (bursts +2 ms tail)")
    save(fig, "rx_alias.png")


def main():
    style()
    fig_tx_packet()
    fig_tx_carrier()
    fig_tx_train()
    fig_tx_spectrum()
    fig_superposition()
    if (REC / "all25_red.bin").exists():
        fig_rx_packets()
        fig_rx_sampling()
        fig_rx_template_fit()
        fig_rx_artifacts()
        fig_rx_pulse_widths()
        fig_rx_timeline()
    else:
        print(f"No recordings in {REC}: keeping the figures of recorded signals.")
    fig_rx_latency()
    fig_rx_alias()


if __name__ == "__main__":
    main()
