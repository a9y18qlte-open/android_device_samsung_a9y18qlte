/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "CamPrvdr"

#include "CameraProvider.h"

#include <CameraDevice.h>
#include <convert.h>
#include <system/camera_metadata.h>
#include <system/graphics.h>
#include <utils/Trace.h>

#include <algorithm>
#include <regex>
#include <set>

namespace android {
namespace hardware {
namespace camera {
namespace provider {
namespace implementation {

using ::aidl::android::hardware::camera::common::CameraMetadataType;
using ::aidl::android::hardware::camera::common::Status;
using ::aidl::android::hardware::camera::device::Stream;
using ::aidl::android::hardware::camera::device::StreamConfiguration;
using ::aidl::android::hardware::camera::device::StreamConfigurationMode;
using ::aidl::android::hardware::camera::device::StreamType;
using ::aidl::android::hardware::camera::common::TorchModeStatus;
using ::aidl::android::hardware::camera::common::VendorTag;
using ::android::hardware::camera::common::helper::VendorTagDescriptor;
using ::android::hardware::camera::device::implementation::CameraDevice;
using ::android::hardware::camera::device::implementation::fromStatus;

namespace {
// "device@<version>/internal/<id>"
const std::regex kDeviceNameRE("device@([0-9]+\\.[0-9]+)/internal/(.+)");
const int kMaxCameraDeviceNameLen = 128;
const int kMaxCameraIdLen = 16;

bool matchDeviceName(const std::string& deviceName, std::string* deviceVersion,
                     std::string* cameraId) {
    std::string deviceNameStd(deviceName.c_str());
    std::smatch sm;
    if (std::regex_match(deviceNameStd, sm, kDeviceNameRE)) {
        if (deviceVersion != nullptr) {
            *deviceVersion = sm[1];
        }
        if (cameraId != nullptr) {
            *cameraId = sm[2];
        }
        return true;
    }
    return false;
}

/*
 * Concurrent streaming (source.android.com/docs/core/camera/concurrent-streaming):
 * every camera of an advertised combination supports these streams while the
 * others stream too, where s720p and s1440p are 1280x720 and 1920x1440, or the
 * largest output size of the format if that is smaller:
 *   YUV / PRIV / JPEG s1440p
 *   YUV / PRIV s720p + JPEG s1440p
 *   YUV / PRIV s720p + YUV / PRIV s1440p
 */
using Size = std::pair<int32_t, int32_t>;
const Size kS720p = {1280, 720};
const Size kS1440p = {1920, 1440};
const int kMaxResourceCost = 100;

int64_t area(const Size& size) {
    return static_cast<int64_t>(size.first) * size.second;
}

bool hasCapability(const camera_metadata_t* meta, uint8_t capability) {
    camera_metadata_ro_entry_t entry;
    if (find_camera_metadata_ro_entry(meta, ANDROID_REQUEST_AVAILABLE_CAPABILITIES, &entry) != 0) {
        return false;
    }
    return std::find(entry.data.u8, entry.data.u8 + entry.count, capability) !=
           entry.data.u8 + entry.count;
}

std::set<Size> getOutputSizes(const camera_metadata_t* meta, int32_t format) {
    std::set<Size> sizes;
    camera_metadata_ro_entry_t entry;
    if (find_camera_metadata_ro_entry(meta, ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS,
                                      &entry) != 0) {
        return sizes;
    }
    // (format, width, height, input) quadruples
    for (size_t i = 0; i + 3 < entry.count; i += 4) {
        if (entry.data.i32[i] == format &&
            entry.data.i32[i + 3] == ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT) {
            sizes.emplace(entry.data.i32[i + 1], entry.data.i32[i + 2]);
        }
    }
    return sizes;
}

Size getMaxSize(const std::set<Size>& sizes) {
    Size max = {0, 0};
    for (const auto& size : sizes) {
        if (area(size) > area(max)) {
            max = size;
        }
    }
    return max;
}

// As the reference implementation (the emulated camera provider) does: a format
// with sizes of s1440p or more lists 1440p and 720p, else one of 720p or more
// lists 720p.
bool supportsGuaranteedSizes(const std::set<Size>& sizes) {
    if (sizes.empty()) {
        return false;
    }
    Size max = getMaxSize(sizes);
    if (area(max) >= area(kS1440p)) {
        return sizes.count(kS1440p) && sizes.count(kS720p);
    }
    return area(max) < area(kS720p) || sizes.count(kS720p);
}

bool supportsConcurrentStreams(const camera_metadata_t* meta) {
    return hasCapability(meta, ANDROID_REQUEST_AVAILABLE_CAPABILITIES_BACKWARD_COMPATIBLE) &&
           supportsGuaranteedSizes(getOutputSizes(meta, HAL_PIXEL_FORMAT_YCBCR_420_888)) &&
           supportsGuaranteedSizes(getOutputSizes(meta, HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED)) &&
           supportsGuaranteedSizes(getOutputSizes(meta, HAL_PIXEL_FORMAT_BLOB));
}

bool conflicts(const camera_info& info, const std::string& cameraId) {
    for (size_t i = 0; i < info.conflicting_devices_length; i++) {
        if (cameraId == info.conflicting_devices[i]) {
            return true;
        }
    }
    return false;
}

enum class StreamKind { YUV_OR_PRIV, JPEG, OTHER };

StreamKind getStreamKind(const Stream& stream) {
    int32_t format = static_cast<int32_t>(stream.format);
    if (format == HAL_PIXEL_FORMAT_YCBCR_420_888 ||
        format == HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED) {
        return StreamKind::YUV_OR_PRIV;
    }
    int32_t dataSpace = static_cast<int32_t>(stream.dataSpace);
    if (format == HAL_PIXEL_FORMAT_BLOB &&
        (dataSpace == HAL_DATASPACE_V0_JFIF || dataSpace == HAL_DATASPACE_JFIF)) {
        return StreamKind::JPEG;
    }
    return StreamKind::OTHER;
}

// Whether the stream is an output size of its format of at most s720p or s1440p.
bool fitsSize(const camera_metadata_t* meta, const Stream& stream, const Size& bound) {
    std::set<Size> sizes = getOutputSizes(meta, static_cast<int32_t>(stream.format));
    Size size = {stream.width, stream.height};
    if (!sizes.count(size)) {
        return false;
    }
    Size max = getMaxSize(sizes);
    const Size& limit = area(max) < area(bound) ? max : bound;
    return size.first <= limit.first && size.second <= limit.second;
}

bool isGuaranteedCombination(const camera_metadata_t* meta, const StreamConfiguration& config) {
    if (config.operationMode != StreamConfigurationMode::NORMAL_MODE ||
        config.streams.empty() || config.streams.size() > 2) {
        return false;
    }
    for (const auto& stream : config.streams) {
        if (stream.streamType != StreamType::OUTPUT || !stream.physicalCameraId.empty() ||
            getStreamKind(stream) == StreamKind::OTHER) {
            return false;
        }
    }

    if (config.streams.size() == 1) {
        return fitsSize(meta, config.streams[0], kS1440p);
    }

    // The first target is a YUV or PRIV stream of s720p, the second a JPEG, YUV or
    // PRIV stream of s1440p, in either order.
    const Stream& a = config.streams[0];
    const Stream& b = config.streams[1];
    auto fits = [&](const Stream& small, const Stream& large) {
        return getStreamKind(small) == StreamKind::YUV_OR_PRIV && fitsSize(meta, small, kS720p) &&
               fitsSize(meta, large, kS1440p);
    };
    return fits(a, b) || fits(b, a);
}

}  // anonymous namespace

void CameraProvider::addDeviceNames(int camera_id, CameraDeviceStatus status, bool cam_new) {
    char cameraId[kMaxCameraIdLen];
    snprintf(cameraId, sizeof(cameraId), "%d", camera_id);
    std::string cameraIdStr(cameraId);

    mCameraIds.add(cameraIdStr);

    // initialize mCameraDeviceNames
    int deviceVersion = mModule->getDeviceVersion(camera_id);
    auto deviceNamePair = std::make_pair(cameraIdStr, getAidlDeviceName(cameraIdStr));
    mCameraDeviceNames.add(deviceNamePair);
    if (cam_new) {
        mCallbacks->cameraDeviceStatusChange(deviceNamePair.second, status);
    }
}

void CameraProvider::removeDeviceNames(int camera_id) {
    std::string cameraIdStr = std::to_string(camera_id);

    mCameraIds.remove(cameraIdStr);

    int deviceVersion = mModule->getDeviceVersion(camera_id);
    auto deviceNamePair = std::make_pair(cameraIdStr, getAidlDeviceName(cameraIdStr));
    mCameraDeviceNames.remove(deviceNamePair);
    mCallbacks->cameraDeviceStatusChange(deviceNamePair.second, CameraDeviceStatus::NOT_PRESENT);
    mModule->removeCamera(camera_id);
}

/**
 * static callback forwarding methods from HAL to instance
 */
void CameraProvider::sCameraDeviceStatusChange(const struct camera_module_callbacks* callbacks,
                                               int camera_id, int new_status) {
    CameraProvider* cp = const_cast<CameraProvider*>(static_cast<const CameraProvider*>(callbacks));
    if (cp == nullptr) {
        ALOGE("%s: callback ops is null", __FUNCTION__);
        return;
    }

    Mutex::Autolock _l(cp->mCbLock);
    char cameraId[kMaxCameraIdLen];
    snprintf(cameraId, sizeof(cameraId), "%d", camera_id);
    std::string cameraIdStr(cameraId);
    cp->mCameraStatusMap[cameraIdStr] = (camera_device_status_t)new_status;

    if (cp->mCallbacks == nullptr) {
        // For camera connected before mCallbacks is set, the corresponding
        // addDeviceNames() would be called later in setCallbacks().
        return;
    }

    bool found = false;
    CameraDeviceStatus status = (CameraDeviceStatus)new_status;
    for (auto const& deviceNamePair : cp->mCameraDeviceNames) {
        if (cameraIdStr.compare(deviceNamePair.first) == 0) {
            cp->mCallbacks->cameraDeviceStatusChange(deviceNamePair.second, status);
            found = true;
        }
    }

    switch (status) {
        case CameraDeviceStatus::PRESENT:
        case CameraDeviceStatus::ENUMERATING:
            if (!found) {
                cp->addDeviceNames(camera_id, status, true);
            }
            break;
        case CameraDeviceStatus::NOT_PRESENT:
            if (found) {
                cp->removeDeviceNames(camera_id);
            }
    }
}

void CameraProvider::sTorchModeStatusChange(const struct camera_module_callbacks* callbacks,
                                            const char* camera_id, int new_status) {
    CameraProvider* cp = const_cast<CameraProvider*>(static_cast<const CameraProvider*>(callbacks));

    if (cp == nullptr) {
        ALOGE("%s: callback ops is null", __FUNCTION__);
        return;
    }

    Mutex::Autolock _l(cp->mCbLock);
    if (cp->mCallbacks != nullptr) {
        std::string cameraIdStr(camera_id);
        TorchModeStatus status = (TorchModeStatus)new_status;
        for (auto const& deviceNamePair : cp->mCameraDeviceNames) {
            if (cameraIdStr.compare(deviceNamePair.first) == 0) {
                cp->mCallbacks->torchModeStatusChange(deviceNamePair.second, status);
            }
        }
    }
}

std::string CameraProvider::getAidlDeviceName(std::string cameraId) {
    return "device@" + CameraDevice::kDeviceVersion + "/internal/" + cameraId;
}

CameraProvider::CameraProvider()
    : camera_module_callbacks_t({sCameraDeviceStatusChange, sTorchModeStatusChange}) {
    mInitFailed = initialize();
}

CameraProvider::~CameraProvider() {}

bool CameraProvider::initCamera(int id) {
    struct camera_info info;
    auto rc = mModule->getCameraInfo(id, &info);
    if (rc != NO_ERROR) {
        ALOGE("%s: Camera info query failed!", __func__);
        return true;
    }

    if (checkCameraVersion(id, info) != OK) {
        ALOGE("%s: Camera version check failed!", __func__);
        return true;
    }

    char cameraId[kMaxCameraIdLen];
    snprintf(cameraId, sizeof(cameraId), "%d", id);
    std::string cameraIdStr(cameraId);
    mCameraStatusMap[cameraIdStr] = CAMERA_DEVICE_STATUS_PRESENT;

    addDeviceNames(id);

    return false;
}

bool CameraProvider::initialize() {
    camera_module_t* rawModule;
    int err = hw_get_module(SEC_CAMERA_HARDWARE_MODULE_ID, (const hw_module_t**)&rawModule);
    if (err < 0) {
        err = hw_get_module(CAMERA_HARDWARE_MODULE_ID, (const hw_module_t**)&rawModule);
        if (err < 0) {
            ALOGE("Could not load camera HAL module: %d (%s)", err, strerror(-err));
            return true;
        }
    }

    mModule = new SamsungCameraModule(rawModule);
    err = mModule->init();
    if (err != OK) {
        ALOGE("Could not initialize camera HAL module: %d (%s)", err, strerror(-err));
        mModule.clear();
        return true;
    }
    ALOGI("Loaded \"%s\" camera module", mModule->getModuleName());

    // Setup vendor tags here so HAL can setup vendor keys in camera characteristics
    VendorTagDescriptor::clearGlobalVendorTagDescriptor();
    if (!setUpVendorTags()) {
        ALOGE("%s: Vendor tag setup failed, will not be available.", __FUNCTION__);
    }

    // Setup callback now because we are going to try openLegacy next
    err = mModule->setCallbacks(this);
    if (err != OK) {
        ALOGE("Could not set camera module callback: %d (%s)", err, strerror(-err));
        mModule.clear();
        return true;
    }

    mNumberOfLegacyCameras = mModule->getNumberOfCameras();
    for (int i = 0; i < mNumberOfLegacyCameras; i++) {
        if (initCamera(i)) {
            mModule.clear();
            return true;
        }
    }
    std::vector<int> extraIDs = {
#ifdef EXTRA_IDS
            EXTRA_IDS
#endif
    };
    for (int i : extraIDs) {
        if (initCamera(i)) {
            mModule.clear();
            return true;
        } else {
            mNumberOfLegacyCameras++;
            mExtraCameraIds.insert(i);
        }
    }

    return false;  // mInitFailed
}

/**
 * Check that the device HAL version is still in supported.
 */
int CameraProvider::checkCameraVersion(int id, camera_info info) {
    if (mModule == nullptr) {
        return NO_INIT;
    }

    // device_version undefined in CAMERA_MODULE_API_VERSION_1_0,
    // All CAMERA_MODULE_API_VERSION_1_0 devices are backward-compatible
    uint16_t moduleVersion = mModule->getModuleApiVersion();
    if (moduleVersion >= CAMERA_MODULE_API_VERSION_2_0) {
        // Verify the device version is in the supported range
        switch (info.device_version) {
            case CAMERA_DEVICE_API_VERSION_1_0:
            case CAMERA_DEVICE_API_VERSION_3_2:
            case CAMERA_DEVICE_API_VERSION_3_3:
            case CAMERA_DEVICE_API_VERSION_3_4:
            case CAMERA_DEVICE_API_VERSION_3_5:
                // in support
                break;
            case CAMERA_DEVICE_API_VERSION_3_6:
                /**
                 * ICameraDevice@3.5 contains APIs from both
                 * CAMERA_DEVICE_API_VERSION_3_6 and CAMERA_MODULE_API_VERSION_2_5
                 * so we require HALs to uprev both for simplified supported combinations.
                 * HAL can still opt in individual new APIs indepedently.
                 */
                if (moduleVersion < CAMERA_MODULE_API_VERSION_2_5) {
                    ALOGE("%s: Device %d has unsupported version combination:"
                          "HAL version %x and module version %x",
                          __FUNCTION__, id, info.device_version, moduleVersion);
                    return NO_INIT;
                }
                break;
            case CAMERA_DEVICE_API_VERSION_2_0:
            case CAMERA_DEVICE_API_VERSION_2_1:
            case CAMERA_DEVICE_API_VERSION_3_0:
            case CAMERA_DEVICE_API_VERSION_3_1:
                // no longer supported
            default:
                ALOGE("%s: Device %d has HAL version %x, which is not supported", __FUNCTION__, id,
                      info.device_version);
                return NO_INIT;
        }
    }

    return OK;
}

bool CameraProvider::setUpVendorTags() {
    ATRACE_CALL();
    vendor_tag_ops_t vOps = vendor_tag_ops_t();

    // Check if vendor operations have been implemented
    if (!mModule->isVendorTagDefined()) {
        ALOGI("%s: No vendor tags defined for this device.", __FUNCTION__);
        return true;
    }

    mModule->getVendorTagOps(&vOps);

    // Ensure all vendor operations are present
    if (vOps.get_tag_count == nullptr || vOps.get_all_tags == nullptr ||
        vOps.get_section_name == nullptr || vOps.get_tag_name == nullptr ||
        vOps.get_tag_type == nullptr) {
        ALOGE("%s: Vendor tag operations not fully defined. Ignoring definitions.", __FUNCTION__);
        return false;
    }

    // Read all vendor tag definitions into a descriptor
    sp<VendorTagDescriptor> desc;
    status_t res;
    if ((res = VendorTagDescriptor::createDescriptorFromOps(&vOps, /*out*/ desc)) != OK) {
        ALOGE("%s: Could not generate descriptor from vendor tag operations,"
              "received error %s (%d). Camera clients will not be able to use"
              "vendor tags",
              __FUNCTION__, strerror(res), res);
        return false;
    }

    // Set the global descriptor to use with camera metadata
    VendorTagDescriptor::setAsGlobalVendorTagDescriptor(desc);
    const SortedVector<String8>* sectionNames = desc->getAllSectionNames();
    size_t numSections = sectionNames->size();
    std::vector<std::vector<VendorTag>> tagsBySection(numSections);
    int tagCount = desc->getTagCount();
    std::vector<uint32_t> tags(tagCount);
    desc->getTagArray(tags.data());
    for (int i = 0; i < tagCount; i++) {
        VendorTag vt;
        vt.tagId = tags[i];
        vt.tagName = desc->getTagName(tags[i]);
        vt.tagType = (CameraMetadataType)desc->getTagType(tags[i]);
        ssize_t sectionIdx = desc->getSectionIndex(tags[i]);
        tagsBySection[sectionIdx].push_back(vt);
    }
    mVendorTagSections.resize(numSections);
    for (size_t s = 0; s < numSections; s++) {
        mVendorTagSections[s].sectionName = (*sectionNames)[s].c_str();
        mVendorTagSections[s].tags = tagsBySection[s];
    }
    return true;
}

ndk::ScopedAStatus CameraProvider::setCallback(
        const std::shared_ptr<ICameraProviderCallback>& callback) {
    if (callback == nullptr) {
        return fromStatus(Status::ILLEGAL_ARGUMENT);
    }
    Mutex::Autolock _l(mCbLock);
    mCallbacks = callback;
    // Add and report all presenting external cameras.
    for (auto const& statusPair : mCameraStatusMap) {
        int id = std::stoi(statusPair.first);
        auto status = static_cast<CameraDeviceStatus>(statusPair.second);
        if (id >= mNumberOfLegacyCameras && status != CameraDeviceStatus::NOT_PRESENT) {
            addDeviceNames(id, status, true);
        }
    }

    return fromStatus(Status::OK);
}

ndk::ScopedAStatus CameraProvider::getVendorTags(std::vector<VendorTagSection>* _aidl_return) {
    if (_aidl_return == nullptr) {
        return fromStatus(Status::ILLEGAL_ARGUMENT);
    }

    _aidl_return->insert(_aidl_return->end(), mVendorTagSections.begin(), mVendorTagSections.end());
    return fromStatus(Status::OK);
}

ndk::ScopedAStatus CameraProvider::getCameraIdList(std::vector<std::string>* _aidl_return) {
    if (_aidl_return == nullptr) {
        return fromStatus(Status::ILLEGAL_ARGUMENT);
    }

    for (auto const& deviceNamePair : mCameraDeviceNames) {
        if (std::stoi(deviceNamePair.first) >= mNumberOfLegacyCameras &&
                mExtraCameraIds.count(std::stoi(deviceNamePair.first)) == 0) {
            // External camera devices must be reported through the device status change callback,
            // not in this list.
            continue;
        }
        if (mCameraStatusMap[deviceNamePair.first] == CAMERA_DEVICE_STATUS_PRESENT) {
            _aidl_return->push_back(deviceNamePair.second);
        }
    }
    return fromStatus(Status::OK);
}

ndk::ScopedAStatus CameraProvider::getCameraDeviceInterface(
        const std::string& in_cameraDeviceName, std::shared_ptr<ICameraDevice>* _aidl_return) {
    if (_aidl_return == nullptr) {
        return fromStatus(Status::ILLEGAL_ARGUMENT);
    }
    std::string cameraId, deviceVersion;
    bool match = matchDeviceName(in_cameraDeviceName, &deviceVersion, &cameraId);

    if (!match) {
        *_aidl_return = nullptr;
        return fromStatus(Status::ILLEGAL_ARGUMENT);
    }

    ssize_t index = mCameraDeviceNames.indexOf(std::make_pair(cameraId, in_cameraDeviceName));
    if (index == NAME_NOT_FOUND) {  // Either an illegal name or a device version mismatch
        Status status = Status::OK;
        ssize_t idx = mCameraIds.indexOf(cameraId);
        if (idx == NAME_NOT_FOUND) {
            ALOGE("%s: cannot find camera %s!", __FUNCTION__, cameraId.c_str());
            status = Status::ILLEGAL_ARGUMENT;
        } else {  // invalid version
            ALOGE("%s: camera device %s does not support version %s!", __FUNCTION__,
                  cameraId.c_str(), deviceVersion.c_str());
            status = Status::OPERATION_NOT_SUPPORTED;
        }
        return fromStatus(status);
    }

    ALOGV("Constructing camera device");
    std::shared_ptr<CameraDevice> deviceImpl =
            ndk::SharedRefBase::make<CameraDevice>(mModule, cameraId, mCameraDeviceNames);
    if (deviceImpl == nullptr || deviceImpl->isInitFailed()) {
        ALOGE("%s: camera device %s init failed!", __FUNCTION__, cameraId.c_str());
        *_aidl_return = nullptr;
        return fromStatus(Status::INTERNAL_ERROR);
    }

    IF_ALOGV() {
        int interfaceVersion;
        deviceImpl->getInterfaceVersion(&interfaceVersion);
        ALOGV("%s: device interface version: %d", __FUNCTION__, interfaceVersion);
    }

    *_aidl_return = deviceImpl;
    return fromStatus(Status::OK);
}

ndk::ScopedAStatus CameraProvider::notifyDeviceStateChange(int64_t newState) {
    ALOGD("%s: New device state: 0x%" PRIx64, __FUNCTION__, newState);
    uint64_t state = static_cast<uint64_t>(newState);
    mModule->notifyDeviceStateChange(state);
    return fromStatus(Status::OK);
}

bool CameraProvider::getPresentCameraInfo(const std::string& cameraId, camera_info* info) {
    if (mCameraIds.indexOf(cameraId) == NAME_NOT_FOUND) {
        return false;
    }
    int id = std::stoi(cameraId);
    auto status = mCameraStatusMap.find(cameraId);
    if (id >= mNumberOfLegacyCameras || status == mCameraStatusMap.end() ||
        status->second != CAMERA_DEVICE_STATUS_PRESENT) {
        return false;
    }
    return mModule->getCameraInfo(id, info) == NO_ERROR &&
           info->static_camera_characteristics != nullptr;
}

/*
 * Every pair of present cameras that support the guaranteed streams, whose
 * resource costs fit in the camera service's 100 together and that the HAL
 * does not report as conflicting devices.
 */
std::vector<ConcurrentCameraIdCombination> CameraProvider::getConcurrentCameraPairs() {
    std::vector<std::pair<std::string, camera_info>> cameras;
    for (const auto& cameraId : mCameraIds) {
        camera_info info;
        if (getPresentCameraInfo(cameraId, &info) &&
            supportsConcurrentStreams(info.static_camera_characteristics)) {
            cameras.emplace_back(cameraId, info);
        }
    }

    std::vector<ConcurrentCameraIdCombination> pairs;
    for (size_t i = 0; i < cameras.size(); i++) {
        for (size_t j = i + 1; j < cameras.size(); j++) {
            const auto& [idA, infoA] = cameras[i];
            const auto& [idB, infoB] = cameras[j];
            if (infoA.resource_cost + infoB.resource_cost <= kMaxResourceCost &&
                !conflicts(infoA, idB) && !conflicts(infoB, idA)) {
                ConcurrentCameraIdCombination pair;
                pair.combination = {idA, idB};
                pairs.push_back(pair);
            }
        }
    }
    return pairs;
}

ndk::ScopedAStatus CameraProvider::getConcurrentCameraIds(
        std::vector<ConcurrentCameraIdCombination>* _aidl_return) {
    if (_aidl_return == nullptr) {
        return fromStatus(Status::ILLEGAL_ARGUMENT);
    }
    *_aidl_return = getConcurrentCameraPairs();
    return fromStatus(Status::OK);
}

ndk::ScopedAStatus CameraProvider::isConcurrentStreamCombinationSupported(
        const std::vector<CameraIdAndStreamCombination>& in_configs, bool* _aidl_return) {
    if (_aidl_return == nullptr) {
        return fromStatus(Status::ILLEGAL_ARGUMENT);
    }
    *_aidl_return = false;

    // The cameras must be one advertised combination or part of one, and the
    // streams of each a guaranteed combination: the HAL module has no
    // is_stream_combination_supported to ask for more.
    std::set<std::string> cameraIds;
    for (const auto& config : in_configs) {
        camera_info info;
        if (!getPresentCameraInfo(config.cameraId, &info)) {
            ALOGE("%s: camera %s is not present", __FUNCTION__, config.cameraId.c_str());
            return fromStatus(Status::ILLEGAL_ARGUMENT);
        }
        if (!cameraIds.insert(config.cameraId).second) {
            return fromStatus(Status::OK);
        }
        if (!isGuaranteedCombination(info.static_camera_characteristics,
                                     config.streamConfiguration)) {
            return fromStatus(Status::OK);
        }
    }
    for (const auto& pair : getConcurrentCameraPairs()) {
        std::set<std::string> combination(pair.combination.begin(), pair.combination.end());
        if (!cameraIds.empty() && std::includes(combination.begin(), combination.end(),
                                                cameraIds.begin(), cameraIds.end())) {
            *_aidl_return = true;
            break;
        }
    }
    return fromStatus(Status::OK);
}

}  // namespace implementation
}  // namespace provider
}  // namespace camera
}  // namespace hardware
}  // namespace android
