# Android device tree for Samsung Galaxy A9 (2018) (`a9y18qlte`) running mainline kernel

**TL;DR:** LineageOS 24.0 device tree for Samsung Galaxy A9 (2018)
(`SM-A920F` / `SM-A9200` / `SM-A920N`, Qualcomm SDM660) targeting the
`android18-7.3-lts` Android Common Kernel on top of
`device/mainline/qcom-common`.

## Status

| Feature | Works | Notes |
|---------|-------|-------|
| Boot | yes | Stock Samsung bootloader (`header_version=0`), SELinux enforcing, FBE `inlinecrypt` on `/data` |
| Display | yes | Mesa `freedreno` GLES 3.2 + `drm_hwcomposer`; no Vulkan (Adreno 512); `/dev/dri/card1` symlinked to `/dev/dri/card0` due to `simpledrm` |
| Touch | yes | `zinitix` touchscreen module; DT2W supported |
| Audio | yes | QDSP6 ASoC (TFA9872 speaker, PM660L codec) via `audio.primary.mainline` (HIDL `@6.0`) and `hexagonrpcd_adsp_audiopd_phony` |
| Wi-Fi / Bluetooth | yes | `ath10k_snoc` (WCN3990) + `a9y18qlte_wlan_mac`; `android.hardware.bluetooth-service.a9y18qlte` |
| Camera | yes | `TARGET_CAMERA_PROVIDER_HAL := mainline` (CAMSS/VFE ISP, multi-camera, `a9y18qlte_bokeh_helper`, CameraX extensions) |
| Media | yes | `v4l2_codec2` (Qualcomm Venus HW decode/encode, including secure H.264/HEVC/VP9) |
| Modem / IMS | yes | `qrtr`/`pd-mapper`/`rmtfs`/`tqftpserv`/`diag-router`, `libsec-ril-shim`, Samsung IMS / VoWiFi |
| Sensors | yes | `qcom_smgr` IIO + `sensors.iio` + Samsung `sensors@1.0` HIDL wrapper |
| Charging / Health | yes | `sm5705-charger` / `sm5705-fuelgauge`, `default-aidl` Health HAL, Lineage charging control (bypass + fast charge) |
| Security / DRM | yes | OSS `skeymast` Gatekeeper/Keymaster (`/dev/qcom_skeymast`), ET516 fingerprint (`libQSEEComFingerprint`), Widevine L1 (`libQSEEComWidevine`) |
| NFC / eSE | yes | `pn547` NFC `@1.2`; `p61` eSE `@1.1` on `SM-A9200` |
| GPS / GNSS | yes | `android.hardware.gnss@2.0-service-qti` |
| FM Radio | `TODO(maintainer)` | Packages wired (`FM2`, `qcom.fmradio`, `snd-soc-wcn3990-slim`); runtime verification status not recorded |

## Before flashing the Android build

1. Back up `efs`, `persist`, and original stock partitions.
2. `TODO(maintainer)`: Document exact bootloader/firmware prerequisites (e.g., stock Android 10 `A920FXXS7CVI9` firmware requirement and custom recovery version).

## Additional repositories required to build

| Path | Source |
|------|--------|
| `device/samsung/a9y18qlte` | `https://github.com/a9y18qlte-open/android_device_samsung_a9y18qlte` (branch: `ack-7.3`) |
| `vendor/samsung/a9y18qlte` | `https://github.com/a9y18qlte-open/android_vendor_samsung_a9y18qlte` (branch: `ack-24.0`; extract proprietary blobs from stock Android 10 firmware via `extract-files.py`) |
| `kernel/samsung/a9y18qlte-ack` | `https://github.com/a9y18qlte-open/android_kernel_samsung_a9y18qlte-ack` (branch: `android18-7.3-lts`) |
| `device/mainline/qcom-common` | `https://github.com/a9y18qlte-open/android_device_mainline_qcom-common` (branch: `lineage-24.0`) |
| `hardware/mainline/common` | `https://github.com/a9y18qlte-open/android_hardware_mainline_common` (branch: `lineage-24.0`) |
| `hardware/mainline/qcom` | `https://github.com/a9y18qlte-open/android_hardware_mainline_qcom` (branch: `lineage-24.0`) |
| `hardware/samsung` | `https://github.com/LineageOS/android_hardware_samsung` (branch: `lineage-24.0`) |
| `external/mesa` | `https://github.com/a9y18qlte-open/android_external_mesa` (branch: `lineage-24.0-26.3.2`) |
| `external/drm_hwcomposer-upstream` | `https://github.com/a9y18qlte-open/android_external_drm_hwcomposer-upstream` (branch: `lineage-24.0`) |
| `external/minigbm-upstream` | `https://github.com/a9y18qlte-open/android_external_minigbm-upstream` (branch: `lineage-24.0`) |
| `external/v4l2_codec2` | `https://github.com/a9y18qlte-open/android_external_v4l2_codec2` (branch: `lineage-24.0`) |
| Common mainline repos (`device/mainline/common`, `vendor/mainline`, `kernel/mainline/configs`, etc.) | `https://github.com/me-cafebabe-aosp-mainline` (branch: `lineage-24.0`) |

Do not ship non-redistributable proprietary firmware files in this repository;
extract them from stock firmware with `extract-files.py`.

## Android platform patches

| Commit name | Purpose | Source |
|-------------|---------|--------|
| `jniClatCoordinator: Do not crash on BPF SELinux context mismatch` | Required for v7.2+ kernels (`packages/modules/Connectivity`) | `https://review.lineageos.org/c/LineageOS/android_packages_modules_Connectivity/+/494663` |

## Kernel

Uses `android18-7.3-lts` ACK with `TARGET_KERNEL_CONFIG := gki_defconfig a9y18qlte_gki.config`.
See `device/mainline/common/docs/KERNEL_PATCHES.md` (ACK requires none of the
pristine-kernel patches or `use_memfd.rc`).

Device-specific kernel changes live on branch `android18-7.3-lts` of
`https://github.com/a9y18qlte-open/android_kernel_samsung_a9y18qlte-ack`.

## Build

    breakfast a9y18qlte_mainline
    m bacon

`TODO(maintainer)`: Confirm exact `lunch`/`breakfast` target and required build environment flags.

## Install

`TODO(maintainer)`: Document recovery / Odin flash steps and first-boot userdata wipe requirements.

## Known issues

- `/metadata` is mounted as a 10 MB `tmpfs` in `rootdir/etc/init.a9y18qlte.rc` because the stock GPT layout has no `metadata` partition; contents (such as `aconfigd` state) do not persist across reboots.
- `CONFIG_DEBUG_INFO_BTF` is currently disabled in `arch/arm64/configs/a9y18qlte_gki.config` (enabled in upstream `gki_defconfig`).
- Audio, sensors, bluetooth, and USB port currently override `device/mainline/common` defaults with Samsung or device-specific HALs.
- Vibrator (`mainline`), Light (`lineage`), Health (`default-aidl`), and USB Gadget (`mainline`) are migrated; verify haptic feel, backlight discovery/AOD dimming, off-mode charger suspend, and USB functions/charger mode on device.
