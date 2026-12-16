# ArticulatedClockwork

Procedural articulated rigid-hierarchy glTF 2.0 benchmark asset for `taa_harness`,
generated deterministically by `make_articulated_clockwork.py`.

## Design

- **Rigid multi-node hierarchy (3 levels, 9 nodes, 7 animated, 0 skins, 0 morph targets, `extensionsRequired: []`):**
  - `ClockworkRoot` -> `BaseFrame` (static machined housing & guide rail)
  - `ClockworkRoot` -> `MainDriveGear` (`+Z` rotation) -> `CrankArm` (oscillating rotation) -> `PlanetaryPinion` (`-Z` rotation)
  - `ClockworkRoot` -> `CounterGear` (`-Z` rotation) -> `EccentricBlock` (radial translation)
  - `ClockworkRoot` -> `CrossheadShuttle` (horizontal translation)
  - `ClockworkRoot` -> `EscapementPendulum` (rocking rotation)
- **Active motion from `t = 0.0 s`:** Smooth periodic `4.0 s` clip (`ClockworkCycle`) with full non-zero velocity at `t = 0.0 s` (no stationary intro).
- **PBR textures:** Procedurally generated `512x512` 2×2 atlas (baseColor JPEG + lossless PNG metallicRoughness and tangent-space normal maps).

## Regenerating

```bash
python3 tools/taa/models/ArticulatedClockwork/make_articulated_clockwork.py
```

## License

Copyright (C) 2026 The Android Open Source Project. Licensed under the Apache License, Version 2.0.
