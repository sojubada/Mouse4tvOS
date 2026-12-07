# X1 bridge — setup and maintenance

How to flash the ESP32-C3 bridge, pair a mouse to it, and diagnose it when it
misbehaves. For the app-side integration, see [`../AGENT_GUIDE.md`](../AGENT_GUIDE.md).

Apple TV has no system-level mouse support, so the bridge impersonates a Citrix X1
mouse and the app attaches to it directly. **It therefore does not appear in the
Apple TV's Bluetooth device list. That absence is correct, not a fault.**

```
mouse ──BLE (HOGP)──▶ ESP32-C3 bridge ──BLE (X1-compatible)──▶ Apple TV app
        bonded                          no bonding
```

---

## 1. Normal use

Give the board 5 V over USB. No data connection is needed, so a router USB port or
a charger behind the TV both work — but the board must stay within BLE range of
the mouse, so do not put it far from where the mouse is used.

On power-up it waits for the Apple TV and attaches to a remembered mouse on its own.
There is nothing to do by hand.

### Reading the LED

The red LED is power. **The blue LED is status**: normally off, with short blinks.
Read the *number* of blinks.

| Blinks | State | Action |
|---|---|---|
| 1 every 10 s | both sides connected, relaying | none (normal) |
| 1 every 3 s | waiting for the Apple TV | open the app on the Apple TV |
| 2 every 3 s | Apple TV attached, waiting for the mouse | switch the mouse on |
| continuous flashing | Apple TV attached but not subscribed | quit and reopen the app |

The LED can be turned off — console command `l`, or **Toggle LED mode** in the tool.

---

## 2. X1 Bridge Tool — the recommended route

The browser flasher (esptool-js) has an **output-only** console, so it cannot send
commands to the bridge. Changing mice used to require `screen` in a terminal. This
tool reads and writes the same port, so it is one button instead. The firmware
`.bin` is bundled inside the tool, so there is no separate file to keep track of.

### 2.1 Install

**There are two macOS builds.** Apple menu → About This Mac: Intel → the first,
Apple M-series → the second.

| File | Target |
|---|---|
| `X1BridgeTool-mac-intel.dmg` | Intel Macs. Also runs on Apple Silicon under Rosetta. |
| `X1BridgeTool-mac-apple-silicon.dmg` | Apple Silicon only. Faster. |

If unsure, take **intel** — it runs on both. The Apple Silicon build on an Intel Mac
reports "not supported".

1. Open the `.dmg` and drag **X1 Bridge Tool** to Applications.
2. First launch: **right-click the icon → Open → Open.** The app is unsigned, so a
   double-click shows "unidentified developer". Once opened this way, double-click
   works from then on.
3. Still blocked: `xattr -dr com.apple.quarantine "/Applications/X1 Bridge Tool.app"`

**Windows:** run `X1BridgeTool.exe` directly, no installation. If "Windows protected
your PC" appears, choose **More info → Run anyway**.

### 2.2 Using it

- **Connect** — plug in the bridge, press **Refresh**, pick the port marked
  `← ESP32 (recommended)`, press **Connect**. If no log appears, press the board's
  RESET button once.
- **Install firmware** — one button burns the bundled firmware at `0x0`.
  **The remembered mouse and the LED setting survive this.** For another version,
  use **Choose a different .bin…**. If it fails, hold BOOT while plugging in the
  USB, release, and retry — the native USB Serial/JTAG has no automatic reset.
- **Pair a different mouse — the point of this tool.** Press the button, confirm,
  then put the new mouse into pairing mode (usually a 5-second hold on the
  underside button). The log should run
  `candidate` → `mouse connected` → `encrypted` → `running subscribed=N/M`.
  The window stays open 120 s; **Open pairing window** reopens it.
- **Logs** — errors red, warnings yellow, flashing progress blue. **Save log…**
  exports a file to hand over. **Raise log verbosity** changes at runtime; no
  reflash needed.
- **Erase entire flash** — wipes firmware, remembered mouse and LED setting. The
  firmware must then be reinstalled. Last resort only. **To change mice, use
  "Pair a different mouse", not this.**

### 2.3 How it is built

The project rule of installing no development toolchain on the Mac applies here too.
GitHub Actions builds the firmware first, hands the `.bin` to the macOS and Windows
jobs, and PyInstaller produces the `.dmg` and `.exe`. macOS is built on two runners,
Intel (`macos-15-intel`) and Apple Silicon (`macos-15`), because PyInstaller only
emits a binary for the architecture it runs on. With no developer certificate, the
bundle is ad-hoc signed (`codesign --sign -`), which Apple Silicon requires in order
to run an unsigned binary at all. Flashing calls Espressif's official `esptool`
directly — chip detection, stub loader, compressed transfer and verification all
live there.

---

## 3. Changing the mouse

The bridge remembers one paired mouse in NVS. It survives power cycles and
reflashing. **To use a different mouse, the memory must be cleared.** The easiest
route is **Pair a different mouse** in §2.2. Below are the alternatives.

### Option A — terminal (30 seconds)

1. Plug the bridge into the Mac and open `screen` as in §4.
2. Press **`u`** — the stored mouse is cleared and a 120 s pairing window opens
   (`bonds + mouse peer cleared rc=0` / `pair window open 120000 ms`).
3. Put the new mouse into pairing mode (hold the underside button ~5 s).
4. The log should run `candidate` → `mouse connected` → `encrypted` →
   `running subscribed=N/M`. Move the mouse and check the cursor follows.

If the window closed, **`m`** reopens it.

### Option B — browser only, no terminal

Erasing the flash and reflashing also clears NVS, so the remembered mouse goes.

1. Open esptool-js → **Connect**
2. **Erase Flash** (a few seconds)
3. Program `x1bridge-merged.bin` at address `0x0`
4. **Disconnect**, then unplug and replug the USB

With an empty memory, the bridge boots with the pairing window held open.
Note that Erase Flash also clears other stored settings such as the LED mode.

### Pairing slots

The Microsoft Surface / Modern Mobile Mouse (1679) has **one pairing slot**, so
bonding it to the bridge **evicts its PC pairing.** If it must also stay on the PC,
a second mouse kept for the TV is simpler. Mice with several slots (Logitech MX and
similar) are unaffected. The bridge stores up to 3 bonds; clear them with `u` when
full.

---

## 4. Opening a terminal (macOS)

The esptool-js console is **output-only and cannot send commands.** Both use the
same port, so **only one at a time.**

1. If esptool-js was in use, press **Disconnect** first.
2. `ls /dev/cu.usbmodem*` to find the port name.
3. `screen /dev/cu.usbmodem101 115200`

If the screen is blank, press the board's RESET button once (the boot log restarts).
Exit with `Ctrl-A` → `K` → `y`. **If you do not exit, the port stays held and the
next flash will fail.**

---

## 5. Console commands

| Key | Action |
|---|---|
| `h` | help |
| `s` | full status and statistics |
| `d` | dump the diagnostic log buffer |
| `c` | clear the log buffer |
| `m` | open the mouse pairing window (120 s) |
| `u` | **clear the stored mouse** and open the pairing window |
| `b` | toggle button/wheel relaying |
| `l` | cycle LED mode — quiet / off / verbose (stored in NVS) |
| `p` | virtual cursor pattern (off / circle / hsweep / step) — for testing |
| `i` | print each report on its own line (for tracing) |
| `+` `-` | raise / lower log verbosity |
| `g` | verbose GATT logging only |
| `R` | reboot |

Setting `p` to `circle` makes the cursor trace a circle every 4 seconds with no
mouse attached. **Use it to test the Apple TV side in isolation** — it proves the
whole path without any app code of your own. Always set it back to `off`.

---

## 6. Flashing with a browser only

1. Open <https://espressif.github.io/esptool-js/>
2. **Hold the BOOT button while plugging in the USB**, then release it
   (native USB Serial/JTAG has no automatic reset — it must be entered by hand)
3. **Connect** → choose the port
4. Flash address `0x0`, file **`x1bridge-merged.bin`**
   (not `x1bridge.bin` — the merged image contains the bootloader and partition table)
5. **Program** → then **Disconnect**, unplug and replug the USB

If flashing fails mid-way, drop the baud rate to 115200. The remembered mouse and
LED setting are **not** erased by flashing (to erase them, see §3 option B).

---

## 7. Troubleshooting

| Symptom | Cause and fix |
|---|---|
| Bridge absent from Apple TV Bluetooth settings | Normal. The app attaches directly; it never appears there. |
| Cursor does not move / LED 2 blinks per 3 s | The mouse is not attached. Switch it on; if nothing is remembered, pair per §3. |
| Cursor does not move / LED 1 blink per 3 s | The Apple TV side is not attached. Open the app. |
| LED flashes continuously | Apple TV attached but not subscribed. Quit and reopen the app. |
| New mouse ignored, only the old one is sought | §3 — the memory must be cleared. |
| Will not reattach after a power cycle | Bonding info was not stored. Clear with `u` and pair again. |
| Cursor jumps on fast movement | Check `clamp` in `s`. A large number means coordinate saturation (it was 0 with the 1679). |
| No ports listed | Check the USB cable carries data. Many are charge-only. |
| Connected but no log | Press the board's RESET button once. |
| Cannot open the port | esptool-js or `screen` is holding it. Close that first. |
| Terminal shows nothing | The browser console holds the port. Disconnect there. |
| Flashing fails | Hold BOOT while plugging in the USB and retry. Or exit `screen` with `Ctrl-A` `K` `y`. |
| App will not open on macOS | Right-click → Open, or the `xattr` command in §2.1. |
| Windows warning | More info → Run anyway. |
| Tool buttons do nothing | Check that **Connect** was pressed first. |

To dig deeper, raise verbosity with `+`, dump with `d`, and hand over the output.
**Reflashing to get more logging is never necessary** — it is all adjustable at runtime.

---

## 8. Will other mice work?

Yes. Any **Bluetooth Low Energy** mouse works; the bridge reads its layout from the
HID Report Map, so button count, coordinate bit width and report-ID usage may all
differ.

What does **not** work is a **Bluetooth Classic–only** mouse. The ESP32-C3 is an
LE-only chip with no Classic support. A product described only as "Bluetooth 3.0"
is likely this kind. 2.4 GHz USB-dongle mice do not work either — they are not
Bluetooth at all.
