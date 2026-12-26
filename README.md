# LumaGuard Desktop

A small Windows tray app that looks after your screens: brightness, screens you're not using, and switching everything off
when you leave. It works with any monitor or laptop screen and takes extra care of OLEDs.

![Settings window](docs/settings.png)

One native program: about 370 KB, 2 MB of memory (5 MB once you have opened Settings), and no measurable processor use while it waits.

## What it does

**Automatic** is on by default. On an OLED it shifts static things very slightly, hides the taskbar after 3 minutes unused
and turns the screen black after 5 (10 if it's your only screen). Other screens are left alone. Everything powers off after
15 minutes away from the PC. Turn **Automatic** off for any screen to choose for yourself. New screens are picked up as soon as
you plug them in.

- **When unused:** leave a screen on, dim it or turn it black after a time you choose. A screen is unused when the mouse and
  the window you're using are elsewhere, so one can rest while you work on another. Fullscreen games and playing videos keep
  it lit, and so does playing with an Xbox-style controller.
- **Taskbar:** fades or switches to black once a screen has been unused for a while.
- **Pixel shift:** moves the taskbar, and a window that has been maximized for 5 minutes, one pixel at a time and never more
  than a few pixels. It works with any app and doesn't read the screen. Fullscreen games and playing videos aren't moved.
- **Good night** (Ctrl+Alt+N): every screen goes black, then powers off after 20 seconds. Screens can be left out; then the
  others only go black, because Windows can't power off just one. It can also start on a timer or when nobody touches the
  PC. A key, a click or a real mouse movement brings everything back.
- **Black out** (Ctrl+Alt+B): turns the OLED black right away, or every screen if there's no OLED.
- **Brightness:** uses the best control available: the screen's own (laptop panels, DDC/CI, or IP Remote on Samsung smart
  monitors), then Windows' HDR level, then software dimming.
- **Warm colours:** switches Windows' own Night light and sets its strength.

Screens are recognised by the panel itself, not by Windows' display number, so unplugging one or changing between
extend, duplicate and single-screen modes doesn't mix up your settings.

## Install

1. Download `LumaGuard-Desktop.exe` from the [latest release](https://github.com/GreatManBear/lumaguard-desktop/releases/latest).
2. Put it in a folder of its own, such as `Documents\LumaGuard Desktop`. Settings are saved next to it.
3. Run it. Left-click the tray icon for settings, right-click for the menu.

You need Windows 11. The program isn't signed, so Windows may warn you the first time: choose **More info**, then
**Run anyway**. Each release lists a SHA-256 so you can check your download.

Once a day the app asks GitHub for the newest version number and tells you in Settings and the tray menu if there is one. It
sends nothing about you or your PC beyond what any web request does, and installs nothing. You can switch this off in Settings.

To update, choose **Exit** from the tray menu and replace the file. Your settings stay.

To build it yourself, install the [Visual Studio Build Tools](https://visualstudio.microsoft.com/downloads/) with the C++
workload and run `src\build.cmd`.

## Samsung smart monitors

These ignore the usual brightness commands but can be controlled over your home network:

1. On the monitor, open Settings > All Settings > Connection > Network > Expert Settings > IP Remote and enable it.
2. In LumaGuard Desktop, press **Connect**.
3. Choose Allow on the monitor.

The access key is stored encrypted for your Windows account.

## Laptops and handhelds

The built-in screen gets the same options as any other. The app tries to detect an OLED; if it guesses wrong, switch
**This is an OLED**. On most of these PCs, powering the screen off also puts the PC to sleep, so when you're just away the app
only turns the screen black and leaves sleeping to Windows. Good night from the menu or hotkey does power it off.

This part is new and hasn't been tested on a real laptop or handheld yet. Reports are welcome.

## Good to know

- Snapped and floating windows aren't shifted, only maximized ones. Most OLED monitors also shift the whole picture
  themselves, so keep that on.
- Some Samsung monitors disconnect and reconnect on their own in standby. The app ignores that until the screens are back on.
- No software can promise to prevent burn-in. This only reduces how long static things stay lit.
- Some monitors lock their brightness while HDR is on. The app notices and uses Windows' HDR level instead.
- A black taskbar doesn't give windows extra room. Windows' own auto-hide does, but only for every screen at once; it's
  under **More options**.
- If one browser has windows on two screens and plays a video, both stay lit until Good night.
- PlayStation controllers only count as activity when they appear as Xbox controllers, for example through Steam.
- Windows has no official way to set the HDR level or Night light, so a Windows update could break those two.

Tested on a Samsung Odyssey G80SD and an Alienware AW2725QF.

## Credits

The Samsung protocol follows [samsung-odyssey-brightness](https://github.com/OldValencia/samsung-odyssey-brightness).
Ideas, but no code, came from [OLED Engine](https://github.com/dxrksin/OLED-Engine) and
[Display Dimmer](https://displaydimmer.com/). Not affiliated with Samsung, Dell or Microsoft.

[MIT licence](LICENSE)
