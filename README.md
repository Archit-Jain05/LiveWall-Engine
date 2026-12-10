# LiveWall

A live video wallpaper for Windows, for both the desktop and the lock screen, with a clock, a greeting and widgets on the lock screen.

## Install

1. Download **LiveWall-Setup-x.y.z.exe** from [Releases](https://github.com/Archit-Jain05/LiveWall-Engine/releases).
2. Run it. Windows may say "Windows protected your PC", because the installer isn't code-signed. Choose **More info**, then **Run anyway**.
3. LiveWall opens when setup finishes. Choose a video (or a picture) for the desktop and the lock screen.

The installer includes everything LiveWall needs, .NET among them. It runs on Windows 10 (2004 or later) and Windows 11, 64-bit.

Setup has two options, both on by default:

- **Live lock screen**: adds a small background service that plays your video, with the clock and widgets, on the lock and sign-in screens. While you're signed in it waits with nothing loaded, using about 6 MB.
- **Start LiveWall when I sign in**.

Uninstalling removes the service and gives the lock screen back to Windows.

## What's in it

- **Desktop**: your video or picture behind the desktop icons. It pauses while it's covered and, if you want, on battery.
- **Lock screen**:
  - **Video**: your video plays on the lock screen.
  - **Clock and greeting**: four clock styles (in any colour, or matched to the wallpaper), and a greeting for the time of day. Each can use any font you have installed.
  - **Clock animation**: none, a split-flap flip when a digit changes, or digits drawn in by a pen when the lock screen comes up.
  - **Widgets**: in sizes 1×1, 2×1, 1×2 and 2×2. They go on the left, right, top or bottom, and you can reorder them:
    - Calendar, weather and battery.
    - Analog clock, with Classic and Sport faces.
    - GitHub contributions, and AI limits.
    - A quote of the day.
    - Countdown: the days to your event, with its name, date and an icon you pick.
    - Homelab: your home server's memory, apps, temperature, storage, last backup and newest alert.
    - Up to four picture widgets, each a single picture or a slideshow.
  - **Colours**: colourful, black and white, or one colour. The widget background is black, matched to the wallpaper, or any colour. The border is thin grey, each widget's own colour, matched to the wallpaper, or any colour.
- **LiveWall Settings**: one window for all of it. A small tray icon has the quick actions.

Some widgets need data from outside LiveWall:

- **Weather**: set your city in **Widgets → Weather → Location**. It comes from [Open-Meteo](https://open-meteo.com).
- **GitHub**: enter your username. Only public contributions are shown.
- **AI limits**: reads Claude usage from the `cswap` tool when it's installed. Without it, the widget stays hidden.
- **Battery**: shows this PC's battery. Bluetooth devices appear when the Pulse desktop widgets' helper is running.
- **Homelab**: in **Widgets → Homelab**, enter your homelab dashboard's address (`http://` on your Tailscale network, or a public `https://` one) and a widget key made on the dashboard's Widgets page. The key can only read the summary. The widget refreshes every 2 minutes while the lock screen is up.

## Antivirus

LiveWall isn't code-signed. Its lock screen service runs as SYSTEM, watches the keyboard on the sign-in screen (to catch the key that wakes it), and changes Windows' lock screen settings. Some antivirus programs flag that combination by its behaviour. Kaspersky, for example, has reported it as `VHO:Trojan.Win32.Injuke.gen`, a heuristic detection, and removed the service.

If yours does, add `C:\Program Files\LiveWall\livewall.exe` to its exclusions, then reinstall the lock screen in **LiveWall → Lock screen → Install**. LiveWall shows a notification after you sign in if its service has gone missing.

## Build

Requirements:

- [TDM-GCC](https://jmeubank.github.io/tdm-gcc/) (64-bit), for the engine (`livewall.cpp`).
- The [.NET 10 SDK](https://dotnet.microsoft.com/download), for LiveWall Settings (`settings/`).
- [Inno Setup 6](https://jrsoftware.org/isinfo.php), for the installer (`installer/LiveWall.iss`).

Commands:

```powershell
.\build.ps1             # the engine only: livewall.exe
.\build-installer.ps1   # everything: dist\LiveWall-Setup-<version>.exe
```

`livewall.exe --install` installs the lock screen service, and `--uninstall` removes it (both need admin).
