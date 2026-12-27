# docs – figures

[`figures/`](figures/) holds every figure used in the READMEs.
[`make_figures.py`](make_figures.py) regenerates them from the code:

```sh
cd src/v1.0
python3 -m venv .venv && .venv/bin/pip install numpy matplotlib
.venv/bin/python docs/make_figures.py      # needs a C compiler (cc)
```

* Protocol timing is read from `common/ibc_config.h`, so the transmitter
  figures follow any change of the packet format.
* Decoded states and latencies come from the real detector: the script
  compiles `receiver/tools/replay_detector.c` and
  `receiver/tools/simulate_detector.c` with `receiver/main/detector.c`.
* The figures of recorded signals (`rx_packets`, `rx_sampling`,
  `rx_template_fit`, `rx_artifacts`, `rx_pulse_widths`, `rx_timeline`) were
  made from recordings of the prototype board, which are not part of this
  repository. Without them the script keeps these figures as they are. The
  recordings use protocol v1 (20 ms bursts), so the script draws them with
  the v1 timing and compiles the replay tool for v1 (receiver README,
  section 13).

| Figure | Shows | Source |
|--------|-------|--------|
| `tx_packet.png` | packet format of RED and BLUE | config |
| `tx_carrier.png` | envelope and 125 kHz carrier (OOK) | config |
| `tx_packet_train.png` | two bands with random pauses, and their OR | config, simulated |
| `tx_spectrum.png` | envelope spectrum (Welch) and carrier harmonics | config, simulated |
| `tx_superposition.png` | OR of RED and BLUE at two offsets | config |
| `rx_packets.png` | recorded RED and BLUE packets vs nominal | recordings, RED and BLUE band |
| `rx_sampling.png` | 5 kHz samples and 1 ms majority bins at a burst edge | recording, RED band |
| `rx_template_fit.png` | ON cores, allowed ON regions and OFF evidence on a real packet | recording, RED band |
| `rx_artifacts.png` | tail and echo, saturation, flutter | recordings, firm and repeated touches |
| `rx_pulse_widths.png` | ON/OFF run-length histograms | all v1 recordings of the board |
| `rx_timeline.png` | raw input and decoded colour over time | recordings, RED band and both bands, replay |
| `rx_latency.png` | detection and release latency distributions | `simulate_detector` (2000 trials, 2 ms stretch) |
| `rx_alias.png` | why the random pause must be ≥ one data slot + 20 ms | config |

Colours: red `#e34948`, blue `#2a78d6`, purple `#a8329a` for the band
colours (checked for colour-vision deficiencies), neutral grey for raw
signals.
