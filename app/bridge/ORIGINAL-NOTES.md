**Title:** Legacy FTDI interfaces (HEX-USB+CAN) don't work – root cause + working bridge (D2XX → libusb)

### Summary

DiagBridge 0.2.5 works great with HID interfaces. A genuine **Ross-Tech HEX-USB+CAN** (FTDI FT232R, VID `0403` / PID `FA24`)
is never found ("Ross-Tech USB Driver Not Found! Interface: Not Found!"). I got it working on an M-series Mac with
DiagBridge's bundled Wine runtime and a small user-space bridge. Port Test passes (FW 1.96, K1 OK, K2 OK) and VCDS
connects to an engine ECU over UDS/CAN. Below are the findings, in case you want to support legacy interfaces in DiagBridge.
Sources are attached.

### Findings

1. **VCDS-ARM.exe (26.9.0) only looks for HID devices.** Traced with `+file,+setupapi`: on Port Test it enumerates
   only `GUID_DEVINTERFACE_HID` and never loads any FTDI/D2XX library. So FTDI-based interfaces can't work with
   VCDS-ARM, whatever the driver.
2. **`RTUS64.dll` is FTDI's D2XX library** (`ftd2xx64.dll` v2.10.00, renamed; PDB path `d2xxdll\x64\Release\FTD2XX64.pdb`).
   It talks to the FTDI kernel driver (`RT-USB64.sys`) through SetupAPI + `DeviceIoControl`, which can't work in Wine.
   VCDS x64 imports only ordinal 6 (`FT_ResetDevice`) statically and resolves the rest with `GetProcAddress` by name,
   including the `FT_W32_*` functions (it opens with `FT_Open` and closes with `FT_W32_CloseHandle`).
3. **VCDS-64.exe from the 26.x package exits (code 1) when it is not started by Ross-Tech's launcher.** It checks for a token
   file in `%TEMP%`. I did not try to bypass that. I used the standalone x64 `VCDS.EXE` 25.3.1 from an older install instead.
4. **The x86_64 slice of the bundled Wine is missing `wldap32.dll`, `psapi.dll` and `imagehlp.dll`** (`lib/wine/x86_64-windows`).
   An x64 process then gets the **ARM64** copies from `system32` (they are KnownDLLs, so overrides are ignored). The first call
   ends in `EXCEPTION_PRIV_INSTRUCTION`, then unwind failures and `EXCEPTION_STACK_OVERFLOW`. Anything x64 that imports them
   crashes at startup. Shipping these three in the x86_64 slice would probably fix this for all x64 tools (VCDS x64, VCIConfig…).

### How the bridge works

```
VCDS.EXE (x64 under Rosetta, WINEHYBRIDX86=1)
  → RTUS64.dll (replacement: same D2XX exports + ordinals, PE x86_64, mingw-w64)
  → TCP 127.0.0.1:47124
  → hexcand (native arm64, libusb, LaunchAgent)
  → FT232R
```

- `rtus64.c`: implements the D2XX API (open/close/read/write, baud divisor, data characteristics, flow control,
  DTR/RTS, purge, timeouts, latency, bit mode, event notification, `FT_ReadEE`, device lists, `FT_W32_*`).
  It reports library version 3.01.19 so VCDS doesn't ask to update the drivers. EEPROM write/erase/program are refused.
- `hexcand.c`: libusb backend. It strips the 2 FTDI status bytes per packet, keeps an RX ring buffer with a reader thread
  and modem/line status, and refuses EEPROM writes (vendor requests 0x91/0x92). It listens on loopback only and
  claims the device only while VCDS holds it open.
- `psapi.def`: x64 psapi, all exports forwarded to `kernel32.K32*`.
- `imagehlp.c/.def`: x64 imagehlp. Exports that dbghelp has are forwarded there, `CheckSumMappedFile` /
  `MapFileAndCheckSumA/W` are implemented (verified against signed Ross-Tech binaries), the rest return `ERROR_NOT_SUPPORTED`.
- Runs in a **separate prefix** (`~/Library/Application Support/hexcan-bridge/prefix`) with DiagBridge's Wine runtime,
  so the DiagBridge prefix isn't touched. In that prefix `psapi` and `imagehlp` are removed from KnownDLLs, and the
  x64 stand-ins sit next to `VCDS.EXE` with `WINEDLLOVERRIDES=psapi,imagehlp=n,b`.

Note: removing KnownDLLs in the *DiagBridge* prefix broke VCDS-ARM (it then picked up the x64 stub from the VCDS folder,
`c000007b`). Hence the separate prefix.

### Setup

Requires `brew install mingw-w64 libusb`, DiagBridge.app in /Applications and an x64 VCDS install
(`VCDS.EXE` + its files) in `~/Documents/VCDS`.

```bash
make test       # baud divisor + FTDI packet tests
./install.sh    # builds, installs hexcand LaunchAgent, creates the prefix, copies VCDS, deploys DLLs
./run-vcds.sh   # or the "VCDS HEX-CAN" app it creates in /Applications
```

`./install.sh uninstall` removes the LaunchAgent. Logs: `hexcand.log` and `hexcan-bridge.log` (in the VCDS folder);
the DLL log lists the first call of each FT_ function and every failure.

### Tested

| | |
|---|---|
| macOS 27.0.1, Apple Silicon, DiagBridge 0.2.5 (Wine 11.10) | |
| VCDS 25.3.1 x64, HEX-USB+CAN FW 1.96 | Port Test OK, K1/K2 OK |
| 01-Engine (UDS) open controller, identification | OK |
| Coding/adaptations, long logging | not tested yet |

Possible directions for DiagBridge: ship x86_64 `wldap32`/`psapi`/`imagehlp`, and optionally a D2XX→libusb `RTUS64.dll`
like this one for owners of legacy interfaces (VCDS still supports them with an online check).

Attached: `hexcan-bridge-src.zip` (sources, Makefile, scripts; no Ross-Tech files).
