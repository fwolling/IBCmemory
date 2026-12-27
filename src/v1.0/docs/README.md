# docs – figures

[`figures/`](figures/) holds every figure used in the READMEs.
[`make_figures.py`](make_figures.py) regenerates all of them from the code
and the data:

```sh
python3 -m venv .venv && .venv/bin/pip install numpy matplotlib
.venv/bin/python docs/make_figures.py      # from the repository root, needs `cc`
```

* Protocol timing is read from `common/ibc_config.h`, so the transmitter
  figures follow any change of the packet format.
* The receiver figures use the recordings in `receiver/rec/`. These were
  made with protocol v1 (20 ms bursts), so the script draws them with the v1
  timing and compiles the replay tool for v1 (receiver README, section 13).
* Decoded states and latencies come from the real detector: the script
  compiles `receiver/tools/replay_detector.c` and
  `receiver/tools/simulate_detector.c` with `main/detector.c`.

| Figure | Shows | Source |
|--------|-------|--------|
| `tx_packet.png` | packet format of RED and BLUE | config |
| `tx_carrier.png` | envelope and 125 kHz carrier (OOK) | config |
| `tx_packet_train.png` | two bands with random pauses, and their OR | config, simulated |
| `tx_spectrum.png` | envelope spectrum (Welch) and carrier harmonics | config, simulated |
| `tx_superposition.png` | OR of RED and BLUE at two offsets | config |
| `rx_packets.png` | recorded RED and BLUE packets vs nominal | `all25_red.bin`, `all25_hold.bin` |
| `rx_sampling.png` | 5 kHz samples and 1 ms majority bins at a burst edge | `all25_red.bin` |
| `rx_template_fit.png` | ON cores, allowed ON regions and OFF evidence on a real packet | `all25_red.bin` |
| `rx_artifacts.png` | tail and echo, saturation, flutter | `all25_hold.bin`, `touch_seq_1120.bin` |
| `rx_pulse_widths.png` | ON/OFF run-length histograms | all current-protocol recordings |
| `rx_timeline.png` | raw input and decoded colour over time | `all25_red.bin`, `all25_purple3_sticky.bin`, replay |
| `rx_latency.png` | detection and release latency distributions | `simulate_detector` (2000 trials, 2 ms stretch) |
| `rx_alias.png` | why the random pause must be ≥ one data slot + 20 ms | config |

Colours: red `#e34948`, blue `#2a78d6`, purple `#a8329a` for the band
colours (checked for colour-vision deficiencies), neutral grey for raw
signals.
