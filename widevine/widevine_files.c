// SPDX-License-Identifier: Apache-2.0
// File service of the Widevine trusted app.
//
// The trusted app keeps its files in /efs/widevine and asks for them by path.
// The first start copies them to /data and the app only ever gets that copy,
// so nothing in this process can change what the factory stored in EFS.
#define LOG_TAG "widevine_files"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <log/log.h>
#include "qcom_qsee.h"

#define EFS_DIR "/efs/widevine"
#define DATA_DIR "/data/vendor/widevine"
#define FILES_DIR DATA_DIR "/files"
#define IMPORT_DIR DATA_DIR "/import"

#define LISTENER_ID 0x7000
#define LISTENER_SIZE 0x7e000

#define PATH_SIZE 256
#define NAME_SIZE 128
#define DATA_SIZE 0x7d000
// Far above what the app stores, keeps a bad request from filling /data.
#define FILE_LIMIT (1024 * 1024)

enum {
    COMMAND_READ,
    COMMAND_WRITE,
    COMMAND_REMOVE,
    COMMAND_RENAME,
};

struct request {
    uint32_t command;
    char path[PATH_SIZE];
    union {
        char new_path[PATH_SIZE];
        struct {
            uint32_t offset;
            uint32_t count;
            uint32_t backup;
            uint8_t data[];
        } io;
    };
};

struct response {
    uint32_t command;
    int32_t error;
    uint32_t count;
    uint8_t data[];
};

_Static_assert(offsetof(struct request, new_path) == 260, "request layout");
_Static_assert(offsetof(struct request, io.data) == 272, "request layout");
_Static_assert(offsetof(struct response, data) == 12, "response layout");
_Static_assert(offsetof(struct request, io.data) + DATA_SIZE <= LISTENER_SIZE, "write size");
_Static_assert(offsetof(struct response, data) + DATA_SIZE <= LISTENER_SIZE, "read size");

static ssize_t read_all(int fd, void *data, size_t size, off_t offset)
{
    size_t done = 0;

    while (done < size) {
        ssize_t n = TEMP_FAILURE_RETRY(
                pread(fd, (uint8_t *)data + done, size - done, offset + done));

        if (n < 0) return -errno;
        if (!n) break;
        done += n;
    }
    return done;
}

static int write_all(int fd, const void *data, size_t size, off_t offset)
{
    size_t done = 0;

    while (done < size) {
        ssize_t n = TEMP_FAILURE_RETRY(
                pwrite(fd, (const uint8_t *)data + done, size - done, offset + done));

        if (n < 0) return -errno;
        if (!n) return -EIO;
        done += n;
    }
    return 0;
}

static int copy_file(int from_dir, int to_dir, const char *name, const char *new_name)
{
    static uint8_t data[FILE_LIMIT];
    int from, to, error = 0;
    struct stat st;
    ssize_t size;

    from = openat(from_dir, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (from < 0) return -errno;
    if (fstat(from, &st)) {
        error = -errno;
    } else if (!S_ISREG(st.st_mode)) {
        error = -EINVAL;
    } else if (st.st_size > FILE_LIMIT) {
        error = -EFBIG;
    }
    size = error ? error : read_all(from, data, st.st_size, 0);
    close(from);
    if (size < 0) return size;

    to = openat(to_dir, new_name, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (to < 0) {
        error = -errno;
    } else {
        error = write_all(to, data, size, 0);
        if (!error && fsync(to)) error = -errno;
        close(to);
    }
    memset(data, 0, size);
    return error;
}

// The rename at the end makes an interrupted import start over.
static int import_files(void)
{
    int from, to, data, error = 0;
    unsigned int count = 0;
    struct dirent *entry;
    DIR *dir;

    from = open(EFS_DIR, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (from < 0) return -errno;
    if (mkdir(IMPORT_DIR, 0700) && errno != EEXIST) {
        error = -errno;
        close(from);
        return error;
    }
    to = open(IMPORT_DIR, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (to < 0) {
        error = -errno;
        close(from);
        return error;
    }

    dir = fdopendir(from);
    if (!dir) {
        error = -errno;
        close(from);
        close(to);
        return error;
    }
    while (!error && (entry = readdir(dir))) {
        if (entry->d_type != DT_REG) continue;
        error = copy_file(dirfd(dir), to, entry->d_name, entry->d_name);
        count++;
    }
    closedir(dir);
    if (!error && !count) error = -ENOENT;
    if (!error && fsync(to)) error = -errno;
    close(to);
    if (error) return error;

    if (rename(IMPORT_DIR, FILES_DIR)) return -errno;
    data = open(DATA_DIR, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (data >= 0) {
        fsync(data);
        close(data);
    }
    ALOGI("imported %u files", count);
    return 0;
}

static int open_files(void)
{
    int fd = open(FILES_DIR, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    int error;

    if (fd >= 0 || errno != ENOENT) return fd < 0 ? -errno : fd;
    error = import_files();
    if (error) return error;
    fd = open(FILES_DIR, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    return fd < 0 ? -errno : fd;
}

// Accept only the files directly in the directory of the app.
static const char *file_name(const char *path)
{
    static const char prefix[] = EFS_DIR "/";
    size_t length = strnlen(path, PATH_SIZE);
    const char *name = path + sizeof(prefix) - 1;

    if (length == PATH_SIZE || strncmp(path, prefix, sizeof(prefix) - 1)) return NULL;
    if (!*name || *name == '.' || strchr(name, '/') || strlen(name) >= NAME_SIZE) return NULL;
    return name;
}

static int read_file(int dir, const char *name, uint32_t count, uint32_t offset, uint8_t *data)
{
    int fd = openat(dir, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    int size;

    if (fd < 0) return -errno;
    size = read_all(fd, data, count > DATA_SIZE ? DATA_SIZE : count, offset);
    close(fd);
    return size;
}

static int write_file(int dir, const char *name, const struct request *request)
{
    uint32_t count = request->io.count, offset = request->io.offset;
    char backup[NAME_SIZE + 4];
    int fd, error;

    if (count > DATA_SIZE) count = DATA_SIZE;
    if (offset > FILE_LIMIT - count) return -EFBIG;

    if (request->io.backup) {
        snprintf(backup, sizeof(backup), "%s.bak", name);
        error = copy_file(dir, dir, name, backup);
        if (error && error != -ENOENT) return error;
    }

    fd = openat(dir, name, O_WRONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return -errno;
    error = write_all(fd, request->io.data, count, offset);
    if (!error && fsync(fd)) error = -errno;
    close(fd);
    if (!error && fsync(dir)) error = -errno;
    return error ? error : (int)count;
}

// Request and response share the buffer. Returns the size of the response.
static size_t serve(int dir, void *buffer)
{
    struct request *request = buffer;
    struct response *response = buffer;
    uint32_t command = request->command;
    const char *name, *new_name;
    int ret;

    if (command > COMMAND_RENAME) {
        ALOGW("unexpected command %u", command);
        response->error = EOPNOTSUPP;
        response->count = 0;
        return sizeof(*response);
    }

    name = file_name(request->path);
    new_name = command == COMMAND_RENAME ? file_name(request->new_path) : NULL;
    if (!name || (command == COMMAND_RENAME && !new_name)) {
        ALOGW("command %u: path not allowed", command);
        ret = -EACCES;
    } else if (command == COMMAND_READ) {
        // The data of the response starts within the path of the request.
        char copy[NAME_SIZE];

        strlcpy(copy, name, sizeof(copy));
        ret = read_file(dir, copy, request->io.count, request->io.offset, response->data);
    } else if (command == COMMAND_WRITE) {
        ret = write_file(dir, name, request);
    } else {
        ret = command == COMMAND_REMOVE ? unlinkat(dir, name, 0)
                                        : renameat(dir, name, dir, new_name);
        if (!ret) ret = fsync(dir);
        if (ret) ret = -errno;
    }

    if (ret < 0 && ret != -ENOENT) ALOGE("command %u failed: %s", command, strerror(-ret));
    response->error = ret < 0 ? -ret : 0;
    if (command == COMMAND_REMOVE || command == COMMAND_RENAME)
        return offsetof(struct response, count);
    response->count = ret < 0 ? 0 : ret;
    return sizeof(*response) + (command == COMMAND_READ ? response->count : 0);
}

int main(void)
{
    struct qcom_qsee_listener listener = { .id = LISTENER_ID, .size = LISTENER_SIZE };
    struct qcom_qsee_message message = { 0 };
    void *buffer = calloc(1, LISTENER_SIZE);
    int fd, dir;

    if (!buffer) return 1;
    fd = open("/dev/qcom_qsee_listener", O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        ALOGE("cannot open the listener device: %s", strerror(errno));
        goto idle;
    }
    dir = open_files();
    if (dir < 0) {
        ALOGE("no files: %s", strerror(-dir));
        goto idle;
    }
    if (ioctl(fd, QCOM_QSEE_LISTENER_REGISTER, &listener)) {
        ALOGE("cannot register: %s", strerror(errno));
        return 1;
    }

    message.buffer = (uintptr_t)buffer;
    for (;;) {
        message.size = LISTENER_SIZE;
        if (TEMP_FAILURE_RETRY(ioctl(fd, QCOM_QSEE_LISTENER_RECEIVE, &message))) {
            ALOGE("cannot receive: %s", strerror(errno));
            return 1;
        }
        message.size = serve(dir, buffer);
        if (TEMP_FAILURE_RETRY(ioctl(fd, QCOM_QSEE_LISTENER_RESPOND, &message))) {
            ALOGE("cannot respond: %s", strerror(errno));
            return 1;
        }
    }

    // Trying again would not help, and init restarts a service that exits.
idle:
    for (;;) pause();
}
