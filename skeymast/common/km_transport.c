/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include "km_transport.h"
#include "qcom_skeymast.h"

#include <android/log.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define LOG_TAG "km_tz_oss"

struct skeymast_frame {
    uint64_t length;
    uint8_t der[QCOM_SKEYMAST_FRAME_SIZE - sizeof(uint64_t)];
};

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned int references;
static int device_fd = -1;
static struct skeymast_frame request;
static struct skeymast_frame response;

int km_tz_open(void) {
    int ret = 0;

    pthread_mutex_lock(&lock);
    if (device_fd < 0) {
        device_fd = open("/dev/qcom_skeymast", O_RDWR | O_CLOEXEC);
        if (device_fd < 0) {
            __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, "open skeymast: %s", strerror(errno));
            ret = -1;
            goto done;
        }
    }
    references++;

done:
    pthread_mutex_unlock(&lock);
    return ret;
}

int km_tz_close(void) {
    int ret = 0;

    pthread_mutex_lock(&lock);
    if (references && --references == 0) {
        ret = close(device_fd);
        device_fd = -1;
    }
    pthread_mutex_unlock(&lock);

    return ret;
}

int km_tz_transact(const km_indata *in, km_outdata *out) {
    struct qcom_skeymast_exchange exchange = {
        .request = (uintptr_t)&request,
        .response = (uintptr_t)&response,
        .response_size = sizeof(response),
    };
    uint32_t der_length;
    int ret;

    if (!in || !out) return -1;

    pthread_mutex_lock(&lock);
    if (device_fd < 0) {
        ret = KM_ERR_NOT_CONNECTED;
        goto done;
    }

    if (km_indata_encode(in, request.der, sizeof(request.der), &der_length) != 0) {
        ret = KM_ERR_INVALID_PARAM;
        goto done;
    }

    request.length = der_length;
    exchange.request_size = sizeof(request.length) + der_length;
    int received = ioctl(device_fd, QCOM_SKEYMAST_EXCHANGE, &exchange);
    if (received < 0) {
        __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, "skeymast exchange: %s", strerror(errno));
        ret = KM_ERR_COMM_FAILED;
        goto done;
    }

    if (!response.length || response.length > sizeof(response.der) ||
        (size_t)received != sizeof(response.length) + response.length) {
        ret = KM_ERR_COMM_FAILED;
        goto done;
    }

    ret = km_outdata_decode(response.der, response.length, out);
    if (ret) {
        km_outdata_release(out);
        ret = KM_ERR_COMM_FAILED;
    }

done:
    memset_explicit(&request, 0, sizeof(request));
    memset_explicit(&response, 0, sizeof(response));
    pthread_mutex_unlock(&lock);
    return ret;
}
