/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "QCamera3Logical"

#include "QCamera3LogicalDevice.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <vector>

#include <unistd.h>

#include <hardware/gralloc.h>
#include <system/graphics.h>
#include <ui/GraphicBufferAllocator.h>
#include <utils/Log.h>

#include "../QCamera2Factory.h"
#include "QCamera3HWI.h"
#include "QCamera3VendorTags.h"

namespace qcamera {

// the physical cameras: ultra wide, main, telephoto
const int QCamera3LogicalDevice::kPhysicalId[LENS_COUNT] = {2, 0, 3};

camera3_device_ops_t QCamera3LogicalDevice::sOps = {
    .initialize                         = QCamera3LogicalDevice::s_initialize,
    .configure_streams                  = QCamera3LogicalDevice::s_configure_streams,
    .register_stream_buffers            = NULL,
    .construct_default_request_settings = QCamera3LogicalDevice::s_construct_default_request_settings,
    .process_capture_request            = QCamera3LogicalDevice::s_process_capture_request,
    .get_metadata_vendor_tag_ops        = NULL,
    .dump                               = QCamera3LogicalDevice::s_dump,
    .flush                              = QCamera3LogicalDevice::s_flush,
    .reserved                           = {0},
};

namespace {

// Sets a metadata entry, adding it when it is not there yet.
void setEntry(camera_metadata_t *m, uint32_t tag, const void *data, size_t count) {
    camera_metadata_entry_t entry;
    if (find_camera_metadata_entry(m, tag, &entry) == 0) {
        update_camera_metadata_entry(m, entry.index, data, count, NULL);
    } else {
        add_camera_metadata_entry(m, tag, data, count);
    }
}

// A copy with room for a few more entries.
camera_metadata_t *cloneWithRoom(const camera_metadata_t *src) {
    camera_metadata_t *m = allocate_camera_metadata(get_camera_metadata_entry_count(src) + 8,
            get_camera_metadata_data_count(src) + 256);
    if (m != NULL && append_camera_metadata(m, src) != 0) {
        free_camera_metadata(m);
        return NULL;
    }
    return m;
}

}  // namespace

QCamera3LogicalDevice::QCamera3LogicalDevice()
    : mFwCallbacks(NULL),
      mNumStreams(0),
      mOperationMode(0),
      mSessionParams(NULL),
      mLastSettings(NULL),
      mPartialResultCount(1),
      mEverConfigured(false),
      mReconfiguring(false),
      mActive(LENS_MAIN),
      mStandby(kNone),
      mStandbyReady(false),
      mStandbyAfSettled(false),
      mStandbyWanted(kNone),
      mWorkerRunning(false),
      mScratchReady(false),
      mWarmStream(kNone) {
    memset(&mDevice, 0, sizeof(mDevice));
    mDevice.common.tag = HARDWARE_DEVICE_TAG;
#ifdef USE_HAL_3_5
    mDevice.common.version = CAMERA_DEVICE_API_VERSION_3_5;
#elif defined(USE_HAL_3_3)
    mDevice.common.version = CAMERA_DEVICE_API_VERSION_3_4;
#else
    mDevice.common.version = CAMERA_DEVICE_API_VERSION_3_3;
#endif
    mDevice.common.close = s_close;
    mDevice.ops = &sOps;
    mDevice.priv = this;
    memset(mFwStreams, 0, sizeof(mFwStreams));
    memset(mLensInfo, 0, sizeof(mLensInfo));
    memset(mScratch, 0, sizeof(mScratch));
    memset(mScratchBusy, 0, sizeof(mScratchBusy));
    for (int i = 0; i < LENS_COUNT; i++) {
        memset(&mChildren[i], 0, sizeof(Child));
        mChildren[i].cb.process_capture_result = s_process_capture_result;
        mChildren[i].cb.notify = s_notify;
        mChildren[i].parent = this;
        mChildren[i].lens = static_cast<Lens>(i);
    }
}

QCamera3LogicalDevice::~QCamera3LogicalDevice() {
    if (mSessionParams != NULL) {
        free_camera_metadata(mSessionParams);
    }
    if (mLastSettings != NULL) {
        free_camera_metadata(mLastSettings);
    }
}

int QCamera3LogicalDevice::open(struct hw_device_t **hw_device) {
    QCamera3LogicalDevice *logical = new QCamera3LogicalDevice();
    logical->loadLensInfo();
    if (!logical->openChild(LENS_MAIN)) {
        delete logical;
        return -ENODEV;
    }
    *hw_device = &logical->mDevice.common;
    ALOGI("opened the logical back camera: wide scale %.2f, tele scale %.2f",
            logical->mLensInfo[LENS_WIDE].scale, logical->mLensInfo[LENS_TELE].scale);
    return 0;
}

void QCamera3LogicalDevice::loadLensInfo() {
    float fov[LENS_COUNT] = {0, 0, 0};
    for (int i = 0; i < LENS_COUNT; i++) {
        struct camera_info info;
        memset(&info, 0, sizeof(info));
        if (QCamera3HardwareInterface::getCamInfo(kPhysicalId[i], &info) != 0 ||
                info.static_camera_characteristics == NULL) {
            ALOGE("no static info for camera %d", kPhysicalId[i]);
            continue;
        }
        const camera_metadata_t *m = info.static_camera_characteristics;
        camera_metadata_ro_entry_t array, focal, size;
        if (find_camera_metadata_ro_entry(m, ANDROID_SENSOR_INFO_ACTIVE_ARRAY_SIZE, &array) != 0 ||
                array.count < 4 ||
                find_camera_metadata_ro_entry(m, ANDROID_LENS_INFO_AVAILABLE_FOCAL_LENGTHS,
                        &focal) != 0 || focal.count < 1 ||
                find_camera_metadata_ro_entry(m, ANDROID_SENSOR_INFO_PHYSICAL_SIZE, &size) != 0 ||
                size.count < 1 || size.data.f[0] <= 0) {
            ALOGE("incomplete static info for camera %d", kPhysicalId[i]);
            continue;
        }
        mLensInfo[i].x = array.data.i32[0];
        mLensInfo[i].y = array.data.i32[1];
        mLensInfo[i].w = array.data.i32[2];
        mLensInfo[i].h = array.data.i32[3];
        fov[i] = focal.data.f[0] / size.data.f[0];
        mLensInfo[i].valid = true;
        if (i == LENS_MAIN) {
            camera_metadata_ro_entry_t partial;
            if (find_camera_metadata_ro_entry(m, ANDROID_REQUEST_PARTIAL_RESULT_COUNT,
                    &partial) == 0 && partial.count >= 1) {
                mPartialResultCount = partial.data.i32[0];
            }
        }
    }
    for (int i = 0; i < LENS_COUNT; i++) {
        mLensInfo[i].scale = (mLensInfo[i].valid && fov[LENS_MAIN] > 0) ? fov[i] / fov[LENS_MAIN]
                                                                      : 1.0f;
        ALOGI("lens %d (camera %d): valid %d, array %dx%d+%d+%d, fov scale %.3f", i,
                kPhysicalId[i], mLensInfo[i].valid, mLensInfo[i].w, mLensInfo[i].h,
                mLensInfo[i].x, mLensInfo[i].y, mLensInfo[i].scale);
    }
}

/* children */

bool QCamera3LogicalDevice::openChild(Lens lens) {
    Child &c = mChildren[lens];
    if (c.dev != NULL) {
        return true;
    }
    hw_device_t *hw = NULL;
    int rc = QCamera2Factory::openPhysical(kPhysicalId[lens], &hw);
    if (rc != 0 || hw == NULL) {
        ALOGE("cannot open camera %d: %d", kPhysicalId[lens], rc);
        return false;
    }
    c.dev = reinterpret_cast<camera3_device_t *>(hw);
    rc = c.dev->ops->initialize(c.dev, &c.cb);
    if (rc != 0) {
        ALOGE("cannot initialize camera %d: %d", kPhysicalId[lens], rc);
        closeChild(lens);
        return false;
    }
    return true;
}

void QCamera3LogicalDevice::closeChild(Lens lens) {
    Child &c = mChildren[lens];
    if (c.dev != NULL) {
        c.dev->common.close(&c.dev->common);
        c.dev = NULL;
    }
}

// The ultra wide and telephoto sensors are smaller than the main camera's: a
// JPEG stream gets the lens' largest size of the same aspect ratio (the JPEG
// fits the framework's buffer, which was sized for the requested one).
void QCamera3LogicalDevice::adaptBlobStream(Lens lens, camera3_stream_t *stream) const {
    struct camera_info info;
    memset(&info, 0, sizeof(info));
    if (QCamera3HardwareInterface::getCamInfo(kPhysicalId[lens], &info) != 0 ||
            info.static_camera_characteristics == NULL) {
        return;
    }
    camera_metadata_ro_entry_t configs;
    if (find_camera_metadata_ro_entry(info.static_camera_characteristics,
            ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS, &configs) != 0) {
        return;
    }
    const float aspect = static_cast<float>(stream->width) / stream->height;
    int64_t best = 0;
    uint32_t bestW = 0, bestH = 0;
    for (size_t i = 0; i + 3 < configs.count; i += 4) {
        if (configs.data.i32[i] != HAL_PIXEL_FORMAT_BLOB ||
                configs.data.i32[i + 3] != ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT) {
            continue;
        }
        const uint32_t w = configs.data.i32[i + 1], h = configs.data.i32[i + 2];
        if (w == stream->width && h == stream->height) {
            return;  // supported as it is
        }
        const float a = static_cast<float>(w) / h;
        const int64_t area = static_cast<int64_t>(w) * h;
        if (a > aspect - 0.02f && a < aspect + 0.02f && area > best) {
            best = area;
            bestW = w;
            bestH = h;
        }
    }
    if (best > 0) {
        ALOGI("lens %d: JPEG %ux%u as %ux%u", lens, stream->width, stream->height, bestW, bestH);
        stream->width = bestW;
        stream->height = bestH;
    }
}

int QCamera3LogicalDevice::configureChild(Lens lens) {
    Child &c = mChildren[lens];
    camera3_stream_t *pointers[kMaxStreams];
    for (uint32_t i = 0; i < mNumStreams; i++) {
        c.streams[i] = *mFwStreams[i];
        c.streams[i].priv = NULL;
        if (c.streams[i].format == HAL_PIXEL_FORMAT_BLOB) {
            adaptBlobStream(lens, &c.streams[i]);
        }
        pointers[i] = &c.streams[i];
    }
    camera3_stream_configuration_t config;
    memset(&config, 0, sizeof(config));
    config.num_streams = mNumStreams;
    config.streams = pointers;
    config.operation_mode = mOperationMode;
    config.session_parameters = mSessionParams;
    int rc = c.dev->ops->configure_streams(c.dev, &config);
    if (rc == 0) {
        // the framework allocates its buffers from what the lens asks for
        for (uint32_t i = 0; i < mNumStreams; i++) {
            mFwStreams[i]->usage |= c.streams[i].usage;
            if (c.streams[i].max_buffers > mFwStreams[i]->max_buffers) {
                mFwStreams[i]->max_buffers = c.streams[i].max_buffers;
            }
        }
    }
    return rc;
}

/* lens selection */

QCamera3LogicalDevice::Lens QCamera3LogicalDevice::selectLens(float r) const {
    const float kHysteresis = 0.03f;
    const float tele = mLensInfo[LENS_TELE].valid ? mLensInfo[LENS_TELE].scale : 1000.0f;
    const bool wideOk = mLensInfo[LENS_WIDE].valid;
    Lens lens = static_cast<Lens>(mActive);
    switch (mActive) {
        case LENS_TELE:
            if (r < tele - kHysteresis) {
                lens = (wideOk && r < 1.0f) ? LENS_WIDE : LENS_MAIN;
            }
            break;
        case LENS_WIDE:
            // the 1x button sets exactly 1.0: the main lens takes over there
            if (r >= 1.0f) {
                lens = r >= tele ? LENS_TELE : LENS_MAIN;
            }
            break;
        default:
            if (r >= tele) {
                lens = LENS_TELE;
            } else if (wideOk && r < 1.0f - kHysteresis) {
                lens = LENS_WIDE;
            }
            break;
    }
    return lens;
}

// The lens next to the active one that the zoom is closer to.
QCamera3LogicalDevice::Lens QCamera3LogicalDevice::neighbour(float r) const {
    if (mActive != LENS_MAIN) {
        return LENS_MAIN;
    }
    const bool wideOk = mLensInfo[LENS_WIDE].valid, teleOk = mLensInfo[LENS_TELE].valid;
    if (wideOk && teleOk) {
        // The telephoto needs a while to find its focus, the ultra wide has a
        // fixed focus: from 1x up the telephoto is the standby lens, so that it
        // is focused when the zoom gets to it (and kept a little below 1x).
        const float from = mStandby == LENS_TELE ? 0.97f : 1.0f;
        return r < from ? LENS_WIDE : LENS_TELE;
    }
    return wideOk ? LENS_WIDE : LENS_TELE;
}

float QCamera3LogicalDevice::requestZoomRatio(const camera_metadata_t *settings) const {
    camera_metadata_ro_entry_t entry;
    if (find_camera_metadata_ro_entry(settings, SAMSUNG_SCALER_ZOOM_RATIO, &entry) == 0 &&
            entry.count >= 1 && entry.data.f[0] > 0) {
        return entry.data.f[0];
    }
    if (find_camera_metadata_ro_entry(settings, ANDROID_SCALER_CROP_REGION, &entry) == 0 &&
            entry.count >= 4 && entry.data.i32[2] > 0 && mLensInfo[LENS_MAIN].valid) {
        return static_cast<float>(mLensInfo[LENS_MAIN].w) / entry.data.i32[2];
    }
    return 1.0f;
}

// Maps the metering regions (in the array of the main camera) to the lens.
void QCamera3LogicalDevice::mapRegions(camera_metadata_t *m, uint32_t tag, Lens lens) const {
    camera_metadata_entry_t entry;
    if (find_camera_metadata_entry(m, tag, &entry) != 0 || entry.count < 5) {
        return;
    }
    const LensInfo &M = mLensInfo[LENS_MAIN];
    const LensInfo &L = mLensInfo[lens];
    std::vector<int32_t> regions(entry.data.i32, entry.data.i32 + entry.count);
    for (size_t i = 0; i + 4 < regions.size(); i += 5) {
        for (int p = 0; p < 2; p++) {  // (xmin, ymin), (xmax, ymax)
            float x = regions[i + p * 2], y = regions[i + 1 + p * 2];
            x = L.x + L.w / 2.0f + (x - (M.x + M.w / 2.0f)) / M.w * L.scale * L.w;
            y = L.y + L.h / 2.0f + (y - (M.y + M.h / 2.0f)) / M.h * L.scale * L.h;
            x = std::max<float>(L.x, std::min<float>(x, L.x + L.w - 1));
            y = std::max<float>(L.y, std::min<float>(y, L.y + L.h - 1));
            regions[i + p * 2] = static_cast<int32_t>(x);
            regions[i + 1 + p * 2] = static_cast<int32_t>(y);
        }
    }
    update_camera_metadata_entry(m, entry.index, regions.data(), regions.size(), NULL);
}

camera_metadata_t *QCamera3LogicalDevice::translateSettings(const camera_metadata_t *settings,
        Lens lens, float zoomRatio) const {
    camera_metadata_t *m = cloneWithRoom(settings);
    const LensInfo &L = mLensInfo[lens];
    if (m == NULL || !L.valid) {
        return m;
    }
    // While it zooms the app sets the transient action flag and the autofocus
    // mode to OFF, and the flag and the mode stay in the repeating request
    // after the zoom: the lens would never focus. Keep the autofocus running.
    camera_metadata_entry_t af, transient, intent;
    if (find_camera_metadata_entry(m, ANDROID_CONTROL_AF_MODE, &af) == 0 && af.count >= 1 &&
            af.data.u8[0] == ANDROID_CONTROL_AF_MODE_OFF &&
            find_camera_metadata_entry(m, SAMSUNG_CONTROL_TRANSIENT_ACTION, &transient) == 0 &&
            transient.count >= 1 && transient.data.i32[0] != 0) {
        const bool video = find_camera_metadata_entry(m, ANDROID_CONTROL_CAPTURE_INTENT,
                &intent) == 0 && intent.count >= 1 &&
                (intent.data.u8[0] == ANDROID_CONTROL_CAPTURE_INTENT_VIDEO_RECORD ||
                 intent.data.u8[0] == ANDROID_CONTROL_CAPTURE_INTENT_VIDEO_SNAPSHOT);
        const uint8_t mode = video ? ANDROID_CONTROL_AF_MODE_CONTINUOUS_VIDEO
                                   : ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE;
        update_camera_metadata_entry(m, af.index, &mode, 1, NULL);
    }
    // The app zooms out to 0.5x (the minimum zoom the logical camera reports),
    // but the ultra wide lens only sees 0.73x of the main camera's field of
    // view: spread its range over the app's 0.5x to 1x so the whole slider
    // zooms (and 1x still matches the main lens).
    const float kAppMinZoom = 0.5f;
    if (zoomRatio < 1.0f && mLensInfo[LENS_WIDE].valid && mLensInfo[LENS_WIDE].scale < 1.0f) {
        const float wide = mLensInfo[LENS_WIDE].scale;
        zoomRatio = wide + (std::max(zoomRatio, kAppMinZoom) - kAppMinZoom) * (1.0f - wide) /
                (1.0f - kAppMinZoom);
    }
    // the zoom the lens still has to do on top of its own field of view
    float zoom = zoomRatio / L.scale;
    if (zoom < 1.0f) {
        zoom = 1.0f;
    }
    int32_t w = static_cast<int32_t>(L.w / zoom), h = static_cast<int32_t>(L.h / zoom);
    int32_t crop[4] = {L.x + (L.w - w) / 2, L.y + (L.h - h) / 2, w, h};
    setEntry(m, ANDROID_SCALER_CROP_REGION, crop, 4);
    if (lens != LENS_MAIN) {
        mapRegions(m, ANDROID_CONTROL_AE_REGIONS, lens);
        mapRegions(m, ANDROID_CONTROL_AF_REGIONS, lens);
        mapRegions(m, ANDROID_CONTROL_AWB_REGIONS, lens);
    }
    return m;
}

camera3_stream_t *QCamera3LogicalDevice::toChildStream(Lens lens, camera3_stream_t *fw) const {
    for (uint32_t i = 0; i < mNumStreams; i++) {
        if (mFwStreams[i] == fw) {
            return const_cast<camera3_stream_t *>(&mChildren[lens].streams[i]);
        }
    }
    return fw;
}

camera3_stream_t *QCamera3LogicalDevice::toFwStream(Lens lens, camera3_stream_t *child) const {
    for (uint32_t i = 0; i < mNumStreams; i++) {
        if (&mChildren[lens].streams[i] == child) {
            return mFwStreams[i];
        }
    }
    return child;
}

/* requests in flight */

void QCamera3LogicalDevice::note(PendingMap &map, uint32_t frame, int buffers, bool metadata) {
    std::lock_guard<std::mutex> lock(mLock);
    auto it = map.find(frame);
    if (it == map.end()) {
        return;
    }
    it->second.buffers += buffers;
    it->second.metadata |= metadata;
    if (it->second.buffers <= 0 && it->second.metadata) {
        map.erase(it);
        if (&map == &mInflight) {
            mDrained.notify_all();
        }
    }
}

void QCamera3LogicalDevice::drain() {
    std::unique_lock<std::mutex> lock(mLock);
    if (!mDrained.wait_for(lock, std::chrono::milliseconds(1500),
                [this] { return mInflight.empty(); })) {
        ALOGW("%zu requests still in flight when switching lens", mInflight.size());
        mInflight.clear();
    }
}

/* the standby lens */

void QCamera3LogicalDevice::requestStandby(int lens) {
    std::unique_lock<std::mutex> lock(mLock);
    if (mStandbyWanted == lens) {
        return;
    }
    if (lens >= 0 && std::chrono::steady_clock::now() < mStandbyBlockedUntil) {
        return;
    }
    mStandbyWanted = lens;
    if (mWorkerRunning) {
        return;
    }
    std::thread old;
    if (mWorker.joinable()) {
        old = std::move(mWorker);
    }
    mWorkerRunning = true;
    mWorker = std::thread(&QCamera3LogicalDevice::standbyWorker, this);
    lock.unlock();
    if (old.joinable()) {
        old.join();
    }
}

void QCamera3LogicalDevice::standbyWorker() {
    std::unique_lock<std::mutex> lock(mLock);
    while (true) {
        const int want = mStandbyWanted;
        if (want == kStop || want == kNone || want == mActive || want == mStandby) {
            break;
        }
        const int old = mStandby;
        mStandby = kNone;
        mStandbyReady = false;
        mWarm[want].clear();
        lock.unlock();
        bool ok;
        {
            std::lock_guard<std::mutex> hal(mHalLock);
            if (old != kNone) {
                closeChild(static_cast<Lens>(old));
            }
            ALOGI("preparing standby lens %d", want);
            ok = openChild(static_cast<Lens>(want));
            if (ok) {
                const int rc = configureChild(static_cast<Lens>(want));
                if (rc != 0) {
                    ALOGE("configure_streams of lens %d failed: %d", want, rc);
                    ok = false;
                }
            }
        }
        lock.lock();
        if (!ok || mStandbyWanted == kStop) {
            lock.unlock();
            {
                std::lock_guard<std::mutex> hal(mHalLock);
                closeChild(static_cast<Lens>(want));
            }
            lock.lock();
            if (!ok) {
                ALOGE("cannot prepare standby lens %d", want);
                mStandbyWanted = kNone;
                // do not try again right away
                mStandbyBlockedUntil =
                        std::chrono::steady_clock::now() + std::chrono::seconds(3);
            }
            break;
        }
        mStandby = want;
        mStandbyReady = true;
        mStandbyAfSettled = false;
        mStandbyReadyAt = std::chrono::steady_clock::now();
        ALOGI("standby lens %d ready", want);
    }
    mWorkerRunning = false;
}

void QCamera3LogicalDevice::stopWorker() {
    std::thread worker;
    {
        std::lock_guard<std::mutex> lock(mLock);
        mStandbyWanted = kStop;
        worker = std::move(mWorker);
    }
    if (worker.joinable()) {
        worker.join();
    }
    std::lock_guard<std::mutex> lock(mLock);
    mStandbyWanted = kNone;
}

bool QCamera3LogicalDevice::swapTo(Lens lens) {
    {
        std::lock_guard<std::mutex> lock(mLock);
        if (!mStandbyReady || mStandby != lens) {
            return false;
        }
        // A lens that was just opened has not found its focus yet: until it
        // has (or 0.6 s passed) the active lens keeps zooming digitally
        // instead of showing the scene out of focus. The ultra wide is fixed focus.
        if (lens != LENS_WIDE && !mStandbyAfSettled &&
                std::chrono::steady_clock::now() - mStandbyReadyAt < std::chrono::milliseconds(600)) {
            return false;
        }
    }
    drain();
    std::lock_guard<std::mutex> lock(mLock);
    if (!mStandbyReady || mStandby != lens) {
        return false;
    }
    ALOGI("switching from lens %d to the standby lens %d", mActive, lens);
    // the lens that was active stays open and configured, as the standby lens
    const int old = mActive;
    mActive = lens;
    mStandby = old;
    mStandbyWanted = old;
    mStandbyReady = true;
    mStandbyAfSettled = true;  // the lens that was active has been focusing
    mStandbyReadyAt = std::chrono::steady_clock::now();
    return true;
}

/* warm-up of the standby lens */

bool QCamera3LogicalDevice::allocateScratch() {
    if (mWarmStream < 0) {
        return false;
    }
    const camera3_stream_t &s = mChildren[mActive].streams[mWarmStream];
    for (int i = 0; i < kScratchBuffers; i++) {
        uint32_t stride = 0;
        android::status_t err = android::GraphicBufferAllocator::get().allocate(s.width,
                s.height, s.format, 1, static_cast<uint64_t>(s.usage), &mScratch[i], &stride,
                "QCamera3Logical");
        if (err != android::NO_ERROR) {
            ALOGE("scratch buffer allocation failed: %d", err);
            freeScratch();
            mWarmStream = kNone;
            return false;
        }
    }
    mScratchReady = true;
    return true;
}

void QCamera3LogicalDevice::freeScratch() {
    for (int i = 0; i < kScratchBuffers; i++) {
        if (mScratch[i] != NULL) {
            android::GraphicBufferAllocator::get().free(mScratch[i]);
            mScratch[i] = NULL;
        }
        mScratchBusy[i] = false;
    }
    mScratchReady = false;
}

void QCamera3LogicalDevice::warmUp(uint32_t frame, const camera_metadata_t *settings,
        float zoomRatio) {
    int standby;
    {
        std::lock_guard<std::mutex> lock(mLock);
        if (!mStandbyReady || mStandby == kNone) {
            return;
        }
        standby = mStandby;
    }
    if (!mScratchReady && !allocateScratch()) {
        return;
    }
    int slot = kNone;
    {
        std::lock_guard<std::mutex> lock(mLock);
        for (int i = 0; i < kScratchBuffers; i++) {
            if (!mScratchBusy[i]) {
                slot = i;
                break;
            }
        }
        if (slot == kNone) {
            return;
        }
        mScratchBusy[slot] = true;
        mWarm[standby][frame] = {1, false};
    }
    Child &c = mChildren[standby];
    camera_metadata_t *translated = translateSettings(settings, static_cast<Lens>(standby),
            zoomRatio);
    camera3_stream_buffer_t buffer;
    memset(&buffer, 0, sizeof(buffer));
    buffer.stream = &c.streams[mWarmStream];
    buffer.buffer = &mScratch[slot];
    buffer.status = CAMERA3_BUFFER_STATUS_OK;
    buffer.acquire_fence = -1;
    buffer.release_fence = -1;
    camera3_capture_request_t request;
    memset(&request, 0, sizeof(request));
    request.frame_number = frame;
    request.settings = translated;
    request.num_output_buffers = 1;
    request.output_buffers = &buffer;
    int rc;
    {
        std::lock_guard<std::mutex> hal(mHalLock);
        rc = c.dev->ops->process_capture_request(c.dev, &request);
    }
    if (translated != NULL) {
        free_camera_metadata(translated);
    }
    if (rc != 0) {
        std::lock_guard<std::mutex> lock(mLock);
        mScratchBusy[slot] = false;
        mWarm[standby].erase(frame);
    }
}

/* device operations */

int QCamera3LogicalDevice::initialize(const camera3_callback_ops_t *callbacks) {
    mFwCallbacks = callbacks;
    return 0;
}

int QCamera3LogicalDevice::configureStreams(camera3_stream_configuration_t *list) {
    if (list == NULL || list->num_streams > kMaxStreams) {
        return -EINVAL;
    }
    stopWorker();
    struct ReconfigureScope {
        std::atomic<bool> &flag;
        explicit ReconfigureScope(std::atomic<bool> &f) : flag(f) { flag = true; }
        ~ReconfigureScope() { flag = false; }
    } reconfiguring(mReconfiguring);
    mNumStreams = list->num_streams;
    for (uint32_t i = 0; i < mNumStreams; i++) {
        mFwStreams[i] = list->streams[i];
    }
    mOperationMode = list->operation_mode;
    if (mSessionParams != NULL) {
        free_camera_metadata(mSessionParams);
        mSessionParams = NULL;
    }
    if (list->session_parameters != NULL) {
        mSessionParams = clone_camera_metadata(list->session_parameters);
    }
    {
        std::lock_guard<std::mutex> lock(mLock);
        mInflight.clear();
        for (int i = 0; i < LENS_COUNT; i++) {
            mWarm[i].clear();
        }
        mStandby = kNone;
        mStandbyReady = false;
    }
    std::lock_guard<std::mutex> hal(mHalLock);
    // Close every lens, the active one too, and open it again: the camera
    // pipeline library keeps state of the other lens' session that does not
    // survive a reconfiguration of the active lens next to it (the ISP fails
    // to unlink the streams and the first request fails to register its
    // buffers).
    for (int i = 0; i < LENS_COUNT; i++) {
        if (mEverConfigured || i != mActive) {
            closeChild(static_cast<Lens>(i));
        }
    }
    int rc = 0;
    if (!openChild(static_cast<Lens>(mActive)) ||
            (rc = configureChild(static_cast<Lens>(mActive))) != 0) {
        if (mActive == LENS_MAIN) {
            return rc != 0 ? rc : -ENODEV;
        }
        closeChild(static_cast<Lens>(mActive));
        mActive = LENS_MAIN;
        if (!openChild(LENS_MAIN)) {
            return -ENODEV;
        }
        rc = configureChild(LENS_MAIN);
    }
    // the streams were configured: the scratch buffers of the warm-up
    // requests follow the preview stream (the first one that is not recorded)
    freeScratch();
    mWarmStream = kNone;
    if (rc == 0) {
        for (uint32_t i = 0; i < mNumStreams; i++) {
            const camera3_stream_t &s = mChildren[mActive].streams[i];
            if (s.stream_type == CAMERA3_STREAM_OUTPUT &&
                    s.format == HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED &&
                    (s.usage & GRALLOC_USAGE_HW_VIDEO_ENCODER) == 0) {
                mWarmStream = static_cast<int>(i);
                break;
            }
        }
    }
    mEverConfigured = true;
    return rc;
}

const camera_metadata_t *QCamera3LogicalDevice::defaultSettings(int type) {
    Child &c = mChildren[mActive];
    if (c.dev == NULL) {
        return NULL;
    }
    return c.dev->ops->construct_default_request_settings(c.dev, type);
}

int QCamera3LogicalDevice::processCaptureRequest(camera3_capture_request_t *request) {
    if (request->settings != NULL) {
        if (mLastSettings != NULL) {
            free_camera_metadata(mLastSettings);
        }
        mLastSettings = clone_camera_metadata(request->settings);
    }
    const camera_metadata_t *settings = mLastSettings;
    const float zoomRatio = settings != NULL ? requestZoomRatio(settings) : 1.0f;

    // switch to the lens that covers the zoom ratio when it is ready, and
    // otherwise get it ready while the active lens keeps zooming digitally
    const Lens want = selectLens(zoomRatio);
    if (want != mActive) {
        if (!swapTo(want)) {
            requestStandby(want);
        }
    } else {
        requestStandby(neighbour(zoomRatio));
    }

    Child &c = mChildren[mActive];
    if (c.dev == NULL) {
        return -ENODEV;
    }
    camera_metadata_t *translated = settings != NULL
            ? translateSettings(settings, static_cast<Lens>(mActive), zoomRatio) : NULL;

    std::vector<camera3_stream_buffer_t> outputs(request->num_output_buffers);
    for (uint32_t i = 0; i < request->num_output_buffers; i++) {
        outputs[i] = request->output_buffers[i];
        outputs[i].stream = toChildStream(static_cast<Lens>(mActive), outputs[i].stream);
    }
    camera3_stream_buffer_t input;
    camera3_capture_request_t childRequest = *request;
    childRequest.settings = translated;
    childRequest.output_buffers = outputs.data();
    childRequest.num_physcam_settings = 0;
    childRequest.physcam_id = NULL;
    childRequest.physcam_settings = NULL;
    int buffers = request->num_output_buffers;
    if (request->input_buffer != NULL) {
        input = *request->input_buffer;
        input.stream = toChildStream(static_cast<Lens>(mActive), input.stream);
        childRequest.input_buffer = &input;
        buffers++;
    }
    {
        std::lock_guard<std::mutex> lock(mLock);
        mInflight[request->frame_number] = {buffers, false};
    }
    int rc;
    {
        std::lock_guard<std::mutex> hal(mHalLock);
        rc = c.dev->ops->process_capture_request(c.dev, &childRequest);
    }
    if (rc != 0) {
        std::lock_guard<std::mutex> lock(mLock);
        mInflight.erase(request->frame_number);
        mDrained.notify_all();
    }
    if (translated != NULL) {
        free_camera_metadata(translated);
    }
    if (rc == 0 && settings != NULL && request->input_buffer == NULL) {
        warmUp(request->frame_number, settings, zoomRatio);
    }
    return rc;
}

void QCamera3LogicalDevice::dump(int fd) {
    Child &c = mChildren[mActive];
    if (c.dev != NULL && c.dev->ops->dump != NULL) {
        c.dev->ops->dump(c.dev, fd);
    }
}

int QCamera3LogicalDevice::flush() {
    int rc = 0;
    for (int i = 0; i < LENS_COUNT; i++) {
        Child &c = mChildren[i];
        if (c.dev != NULL && c.dev->ops->flush != NULL) {
            int r = c.dev->ops->flush(c.dev);
            if (r != 0) {
                rc = r;
            }
        }
    }
    return rc;
}

int QCamera3LogicalDevice::close() {
    stopWorker();
    std::lock_guard<std::mutex> hal(mHalLock);
    for (int i = 0; i < LENS_COUNT; i++) {
        closeChild(static_cast<Lens>(i));
    }
    freeScratch();
    delete this;
    return 0;
}

/* callbacks of the lenses */

void QCamera3LogicalDevice::onResult(Child *child, const camera3_capture_result_t *result) {
    if (mReconfiguring) {
        for (uint32_t i = 0; i < result->num_output_buffers; i++) {
            if (result->output_buffers[i].acquire_fence >= 0) {
                ::close(result->output_buffers[i].acquire_fence);
            }
        }
        return;
    }
    const bool metadataDone =
            result->result != NULL && result->partial_result >= mPartialResultCount;
    bool warm;
    {
        std::lock_guard<std::mutex> lock(mLock);
        warm = mWarm[child->lens].count(result->frame_number) != 0;
    }
    if (warm) {
        // a warm-up request of the standby lens: drop it, free its buffer
        int buffers = result->num_output_buffers;
        for (uint32_t i = 0; i < result->num_output_buffers; i++) {
            if (result->output_buffers[i].acquire_fence >= 0) {
                ::close(result->output_buffers[i].acquire_fence);
            }
            std::lock_guard<std::mutex> lock(mLock);
            for (int s = 0; s < kScratchBuffers; s++) {
                if (result->output_buffers[i].buffer != NULL &&
                        *result->output_buffers[i].buffer == mScratch[s]) {
                    mScratchBusy[s] = false;
                }
            }
        }
        if (result->result != NULL) {
            camera_metadata_ro_entry_t af;
            if (find_camera_metadata_ro_entry(result->result, ANDROID_CONTROL_AF_STATE, &af) == 0 &&
                    af.count >= 1) {
                const uint8_t state = af.data.u8[0];
                if (state == ANDROID_CONTROL_AF_STATE_PASSIVE_FOCUSED ||
                        state == ANDROID_CONTROL_AF_STATE_FOCUSED_LOCKED ||
                        state == ANDROID_CONTROL_AF_STATE_NOT_FOCUSED_LOCKED ||
                        state == ANDROID_CONTROL_AF_STATE_PASSIVE_UNFOCUSED) {
                    std::lock_guard<std::mutex> lock(mLock);
                    if (child->lens == mStandby && !mStandbyAfSettled) {
                        mStandbyAfSettled = true;
                        ALOGI("standby lens %d focused after %d ms", child->lens,
                                static_cast<int>(std::chrono::duration_cast<
                                        std::chrono::milliseconds>(std::chrono::steady_clock::now()
                                        - mStandbyReadyAt).count()));
                    }
                }
            }
        }
        note(mWarm[child->lens], result->frame_number, -buffers, metadataDone);
        return;
    }

    camera3_capture_result_t mapped = *result;
    std::vector<camera3_stream_buffer_t> outputs(result->num_output_buffers);
    for (uint32_t i = 0; i < result->num_output_buffers; i++) {
        outputs[i] = result->output_buffers[i];
        outputs[i].stream = toFwStream(child->lens, outputs[i].stream);
    }
    mapped.output_buffers = outputs.data();
    camera3_stream_buffer_t input;
    int buffers = result->num_output_buffers;
    if (result->input_buffer != NULL) {
        input = *result->input_buffer;
        input.stream = toFwStream(child->lens, input.stream);
        mapped.input_buffer = &input;
        buffers++;
    }
    mapped.num_physcam_metadata = 0;
    mapped.physcam_ids = NULL;
    mapped.physcam_metadata = NULL;
    mFwCallbacks->process_capture_result(mFwCallbacks, &mapped);
    note(mInflight, result->frame_number, -buffers, metadataDone);
}

void QCamera3LogicalDevice::onNotify(Child *child, const camera3_notify_msg_t *msg) {
    if (mReconfiguring) {
        return;
    }
    uint32_t frame = 0;
    bool error = false, metadataLost = false;
    if (msg->type == CAMERA3_MSG_ERROR) {
        error = true;
        frame = msg->message.error.frame_number;
        metadataLost = msg->message.error.error_code == CAMERA3_MSG_ERROR_REQUEST ||
                msg->message.error.error_code == CAMERA3_MSG_ERROR_RESULT;
    } else if (msg->type == CAMERA3_MSG_SHUTTER) {
        frame = msg->message.shutter.frame_number;
    }
    bool warm = false;
    if (error || msg->type == CAMERA3_MSG_SHUTTER) {
        std::lock_guard<std::mutex> lock(mLock);
        warm = mWarm[child->lens].count(frame) != 0;
    }
    if (warm) {
        if (metadataLost) {
            note(mWarm[child->lens], frame, 0, true);
        }
        return;
    }
    camera3_notify_msg_t mapped = *msg;
    if (error && msg->message.error.error_stream != NULL) {
        mapped.message.error.error_stream =
                toFwStream(child->lens, msg->message.error.error_stream);
    }
    mFwCallbacks->notify(mFwCallbacks, &mapped);
    if (metadataLost) {
        note(mInflight, frame, 0, true);
    }
}

/* static callbacks */

#define LOGICAL(device) \
    static_cast<QCamera3LogicalDevice *>(reinterpret_cast<const camera3_device_t *>(device)->priv)

int QCamera3LogicalDevice::s_initialize(const struct camera3_device *device,
        const camera3_callback_ops_t *callbacks) {
    return LOGICAL(device)->initialize(callbacks);
}

int QCamera3LogicalDevice::s_configure_streams(const struct camera3_device *device,
        camera3_stream_configuration_t *list) {
    return LOGICAL(device)->configureStreams(list);
}

const camera_metadata_t *QCamera3LogicalDevice::s_construct_default_request_settings(
        const struct camera3_device *device, int type) {
    return LOGICAL(device)->defaultSettings(type);
}

int QCamera3LogicalDevice::s_process_capture_request(const struct camera3_device *device,
        camera3_capture_request_t *request) {
    return LOGICAL(device)->processCaptureRequest(request);
}

void QCamera3LogicalDevice::s_dump(const struct camera3_device *device, int fd) {
    LOGICAL(device)->dump(fd);
}

int QCamera3LogicalDevice::s_flush(const struct camera3_device *device) {
    return LOGICAL(device)->flush();
}

int QCamera3LogicalDevice::s_close(struct hw_device_t *device) {
    return static_cast<QCamera3LogicalDevice *>(
            reinterpret_cast<camera3_device_t *>(device)->priv)->close();
}

void QCamera3LogicalDevice::s_process_capture_result(const camera3_callback_ops_t *ops,
        const camera3_capture_result_t *result) {
    Child *child = reinterpret_cast<Child *>(const_cast<camera3_callback_ops_t *>(ops));
    child->parent->onResult(child, result);
}

void QCamera3LogicalDevice::s_notify(const camera3_callback_ops_t *ops,
        const camera3_notify_msg_t *msg) {
    Child *child = reinterpret_cast<Child *>(const_cast<camera3_callback_ops_t *>(ops));
    child->parent->onNotify(child, msg);
}

}  // namespace qcamera
