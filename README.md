# Real ERS 2026 (vmknolle.superclip-2026)

Current version in this repository: **1.0.4** (code = current state, may be newer than the last release).

## Released packages
- (no package in this repository yet - see the addon browser)

## Licence
**All rights reserved** - vmknolle Addon License 1.1 (`LICENSE`): free to download, install and play privately (videos and
streams included) - **only with the official Swofty Launcher** (no other launchers, loaders or clones). Re-uploading, sharing, modifying, reusing the code and any commercial use only with the author's written
permission - ask in the issues of this repository. Versions released before 2026-12-02 stay under the MIT License (their
LICENSE file is kept in `releases/`). Not affiliated with Electronic Arts, Codemasters, Formula One or Swofty.


## Build
Build: `./build.sh` (zig 0.15, x86_64-windows-gnu) -> `native/*.dll`; the Swofty SDK headers are in `include/swofty/` (MIT, see THIRD_PARTY_NOTICES.md).

---

# Real ERS 2026

Real 2026 ERS for the stock 2026 cars (player and AI): FIA deploy curve, 250 kW / Boost rules, recharge limits, super clipping on 18 real clip zones. ICE untouched, no game files changed. Test prototype.

## Optionen im Detail

Full texts that were shortened in `swofty.json` on 2026-11-20 (the Swofty launcher refuses strings over 255 bytes and a tile line `by <author>, v<version>\n<description>` over 255 bytes). The manifest keeps a short version; nothing of the original wording is lost here.

### Addon description

Real 2026 battery system for the stock 2026 F1 cars (player and AI), after the FIA 2026 Technical Regulations (Section C Iss 20), the FIA refinements of 20.04.2026 and the real 2026 race data (OpenF1). Deploy always on the FIA curve (350 kW to 290 km/h, 0 at 345; override to 355) instead of EA's fixed mode steps, rationed by the battery; in the race 250 kW outside full-throttle acceleration and Boost +150 kW; recharge limit 8.5 MJ per race lap, qualifying per track (5-9 MJ), +0.5 MJ override; super clipping at full throttle (350 kW) on the real clip zones of 18 tracks with the FIA step / hold / ramp, the energy charges the battery. ICE keeps its full power. No own season, changes no game files. Test prototype, own byte pattern for game builds d873a1c8 and 46009bd31f49 (update 2026-11-16, ERS fields moved +4, detected at load).
