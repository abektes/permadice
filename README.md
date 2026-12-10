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

## Download and install (macOS)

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

Requirements: macOS 10.15 or later, Apple Silicon or Intel, and a VST3 or Audio Unit (AU)
host such as Logic Pro, Ableton Live, Cubase, Studio One, Reaper or Bitwig.

Latency is **0 samples** when Pitch, Formant and Distortion are at 0%. Enabling Pitch or
Formant adds ~5.3 ms each (256 samples at 44.1/48 kHz, scaled cleanly at 96/192 kHz), and
enabling anti-aliased Distortion adds 4 samples (~0.08 ms at 48 kHz; 3 samples at 192 kHz),
all reported to the host for automatic delay compensation.

## Build from source

You need CMake 3.22+ and a C++17 compiler (Xcode on macOS). JUCE 8.0.8 is downloaded
automatically at configure time.

```bash
cmake -S targets/vst3 -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_OSX_ARCHITECTURES="arm64;x86_64"
cmake --build build --config Release
```

The built plugin is copied to your user VST3 folder. To also build and run the editor
and processor tests:

```bash
cmake -S targets/vst3 -B build -DCMAKE_BUILD_TYPE=Release -DPERMADICE_BUILD_UI_TESTS=ON
cmake --build build --target PermadiceEditorTests
./build/PermadiceEditorTests
```

## Project layout

- `dsp-spec.md`: human-locked DSP topology, headroom, latency, and verification tolerances.
- `randomize-core/`: the portable DSP engine (plain C++17, no dependencies).
- `tests/`: standalone Zone-1 headless runner (`dsp_runner.cpp`) and Anti-Goodhart verification suite (`verify_dsp.py`).
- `targets/vst3/`: the JUCE 8 VST3 & Audio Unit (AU) plugin, its editor and tests.

## Support

Permadice is free. If it earns a place in your sessions, you can
[buy me a coffee](https://buymeacoffee.com/abektes). Bug reports and ideas are welcome
in [Issues](../../issues).

## License

Permadice is licensed under the [GNU Affero General Public License v3.0 or later](LICENSE).
It is built with [JUCE](https://juce.com), used under the AGPLv3, and the Steinberg
VST3 SDK, used under the GPLv3.

VST is a registered trademark of Steinberg Media Technologies GmbH.
