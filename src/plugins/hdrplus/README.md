# HDR+ Plugin

`hdrplusplugin` is an optional Glacier Camera plugin that provides an HDR+ burst processing mode. It implements both RGB burst processing (`HdrProcessor`) and RAW burst processing (`HdrRawProcessor`).

## Overview

The plugin is designed for libcamera-based capture. When HDR+ mode is selected, Glacier Camera locks AE and captures an explicit three-frame exposure bracket (dark, normal, bright), then processes it asynchronously.

- **Plugin interface**: `HdrProcessor` and `HdrRawProcessor` (`src/hdrprocessor.h`)
- **HDR mode id**: `200`
- **UI label**: `HDR+ Burst (plugin)`
- **Default behavior**: HDR+ is selected by default when the plugin is available and no saved `hdrMode` exists

## Build and Install

The plugin is built as part of Glacier Camera.

```bash
cmake -S . -B build -DBUILD_HDRPLUS_PLUGIN=ON
cmake --build build -j4
sudo cmake --install build
```

CMake options:

| Option | Default | Description |
|---|---:|---|
| `BUILD_HDRPLUS_PLUGIN` | `ON` | Build and install the HDR+ plugin |

Install location:

```text
${CMAKE_INSTALL_LIBDIR}/glacier-camera/plugins/libhdrplusplugin.so
```

For local testing without installing, point Glacier Camera to the build plugin:

```bash
GLACIER_CAMERA_PLUGIN_DIR=$PWD/build/src/plugins/hdrplus ./build/src/glacier-camera
```

## Runtime Integration

Glacier Camera loads HDR plugins from:

1. Directories in `GLACIER_CAMERA_PLUGIN_DIR` (colon-separated)
2. `build/src/plugins/hdrplus` relative to the current directory
3. `AppDir/plugins/hdrplus` and `AppDir/plugins`
4. `AppDir/lib/glacier-camera/plugins` next to the executable
5. `AppDir/../lib/glacier-camera/plugins`

The capture path uses:

- `HdrProcessor::processBracket()` for the dark/normal/bright RGB bracket
- `HdrRawProcessor::processRaw()` as fallback when RAW frames are available
- `HdrProcessor::process()` as last-resort fallback for generic RGB bursts

## Capture Strategy

HDR+ capture is an adaptive three-frame bracket:

- AE is locked and the base exposure is estimated from viewfinder brightness, clipped highlights and the camera's advertised ExposureTime range. Fixed factors are only an initial hint.
- Each probe is applied four completions before it is sampled, which covers the control delay of real UVC cameras. Frames in between are discarded as settling frames.
- **Dark frame**: start at the base exposure and halve until near-white pixels drop below 0.3%. The search stops at `base / 8` (or the sensor minimum) so one bright lamp cannot turn the whole frame black.
- **Normal frame**: the AE-estimated base exposure, used as the alignment reference.
- **Bright frame**: double from `2x` until near-black pixels drop below 0.3%, capped at `4x` or the sensor maximum.
- The collected levels are normalized by the normal level before fusion, so the plugin receives the real exposure ratios of this scene instead of hardcoded ones.
- Gain is used when ExposureTime is not supported.

The final image is produced by exposure-ratio-aware fusion, not by averaging identical frames.

## RAW Processing Pipeline

The RAW pipeline (`RawPipeline`) is used when libcamera provides RAW buffers and metadata.

Main stages:

1. **RAW frame collection**
   - RAW buffer, stride, pixel format, bits per pixel
   - Analogue/digital gain, exposure time
   - Colour gains, colour correction matrix
   - Sensor black levels, CFA pattern

2. **Calibration/metadata application**
   - Optional calibration JSON overrides
   - Per-channel black/white levels
   - AWB gains and CCM
   - Noise model parameters

3. **Frame selection and alignment**
   - Sharpness-based reference selection
   - Blurry frame rejection
   - Global subpixel alignment
   - Tile-based alignment
   - Motion confidence estimation

4. **Merge/denoise**
   - Paper-inspired 2D DFT tile merge
   - 16x16 or 32x32 tiles depending on scene
   - 50% overlap, raised cosine window
   - Pairwise temporal Wiener shrinkage `Az`
   - Spatial 2D Wiener denoising
   - Frequency noise shaping
   - Bayer same-phase processing
   - Clipped-highlight-aware reference handling

5. **RAW super-resolution**
   - Optional 2x multi-frame RAW super-resolution
   - Subpixel alignment and robust accumulation
   - Same-Bayer-phase HR reconstruction

6. **Demosaic and finishing**
   - Hot-pixel suppression
   - Per-channel lens shading correction
   - Malvar-He-Cutler demosaic
   - WB and CCM
   - sRGB gamma
   - Luma-guided chroma denoise
   - Simple lateral CA correction from calibration

## RGB Processing Pipeline

The RGB bracket path (`HdrPlusProcessor::processBracket`) is preferred for HDR+ captures. It aligns frames to the normal exposure, linearizes sRGB values, divides by each frame's exposure factor to recover relative radiance, and fuses pixels using well-exposedness plus clipping protection. The generic burst path (`process`) remains as a fallback.

## Exposure Fusion Tone Mapping

Bracket fusion recovers relative radiance and applies a global key plus Reinhard-style shoulder. Clipped pixels from the long frame are strongly rejected so they cannot leak into the lamp area. Only the extreme ends of the tone range are lightly neutralized — midtone chroma is preserved so the result does not look gray. The legacy burst fallback uses a synthetic exposure pair:

- Short and long synthetic exposures are generated in linear space.
- Long exposure gain is adapted from scene brightness/highlights.
- Grayscale Laplacian pyramid blending combines exposures.
- An explicit luminance shoulder compresses backlit highlights after blending.
- Chroma ratios are preserved during recolorization, including the final shadow lift.
- Soft highlight rolloff/desaturation reduces clipped highlights.

## Calibration

Calibration is optional. It can improve noise reduction, white balance, color correction, lens shading, and CA correction.

Search order:

1. `GLACIER_CAMERA_CALIBRATION`
2. `$XDG_CONFIG_HOME/glacier-camera/calibration.json`
3. `/etc/glacier-camera/calibration.json`

Example:

```json
{
  "blackLevel": 64,
  "blackLevels": [64, 64, 64, 64],
  "whiteLevel": 1023,
  "whiteLevels": [1023, 1023, 1023, 1023],
  "colourGainsR": 2.0,
  "colourGainsB": 1.6,
  "colourCorrectionMatrix": [
    1.2, -0.1, -0.1,
    -0.05, 1.1, -0.05,
    -0.02, -0.2, 1.22
  ],
  "noiseA": 0.1,
  "noiseB": 4.0,
  "noiseACh": [0.1, 0.1, 0.1, 0.1],
  "noiseBCh": [4.0, 4.0, 4.0, 4.0],
  "lscRadialK": [0.15, 0.12, 0.12, 0.14],
  "caRed": -0.0005,
  "caBlue": 0.0008
}
```

Calibration fields:

| Field | Type | Description |
|---|---|---|
| `blackLevel` | int | Global black level override |
| `blackLevels` | int[4] | Per-Bayer-phase black levels |
| `whiteLevel` | int | Global white level override |
| `whiteLevels` | int[4] | Per-Bayer-phase white levels |
| `colourGainsR` | float | Red AWB gain override |
| `colourGainsB` | float | Blue AWB gain override |
| `colourCorrectionMatrix` | float[9] | 3x3 CCM row-major |
| `noiseA`, `noiseB` | float | Noise model `var = A*signal + B` fallback |
| `noiseACh`, `noiseBCh` | float[4] | Per-Bayer-phase noise model |
| `lscRadialK` | float[4] | Per-Bayer-phase radial LSC coefficients |
| `caRed`, `caBlue` | float | Simple radial lateral CA correction factors |

## Debugging

Useful runtime diagnostics:

```bash
GLACIER_CAMERA_PLUGIN_DIR=$PWD/build/src/plugins/hdrplus ./build/src/glacier-camera
```

Look for logs:

- `LibcameraCapture: loaded HDR processor plugin ...`
- `LibcameraCapture: starting HDR+ bracket capture ...`
- `HDR+ control: base ... factor ... applied ... index ...`
- `HdrPlusProcessor: fusing exposure bracket ...`
- `HDR+ debug dir: ...`

If HDR+ is not selectable on device, verify the installed plugin path and QML/binary version match. QML is embedded into the application binary, so QML changes require rebuilding/reinstalling `glacier-camera`.

## Limitations

This is a practical HDR+ implementation, not a bit-exact Google HDR+ clone.

Current limitations:

- No sensor-specific calibrated profiles by default.
- Auto-exposure is heuristic; no AE-by-example database.
- DFT merge is paper-inspired but simplified.
- Bracket fusion runs on demosaiced RGB output, not full linear HDR before demosaic.
- The generic burst fallback (not the normal bracket path) still uses a synthetic single-image exposure pair.
- CA correction is simple radial calibration-based correction.
- Dehaze is luminance-based; hue tuning is disabled because it caused blue/purple color casts. The bracket path omits sharpening and dithering to avoid halos and visible patterns around clipped highlights.
- Performance is not fully SIMD/NEON optimized.
- Quality depends on libcamera RAW metadata quality and device behavior.
