# onn 4K Pro Syncler DV FEL

**Dolby Vision profile 7 FEL in Syncler's built-in player on the onn 4K Pro (2nd gen).** This is a Magisk
module with a Zygisk library. It loads only into `com.syncler` and makes Syncler's built-in ExoPlayer feed
the Dolby Vision enhancement layer to the box, the same way Kodi FEL does, so UHD Blu-ray FEL remuxes
play with the base layer and enhancement layer composed.

No LSPosed is needed, and nothing in Syncler's APK is changed. Turn the module off or remove it and Syncler is stock again.

> Personal project, no support. Tested on one box with Syncler 2.1.9.11 (and a short test on 2.1.8.1).

## What you need

| | |
|---|---|
| **Box** | onn 4K Pro, 2nd generation (`jarvis2`), rooted with Magisk, **Zygisk on** |
| **Kernel module** | `onn_dvfel` from [ONN4k-Dolby-Vision-FEL](https://github.com/kushmint/ONN4k-Dolby-Vision-FEL) (**2026.12.01.2 or later**) |
| **App** | Syncler (armeabi-v7a build), using its built-in ExoPlayer |

## Install

1. **Root and Zygisk.** The box must be rooted with Magisk. In the Magisk app open Settings, turn on
   **Zygisk**, and reboot. The Magisk home screen should then show *Zygisk: Yes*.
2. **Kernel module.** Install `onn_dvfel` from
   [ONN4k-Dolby-Vision-FEL](https://github.com/kushmint/ONN4k-Dolby-Vision-FEL), version **2026.12.01.2 or
   later** (without it, FEL files fall back to base layer only). Older versions can lose FEL for the whole play
   in Syncler: Syncler switches the refresh rate just after playback starts, which turns the Dolby Vision engine
   off, and only 2026.12.01.2+ turns it back on quickly during a FEL play.
3. **This module.** Download `onn-syncler-fel-<version>.zip` from [Releases](../../releases), then either:
   - **Magisk app:** copy the zip to the box, open Magisk → Modules → *Install from storage*, pick the zip, reboot; or
   - **adb:**
     ```sh
     adb connect <box-ip>:5555        # if you use network adb
     adb push onn-syncler-fel-<version>.zip /data/local/tmp/
     adb shell su -c "magisk --install-module /data/local/tmp/onn-syncler-fel-<version>.zip"
     adb reboot
     ```
4. **Syncler.** Set Syncler to use its built-in player (not an external one), then play a FEL title.

### Refresh rate

The module follows Syncler's own **Enable auto refresh rate** setting (EXO player settings, off by default):

- **On:** 24 fps Dolby Vision profile 7 titles switch the display to 23.976 Hz about a second after playback starts.
  Syncler's own switch can take much longer on big files, because it reads the file a second time first.
- **Off:** the module leaves the display alone, so it stays at 60 Hz if that is what you use.

A change counts from the next title you play.

### Check it is working

```sh
adb logcat -s SynclerFEL dvfelplay
```

When a FEL title starts you should see `FEL on: 3840x2160 ...`. MEL and P7 without an enhancement layer log the
8.1 conversion instead. The module logs a few lines per play to logcat only (kept in RAM, nothing is written to
storage).

### Turn it off / uninstall

- Off: toggle it in Magisk → Modules, or `adb shell su -c "touch /data/adb/modules/onn_syncler_fel/disable"`, then reboot.
- Uninstall: remove it in Magisk → Modules, or `adb shell su -c "touch /data/adb/modules/onn_syncler_fel/remove"`, then reboot.

Syncler is stock again after either; nothing in the app is changed.

## What it does with each format

| Source | What happens |
|---|---|
| **P7 FEL** | Full FEL. The enhancement layer is split out of the stream and decoded by libdvfelplay on its own decoder, then composed with the base layer and the original P7 metadata on the GPU, every frame (the `onn_dvfel` kernel module puts the composed frame on screen). Syncler's decoder only sees the base layer, labelled 8.1 (see below). |
| **P7 MEL** | Converted to 8.1 (`DVFP_MODE_CONVERT`): MEL carries no useful picture data, so nothing is lost. |
| **P7 FEL, kernel module missing** | Falls back to the 8.1 conversion (base layer only). |
| **P8.1** | If Syncler picks the plain HEVC decoder (a display without DV, i.e. LLDV), it is swapped to the Dolby Vision decoder, so the DV core runs. |
| **P5, HDR10, SDR** | Untouched. |

## How it works

Zygisk `hookJniNativeMethods` replaces these JNI natives of `android.media.MediaCodec`:
`native_setup`, `native_setCallback`, `native_configure`, `native_queueInputBuffer`,
`native_flush`, `native_stop`, `native_reset`, `native_release` (and `getBuffer`, passed through).

Two decoders run for a FEL title:

- **Base layer, Syncler's decoder.** At configure, `video/dolby-vision` profile `0x80` (DvheDtb, P7) becomes
  `0x100` (DvheSt, 8.1). For every access unit, `dvfp_filter` rewrites the RPU to 8.1 with a no-op mapping and
  removes the EL NAL units (type 63). The filtered unit is written back into the codec input buffer (it is always
  smaller), then `dvfp_commit(pts)` (or `dvfp_drop` if the queue fails). This is why the logs and the decoder say
  "8.1": the stock decoder can't take P7 with its EL (it would just drop the EL), so it gets only the base layer.
- **Enhancement layer, libdvfelplay's decoder.** `dvfp_open(w, h, DVFP_MODE_FEL)` starts a second MediaCodec
  for the EL and a GPU compositor. Each base-layer frame is paired with its EL picture (matched by pts) and
  composed with the **original** P7 RPU mapping. The `onn_dvfel` kernel module sits between the video composer and
  the renderer and shows the composed frame.

On the first access unit, `dvfp_probe` decides: FEL with the kernel module available → FEL mode; MEL (or no
kernel module) → `DVFP_MODE_CONVERT` (the 8.1 conversion only). `dvfp_flush` runs with each seek/flush, and
`dvfp_close` runs on stop / reset / release.

`libdvfelplay.so` (the release build from [ONN4k-FEL-Players](https://github.com/kushmint/ONN4k-FEL-Players))
ships in the module. It is read from the module directory before app specialization and loaded from a memfd.
It is 32-bit only, so in a 64-bit process the hook stays off (the arm64 library is a no-op).

## Tested (onn 4K Pro, LLDV output, 24 Hz)

- P7 FEL, 60 s: 1320 frames paired with their enhancement layer. 13 frames lost in the first 15 s (display mode
  switch; stock Syncler loses the same), 0 after.
- P7 FEL "All Layers" test clip, 95 s: FEL composed: shapes that exist only in the enhancement layer are visible in captures of the video output (an 8.1 conversion can't show them). 3096 frames paired with their EL.
- P7 without EL, P7 MEL, P8.1, HDR10: clean picture, no green frames.
- Seeking: pairing continues, clean picture. ExoPlayer drops some frames around each seek, the same on untouched HDR10.
- Dolby Vision TV (display-led), Syncler 2.1.8.1: 35 s smoke test, FEL on, 585 paired, 0 lost after start-up.

- Refresh rate, 2026.12.24.1 (15 s plays, display at 60 Hz before): setting on -> 23.976 Hz; off, or never set -> stays at 60 Hz. FEL on in all three.

Not tested yet: long plays, real debrid streams, P5.

## Known issues

- Files with audio stored far from the video in the container can stall ExoPlayer over HTTP (with or without this module).
  Remuxing with interleaving fixes it.
- Only Syncler's built-in ExoPlayer is covered. External players need their own FEL support (see ONN4k-FEL-Players).

## Building from source

Needs Android NDK r28c (`NDK=/path/to/android-ndk-r28c`, default `~/android-ndk/android-ndk-r28c`).

```sh
./build.sh   # -> dist/onn-syncler-fel-<version>.zip
```

The version comes from `module/module.prop`. The zip holds `zygisk/armeabi-v7a.so`, `zygisk/arm64-v8a.so`
(no-op), `libdvfelplay.so` and `module.prop`.

`tests/syncler_play_device.sh <clip> <label> <seconds> [capture second]` runs on the box as root: it serves
`/sdcard/Movies/fel` over a local busybox httpd, opens the clip in Syncler's player, and records dvfel stats,
logcat and dmesg to `/sdcard/syncler/<label>`.

## License

GPL-2.0-or-later (see [LICENSE](LICENSE)), since it drives libdvfelplay (GPL-2.0-or-later).
`jni/zygisk.hpp` is the Magisk Zygisk API header by John Wu, under its own permissive license.
