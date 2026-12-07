# Mouse4tvOS

Mouse support for Apple TV apps, through an ESP32-C3 bridge board.

tvOS has no system-level mouse support, and no entitlement unlocks one. What it does
provide is `CBCentralManager` in the central role — so an app can connect straight to
a BLE peripheral that speaks the Citrix X1 mouse profile and read pointer deltas from
it. This repository is the bridge that makes an ordinary BLE mouse look like one, plus
the instructions for putting the client side into a tvOS app.

```
BLE mouse ──BLE HOGP──▶ ESP32-C3 bridge ──BLE (X1 profile)──▶ tvOS app
```

## Start here

**[`AGENT_GUIDE.md`](AGENT_GUIDE.md)** — the implementation guide. Hand it to an AI
coding agent, or read it yourself. It is self-contained: protocol on the wire,
a complete client in Objective-C and in Swift, the threading and cursor rules, the
diagnostics to log, and the verification order. Every rule in it corresponds to a bug
that actually shipped.

**[`docs/BRIDGE_SETUP.md`](docs/BRIDGE_SETUP.md)** — flashing the board, LED codes,
pairing a different mouse, troubleshooting.

## Layout

| Path | Contents |
|---|---|
| `AGENT_GUIDE.md` | App-side integration guide (English). |
| `docs/BRIDGE_SETUP.md` | End-user setup and maintenance. |
| `firmware/x1bridge/` | ESP-IDF v5.4 firmware for the ESP32-C3. |
| `tools/bridgetool/` | GUI for flashing and re-pairing without a terminal. |
| `reference/client-objc/` | The verified client as shipped, original comments intact. |

## Downloads

Release assets:

| File | Use |
|---|---|
| `x1bridge-merged.bin` | Flash at offset `0x0` (bootloader + partition table + app). |
| `X1BridgeTool-mac-intel.dmg` | macOS tool, Intel. Also runs on Apple Silicon under Rosetta. |
| `X1BridgeTool-mac-apple-silicon.dmg` | macOS tool, Apple Silicon. |
| `X1BridgeTool.exe` | Windows tool, no installation. |
| `AGENT_GUIDE.md` | The guide, alongside the binaries. |

The tool embeds the firmware, so it is the only file needed to set a board up from
scratch.

## Verified on

Apple TV 4K 3rd generation (A15) on tvOS 16.6, ESP32-C3 (QFN32 rev v0.4, 4 MB flash),
Microsoft Surface / Modern Mobile Mouse 1679 / 1679C. A 7-minute continuous-use run
recorded 6687 reports received and 6503 forwarded, zero coordinate saturation and
zero transmit errors. Figures and method are in `AGENT_GUIDE.md` §9.

Other BLE mice work — the firmware parses the HID Report Map rather than assuming a
layout. Bluetooth Classic mice do not; the ESP32-C3 is LE-only.

## Scope

This gives *an app* a mouse. It does not give one to tvOS, the Home screen, or any
other app. Installing an app that uses it needs sideloading (TrollStore on
tvOS 16.9 or below).
