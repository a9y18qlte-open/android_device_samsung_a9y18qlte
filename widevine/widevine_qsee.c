// SPDX-License-Identifier: Apache-2.0
// The libQSEEComAPI calls of liboemcrypto on top of /dev/qcom_widevine. The files
// of the trusted app are served by widevine_files.
#define LOG_TAG "QSEEComWidevine"
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/system_properties.h>
#include <unistd.h>
#include <android/log.h>
#include "qcom_qsee.h"

#define API __attribute__((visibility("default")))
#define ALOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)
#define ALOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

// Callers only know the first member.
struct QSEECom_handle {
    unsigned char *ion_sbuffer;
    int fd;
};

struct QSEECom_ion_fd_data {
    int32_t fd;
    uint32_t cmd_buf_offset;
};

struct QSEECom_ion_fd_info {
    struct QSEECom_ion_fd_data data[QCOM_WIDEVINE_MAX_BUFFERS];
};

// Without the trusted app the Widevine plugin falls back to L3.
static bool l1_disabled(void)
{
    char value[PROP_VALUE_MAX] = "";

    __system_property_get("persist.vendor.widevine.force_l3", value);
    return !strcmp(value, "1") || !strcmp(value, "true");
}

API int QSEECom_start_app(struct QSEECom_handle **out, const char *path, const char *name,
                          uint32_t size)
{
    struct QSEECom_handle *handle;

    (void)path;
    if (!out || !name || strcmp(name, "widevine")) return -EINVAL;
    if (l1_disabled()) {
        ALOGI("L1 is turned off");
        return -EPERM;
    }

    handle = calloc(1, sizeof(*handle));
    if (!handle) return -ENOMEM;
    handle->fd = -1;
    handle->ion_sbuffer = calloc(1, size);
    if (handle->ion_sbuffer) handle->fd = open("/dev/qcom_widevine", O_RDWR | O_CLOEXEC);
    if (handle->fd < 0 || ioctl(handle->fd, QCOM_WIDEVINE_START)) {
        int error = errno;

        ALOGE("cannot start %s: %s", name, strerror(error));
        if (handle->fd >= 0) close(handle->fd);
        free(handle->ion_sbuffer);
        free(handle);
        return -error;
    }
    ALOGI("%s started", name);
    *out = handle;
    return 0;
}

API int QSEECom_shutdown_app(struct QSEECom_handle **handle)
{
    if (!handle || !*handle) return -EINVAL;
    close((*handle)->fd);
    free((*handle)->ion_sbuffer);
    free(*handle);
    *handle = NULL;
    return 0;
}

static int exchange(struct QSEECom_handle *handle, void *request, uint32_t request_size,
                    void *response, uint32_t response_size,
                    const struct QSEECom_ion_fd_info *info)
{
    struct qcom_widevine_shared_exchange data = {
        .exchange = { (uintptr_t)request, (uintptr_t)response, request_size, response_size },
    };
    uint32_t command = 0;
    int ret;

    if (!handle || !request || !response) return -EINVAL;
    if (request_size >= sizeof(command)) memcpy(&command, request, sizeof(command));

    for (int i = 0; i < QCOM_WIDEVINE_MAX_BUFFERS; i++) {
        // An unused entry is all zeroes.
        bool used = info && info->data[i].fd > 0;

        data.buffers[i].fd = used ? info->data[i].fd : -1;
        data.buffers[i].offset = used ? info->data[i].cmd_buf_offset : 0;
    }

    do {
        ret = info ? ioctl(handle->fd, QCOM_WIDEVINE_EXCHANGE_SHARED, &data)
                   : ioctl(handle->fd, QCOM_WIDEVINE_EXCHANGE, &data.exchange);
    } while (ret && errno == EINTR);
    if (ret) {
        ret = -errno;
        ALOGE("command %#x failed: %s", command, strerror(-ret));
    }
    return ret;
}

API int QSEECom_send_cmd(struct QSEECom_handle *handle, void *request, uint32_t request_size,
                         void *response, uint32_t response_size)
{
    return exchange(handle, request, request_size, response, response_size, NULL);
}

API int QSEECom_send_modified_cmd_64(struct QSEECom_handle *handle, void *request,
                                     uint32_t request_size, void *response,
                                     uint32_t response_size, struct QSEECom_ion_fd_info *info)
{
    if (!info) return -EINVAL;
    return exchange(handle, request, request_size, response, response_size, info);
}

// Only for 32-bit apps. The Widevine app of this device is a 64-bit one.
API int QSEECom_send_modified_cmd(struct QSEECom_handle *handle, void *request,
                                  uint32_t request_size, void *response, uint32_t response_size,
                                  struct QSEECom_ion_fd_info *info)
{
    (void)handle, (void)request, (void)request_size;
    (void)response, (void)response_size, (void)info;
    ALOGE("32-bit addresses are not supported");
    return -EOPNOTSUPP;
}

API int QSEECom_scale_bus_bandwidth(struct QSEECom_handle *handle, int mode)
{
    (void)handle, (void)mode;
    return 0;
}
