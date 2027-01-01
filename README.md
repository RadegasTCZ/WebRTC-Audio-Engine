# WebRTC Audio Engine

Author and maintainer: Radek Boruta ([RadegasTCZ](https://github.com/RadegasTCZ))

A Windows 11 microphone **effect pack** (a Voice Clarity-style effect), built on upstream WebRTC audio processing
and, for Voice Isolation, RNNoise (see [Credits](#credits)).
Once installed, choose **WebRTC Audio Engine** under Settings > System > Sound > (microphone) > Audio enhancements.

Processing chain (48 kHz internally, other rates are resampled; the effect adds a fixed 60 ms of latency, a few ms
more on a microphone that is resampled):
cleanup filters (rumble high-pass 60/80/120 Hz, hiss low-pass 10/9/8 kHz, gentle/normal/strong) -> **AEC3** echo cancellation (with the speakers'
loopback as reference, automatic echo timing and clock-rate tracking) -> **noise suppression** (6/12/18/21 dB,
optionally smoothed) or **Voice Isolation** in its place
-> **AGC2** automatic gain -> -1 dBFS limiter. The mic volume slider is applied in software where the OEM chain
used to apply it.

**Voice Isolation** (off by default) is a stronger alternative to noise suppression, which it replaces while it is on.
It runs the 21 dB noise suppression with its gains smoothed across frequency (less warbling) and then [RNNoise](https://github.com/xiph/rnnoise), a
small neural network for speech, on the result. RNNoise listens to the microphone before noise suppression, where
voice and noise are still as they are, and removes whatever it does not take for voice completely, with no limit
(keyboard clicks, for example). In loud noise some voice
can be lost with it, and it does not remove other people's voices. A very quiet noise (-90 dBFS) shaped like the room's keeps the pauses from becoming digital
silence; a muted microphone stays silent. On speakers, when both sides talk at once, echo cancellation already takes
something out of your voice, and Voice Isolation may then take the rest for noise and cut more of it: use headphones, or
normal noise suppression if that matters more to you. The separate **Smooth** switch (also off by default) applies only the
smoothing to normal noise suppression.
The tray flyout and Windows Settings have one noise suppression switch for both: off switches Voice Isolation off
too, on brings back the one that was in use. Voice Isolation itself is switched in the settings window.

It covers DEFAULT, COMMUNICATIONS and SPEECH capture streams. Because the echo reference is everything the PC
plays, it also removes game or music audio that leaks into a headset mic, which an app's own echo cancellation
(it only knows the app's own playback) does not. Apps that open the microphone in raw mode skip it completely,
see [Which apps it reaches](#which-apps-it-reaches).

**Status:** works on the developer's machines and a few test PCs (Realtek HD Audio, SoundWire, USB mics).
Official releases, published on this repository's Releases page, are signed with a Certum open-source
code-signing certificate ("Open Source Developer Radek Boruta", issued by Certum Code Signing 2021 CA) and
timestamped. Any other copy, including one you build yourself, is used at your own risk.

**What the installer changes on your PC's trust settings:** the driver packages are signed by the author, not by
Microsoft. Windows installs such packages silently only if their publisher is trusted, so the MSI adds the
certificate it ships with (public part only) to the computer's **Trusted Publishers** store. It is not added to
the trusted root authorities: Certum's root is already trusted by Windows. While it is there, Windows installs
any driver package signed with this certificate without asking. Uninstalling removes the trust again (if the
installer was the one that added it). To check: `certlm.msc` > Trusted Publishers > Certificates.

The effect-pack mechanism uses an undocumented Windows schema, so a Windows update could break it.

## Which apps it reaches
Windows runs microphone effects only for apps that let it. An app that opens the microphone in **raw mode** gets
the unprocessed signal: no effect pack runs for it, not this one, not Windows' own Voice Clarity, not the PC
maker's default effects. Only processing inside the microphone itself (for example a USB or wireless headset's
own chip) still applies. Nothing in an effect can change that; it is the app's choice.

- **Microsoft Teams: do not count on it.** Microsoft's calling apps do their own echo and noise processing and
  open the microphone in raw mode, unless the device is on Microsoft's own list of certified devices. Microsoft
  documented this for Skype and Lync (white paper "Lync and Skype Audio Offloading of Digital Signal Processing
  Effects in Windows 8.1", 2014), and Teams appears to behave the same way.
- **Browsers** (Chrome, Edge and other Chromium-based ones, including web versions of call apps) may also open
  the microphone raw when they run their own echo cancellation, depending on the browser and the microphone.
- **Discord** has an option in its voice settings to bypass Windows' input processing; it must be off for the
  effect to reach Discord.
- Most other apps (recorders, games' voice chat, apps that just use the default microphone) go through the effect.

The tray icon shows it. Windows 11 first puts new tray icons behind the **^** arrow; to keep this one in sight,
turn on **WebRTC Audio Engine** under Settings > Personalization > Taskbar > Other system tray icons.

- A **blue dot** means a microphone is being recorded through the effect.
- A **blinking red dot** means an app is recording a microphone that has WebRTC Audio Engine selected, but the
  effect is not processing it: the app uses raw mode (or exclusive mode), or the effect is not running. It blinks
  for a minute or until you open the flyout, then stays red while the recording lasts (steady from the start when
  Windows' "Animation effects" is off). The flyout then opens on that microphone with its row dots red (blinking
  too, unless animations are off); pointing at a row says "Recorded without the effect".
- A **steady red dot** without that warning means the echo cancellation cannot line up the echo: it reaches the
  microphone before the effect gets its copy of the speaker sound, so some echo may get through. The
  flyout's echo cancellation row shows the value. It usually comes from a speaker device that delivers its sound in
  large chunks (some Bluetooth, HDMI or USB devices). If it stays, collect the logs and report it.

If every app shows the red warning, the effect itself is not running: collect the logs and report it. The script
`scripts\Collect-Log.ps1` from this repository gathers them (the installer does not include it); see
[Install for development](#install-for-development-admin-powershell) for where the logs are.

Limits: Windows does not say which app records a microphone, or in which mode. If one app records a microphone in
raw mode while another records the same microphone through the effect, the tray shows it as processed (blue). With
more than 8 microphones in use at once, one without live meters is not checked.

WebRTC Audio Engine is an independent project. It is not affiliated with or endorsed by Microsoft, Google, the WebRTC
project or any other upstream author.

## Privacy
Everything runs locally; there is no network code. The effect writes a diagnostic log on the PC (see below);
it records settings, timings and levels, never audio. The tray app keeps a small log of its own in your temp folder:
microphone names and when a microphone was recorded without the effect, never app names or audio. An
administrator can switch on a short diagnostic audio recording (`DiagDumpSeconds` under
`HKLM\SOFTWARE\WebrtcAudioEngine\Diagnostics`); it is off by default.

## Layout
- `src/` the effect (APO DLL loaded by audiodg) and the processing core
- `app/` "WebRTC Audio Engine Settings": settings window + tray flyout (microphone picker, activity dots) and the
  tray icon's status (session watcher, status model), sharing one drawing kit (`Ui.*`)
- `installer/` the MSI (`Product.wxs`) and its custom action (`SetupActions.cpp`)
- `tools/` build-time helpers (`MakeIcon`: generates the app icon from `app/Glyph.h`)
- `package/` driver packages: `component` (the effect), `app` (the settings app as a software component) and
  `extension` (attaches both to the PC)
- `scripts/` build, install and settings scripts
- `tests/` offline tests (`ProcessorTests`, `AppTests`: the settings app's colour and status logic, `ApoHarness`), live checks (`CaptureTest`: mic; `PathProbe`: speaker path
  vs echo reference; `ClockProbe`: real device clock rates) and `AecDumpXcorr` (echo timing in a diagnostic recording)
- `third_party/` RNNoise, the SpeexDSP resampler and WebRTC build stubs; see `third_party/UPSTREAM.md`

Build output, upstream sources and logs live **next to** the clone, not inside it: `..\build`, `..\upstream`,
`..\logs`. Clone into a folder of its own (e.g. `C:\src\webrtc-audio-engine\webrtc_driver`).

## Prerequisites
Built and tested with:
- Windows 11 x64
- Visual Studio 2026 (MSVC 14.52) with the "Desktop development with C++" workload
- Windows SDK and **Windows Driver Kit** 10.0.28000 (the WDK provides `Inf2Cat.exe`)
- CMake 4.4 (any version with the "Visual Studio 18 2026" generator)
- PowerShell 7.7 (Windows PowerShell 5.1 works for the scripts too) and the built-in `tar.exe`
- For the MSI: .NET SDK 10 and WiX 7.0.1
- Admin rights for `New-TestCert.ps1` and anything that installs

## Build (x64)
```powershell
.\scripts\Fetch-Upstream.ps1                      # once: pinned WebRTC + Abseil + Chromium sources into ..\upstream (content-checked)
cmake -S . -B ..\build -G "Visual Studio 18 2026" -A x64
cmake --build ..\build --config Release
.\scripts\Run-Tests.ps1                           # offline tests: ProcessorTests (processing core) + AppTests (settings app)
..\build\Release\ApoHarness.exe ..\build\Release\WebrtcVoiceApo.dll
.\scripts\Check-CpuSafety.ps1                     # every AVX instruction is behind a CPU check (runs on any x64 CPU)
```

## Install for development (admin PowerShell)
```powershell
.\scripts\New-TestCert.ps1          # once: test-signing certificate (remove later with -Remove)
.\scripts\Build-Package.ps1         # stage + sign the driver packages into ..\build\package
.\scripts\Install-Package.ps1       # install the effect pack + settings app (restarts Windows Audio)
.\scripts\Install-SettingsApp.ps1   # optional: update just the settings app from the build folder
.\scripts\Set-VoiceSettings.ps1     # show/change settings from the command line
.\scripts\Collect-Log.ps1           # copy the newest log segments + the tray log to ..\logs, show the end (-All, -Zip)
```
The effect logs to audiodg's own temp folder, `C:\Windows\ServiceProfiles\LocalService\AppData\Local\Temp\WebrtcAudioEngine`
(admins only), as `engine-<start time>.log` segments: a new one per audio session, per day and per 1 MB. It keeps
the newest 10, none older than 14 days; uninstalling removes them. The tray app logs to
`%TEMP%\WebrtcAudioEngine-Tray\tray.log` of the signed-in user (rolled to `tray.old.log` at 256 KB); uninstalling
leaves it.

Installing the driver installs the settings app too: Windows runs `WebrtcAudioEngineSettings.exe /install` from the
package, which adds it to Program Files, the Start menu, sign-in (tray icon) and, when installed without the
MSI, its own Apps & features entry (log: `%ProgramData%\WebrtcAudioEngine\setup.log`).

Uninstall everything: `.\scripts\Uninstall-Package.ps1` (settings are kept).

Test signing mode is not needed: the packages are user-mode only, so Windows only has to trust the signing
certificate (New-TestCert.ps1 puts it in LocalMachine Root + TrustedPublisher). Tested with Secure Boot on.

## Installer (MSI)
```powershell
dotnet tool install --global wix --version 7.0.1   # once (.NET SDK needed); then: wix eula accept wix7
.\scripts\Build-Package.ps1
.\scripts\Build-Msi.ps1                            # -> ..\build\msi\WebrtcAudioEngine-<version>.msi
```
The MSI copies the signed packages to Program Files\WebrtcAudioEngine\Driver, together with `LICENSE.txt` and
`THIRD-PARTY-NOTICES.txt`. Its custom action trusts the bundled certificate (TrustedPublisher, plus Root if
self-made, as in builds made with these scripts), installs the packages and restarts Windows Audio (a repair of
the same version leaves Windows Audio running). It is the only "Installed apps" entry: removing it removes the drivers, the settings app and any
certificate trust it added (settings are kept). An upgrade removes the old version first. Requires Windows 11 x64.

## Credits
- [RNNoise](https://github.com/xiph/rnnoise) by Jean-Marc Valin and the Xiph.Org Foundation: the neural network and the
  processing behind Voice Isolation, with its trained light model. The method is described in J.-M. Valin,
  [A Hybrid DSP/Deep Learning Approach to Real-Time Full-Band Speech Enhancement](https://arxiv.org/abs/1709.08243).
- [WebRTC](https://webrtc.org) by the WebRTC project authors: echo cancellation (AEC3), noise suppression and
  automatic gain (AGC2).
- [SpeexDSP](https://github.com/xiph/speexdsp) (Xiph.Org Foundation): the resampler. Also used: Abseil and PFFFT.

These projects are not affiliated with this one and do not endorse it.

## Licence
Copyright (C) 2026 Radek Boruta (RadegasTCZ). GPL-3.0-or-later (see `LICENSE`). The binaries also contain WebRTC (BSD-3-Clause + patent grant), Abseil
(Apache-2.0), RNNoise (BSD-3-Clause), PFFFT (BSD-style) and the SpeexDSP resampler (BSD-3-Clause); their full
licence texts are in `THIRD-PARTY-NOTICES.txt`, and `third_party/UPSTREAM.md` lists the exact revisions and
local changes.
