# Varispeed for Windows

**Tape-style varispeed for your whole DAW on Windows.** Slow down or speed up everything your DAW plays (playhead, automation, synths, plugins, effect tails) with the pitch following the speed, like a tape machine.

- **50% to 200% speed** (−12 to +12 semitones), changed live while playing
- **Smooth, tape-like glides** between speeds
- **Records what you hear** to a WAV file at your project's sample rate, ready to drag back into your DAW
- **Works with any audio interface** or your PC's speakers
- A small **tray app** (the dial icon by the clock); nothing to configure in your DAW beyond picking a driver

## How it works

On the Mac, Varispeed is a virtual audio device. On Windows it's an **ASIO driver**. DAWs on Windows render audio whenever their ASIO driver asks for the next buffer, and the Varispeed driver deliberately asks **slower or faster than real time**. At 75%, it asks for audio 75% as often, so the entire DAW engine runs at 75% speed without knowing anything is different.

The driver then plays that stream on your real audio interface in real time, either through **the interface's own ASIO driver** (lowest latency) or through Windows audio (WASAPI). It resamples the stream so the pitch follows the speed, just like tape. Everything runs inside the driver, in your DAW's process. The tray app only controls it, so you can close and reopen the app without interrupting your DAW.

It's a normal user-mode ASIO driver (a DLL), not a kernel driver, so it doesn't need a reboot or special signing.

## Requirements

- **Windows 10 or 11, 64-bit**, and a **64-bit DAW** that supports ASIO (Ableton Live, Reaper, Cubase, FL Studio, Bitwig, Studio One, ...).
- Administrator rights once, to register the driver.

## Install

**With the installer:** download `VarispeedSetup.exe` from the [latest Windows release](https://github.com/luca-matei/varispeed/releases) and run it. Windows may show a SmartScreen warning because the installer isn't code-signed: click **More info → Run anyway**.

**From source** (Visual Studio 2022 or its free Build Tools, with *Desktop development with C++*). In a *Developer PowerShell for VS 2022*:

```powershell
git clone https://github.com/luca-matei/varispeed.git
cd varispeed
powershell -ExecutionPolicy Bypass -File windows\build.ps1 -Install
```

Either way, Varispeed is installed to `C:\Program Files\Varispeed`, the ASIO driver is registered, and the app opens. Look for the **dial icon** in the notification area (you may need to click **^** to see it, and you can drag it onto the taskbar to keep it visible).

The installer never changes your default audio devices or touches any other audio driver.

## Update

Close your DAW, then run the newer `VarispeedSetup.exe` from the [releases page](https://github.com/luca-matei/varispeed/releases). It replaces the old version in place and keeps your settings and recordings. (If a DAW still had the driver open, Windows finishes the update at the next restart.)

## Set up your DAW

**Ableton Live:** Options → Settings (Preferences in older versions) → Audio → **Driver Type: ASIO**, **Audio Device: Varispeed**. Under **Input Config** you can turn the inputs off (they're silent).

**Reaper:** Options → Preferences → Audio → Device → **ASIO**, driver **Varispeed**.

**Other DAWs:** choose the **Varispeed** ASIO driver in the DAW's audio preferences.

Then, in the Varispeed panel (click the dial icon):

- Leave **Output to device** on, and choose the device and outputs you want to hear. It starts with **Windows default**, which follows whatever Windows is set to.
- **For the lowest latency, choose your audio interface's ASIO driver** in the device list (it's marked **(ASIO)**). Set its buffer size to 128 or less in the interface's own control panel. If your device has no ASIO driver, turn on **Exclusive mode** instead.

Press play in your DAW and you should hear it as usual. At 100% it sounds exactly like your DAW, just with some extra latency (shown in the panel).

| Output | DAW to speaker at 100% (DAW buffer 128) |
|---|---|
| Your interface's **ASIO driver**, buffer 64 | about 10 ms |
| Your interface's **ASIO driver**, buffer 128 | about 13 ms |
| A Windows device in **exclusive mode** | about 14 ms |
| A Windows device in shared mode (default) | about 25–40 ms |

The DAW's own buffer counts too: use 128 or less in the DAW for Varispeed. At slow speeds latency grows a little, because each DAW buffer lasts longer in real time.

**The DAW uses Varispeed, and Varispeed uses your interface.** Don't also choose the interface's ASIO driver in the DAW: the DAW talks only to Varispeed. Many ASIO drivers can only be open in one program at a time, so close other programs that use it.

## Using it

| Control | What it does |
|---|---|
| **Speed slider** | 50% at the left, **100% in the middle**, 200% at the right. **Double-click** it to reset to 100%. |
| **Speed readouts** | **Double-click** the percentage or the semitone value to type an exact number, then press Enter. |
| **−12 st / −1 st / +1 st / +12 st** | Bump the speed down or up by that many semitones from where it is now. |
| **100%** (or Ctrl+0) | Back to normal speed. |

Right-click the dial icon for **Start with Windows** and **Quit**. Quitting puts the speed back to 100%. In your DAW, the ASIO **control panel** button for Varispeed opens the app.

## Recording

Press **Record**, play with the speed, press **Stop**. The latest take appears in the panel: **drag and drop it into your DAW**. Earlier takes stay in the recordings folder.

- Takes are 32-bit float stereo WAV files at **your project's sample rate**, so the speed changes are baked in and the take plays back exactly as you heard it.
- They're saved to `Music\Varispeed Recordings` by default. Use **Change…** to pick another folder. Click the folder name to show it in File Explorer.

**Recording in other apps (OBS, etc.):** record your audio interface's **loopback** or Windows' "what you hear" of the output device Varispeed plays on, or use Varispeed's own recorder.

## Limitations

- **Live input while varispeeding isn't supported.** The driver's two inputs are silent. Record external audio with a different setup.
- **Your DAW's tempo display doesn't change**, and its time display falls behind (or ahead of) a real clock. That's expected: the DAW thinks it's playing normally.
- **MIDI clock and Ableton Link drift** from external gear while you're not at 100%.
- **Latency:** about 10–15 ms from DAW to speaker through your interface's ASIO driver or exclusive mode, 25–40 ms through Windows' shared mode (see the table above). The panel shows the current value. In shared mode other apps can keep playing on the same device; with ASIO or exclusive mode they usually can't.
- **One DAW at a time** can use the driver (as with most ASIO drivers).
- Stereo only (2 channels). Sample rates 44.1 to 192 kHz. DAW buffer sizes 32 to 2048.
- 64-bit DAWs only.

## Uninstall

Settings → Apps → **Varispeed** → Uninstall. If you installed from source: `powershell -ExecutionPolicy Bypass -File windows\uninstall.ps1`. **Your recordings are never deleted.**

## Troubleshooting

- **Varispeed isn't in my DAW's ASIO driver list:** reinstall (the driver must be registered as administrator), and make sure the DAW is 64-bit.
- **The panel says "Varispeed isn't open in a DAW":** choose the Varispeed ASIO driver in the DAW, and make sure the DAW's audio engine is on.
- **No sound:** check that **Output to device** is on and the right device and outputs are chosen. If the panel says the device is busy or in use, another app has it (for example a second DAW, or another program using the interface's ASIO driver). Close that app, or pick another output.
- **The interface's ASIO driver isn't in the device list:** install the interface maker's 64-bit driver. Generic drivers like ASIO4ALL or FlexASIO show up too.
- **"Windows doesn't allow exclusive mode":** in Sound settings, open the device's properties → **Advanced**, and tick *Allow applications to take exclusive control of this device*. Or turn exclusive mode off.
- **Crackles or dropouts with ASIO or exclusive mode:** Varispeed adds a little latency by itself when it sees a dropout. If they keep coming, raise the buffer size in the interface's ASIO control panel, or the DAW's buffer size.
- **Crackles at 200%:** at double speed your DAW has half the time to render each buffer. Raise the DAW's buffer size, or freeze heavy tracks.
- **Check the driver without a DAW:** run `"C:\Program Files\Varispeed\vsasiohost.exe"` from a terminal. It plays a test tone through the driver at several speeds and reports whether the clock runs at the right speed.

## For developers

```
windows/
  core/       Portable engine: speed curve, DAW buffer clock, DAW -> ring -> libsamplerate -> output bridge, WAV recorder
  driver/     The ASIO driver DLL: ASIO interface, clock thread, outputs (AsioOutput: the interface's ASIO driver;
              WasapiOutput: shared or exclusive), COM registration
  app/        The tray app (Win32)
  common/     Shared memory between app and driver, settings (registry), device list
  tools/      vsasiohost: loads the driver like a DAW and checks its clock; fakeasio: a pretend ASIO interface for tests
  tests/      core_test: simulation test of the engine (runs on any OS)
  installer/  Inno Setup script for VarispeedSetup.exe
```

- **Release:** push a tag `windows-vX.Y.Z` (e.g. `git tag windows-v1.0.1 && git push origin windows-v1.0.1`), or create a release with a new tag of that name on GitHub's Releases page. The workflow builds, tests, and attaches `VarispeedSetup.exe` for that version to the release (a few minutes later).
- **Build:** `windows\build.ps1` (Visual Studio + CMake), or cross-compile from Linux/macOS with `windows/build_mingw.sh`. The [Windows workflow](../.github/workflows/windows.yml) builds with both, runs the tests, loads the driver on a Windows machine, plays through a pretend ASIO interface (`tools/fakeasio.cpp`) to check pitch, outputs and latency, and builds the installer.
- **Test the engine anywhere:** `windows/tests/build_linux.sh` simulates a DAW and an output device with clock drift and wake-up jitter, glides the speed around, and checks that there are no glitches, no dropouts and that the pitch follows the speed exactly. It also measures the latency for each kind of output and fails if it grows.
- The engine is a port of the macOS bridge (`bridge/VSBridge.c`). The big difference is that the driver owns the clock. Each DAW buffer is stamped with the exact time it joins the Varispeed timeline, and the output follows the exact speed curve. So the macOS driver's workarounds for Core Audio's clock estimation aren't needed. Glides keep the same shape (linear in 1/speed) and about the same speed: an octave takes 0.4 s down and 0.8 s up.
- The ASIO interface is declared in `driver/asio.h`, written from the documented ASIO 2 interface, so no Steinberg SDK download is needed. ASIO is a trademark of Steinberg Media Technologies GmbH.
- App ↔ driver: settings in `HKCU\Software\Varispeed`; live values in the shared memory block `Local\Varispeed.Control.v2` (`common/VSShared.h`).
