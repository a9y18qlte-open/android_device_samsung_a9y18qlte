// SPDX-License-Identifier: Apache-2.0
// The libcpion calls of liboemcrypto, for a kernel without /dev/ion.
#define LOG_TAG "cpion"
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <android/log.h>
#include "qcom_qsee.h"

#define API __attribute__((visibility("default")))
#define ALOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

struct cp_ion_buffer {
    int32_t handle;
    int32_t fd;
};

API int cp_ion_open(void)
{
    int fd = open("/dev/qcom_widevine", O_RDWR | O_CLOEXEC);

    if (fd < 0) ALOGE("cannot open /dev/qcom_widevine: %s", strerror(errno));
    return fd;
}

API int cp_ion_close(int fd)
{
    return fd >= 0 ? close(fd) : 0;
}

API int cp_ion_alloc(int fd, size_t size, size_t align, unsigned int heaps, unsigned int flags,
                     struct cp_ion_buffer *buffer)
{
    (void)align, (void)heaps, (void)flags;
    if (fd < 0 || !buffer || !size || size > QCOM_WIDEVINE_SHARED_SIZE) return -1;

    buffer->handle = 0;
    buffer->fd = ioctl(fd, QCOM_WIDEVINE_ALLOCATE);
    if (buffer->fd < 0) {
        ALOGE("cannot allocate the shared buffer: %s", strerror(errno));
        return -1;
    }
    buffer->handle = 1;
    return 0;
}

API int cp_ion_free(int fd, struct cp_ion_buffer *buffer)
{
    if (fd < 0 || !buffer) return -1;
    if (buffer->fd >= 0) close(buffer->fd);
    buffer->fd = -1;
    buffer->handle = 0;
    return 0;
}

API int cp_mmap(void **address, size_t size, int fd)
{
    if (!address || fd < 0) return -1;
    *address = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (*address == MAP_FAILED) {
        ALOGE("cannot map the shared buffer: %s", strerror(errno));
        *address = NULL;
        return -1;
    }
    return 0;
}

API int cp_unmap(void *address, size_t size)
{
    return address ? munmap(address, size) : -1;
}
