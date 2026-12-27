# IBCmemory
## Exploring Interaction through Identity-Bearing Touch

<img src="fig/IBCmemory_demonstrator_v1.0_individual.jpg" alt="IBCmemory demonstrator V1.0: red and blue fields require the touch of the corresponding player" width="400" /> <img src="fig/IBCmemory_demonstrator_v1.0_collaborative.jpg" alt="IBCmemory demonstrator V1.0: purple fields require both players to collaborate" width="400" />

*Two users playing IBCmemory: illuminated red and blue fields require the touch of the corresponding player (left), while purple fields require both players to collaborate (right). Each user wears a wristband transmitter, while each of the 25 fields houses an individual IBC receiver.*

### Description
What if a Memory game could tell whose hand is touching the field? The same game could respond differently to each player and require them to act together. *IBCmemory* serves as a platform for exploring identity-bearing touch interaction through Intra-Body Communication (IBC), using cooperative play as a demonstration context. Wrist-worn devices transmit color-specific codes through the players' bodies, which receivers embedded in the board detect during contact. The decoded identity determines each field's LED feedback and enables coordinated touches on shared fields. Visitors cooperate to find matching color pairs and experience how the same field responds to different players. The demonstration also presents the custom transmitter and receiver hardware, from body coupling to recovery of the player's code. The prototype showcases how identity conveyed through touch, without a separate identification step, can shape individual actions and shared control.<br/>
In this GitHub repository, we provide the design files of the enclosure and the source code of the demonstrator prototype. We encourage researchers to replicate, adapt, and improve on our work, and to explore identity-bearing touch interaction with IBC. The design files and source code are made available for download below. The prototype is described in our paper: <a href="https://doi.org/10.1145/3861188.3861260" target="_blank">IBCmemory: Exploring Interaction through Identity-Bearing Touch</a>.

### Disclaimer
You may use the design files and source code of the developed prototype for scientific, non-commercial purposes, provided that you give credit to the owners when publishing any work based on it. We would also be very interested to hear back from you if you use our prototype or files in any way and are happy to answer any questions or address any remarks related to it.

### History
#### <a href="#demonstrator-1v0">Demonstrator V1.0 - 2026-12-01</a>
The *IBCmemory* demonstrator was presented at the <a href="https://www.mum-conf.org/2026/" target="_blank">MUM</a> conference in Glasgow, United Kingdom, December 01-04, 2026.

### <a id="demonstrator-1v0">Demonstrator V1.0</a>
The first version of the *IBCmemory* demonstrator comes with a game board of 5 × 5 tiles and two wrist-worn transmitters, assigned to the red and the blue team. The board creates ten red, ten blue, four purple, and one rainbow field. Players select a pair by simultaneously touching two fields of their own color, purple fields require input from both players simultaneously, and the rainbow field briefly reveals the entire board.

<img src="fig/IBCmemory_signal_flow_v1.0.png" alt="Flow diagram of the signals traveling through the circuits of the transmitter and the receiver" width="800" />

*Flow diagram illustrating the signals traveling through the circuits of the transmitter (left) and the receiver (right).*

- **Wearable transmitter:** An ESP32 drives an LC tank resonator (7.2 mH, 200 pF) with a modulated 3.3 V carrier signal, which boosts the amplitude to approximately 12 V. The signal electrode contacts the user's skin, while the ground electrode faces the environment. The transmitter ID is encoded using OOK with a sequence of four carrier bursts: an initiating burst, two data bits, and a terminating burst.
- **Stationary receiver board:** Each of the 25 tiles is equipped with a receiver circuit and an LED strip, controlled by an ESP32 microcontroller. The received signal passes an LC resonator tuned to the carrier, an amplifier, an envelope detector, and a Schmitt trigger. The microcontroller analyzes the OOK pulse patterns to identify the contacted transmitter and updates the LEDs according to the game logic.

#### Citation
"[IBCmemory: Exploring Interaction through Identity-Bearing Touch](https://doi.org/10.1145/3861188.3861260)", Selina Breuer, <a href="https://informatics.tuwien.ac.at/people/florian-wolling/" target="_blank">Florian Wolling</a>, and <a href="https://informatics.tuwien.ac.at/people/florian-michahelles/" target="_blank">Florian Michahelles</a>. In *Proceedings of the 25th International Conference on Mobile and Ubiquitous Multimedia (<a href="https://www.mum-conf.org/2026/" target="_blank">MUM '26</a>)*, Glasgow, United Kingdom, ACM, December 01-04, 2026, pp. 671-673. <a href="https://doi.org/10.1145/3861188.3861260" target="_blank">https://doi.org/10.1145/3861188.3861260</a>

#### Design Files
The enclosure was designed in Autodesk Fusion and 3D-printed. The folder [case/v1.0](case/v1.0/) contains the Fusion source files and an STL mesh of each assembled part; details on the parts and on printing are given in its [README](case/v1.0/README.md).

| Part | Files | Description |
|------|-------|-------------|
| Receiver board | `IBCmemory_receiver_board_v1.0` (.f3z, .stl) | game board of 340 × 360 mm, printed as four quarters (base and lid) joined by struts |
| Receiver tile | `IBCmemory_receiver_tile_v1.0` (.f3d, .step, .stl) | one of the 25 tiles: translucent frame for the LED light and inner receiver module |
| Transmitter wristband | `IBCmemory_transmitter_wristband_v1.0` (.f3d, .stl) | housing of the wrist-worn transmitter |

#### Source Code
The firmware is written in C for <a href="https://docs.espressif.com/projects/esp-idf/" target="_blank">ESP-IDF</a> 5.5. The folder [src/v1.0](src/v1.0/) contains the following parts; the protocol, the detector, the game, and the build instructions are documented in its [README](src/v1.0/README.md).

| Folder | Hardware | Content |
|--------|----------|---------|
| [transmitter](src/v1.0/transmitter/) | wristband, ESP32-C6 | generation of the OOK packets of the RED and BLUE transmitter |
| [receiver](src/v1.0/receiver/) | game board, ESP32-S3 | sampling of the 25 receiver inputs, template-matching detector, memory game, and LED feedback |
| [common](src/v1.0/common/) | – | protocol and configuration shared by transmitter and receiver |
| [receiver/tools](src/v1.0/receiver/tools/) | PC | live signal viewer (Python), replay and simulation of the detector (C) |
| [docs](src/v1.0/docs/) | – | figures of the documentation and their generator |
