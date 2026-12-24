# a9battery

A tiny Windows tray app that shows the battery percentage of an ATK A9 mouse.

- Reads the battery over the 2.4 GHz dongle (`373B:1216`) or the USB cable (`373B:1263`)
- Green while charging, amber at 15% or below, red at 10% or below, dimmed when the mouse is asleep
- Warns once when the battery is low
- Right-click the icon for "Refresh now", "Start with Windows" (off by default) and "Exit"

The code also includes the VXE R1 NK cable ID (`373B:124C`).

## Build

Requires Windows 10 or later and MinGW-w64 GCC:

```powershell
winget install BrechtSanders.WinLibs.POSIX.UCRT
```

```powershell
.\build.bat
```

Then open `a9battery.exe`.

## Credits

The battery protocol was ported from `src/drivers/atk_bitmouse.cpp` in
[krisgfx9/Wireless-Device-Battery-Monitor](https://github.com/krisgfx9/Wireless-Device-Battery-Monitor),
which is licensed under GPL-3.0.
