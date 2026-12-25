/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "a9y18qlte_bokeh_helper"

#include <dlfcn.h>
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <log/log.h>

#define BOKEH_REQ_MAGIC 0x31484b42u
#define BOKEH_RESP_MAGIC 0x31524b42u
#define BOKEH_PROTO_VERSION 1u
#define BOKEH_FLAG_NV12 (1u << 0)

#define BOKEH_MAX_DIM 4096u
#define BOKEH_MAX_CAL 65536u

#define ASVL_PAF_NV12 0x801u
#define ASVL_PAF_NV21 0x802u
#define ARC_DCIR_NORMAL_MODE 1

static const char *const kArcSoftPath = "/vendor/lib/libdualcam_refocus.so";

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t main_w;
    uint32_t main_h;
    uint32_t aux_w;
    uint32_t aux_h;
    uint32_t main_crop_w;
    uint32_t main_crop_h;
    uint32_t aux_crop_w;
    uint32_t aux_crop_h;
    uint32_t cal_size;
    int32_t focus_x;
    int32_t focus_y;
    int32_t blur;
    float fov;
    uint32_t flags;
} BokehRequestHeader;

typedef struct {
    uint32_t magic;
    int32_t status;
    uint32_t out_w;
    uint32_t out_h;
    uint32_t out_bytes;
} BokehResponseHeader;

typedef struct {
    uint32_t u32PixelArrayFormat;
    int32_t i32Width;
    int32_t i32Height;
    uint8_t *ppu8Plane[4];
    int32_t pi32Pitch[4];
} ASVLOFFSCREEN;

typedef struct {
    void *pCalibData;
    int32_t i32CalibDataSize;
} ARC_DC_CALDATA;

typedef struct {
    int32_t i32MainWidth_CropNoScale;
    int32_t i32MainHeight_CropNoScale;
    int32_t i32AuxWidth_CropNoScale;
    int32_t i32AuxHeight_CropNoScale;
} ARC_REFOCUSCAMERAIMAGE_PARAM;

typedef struct {
    int32_t i32ImgDegree;
    float fMaxFOV;
    void *prtFaces;
    int32_t *pi32FaceAngles;
    int32_t i32FacesNum;
} ARC_DCIR_PARAM;

typedef struct {
    int32_t x;
    int32_t y;
    int32_t i32BlurIntensity;
} ARC_DCIR_REFOCUS_PARAM;

typedef struct {
    int32_t i32Reserved;
    int32_t i32Width;
    int32_t i32Height;
    void *pData;
    int32_t i32Pad[12];
} ARC_DCIR_DISPARITY;

static void crash_handler(int sig) {
    const char msg[] = "bokeh helper fatal signal\n";
    (void)write(STDERR_FILENO, msg, sizeof(msg) - 1);
    _exit(128 + sig);
}

static int read_all(int fd, void *buf, size_t len) {
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0;
    while (got < len) {
        ssize_t n = read(fd, p + got, len - got);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        got += (size_t)n;
    }
    return 0;
}

static int write_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = write(fd, p + sent, len - sent);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        sent += (size_t)n;
    }
    return 0;
}

static void send_error(int32_t status) {
    BokehResponseHeader resp;
    memset(&resp, 0, sizeof(resp));
    resp.magic = BOKEH_RESP_MAGIC;
    resp.status = status;
    (void)write_all(STDOUT_FILENO, &resp, sizeof(resp));
}

int main(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = crash_handler;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGABRT, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);

    BokehRequestHeader req;
    if (read_all(STDIN_FILENO, &req, sizeof(req)) != 0) {
        ALOGE("short request header");
        send_error(-1);
        return 1;
    }
    if (req.magic != BOKEH_REQ_MAGIC || req.version != BOKEH_PROTO_VERSION ||
        req.main_w == 0 || req.main_h == 0 || req.aux_w == 0 || req.aux_h == 0 ||
        req.main_w > BOKEH_MAX_DIM || req.main_h > BOKEH_MAX_DIM ||
        req.aux_w > BOKEH_MAX_DIM || req.aux_h > BOKEH_MAX_DIM ||
        (req.main_w & 1u) || (req.main_h & 1u) ||
        (req.aux_w & 1u) || (req.aux_h & 1u) ||
        req.cal_size == 0 || req.cal_size > BOKEH_MAX_CAL ||
        req.main_crop_w == 0 || req.main_crop_h == 0 ||
        req.aux_crop_w == 0 || req.aux_crop_h == 0) {
        ALOGE("invalid request header");
        send_error(-2);
        return 2;
    }

    size_t main_bytes = (size_t)req.main_w * req.main_h * 3 / 2;
    size_t aux_bytes = (size_t)req.aux_w * req.aux_h * 3 / 2;
    uint8_t *cal = (uint8_t *)malloc(req.cal_size);
    uint8_t *main_buf = (uint8_t *)malloc(main_bytes);
    uint8_t *aux_buf = (uint8_t *)malloc(aux_bytes);
    uint8_t *out_buf = (uint8_t *)calloc(1, main_bytes);
    if (!cal || !main_buf || !aux_buf || !out_buf) {
        ALOGE("allocation failed");
        send_error(-3);
        free(cal);
        free(main_buf);
        free(aux_buf);
        free(out_buf);
        return 3;
    }

    if (read_all(STDIN_FILENO, cal, req.cal_size) != 0 ||
        read_all(STDIN_FILENO, main_buf, main_bytes) != 0 ||
        read_all(STDIN_FILENO, aux_buf, aux_bytes) != 0) {
        ALOGE("short request payload");
        send_error(-4);
        free(cal);
        free(main_buf);
        free(aux_buf);
        free(out_buf);
        return 4;
    }

    void *lib = dlopen(kArcSoftPath, RTLD_NOW);
    if (!lib) {
        ALOGE("dlopen %s failed: %s", kArcSoftPath, dlerror());
        send_error(-5);
        free(cal);
        free(main_buf);
        free(aux_buf);
        free(out_buf);
        return 5;
    }

    int (*pInit)(void **, int) = dlsym(lib, "ARC_DCIR_Init");
    int (*pUninit)(void **) = dlsym(lib, "ARC_DCIR_Uninit");
    int (*pSetInfo)(void *, ARC_REFOCUSCAMERAIMAGE_PARAM *) =
            dlsym(lib, "ARC_DCIR_SetCameraImageInfo");
    int (*pSetCali)(void *, ARC_DC_CALDATA *) = dlsym(lib, "ARC_DCIR_SetCaliData");
    int (*pCalc)(void *, ASVLOFFSCREEN *, ASVLOFFSCREEN *, ARC_DCIR_PARAM *) =
            dlsym(lib, "ARC_DCIR_CalcDisparityData");
    int (*pGet)(void *, ARC_DCIR_DISPARITY *) = dlsym(lib, "ARC_DCIR_GetDisparityData");
    int (*pProc)(void *, ARC_DCIR_DISPARITY *, ASVLOFFSCREEN *, ARC_DCIR_REFOCUS_PARAM *,
                 ASVLOFFSCREEN *) = dlsym(lib, "ARC_DCIR_Process");
    if (!pInit || !pUninit || !pSetInfo || !pSetCali || !pCalc || !pGet || !pProc) {
        ALOGE("missing ArcSoft symbols");
        dlclose(lib);
        send_error(-6);
        free(cal);
        free(main_buf);
        free(aux_buf);
        free(out_buf);
        return 6;
    }

    uint32_t fmt = (req.flags & BOKEH_FLAG_NV12) ? ASVL_PAF_NV12 : ASVL_PAF_NV21;
    ASVLOFFSCREEN main_img = {
            fmt, (int32_t)req.main_w, (int32_t)req.main_h,
            {main_buf, main_buf + (size_t)req.main_w * req.main_h, NULL, NULL},
            {(int32_t)req.main_w, (int32_t)req.main_w, 0, 0},
    };
    ASVLOFFSCREEN aux_img = {
            fmt, (int32_t)req.aux_w, (int32_t)req.aux_h,
            {aux_buf, aux_buf + (size_t)req.aux_w * req.aux_h, NULL, NULL},
            {(int32_t)req.aux_w, (int32_t)req.aux_w, 0, 0},
    };
    ASVLOFFSCREEN out_img = {
            fmt, (int32_t)req.main_w, (int32_t)req.main_h,
            {out_buf, out_buf + (size_t)req.main_w * req.main_h, NULL, NULL},
            {(int32_t)req.main_w, (int32_t)req.main_w, 0, 0},
    };
    ARC_REFOCUSCAMERAIMAGE_PARAM info = {
            (int32_t)req.main_crop_w, (int32_t)req.main_crop_h,
            (int32_t)req.aux_crop_w, (int32_t)req.aux_crop_h,
    };
    ARC_DC_CALDATA cal_data = {cal, (int32_t)req.cal_size};
    ARC_DCIR_PARAM param;
    memset(&param, 0, sizeof(param));
    param.fMaxFOV = (req.fov > 0.0f && req.fov < 180.0f) ? req.fov : 72.0f;
    ARC_DCIR_DISPARITY disp;
    memset(&disp, 0, sizeof(disp));
    int32_t blur = req.blur;
    if (blur < 0) blur = 0;
    if (blur > 100) blur = 100;
    ARC_DCIR_REFOCUS_PARAM refocus = {req.focus_x, req.focus_y, blur};

    void *engine = NULL;
    int rc = pInit(&engine, ARC_DCIR_NORMAL_MODE);
    if (rc == 0 && engine != NULL) {
        rc = pSetInfo(engine, &info);
    } else if (rc == 0) {
        rc = -7;
    }
    if (rc == 0) rc = pSetCali(engine, &cal_data);
    if (rc == 0) rc = pCalc(engine, &main_img, &aux_img, &param);
    if (rc == 0) rc = pGet(engine, &disp);
    if (rc == 0 && disp.pData != NULL) {
        rc = pProc(engine, &disp, &main_img, &refocus, &out_img);
    } else if (rc == 0) {
        rc = -8;
    }
    if (engine != NULL) {
        (void)pUninit(&engine);
    }
    dlclose(lib);

    if (rc != 0) {
        ALOGE("bokeh failed: rc=%d (0x%x) main=%ux%u aux=%ux%u crop=(%ux%u,%ux%u)",
              rc, (unsigned)rc, req.main_w, req.main_h, req.aux_w, req.aux_h,
              req.main_crop_w, req.main_crop_h, req.aux_crop_w, req.aux_crop_h);
        send_error(rc);
    } else {
        BokehResponseHeader resp;
        resp.magic = BOKEH_RESP_MAGIC;
        resp.status = 0;
        resp.out_w = req.main_w;
        resp.out_h = req.main_h;
        resp.out_bytes = (uint32_t)main_bytes;
        if (write_all(STDOUT_FILENO, &resp, sizeof(resp)) != 0 ||
            write_all(STDOUT_FILENO, out_buf, main_bytes) != 0) {
            ALOGE("failed to write response");
            free(cal);
            free(main_buf);
            free(aux_buf);
            free(out_buf);
            return 9;
        }
    }

    free(cal);
    free(main_buf);
    free(aux_buf);
    free(out_buf);
    return rc == 0 ? 0 : 10;
}
