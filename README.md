# ultraBattery

A tiny Windows tray tool that shows the battery level of Bluetooth keyboards, mice and gamepads.

Every connected device gets its own tray icon: the battery percentage on top, a small keyboard, mouse or gamepad symbol underneath. Hover an icon for the device name.

## Features

- One icon per connected Bluetooth input device (keyboard, mouse, gamepad), found automatically
- Controllers in Nintendo Switch mode are read directly (Switch Pro protocol), in the five steps they report: 100, 66, 30, 5 and 0%
- Joy-Cons and NES controllers charging in a Joy-Con Charging Grip on USB get an icon per rail, same five steps
- 8BitDo Ultimate 2 Wireless on its 2.4 GHz adapter: the controller is asked for its level through the adapter
- Icons appear and disappear within seconds when a device connects or disconnects
- Battery level refreshed every 60 seconds
- Orange at 30% and below, red at 15% and below
- Follows the light or dark taskbar theme and the display scaling
- Optional start with Windows (right-click menu)
- Keeps itself up to date: checks GitHub once a day for a new release and installs it
- About 43 KB, no installer, no runtime, no settings files

## Requirements

- Windows 10 or 11
- Bluetooth devices that report their battery level to Windows (Bluetooth LE battery service). If Windows shows a battery level for the device under Settings, Bluetooth & devices, ultraBattery shows it too. Controllers in Switch mode are the exception, Windows shows nothing for them but ultraBattery does.
- Other 2.4 GHz USB receivers are not supported, they don't pass the battery level on to Windows.

## Usage

Run `ultraBattery.exe` from the folder you want to keep it in. On first launch it adds itself to the Windows startup list; untick "Start with Windows" in the right-click menu to turn that off.

Windows 11 puts new tray icons into the overflow menu (^). Drag them onto the taskbar once and Windows remembers their place.

Right-click any icon for Refresh, Start with Windows, Check for updates and Exit.

## Building

Needs Visual Studio 2026 with the Clang toolset and CMake 4.2 or newer. Clone with `--recurse-submodules`, the shared base [ultra-tiny](https://github.com/Toddler-Boy/ultra-tiny) is a submodule.

```
cmake --preset vs
cmake --build --preset vs --config Release
```

The exe ends up in `Builds/vs/Release`.

## License

MIT, see [LICENSE](LICENSE).

## Credits

The device symbols follow the proportions of the [Font Awesome Free](https://fontawesome.com) solid icons keyboard, computer-mouse and gamepad, licensed under [CC BY 4.0](https://creativecommons.org/licenses/by/4.0/).
