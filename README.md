# MonMaster

MonMaster is an original stereo mastering plug-in built with JUCE 8.

## Formats
- macOS: VST3 and Audio Unit (AU)
- Windows/Linux: VST3 (build locally with CMake)

## Build
Requires CMake 3.22+, a C++17 compiler and an internet connection on the first configure (JUCE is fetched by CMake).

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release --parallel
```

On macOS, the plug-ins are created in `build/MonMaster_artefacts/Release/`.
Copy `MonMaster.vst3` to `~/Library/Audio/Plug-Ins/VST3/` and/or `MonMaster.component` to `~/Library/Audio/Plug-Ins/Components/`.

## Current processing
Stereo EQ shelves, glue compression, harmonic colour, M/S width, soft clipping and peak limiting. Auto Master listens to eight seconds of playback and proposes starting settings for the selected style.

**Metering note:** the current loudness display is an RMS-based estimate labelled as a convenience, not a standards-compliant integrated LUFS meter. Always level-match and audition the result. The automatic settings are suggestions, not a substitute for listening.

## Development
The interface is an original MonMaster design using a dark violet studio aesthetic. It is inspired by the broad workflow in the supplied reference screenshots, not a copy of another product's logo or artwork.
