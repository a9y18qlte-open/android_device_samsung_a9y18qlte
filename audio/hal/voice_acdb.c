/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "audio_hw_mainline"

#include "voice_acdb.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <log/log.h>
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define Q6VOICE_CAL_DEV			"/dev/q6voice_cal"
#define Q6VOICE_CAL_MAX_COL_INFO	324

enum q6voice_cal_type {
	Q6VOICE_CAL_CVP_DEV_CFG = 0,
	Q6VOICE_CAL_CVP_STAT    = 1,
	Q6VOICE_CAL_CVP_VOL     = 2,
	Q6VOICE_CAL_CVS_STAT    = 3,
	Q6VOICE_CAL_AVCS_TOPO   = 4,
};

struct q6voice_cal_blob_uapi {
	uint32_t cal_type;
	uint32_t data_size;
	uint64_t data_ptr;
	uint32_t col_info_size;
	uint8_t  col_info[Q6VOICE_CAL_MAX_COL_INFO];
};

struct q6voice_cal_topo_uapi {
	uint32_t tx_topo;
	uint32_t rx_topo;
};

#define Q6VOICE_IOCTL_MAGIC		'V'
#define Q6VOICE_IOCTL_SET_CAL		_IOW(Q6VOICE_IOCTL_MAGIC, 1, struct q6voice_cal_blob_uapi)
#define Q6VOICE_IOCTL_SET_VOL_STEP	_IOW(Q6VOICE_IOCTL_MAGIC, 2, uint32_t)
#define Q6VOICE_IOCTL_APPLY_CAL		_IO(Q6VOICE_IOCTL_MAGIC, 3)
#define Q6VOICE_IOCTL_SET_TOPO		_IOW(Q6VOICE_IOCTL_MAGIC, 4, struct q6voice_cal_topo_uapi)
#define Q6VOICE_IOCTL_SET_TX_MUTE	_IOW(Q6VOICE_IOCTL_MAGIC, 5, uint32_t)

/* libaudcal.so ioctl command IDs (per-vocoder calibration) */
#define ACDB_CMD_INITIALIZE_V2				0x0001138C
#define ACDB_CMD_GET_VOCPROC_COMMON_TOPOLOGY_ID		0x00011292
#define ACDB_CMD_GET_VOC_PROC_DEVICE_CFG		0x00011397
#define ACDB_CMD_GET_VOC_PROC_DYNAMIC_TABLE		0x00013094
#define ACDB_CMD_GET_VOC_PROC_DYNAMIC_TABLE_SIZE	0x00013095
#define ACDB_CMD_GET_VOC_PROC_STATIC_TABLE		0x00013096
#define ACDB_CMD_GET_VOC_PROC_STATIC_TABLE_SIZE		0x00013097
#define ACDB_CMD_GET_VOC_STREAM_STATIC_TABLE		0x00013098
#define ACDB_CMD_GET_VOC_STREAM_STATIC_TABLE_SIZE	0x00013099
#define ACDB_CMD_GET_VOC_COLUMNS_INFO_V2		0x0001309A
#define ACDB_CMD_GET_VOC_COLUMNS_INFO_SIZE_V2		0x000130A0
#define ACDB_CMD_GET_AVCS_CUSTOM_TOPO_INFO_SIZE		0x0001316D
#define ACDB_CMD_GET_AVCS_CUSTOM_TOPO_INFO		0x000131A3

#define ACDB_VOC_PROC_DYN_TABLE_V2	4
#define ACDB_VOC_PROC_STAT_TABLE_V2	5
#define ACDB_VOC_STREAM2_TABLE_V2	6

typedef int (*acdb_ioctl_fn)(uint32_t cmd_id, uint8_t *req, uint32_t req_size,
			     uint8_t *rsp, uint32_t rsp_size);

struct acdb_init_v2_cmd {
	uint32_t nFiles;
	struct {
		uint32_t fileNameLen;
		char fileName[256];
	} files[20];
};

static const char * const kAcdbFiles[] = {
	"/vendor/etc/audconf/OPEN/Bluetooth_cal.acdb",
	"/vendor/etc/audconf/OPEN/General_cal.acdb",
	"/vendor/etc/audconf/OPEN/Global_cal.acdb",
	"/vendor/etc/audconf/OPEN/Handset_cal.acdb",
	"/vendor/etc/audconf/OPEN/Hdmi_cal.acdb",
	"/vendor/etc/audconf/OPEN/Headset_cal.acdb",
	"/vendor/etc/audconf/OPEN/Speaker_cal.acdb",
};

static pthread_mutex_t g_acdb_lock = PTHREAD_MUTEX_INITIALIZER;
static void *g_audcal_handle;
static acdb_ioctl_fn g_acdb_ioctl;
static int g_cal_fd = -1;
static bool g_cvs_sent;
static bool g_avcs_topo_sent;
static uint32_t g_cur_tx_id;
static uint32_t g_cur_rx_id;

static int ensure_cal_fd(void)
{
	if (g_cal_fd < 0) {
		g_cal_fd = open(Q6VOICE_CAL_DEV, O_RDWR | O_CLOEXEC);
		if (g_cal_fd < 0)
			ALOGW("%s: open %s failed: %s", __func__, Q6VOICE_CAL_DEV, strerror(errno));
	}
	return g_cal_fd;
}

static int fetch_col_info(uint32_t tbl_id, uint32_t tx_id, uint32_t rx_id,
			  uint8_t *col_buf, uint32_t *col_sz)
{
	uint32_t req_sz[3] = { tbl_id, tx_id, rx_id };
	uint32_t sz = 0, used = 0;
	int rc = g_acdb_ioctl(ACDB_CMD_GET_VOC_COLUMNS_INFO_SIZE_V2,
			      (uint8_t *)req_sz, sizeof(req_sz),
			      (uint8_t *)&sz, sizeof(sz));
	if (rc != 0 || sz == 0 || sz > Q6VOICE_CAL_MAX_COL_INFO) {
		ALOGE("%s: tbl=%u size query failed rc=%d sz=%u", __func__, tbl_id, rc, sz);
		return -EINVAL;
	}

	struct {
		uint32_t tbl_id;
		uint32_t tx_id;
		uint32_t rx_id;
		uint32_t buf_len;
		uint8_t *buf;
	} req_data = { tbl_id, tx_id, rx_id, sz, col_buf };

	rc = g_acdb_ioctl(ACDB_CMD_GET_VOC_COLUMNS_INFO_V2,
			  (uint8_t *)&req_data, sizeof(req_data),
			  (uint8_t *)&used, sizeof(used));
	if (rc != 0 || used == 0) {
		ALOGE("%s: tbl=%u data query failed rc=%d used=%u", __func__, tbl_id, rc, used);
		return -EINVAL;
	}
	*col_sz = used;
	return 0;
}

static int send_cal_to_kernel(uint32_t cal_type, const void *data, uint32_t data_sz,
			      const uint8_t *col, uint32_t col_sz)
{
	int fd = ensure_cal_fd();
	if (fd < 0)
		return -ENODEV;

	struct q6voice_cal_blob_uapi blob = {
		.cal_type = cal_type,
		.data_size = data_sz,
		.data_ptr = (uint64_t)(uintptr_t)data,
		.col_info_size = col_sz,
	};
	if (col && col_sz > 0)
		memcpy(blob.col_info, col, col_sz);

	if (ioctl(fd, Q6VOICE_IOCTL_SET_CAL, &blob) < 0) {
		ALOGE("%s: SET_CAL(%u) failed: %s", __func__, cal_type, strerror(errno));
		return -errno;
	}
	return 0;
}

static void send_avcs_topologies_once(void)
{
	if (g_avcs_topo_sent || !g_acdb_ioctl)
		return;

	uint32_t sz = 0, used = 0;
	int rc = g_acdb_ioctl(ACDB_CMD_GET_AVCS_CUSTOM_TOPO_INFO_SIZE,
			      NULL, 0, (uint8_t *)&sz, sizeof(sz));
	if (rc != 0 || sz == 0) {
		ALOGW("%s: AVCS topo size query failed rc=%d sz=%u", __func__, rc, sz);
		return;
	}

	uint8_t *buf = malloc(sz);
	if (!buf)
		return;

	struct {
		uint32_t buf_len;
		uint8_t *buf;
	} req = { sz, buf };
	rc = g_acdb_ioctl(ACDB_CMD_GET_AVCS_CUSTOM_TOPO_INFO,
			  (uint8_t *)&req, sizeof(req),
			  (uint8_t *)&used, sizeof(used));
	if (rc == 0 && used > 0) {
		if (send_cal_to_kernel(Q6VOICE_CAL_AVCS_TOPO, buf, used, NULL, 0) == 0) {
			g_avcs_topo_sent = true;
			ALOGI("%s: registered AVCS custom topologies (%u bytes)", __func__, used);
		}
	}
	free(buf);
}

static void send_cvs_cal_once(void)
{
	if (g_cvs_sent || !g_acdb_ioctl)
		return;

	uint32_t sz = 0, used = 0;
	int rc = g_acdb_ioctl(ACDB_CMD_GET_VOC_STREAM_STATIC_TABLE_SIZE,
			      NULL, 0, (uint8_t *)&sz, sizeof(sz));
	if (rc != 0 || sz == 0) {
		ALOGE("%s: CVS size query failed rc=%d sz=%u", __func__, rc, sz);
		return;
	}

	uint8_t *buf = malloc(sz);
	if (!buf)
		return;

	struct {
		uint32_t buf_len;
		uint8_t *buf;
	} req = { sz, buf };
	rc = g_acdb_ioctl(ACDB_CMD_GET_VOC_STREAM_STATIC_TABLE,
			  (uint8_t *)&req, sizeof(req),
			  (uint8_t *)&used, sizeof(used));
	if (rc == 0 && used > 0) {
		uint8_t col[Q6VOICE_CAL_MAX_COL_INFO];
		uint32_t col_sz = 0;
		if (fetch_col_info(ACDB_VOC_STREAM2_TABLE_V2, 0, 0, col, &col_sz) == 0) {
			if (send_cal_to_kernel(Q6VOICE_CAL_CVS_STAT, buf, used, col, col_sz) == 0) {
				g_cvs_sent = true;
				ALOGI("%s: loaded CVS static cal (%u bytes, %u col)",
				      __func__, used, col_sz);
			}
		}
	}
	free(buf);
}

void voice_acdb_init(void)
{
	pthread_mutex_lock(&g_acdb_lock);
	if (g_acdb_ioctl)
		goto out;

#ifdef __LP64__
	g_audcal_handle = dlopen("/vendor/lib64/libaudcal.so", RTLD_NOW);
#else
	g_audcal_handle = dlopen("/vendor/lib/libaudcal.so", RTLD_NOW);
#endif
	if (!g_audcal_handle) {
		ALOGW("%s: dlopen libaudcal.so failed: %s", __func__, dlerror());
		goto out;
	}

	g_acdb_ioctl = (acdb_ioctl_fn)dlsym(g_audcal_handle, "acdb_ioctl");
	if (!g_acdb_ioctl) {
		ALOGE("%s: dlsym acdb_ioctl failed: %s", __func__, dlerror());
		dlclose(g_audcal_handle);
		g_audcal_handle = NULL;
		goto out;
	}

	struct acdb_init_v2_cmd *init_cmd = calloc(1, sizeof(*init_cmd));
	if (!init_cmd)
		goto out;

	size_t n = sizeof(kAcdbFiles) / sizeof(kAcdbFiles[0]);
	init_cmd->nFiles = (uint32_t)n;
	for (size_t i = 0; i < n; i++) {
		init_cmd->files[i].fileNameLen = (uint32_t)strlen(kAcdbFiles[i]);
		strcpy(init_cmd->files[i].fileName, kAcdbFiles[i]);
	}

	int rc = g_acdb_ioctl(ACDB_CMD_INITIALIZE_V2, (uint8_t *)init_cmd,
			      sizeof(*init_cmd), NULL, 0);
	free(init_cmd);
	if (rc != 0) {
		ALOGE("%s: ACDB_CMD_INITIALIZE_V2 failed: %d", __func__, rc);
		g_acdb_ioctl = NULL;
		dlclose(g_audcal_handle);
		g_audcal_handle = NULL;
		goto out;
	}

	ALOGI("%s: initialized stock ACDB files", __func__);
	send_avcs_topologies_once();
	send_cvs_cal_once();
out:
	pthread_mutex_unlock(&g_acdb_lock);
}

void voice_acdb_deinit(void)
{
	pthread_mutex_lock(&g_acdb_lock);
	if (g_cal_fd >= 0) {
		close(g_cal_fd);
		g_cal_fd = -1;
	}
	if (g_audcal_handle) {
		dlclose(g_audcal_handle);
		g_audcal_handle = NULL;
		g_acdb_ioctl = NULL;
	}
	g_cvs_sent = false;
	g_avcs_topo_sent = false;
	g_cur_tx_id = 0;
	g_cur_rx_id = 0;
	pthread_mutex_unlock(&g_acdb_lock);
}

void voice_acdb_send_cal(uint32_t tx_acdb_id, uint32_t rx_acdb_id, bool apply_now)
{
	pthread_mutex_lock(&g_acdb_lock);
	if (!g_acdb_ioctl)
		goto out;

	send_avcs_topologies_once();
	send_cvs_cal_once();

	if (g_cur_tx_id == tx_acdb_id && g_cur_rx_id == rx_acdb_id)
		goto out;

	int fd = ensure_cal_fd();
	if (fd < 0)
		goto out;

	/* 1. Topologies: query stock ACDB topologies if custom AVCS topologies were registered */
	struct q6voice_cal_topo_uapi topo = { 0x00010F71, 0x00010F77 };
	if (g_avcs_topo_sent) {
		uint32_t tx_t = 0, rx_t = 0;
		if (g_acdb_ioctl(ACDB_CMD_GET_VOCPROC_COMMON_TOPOLOGY_ID,
				 (uint8_t *)&tx_acdb_id, sizeof(tx_acdb_id),
				 (uint8_t *)&tx_t, sizeof(tx_t)) == 0 && tx_t != 0)
			topo.tx_topo = tx_t;
		if (g_acdb_ioctl(ACDB_CMD_GET_VOCPROC_COMMON_TOPOLOGY_ID,
				 (uint8_t *)&rx_acdb_id, sizeof(rx_acdb_id),
				 (uint8_t *)&rx_t, sizeof(rx_t)) == 0 && rx_t != 0)
			topo.rx_topo = rx_t;
	}
	ioctl(fd, Q6VOICE_IOCTL_SET_TOPO, &topo);

	/* A device without calibration must not inherit the previous device's */
	send_cal_to_kernel(Q6VOICE_CAL_CVP_DEV_CFG, NULL, 0, NULL, 0);
	send_cal_to_kernel(Q6VOICE_CAL_CVP_STAT, NULL, 0, NULL, 0);
	send_cal_to_kernel(Q6VOICE_CAL_CVP_VOL, NULL, 0, NULL, 0);

	/* 2. CVP Device Config */
	uint8_t dev_cfg_buf[4096];
	struct {
		uint32_t tx_id, rx_id;
		uint32_t buf_len;
		uint8_t *buf;
	} dev_cfg_req = { tx_acdb_id, rx_acdb_id, sizeof(dev_cfg_buf), dev_cfg_buf };
	uint32_t dev_cfg_used = 0;
	if (g_acdb_ioctl(ACDB_CMD_GET_VOC_PROC_DEVICE_CFG,
			 (uint8_t *)&dev_cfg_req, sizeof(dev_cfg_req),
			 (uint8_t *)&dev_cfg_used, sizeof(dev_cfg_used)) == 0 &&
	    dev_cfg_used > 0) {
		send_cal_to_kernel(Q6VOICE_CAL_CVP_DEV_CFG, dev_cfg_buf,
				   dev_cfg_used, NULL, 0);
	}

	/* 3. CVP Static Calibration */
	uint32_t stat_req_sz[4] = { tx_acdb_id, rx_acdb_id, 48000, 48000 };
	uint32_t stat_sz = 0, stat_used = 0;
	if (g_acdb_ioctl(ACDB_CMD_GET_VOC_PROC_STATIC_TABLE_SIZE,
			 (uint8_t *)stat_req_sz, sizeof(stat_req_sz),
			 (uint8_t *)&stat_sz, sizeof(stat_sz)) == 0 && stat_sz > 0) {
		uint8_t *buf = malloc(stat_sz);
		if (buf) {
			struct {
				uint32_t tx_id, rx_id, tx_sr, rx_sr;
				uint32_t buf_len;
				uint8_t *buf;
			} req = { tx_acdb_id, rx_acdb_id, 48000, 48000, stat_sz, buf };
			uint8_t col[Q6VOICE_CAL_MAX_COL_INFO];
			uint32_t col_sz = 0;
			if (g_acdb_ioctl(ACDB_CMD_GET_VOC_PROC_STATIC_TABLE,
					 (uint8_t *)&req, sizeof(req),
					 (uint8_t *)&stat_used, sizeof(stat_used)) == 0 &&
			    stat_used > 0 &&
			    fetch_col_info(ACDB_VOC_PROC_STAT_TABLE_V2,
					   tx_acdb_id, rx_acdb_id, col, &col_sz) == 0) {
				send_cal_to_kernel(Q6VOICE_CAL_CVP_STAT, buf,
						   stat_used, col, col_sz);
			}
			free(buf);
		}
	}

	/* 4. CVP Dynamic Volume Calibration */
	uint32_t vol_req_sz[3] = { tx_acdb_id, rx_acdb_id, 0 };
	uint32_t vol_sz = 0, vol_used = 0;
	if (g_acdb_ioctl(ACDB_CMD_GET_VOC_PROC_DYNAMIC_TABLE_SIZE,
			 (uint8_t *)vol_req_sz, sizeof(vol_req_sz),
			 (uint8_t *)&vol_sz, sizeof(vol_sz)) == 0 && vol_sz > 0) {
		uint8_t *buf = malloc(vol_sz);
		if (buf) {
			struct {
				uint32_t tx_id, rx_id, feat;
				uint32_t buf_len;
				uint8_t *buf;
			} req = { tx_acdb_id, rx_acdb_id, 0, vol_sz, buf };
			uint8_t col[Q6VOICE_CAL_MAX_COL_INFO];
			uint32_t col_sz = 0;
			if (g_acdb_ioctl(ACDB_CMD_GET_VOC_PROC_DYNAMIC_TABLE,
					 (uint8_t *)&req, sizeof(req),
					 (uint8_t *)&vol_used, sizeof(vol_used)) == 0 &&
			    vol_used > 0 &&
			    fetch_col_info(ACDB_VOC_PROC_DYN_TABLE_V2,
					   tx_acdb_id, rx_acdb_id, col, &col_sz) == 0) {
				send_cal_to_kernel(Q6VOICE_CAL_CVP_VOL, buf,
						   vol_used, col, col_sz);
			}
			free(buf);
		}
	}

	g_cur_tx_id = tx_acdb_id;
	g_cur_rx_id = rx_acdb_id;
	ALOGI("%s: sent ACDB cal (tx=%u, rx=%u, topo=0x%x/0x%x, dev=%u, stat=%u, vol=%u)",
	      __func__, tx_acdb_id, rx_acdb_id, topo.tx_topo, topo.rx_topo,
	      dev_cfg_used, stat_used, vol_used);

	if (apply_now)
		ioctl(fd, Q6VOICE_IOCTL_APPLY_CAL);

out:
	pthread_mutex_unlock(&g_acdb_lock);
}

int voice_acdb_set_volume(float volume)
{
	if (volume < 0.0f)
		volume = 0.0f;
	if (volume > 1.0f)
		volume = 1.0f;

	/* ACDB volume steps: 0 = max volume, 7 = min volume */
	uint32_t step = (uint32_t)lroundf((1.0f - volume) * 7.0f);

	pthread_mutex_lock(&g_acdb_lock);
	int fd = ensure_cal_fd();
	int ret = 0;
	if (fd >= 0) {
		if (ioctl(fd, Q6VOICE_IOCTL_SET_VOL_STEP, &step) < 0)
			ret = -errno;
		else
			ALOGI("%s: volume=%.2f -> step=%u", __func__, volume, step);
	}
	pthread_mutex_unlock(&g_acdb_lock);
	return ret;
}

int voice_acdb_set_mic_mute(bool mute)
{
	uint32_t val = mute ? 1 : 0;

	pthread_mutex_lock(&g_acdb_lock);
	int fd = ensure_cal_fd();
	int ret = 0;
	if (fd >= 0) {
		if (ioctl(fd, Q6VOICE_IOCTL_SET_TX_MUTE, &val) < 0)
			ret = -errno;
		else
			ALOGI("%s: tx_mute=%u", __func__, val);
	}
	pthread_mutex_unlock(&g_acdb_lock);
	return ret;
}
