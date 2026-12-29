# Huawei Mouse CD28S for macOS

English | [简体中文](README.zh-CN.md)

A small native macOS utility for the HUAWEI Mouse CD28 / CD28S. It configures DPI stages and the polling rate, and blocks the NearLink receiver's periodic phantom HID events that can wake the display.

![Huawei Mouse CD28S](img/en.png)

## Features

- **DPI:** four stages. Adjust the active stage's DPI (100–30000, 50 DPI step) with a slider or numeric input.
- **Polling rate:** 125 / 250 / 500 / 1000 / 2000 / 4000 / 8000 Hz. 8000 Hz is wired-only; on NearLink it is written as 4000 Hz. The rate is stored per device profile and shared by all four DPI stages.
- **Phantom event guard:** an optional root daemon (`--seize-daemon`) exclusively opens the NearLink receiver's composite HID interface (Usage Page 1 / Usage 6), preventing the periodic consumer reports from waking the display.
- **Live updates:** the UI checks for changes every 2 s. While holding the interface, the guard queries the mouse profile itself, so polling never releases exclusive access.
- **UI:** dark, compact window (580×180); English, Simplified Chinese, Traditional Chinese, Japanese, and Korean, selected from the system language. Closing the window quits the app.

## Requirements

- macOS 13 or later
- HUAWEI Mouse CD28 or CD28S (NearLink dongle or USB)
- Input Monitoring permission
- Administrator password to enable the phantom event guard

## Install

1. Download `Huawei Mouse CD28S.dmg` from Releases, or build it locally.
2. Open the DMG and drag **Huawei Mouse CD28S** to **Applications**.
3. Open the app, then grant **Input Monitoring** in **System Settings → Privacy & Security → Input Monitoring**: add `Huawei Mouse CD28S.app`, enable it, and relaunch the app.
4. Click **Prevent Phantom Events** and enter the administrator password.

The app is ad-hoc signed. Rebuilding changes its cdhash, so the Input Monitoring entry must be removed and re-added after each rebuild. After a reboot, enable the guard again; it does not install a launch daemon.

## Build

Requires Xcode command line tools and a recent stable Rust toolchain installed with `rustup` (tested with Rust 1.101).

```sh
./build_app.sh   # builds dist/Huawei Mouse CD28S.app
./make_dmg.sh    # builds dist/Huawei Mouse CD28S.dmg
```

`make_dmg.sh` briefly uses Finder to set the disk image window layout. Regenerating `assets/AppIcon.icns` or the DMG background requires Python 3 with Pillow; generated assets are included in this repository.

## Notes

1. Tested only on a MacBook Pro with M1 Pro running macOS 15.3.1. Other devices and OS versions have not been tested.
2. If it does not work or you find bugs, you are welcome to fork this repository and modify it (you may also use AI).
3. License: MITNC-1.1 (MIT + No Capture). See [LICENSE](LICENSE).
