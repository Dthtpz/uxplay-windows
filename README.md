# uxplay-windows (Multi-Screen & Custom AirPlay Edition)

Free and open-source AirPlay Mirroring & Audio receiver for Windows PCs, built on top of [UxPlay](https://github.com/FDH2/UxPlay) and [leapbtw/uxplay-windows](https://github.com/leapbtw/uxplay-windows).

## Features

- **Custom AirPlay Name (GUI):** Set your AirPlay receiver name directly from the application window (supports UTF-8/Unicode, spaces, and Windows environment variables such as `%COMPUTERNAME%`). Clicking **Apply** saves the setting and restarts automatically.
- **Automatic Multi-Screen Mirroring (Up to 8 Screens):** Works automatically in the background with zero setup. When a device connects to `<Name>`, an additional standby receiver (`<Name> 2`, `<Name> 3`, ...) is automatically spawned in the background with a unique virtual MAC address (`-m`) so more devices can connect right away, and excess idle background receivers are cleaned up automatically when devices disconnect.
- **Auto-Tile & Focus (Spotlight) Layout:**
  - **Grid Mode:** Automatically tiles all active video windows evenly across the primary monitor's work area (a single connected screen expands to fill the work area).
  - **Focus (Spotlight) Mode:** Displays the selected primary screen on the **top (~75%)** and arranges the remaining screens **horizontally along the bottom (~25%)**.
  - **Instant Switching:** **Double-click** directly inside any video window to promote it to the top Focus screen (double-click it again to return to Grid), or switch using the **Screen Layout** dropdown, **Grid**, and **Re-tile** buttons in the main window.
- **Anti-Freeze & Auto-Close on Disconnect:** Automatically enables `-nofreeze -reset 5` (and disables `-nc`). When a device stops mirroring, its window closes immediately; if Wi-Fi drops unexpectedly, the window closes cleanly after 5 seconds instead of leaving a frozen frame, and the remaining screens automatically re-tile.
- **Network Interface Isolation (Hotspot / Wi-Fi Pinning):** Choose a specific network interface (such as your PC's **Windows Mobile Hotspot**) from the **Network Interface** dropdown. When pinned, AirPlay binds its sockets and Bonjour mDNS advertisements exclusively to that interface and pauses Bluetooth LE discovery so nearby devices on another Wi-Fi network or hotspot cannot discover or stream to this PC.
- **Machine-Unique Virtual MAC Addresses:** Each PC derives a unique locally-administered MAC prefix from its hardware ID so multiple PCs on the same network never collide on AirPlay Device IDs.
- **Admin Login Lock for Settings:** Program settings (AirPlay Name, Network Interface, Bluetooth Discovery, Autostart, Renderer, Fullscreen, and Advanced Arguments) are locked by default and automatically re-lock when the window is closed/hidden. Click **Unlock Settings (Login)** to authenticate (default password: `admin1234`) and use **Change Password** to set a custom password (stored as a salted SHA-256 hash). Live **Screen Layout** switching remains accessible during presentations without logging in.
- **System Tray Control:** Runs unobtrusively in the Windows system tray with options for autostart at login, Bluetooth LE discovery, video renderer selection (`Auto`, `D3D11`, `D3D12`, `Audio Only`), force fullscreen, and live session log viewer.

## Installation

Download the latest **Windows Installer (`.msi`)** or **Portable (`.zip`)** package from [**Releases**](../../releases/latest).

1. **Installer (`.msi`):** Double-click `uxplay-windows-x64.msi` to install.
2. **Portable (`.zip`):** Extract `uxplay-windows-x64-portable.zip` to any folder and run `uxplay-windows.exe`.

After launching, click the **uxplay-windows** icon in the Windows system tray to open the control window, or right-click it to **Restart**, **Open current log**, or **Quit**.

> [!IMPORTANT]
> **Windows Defender SmartScreen & Firewall**
>
> Because the executable and installer are not code-signed, Windows SmartScreen may show a warning on first run. Click **More info** -> **Run anyway**, or build the project from source below.
>
> When prompted by **Windows Firewall**, click **Allow** so iOS/macOS devices can discover and stream to your PC.
>
> On first launch, if **Bonjour Service** is not already installed on your PC, the app will prompt you to install it automatically for reliable AirPlay discovery (mDNS).

## Usage Guide

### Setting the AirPlay Name
1. Open the control window from the system tray icon.
2. Enter your desired name in **AirPlay Name**.
3. Click **Apply** — the app saves your preference and restarts automatically.

### Connecting Multiple Devices
- Connect your first device to `<AirPlay Name>` as usual.
- As soon as a device is connected, `<AirPlay Name> 2` automatically appears in the background for the next device (scaling automatically up to 8 simultaneous screens).

### Managing Multi-Screen Layout
- **Double-click** a small video window to expand it into **Focus Mode** (top 75%).
- **Double-click** the large Focus window to return to **Grid Mode**.
- Use the **Screen Layout** controls in the main window to pick a specific screen to focus, click **Grid** to divide all active screens evenly, or click **Re-tile** to snap manually moved windows back into place.
- When any device disconnects, its window closes automatically and the remaining active screens re-tile immediately (if the focused screen disconnects, the layout returns to Grid Mode).

## Advanced Configuration

Additional UxPlay command-line arguments can be configured in `arguments.txt`.

Configuration precedence:
1. `%ProgramData%\uxplay-windows\arguments.txt` (machine-wide, overrides user config)
2. `%APPDATA%\leapbtw\uxplay-windows\arguments.txt` (per-user)
3. Built-in default: `-n uxplay-windows -nh`

Environment variables are expanded at startup (for example, `-n %COMPUTERNAME% -nh`). GUI settings (**AirPlay Name**, **Renderer**, **Force Fullscreen**, and **Anti-Freeze**) take precedence over conflicting flags in `arguments.txt`.

## Building from Source

### Prerequisites
- Windows 10 or Windows 11
- [MSYS2](https://www.msys2.org/) installed in `C:\msys64`
- Native Windows Python 3.14 (for the WinRT Bluetooth LE beacon)
- Visual Studio Build Tools with the C++ workload (to build `dnssd.dll` and `mDNSResponder.exe`)
- .NET 8 SDK (for building the WiX `.msi` installer; optional if using `-SkipInstaller`)

### Build Commands
```powershell
# Full build, runtime bundling, self-test, portable ZIP, and MSI installer
.\build.ps1 package -Architecture x64

# Faster developer build (portable ZIP only, skips MSI)
.\build.ps1 package -Architecture x64 -SkipInstaller

# ARM64 build
.\build.ps1 package -Architecture arm64
```

Build outputs are placed in `out\<architecture>\artifacts` (`.zip` and `.msi`) and `release\` (staged runtime folder). See [docs/DEVELOPERS-GUIDE.md](./docs/DEVELOPERS-GUIDE.md) for detailed developer instructions.

## Credits & Upstream Projects

- [UxPlay](https://github.com/FDH2/UxPlay) — AirPlay Unix/Windows server implementation (GPLv3)
- [leapbtw/uxplay-windows](https://github.com/leapbtw/uxplay-windows) — Original Windows Qt tray wrapper and build system (GPLv3)
- [Apple mDNSResponder](https://github.com/apple-oss-distributions/mDNSResponder) — Bonjour / mDNS discovery (Apache 2.0 / 3-Clause BSD)
- [GStreamer](https://gstreamer.freedesktop.org/) — Audio/video decoding and rendering pipeline (LGPL)

> **Development Note:** The additional features and code modifications in this fork (GUI AirPlay naming, simultaneous multi-screen support, auto-tile/focus layout, and anti-freeze disconnect handling) were developed with **Gemini AI Agent**.

## License

This project is licensed under the **GNU General Public License v3.0 (GPLv3)**.
See [libuxplay/LICENSE](./libuxplay/LICENSE) and [docs/LICENSE.rtf](./docs/LICENSE.rtf) for full license details and third-party notices.
