# IBCmemory V1.0 – Design Files

Enclosure of the IBCmemory demonstrator V1.0, designed in Autodesk Fusion.
Every part is provided as Fusion source file and as an STL mesh of the
assembled part (millimetres); the tile is also provided as STEP.

| File | Content |
|------|---------|
| [`IBCmemory_receiver_board_v1.0.f3z`](IBCmemory_receiver_board_v1.0.f3z) | Fusion archive of the game board |
| [`IBCmemory_receiver_board_v1.0.stl`](IBCmemory_receiver_board_v1.0.stl) | game board, assembled |
| [`IBCmemory_receiver_tile_v1.0.f3d`](IBCmemory_receiver_tile_v1.0.f3d) | Fusion design of one tile |
| [`IBCmemory_receiver_tile_v1.0.step`](IBCmemory_receiver_tile_v1.0.step) | tile, both bodies as separate solids |
| [`IBCmemory_receiver_tile_v1.0.stl`](IBCmemory_receiver_tile_v1.0.stl) | tile, assembled |
| [`IBCmemory_transmitter_wristband_v1.0.f3d`](IBCmemory_transmitter_wristband_v1.0.f3d) | Fusion design of the wristband housing |
| [`IBCmemory_transmitter_wristband_v1.0.stl`](IBCmemory_transmitter_wristband_v1.0.stl) | wristband housing, assembled |

GitHub shows the STL files in an interactive 3D viewer.

## Receiver board

The game board measures 340 × 360 × 55.5 mm and holds the 5 × 5 tiles.
Because it is larger than the build plate of common 3D printers, it is
split into four quarters of 170 × 180 mm:

| Part | Count | Size (mm) |
|------|-------|-----------|
| base | 4 | 170 × 180 × 30.5 |
| lid with the openings for the tiles | 4 | 170 × 180 × 25 |
| inner strut, joins the quarters in the centre | 1 | 102 × 152 × 7 |
| outer strut, joins two quarters along the outer wall | 4 | 104 × 7 × 4 and 7 × 134.2 × 4 |
| central support below the lids | 1 | 80 × 94.5 × 8 |
| pin between base and lid | 12 | Ø 4.2 × 7 |

## Receiver tile

Each of the 25 tiles (60 × 60 × 24.5 mm) consists of two bodies, named in
the STEP file:

* `Transparent_Module`: the outer frame, printed in translucent material,
  which carries the light of the field's LEDs.
* `Receiver_Module`: the inner module (50 × 50 mm).

## Transmitter wristband

Housing of the wrist-worn transmitter, 40 × 52 × 15 mm as assembled. It is
worn on a wrist strap.

## Printing

The prototype was printed on a Bambu Lab X1E with a 0.4 mm nozzle, 0.2 mm
layer height and 15 % infill:

| Part | Material |
|------|----------|
| lids | PLA, black |
| tile frames (`Transparent_Module`) | PETG, translucent |
| struts | PETG |
| central support | PETG-CF |

Supports were enabled for the board parts.

## Single parts for printing

The STL files contain each assembly in one mesh. For printing, export the
single bodies from the Fusion files (right-click a body, *Save As Mesh*),
or load the STEP file of the tile into the slicer, which keeps both bodies
separate.
