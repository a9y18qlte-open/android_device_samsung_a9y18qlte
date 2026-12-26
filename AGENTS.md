# AGENTS.md - device/samsung/a9y18qlte

Agents must read this file before touching anything in this repository.

Device tree for Samsung Galaxy A9 (2018) (`a9y18qlte`, Qualcomm SDM660)
running LineageOS 24.0 on the `android18-7.3-lts` Android Common Kernel.
Built on top of `device/mainline/qcom-common` and `device/mainline/common`.

## Read first

| Task | Read |
|------|------|
| General mainline device-tree rules | `device/mainline/common/AGENTS.md` and `device/mainline/common/docs/AGENTS_FOR_BRINGUP.md` |
| Qualcomm SoC layer | `device/mainline/qcom-common/AGENTS.md` and `device/mainline/qcom-common/docs/README.md` |
| SELinux policy & style check | `device/mainline/common/docs/SEPOLICY.md` |
| OSS gatekeeper / keymaster (`skeymast`) | `docs/oss-skeymast-build-and-swap.md` |
| Device overview & pinned branches | `README.md` |

## Hard rules

- Target **only** `android18-7.3-lts` (`ack-7.3` device branch). Do not
  add or maintain `android17-6.18` or non-LTS `android18-7.3` branches
  or workarounds.
- Do not run full Android ROM builds, flash devices, or push to remotes
  without explicit human confirmation.
- Keep SELinux enforcing; do not add `permissive` domains or
  `androidboot.selinux=permissive`.
- Run `python3 device/mainline/common/build/tools/check_sepolicy.py device/samsung/a9y18qlte/sepolicy/vendor`
  after any vendor sepolicy edit.
- Keep `ro.hardware.keystore=mdfpp` and `ro.hardware.gatekeeper=mdfpp`
  in `vendor.prop`; Samsung's fingerprint stack (`libbauthtzcommon`)
  checks `ro.hardware.keystore` for `"mdfpp"`.
- Keep `TARGET_FOLLOWS_LATEST_*` unset while Android 10 HIDL vendor
  blobs (`BOARD_SHIPPING_API_LEVEL := 26`) remain in use.
- Do not change `fstab.a9y18qlte` partition paths or `/metadata` mount
  without hardware-verified GPT layout and human sign-off.
- Never commit proprietary firmware or vendor blobs into this tree.

## Device quirks

| Area | Quirk |
|------|-------|
| Kernel source | `BoardConfig.mk` sets `TARGET_KERNEL_SOURCE := kernel/samsung/a9y18qlte-ack` (branch `android18-7.3-lts`), config `gki_defconfig a9y18qlte_gki.config`. `a9y18qlte_gki.config` overrides `CONFIG_CMDLINE` to strip `arm64.no32bit_el0` for 32-bit vendor blobs |
| Boot image | Stock Samsung bootloader (`BOARD_BOOT_HEADER_VERSION := 0`), `Image.gz` with appended `qcom/sdm660-samsung-a9y18qlte.dtb`; all `androidboot.*` params stay in `BOARD_KERNEL_CMDLINE` |
| Graphics | Adreno 512 (`TARGET_MESA_SUPPORTS_VULKAN := false`, GLES 3.2). `simpledrm` claims `/dev/dri/card0` before `msm.ko` probes `card1`; `rootdir/etc/init.a9y18qlte.rc` symlinks `/dev/dri/card1` to `/dev/dri/card0` |
| `/metadata` | No dedicated stock `metadata` partition; `rootdir/etc/init.a9y18qlte.rc` mounts a 10 MB `tmpfs` at `/metadata` for `aconfigd` |
| QSEECOM / TEE | `ro.vendor.qcom.soc.disable_qseecomd=1`; uses OSS `qcom_skeymast` (`skeymast/`), `libQSEEComFingerprint`, and `libQSEEComWidevine` + `widevine_files` |
| Modem & remoteproc | `rootdir/etc/init.a9y18qlte.rc` triggers `start_all_remoteproc` in `on boot`, which in `device/mainline/qcom-common` chains into `start_modem_services` (`rmnet.ko`, `qrtr-cfg`, `pd-mapper`, `tqftpserv`, `rmtfs`, `diag-router`) when `vendor.qcom.soc.enable_modem_services=1` |
| Audio | Uses custom `audio.primary.mainline` (HIDL `@6.0`, `audio/hal/`) over QDSP6 ASoC + `hexagonrpcd_adsp_audiopd_phony` (not `TARGET_AUDIO_HAL := mainline`) |
| Sensors | Uses `qcom_smgr` IIO driver + `sensors.iio` (`sensors/iio/`) + Samsung `sensors@1.0` HIDL wrapper (not `TARGET_SENSORS_HAL := mainline`) |
| Camera | Uses `TARGET_CAMERA_PROVIDER_HAL := mainline` (forked `hardware/mainline/common`), 32-bit `a9y18qlte_bokeh_helper`, and AT24 calibration EEPROM on `i2c-2` `0x58` |
| Model variants | `SM-A920F`, `SM-A9200` (China NFC + eSE), `SM-A920N` (Korea `bdwlan_kor.bin` + NFC) handled in `libinit_a9y18qlte` and `rootdir/etc/init.a9y18qlte.rc` |

## Reference paths

| Path | Purpose |
|------|---------|
| `device/mainline/common` | Generic mainline device layer & docs |
| `device/mainline/qcom-common` | Forked Qualcomm mainline layer (`soc/sdm660/`, `diag-router`, audio PD) |
| `hardware/mainline/common` | Forked mainline HALs (multi-camera HAL in `interfaces/camera/mainline/`) |
| `hardware/mainline/qcom` | Forked Qualcomm mainline daemons (`hexagonrpc` audio PD, `diag-router`, `rmtfs`, `tqftpserv`, `pd-mapper`) |
| `vendor/samsung/a9y18qlte` | Proprietary Android 10 blobs & mainline camera tuning (branch `ack-24.0`) |
| `kernel/samsung/a9y18qlte-ack` | `android18-7.3-lts` kernel tree (branch `android18-7.3-lts`) |
