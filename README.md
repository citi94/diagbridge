# DiagBridge

**Run VCDS natively on Apple Silicon Macs.** No virtual machine, no Windows
licence, no emulation of the main application — a self-contained Mac app
built on a [natively ported Wine](https://github.com/citi94/wine-macos-arm64).

**Website: [diagbridge.netlify.app](https://diagbridge.netlify.app)**

DiagBridge contains **no Ross-Tech software** and is not affiliated with or
endorsed by Ross-Tech LLC. You need your own genuine VCDS licence and
interface (e.g. HEX-NET) — DiagBridge unpacks the official installer you
download from Ross-Tech and runs it. VCDS is a product and trademark of
Ross-Tech LLC.

## Download

Grab the latest `DiagBridge-x.y.z.dmg` from
[**Releases**](https://github.com/citi94/diagbridge/releases/latest),
open it, and drag DiagBridge to Applications. The app is signed and
notarized.

## Requirements

- Apple Silicon Mac (M1 or later) running **macOS 27 or later**
- A genuine VCDS installer from Ross-Tech, **version 25.x or later**
  (the first release with ARM64 binaries)
- A **current** Ross-Tech interface: **HEX-NET** (USB + WiFi, tested) or
  **HEX-V2** (USB).
- **Legacy HEX-USB+CAN (genuine Ross-Tech): try the beta.**
  [DiagBridge 0.2.8 beta 1](https://github.com/citi94/diagbridge/releases/tag/v0.2.8-beta1)
  has an experimental legacy interface mode, built on the bridge by
  @bielocko ([issue #7](https://github.com/citi94/diagbridge/issues/7)).
  Hold **Option** while opening DiagBridge, click **Interface…**, choose
  **Legacy HEX-USB+CAN**. It needs Rosetta 2. I don't own a legacy
  interface, so it is tested only by users — please report how it goes in
  issue #7. Other FTDI-based interfaces (KII-USB, Micro-CAN, serial
  cables) and third-party cables are **not supported**.
- Optional: Rosetta 2, only for the small Intel-only helper tools
  (Long Coding helper, interface config). VCDS itself runs fully native.
  If the Long Coding Helper does nothing, Rosetta is missing — upgrading
  to macOS 27 can remove it even if you installed it before. Reinstall with
  `softwareupdate --install-rosetta --agree-to-license` (DiagBridge also
  offers to do this at launch).

## First run

1. Download the VCDS installer from Ross-Tech (don't run it).
2. Open DiagBridge — it asks you to select that installer, unpacks it
   (the Windows installer program itself is never executed), and sets up
   a private Windows environment. One-time, a few minutes.
3. VCDS opens. Plug in your interface and drive.

Your scan logs land in `~/Documents/VCDS Logs` like a proper Mac app.

## Updating VCDS

VCDS's own updater works: **Options → User Interface → Check for updates
now** (or accept the prompt at startup). VCDS downloads the new version and
quits; DiagBridge unpacks it — the Windows installer is never run — and
reopens VCDS on the new version. Your settings, serial and logs are
preserved.

Alternatively, download the newer Ross-Tech installer yourself and hold
**Option** while opening DiagBridge — it offers to update in place from
that file.

## Troubleshooting

**WiFi HEX-NET "Interface: Not Found!" although the interface is on and
answers other software?** VCDS **Beta 26.5.2.1** has this bug (the
interface is discovered and even talks to VCDS, which then reports it not
found). Release 26.3 and Beta 26.7.2 are fine — update VCDS. As on
Windows, stay on the Release channel unless you have a reason to run betas.

**"The downloaded VCDS update was incomplete"?** DiagBridge 0.2.3–0.2.5
wrongly rejected every in-app VCDS update with this message (nothing is
harmed — VCDS just stays on its current version). Update DiagBridge to
0.2.6 or later, then check for updates in VCDS again.

**Graph crashes ("VCScope.exe has encountered a serious problem")?** Fixed
in DiagBridge 0.2.7: VCDS was starting an outdated 32-bit build of its
graph window. Update DiagBridge and press Graph again.

**"VCDS was unable to reach the update server (error code: -4)"?** This
comes and goes on Ross-Tech's side (the same happens on Windows); try again
a little later.

**No WiFi interface / no update check on first run?** When macOS asks to
allow DiagBridge to access the local network and you accept, the permission
only applies to freshly started processes — quit DiagBridge and open it
again, and the network side comes to life. (USB is unaffected.)

Session logs live in
`~/Library/Application Support/DiagBridge/logs/` — attach `session.log`
when [opening an issue](https://github.com/citi94/diagbridge/issues).

## How it works / building from source

DiagBridge is Wine 11.10 with ~40 patches making it run natively on ARM64
macOS (TEB/x18 signal handling, W^X page management, Apple Silicon address
space, a Rosetta 2 hybrid slice for i386/x86_64 helper programs, and more).
The complete Wine source is at
[citi94/wine-macos-arm64](https://github.com/citi94/wine-macos-arm64)
(LGPL 2.1+). The packaging scripts in [`app/`](app/) turn a build of that
tree into this .app — see the comments in `make-app.sh`.

## Licences

- The packaging scripts in this repository: [MIT](LICENSE)
- Wine: LGPL 2.1 or later — [complete corresponding source](https://github.com/citi94/wine-macos-arm64)
- Bundled: 7-Zip (LGPL), FreeType, GnuTLS and friends, libusb — full licence
  texts and a component manifest ship inside the app under
  `Contents/Resources/licenses/`, and the exact source tarballs for the
  LGPL libraries are attached to every release
