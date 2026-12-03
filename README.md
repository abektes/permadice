# Permadice

**Randomized effects you can keep.** Permadice is a free, open-source VST3 effect that
gives every hit a fresh variation of pitch, formant, timing, distortion, pan, ambience
and volume, inside ranges you set. When a variation works, hold it, freeze it, or
compare it against another on A/B.

![Permadice editor](docs/screenshot.png)

[![Buy Me a Coffee](https://img.shields.io/badge/Buy%20me%20a%20coffee-support-FFDD00?logo=buymeacoffee&logoColor=black)](https://buymeacoffee.com/abektes)

## Features

- **Seven effect amounts.** Formant, pitch, time, distortion, pan, ambience and volume.
  Each knob sets the range; every new draw picks values inside it.
- **Six trigger modes.** Transients, tempo sync, MIDI notes, drift LFO, phrase gate and
  probability sync. Sync follows your host's beat grid, including count-ins.
- **Keep what works.** Hold any module to exclude it from new draws, freeze the whole
  draw, or roll a new one on demand.
- **A/B compare.** Two setups, each with its own draw, saved with your project.
- **Repeatable renders.** The same project played from the same position renders the
  same result, so a bounce matches what you heard.
- **32 factory presets.** Focused single-module starters, drum humanizers, quantized
  melodic pitch, drift, phrase gates, MIDI performance, rhythmic prob sync and sound design.
- **Live signal display.** Input, output and detector traces with every trigger marked,
  plus stereo pan and level meters.

Pitch can snap to semitones, fifths and octaves, pentatonic or minor scales. Dry/wet and
smoothing are on the main panel, and bypass is wired to your host's bypass button.

## Download and install

### macOS

1. Download `Permadice-<version>-macOS.zip` from the
   [latest release](../../releases/latest).
2. Unzip it and move `Permadice.vst3` to `~/Library/Audio/Plug-Ins/VST3/`.
3. Rescan plugins in your DAW.

The release build is not yet signed by Apple, so macOS may block it the first time
("cannot be opened" or "developer cannot be verified"). To allow it, either open
**System Settings → Privacy & Security** and click **Open Anyway** after your DAW tries
to load it, or run this once in Terminal and rescan:

```bash
xattr -dr com.apple.quarantine ~/Library/Audio/Plug-Ins/VST3/Permadice.vst3
```

Requirements: macOS 10.15 or later, Apple Silicon or Intel, and a VST3 host such as
Ableton Live, Cubase, Studio One, Reaper or Bitwig. Logic Pro needs Audio Units, which
Permadice does not provide yet.

### Linux (x86_64, test build)

1. Download `Permadice-<version>-Linux-x86_64.tar.gz` from
   [Releases](../../releases).
2. Extract `Permadice.vst3` to `~/.vst3/`:

```bash
mkdir -p ~/.vst3
tar -xzf Permadice-<version>-Linux-x86_64.tar.gz -C ~/.vst3/
```

3. Rescan plugins in your DAW.

Requirements: x86_64 Linux (glibc 2.35+, e.g. Ubuntu 22.04+, Debian 12+, Fedora, Arch)
and a VST3 host such as Reaper, Bitwig, Ardour or Carla.

The plugin reports a constant latency of 1280 samples (about 27 ms at 48 kHz), which
hosts compensate automatically.

## Build from source

You need CMake 3.22+ and a C++17 compiler. JUCE 8.0.8 is downloaded automatically at
configure time.

### macOS

Requires Xcode command line tools:

```bash
cmake -S targets/vst3 -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_OSX_ARCHITECTURES="arm64;x86_64"
cmake --build build --config Release
```

### Linux

Install the JUCE build dependencies first (Debian/Ubuntu example):

```bash
sudo apt-get install build-essential cmake pkg-config \
  libasound2-dev libfreetype-dev libfontconfig1-dev \
  libx11-dev libxcomposite-dev libxcursor-dev libxext-dev \
  libxfixes-dev libxinerama-dev libxrandr-dev libxrender-dev
```

Then configure and build:

```bash
cmake -S targets/vst3 -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --target Permadice_VST3
```

The built plugin is copied to your user VST3 folder (`~/Library/Audio/Plug-Ins/VST3/`
on macOS, `~/.vst3/` on Linux). To also build and run the editor and processor tests:

```bash
cmake -S targets/vst3 -B build -DCMAKE_BUILD_TYPE=Release -DPERMADICE_BUILD_UI_TESTS=ON
cmake --build build --target PermadiceEditorTests
./build/PermadiceEditorTests
```

On headless Linux systems, run the tests under `xvfb-run -a ./build/PermadiceEditorTests`.

## Project layout

- `randomize-core/`: the portable DSP engine (plain C++17, no dependencies).
- `targets/vst3/`: the JUCE 8 VST3 plugin, its editor and tests.

## Support

Permadice is free. If it earns a place in your sessions, you can
[buy me a coffee](https://buymeacoffee.com/abektes). Bug reports and ideas are welcome
in [Issues](../../issues).

## License

Permadice is licensed under the [GNU Affero General Public License v3.0 or later](LICENSE).
It is built with [JUCE](https://juce.com), used under the AGPLv3, and the Steinberg
VST3 SDK, used under the GPLv3.

VST is a registered trademark of Steinberg Media Technologies GmbH.
