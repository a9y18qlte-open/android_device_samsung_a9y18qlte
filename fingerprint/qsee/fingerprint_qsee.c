// SPDX-License-Identifier: Apache-2.0
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "qcom_fingerprint.h"

/*
 * libbauthtzcommon dereferences the public QSEECom handle's shared buffer
 * pointer. Keep its pointer and length at the vendor ABI offsets.
 */
struct QSEECom_handle {
    unsigned char *ion_sbuffer;
    uint32_t sb_length;
    int fd;
};

static int fail(int error)
{
    errno = error;
    return -1;
}

static uint32_t lookup_app(const char *name)
{
    if (!strcmp(name, "dualfp"))
        return QCOM_FINGERPRINT_DUALFP;
    if (!strcmp(name, "authhat"))
        return QCOM_FINGERPRINT_AUTHHAT;
    if (!strcmp(name, "skeymast"))
        return QCOM_FINGERPRINT_SKEYMAST_AUTHHAT;
    return 0;
}

__attribute__((visibility("default")))
int QSEECom_start_app(struct QSEECom_handle **handle, const char *path,
                      const char *name, uint32_t size)
{
    struct QSEECom_handle *session;
    uint32_t app;
    size_t page_size, capacity;
    int error;

    (void)path;

    if (!handle || !name || !size || size > QCOM_FINGERPRINT_BUFFER_SIZE)
        return fail(EINVAL);
    *handle = NULL;

    app = lookup_app(name);
    if (!app)
        return fail(ENOENT);

    session = calloc(1, sizeof(*session));
    if (!session)
        return -1;

    /* The vendor QSEE library exposes a page-rounded ION mapping. */
    page_size = getpagesize();
    capacity = (size + page_size - 1) & ~(page_size - 1);
    error = posix_memalign((void **)&session->ion_sbuffer, page_size, capacity);
    if (error)
        goto free_session;

    session->fd = open("/dev/qcom_fingerprint", O_RDWR | O_CLOEXEC);
    if (session->fd < 0) {
        error = errno;
        goto free_buffer;
    }

    if (ioctl(session->fd, QCOM_FINGERPRINT_START, &app) < 0) {
        error = errno;
        goto close_fd;
    }

    memset(session->ion_sbuffer, 0, capacity);
    session->sb_length = capacity;
    *handle = session;
    return 0;

close_fd:
    close(session->fd);
free_buffer:
    free(session->ion_sbuffer);
free_session:
    free(session);
    return fail(error);
}

__attribute__((visibility("default")))
int QSEECom_start_app_V2(struct QSEECom_handle **handle, const char *name,
                         const void *image, uint32_t image_size, uint32_t size)
{
    (void)name;
    (void)image;
    (void)image_size;
    (void)size;
    if (handle)
        *handle = NULL;
    return fail(ENOTSUP);
}

static bool in_shared_buffer(const struct QSEECom_handle *handle,
                             const void *buffer, uint32_t size)
{
    uintptr_t start = (uintptr_t)handle->ion_sbuffer;
    uintptr_t address = (uintptr_t)buffer;

    return size && size <= handle->sb_length && address >= start &&
           address - start <= handle->sb_length - size;
}

__attribute__((visibility("default")))
int QSEECom_send_cmd(struct QSEECom_handle *handle, void *request,
                     uint32_t request_size, void *response, uint32_t response_size)
{
    if (!handle || !in_shared_buffer(handle, request, request_size) ||
        !in_shared_buffer(handle, response, response_size))
        return fail(EINVAL);

    struct qcom_fingerprint_exchange exchange = {
        .request = (uintptr_t)request,
        .response = (uintptr_t)response,
        .request_size = request_size,
        .response_size = response_size,
    };
    return ioctl(handle->fd, QCOM_FINGERPRINT_EXCHANGE, &exchange);
}

__attribute__((visibility("default")))
int QSEECom_set_bandwidth(struct QSEECom_handle *handle, bool high)
{
    (void)high;
    return handle ? 0 : fail(EINVAL);
}

__attribute__((visibility("default")))
int QSEECom_shutdown_app(struct QSEECom_handle **handle)
{
    if (!handle || !*handle)
        return fail(EINVAL);

    struct QSEECom_handle *session = *handle;
    *handle = NULL;
    int result = close(session->fd);
    int error = errno;

    memset(session->ion_sbuffer, 0, session->sb_length);
    __asm__ __volatile__("" : : "r"(session->ion_sbuffer) : "memory");
    free(session->ion_sbuffer);
    free(session);
    return result < 0 ? fail(error) : 0;
}
