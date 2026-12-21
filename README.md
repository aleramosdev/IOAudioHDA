<p align="center">
  <img src="Resources/AudioHDA-phosphor-256.png" width="160" alt="IOAudioHDA icon">
</p>

<h1 align="center">IOAudioHDA</h1>
<h2 align="center">I created it for my own personal use and am sharing it with the community.</h2>

<p align="center">
  Native HD Audio for Hackintosh, injected by the bootloader.<br>
  One kext. Not a Lilu plugin. No AppleALC, no AppleHDA, no <code>alcid</code>.
</p>

<p align="center">
  <img src="https://img.shields.io/badge/macOS-11%20to%2027-1f2a44">
  <img src="https://img.shields.io/badge/arch-x86__64-1f2a44">
  <img src="https://img.shields.io/badge/boot-OpenCore%20%7C%20Clover-1f2a44">
  <img src="https://img.shields.io/badge/license-GPL--3.0-1f2a44">
</p>

---

## View Page ➦ [IOAudioHDA](https://chris1111.github.io/IOAudioHDA/)

IOAudioHDA is a kernel extension that drives Intel High Definition Audio controllers and codecs directly. It reads the codec's widget graph at boot, finds the speaker, headphone, line out and microphone paths by itself, and publishes normal audio devices to macOS.

It is a single kext that loads from your EFI folder:

- **It does not need Lilu.** It is not a Lilu plugin and patches nothing.
- **It does not need AppleALC or AppleHDA.** macOS Tahoe 26 removed AppleHDA.kext, which left AppleALC with nothing to patch. IOAudioHDA does not use AppleHDA at all.
- **It does not touch the system volume.** Nothing is installed in `/System` or `/Library/Extensions`.
- **SIP can stay fully enabled.** IOAudioHDA is injected by the bootloader, so System Integrity Protection does not need to be relaxed: `csr-active-config` can stay at `00000000`.
- **USB audio keeps working.** USB microphones, webcams and USB sound cards work alongside it.

## How it works

macOS talks to audio drivers through Apple's **IOAudioFamily**. Since macOS 11, IOAudioFamily only exists inside the system kernel collection, and a kext injected by the bootloader cannot link against it. IOAudioHDA solves this in four steps:

1. **It brings its own IOAudioFamily.** Apple's open-source IOAudioFamily 740.1 is built into the kext, so IOAudioHDA starts from the bootloader with nothing else.
2. **Its classes have their own names.** The built-in classes are called `IOAudioHDA_IOAudioEngine`, `IOAudioHDA_IOAudioDevice`, and so on. The kernel does not allow two classes with the same name. With its own names, IOAudioHDA never blocks macOS's IOAudioFamily, so AppleUSBAudio and every other audio driver load normally.
3. **It waits for macOS's IOAudioFamily.** At boot, IOAudioHDA sets up the controller and the codec, then waits until macOS's own IOAudioFamily is in memory.
4. **It joins macOS's class tree.** Core Audio only works with objects of macOS's classes (`IOAudioEngine`, `IOAudioStream`, `IOAudioControl`, and the user clients). IOAudioHDA makes each of macOS's classes the parent of its own class with the same role. Its objects are then recognised as standard IOAudioFamily objects by the kernel, by Core Audio and by Core Audio's sandbox. The code that runs is still IOAudioHDA's own, and nothing in macOS's IOAudioFamily is called or modified. Every check is done before anything changes: if a class does not look as expected, IOAudioHDA leaves everything as it is and reports `graft-failed`.

After that, IOAudioHDA creates its audio devices and Core Audio uses them like any built-in audio.

## Why there is no codec list

AppleALC ships a large database of codecs, and IOAudioHDA ships none. The difference comes from what each one does.

**AppleALC does not drive the hardware.** It is a Lilu plugin that patches Apple's AppleHDA.kext. AppleHDA was written for the few codecs Apple put in real Macs, and it only knows how to use a codec when it is given a ready-made description of it. So AppleALC has to carry, for every codec and for every machine:

- patches so that AppleHDA accepts a codec Apple never used;
- a **layout**, chosen with `alcid=` or `layout-id`, that tells AppleHDA which pin is the speaker, the headphone jack or the microphone, and which route the sound takes inside the codec;
- a **platform** description with amplifier settings and pin configurations.

These descriptions are written by hand by contributors, one machine at a time. A codec or a laptop that nobody described has no sound.

**IOAudioHDA reads the description from the codec itself.** The HD Audio specification requires every codec to describe itself:

- its **widget graph**: every converter (DAC and ADC), mixer, selector and pin, and how they are connected;
- each pin's **configuration default**, written by the motherboard or laptop maker in the firmware, which says what the pin is (speaker, headphone, line out, microphone), where it is (internal, front, rear) and its colour;
- the **capabilities** of each amplifier (number of steps and dB per step) and of each pin (output, input, plug detection).

At boot, IOAudioHDA reads all of this and finds the paths by itself: from each output pin back to a DAC, and from each microphone pin to an ADC. This is the same approach as the Linux kernel's generic HD-audio parser and as VoodooHDA. That is why there is no `alcid=`, no `layout-id` and no codec list, and why a codec IOAudioHDA has never seen can still work.

The trade-off: a hand-made AppleALC layout can include fixes for one specific machine. Some codecs need extra vendor commands, for example to power an external amplifier or the headset microphone on some Realtek laptops. When a codec like that shows up, IOAudioHDA can add a small fix for that codec, instead of a full layout for every machine.

## Features

- **Playback** through the controller's DMA output streams, 48 kHz, 16-bit, stereo
- **One device per output**: Line Out, Internal Speakers and Headphones each appear in the Sound settings with their own name, type and volume
- **Every output jack**: desktop boards with several rear outputs get one device per jack, named by the jack colour the firmware declares (**Line Out (Green)**, **Line Out (Black)**, **Line Out (Orange)**), plus **Digital Out** for the S/PDIF optical output. Each jack has its own converter, so they never change what the others play
- **HDMI and DisplayPort on Intel graphics** (Haswell and later): the display's port is read from the Intel framebuffer, so the sound goes to the connector the display is on, even when the firmware does not declare it
- **Names in your language**: with the `iahda-lang` boot argument, the outputs and inputs are named in one of 27 languages
- **Headphones appear when plugged in**: the Headphones device is added when headphones are plugged in and removed when they are unplugged. The internal speakers turn off while headphones are in, and macOS shows the headphone icon
- **Hardware volume and mute** on the codec amplifiers, with the real dB range read from the codec
- **Software volume** on outputs without an amplifier (HDMI, DisplayPort, S/PDIF): volume, balance and mute in 63 steps of 1 dB, applied to the samples. At full volume the signal is left untouched
- **Built-in microphone** with an input level control, shown as **Internal Microphone**
- **Digital microphones**: the built-in digital microphone of laptops gets its boost amplifier raised (up to +30 dB), so it records at a normal level
- **Microphone jack detection**: switches between the built-in and the external microphone, through a selector or through the converter itself (Conexant codecs)
- **USB audio alongside**: USB microphones, webcams and sound cards keep working
- **Sleep and wake**: audio comes back by itself after sleep
- **Automatic path discovery**: output and input paths come from the codec graph, without layout IDs
- **Diagnostics in the IORegistry**: controller, codecs, widget graph, paths and amplifier ranges

## Tested hardware

| Machine | Controller | Codec | macOS | Bootloader | Result |
| :--- | :--- | :--- | :--- | :--- | :--- |
| HP ProBook 650 G1 | Intel Lynx Point `8086:8c20` | IDT 92HD91BXX `0x111d76e0` | Tahoe 26 | OpenCore | Playback, volume, mute, microphone, headphone switching, sleep and wake. DisplayPort audio from the HD 4600 (`8086:0c0c`, Intel `0x80862807`) with volume |
| HP ProDesk 600 G1 | Intel Lynx Point `8086:8c20` | Realtek ALC221 `0x10ec0221` | Tahoe 26 | OpenCore | Playback, volume, USB audio in and out alongside |
| HP EliteBook 840 G4 | Intel Sunrise Point-LP `8086:9d71` | Conexant CX8200 `0x14f12008` | Tahoe 26.7.3 | OpenCore | Playback, volume, built-in digital microphone, DisplayPort audio from the HD 620 (`8086:5916`, Intel `0x8086280b`) with volume, USB audio in and out alongside |
| Dell OptiPlex 790 | Intel 6 Series `8086:1c20` | Realtek ALC269 `0x10ec0269` | Ventura 13 | Clover | Line Out, Internal Speakers, Headphones on plug, microphone, USB webcam and USB sound card alongside |
| Desktop, Radeon RX 580 (tester MacNB) | Intel Comet Lake | Realtek ALC1168 | Sequoia 15.8 | OpenCore | Playback, volume, mute on each jack, AMD HDMI and DisplayPort audio, also handed to Apple's own driver with `-iahdaradoff` |
| Gigabyte Z690 desktop (tester Fabio) | Intel Z690 | Realtek ALC1220-VB | Tahoe 26.7.4 | — | 24-bit analog playback, AMD HDMI audio, jack detection, sleep and wake |
| Desktop, AMD `1002:ab38` HDMI (tester Makasrock) | — | Realtek ALC897 | Tahoe 26 | Clover | Playback, AMD HDMI audio |
| Intel NUC5, i3-5010U (tester LockDown) | Intel Wildcat Point-LP `8086:9ca0` | Realtek ALC283 `0x10ec0283` | Ventura 13.7.8 | — | Playback, headphone jack, microphone, Intel HDMI audio |
| Generic All-in-One 3, Ivy Bridge, i3-3110M (tester LockDown) | Intel 7 Series `8086:1e20` | Realtek ALC662 `0x10ec0662` | Monterey 12.7.6 | — | Playback, Intel HDMI audio (`8086:2806`), Line Out, microphone |
| Gigabyte B760M D2H, Radeon RX 6600 XT (tester wppley) | Intel B760 | Realtek ALC897 | Tahoe 26 | OpenCore | Working |
| HP EliteDesk G4 SFF, i7-8700, Radeon PRO WX2100 | — | — | — | OpenCore | Working |

Reports for other controllers and codecs are welcome.

## Requirements

- An Intel or AMD x86_64 Hackintosh with an HD Audio controller
- macOS 10.15 Catalina to macOS 27
- OpenCore or Clover

## Installation

### OpenCore

1. Copy `IOAudioHDA.kext` to `EFI/OC/Kexts`.
2. Add it in `Kernel → Add`. It has no dependency: Lilu is not needed.
3. `alcid=` and `layout-id` are not needed, and SIP can stay fully enabled.
4. Reboot. **Line Out** and **Internal Speakers** appear in the Sound settings, and **Headphones** appears when you plug them in.

### Clover

1. Copy `IOAudioHDA.kext` to `EFI/CLOVER/kexts/Other`.
2. Reboot.

### Do not use with

AppleALC, VoodooHDA, SimpleHDA, HDAUniversal or an AppleHDA root patch. IOAudioHDA drives the audio controller on its own.

The HDA engine uses a 32768-frame DMA ring buffer. This resolved recurring playback artifacts on one ALC897 system; other hardware should be tested.

### Boot argument

| Argument | Effect |
| :--- | :--- |
| `-iahdaoff` | Disables IOAudioHDA |
| `-iahdaradoff` | Leaves recognized native Radeon HDMI/DisplayPort audio controllers to macOS. Off by default; without this argument IOAudioHDA probes Radeon audio controllers as it does other HDA controllers. |
| `iahda-lang=xx` | Names the outputs and inputs in this language instead of English, for example `iahda-lang=fr` |

The kernel cannot know the language of your macOS session, so the language is chosen with this boot argument. Codes: `ar` `cs` `da` `de` `el` `en` `es` `fi` `fr` `he` `hu` `it` `ja` `ko` `nb` `nl` `pl` `pt-BR` `pt-PT` `ro` `ru` `sk` `sv` `tr` `uk` `zh-Hans` `zh-Hant`. Without the argument, or with an unknown code, the names stay in English.

## Diagnostics

### Report_Infos

`Report_Infos` comes with the release, and `build.tool` builds it next to the kext. Run it in Terminal:

```sh
./Report_Infos
```

It prints a full report and saves it to the Desktop as `IOAudioHDA-Report.txt`, ready to post: macOS version, bootloader and boot arguments, the audio kexts loaded (with a warning if another HD Audio driver is loaded), every controller and codec, the paths in use, the audio devices with their levels, every jack decoded from the firmware pin configuration (front or rear, colour, type), the full codec graph, and the audio devices macOS shows. It only reads information and changes nothing.

A downloaded binary is blocked by Gatekeeper the first time: run `xattr -c Report_Infos` once, or right-click it and choose Open.

### IORegistry keys

```sh
ioreg -l | grep -i "IOAudioHDA"
```

| Key | Content |
| :--- | :--- |
| `IOAudioHDAState` | `engine-active-in-out` or `engine-active` when audio works, `waiting-for-ioaudiofamily` while it waits for macOS, `graft-failed` if macOS's IOAudioFamily did not look as expected, `detected-no-output` on a controller with no output it can drive, or the step that failed |
| `IOAudioHDAFamily` | `macOS IOAudioFamily (grafted)` once IOAudioHDA has joined macOS's IOAudioFamily |
| `IOAudioHDAController` | PCI IDs, capabilities and number of streams |
| `IOAudioHDAMuteMode` | Output mute path: `hardware`, `sample-fallback`, or `sample-volume` |
| `IOAudioHDAMuted` | Current mute state on the audio engine (0 unmuted, 1 muted) |
| `IOAudioHDACodecs` | Every codec with its function groups and widget graph |
| `IOAudioHDASpeakerPath`, `IOAudioHDAHeadphonePath`, `IOAudioHDALineOutPath` | Output paths in use |
| `IOAudioHDAExtraOutputs` | The other output jacks (more line outs, S/PDIF), each with its name and path |
| `IOAudioHDALanguage` | Language of the names (`iahda-lang`) |
| `IOAudioHDAMicPath`, `IOAudioHDAMicJackPath` | Input paths in use |
| `IOAudioHDAMicBoost` | Boost applied to a built-in digital microphone |
| `IOAudioHDAOutputVolume`, `IOAudioHDAInputVolume` | Amplifier used for the level and its range |
| `IOAudioHDAActiveOutput` | Output pins that are on |
| `IOAudioHDAHeadphoneDevice` | Whether the Headphones device exists right now |
| `IOAudioHDAJackDetection` | Jacks being watched |
| `IOAudioHDAUnusedPinsOff` | Jacks that no path uses, turned off so that an empty jack cannot add noise |
| `IOAudioHDAHDMI` | HDMI / DisplayPort pins and what the codec reports for each |
| `IOAudioHDAHDMIMirrors` | The other HDMI / DisplayPort pins that play the same output |
| `IOAudioHDAIntelHDMI` | Vendor widget of the Intel display codec, before and after its pins are shown |
| `IOAudioHDADisplayAudio` | Displays with audio found in the framebuffers: port, pipe, pin, converter and presence |
| `IOAudioHDAGraphicsWait` | Intel controllers: how long the reset waited for the Intel framebuffer |
| `IOAudioHDADisplayPowerWait` | Skylake to Comet Lake graphics: how long the reset waited for the display to publish its audio and for the graphics power well that the HDMI / DisplayPort codec needs |

Kernel messages start with `IOAudioHDA:`:

```sh
log show --last boot | grep IOAudioHDA
```

## Building

Requirements: Xcode (or the Command Line Tools) and git.

Double-click `build.tool`. It uses the kernel headers and libkmod of the installed SDK, so nothing is downloaded. The kext is written to `Build/IOAudioHDA.kext` and the report tool to `Build/Report_Infos`, and the build stops with a clear message if the binary is not a valid kext.

### Why there is no Xcode project

IOAudioHDA is built by `build.tool`, a short script that calls Apple's own compiler (`clang`, found with `xcrun`) step by step. This is a choice, not a shortcut:

- **Xcode is not required.** The Command Line Tools are enough, and any Xcode version works. There is no `.xcodeproj` that breaks or needs upgrading when Xcode changes.
- **It builds for macOS 10.15 to 27 from any Mac.** The kernel headers and libkmod come from the SDK of the installed Xcode or Command Line Tools, and nothing is downloaded. The kext works on macOS 10.15 to 27 whatever Xcode you have.
- **The kernel needs exact settings.** The kext is built with `-mkernel`, linked as a kext bundle with libkmod, and compiled with `-mllvm -disable-atexit-based-global-dtor-lowering` so that the compiler does not call `__cxa_atexit`, a function the kernel does not provide. The built-in IOAudioFamily is also compiled with `IOAudioFamilyCompat.h` included first, which gives its classes their own names. These settings are written once in the script instead of being spread across Xcode build settings.
- **The result is checked.** After linking, the script checks that `Info.plist` is valid, that the binary is a real kext bundle (`MH_KEXT_BUNDLE`), and that it does not need `__cxa_atexit`. The build stops with a clear message if any check fails.
- **The same script builds the releases.** GitHub Actions runs the same `build.tool`, so a release is built exactly like your local build.

### Project layout

```
IOAudioHDA/
├── build.tool              Double-click build script
├── IOAudioHDA/             Driver sources (GPL-3.0)
│   ├── IOAudioHDAController   PCI controller, codec graph, paths, jacks, IOAudioFamily graft
│   ├── IOAudioHDAHDMI.cpp     HDMI and DisplayPort outputs
│   ├── IOAudioHDAEngine       DMA streams, volume, data sources
│   ├── HDARegisters.hpp       HDA registers, verbs and parameters
│   ├── HDAOutputPlan.hpp      Which output jacks get a device, with which converter
│   ├── HDAStrings.hpp         Output and input names in 27 languages
│   └── IOAudioFamilyCompat.h  Gives the built-in IOAudioFamily classes their own names,
│                              and lets IOAudioFamily build for macOS 10.15 to 27
├── Report_Infos/           Report tool: Report_Infos.sh, built into a binary by build.tool
├── IOAudioFamily/          Apple IOAudioFamily 740.1, unmodified (APSL 2.0)
└── Resources/              Icons
```

## Credits and sources

- **chris1111**: author of IOAudioHDA
- **Apple**: [IOAudioFamily 740.1](https://github.com/apple-oss-distributions/IOAudioFamily), built in unmodified, Apple Public Source License 2.0
- **Apple**: [XNU](https://github.com/apple-oss-distributions/xnu) kernel export lists, used to check that every kernel symbol exists from macOS 10.15 to 27
- **Intel**: High Definition Audio Specification, revision 1.0a, for controller registers, streams, verbs and parameters
- **Linux kernel HD-audio driver**: reference for the Intel controller settings (traffic class and snoop)
- **chris1111 and the CloverHackyColor team**: [VoodooHDA](https://github.com/CloverHackyColor/VoodooHDA), whose bootloader build first showed that IOAudioFamily can be embedded in an injected kext
- **Bootloader inject**: [Clover](https://github.com/CloverHackyColor/CloverBootloader) / [OpenCore](https://github.com/acidanthera/OpenCorePkg)
- **Claude** ([Anthropic](https://www.anthropic.com)): developed with the help of AI Claude

## License

IOAudioHDA's own sources (`IOAudioHDA/`, `build.tool`, `Resources/`) are released under the **GNU General Public License v3.0**.

The `IOAudioFamily/` folder contains Apple's source code under the **Apple Public Source License 2.0**, with its original headers and `APPLE_LICENSE` file.

As an additional permission under section 7 of the GPL v3, the copyright holder of IOAudioHDA allows IOAudioHDA to be compiled and linked with Apple's IOAudioFamily under the APSL 2.0, and allows the resulting kext to be distributed. The IOAudioFamily part stays under the APSL 2.0.
