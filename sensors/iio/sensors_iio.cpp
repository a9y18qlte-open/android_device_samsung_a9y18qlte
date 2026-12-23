/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "sensors.iio"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <hardware/hardware.h>
#include <hardware/sensors.h>
#include <linux/qrtr.h>
#include <log/log.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <mutex>
#include <queue>
#include <string>
#include <vector>

namespace {

constexpr char kIioSysfsDir[] = "/sys/bus/iio/devices";
constexpr int kMaxDiscoveryWaitMs = 10000;
constexpr int kDiscoveryPollMs = 100;
constexpr int kDiscoverySettleMs = 500;
constexpr float kProxFarCm = 5.0f;

// QMI service of the DSP's wake-up motion detector (SNS_SAM_WAKE_UP_MOTION_SVC)
constexpr uint32_t kWakeUpMotionService = 0x165;
constexpr uint16_t kSamCancel = 0x00;
constexpr uint16_t kSamEnable = 0x02;
constexpr uint16_t kSamReportInd = 0x05;
constexpr size_t kQmiHeaderSize = 7;
constexpr float kDefaultSmgrScale = 1.0f / 65536.0f;

enum class IioSensorKind {
    ACCEL,
    GYRO,
    MAG,
    PRESSURE,
    PROX,
    LIGHT,
};

enum class VirtualKind {
    ACCEL_UNCAL,
    GYRO_UNCAL,
    MAG_UNCAL,
    STEP_DETECTOR,
    STEP_COUNTER,
    SIGNIFICANT_MOTION,
    TILT_DETECTOR,
    PICK_UP_GESTURE,
};

struct IioSensor {
    int handle;
    IioSensorKind kind;
    std::string iio_name;      // e.g. "iio:device0"
    std::string sysfs_path;    // e.g. "/sys/bus/iio/devices/iio:device0"
    std::string dev_path;      // e.g. "/dev/iio:device0"
    std::string freq_attr;     // e.g. "in_accel_sampling_frequency"
    std::vector<std::string> scan_en_attrs;

    float scale = kDefaultSmgrScale;
    float unit_mult = 1.0f;    // e.g. 100.0 for Gauss->uT, 10.0 for kPa->hPa
    bool has_mount_matrix = false;
    float mount_matrix[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    int max_freq_hz = 200;
    int cur_freq_hz = 50;
    size_t frame_size = 24;

    bool direct_enabled = false;
    int active_users = 0;      // direct_enabled + enabled virtual sensors
    int fd = -1;
    int64_t last_emit_ns = 0;
    bool has_last_value = false;    // on-change sensors only
    float last_value = 0.0f;
};

struct VirtualSensor {
    int handle;
    VirtualKind kind;
    int dep_hw_idx;            // index into HalState::iio_sensors
    bool one_shot = false;
    bool enabled = false;
    int req_freq_hz = 25;
    int64_t last_emit_ns = 0;
    int dsp_fd = -1;           // detected by the DSP instead of from dep_hw_idx
};

struct MotionDetectorState {
    // Step detection
    float lp_mag = 9.81f;
    float prev_hp = 0.0f;
    bool step_armed = false;
    int64_t last_step_ns = 0;
    uint64_t step_count = 0;

    // Pick-up
    float grav[3] = {};        // low-pass filtered acceleration
    float rest[3] = {};        // gravity while the phone last lay still
    bool has_grav = false;
    bool has_rest = false;
    int64_t last_sample_ns = 0;
    int64_t still_since_ns = 0;
    int64_t last_still_ns = 0;
    int pickup_hits = 0;

    // Significant motion / tilt
    float ref_x = 0.0f, ref_y = 0.0f, ref_z = 9.81f;
    bool has_ref = false;
    int64_t last_sig_ns = 0;
    int motion_hits = 0;
};

int64_t get_boottime_ns() {
    struct timespec ts {};
    clock_gettime(CLOCK_BOOTTIME, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}

bool read_sysfs_str(const std::string& path, std::string* out) {
    int fd = open(path.c_str(), O_RDONLY);
    if (fd < 0) return false;
    char buf[256] = {};
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return false;
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' ')) {
        buf[--n] = '\0';
    }
    *out = buf;
    return true;
}

bool write_sysfs_str(const std::string& path, const std::string& val) {
    int fd = open(path.c_str(), O_WRONLY);
    if (fd < 0) {
        ALOGE("Failed to open %s for write: %s", path.c_str(), strerror(errno));
        return false;
    }
    ssize_t n = write(fd, val.c_str(), val.size());
    int err = errno;
    close(fd);
    if (n < 0) {
        ALOGE("Failed to write '%s' to %s: %s", val.c_str(), path.c_str(), strerror(err));
        return false;
    }
    return true;
}

float read_sysfs_float(const std::string& path, float fallback) {
    std::string s;
    if (!read_sysfs_str(path, &s)) return fallback;
    char* end = nullptr;
    float v = strtof(s.c_str(), &end);
    return (end != s.c_str()) ? v : fallback;
}

void read_mount_matrix(const std::string& sysfs_path, const char* attr, IioSensor* s) {
    std::string raw;
    if (!read_sysfs_str(sysfs_path + "/" + attr, &raw) &&
        !read_sysfs_str(sysfs_path + "/in_mount_matrix", &raw) &&
        !read_sysfs_str(sysfs_path + "/mount_matrix", &raw)) {
        return;
    }
    float m[9];
    if (sscanf(raw.c_str(), "%f, %f, %f; %f, %f, %f; %f, %f, %f",
               &m[0], &m[1], &m[2], &m[3], &m[4], &m[5], &m[6], &m[7], &m[8]) == 9) {
        memcpy(s->mount_matrix, m, sizeof(m));
        s->has_mount_matrix = true;
    }
}

int read_max_freq(const std::string& sysfs_path, const std::string& avail_attr, int fallback) {
    std::string raw;
    if (!read_sysfs_str(sysfs_path + "/" + avail_attr, &raw)) return fallback;
    int min_f = 0, step_f = 0, max_f = 0;
    if (sscanf(raw.c_str(), "[%d %d %d]", &min_f, &step_f, &max_f) == 3 && max_f > 0) {
        return max_f;
    }
    int best = fallback;
    const char* p = raw.c_str();
    while (*p) {
        char* end = nullptr;
        long v = strtol(p, &end, 10);
        if (end == p) {
            ++p;
            continue;
        }
        if (v > best) best = static_cast<int>(v);
        p = end;
    }
    return best > 0 ? best : fallback;
}

struct SensorTemplate {
    const char* iio_dev_name;
    IioSensorKind kind;
    const char* android_name;
    int type;
    const char* string_type;
    const char* prefix;
    float max_range;
    float resolution;
    float power_ma;
    float unit_mult;
    uint32_t flags;
    size_t frame_size;
};

constexpr SensorTemplate kTemplates[] = {
    {
        "qcom-smgr-accel", IioSensorKind::ACCEL,
        "QCOM SMGR Accelerometer", SENSOR_TYPE_ACCELEROMETER,
        SENSOR_STRING_TYPE_ACCELEROMETER, "in_accel",
        78.4532f, 0.001f, 0.25f, 1.0f,
        SENSOR_FLAG_CONTINUOUS_MODE, 24,
    },
    {
        "qcom-smgr-gyro", IioSensorKind::GYRO,
        "QCOM SMGR Gyroscope", SENSOR_TYPE_GYROSCOPE,
        SENSOR_STRING_TYPE_GYROSCOPE, "in_anglvel",
        34.9066f, 0.001f, 3.0f, 1.0f,
        SENSOR_FLAG_CONTINUOUS_MODE, 24,
    },
    {
        "qcom-smgr-mag", IioSensorKind::MAG,
        "QCOM SMGR Magnetometer", SENSOR_TYPE_MAGNETIC_FIELD,
        SENSOR_STRING_TYPE_MAGNETIC_FIELD, "in_magn",
        4900.0f, 0.01f, 1.5f, 100.0f, // Gauss -> uT
        SENSOR_FLAG_CONTINUOUS_MODE, 24,
    },
    {
        "qcom-smgr-pressure", IioSensorKind::PRESSURE,
        "QCOM SMGR Pressure", SENSOR_TYPE_PRESSURE,
        SENSOR_STRING_TYPE_PRESSURE, "in_pressure",
        1200.0f, 0.01f, 0.1f, 10.0f, // kPa -> hPa
        SENSOR_FLAG_CONTINUOUS_MODE, 16,
    },
    {
        "qcom-smgr-prox", IioSensorKind::PROX,
        "QCOM SMGR Proximity", SENSOR_TYPE_PROXIMITY,
        SENSOR_STRING_TYPE_PROXIMITY, "in_proximity",
        kProxFarCm, kProxFarCm, 0.5f, 1.0f,
        SENSOR_FLAG_ON_CHANGE_MODE | SENSOR_FLAG_WAKE_UP, 16,
    },
    {
        "qcom-smgr-light", IioSensorKind::LIGHT,
        "QCOM SMGR Light", SENSOR_TYPE_LIGHT,
        SENSOR_STRING_TYPE_LIGHT, "in_illuminance",
        65535.0f, 1.0f, 0.5f, 1.0f,
        SENSOR_FLAG_ON_CHANGE_MODE, 16,
    },
};

struct HalState {
    std::mutex lock;
    bool discovered = false;
    std::vector<IioSensor> iio_sensors;
    std::vector<VirtualSensor> virtual_sensors;
    std::vector<sensor_t> sensor_list;
    std::queue<sensors_event_t> pending_events;
    MotionDetectorState motion;
    int wake_fd = -1;
};

HalState& get_state() {
    static HalState state;
    return state;
}

void add_virtual_sensor(HalState& st, VirtualKind kind, int dep_hw_idx, int* next_handle,
                        const char* name, int type, const char* string_type,
                        float max_range, float resolution, float power,
                        int32_t min_delay, int32_t max_delay, uint32_t flags,
                        bool one_shot = false) {
    VirtualSensor vs;
    vs.handle = (*next_handle)++;
    vs.kind = kind;
    vs.dep_hw_idx = dep_hw_idx;
    vs.one_shot = one_shot;
    vs.req_freq_hz = (min_delay > 0) ? 50 : 25;

    sensor_t info = {};
    info.name = name;
    info.vendor = "Qualcomm";
    info.version = 1;
    info.handle = vs.handle;
    info.type = type;
    info.stringType = string_type;
    info.maxRange = max_range;
    info.resolution = resolution;
    info.power = power;
    info.minDelay = min_delay;
    info.maxDelay = max_delay;
    info.flags = flags;

    st.virtual_sensors.push_back(vs);
    st.sensor_list.push_back(info);
}

int count_smgr_devices() {
    DIR* dir = opendir(kIioSysfsDir);
    if (!dir) return 0;

    int count = 0;
    struct dirent* de;
    while ((de = readdir(dir)) != nullptr) {
        std::string name;
        if (strncmp(de->d_name, "iio:device", 10) != 0 ||
            !read_sysfs_str(std::string(kIioSysfsDir) + "/" + de->d_name + "/name", &name)) {
            continue;
        }
        for (const auto& tmpl : kTemplates) {
            if (name == tmpl.iio_dev_name) ++count;
        }
    }
    closedir(dir);
    return count;
}

void discover_sensors_locked(HalState& st) {
    if (st.discovered) return;

    int next_handle = 1;
    auto scan_once = [&]() {
        DIR* dir = opendir(kIioSysfsDir);
        if (!dir) return;

        std::vector<std::string> entries;
        struct dirent* de;
        while ((de = readdir(dir)) != nullptr) {
            if (strncmp(de->d_name, "iio:device", 10) == 0) {
                entries.emplace_back(de->d_name);
            }
        }
        closedir(dir);
        std::sort(entries.begin(), entries.end());

        for (const auto& entry : entries) {
            std::string sysfs = std::string(kIioSysfsDir) + "/" + entry;
            std::string dev_name;
            if (!read_sysfs_str(sysfs + "/name", &dev_name)) continue;

            for (const auto& tmpl : kTemplates) {
                if (dev_name != tmpl.iio_dev_name) continue;

                IioSensor s;
                s.handle = next_handle++;
                s.kind = tmpl.kind;
                s.iio_name = entry;
                s.sysfs_path = sysfs;
                s.dev_path = "/dev/" + entry;
                s.freq_attr = std::string(tmpl.prefix) + "_sampling_frequency";
                s.unit_mult = tmpl.unit_mult;
                s.frame_size = tmpl.frame_size;

                s.scale = read_sysfs_float(sysfs + "/" + tmpl.prefix + "_scale",
                                           kDefaultSmgrScale);

                if (tmpl.kind == IioSensorKind::ACCEL ||
                    tmpl.kind == IioSensorKind::GYRO ||
                    tmpl.kind == IioSensorKind::MAG) {
                    std::string mm_attr = std::string(tmpl.prefix) + "_mount_matrix";
                    read_mount_matrix(sysfs, mm_attr.c_str(), &s);
                    s.scan_en_attrs = {
                        std::string("scan_elements/") + tmpl.prefix + "_x_en",
                        std::string("scan_elements/") + tmpl.prefix + "_y_en",
                        std::string("scan_elements/") + tmpl.prefix + "_z_en",
                        "scan_elements/in_timestamp_en",
                    };
                } else {
                    s.scan_en_attrs = {
                        std::string("scan_elements/") + tmpl.prefix + "_en",
                        "scan_elements/in_timestamp_en",
                    };
                }

                s.max_freq_hz = read_max_freq(
                    sysfs, std::string(tmpl.prefix) + "_sampling_frequency_available", 200);
                s.cur_freq_hz = std::min(50, s.max_freq_hz);

                sensor_t info = {};
                info.name = tmpl.android_name;
                info.vendor = "Qualcomm";
                info.version = 1;
                info.handle = s.handle;
                info.type = tmpl.type;
                info.stringType = tmpl.string_type;
                info.maxRange = tmpl.max_range;
                info.resolution = tmpl.resolution;
                info.power = tmpl.power_ma;
                info.minDelay = (tmpl.flags & SENSOR_FLAG_ON_CHANGE_MODE)
                                    ? 0
                                    : static_cast<int32_t>(1000000LL / std::max(1, s.max_freq_hz));
                info.maxDelay = 1000000;
                info.flags = tmpl.flags;

                ALOGI("Discovered %s at %s (handle=%d, scale=%g, max_freq=%d Hz)",
                      tmpl.android_name, sysfs.c_str(), s.handle, s.scale, s.max_freq_hz);

                st.iio_sensors.push_back(std::move(s));
                st.sensor_list.push_back(info);
                break;
            }
        }
    };

    // The kernel registers the sensors one by one, wait until no more show up.
    int found = 0, stable_ms = 0;
    for (int elapsed = 0; elapsed <= kMaxDiscoveryWaitMs; elapsed += kDiscoveryPollMs) {
        int count = count_smgr_devices();
        stable_ms = (count == found) ? stable_ms + kDiscoveryPollMs : 0;
        found = count;
        if (found > 0 && stable_ms >= kDiscoverySettleMs) break;
        usleep(kDiscoveryPollMs * 1000);
    }
    scan_once();

    int accel_idx = -1, gyro_idx = -1, mag_idx = -1;
    for (size_t i = 0; i < st.iio_sensors.size(); ++i) {
        if (st.iio_sensors[i].kind == IioSensorKind::ACCEL) accel_idx = static_cast<int>(i);
        if (st.iio_sensors[i].kind == IioSensorKind::GYRO) gyro_idx = static_cast<int>(i);
        if (st.iio_sensors[i].kind == IioSensorKind::MAG) mag_idx = static_cast<int>(i);
    }

    if (accel_idx >= 0) {
        const int32_t min_delay = static_cast<int32_t>(1000000LL / std::max(1, st.iio_sensors[accel_idx].max_freq_hz));
        add_virtual_sensor(st, VirtualKind::ACCEL_UNCAL, accel_idx, &next_handle,
                           "QCOM SMGR Accelerometer Uncalibrated",
                           SENSOR_TYPE_ACCELEROMETER_UNCALIBRATED,
                           SENSOR_STRING_TYPE_ACCELEROMETER_UNCALIBRATED,
                           78.4532f, 0.001f, 0.25f, min_delay, 1000000,
                           SENSOR_FLAG_CONTINUOUS_MODE);
        add_virtual_sensor(st, VirtualKind::STEP_DETECTOR, accel_idx, &next_handle,
                           "QCOM Step Detector", SENSOR_TYPE_STEP_DETECTOR,
                           SENSOR_STRING_TYPE_STEP_DETECTOR,
                           1.0f, 1.0f, 0.30f, 0, 0,
                           SENSOR_FLAG_SPECIAL_REPORTING_MODE);
        add_virtual_sensor(st, VirtualKind::STEP_COUNTER, accel_idx, &next_handle,
                           "QCOM Step Counter", SENSOR_TYPE_STEP_COUNTER,
                           SENSOR_STRING_TYPE_STEP_COUNTER,
                           1000000.0f, 1.0f, 0.30f, 0, 0,
                           SENSOR_FLAG_ON_CHANGE_MODE);
        add_virtual_sensor(st, VirtualKind::SIGNIFICANT_MOTION, accel_idx, &next_handle,
                           "QCOM Significant Motion", SENSOR_TYPE_SIGNIFICANT_MOTION,
                           SENSOR_STRING_TYPE_SIGNIFICANT_MOTION,
                           1.0f, 1.0f, 0.30f, -1, 0,
                           SENSOR_FLAG_ONE_SHOT_MODE | SENSOR_FLAG_WAKE_UP, true);
        add_virtual_sensor(st, VirtualKind::TILT_DETECTOR, accel_idx, &next_handle,
                           "QCOM Tilt Detector", SENSOR_TYPE_TILT_DETECTOR,
                           SENSOR_STRING_TYPE_TILT_DETECTOR,
                           1.0f, 1.0f, 0.30f, 0, 0,
                           SENSOR_FLAG_SPECIAL_REPORTING_MODE | SENSOR_FLAG_WAKE_UP);
        add_virtual_sensor(st, VirtualKind::PICK_UP_GESTURE, accel_idx, &next_handle,
                           "QCOM Pick Up Gesture", SENSOR_TYPE_PICK_UP_GESTURE,
                           SENSOR_STRING_TYPE_PICK_UP_GESTURE,
                           1.0f, 1.0f, 0.30f, -1, 0,
                           SENSOR_FLAG_ONE_SHOT_MODE | SENSOR_FLAG_WAKE_UP, true);
    }
    if (gyro_idx >= 0) {
        const int32_t min_delay = static_cast<int32_t>(1000000LL / std::max(1, st.iio_sensors[gyro_idx].max_freq_hz));
        add_virtual_sensor(st, VirtualKind::GYRO_UNCAL, gyro_idx, &next_handle,
                           "QCOM SMGR Gyroscope Uncalibrated",
                           SENSOR_TYPE_GYROSCOPE_UNCALIBRATED,
                           SENSOR_STRING_TYPE_GYROSCOPE_UNCALIBRATED,
                           34.9066f, 0.001f, 3.0f, min_delay, 1000000,
                           SENSOR_FLAG_CONTINUOUS_MODE);
    }
    if (mag_idx >= 0) {
        const int32_t min_delay = static_cast<int32_t>(1000000LL / std::max(1, st.iio_sensors[mag_idx].max_freq_hz));
        add_virtual_sensor(st, VirtualKind::MAG_UNCAL, mag_idx, &next_handle,
                           "QCOM SMGR Magnetometer Uncalibrated",
                           SENSOR_TYPE_MAGNETIC_FIELD_UNCALIBRATED,
                           SENSOR_STRING_TYPE_MAGNETIC_FIELD_UNCALIBRATED,
                           4900.0f, 0.01f, 1.5f, min_delay, 1000000,
                           SENSOR_FLAG_CONTINUOUS_MODE);
    }

    if (st.iio_sensors.empty()) {
        ALOGW("No qcom-smgr IIO sensors found after %d ms", kMaxDiscoveryWaitMs);
    }
    st.discovered = true;
}

bool find_dsp_service(uint32_t service, struct sockaddr_qrtr* addr) {
    int fd = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;

    struct timeval timeout = {.tv_sec = 0, .tv_usec = 500000};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));

    struct sockaddr_qrtr ctrl = {};
    socklen_t len = sizeof(ctrl);
    bool found = false;
    if (getsockname(fd, reinterpret_cast<struct sockaddr*>(&ctrl), &len) == 0) {
        ctrl.sq_port = QRTR_PORT_CTRL;
        struct qrtr_ctrl_pkt pkt = {};
        pkt.cmd = QRTR_TYPE_NEW_LOOKUP;
        pkt.server.service = service;
        sendto(fd, &pkt, sizeof(pkt), 0, reinterpret_cast<struct sockaddr*>(&ctrl), sizeof(ctrl));
        // An empty entry ends the list
        while (!found && recv(fd, &pkt, sizeof(pkt), 0) == static_cast<ssize_t>(sizeof(pkt)) &&
               pkt.cmd == QRTR_TYPE_NEW_SERVER && pkt.server.service != 0) {
            if (pkt.server.service != service) continue;
            *addr = {.sq_family = AF_QIPCRTR,
                     .sq_node = pkt.server.node,
                     .sq_port = pkt.server.port};
            found = true;
        }
    }
    close(fd);
    return found;
}

// Returns the value of a QMI TLV, or nullptr
const uint8_t* find_tlv(const uint8_t* msg, size_t size, uint8_t type, size_t min_len) {
    size_t pos = kQmiHeaderSize;
    while (pos + 3 <= size) {
        size_t len = msg[pos + 1] | (msg[pos + 2] << 8);
        if (pos + 3 + len > size) break;
        if (msg[pos] == type) return len >= min_len ? &msg[pos + 3] : nullptr;
        pos += 3 + len;
    }
    return nullptr;
}

// Turns on a detector on the DSP, returns the socket it reports to or -1
int enable_dsp_detector(uint32_t service) {
    struct sockaddr_qrtr addr;
    if (!find_dsp_service(service, &addr)) return -1;

    int fd = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    struct timeval timeout = {.tv_sec = 0, .tv_usec = 500000};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));

    const uint8_t req[] = {
        0, 1, 0, kSamEnable, 0, 8, 0,
        // Notify suspend: application processor, send reports while it is suspended
        0x10, 5, 0, 0, 0, 0, 0, 1,
    };
    uint8_t resp[64];
    ssize_t n = -1;
    if (sendto(fd, req, sizeof(req), 0, reinterpret_cast<struct sockaddr*>(&addr),
               sizeof(addr)) == static_cast<ssize_t>(sizeof(req))) {
        n = recv(fd, resp, sizeof(resp), 0);
    }
    const uint8_t* result = n > 0 ? find_tlv(resp, n, 0x02, 2) : nullptr;
    if (!result || result[0] != 0 || resp[3] != kSamEnable) {
        ALOGE("Failed to enable DSP detector 0x%x", service);
        close(fd);
        return -1;
    }
    return fd;
}

void disable_dsp_detector(uint32_t service, VirtualSensor* vs) {
    if (vs->dsp_fd < 0) return;
    struct sockaddr_qrtr addr;
    if (find_dsp_service(service, &addr)) {
        const uint8_t req[] = {0, 2, 0, kSamCancel, 0, 0, 0};
        sendto(vs->dsp_fd, req, sizeof(req), 0, reinterpret_cast<struct sockaddr*>(&addr),
               sizeof(addr));
    }
    close(vs->dsp_fd);
    vs->dsp_fd = -1;
}

void wake_poll(HalState& st) {
    if (st.wake_fd >= 0) {
        uint64_t one = 1;
        write(st.wake_fd, &one, sizeof(one));
    }
}

int compute_target_freq(const HalState& st, int hw_idx) {
    const auto& hw = st.iio_sensors[hw_idx];
    int target = hw.direct_enabled ? hw.cur_freq_hz : 1;
    for (const auto& vs : st.virtual_sensors) {
        if (vs.enabled && vs.dsp_fd < 0 && vs.dep_hw_idx == hw_idx) {
            target = std::max(target, vs.req_freq_hz);
        }
    }
    return std::clamp(target, 1, hw.max_freq_hz);
}

int sync_hw_sensor_locked(HalState& st, int hw_idx) {
    auto& s = st.iio_sensors[hw_idx];
    int users = s.direct_enabled ? 1 : 0;
    for (const auto& vs : st.virtual_sensors) {
        if (vs.enabled && vs.dsp_fd < 0 && vs.dep_hw_idx == hw_idx) ++users;
    }

    if (users > 0 && s.fd < 0) {
        int target_hz = compute_target_freq(st, hw_idx);
        for (const auto& attr : s.scan_en_attrs) {
            write_sysfs_str(s.sysfs_path + "/" + attr, "1");
        }
        write_sysfs_str(s.sysfs_path + "/" + s.freq_attr, std::to_string(target_hz));
        if (!write_sysfs_str(s.sysfs_path + "/buffer/enable", "1")) {
            return -EIO;
        }
        s.fd = open(s.dev_path.c_str(), O_RDONLY | O_NONBLOCK);
        if (s.fd < 0) {
            ALOGE("Failed to open %s: %s", s.dev_path.c_str(), strerror(errno));
            write_sysfs_str(s.sysfs_path + "/buffer/enable", "0");
            return -errno;
        }
        s.last_emit_ns = 0;
    } else if (users > 0 && s.fd >= 0) {
        int target_hz = compute_target_freq(st, hw_idx);
        write_sysfs_str(s.sysfs_path + "/" + s.freq_attr, std::to_string(target_hz));
    } else if (users == 0 && s.fd >= 0) {
        close(s.fd);
        s.fd = -1;
        write_sysfs_str(s.sysfs_path + "/buffer/enable", "0");
    }

    s.active_users = users;
    return 0;
}

int iio_activate(struct sensors_poll_device_t*, int sensor_handle, int enabled) {
    HalState& st = get_state();
    std::lock_guard<std::mutex> g(st.lock);
    bool en = (enabled != 0);

    for (size_t i = 0; i < st.iio_sensors.size(); ++i) {
        auto& s = st.iio_sensors[i];
        if (s.handle != sensor_handle) continue;
        if (s.direct_enabled == en) return 0;
        s.direct_enabled = en;
        s.last_emit_ns = 0;
        s.has_last_value = false;
        int ret = sync_hw_sensor_locked(st, static_cast<int>(i));
        wake_poll(st);
        return ret;
    }

    for (auto& vs : st.virtual_sensors) {
        if (vs.handle != sensor_handle) continue;
        if (vs.enabled == en) return 0;
        vs.enabled = en;
        vs.last_emit_ns = 0;
        if (en && vs.kind == VirtualKind::STEP_COUNTER) {
            sensors_event_t ev = {};
            ev.version = sizeof(sensors_event_t);
            ev.sensor = vs.handle;
            ev.type = SENSOR_TYPE_STEP_COUNTER;
            ev.timestamp = get_boottime_ns();
            ev.u64.step_counter = st.motion.step_count;
            st.pending_events.push(ev);
        }
        if (en && (vs.kind == VirtualKind::SIGNIFICANT_MOTION ||
                   vs.kind == VirtualKind::TILT_DETECTOR)) {
            st.motion.has_ref = false;
            st.motion.motion_hits = 0;
        }
        if (vs.kind == VirtualKind::PICK_UP_GESTURE) {
            // The DSP also works while we are suspended
            if (en) {
                vs.dsp_fd = enable_dsp_detector(kWakeUpMotionService);
            } else {
                disable_dsp_detector(kWakeUpMotionService, &vs);
            }
            st.motion.has_grav = false;
            st.motion.has_rest = false;
        }
        int ret = sync_hw_sensor_locked(st, vs.dep_hw_idx);
        wake_poll(st);
        return ret;
    }

    return -EINVAL;
}

int iio_set_delay(struct sensors_poll_device_t*, int sensor_handle, int64_t sampling_period_ns) {
    HalState& st = get_state();
    std::lock_guard<std::mutex> g(st.lock);

    for (size_t i = 0; i < st.iio_sensors.size(); ++i) {
        auto& s = st.iio_sensors[i];
        if (s.handle != sensor_handle) continue;

        int freq = 50;
        if (sampling_period_ns > 0) {
            freq = static_cast<int>(1000000000LL / sampling_period_ns);
        }
        s.cur_freq_hz = std::clamp(freq, 1, s.max_freq_hz);
        if (s.active_users > 0) {
            int target_hz = compute_target_freq(st, static_cast<int>(i));
            write_sysfs_str(s.sysfs_path + "/" + s.freq_attr, std::to_string(target_hz));
        }
        return 0;
    }

    for (auto& vs : st.virtual_sensors) {
        if (vs.handle != sensor_handle) continue;
        if (vs.kind == VirtualKind::ACCEL_UNCAL ||
            vs.kind == VirtualKind::GYRO_UNCAL ||
            vs.kind == VirtualKind::MAG_UNCAL) {
            int freq = 50;
            if (sampling_period_ns > 0) {
                freq = static_cast<int>(1000000000LL / sampling_period_ns);
            }
            vs.req_freq_hz = std::clamp(freq, 1, st.iio_sensors[vs.dep_hw_idx].max_freq_hz);
            if (vs.enabled) {
                int target_hz = compute_target_freq(st, vs.dep_hw_idx);
                write_sysfs_str(st.iio_sensors[vs.dep_hw_idx].sysfs_path + "/" +
                                    st.iio_sensors[vs.dep_hw_idx].freq_attr,
                                std::to_string(target_hz));
            }
        }
        return 0;
    }

    return -EINVAL;
}

int iio_batch(struct sensors_poll_device_1* dev, int sensor_handle, int /*flags*/,
              int64_t sampling_period_ns, int64_t /*max_report_latency_ns*/) {
    return iio_set_delay(&dev->v0, sensor_handle, sampling_period_ns);
}

int iio_flush(struct sensors_poll_device_1*, int sensor_handle) {
    HalState& st = get_state();
    std::lock_guard<std::mutex> g(st.lock);

    bool found_enabled = false;
    for (const auto& s : st.iio_sensors) {
        if (s.handle == sensor_handle) {
            if (!s.direct_enabled) return -EINVAL;
            found_enabled = true;
            break;
        }
    }
    if (!found_enabled) {
        for (const auto& vs : st.virtual_sensors) {
            if (vs.handle == sensor_handle) {
                if (!vs.enabled || vs.one_shot) return -EINVAL;
                found_enabled = true;
                break;
            }
        }
    }
    if (!found_enabled) return -EINVAL;

    sensors_event_t ev = {};
    ev.version = META_DATA_VERSION;
    ev.type = SENSOR_TYPE_META_DATA;
    ev.meta_data.what = META_DATA_FLUSH_COMPLETE;
    ev.meta_data.sensor = sensor_handle;
    ev.timestamp = get_boottime_ns();
    st.pending_events.push(ev);
    wake_poll(st);
    return 0;
}

bool decode_frame(const IioSensor& s, const uint8_t* frame, sensors_event_t* ev) {
    memset(ev, 0, sizeof(*ev));
    ev->version = sizeof(sensors_event_t);
    ev->sensor = s.handle;
    ev->timestamp = get_boottime_ns();

    const int32_t* vals = reinterpret_cast<const int32_t*>(frame);
    if (s.kind == IioSensorKind::ACCEL ||
        s.kind == IioSensorKind::GYRO ||
        s.kind == IioSensorKind::MAG) {
        float x = static_cast<float>(vals[0]) * s.scale * s.unit_mult;
        float y = static_cast<float>(vals[1]) * s.scale * s.unit_mult;
        float z = static_cast<float>(vals[2]) * s.scale * s.unit_mult;

        if (s.has_mount_matrix) {
            const float* m = s.mount_matrix;
            float rx = m[0] * x + m[1] * y + m[2] * z;
            float ry = m[3] * x + m[4] * y + m[5] * z;
            float rz = m[6] * x + m[7] * y + m[8] * z;
            x = rx;
            y = ry;
            z = rz;
        }

        if (s.kind == IioSensorKind::ACCEL) {
            ev->type = SENSOR_TYPE_ACCELEROMETER;
            ev->acceleration.x = x;
            ev->acceleration.y = y;
            ev->acceleration.z = z;
            ev->acceleration.status = SENSOR_STATUS_ACCURACY_HIGH;
        } else if (s.kind == IioSensorKind::GYRO) {
            ev->type = SENSOR_TYPE_GYROSCOPE;
            ev->gyro.x = x;
            ev->gyro.y = y;
            ev->gyro.z = z;
            ev->gyro.status = SENSOR_STATUS_ACCURACY_HIGH;
        } else {
            ev->type = SENSOR_TYPE_MAGNETIC_FIELD;
            ev->magnetic.x = x;
            ev->magnetic.y = y;
            ev->magnetic.z = z;
            ev->magnetic.status = SENSOR_STATUS_ACCURACY_HIGH;
        }
        return true;
    }

    if (s.kind == IioSensorKind::PRESSURE) {
        uint32_t raw = *reinterpret_cast<const uint32_t*>(frame);
        ev->type = SENSOR_TYPE_PRESSURE;
        ev->pressure = static_cast<float>(raw) * s.scale * s.unit_mult;
        return true;
    }

    if (s.kind == IioSensorKind::PROX) {
        uint32_t raw = *reinterpret_cast<const uint32_t*>(frame);
        ev->type = SENSOR_TYPE_PROXIMITY;
        // The DSP only tells near (non-zero) from far (0).
        ev->distance = raw ? 0.0f : kProxFarCm;
        return true;
    }

    if (s.kind == IioSensorKind::LIGHT) {
        // The DSP reports whole lux.
        ev->type = SENSOR_TYPE_LIGHT;
        ev->light = static_cast<float>(*reinterpret_cast<const uint32_t*>(frame));
        return true;
    }

    return false;
}

// The phone lay still and was then tilted by more than 25 degrees into a position to look at it
bool detect_pickup(MotionDetectorState& m, float ax, float ay, float az, int64_t now) {
    const float a[3] = {ax, ay, az};
    if (!m.has_grav || now - m.last_sample_ns > 1000000000LL) {
        memcpy(m.grav, a, sizeof(a));
        m.has_grav = true;
        m.has_rest = false;
        m.still_since_ns = now;
        m.last_sample_ns = now;
        m.pickup_hits = 0;
        return false;
    }

    const float dt = (now - m.last_sample_ns) / 1e9f;
    const float alpha = dt / (0.15f + dt);
    m.last_sample_ns = now;
    bool still = true;
    for (int i = 0; i < 3; ++i) {
        if (std::fabs(a[i] - m.grav[i]) > 0.4f) still = false;
        m.grav[i] += alpha * (a[i] - m.grav[i]);
    }

    if (!still) {
        m.still_since_ns = now;
    } else if (now - m.still_since_ns > 600000000LL) {
        memcpy(m.rest, m.grav, sizeof(m.rest));
        m.has_rest = true;
        m.last_still_ns = now;
        m.pickup_hits = 0;
        return false;
    }
    if (!m.has_rest || now - m.last_still_ns > 3000000000LL) {
        m.pickup_hits = 0;
        return false;
    }

    float dot = 0.0f, grav_sq = 0.0f, rest_sq = 0.0f;
    for (int i = 0; i < 3; ++i) {
        dot += m.grav[i] * m.rest[i];
        grav_sq += m.grav[i] * m.grav[i];
        rest_sq += m.rest[i] * m.rest[i];
    }
    const float cos_angle = dot / std::sqrt(std::max(grav_sq * rest_sq, 1.0f));
    // The top edge has to go up, or putting the phone down would count too
    const bool viewing = m.grav[1] > 2.0f && m.grav[1] - m.rest[1] > 2.0f && m.grav[2] > 0.0f &&
                         std::fabs(m.grav[0]) < 7.0f;
    m.pickup_hits = (cos_angle < 0.906f && viewing) ? m.pickup_hits + 1 : 0;
    return m.pickup_hits >= 3;
}

// The DSP reported to the socket of a detector
void handle_dsp_report_locked(HalState& st, VirtualSensor& vs) {
    uint8_t msg[64];
    ssize_t n = recv(vs.dsp_fd, msg, sizeof(msg), MSG_DONTWAIT);
    if (n < 0) {
        if (errno == EAGAIN || errno == EINTR) return;
        // The DSP went away, continue with the accelerometer
        ALOGE("Lost the DSP detector: %s", strerror(errno));
        close(vs.dsp_fd);
        vs.dsp_fd = -1;
        sync_hw_sensor_locked(st, vs.dep_hw_idx);
        return;
    }
    if (n < static_cast<ssize_t>(kQmiHeaderSize) || msg[0] != 4 || msg[3] != kSamReportInd) return;
    const uint8_t* state = find_tlv(msg, n, 0x03, 4);
    if (!state || state[0] != 1) return;

    sensors_event_t ev = {};
    ev.version = sizeof(sensors_event_t);
    ev.sensor = vs.handle;
    ev.type = SENSOR_TYPE_PICK_UP_GESTURE;
    ev.timestamp = get_boottime_ns();
    ev.data[0] = 1.0f;
    st.pending_events.push(ev);
    vs.enabled = false;
    disable_dsp_detector(kWakeUpMotionService, &vs);
}

void process_virtual_sensors_locked(HalState& st, int hw_idx, const sensors_event_t& hw_ev) {
    const auto& hw = st.iio_sensors[hw_idx];
    bool step_detected = false;
    bool sig_motion = false;
    bool tilt_detected = false;
    bool pickup_detected = false;

    if (hw.kind == IioSensorKind::ACCEL) {
        float ax = hw_ev.acceleration.x;
        float ay = hw_ev.acceleration.y;
        float az = hw_ev.acceleration.z;
        float mag = std::sqrt(ax * ax + ay * ay + az * az);

        // Step detection (band-pass peak on accel magnitude)
        st.motion.lp_mag = 0.9f * st.motion.lp_mag + 0.1f * mag;
        float hp = mag - st.motion.lp_mag;
        if (hp > 1.8f) {
            st.motion.step_armed = true;
        } else if (st.motion.step_armed && hp < 0.3f && st.motion.prev_hp >= 0.3f &&
                   (hw_ev.timestamp - st.motion.last_step_ns) > 250000000LL) {
            st.motion.step_armed = false;
            st.motion.last_step_ns = hw_ev.timestamp;
            st.motion.step_count++;
            step_detected = true;
        }
        st.motion.prev_hp = hp;

        // Tilt / Significant motion
        if (!st.motion.has_ref) {
            st.motion.ref_x = ax;
            st.motion.ref_y = ay;
            st.motion.ref_z = az;
            st.motion.has_ref = true;
        } else {
            float ref_mag = std::sqrt(st.motion.ref_x * st.motion.ref_x +
                                      st.motion.ref_y * st.motion.ref_y +
                                      st.motion.ref_z * st.motion.ref_z);
            float dot = (ax * st.motion.ref_x + ay * st.motion.ref_y + az * st.motion.ref_z);
            float cos_a = (mag > 1.0f && ref_mag > 1.0f) ? (dot / (mag * ref_mag)) : 1.0f;

            if (std::fabs(mag - 9.81f) > 2.2f || cos_a < 0.88f) {
                st.motion.motion_hits++;
                if (st.motion.motion_hits >= 5) {
                    sig_motion = true;
                    st.motion.motion_hits = 0;
                }
            } else {
                st.motion.motion_hits = std::max(0, st.motion.motion_hits - 1);
            }

            if (cos_a < 0.819f) { // > ~35 deg
                tilt_detected = true;
                st.motion.ref_x = ax;
                st.motion.ref_y = ay;
                st.motion.ref_z = az;
            }
        }
        pickup_detected = detect_pickup(st.motion, ax, ay, az, hw_ev.timestamp);
    }

    for (auto& vs : st.virtual_sensors) {
        if (!vs.enabled || vs.dsp_fd >= 0 || vs.dep_hw_idx != hw_idx) continue;

        sensors_event_t ev = {};
        ev.version = sizeof(sensors_event_t);
        ev.sensor = vs.handle;
        ev.timestamp = hw_ev.timestamp;

        if (vs.kind == VirtualKind::ACCEL_UNCAL ||
            vs.kind == VirtualKind::GYRO_UNCAL ||
            vs.kind == VirtualKind::MAG_UNCAL) {
            int64_t min_period_ns = 800000000LL / std::max(1, vs.req_freq_hz);
            if (vs.last_emit_ns > 0 && (ev.timestamp - vs.last_emit_ns) < min_period_ns) {
                continue;
            }
            vs.last_emit_ns = ev.timestamp;
            if (vs.kind == VirtualKind::ACCEL_UNCAL) {
                ev.type = SENSOR_TYPE_ACCELEROMETER_UNCALIBRATED;
                ev.uncalibrated_accelerometer.x_uncalib = hw_ev.acceleration.x;
                ev.uncalibrated_accelerometer.y_uncalib = hw_ev.acceleration.y;
                ev.uncalibrated_accelerometer.z_uncalib = hw_ev.acceleration.z;
            } else if (vs.kind == VirtualKind::GYRO_UNCAL) {
                ev.type = SENSOR_TYPE_GYROSCOPE_UNCALIBRATED;
                ev.uncalibrated_gyro.x_uncalib = hw_ev.gyro.x;
                ev.uncalibrated_gyro.y_uncalib = hw_ev.gyro.y;
                ev.uncalibrated_gyro.z_uncalib = hw_ev.gyro.z;
            } else {
                ev.type = SENSOR_TYPE_MAGNETIC_FIELD_UNCALIBRATED;
                ev.uncalibrated_magnetic.x_uncalib = hw_ev.magnetic.x;
                ev.uncalibrated_magnetic.y_uncalib = hw_ev.magnetic.y;
                ev.uncalibrated_magnetic.z_uncalib = hw_ev.magnetic.z;
            }
            st.pending_events.push(ev);
        } else if (vs.kind == VirtualKind::STEP_DETECTOR && step_detected) {
            ev.type = SENSOR_TYPE_STEP_DETECTOR;
            ev.data[0] = 1.0f;
            st.pending_events.push(ev);
        } else if (vs.kind == VirtualKind::STEP_COUNTER && step_detected) {
            ev.type = SENSOR_TYPE_STEP_COUNTER;
            ev.u64.step_counter = st.motion.step_count;
            st.pending_events.push(ev);
        } else if (vs.kind == VirtualKind::SIGNIFICANT_MOTION && sig_motion) {
            ev.type = SENSOR_TYPE_SIGNIFICANT_MOTION;
            ev.data[0] = 1.0f;
            st.pending_events.push(ev);
            vs.enabled = false;
            sync_hw_sensor_locked(st, vs.dep_hw_idx);
        } else if (vs.kind == VirtualKind::TILT_DETECTOR && tilt_detected) {
            ev.type = SENSOR_TYPE_TILT_DETECTOR;
            ev.data[0] = 1.0f;
            st.pending_events.push(ev);
        } else if (vs.kind == VirtualKind::PICK_UP_GESTURE && pickup_detected) {
            ev.type = SENSOR_TYPE_PICK_UP_GESTURE;
            ev.data[0] = 1.0f;
            st.pending_events.push(ev);
            vs.enabled = false;
            sync_hw_sensor_locked(st, vs.dep_hw_idx);
        }
    }
}

int iio_poll(struct sensors_poll_device_t*, sensors_event_t* data, int count) {
    if (count <= 0) return 0;
    HalState& st = get_state();

    while (true) {
        std::vector<struct pollfd> pfds;
        std::vector<int> hw_indices;
        int emitted = 0;

        {
            std::lock_guard<std::mutex> g(st.lock);
            while (!st.pending_events.empty() && emitted < count) {
                data[emitted++] = st.pending_events.front();
                st.pending_events.pop();
            }
            if (emitted > 0) return emitted;

            pfds.push_back({st.wake_fd, POLLIN, 0});
            hw_indices.push_back(-1);
            for (size_t i = 0; i < st.iio_sensors.size(); ++i) {
                const auto& s = st.iio_sensors[i];
                if (s.active_users > 0 && s.fd >= 0) {
                    pfds.push_back({s.fd, POLLIN, 0});
                    hw_indices.push_back(static_cast<int>(i));
                }
            }
            for (const auto& vs : st.virtual_sensors) {
                if (vs.dsp_fd >= 0) {
                    pfds.push_back({vs.dsp_fd, POLLIN, 0});
                    hw_indices.push_back(-1);
                }
            }
        }

        int ret = poll(pfds.data(), pfds.size(), -1);
        if (ret < 0) {
            if (errno == EINTR) continue;
            return -errno;
        }

        if (pfds[0].revents & POLLIN) {
            uint64_t val;
            read(st.wake_fd, &val, sizeof(val));
        }

        std::lock_guard<std::mutex> g(st.lock);
        for (size_t i = 1; i < pfds.size() && emitted < count; ++i) {
            int hw_idx = hw_indices[i];
            if (hw_idx < 0) {
                if (!(pfds[i].revents & (POLLIN | POLLERR | POLLHUP))) continue;
                for (auto& vs : st.virtual_sensors) {
                    if (vs.dsp_fd == pfds[i].fd) handle_dsp_report_locked(st, vs);
                }
                continue;
            }
            if (!(pfds[i].revents & POLLIN)) continue;

            auto& s = st.iio_sensors[hw_idx];
            if (s.active_users == 0 || s.fd < 0) continue;

            uint8_t buf[256];
            size_t to_read = sizeof(buf) - (sizeof(buf) % s.frame_size);
            ssize_t n = read(s.fd, buf, to_read);
            if (n <= 0) continue;

            int64_t min_period_ns = (s.kind == IioSensorKind::PROX)
                                        ? 0
                                        : (800000000LL / std::max(1, s.cur_freq_hz));
            for (ssize_t off = 0; off + static_cast<ssize_t>(s.frame_size) <= n;
                 off += static_cast<ssize_t>(s.frame_size)) {
                sensors_event_t ev;
                if (!decode_frame(s, buf + off, &ev)) continue;

                process_virtual_sensors_locked(st, hw_idx, ev);

                if (s.direct_enabled &&
                    (min_period_ns == 0 || s.last_emit_ns == 0 ||
                     (ev.timestamp - s.last_emit_ns) >= min_period_ns)) {
                    // The DSP sends samples periodically, also for on-change sensors.
                    if (s.kind == IioSensorKind::PROX || s.kind == IioSensorKind::LIGHT) {
                        if (s.has_last_value && s.last_value == ev.data[0]) continue;
                        s.has_last_value = true;
                        s.last_value = ev.data[0];
                    }
                    s.last_emit_ns = ev.timestamp;
                    if (emitted < count) {
                        data[emitted++] = ev;
                    } else {
                        st.pending_events.push(ev);
                    }
                }
            }
        }

        while (!st.pending_events.empty() && emitted < count) {
            data[emitted++] = st.pending_events.front();
            st.pending_events.pop();
        }

        if (emitted > 0) return emitted;
    }
}

int iio_close(struct hw_device_t* dev) {
    HalState& st = get_state();
    std::lock_guard<std::mutex> g(st.lock);
    for (auto& vs : st.virtual_sensors) {
        vs.enabled = false;
        disable_dsp_detector(kWakeUpMotionService, &vs);
    }
    for (size_t i = 0; i < st.iio_sensors.size(); ++i) {
        st.iio_sensors[i].direct_enabled = false;
        sync_hw_sensor_locked(st, static_cast<int>(i));
    }
    if (st.wake_fd >= 0) {
        close(st.wake_fd);
        st.wake_fd = -1;
    }
    delete reinterpret_cast<sensors_poll_device_1_t*>(dev);
    return 0;
}

int iio_open(const struct hw_module_t* module, const char* /*id*/, struct hw_device_t** device) {
    HalState& st = get_state();
    std::lock_guard<std::mutex> g(st.lock);
    discover_sensors_locked(st);
    if (st.wake_fd < 0) {
        st.wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    }

    auto* dev = new sensors_poll_device_1_t{};
    dev->common.tag = HARDWARE_DEVICE_TAG;
    dev->common.version = SENSORS_DEVICE_API_VERSION_1_3;
    dev->common.module = const_cast<hw_module_t*>(module);
    dev->common.close = iio_close;
    dev->activate = iio_activate;
    dev->setDelay = iio_set_delay;
    dev->poll = iio_poll;
    dev->batch = iio_batch;
    dev->flush = iio_flush;

    *device = &dev->common;
    return 0;
}

int iio_get_sensors_list(struct sensors_module_t*, struct sensor_t const** list) {
    HalState& st = get_state();
    std::lock_guard<std::mutex> g(st.lock);
    discover_sensors_locked(st);
    *list = st.sensor_list.empty() ? nullptr : st.sensor_list.data();
    return static_cast<int>(st.sensor_list.size());
}

int iio_set_operation_mode(unsigned int /*mode*/) {
    return 0;
}

struct hw_module_methods_t iio_module_methods = {
    .open = iio_open,
};

}  // namespace

struct sensors_module_t HAL_MODULE_INFO_SYM = {
    .common = {
        .tag = HARDWARE_MODULE_TAG,
        .module_api_version = SENSORS_MODULE_API_VERSION_0_1,
        .hal_api_version = HARDWARE_HAL_API_VERSION,
        .id = SENSORS_HARDWARE_MODULE_ID,
        .name = "IIO Sensors HAL",
        .author = "The LineageOS Project",
        .methods = &iio_module_methods,
    },
    .get_sensors_list = iio_get_sensors_list,
    .set_operation_mode = iio_set_operation_mode,
};
