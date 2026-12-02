/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef __QCAMERA3LOGICALDEVICE_H__
#define __QCAMERA3LOGICALDEVICE_H__

#include <hardware/camera3.h>
#include <system/camera_metadata.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <map>
#include <mutex>
#include <thread>

namespace qcamera {

/*
 * The logical back camera (id 20) of Samsung Camera's seamless zoom: the ultra
 * wide, main and telephoto cameras behind one camera3 device. The app zooms
 * with a crop region of the main camera and the samsung zoomRatio tag; the
 * device sends each request to the lens that covers that zoom ratio, with the
 * crop and metering regions mapped to the lens, and maps the streams, results
 * and notifications back.
 *
 * Two lenses are open at a time (the camera has two VFEs): the active lens and
 * a standby lens, the neighbour the zoom is heading to, which a worker thread
 * opens and configures with the same streams while the active lens keeps
 * streaming. The standby lens is kept streaming with preview requests on
 * scratch buffers (their results are dropped), so that switching to it only
 * has to drain the requests in flight. While the lens that covers the zoom
 * ratio is not ready, the active lens zooms digitally instead of the preview
 * stalling.
 */
class QCamera3LogicalDevice {
public:
    // Opens the logical device (with the main camera).
    static int open(struct hw_device_t **hw_device);

private:
    enum Lens { LENS_WIDE = 0, LENS_MAIN = 1, LENS_TELE = 2, LENS_COUNT = 3 };
    static const int kMaxStreams = 8;
    static const int kScratchBuffers = 4;
    static const int kNone = -1;
    static const int kStop = -2;
    static const int kPhysicalId[LENS_COUNT];

    struct Child {
        // first member: the HAL gets a pointer to it as its callbacks
        camera3_callback_ops_t cb;
        QCamera3LogicalDevice *parent;
        Lens lens;
        camera3_device_t *dev;
        camera3_stream_t streams[kMaxStreams];
    };

    // static info of a lens, relative to the main camera
    struct LensInfo {
        bool valid;
        int32_t x, y, w, h;  // active array
        float scale;         // field of view scale: 0.5 wide, 1 main, 2 tele
    };

    struct Pending {
        int buffers;
        bool metadata;
    };
    typedef std::map<uint32_t, Pending> PendingMap;

    QCamera3LogicalDevice();
    ~QCamera3LogicalDevice();

    bool openChild(Lens lens);
    void closeChild(Lens lens);
    int configureChild(Lens lens);
    void adaptBlobStream(Lens lens, camera3_stream_t *stream) const;
    void loadLensInfo();

    Lens selectLens(float zoomRatio) const;
    Lens neighbour(float zoomRatio) const;
    bool swapTo(Lens lens);
    void requestStandby(int lens);
    void standbyWorker();
    void stopWorker();

    float requestZoomRatio(const camera_metadata_t *settings) const;
    camera_metadata_t *translateSettings(const camera_metadata_t *settings, Lens lens,
            float zoomRatio) const;
    void mapRegions(camera_metadata_t *m, uint32_t tag, Lens lens) const;
    camera3_stream_t *toChildStream(Lens lens, camera3_stream_t *fw) const;
    camera3_stream_t *toFwStream(Lens lens, camera3_stream_t *child) const;

    void note(PendingMap &map, uint32_t frame, int buffers, bool metadata);
    void drain();

    bool allocateScratch();
    void freeScratch();
    void warmUp(uint32_t frame, const camera_metadata_t *settings, float zoomRatio);

    int initialize(const camera3_callback_ops_t *callbacks);
    int configureStreams(camera3_stream_configuration_t *list);
    const camera_metadata_t *defaultSettings(int type);
    int processCaptureRequest(camera3_capture_request_t *request);
    void dump(int fd);
    int flush();
    int close();

    void onResult(Child *child, const camera3_capture_result_t *result);
    void onNotify(Child *child, const camera3_notify_msg_t *msg);

    // camera3_device_ops / child callbacks
    static int s_initialize(const struct camera3_device *, const camera3_callback_ops_t *);
    static int s_configure_streams(const struct camera3_device *,
            camera3_stream_configuration_t *);
    static const camera_metadata_t *s_construct_default_request_settings(
            const struct camera3_device *, int);
    static int s_process_capture_request(const struct camera3_device *,
            camera3_capture_request_t *);
    static void s_dump(const struct camera3_device *, int);
    static int s_flush(const struct camera3_device *);
    static int s_close(struct hw_device_t *);
    static void s_process_capture_result(const camera3_callback_ops_t *,
            const camera3_capture_result_t *);
    static void s_notify(const camera3_callback_ops_t *, const camera3_notify_msg_t *);
    static camera3_device_ops_t sOps;

    camera3_device_t mDevice;
    const camera3_callback_ops_t *mFwCallbacks;
    Child mChildren[LENS_COUNT];
    LensInfo mLensInfo[LENS_COUNT];

    camera3_stream_t *mFwStreams[kMaxStreams];
    uint32_t mNumStreams;
    uint32_t mOperationMode;
    camera_metadata_t *mSessionParams;
    camera_metadata_t *mLastSettings;
    uint32_t mPartialResultCount;
    bool mEverConfigured;

    // True while configureStreams() tears the lenses down and sets them up
    // again. The framework has already drained the old session by then, so a
    // result or notification that a closing lens still delivers belongs to
    // nothing it knows of: forwarding it (a shutter of an unknown frame) makes
    // the camera service call setErrorState(), which waits for the lock that
    // configureStreams() holds in the framework while it waits for this HAL,
    // while the lens being closed waits for that callback to return to join
    // its thread. Drop them instead.
    std::atomic<bool> mReconfiguring;

    // The lenses share the camera pipeline library, which does not take
    // buffer registrations and session setup of two cameras at once: calls
    // into the lens HALs (requests, and opening, configuring and closing a
    // lens) hold this lock.
    std::mutex mHalLock;

    // all of these below are guarded by mLock
    std::mutex mLock;
    std::condition_variable mDrained;
    int mActive;
    int mStandby;         // the open lens that is not active, or kNone
    bool mStandbyReady;   // configured and warmed up
    bool mStandbyAfSettled;  // its autofocus has found a focus since it was prepared
    std::chrono::steady_clock::time_point mStandbyReadyAt;  // when it was prepared
    int mStandbyWanted;   // the lens the worker should prepare, kNone or kStop
    std::chrono::steady_clock::time_point mStandbyBlockedUntil;  // after a failure
    bool mWorkerRunning;
    std::thread mWorker;
    PendingMap mInflight;               // requests of the framework
    PendingMap mWarm[LENS_COUNT];       // warm-up requests
    buffer_handle_t mScratch[kScratchBuffers];
    bool mScratchBusy[kScratchBuffers];
    bool mScratchReady;
    int mWarmStream;      // index of the stream the warm-up requests target, or kNone
};

}  // namespace qcamera

#endif  // __QCAMERA3LOGICALDEVICE_H__
