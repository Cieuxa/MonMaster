# MonMaster

MonMaster is an original mono/stereo mastering plug-in built with JUCE 8.

## Logic Pro on Apple Silicon (recommended)

Build the Audio Unit (AU) natively for Apple Silicon. On an M-series Mac, CMake uses the host architecture by default; do not force `x86_64` or run Terminal under Rosetta.

Requirements:
- macOS on Apple Silicon (M1/M2/M3/M4)
- Xcode Command Line Tools: `xcode-select --install`
- CMake 3.22+: `brew install cmake`

Build from Terminal:

```bash
git clone -b feat/monmaster-v0.4-control-room https://github.com/Cieuxa/MonMaster.git
cd MonMaster
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release --parallel
```

Install the AU component for Logic Pro:

```bash
mkdir -p "$HOME/Library/Audio/Plug-Ins/Components"
ditto "build/MonMaster_artefacts/Release/AU/MonMaster.component" "$HOME/Library/Audio/Plug-Ins/Components/MonMaster.component"
```

Then quit and reopen Logic Pro. In Logic Pro, open Plug-in Manager and search for **MonMaster**. If it does not appear, select it and choose **Reset & Rescan Selection**. You can validate the AU from Terminal with:

```bash
auval -v aufx Mm01 Mnms
```

If Gatekeeper or quarantine prevents loading a locally built component, inspect the macOS security message first. Only remove quarantine from this locally built component if you trust the source and built it yourself:

```bash
xattr -dr com.apple.quarantine "$HOME/Library/Audio/Plug-Ins/Components/MonMaster.component"
```

## VST3 (optional)

The same build also creates VST3. To install it for other compatible hosts:

```bash
mkdir -p "$HOME/Library/Audio/Plug-Ins/VST3"
ditto "build/MonMaster_artefacts/Release/VST3/MonMaster.vst3" "$HOME/Library/Audio/Plug-Ins/VST3/MonMaster.vst3"
```

## Build architecture

- Local Apple Silicon build: native host architecture (normally arm64).
- GitHub Actions macOS build: explicitly targets arm64.
- For an Intel Mac, configure separately with `-DCMAKE_OSX_ARCHITECTURES=x86_64`.

## Current processing and limitations

The current prototype includes mono/stereo bus-layout support, EQ shelves, glue compression, harmonic colour, M/S width, soft clipping, peak limiting and an eight-second analysis workflow. The editor's A/B control now captures and recalls two parameter snapshots for the nine main controls plus the processing mode. Automatic settings are starting suggestions, not a substitute for listening.

The v0.4 editor also uses a more compact, square-knob layout. This is an incremental visual cleanup, not yet a complete redesign. Mono support and A/B recall need to be verified in Logic Pro after building this branch.

**Metering note:** the current loudness display is an RMS-based estimate, not standards-compliant integrated LUFS. Do not rely on it for delivery compliance. Always level-match and audition the result.

The interface is an original MonMaster design using a restrained dark-violet studio aesthetic, inspired by the broad workflow in the supplied reference screenshots rather than copying another product's logo or artwork.

## Multi-track control roadmap

A single plug-in instance inserted on Logic Pro's Stereo Out can process the master output, but a normal AU/VST plug-in cannot directly insert or instantiate arbitrary third-party plug-ins on other Logic tracks. Logic Pro owns the channel strips and plug-in insert chains.

The practical architecture is:
- MonMaster on Stereo Out for the final master-bus chain.
- Optional MonMaster instances on individual tracks or buses for local processing.
- A future companion/control protocol to let a central instance send parameter values to those MonMaster instances.
- Third-party effects remain inserted and managed by Logic Pro; MonMaster can only control them if Logic or the third-party plug-in exposes a supported automation/parameter interface.

This branch does not yet implement inter-instance communication or third-party plug-in hosting. Those require a separate design and validation phase.
