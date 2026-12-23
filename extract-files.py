#!/usr/bin/env -S PYTHONPATH=../../../tools/extract-utils python3
#
# SPDX-FileCopyrightText: The LineageOS Project
# SPDX-License-Identifier: Apache-2.0
#

import hashlib
import re
from os import path

from extract_utils.file import File
from extract_utils.fixups_blob import (
    BlobFixupCtx,
    blob_fixup,
    blob_fixups_user_type,
)
from extract_utils.fixups_lib import (
    lib_fixups,
    lib_fixups_user_type,
)
from extract_utils.main import (
    ExtractUtils,
    ExtractUtilsModule,
)

namespace_imports = [
    'hardware/samsung',
    'device/samsung/a9y18qlte/camera',
    'device/samsung/a9y18qlte',
    'hardware/qcom-caf/common/libqti-perfd-client',
    'hardware/qcom-caf/sdm660',
    'hardware/qcom-caf/wlan',
    'vendor/qcom/opensource/display',
    'vendor/qcom/opensource/dataservices',
]


def lib_fixup_vendor_suffix(lib: str, partition: str, *args, **kwargs):
    return f'{lib}_vendor' if partition == 'vendor' else None


lib_fixups: lib_fixups_user_type = {
    **lib_fixups,
    (
        'com.qualcomm.qti.ant@1.0',
        'libfloatingfeature',
        'libmdf',
        'libsavscmn',
        'libsecaudiocoreutils',
        'libsecnativefeature',
        'libsecure_storage',
        'vendor.qti.hardware.fm@1.0',
        'vendor.samsung.hardware.radio.bridge@2.0',
        'vendor.samsung.hardware.security.securestorage@3.0',
    ): lib_fixup_vendor_suffix,
}


def patch_bytes(
    ctx: BlobFixupCtx,
    file: File,
    file_path: str,
    patches: list[tuple[int, str, int, str]],
    *args,
    **kwargs,
):
    # Each patch is (check offset, expected hex, write offset, new hex). A patch
    # is only applied while the original bytes are still in place.
    with open(file_path, 'rb+') as f:
        for check_offset, expected, write_offset, new in patches:
            expected_bytes = bytes.fromhex(expected)
            f.seek(check_offset)
            if f.read(len(expected_bytes)) != expected_bytes:
                continue
            f.seek(write_offset)
            f.write(bytes.fromhex(new))


def delete_rc_block(
    ctx: BlobFixupCtx,
    file: File,
    file_path: str,
    *args,
    **kwargs,
):
    # Same as sed '/on property:vts.native_server.on=\*/,/setprop/d'
    with open(file_path, 'r', newline='', encoding='utf-8') as f:
        lines = f.readlines()
    out, deleting = [], False
    for line in lines:
        if not deleting and 'on property:vts.native_server.on=*' in line:
            deleting = True
        if deleting:
            if 'setprop' in line and 'on property:vts.native_server.on=*' not in line:
                deleting = False
            continue
        out.append(line)
    with open(file_path, 'w', newline='', encoding='utf-8') as f:
        f.writelines(out)


def extract_ac4_tables(
    ctx: BlobFixupCtx,
    file: File,
    file_path: str,
    *args,
    **kwargs,
):
    with open(file_path, 'rb') as f:
        lib = f.read()
    if hashlib.sha1(lib).hexdigest() != '64f4b2e7bfb31c6213c40b1f19800e92f244ef5e':
        raise ValueError(f'{file.dst}: unexpected libstagefright.so')
    key = lib[0x6D720:0x6D820]
    tables = b''.join(
        bytes(key[i] ^ lib[offset + i] ^ key[(k + i) & 0xFF] for i in range(size))
        for offset, size, k in ((0x6D820, 256, 0), (0x6DC70, 84, 4), (0x6D920, 84, 8))
    )
    with open(file_path, 'wb') as f:
        f.write(tables)


def fix_depth_mount_angle(
    ctx: BlobFixupCtx,
    file: File,
    file_path: str,
    *args,
    **kwargs,
):
    with open(file_path, 'r', newline='', encoding='utf-8') as f:
        data = f.read()
    data = re.sub(
        r'(<SensorName>s5k5e9yx</SensorName>.*?</CameraModuleConfig>)',
        lambda m: m.group(1).replace(
            '<MountAngle>270</MountAngle>', '<MountAngle>90</MountAngle>'
        ),
        data,
        flags=re.DOTALL,
    )
    with open(file_path, 'w', newline='', encoding='utf-8') as f:
        f.write(data)


def scale_exposure_table(
    ctx: BlobFixupCtx,
    file: File,
    file_path: str,
    src_soname: str,
    *args,
    **kwargs,
):
    # A copy of an imx576 chromatix 3A library for sensor mode 1, whose line
    # is 4400 pixels instead of the 6320 the tuning was made for: rename its
    # SONAME to the copy's file name, and scale the line counts of the AEC
    # exposure table (valid count at 0xcc04, then (gain Q8, lines) pairs from
    # 0xcc10, starting at gain 1.0x) by 6320/4400, so every exposure index
    # keeps its exposure time.
    with open(file_path, 'rb') as f:
        data = bytearray(f.read())
    old = src_soname.encode() + b'\0'
    new = path.basename(file_path).encode()
    if data.count(old) != 1 or len(new) >= len(old):
        return
    offset = data.find(old)
    data[offset:offset + len(old)] = new.ljust(len(old), b'\0')
    table = 0xcc10
    if int.from_bytes(data[table:table + 4], 'little') != 256:
        return
    for entry in range(table, table + 8 * 600, 8):
        gain = int.from_bytes(data[entry:entry + 4], 'little')
        lines = int.from_bytes(data[entry + 4:entry + 8], 'little')
        if not (256 <= gain < 200000 and 0 < lines < 200000):
            break
        lines = min(65535, round(lines * 6320 / 4400))
        data[entry + 4:entry + 8] = lines.to_bytes(4, 'little')
    with open(file_path, 'wb') as f:
        f.write(data)


def extend_exposure_table(
    ctx: BlobFixupCtx,
    file: File,
    file_path: str,
    max_lines: int,
    *args,
    **kwargs,
):
    with open(file_path, 'rb') as f:
        data = bytearray(f.read())
    table = 0xcc10
    count = int.from_bytes(data[0xcc04:0xcc08], 'little')
    if int.from_bytes(data[table:table + 4], 'little') != 256 or not 0 < count < 400:
        return
    last = table + 8 * (count - 1)
    gain = data[last:last + 4]
    lines = int.from_bytes(data[last + 4:last + 8], 'little')
    while round(lines * 1.03) <= max_lines and count < 420:
        lines = round(lines * 1.03)
        entry = table + 8 * count
        data[entry:entry + 8] = gain + lines.to_bytes(4, 'little')
        count += 1
    data[0xcc04:0xcc08] = count.to_bytes(4, 'little')
    data[0xcc0c:0xcc0e] = count.to_bytes(2, 'little')
    with open(file_path, 'wb') as f:
        f.write(data)


# 60 fps: make the binned 16:9 mode (res 1, 2832x1592) of the main and
# front IMX576 a 60 fps mode with the clocking of the high speed modes:
# VT clock divider 0x0303 4 -> 2, line length 6320 -> 4400, frame length
# 2177 -> 3128, 0x3f80/1 as res 5/6; mode table entry: line/frame length,
# op pixel clock 480 -> 540 MHz (one VFE; more splits the sensor over both
# and per-request preview outputs fail), max fps 30 -> 60.
IMX576_60FPS_PATCHES = [
    (0x600ac, '42031800', 0x600ae, '1100'),
    (0x600b4, '4303b000', 0x600b6, '3000'),
    (0x600bc, '40030800', 0x600be, '0c00'),
    (0x600c4, '41038100', 0x600c6, '3800'),
    (0x601c4, '03030400', 0x601c6, '0200'),
    (0x6022c, '803f0200', 0x6022e, '0300'),
    (0x60234, '813f3000', 0x60236, 'e800'),
    (0xac488, '100b3806b01881080000000000389c1c'
              '02000100000000000000000000001e40'
              '0000000000003e40',
     0xac488, '100b38063011380c0000000000bf2f20'
              '02000100000000000000000000001e40'
              '0000000000004e40'),
]  # fmt: skip


blob_fixups: blob_fixups_user_type = {
    # ro.control_privapp_permissions is enforce, so everything the patched
    # imsservice requests has to be allowed here.
    'system/etc/permissions/privapp-permissions-com.sec.imsservice.xml': blob_fixup()
        .regex_replace(
            r'(ACCESS_IMS_CALL_SERVICE"/>\n)',
            r'\1        <permission name="android.permission.BIND_IMS_SERVICE"/>\n'
            r'        <permission name="android.permission.INTERACT_ACROSS_USERS_FULL"/>\n',
        )
        .regex_replace(
            r'(MONITOR_DEFAULT_SMS_PACKAGE"/>\n)',
            r'\1        <permission name="android.permission.WRITE_SETTINGS"/>\n',
        ),
    'vendor/lib64/libgps.utils.so': blob_fixup()
        .add_needed('libprocessgroup_shim.so'),
    'vendor/etc/dolby/ac4_tables.bin': blob_fixup()
        .call(extract_ac4_tables),
    'vendor/lib/libstagefright_soft_ac4dec_dolby.so': blob_fixup()
        .replace_needed('libstagefright_omx_vendor.so', 'libstagefright_omx.so')
        .fix_soname(),
    'vendor/lib/libstagefright_soft_ddpdec.so': blob_fixup()
        .replace_needed('libstagefright_omx_vendor.so', 'libstagefright_omx.so'),
    # Uses no C++ runtime symbols; libstdc++ is not available to vendor
    'vendor/lib/libdualcam_refocus.so': blob_fixup()
        .remove_needed('libstdc++.so'),
    # Remove triggers setting vendor.vts.native_server.on
    'vendor/etc/init/init.vendor.rilcommon.rc': blob_fixup()
        .call(delete_rc_block),
    # A license comment comes before the XML declaration; xmllint fails the
    # build on that.
    'vendor/etc/data/dsi_config.xml': blob_fixup()
        .fix_xml(),
    'vendor/etc/data/netmgr_config.xml': blob_fixup()
        .fix_xml()
        .regex_replace(
            '(?s)(<listitem name = "Starlord">(?:(?!</listitem>).)*?\\n)(      <data name="tc_ul_baserate")',
            '\\g<1>      <data name="rtm_rmnet_data_enabled" type="int"> 1 </data>\\n\\g<2>',
        )
        .regex_replace(
            '(?s)(<listitem name = "Starlord">(?:(?!</listitem>).)*?<data name="dataformat_ul_data_aggregation_protocol" type="int"> )7( </data>)',
            '\\g<1>5\\g<2>',
        ),
    'vendor/etc/init/wifi.rc': blob_fixup()
        .regex_replace('(?ms)^service wpa_supplicant .*?\\n\\n', ''),
    # radio::sec::signalLevelInfosChanged() logs an error on every signal level
    # update while no Samsung radio indication client is registered, which is
    # always the case on AOSP. Drop the log call:
    # bl __android_log_buf_print (8e 33 00 94) -> nop.
    'vendor/lib64/libril.so': blob_fixup()
        .call(patch_bytes, [(0x6b380, 'e1071f32e403082a8e330094', 0x6b388, '1f2003d5')]),
    # vendor_qti_diag is a Samsung/QTI config.fs AID that this build does not
    # define; init rejects the whole service over an unknown group.
    'vendor/etc/init/android.hardware.gnss@2.0-service-qti.rc': blob_fixup()
        .regex_replace(' vendor_qti_diag', ''),
    # Samsung framework classes, the precise data connection action and the
    # API of the imported imsservice; see the patches for each change.
    'system/framework/imsmanager.jar': blob_fixup()
        .apktool_patch('blob-patches/imsmanager'),
    # Android 12+ stand-ins for Samsung framework methods (compat/src) and the
    # IWLAN data call on the eris tunnel; see the patches for each change.
    'system/priv-app/EpdgService/EpdgService.apk': blob_fixup()
        .apktool_patch('blob-patches/EpdgService'),
    # AOSP compat (samsung-ims-patches), carrier data, Ut, SMS over IMS
    # (bridge/src); see the patches for each change.
    'system/priv-app/imsservice/imsservice.apk': blob_fixup()
        .apktool_patch('blob-patches/imsservice'),
    # utf8_length() was removed from libutils in Android 11.
    # CallSession::StartAllMediaForUAS() leaves the audio of an answered VoWiFi
    # call (AP voice engine, SAE) to Samsung's phone app, which starts it
    # through changeAudioPath(); AOSP never calls that, so incoming VoWiFi calls
    # had no audio. Start it on answer like outgoing calls:
    # b.ne (41 25 00 54) -> nop.
    'system/lib64/libsec-ims.so': blob_fixup()
        .add_needed('libsecims_shim.so')
        .call(patch_bytes, [(0x3efccc, '682a50b91f05007141250054', 0x3efcd4, '1f2003d5')]),
    # VoWiFi audio engine (sveservice). Links libsurfaceflinger, which no longer
    # exists, for nothing it uses.
    'system/lib64/libsvejni.so': blob_fixup()
        .remove_needed('libsurfaceflinger.so'),
    # Camera::connect() and Surface::isValid() changed in Android 11/12.
    # CControlManager::SetDeviceOrientInfo() indexes a four entry table with its
    # orientation argument, which Samsung's own phone app passes as a 0-3 index.
    # AOSP's VideoProvider.onSetDeviceOrientation() hands out degrees instead, so
    # the first orientation of a video call read 90 entries past the table and
    # killed sveservice, leaving the call without preview or camera controls.
    # Convert degrees in place over the function's debug print, which only runs
    # at debug priority 2 and up:
    #   cmp w21, #4 ; b.lo out ; mov w8, #90 ; udiv w21, w21, w8 ;
    #   and w21, w21, #3 ; b out
    'system/lib64/libsamsung_videoengine_9_0.so': blob_fixup()
        .add_needed('libsve_shim.so')
        .call(patch_bytes, [(
            0x5db00, '586901941f0800710b03005463fefff024feffd063e01291',
            0x5db00, 'bf12007123030054480b8052b50ac81ab506001215000014',
        ), (
            # AOSP's dialer has no way to tell the engine the video size, so
            # StartPreview() falls back to 240x320 and the preview is a
            # thumbnail stretched over the screen. Capture the largest 4:3
            # size the front camera offers instead.
            0x47c64, 'f70f1c3218288052',
            0x47c64, '17788052' '18a08052',
        ), (
            0x47cd4, 'f70f1c3218288052',
            0x47cd4, '17788052' '18a08052',
        ), (
            # The engine and AOSP's dialer both rotate the local preview, so
            # in landscape the two corrections cancel into an upside down
            # picture. Swap 90 and 270 on the way into CLocalRender so only
            # the dialer's rotation survives; portrait is already right.
            # The thunk lives in the debug block the orientation patch above
            # made unreachable.
            0x5db18, '84602691e0030091e1031732e223003205bd8052'
                     'f8230032f90300918571ff9728c3208b0903004b',
            0x5db18, '3f680171a00000543f380471a0000054f503012a'
                     '434c0014d5218052414c0014550b80523f4c0014',
        ), (
            0x70c34, 'f503012a',
            0x70c34, 'b9b3ff17',
        ), (
            # Lock CVideoCapture::setCamOrientation() and
            # CRemoteUser::SetDeviceOrientInfo() to 0 so the engine never
            # software-rotates, letterboxes, or flips the captured/sent camera
            # frames or incoming remote video when the phone tilts.
            0x3c6d8, 'f303022af503012a',
            0x3c6d8, 'f3031f2af5031f2a',
        ), (
            0x781b0, 'f303012a',
            0x781b0, 'f3031f2a',
        ), (
            # CVideoCapture::setStartParam() locks preview-frame-rate and
            # preview-fps-range to a fixed [fps, fps] (e.g. [15, 15]), which
            # caps exposure time on the front camera and forces VT_VGA special
            # mode in libmmcamera2_sensor_modules.so. Skip both calls so the
            # camera keeps its default [7, 30] auto-exposure FPS range.
            0x40758, 'e06300913ddf0194dfb2047180020054',
            0x4075c, '16000014',
        )]),
    # Android 14's RefBase aborts on its stack-allocated objects; use the
    # Android 13 libutils.
    'vendor/bin/pm-service': blob_fixup()
        .add_needed('libutils-v33.so'),
    # DT_NEEDED contains unused libbinder.so, which is absent from the vendor
    # namespace.
    'vendor/bin/hw/android.hardware.drm@1.2-service.widevine': blob_fixup()
        .remove_needed('libbinder.so'),
    # The mainline kernel has neither /dev/qseecom nor /dev/ion.
    'vendor/lib/liboemcrypto.so': blob_fixup()
        .replace_needed('libQSEEComAPI.so', 'libQSEEComWidevine.so')
        .replace_needed('libcpion.so', 'libcpion_widevine.so'),
    # It links the factory self-test library of every fingerprint sensor vendor;
    # only the Egis one exists here, so libfp_sensortest_shim stands in for the
    # Goodix, Qualcomm and Synaptics ones.
    'vendor/lib64/libbauthserver.so': blob_fixup()
        .remove_needed('libgf_in_system_lib.so')
        .remove_needed('libqfp_sensortest.so')
        .remove_needed('libsynaFpSensorTestNwd.so')
        .add_needed('libfp_sensortest_shim.so'),
    'vendor/lib64/libbauthtzcommon.so': blob_fixup()
        .replace_needed('libQSEEComAPI.so', 'libQSEEComFingerprint.so'),
    'vendor/lib64/libsensorlistener.so': blob_fixup()
        .add_needed('libshim_sensorndkbridge.so'),
    # libvdis_core allocates with the ION ABI of the 4.4 kernel, which 4.19
    # rejects. Its ION imports are renamed to the dma-buf versions in
    # libshim_vdis_ion: same-name overrides would lose to libion, which
    # libuniplugin loads first.
    (
        'vendor/lib/libvdis_core.so',
        'vendor/lib64/libvdis_core.so',
    ): blob_fixup()
        .binary_regex_replace(b'\x00ion_alloc\x00', b'\x00vds_alloc\x00')
        .binary_regex_replace(b'\x00ion_share\x00', b'\x00vds_share\x00')
        .binary_regex_replace(b'\x00ion_free\x00', b'\x00vds_free\x00')
        .binary_regex_replace(b'\x00ion_sync_fd\x00', b'\x00vds_sync_fd\x00')
        .binary_regex_replace(b'\x00ioctl\x00', b'\x00vdsio\x00')
        .add_needed('libshim_sensorndkbridge.so')
        .add_needed('libshim_vdis_ion.so'),
    # Parcel::print(TextOutput&), removed in Android 14; libsve_shim provides it.
    'system/lib64/libsveservice.so': blob_fixup()
        .add_needed('libsve_shim.so'),
    'system/lib64/libSRTP.so': blob_fixup()
        .call(patch_bytes, [(
            0x11dd4, '00288052',
            0x11dd4, '00808052',
        ), (
            0x11e54, '01288052',
            0x11e54, '01808052',
        )]),
    # Android 13's BoringSSL renamed the lh_* hash table functions to
    # OPENSSL_lh_*; liberis_shim provides the old names. BoringSSL's X509 also
    # no longer points to its X509_CINF: the fields are in the X509 itself.
    # openssl_x509_load() read x509->cert_info->version, ->key, ->validity and
    # ->signature through pointers and crashed eris (SIGSEGV at address 0x2, the
    # version) on the first certificate it loaded. Use the offsets of
    # X509_get_version() (a byte at +0), X509_get_X509_PUBKEY() (+0x80),
    # X509_get0_notBefore() (+0x40), X509_get0_notAfter() (+0x58) and
    # X509_get0_tbs_sigalg() (+0x20) instead; the calls to ASN1_INTEGER_get()
    # for the version become nop.
    'system/lib64/liberis_strongswan.so': blob_fixup()
        .add_needed('liberis_shim.so')
        .call(patch_bytes, [
            (0x8f188, '000140f9', 0x8f188, 'e00308aa'),
            (0x86724, '000140f9', 0x86724, 'e00308aa'),
            (
                0x8e5ec, '080040f9000140f93bcb0094',
                0x8e5ec, '08004039e00308aa1f2003d5',
            ),
            (
                0x8e600, '080140f9000140f936cb0094',
                0x8e600, '08014039e00308aa1f2003d5',
            ),
            (
                0x8e61c, '080140f9',
                0x8e61c, '08014039',
            ),
            (
                0x8e624, '000140f9',
                0x8e624, 'e00308aa',
            ),
            (
                0x8e62c, '2dcb0094',
                0x8e62c, '1f2003d5',
            ),
            (
                0x8e6dc, '080140f9',
                0x8e6dc, '08010291',
            ),
            (
                0x8e6e8, '041940f9',
                0x8e6e8, 'e40308aa',
            ),
            (
                0x8e774, '080140f9001940f9',
                0x8e774, '08010291e00308aa',
            ),
            (
                0x8e828, '080140f9081140f9000140f9',
                0x8e828, '080101911f2003d5e00308aa',
            ),
            (
                0x8e840, '080140f9081140f9000540f9',
                0x8e840, '086101911f2003d5e00308aa',
            ),
            (
                0x8e888, '080140f9',
                0x8e888, '08810091',
            ),
            (
                0x8e894, '000940f9',
                0x8e894, 'e00308aa',
            ),
        ]),
    # Q blob importing strdup8to16(), removed from libcutils in Android 11.
    # libcutils_shim provides it.
    'system/bin/multiclientd': blob_fixup()
        .add_needed('libcutils_shim.so'),
    # strdup8to16() was removed from libcutils in Android 11; libcutils_shim
    # provides it.
    # The RIL publishes the SIM slot of the ongoing call as ril.dds.call.slotid,
    # a radio_prop that vendor processes may not read. Rename it (same length)
    # so the audio HIDL impl can use it to select the SIM 2 voice session.
    (
        'vendor/lib64/libsec-ril.so',
        'vendor/lib64/libsec-ril-dsds.so',
    ): blob_fixup()
        .add_needed('libcutils_shim.so')
        .binary_regex_replace(b'ril.dds.call.slotid', b'vendor.calls.slotid'),
    # At 240 fps the backend picks imx576's res 5 tuning only for Samsung's
    # SLOW_MOTION special mode, which only Samsung's camera app sets. Without
    # it the preview 3A runs and lengthens exposure, dropping the frame rate.
    # Add a default res 5 entry using the slow-motion 3A.
    # Res 1 (60 fps) has a shorter line than its 3A tuning was made for, so
    # the exposure tables stopped at 11.6 ms instead of 1/60 s. Point it at
    # copies with scaled tables (scale_exposure_table).
    'vendor/etc/camera/imx576_e24qs_chromatix.xml': blob_fixup()
        .patch_file('camera/tools/chromatix/imx576_e24qs_chromatix'),
    # The front imx576 has no res 5 entry and no slow-motion 3A. Its sensor
    # module adds front dimension flags to every session's special mode mask,
    # so add a res 5 entry with them, using the main camera's slow-motion 3A.
    'vendor/etc/camera/imx576_d24qs_chromatix.xml': blob_fixup()
        .patch_file('camera/tools/chromatix/imx576_d24qs_chromatix'),
    'vendor/lib/libchromatix_imx576_e24qs_zsl_preview_3a.so': blob_fixup()
        .call(extend_exposure_table, 9000),
    'vendor/lib/libchromatix_s5k4hayx_a08ql_zsl_preview_3a.so': blob_fixup()
        .call(extend_exposure_table, 10000),
    'vendor/lib/libchromatix_s5k3m3_c13ql_zsl_preview_3a.so': blob_fixup()
        .call(extend_exposure_table, 13500),
    'vendor/lib/libchromatix_imx576_e24qs_60_preview_3a.so': blob_fixup()
        .call(scale_exposure_table, 'libchromatix_imx576_e24qs_4k_preview_3a.so'),
    'vendor/lib/libchromatix_imx576_e24qs_60_video_3a.so': blob_fixup()
        .call(scale_exposure_table, 'libchromatix_imx576_e24qs_4k_video_3a.so'),
    'vendor/lib/libchromatix_imx576_d24qs_60_preview_3a.so': blob_fixup()
        .call(scale_exposure_table, 'libchromatix_imx576_d24qs_zsl_preview_3a.so'),
    'vendor/lib/libchromatix_imx576_d24qs_60_video_3a.so': blob_fixup()
        .call(scale_exposure_table, 'libchromatix_imx576_d24qs_default_video_3a.so'),
    # The depth sensor (s5k5e9yx) is mounted like the other rear modules, but is
    # configured with MountAngle 270 (Samsung only uses it for depth data).
    # Exposed as camera 4 it renders upside down.
    'vendor/etc/camera/camera_config.xml': blob_fixup()
        .call(fix_depth_mount_angle),
    # The sensor sub-module reports ISO as
    #   100 * analog_gain * digital_gain / iso100_gain
    # but Samsung's sensor path never fills digital_gain, so it holds garbage
    # and android.sensor.sensitivity comes out as INT32_MIN. Drop that multiply:
    # vmul.f32 s0, s0, s4 -> nop.w at 0x63ad8.
    # Also: the mode picker had no check enabled for the regular preview/video
    # use case (12), so the lowest mode (30 fps) always won. Enable its fps
    # check (table at 0x287f0, check x use case) so [60,60] gets the 60 fps
    # mode below.
    'vendor/lib/libmmcamera2_sensor_modules.so': blob_fixup()
        .call(patch_bytes, [
            (0x63ad4, '21ee000a20ee020a80ee030abdeec00a', 0x63ad8, 'aff30080'),
            (0x287f0, '01000000000000000000000001000000000000000000000001000000'
                      '000000000100000000000000000000000000000000000000',
             0x28820, '01000000'),
        ]),
    # CAM_STREAM_TYPE_CALLBACK (5) is routed to the CAM_STREAM_TYPE_SNAPSHOT (3)
    # branch in cpp_module_extract_chromatix() and
    # cpp_module_util_update_chromatix_pointer(), so Camera1 preview callbacks
    # (such as SVE's ViLTE capture) get CPPSnapshot / CPPSnapshotLLS (heavy
    # wavelet smoothing + clamped sharpening) instead of CPPPreview. Map
    # CAM_STREAM_TYPE_CALLBACK to the CAM_STREAM_TYPE_PREVIEW branch instead.
    'vendor/lib/libmmcamera2_cpp_module.so': blob_fixup()
        .call(patch_bytes, [
            (0x21b66, '0415041919190400', 0x21b68, '15'),
            (0x2c954, '525e0559055e5e5e', 0x2c958, '52'),
        ]),
    'vendor/lib/libmmcamera_imx576.so': blob_fixup()
        .call(patch_bytes, IMX576_60FPS_PATCHES),
    # Front high speed modes as on the main camera:
    # - res 5 (720p240) runs at lower VT/op PLL multipliers (0x143/0x13c)
    #   and frame length 1107, about 221.5 fps; the HAL times a batch's
    #   frames at 240, so the video stuttered. Use the main camera's
    #   0x15d/0x157 and 1104.
    # - res 6 is 1280x720 at 120 fps, a crop of the binned area the main
    #   camera's 1920x1080 res 6 reads. Take its crop (0x0408-0x040f),
    #   output size (0x034c-0x034f) and table entry size: 1080p120.
    'vendor/lib/libmmcamera_imx576_front.so': blob_fixup()
        .call(patch_bytes, IMX576_60FPS_PATCHES + [
            (0x77804, '41035300', 0x77806, '5000'),
            (0x7791c, '07034300', 0x7791e, '5d00'),
            (0x7793c, '0f033c00', 0x7793e, '5700'),
            (0x7d66c, '08040300', 0x7d66e, '0100'),
            (0x7d674, '09042000', 0x7d676, 'e000'),
            (0x7d684, '0b04be00', 0x7d686, '0a00'),
            (0x7d68c, '0c040500', 0x7d68e, '0700'),
            (0x7d694, '0d040000', 0x7d696, '8000'),
            (0x7d69c, '0e040200', 0x7d69e, '0400'),
            (0x7d6a4, '0f04d000', 0x7d6a6, '3800'),
            (0x7d6ac, '4c030500', 0x7d6ae, '0700'),
            (0x7d6b4, '4d030000', 0x7d6b6, '8000'),
            (0x7d6bc, '4e030200', 0x7d6be, '0400'),
            (0x7d6c4, '4f03d000', 0x7d6c6, '3800'),
            (0xac668, '0005d002', 0xac668, '80073804'),
        ]),
}  # fmt: skip

module = ExtractUtilsModule(
    'a9y18qlte',
    'samsung',
    blob_fixups=blob_fixups,
    lib_fixups=lib_fixups,
    namespace_imports=namespace_imports,
)

if __name__ == '__main__':
    utils = ExtractUtils.device(module)
    utils.run()
