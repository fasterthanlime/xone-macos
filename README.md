# xone-macos

Native macOS DriverKit driver for the **Microsoft Xbox Wireless Adapter for Windows** (`045e:02e6` / `045e:02fe`), ported from Linux's [`xone`](https://github.com/dlundqvist/xone).

> **Note:** This repository is being authored and tested by an AI coding agent on behalf of [Amos Wenger (@fasterthanlime)](https://github.com/fasterthanlime) against real `045e:02e6` hardware on macOS 27 (Apple Silicon).

## Status

- [x] **Stage 1 — Firmware & MT7612U bring-up:** USB interface matching (`045e:02e6` / `045e:02fe`), eFuse MAC read, official Microsoft firmware (`FW_ACC_00U.bin`) upload, RF patch, and MCU boot.
- [x] **Stage 2 — Wireless pairing & association:** `mt76` 5 GHz/2.4 GHz radio initialization and `dongle.c` pairing/beacon/client state machine (verified live on `045e:02e6` + `045e:02dd` controller).
- [x] **Stage 3 — GIP → `IOUserHIDDevice`:** Exposing paired Xbox One / Series controllers as native macOS gamepads (`GCController`, `045e:02fd`) with full 4-motor rumble.

## Build & Install

Requires **Xcode 26+** and a **paid Apple Developer account** (free accounts cannot sign DriverKit extensions).

```bash
# 1. Download and verify official Microsoft firmware from Microsoft Update Catalog
#    (subject to Microsoft's Terms of Use: https://www.microsoft.com/en-us/legal/terms-of-use)
make firmware

# 2. Build and sign with your Apple Developer Team ID
make TEAM=YOUR_TEAM_ID BUNDLE_ID=com.example.xone-macos

# 3. Verify signature, install to /Applications, and launch
make install
```

Then click **Turn On** in the menu bar icon (or main window) and allow the extension in **System Settings > General > Login Items & Extensions > Driver Extensions**.

Watch live driver logs:
```bash
/usr/bin/log stream --predicate 'eventMessage CONTAINS "xone-macos"'
```

## Credits & Upstream Sources

- **[`dlundqvist/xone`](https://github.com/dlundqvist/xone)** (originally by Severin von Wnuck-Lipinski, GPL-2.0-or-later) — MT7612U firmware loading, radio setup, Xbox Wireless framing, and GIP protocol implementation.
- **[`jero237/dongle360`](https://github.com/jero237/dongle360)** (MIT) — Minimal DriverKit + SwiftUI companion app structure and `IOUserHIDDevice` (`045e:02fd`) design pattern for macOS.
- **Linux `mt76`** (Felix Fietkau, Lorenzo Bianconi, Stanislaw Gruszka) — MT76x2U register definitions.

## License

GPL-2.0-or-later — see [LICENSE](LICENSE). Proprietary Microsoft firmware binaries are **not** included in this repository; `make firmware` downloads them directly from Microsoft Update Catalog and verifies their SHA-256 hashes.
