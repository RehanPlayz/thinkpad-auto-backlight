# ThinkPad Auto Keyboard Backlight

A tiny, set-and-forget Windows background service that automatically turns your ThinkPad's keyboard backlight on when plugged in and off when you don't need it.

I built this because I use my ThinkPad at night while plugged in, and neither Windows nor Lenovo Vantage has a built-in option to remember or automatically turn the keyboard backlight back on after booting or waking up—having to hit `Fn + Space` every single time gets old fast.

## What It Does

- **On when plugged in & awake:** Automatically sets your keyboard backlight to **High** whenever you're on AC power and the screen is on—including right at the Windows boot and lock screens, so you can actually see the keys while typing your PIN or password.
- **Off when you don't need it:** Automatically turns the backlight **Off** when you unplug onto battery, when the screen turns off, when you close the lid (including in Lenovo Vantage Cleaning Mode or "Do nothing" lid-close mode), or when shutting down.
- **Instant & silent:** Runs in the background with no console windows, no Lenovo Vantage required, ~1.4 MB of RAM, and 0% idle CPU.
- **Respects manual changes:** If you tap `Fn + Space` to dim or turn off the backlight while working, it leaves your choice alone until a real power, display-off, or lid change happens.
- **Optional night-only schedule:** If you work in a bright room during the day, you can optionally limit automatic backlighting to specific hours (like `18:00-07:00`) in `config.ini`.
- **Reliable across boots & sleep:** Works consistently after cold boots, Fast Startup, Modern Standby, and hibernation without arbitrary startup delays.

## Compatibility

- **OS:** Windows 10 / Windows 11 (64-bit)
- **Tested on:** Lenovo ThinkPad P1 Gen 3 (Windows 11)
- **Supported models:** Virtually any ThinkPad with a backlit keyboard (uses the standard *Lenovo PM Device* driver installed automatically by Windows Update).

## Installation

### Option 1: Install from a Release (Easiest)

1. Download and extract the latest `thinkpad-auto-backlight-*-windows-x64.zip` from [Releases](https://github.com/RehanPlayz/thinkpad-auto-backlight/releases).
2. Right-click the Start menu, open **Terminal (Admin)** or **PowerShell (Admin)**, `cd` into the extracted folder, and run:
   ```powershell
   powershell -ExecutionPolicy Bypass -File .\Manage-ThinkPadBacklightService.ps1 -Action Install
   ```

That's it. It installs to `C:\ProgramData\ThinkPadBacklight`, registers and starts the `ThinkPadBacklightSvc` service (`Automatic` startup), and turns your backlight on immediately if you're plugged in.

### Option 2: Build from Source

Requires [Zig](https://ziglang.org/) (`zig cc`), Clang, or MinGW GCC on `PATH`.

```powershell
git clone https://github.com/RehanPlayz/thinkpad-auto-backlight.git
cd thinkpad-auto-backlight

# Build (no admin needed)
.\Manage-ThinkPadBacklightService.ps1 -Action Rebuild

# Install & start service (run PowerShell as Administrator)
.\Manage-ThinkPadBacklightService.ps1 -Action Install
```

## Customization (Optional)

You don't need a config file unless you want to change the defaults (AC = High, Battery = Off, stays on at lock screen until the display turns off).

1. From an **Administrator** prompt/editor, copy `config.example.ini` to `C:\ProgramData\ThinkPadBacklight\config.ini`.
2. Edit any setting under `[backlight]`:

| Setting | Options | Default | What it does |
| :--- | :--- | :--- | :--- |
| `ac_level` | `0`/`off`, `1`/`low`, `2`/`high` | `2` | Backlight brightness while plugged in |
| `battery_level` | `0`/`off`, `1`/`low`, `2`/`high` | `0` | Backlight brightness on battery |
| `active_hours` | `always` or `HH:MM-HH:MM` | `always` | Optional 24-hour local time window (e.g., `18:00-07:00` for night-only) |
| `off_on_lock` | `true`, `false` | `false` | Turn off immediately on `Win + L` instead of waiting for the display to turn off |
| `off_on_display_off` | `true`, `false` | `true` | Turn off when the screen powers off or enters Modern Standby |
| `off_on_shutdown` | `true`, `false` | `true` | Turn off during shutdown, restart, or Fast Startup (Fast Startup also honors `off_on_display_off`) |
| `respect_manual_override` | `true`, `false` | `true` | Keep manual `Fn + Space` changes until a real power, display, lid, lock, schedule, or session event |
| `logging` | `true`, `false` | `true` | Keep a tiny rotating log file (`64 KB` max + 1 backup) |

3. Apply your changes without restarting the service (run as Administrator):
   ```powershell
   C:\ProgramData\ThinkPadBacklight\Manage-ThinkPadBacklightService.ps1 -Action Reload
   ```

Your `config.ini` is automatically preserved across upgrades.

## Everyday Commands

Run from `C:\ProgramData\ThinkPadBacklight` (or pass `-InstallDir` if you installed elsewhere):

```powershell
# Check service status, live hardware level, active config, and recent log
.\Manage-ThinkPadBacklightService.ps1 -Action Status

# Reload config.ini live (Administrator)
.\Manage-ThinkPadBacklightService.ps1 -Action Reload

# Uninstall service (add -PurgeFiles to also delete files, config, and logs)
.\Manage-ThinkPadBacklightService.ps1 -Action Uninstall -PurgeFiles
```

The executable also supports direct CLI commands:
```text
thinkpad_backlight_svc.exe --status        Show hardware, power, session, service, and config state
thinkpad_backlight_svc.exe --set <0|1|2>   Manually set and verify backlight level (Administrator)
thinkpad_backlight_svc.exe --reload        Reload config.ini in the running service (Administrator)
thinkpad_backlight_svc.exe --help          Show usage help
```

---

## How It Works

- **Direct driver I/O (`\\.\IBMPmDrv`):** Talks directly to Lenovo's inbox Power Management driver (`ibmpmdrv.sys`) using `DeviceIoControl` (`MLCG`/`MLCS` IOCTLs, with `KBAG`/`KBAS` fallback for older ThinkPads). The device handle is opened and closed per call so driver updates through Windows Update never require a reboot.
- **Event-driven Windows Service (`0%` idle CPU):** Registers with Windows Service Control Manager (`RegisterServiceCtrlHandlerExW`) and subscribes to `GUID_ACDC_POWER_SOURCE`, `GUID_CONSOLE_DISPLAY_STATE`, and `GUID_LIDSWITCH_STATE_CHANGE` via `RegisterPowerSettingNotification`, alongside session and shutdown controls. A single worker thread waits on an auto-reset event with zero background polling (and when `active_hours` is configured, sleeps directly until the exact next `HH:MM` boundary—or `INFINITE` while the screen/lid is off).
- **Boot & wake synchronization:** On boot and resume from sleep or Fast Startup (`S4`), the service waits for `IBMPMSVC`, `TPHKLOAD`, and `MLCG` hardware readiness (`PhysicalPresence && CurrentEnableState`) with a brief `350 ms` early-boot/resume settle, then applies and readback-verifies a `0 -> target` hardware transition once per boot/wake/display-off epoch so the embedded controller stays in sync with the ACPI backlight state.
- **Hardened install permissions:** Because the service runs as `LocalSystem`, `-Action Install` verifies that the target directory is not a system root or reparse point (junction/symlink), disables inherited `C:\ProgramData` user-write permissions, and locks the folder ACL to `SYSTEM` + `Administrators` (`FullControl`) and `Users` (`ReadAndExecute`).

## License

[MIT](LICENSE)
