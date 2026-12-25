#
# SPDX-FileCopyrightText: The LineageOS Project
# SPDX-License-Identifier: Apache-2.0
#

DEVICE_PATH := device/samsung/a9y18qlte

# SoC & mainline/common HAL selection (keep Samsung/A9 custom HALs where used)
TARGET_QCOM_SOC := sdm660

TARGET_AUDIO_HAL := none
TARGET_AUDIO_EFFECT_HAL := none
TARGET_AUDIO_POLICY := none
TARGET_BLUETOOTH_HAL := none
TARGET_CAMERA_PROVIDER_HAL := mainline
TARGET_HEALTH_HAL := none
TARGET_LIGHT_HAL := none
TARGET_MEDIA_C2_HAL := v4l2_codec2
TARGET_PROVIDES_MEDIA_PROFILES := true
TARGET_POWER_HAL := perfmgr-lineage
TARGET_SENSORS_HAL := none
TARGET_SUPPORTS_HARDWARE_BACKED_SECURITY := true
TARGET_USB_HAL := none
TARGET_USB_GADGET_HAL :=
TARGET_USB_INIT_SCRIPT := mainline
TARGET_VIBRATOR_HAL := none
TARGET_USES_POWEROFF_ALARM := false
TARGET_USES_LINUX_FIRMWARE_WCN3990_BOARD_DATA := false

# Override libinit with Samsung bootloader SKU/model property loader
$(call soong_config_set,libinit,vendor_init_lib,//$(DEVICE_PATH):libinit_a9y18qlte)

# Inherit from mainline/qcom-common
$(call inherit-product, device/mainline/qcom-common/mainline_qcom-common.mk)

# Boot SPL
BOOT_SECURITY_PATCH := $(PLATFORM_SECURITY_PATCH)

# Overlays
DEVICE_PACKAGE_OVERLAYS += $(LOCAL_PATH)/overlay

PRODUCT_PACKAGES += \
    ApertureResA9y18qlte \
    BluetoothResA9y18qlte \
    FrameworksResA9y18qlte \
    Launcher3ResA9y18qlte \
    LineageSDKResA9y18qlte \
    LineageSettingsProviderResA9y18qlte \
    SettingsProviderResA9y18qlte \
    SettingsResA9y18qlte \
    SystemUIResA9y18qlte \
    TelephonyResA9y18qlte \
    WifiResA9y18qlte

# Dalvik heap
$(call inherit-product, frameworks/native/build/phone-xhdpi-6144-dalvik-heap.mk)

# Boot animation
TARGET_SCREEN_HEIGHT := 2220
TARGET_SCREEN_WIDTH := 1080

# Screen density
PRODUCT_AAPT_CONFIG := xlarge
PRODUCT_AAPT_PREF_CONFIG := xxxhdpi
PRODUCT_AAPT_PREBUILT_DPI := xxxhdpi xxhdpi xhdpi hdpi

# Audio: upstream QDSP6 card (TFA9872 speaker, PM660L codec) via audio.primary.mainline.
# The ADSP loads its AAC and FLAC decoders through hexagonrpcd.
PRODUCT_PACKAGES += \
    android.hardware.audio.service \
    android.hardware.audio@6.0-impl \
    android.hardware.audio.effect@6.0-impl \
    audio.primary.mainline \
    audio.r_submix.default \
    audio.usb.default \
    hexagonrpcd_adsp_audiopd_phony \
    libaudio-resampler \
    libstagefright_omx_vendor \
    libstagefright_soft_ac4dec

PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/audio/configs/audio_effects_mainline.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio_effects.xml \
    $(LOCAL_PATH)/audio/configs/audio_effects_mainline.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio/audio_effects.xml \
    $(LOCAL_PATH)/audio/configs/audio_policy_configuration_mainline.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio_policy_configuration.xml \
    $(LOCAL_PATH)/audio/configs/audio_policy_configuration_mainline.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio/audio_policy_configuration.xml \
    $(LOCAL_PATH)/audio/configs/audio_policy_engine_product_strategies.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio_policy_engine_product_strategies.xml \
    $(LOCAL_PATH)/audio/configs/audio_policy_engine_product_strategies.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio/audio_policy_engine_product_strategies.xml \
    $(LOCAL_PATH)/audio/configs/audio_policy_engine_stream_volumes.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio_policy_engine_stream_volumes.xml \
    $(LOCAL_PATH)/audio/configs/audio_policy_engine_stream_volumes.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio/audio_policy_engine_stream_volumes.xml \
    $(LOCAL_PATH)/audio/configs/mixer_paths_mainline.xml:$(TARGET_COPY_OUT_VENDOR)/etc/mixer_paths_mainline.xml \
    $(LOCAL_PATH)/audio/firmware/tfa9872_tfadsp.bin:$(TARGET_COPY_OUT_VENDOR)/firmware/tfa9872_tfadsp.bin

PRODUCT_COPY_FILES += \
    frameworks/av/services/audiopolicy/config/a2dp_in_audio_policy_configuration.xml:$(TARGET_COPY_OUT_VENDOR)/etc/a2dp_in_audio_policy_configuration.xml \
    frameworks/av/services/audiopolicy/config/a2dp_in_audio_policy_configuration.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio/a2dp_in_audio_policy_configuration.xml \
    frameworks/av/services/audiopolicy/config/audio_policy_volumes.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio_policy_volumes.xml \
    frameworks/av/services/audiopolicy/config/audio_policy_volumes.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio/audio_policy_volumes.xml \
    frameworks/av/services/audiopolicy/config/bluetooth_audio_policy_configuration.xml:$(TARGET_COPY_OUT_VENDOR)/etc/bluetooth_audio_policy_configuration.xml \
    frameworks/av/services/audiopolicy/config/bluetooth_audio_policy_configuration.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio/bluetooth_audio_policy_configuration.xml \
    frameworks/av/services/audiopolicy/enginedefault/config/example/phone/audio_policy_engine_configuration.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio_policy_engine_configuration.xml \
    frameworks/av/services/audiopolicy/enginedefault/config/example/phone/audio_policy_engine_configuration.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio/audio_policy_engine_configuration.xml \
    frameworks/av/services/audiopolicy/enginedefault/config/example/phone/audio_policy_engine_default_stream_volumes.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio_policy_engine_default_stream_volumes.xml \
    frameworks/av/services/audiopolicy/enginedefault/config/example/phone/audio_policy_engine_default_stream_volumes.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio/audio_policy_engine_default_stream_volumes.xml \
    frameworks/av/services/audiopolicy/config/default_volume_tables.xml:$(TARGET_COPY_OUT_VENDOR)/etc/default_volume_tables.xml \
    frameworks/av/services/audiopolicy/config/r_submix_audio_policy_configuration.xml:$(TARGET_COPY_OUT_VENDOR)/etc/r_submix_audio_policy_configuration.xml \
    frameworks/av/services/audiopolicy/config/r_submix_audio_policy_configuration.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio/r_submix_audio_policy_configuration.xml \
    frameworks/av/services/audiopolicy/config/usb_audio_policy_configuration.xml:$(TARGET_COPY_OUT_VENDOR)/etc/usb_audio_policy_configuration.xml \
    frameworks/av/services/audiopolicy/config/usb_audio_policy_configuration.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio/usb_audio_policy_configuration.xml

# App compat
PRODUCT_PACKAGES += \
    compat_framework_overrides.xml

# Camera bokeh helper and CameraX/Camera2 extensions
PRODUCT_PACKAGES += \
    a9y18qlte_bokeh_helper \
    androidx.camera.extensions.impl.a9y18qlte \
    camera_extensions_a9y18qlte.xml

# RIL / IMS
PRODUCT_PACKAGES += \
    libmdmdetect \
    librmnetctl \
    libsec-ril-shim \
    libsec-ril-dsds-shim \
    qosd \
    SamsungImsHelper \
    SamsungImsPhonePermissions \
    libsecims_shim \
    libvkmanager_vendor \
    secril_config_svc

PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/rootdir/etc/ims_samsung.rc:$(TARGET_COPY_OUT_SYSTEM)/etc/init/ims_samsung.rc \
    $(LOCAL_PATH)/ims/csc/customer.xml:$(TARGET_COPY_OUT_SYSTEM)/csc/customer.xml \
    $(LOCAL_PATH)/ims/epdg/epdg_apns_conf.xml:$(TARGET_COPY_OUT_SYSTEM)/etc/epdg_apns_conf.xml

# VoWiFi
PRODUCT_PACKAGES += \
    epdg_addr \
    libAudioFWInterface \
    liberis_shim \
    libsve_shim

# Bluetooth
PRODUCT_PACKAGES += \
    android.hardware.bluetooth-service.a9y18qlte \
    audio.bluetooth.default \
    android.hardware.bluetooth.audio-impl:32 \
    vendor.qti.hardware.bluetooth_audio@2.0.vendor \
    vendor.qti.hardware.btconfigstore@1.0 \
    vendor.qti.hardware.btconfigstore@1.0.vendor


# Display
PRODUCT_PRODUCT_PROPERTIES += \
    ro.sf.lcd_density=420

# Firmware symlinks (mainline remoteproc paths -> apnhlos / modem / sensors)
PRODUCT_PACKAGES += \
    firmware_ap_symlink \
    firmware_modem_symlink \
    firmware_qca_symlink

# FM
PRODUCT_PACKAGES += \
    FM2 \
    libqcomfm_jni \
    qcom.fmradio \
    qcom.fmradio.xml

# GPS
PRODUCT_PACKAGES += \
    libcurl

PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/configs/gps/apdr.conf:$(TARGET_COPY_OUT_VENDOR)/etc/apdr.conf \
    $(LOCAL_PATH)/configs/gps/flp.conf:$(TARGET_COPY_OUT_VENDOR)/etc/flp.conf \
    $(LOCAL_PATH)/configs/gps/gps.conf:$(TARGET_COPY_OUT_VENDOR)/etc/gps.conf \
    $(LOCAL_PATH)/configs/gps/izat.conf:$(TARGET_COPY_OUT_VENDOR)/etc/izat.conf \
    $(LOCAL_PATH)/configs/gps/lowi.conf:$(TARGET_COPY_OUT_VENDOR)/etc/lowi.conf \
    $(LOCAL_PATH)/configs/gps/sap.conf:$(TARGET_COPY_OUT_VENDOR)/etc/sap.conf

# IRQ & IRSC
PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/configs/msm_irqbalance.conf:$(TARGET_COPY_OUT_VENDOR)/etc/msm_irqbalance.conf \
    $(LOCAL_PATH)/configs/sec_config:$(TARGET_COPY_OUT_VENDOR)/etc/sec_config

# Kernel & modprobe
PRODUCT_OTA_ENFORCE_VINTF_KERNEL_REQUIREMENTS := false

PRODUCT_PACKAGES += \
    modules.load.normal

PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/modprobe/modules.blocklist:$(TARGET_COPY_OUT_VENDOR)/lib/modules/modules.blocklist

# Keylayout
PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/keylayout/gpio_keys.kl:$(TARGET_COPY_OUT_SYSTEM)/usr/keylayout/gpio_keys.kl

# Media
PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/configs/media/media_codecs.xml:$(TARGET_COPY_OUT_VENDOR)/etc/media_codecs.xml \
    $(LOCAL_PATH)/configs/media/media_codecs_performance.xml:$(TARGET_COPY_OUT_VENDOR)/etc/media_codecs_performance.xml \
    $(LOCAL_PATH)/configs/media/media_profiles_mainline.xml:$(TARGET_COPY_OUT_VENDOR)/etc/media_profiles_V1_0.xml

# Net
PRODUCT_PACKAGES += \
    netutils-wrapper-1.0

# NFC & eSE
PRODUCT_PACKAGES += \
    android.hardware.nfc@1.2-service \
    nfc_nci_nxp \
    Tag \
    android.hardware.secure_element@1.1-service

PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/configs/nfc/libnfc-nci.conf:$(TARGET_COPY_OUT_VENDOR)/etc/libnfc-nci.conf \
    $(LOCAL_PATH)/configs/nfc/libnfc-nci-nfc_ese.conf:$(TARGET_COPY_OUT_VENDOR)/etc/libnfc-nci-nfc_ese.conf \
    $(LOCAL_PATH)/configs/nfc/libnfc-nxp.conf:$(TARGET_COPY_OUT_VENDOR)/etc/libnfc-nxp.conf \
    $(LOCAL_PATH)/configs/nfc/libnfc-nxp_chn.conf:$(TARGET_COPY_OUT_VENDOR)/etc/libnfc-nxp_chn.conf \
    $(LOCAL_PATH)/configs/nfc/libnfc-nxp_kor.conf:$(TARGET_COPY_OUT_VENDOR)/etc/libnfc-nxp_kor.conf \
    $(LOCAL_PATH)/configs/ese/libese-nxp.conf:$(TARGET_COPY_OUT_VENDOR)/etc/libese-nxp.conf \
    frameworks/native/data/etc/android.hardware.nfc.ese.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/sku_nfc_ese/android.hardware.nfc.ese.xml \
    frameworks/native/data/etc/android.hardware.se.omapi.ese.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/sku_nfc_ese/android.hardware.se.omapi.ese.xml

# Permissions
PRODUCT_COPY_FILES += \
    frameworks/native/data/etc/android.hardware.audio.low_latency.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.audio.low_latency.xml \
    frameworks/native/data/etc/android.hardware.audio.pro.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.audio.pro.xml \
    frameworks/native/data/etc/android.hardware.bluetooth.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.bluetooth.xml \
    frameworks/native/data/etc/android.hardware.bluetooth_le.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.bluetooth_le.xml \
    frameworks/native/data/etc/android.hardware.camera.concurrent.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.camera.concurrent.xml \
    frameworks/native/data/etc/android.hardware.camera.flash-autofocus.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.camera.flash-autofocus.xml \
    frameworks/native/data/etc/android.hardware.camera.front.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.camera.front.xml \
    frameworks/native/data/etc/android.hardware.camera.manual_postprocessing.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.camera.manual_postprocessing.xml \
    frameworks/native/data/etc/android.hardware.camera.manual_sensor.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.camera.manual_sensor.xml \
    frameworks/native/data/etc/android.hardware.camera.raw.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.camera.raw.xml \
    frameworks/native/data/etc/android.hardware.location.gps.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.location.gps.xml \
    frameworks/native/data/etc/android.hardware.nfc.hce.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.nfc.hce.xml \
    frameworks/native/data/etc/android.hardware.nfc.hcef.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.nfc.hcef.xml \
    frameworks/native/data/etc/android.hardware.nfc.uicc.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.nfc.uicc.xml \
    frameworks/native/data/etc/android.hardware.nfc.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.nfc.xml \
    frameworks/native/data/etc/android.hardware.opengles.aep.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.opengles.aep.xml \
    frameworks/native/data/etc/android.hardware.sensor.accelerometer.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.sensor.accelerometer.xml \
    frameworks/native/data/etc/android.hardware.sensor.compass.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.sensor.compass.xml \
    frameworks/native/data/etc/android.hardware.sensor.gyroscope.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.sensor.gyroscope.xml \
    frameworks/native/data/etc/android.hardware.sensor.light.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.sensor.light.xml \
    frameworks/native/data/etc/android.hardware.sensor.proximity.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.sensor.proximity.xml \
    frameworks/native/data/etc/android.hardware.sensor.stepcounter.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.sensor.stepcounter.xml \
    frameworks/native/data/etc/android.hardware.sensor.stepdetector.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.sensor.stepdetector.xml \
    frameworks/native/data/etc/android.hardware.fingerprint.xml:system/etc/permissions/android.hardware.fingerprint.xml \
    frameworks/native/data/etc/android.hardware.telephony.gsm.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.telephony.gsm.xml \
    frameworks/native/data/etc/android.hardware.telephony.ims.xml:system/etc/permissions/android.hardware.telephony.ims.xml \
    frameworks/native/data/etc/android.hardware.touchscreen.multitouch.jazzhand.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.touchscreen.multitouch.jazzhand.xml \
    frameworks/native/data/etc/android.hardware.usb.accessory.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.usb.accessory.xml \
    frameworks/native/data/etc/android.hardware.wifi.direct.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.wifi.direct.xml \
    frameworks/native/data/etc/android.hardware.wifi.passpoint.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.wifi.passpoint.xml \
    frameworks/native/data/etc/android.software.opengles.deqp.level-2020-03-01.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.software.opengles.deqp.level-2020-03-01.xml \
    frameworks/native/data/etc/android.software.sip.voip.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.software.sip.voip.xml \
    frameworks/native/data/etc/com.android.nfc_extras.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/com.android.nfc_extras.xml \
    frameworks/native/data/etc/com.nxp.mifare.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/com.nxp.mifare.xml \
    frameworks/native/data/etc/handheld_core_hardware.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/handheld_core_hardware.xml

# Mount points (dsp/firmware_mnt/firmware-modem handled by mainline/qcom-common)
PRODUCT_PACKAGES += \
    vendor_bt_firmware_mountpoint

# Power & Task profiles
PRODUCT_PACKAGES += \
    libqti-perfd-client

PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/configs/task_profiles.json:$(TARGET_COPY_OUT_VENDOR)/etc/task_profiles.json \
    $(LOCAL_PATH)/configs/public.libraries.txt:$(TARGET_COPY_OUT_VENDOR)/etc/public.libraries.txt

# Rootdir & Recovery
PRODUCT_PACKAGES += \
    fstab.a9y18qlte \
    fstab.a9y18qlte.ramdisk \
    init.a9y18qlte.rc \
    init.carrier.rc \
    init.recovery.a9y18qlte.rc \
    init.samsung.bsp.rc \
    init.samsung.rc \
    ueventd.a9y18qlte.rc

# RFS
$(call soong_config_set,rfs,mpss_firmware_symlink_target,firmware_modem)
$(call inherit-product, hardware/qcom-caf/common/common.mk)

# Seccomp (mediaextractor.policy & mediaswcodec.policy come from mainline/common)
PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/seccomp_policy/mediacodec.policy:$(TARGET_COPY_OUT_VENDOR)/etc/seccomp_policy/mediacodec.policy \
    $(LOCAL_PATH)/seccomp_policy/mediaextractor_sec.policy:$(TARGET_COPY_OUT_VENDOR)/etc/seccomp_policy/mediaextractor_sec.policy

# Sensors
PRODUCT_PACKAGES += \
    android.hardware.sensors@1.0-impl.samsung \
    android.hardware.sensors@1.0-service.a9y18qlte \
    firmware_qcom_sensors_symlink \
    libsensorndkbridge \
    libshim_sensorndkbridge \
    sensors.iio

PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/configs/sensors/hals.conf:$(TARGET_COPY_OUT_VENDOR)/etc/sensors/hals.conf

# Soong namespaces
PRODUCT_SOONG_NAMESPACES += \
    $(LOCAL_PATH) \
    hardware/samsung \
    hardware/qcom-caf/common/libqti-perfd-client \
    hardware/qcom-caf/wlan \
    hardware/qcom-caf/wlan/qcwcn \
    vendor/qcom/opensource/dataservices

# Doze
PRODUCT_PACKAGES += \
    SamsungDoze

# SP-NDK
PRODUCT_PACKAGES += \
    libvulkan

# Updater
PRODUCT_SYSTEM_EXT_PROPERTIES += \
    lineage.updater.uri=https://raw.githubusercontent.com/a9y18qlte-open/OTA/main/lineage-24.0/{device}.json

# Whitelisted app
PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/configs/privapp-permissions-com.sec.imsservice.xml:system/etc/permissions/privapp-permissions-com.sec.imsservice.xml \
    $(LOCAL_PATH)/configs/privapp-permissions-qti.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/privapp-permissions-qti.xml \
    $(LOCAL_PATH)/configs/privapp-permissions-hotword.xml:system/etc/permissions/privapp-permissions-hotword.xml

# Wifi (ath10k_snoc)
PRODUCT_PACKAGES += \
    a9y18qlte_wlan_mac \
    firmware_ath10k_board_symlink \
    android.hardware.wifi-service \
    libwpa_client \
    wificond \
    wpa_supplicant.conf

# HIDL
PRODUCT_PACKAGES += \
    libhidltransport.vendor \
    libhwbinder.vendor \
    libhidltransport \
    libhwbinder \
    android.hardware.radio@1.0

# Samsung hardware credentials (OSS skeymast on /dev/qcom_skeymast)
PRODUCT_PACKAGES += \
    android.hardware.gatekeeper@1.0-impl \
    android.hardware.gatekeeper@1.0-service \
    android.hardware.keymaster@3.0-impl \
    android.hardware.keymaster@3.0-service \
    gatekeeper.mdfpp \
    keystore.mdfpp

# VNDK compat
PRODUCT_PACKAGES += \
    android.hardware.camera.provider@2.5.vendor \
    android.hardware.drm@1.1.vendor \
    android.hardware.drm@1.2.vendor \
    android.hardware.gatekeeper@1.0.vendor \
    android.hardware.gnss.measurement_corrections@1.0.vendor \
    android.hardware.gnss.visibility_control@1.0.vendor \
    android.hardware.gnss@1.0.vendor \
    android.hardware.gnss@1.1.vendor \
    android.hardware.gnss@2.0.vendor \
    android.hardware.health@1.0.vendor \
    android.hardware.health@2.0.vendor \
    android.hardware.keymaster@4.0.vendor \
    android.hardware.power@1.2.vendor \
    android.hardware.radio.config@1.0.vendor \
    android.hardware.radio.config@1.1.vendor \
    android.hardware.radio.config@1.2.vendor \
    android.hardware.radio.deprecated@1.0.vendor \
    android.hardware.radio@1.2.vendor \
    android.hardware.radio@1.3.vendor \
    android.hardware.radio@1.4.vendor \
    android.hardware.soundtrigger@2.2.vendor \
    android.hardware.wifi@1.0.vendor \
    android.hardware.wifi@1.1.vendor \
    android.hardware.wifi@1.2.vendor \
    android.hardware.wifi@1.3.vendor \
    android.hardware.wifi.hostapd@1.0.vendor \
    android.hardware.wifi.hostapd@1.1.vendor \
    android.hardware.wifi.supplicant@1.0.vendor \
    android.hidl.base@1.0.vendor \
    android.system.net.netd@1.1.vendor \
    libstagefright_softomx.vendor \
    libstagefright_softomx_plugin.vendor \
    vendor.display.config@1.0.vendor \
    vendor.display.config@1.1.vendor \
    vendor.display.config@1.2.vendor \
    vendor.display.config@1.3.vendor \
    vendor.display.config@1.4.vendor \
    vendor.display.config@1.5.vendor \
    vendor.display.config@1.6.vendor \
    vendor.display.config@1.7.vendor \
    vendor.display.config@1.8.vendor \
    vendor.display.config@1.9.vendor \
    vendor.qti.hardware.btconfigstore@1.0.vendor \
    vendor.qti.hardware.camera.device@1.0.vendor \
    vendor.qti.hardware.capabilityconfigstore@1.0.vendor \
    vendor.qti.hardware.fstman@1.0.vendor \
    vendor.qti.hardware.perf@2.0.vendor \
    libprotobuf-cpp-full-vendorcompat \
    libprotobuf-cpp-lite-vendorcompat \
    android.frameworks.sensorservice@1.0.vendor \
    libcutils_shim \
    libcutils_shim.vendor \
    libion.vendor \
    libnetutils.vendor \
    libpng.vendor \
    libpower.vendor \
    libsqlite.vendor

# Health & Fastbootd
PRODUCT_PACKAGES += \
    android.hardware.health-service.samsung \
    android.hardware.health-service.samsung-recovery \
    vendor.lineage.health-service.default \
    android.hardware.fastboot-service.example_recovery

$(call soong_config_set,lineage_health,charging_control_charging_path,/sys/class/power_supply/sm5705-charger/charge_behaviour)
$(call soong_config_set,lineage_health,charging_control_charging_enabled,auto)
$(call soong_config_set,lineage_health,charging_control_charging_disabled,inhibit-charge)
$(call soong_config_set_bool,lineage_health,charging_control_supports_bypass,true)
$(call soong_config_set,lineage_health,fast_charge_node,/sys/class/power_supply/sm5705-charger/charge_type)
$(call soong_config_set,lineage_health,fast_charge_value_none,Standard)
$(call soong_config_set,lineage_health,fast_charge_value_fast_charge,Fast)

# Thermal / Lights / Vibrator / Fingerprint / USB
PRODUCT_PACKAGES += \
    android.hardware.thermal-service.qti \
    android.hardware.light-service.samsung \
    android.hardware.vibrator-service.samsung \
    android.hardware.biometrics.fingerprint-service.samsung-a9y18qlte \
    libQSEEComFingerprint \
    libfp_sensortest_shim \
    android.hardware.usb-service.samsung

# Widevine L1: the trusted app over the mainline kernel, and its file service
PRODUCT_PACKAGES += \
    libQSEEComWidevine \
    libcpion_widevine \
    widevine_files

# Generic AOSP libraries/tools expected by Android 10 vendor blobs
PRODUCT_PACKAGES += \
    cplay \
    hostapd_cli \
    libaudiopreprocessing \
    libdrm.vendor \
    libdrmclearkeyplugin \
    libgui_vendor \
    libjson \
    libkeystore-engine-wifi-hidl \
    libkeystore-wifi-hidl \
    libnetfilter_conntrack \
    libnfnetlink \
    libqti_vndfwk_detect.vendor \
    libtinycompress \
    vendor.nxp.nxpnfc@1.0.vendor \
    vendor.qti.hardware.perf@1.0.vendor \
    vibrator.default \
    wpa_cli

# Inherit vendor
$(call inherit-product, vendor/samsung/a9y18qlte/a9y18qlte-vendor.mk)
$(call inherit-product-if-exists, vendor/samsung/a9y18qlte/mainline-camera/mainline-camera.mk)

# Compatibility / vendor libraries
PRODUCT_PACKAGES += \
    libexpat.vendor \
    libprocessgroup_shim

# Scoped storage
$(call inherit-product, $(SRC_TARGET_DIR)/product/emulated_storage.mk)
