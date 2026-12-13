# Legacy interface bridge (experimental)

Lets VCDS talk to a genuine FTDI-based Ross-Tech interface (HEX-USB+CAN)
under DiagBridge. Written by **@bielocko**, who also did the investigation
behind it, and included here with his permission
([issue #7](https://github.com/citi94/diagbridge/issues/7#issuecomment-7670292497),
2026-12-13) under this repository's MIT licence. The sources are unchanged
from his `hexcan-bridge-src` of 2026-11-20; his original write-up is in
[ORIGINAL-NOTES.md](ORIGINAL-NOTES.md).

## How it works

```
VCDS.EXE (Intel 64-bit build, through Rosetta 2)
  -> RTUS64.dll   (rtus64.c: same exports as Ross-Tech's FTDI D2XX library)
  -> TCP 127.0.0.1:47124
  -> hexcand      (hexcand.c: native macOS, libusb)
  -> the interface's FT232R
```

Ross-Tech's own `RTUS64.dll` needs FTDI's Windows kernel driver, which Wine
cannot load. The stand-in forwards the same calls to `hexcand` instead.
Writes to the interface's EEPROM are refused on both sides.

`VCDS-ARM.exe` only looks for HID interfaces (HEX-NET, HEX-V2), so legacy
interfaces need the Intel build of VCDS. That build exits at once under its
unpacked name `VCDS-64.exe` and runs when named `VCDS.EXE`.

## In DiagBridge

`make-app.sh` builds `hexcand` and `RTUS64.dll` into
`Contents/Resources/legacy/`. The launcher uses them only when the user has
chosen the legacy interface (hold Option at launch -> Interface…), which
creates `~/Library/Application Support/DiagBridge/legacy-interface`.

The stand-in DLLs for `psapi`/`imagehlp` and the install scripts from the
original archive are not included: DiagBridge 0.2.6+ ships those libraries
itself, and the launcher does the set-up.

## Status

Reported working by two users for port test, Auto-Scan and reading a
controller. Coding, adaptations and long logging are untested. The
DiagBridge maintainer has no legacy interface and cannot test this.
Clone or third-party interfaces are not supported.

`make -f` is not needed for the app build; for the self-test without a cable:

    cc -I/opt/homebrew/opt/libusb/include/libusb-1.0 -o /tmp/bridge-test test.c \
       /opt/homebrew/opt/libusb/lib/libusb-1.0.a \
       -framework IOKit -framework CoreFoundation -framework Security && /tmp/bridge-test
