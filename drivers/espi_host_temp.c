/*
 * Copyright (c) 2026 Silicom Connectivity Solutions, Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Host (SoC) temperatures over the eSPI OOB channel.
 *
 * One parent node attached to the OOB channel, with an opt-in child sensor
 * per reading -- enable only the children the SoC on the other end supports:
 *
 *   host_temp: host-temp {
 *       compatible = "silicom,espi-host-temp";
 *       cpu_temp_oob: cpu {
 *           compatible = "silicom,espi-host-temp-cpu";
 *           power-domain = <&host_pd>;
 *       };
 *       pch_temp_oob: pch {
 *           compatible = "silicom,espi-host-temp-pch";
 *           power-domain = <&host_pd>;
 *       };
 *   };
 *
 *  - cpu: CPU die temp. PECI GetTemp() to the CPU (0x30), wrapped in an OOB
 *    message to the PMC by drivers/peci_hub.c. Needs the SoC configured for
 *    PECI-over-eSPI; selects CONFIG_PECI_OVER_ESPI_ENABLE.
 *  - pch: PCH temp. OOB "HW temperature" request to the PCH HW master, the
 *    same message as manage_pch_temperature() in
 *    app/thermal_management/thermalmgmt.c.
 *
 * Either child, or both, may be present. This driver replaces the legacy
 * PECI wire ("x86-peci-temp"); the two cannot be enabled together.
 *
 * Each child is a plain sensor device reporting SENSOR_CHAN_DIE_TEMP. Both
 * go through the parent's mutex for every fetch and channel_get.
 */

#include <errno.h>
#include <stdlib.h>
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/drivers/espi.h>
#include <zephyr/pm/device.h>
#include <zephyr/logging/log.h>

#include "espioob_mngr.h"
#include "peci_hub.h"
#include "espi_host_temp.h"

LOG_MODULE_REGISTER(espi_host_temp, CONFIG_ESPI_HOST_TEMP_LOG_LEVEL);

/* Request: dest, cmd, byte count, src. Response adds the temperature byte. */
#define PCH_TEMP_REQ_LEN	4U
#define PCH_TEMP_RESP_LEN	6U

/*
 * Host temps come either from the legacy PECI wire (x86-peci-temp) or from
 * this driver over eSPI, never both: see
 * boards/mec172x_adl_n_cadiz_espi_host_temp.overlay.
 */
BUILD_ASSERT(!DT_HAS_COMPAT_STATUS_OKAY(x86_peci_temp),
	     "silicom,espi-host-temp (eSPI host temps) and x86-peci-temp "
	     "(legacy PECI wire) are mutually exclusive; disable one");

/* ------------------------------------------------------------------------
 * Parent: OOB channel arbiter
 * ------------------------------------------------------------------------
 */

struct espi_host_temp_parent_data {
	struct k_mutex lock;
};

void espi_host_temp_lock(const struct device *parent)
{
	struct espi_host_temp_parent_data *data = parent->data;

	(void)k_mutex_lock(&data->lock, K_FOREVER);
}

void espi_host_temp_unlock(const struct device *parent)
{
	struct espi_host_temp_parent_data *data = parent->data;

	(void)k_mutex_unlock(&data->lock);
}

static int espi_host_temp_parent_init(const struct device *dev)
{
	struct espi_host_temp_parent_data *data = dev->data;

	k_mutex_init(&data->lock);

	return 0;
}

#define DT_DRV_COMPAT silicom_espi_host_temp

#define ESPI_HOST_TEMP_PARENT_DEFINE(inst)					\
	static struct espi_host_temp_parent_data espi_host_temp_parent_##inst;	\
										\
	DEVICE_DT_INST_DEFINE(inst, espi_host_temp_parent_init, NULL,		\
			      &espi_host_temp_parent_##inst, NULL,		\
			      POST_KERNEL,					\
			      CONFIG_ESPI_HOST_TEMP_INIT_PRIORITY, NULL);

DT_INST_FOREACH_STATUS_OKAY(ESPI_HOST_TEMP_PARENT_DEFINE)

#undef DT_DRV_COMPAT

/* ------------------------------------------------------------------------
 * Children: one sensor per reading, shared plumbing
 * ------------------------------------------------------------------------
 */
#if defined(CONFIG_ESPI_HOST_TEMP_CPU) || defined(CONFIG_ESPI_HOST_TEMP_PCH)


struct espi_host_temp_child_data;

/*
 * Return values follow x86_peci_temp: 0 = a reading; -EBADMSG = the reply
 * was not a usable reading, with a safe value in temp if has_value is set;
 * -ENODEV = not ready (e.g. TjMax not read yet); other = transfer error.
 */
struct espi_host_temp_child_config {
	const struct device *parent;
	int (*read)(struct espi_host_temp_child_data *data);
};

struct espi_host_temp_child_data {
	/* Cleared/set by the host power domain's TURN_OFF/TURN_ON */
	bool host_up;
	/* temp holds a value from the last fetch (reading or safe value) */
	bool has_value;
	struct sensor_value temp;
	/* SENSOR_ATTR_UPPER_THRESH (cpu: TjMax), once known; else val1 = 0 */
	struct sensor_value upper;
};

static int espi_host_temp_child_fetch(const struct device *dev,
				      enum sensor_channel chan)
{
	const struct espi_host_temp_child_config *cfg = dev->config;
	struct espi_host_temp_child_data *data = dev->data;
	int ret;

	if ((chan != SENSOR_CHAN_ALL) && (chan != SENSOR_CHAN_DIE_TEMP)) {
		return -ENOTSUP;
	}

	espi_host_temp_lock(cfg->parent);

	data->has_value = false;
	if (!data->host_up) {
		ret = -EAGAIN;
	} else {
		ret = cfg->read(data);
		if (ret != 0) {
			LOG_DBG("%s: read failed %d", dev->name, ret);
		}
	}

	espi_host_temp_unlock(cfg->parent);

	return ret;
}

static int espi_host_temp_child_get(const struct device *dev,
				    enum sensor_channel chan,
				    struct sensor_value *val)
{
	const struct espi_host_temp_child_config *cfg = dev->config;
	struct espi_host_temp_child_data *data = dev->data;
	int ret = 0;

	if ((chan != SENSOR_CHAN_ALL) && (chan != SENSOR_CHAN_DIE_TEMP)) {
		return -ENOTSUP;
	}

	espi_host_temp_lock(cfg->parent);

	if (data->has_value) {
		*val = data->temp;
	} else {
		ret = -ENODATA;
	}

	espi_host_temp_unlock(cfg->parent);

	return ret;
}

/* SENSOR_ATTR_UPPER_THRESH: TjMax for the cpu child once read, else -ENODATA */
static int espi_host_temp_child_attr_get(const struct device *dev,
					 enum sensor_channel chan,
					 enum sensor_attribute attr,
					 struct sensor_value *val)
{
	const struct espi_host_temp_child_config *cfg = dev->config;
	struct espi_host_temp_child_data *data = dev->data;
	int ret = 0;

	if ((chan != SENSOR_CHAN_ALL) && (chan != SENSOR_CHAN_DIE_TEMP)) {
		return -ENOTSUP;
	}
	if (attr != SENSOR_ATTR_UPPER_THRESH) {
		return -ENOTSUP;
	}

	espi_host_temp_lock(cfg->parent);

	if (data->upper.val1 != 0) {
		*val = data->upper;
	} else {
		ret = -ENODATA;
	}

	espi_host_temp_unlock(cfg->parent);

	return ret;
}

static const struct sensor_driver_api espi_host_temp_child_api = {
	.sample_fetch = espi_host_temp_child_fetch,
	.channel_get = espi_host_temp_child_get,
	.attr_get = espi_host_temp_child_attr_get,
};

#ifdef CONFIG_PM_DEVICE
/*
 * TURN_OFF/TURN_ON come from the host power domain (host S0 exit/entry).
 * The OOB channel to the PCH is only usable while the host is up.
 */
static int espi_host_temp_child_pm_action(const struct device *dev,
					  enum pm_device_action action)
{
	const struct espi_host_temp_child_config *cfg = dev->config;
	struct espi_host_temp_child_data *data = dev->data;

	switch (action) {
	case PM_DEVICE_ACTION_SUSPEND:
	case PM_DEVICE_ACTION_RESUME:
		break;
	case PM_DEVICE_ACTION_TURN_OFF:
		espi_host_temp_lock(cfg->parent);
		data->host_up = false;
		data->has_value = false;
		espi_host_temp_unlock(cfg->parent);
		break;
	case PM_DEVICE_ACTION_TURN_ON:
		espi_host_temp_lock(cfg->parent);
		data->host_up = true;
		espi_host_temp_unlock(cfg->parent);
		break;
	default:
		return -ENOTSUP;
	}

	return 0;
}
#endif /* CONFIG_PM_DEVICE */

static int espi_host_temp_child_init(const struct device *dev)
{
	const struct espi_host_temp_child_config *cfg = dev->config;
	struct espi_host_temp_child_data *data = dev->data;

	if (!device_is_ready(cfg->parent)) {
		LOG_ERR("%s: parent %s not ready", dev->name, cfg->parent->name);
		return -ENODEV;
	}

	/* With a power domain, TURN_ON sets this once the host reaches S0 */
	data->host_up = !IS_ENABLED(CONFIG_PM_DEVICE);

	return 0;
}

#define ESPI_HOST_TEMP_CHILD_DEFINE(inst, prefix, read_fn)			\
	BUILD_ASSERT(DT_NODE_HAS_COMPAT(DT_INST_PARENT(inst),			\
					silicom_espi_host_temp),		\
		     "must be a child of a silicom,espi-host-temp node");	\
										\
	static struct espi_host_temp_child_data prefix##_data_##inst;		\
										\
	static const struct espi_host_temp_child_config prefix##_cfg_##inst = {\
		.parent = DEVICE_DT_GET(DT_INST_PARENT(inst)),			\
		.read = read_fn,						\
	};									\
										\
	PM_DEVICE_DT_INST_DEFINE(inst, espi_host_temp_child_pm_action);	\
										\
	SENSOR_DEVICE_DT_INST_DEFINE(inst, espi_host_temp_child_init,		\
				     PM_DEVICE_DT_INST_GET(inst),		\
				     &prefix##_data_##inst,			\
				     &prefix##_cfg_##inst,			\
				     POST_KERNEL,				\
				     CONFIG_SENSOR_INIT_PRIORITY,		\
				     &espi_host_temp_child_api);

/* ------------------------------------------------------------------------
 * cpu child: PECI GetTemp() over eSPI OOB
 * ------------------------------------------------------------------------
 */
#ifdef CONFIG_ESPI_HOST_TEMP_CPU

/*
 * Same GetTemp() handling as the legacy PECI wire driver (zephyr
 * drivers/sensor/x86_peci_temp, 6.8) so both modes report the same numbers:
 *  - the reply is a two's complement offset from TjMax in 1/64 C; it is
 *    reported at full resolution (1/64 C = 15625 micro-C exactly);
 *  - 0x0000 (at TjMax) and positive replies (above it) are real readings;
 *  - 0x8000-0x81FF are error codes: -EBADMSG, with PECI_SAFE_TEMP as the
 *    value channel_get returns;
 *  - TjMax outside 60-130 C is not used (peci_get_temp_raw()): -ENODEV.
 */
#define PECI_SAFE_TEMP			72
#define PECI_GET_TEMP_ERR_FIRST		0x8000u
#define PECI_GET_TEMP_ERR_LAST		0x81FFu
#define PECI_TEMP_MICRO_PER_LSB		15625	/* 1/64 C */

static int read_cpu_temp(struct espi_host_temp_child_data *data)
{
	static bool peci_ready;
	static bool at_tjmax;	/* logged once per episode */
	uint16_t raw;
	uint8_t tjmax;
	int64_t micro;
	int ret;

	/* Called with the parent lock held, so this runs once */
	if (!peci_ready) {
		ret = peci_init();
		if (ret) {
			LOG_WRN("PECI init failed: %d", ret);
			return -ENODEV;
		}
		peci_ready = true;
	}

	ret = peci_get_temp_raw(CPU, &raw, &tjmax);
	if (ret) {
		return ret;
	}

	data->upper.val1 = tjmax;
	data->upper.val2 = 0;

	/* Error codes are not temperatures: report the safe temperature */
	if (raw >= PECI_GET_TEMP_ERR_FIRST && raw <= PECI_GET_TEMP_ERR_LAST) {
		LOG_ERR("Invalid PECI temp 0x%04x, reporting safe temp %d C",
			raw, PECI_SAFE_TEMP);
		data->temp.val1 = PECI_SAFE_TEMP;
		data->temp.val2 = 0;
		data->has_value = true;
		return -EBADMSG;
	}

	if ((int16_t)raw >= 0) {
		if (!at_tjmax) {
			LOG_WRN("PECI temp at or above TjMax (raw 0x%04x)", raw);
			at_tjmax = true;
		}
	} else {
		at_tjmax = false;
	}

	/* TjMax + offset, in micro-C; val1/val2 truncate toward zero together */
	micro = ((int64_t)tjmax * 64 + (int16_t)raw) * PECI_TEMP_MICRO_PER_LSB;
	data->temp.val1 = (int32_t)(micro / 1000000);
	data->temp.val2 = (int32_t)(micro % 1000000);
	data->has_value = true;

	LOG_DBG("PECI CPU temp %s%d.%06d C (raw 0x%04x, TjMax %u C)",
		micro < 0 ? "-" : "", abs(data->temp.val1),
		abs(data->temp.val2), raw, tjmax);

	return 0;
}

#define DT_DRV_COMPAT silicom_espi_host_temp_cpu
#define ESPI_HOST_TEMP_CPU_DEFINE(inst)						\
	ESPI_HOST_TEMP_CHILD_DEFINE(inst, espi_host_temp_cpu, read_cpu_temp)
DT_INST_FOREACH_STATUS_OKAY(ESPI_HOST_TEMP_CPU_DEFINE)
#undef DT_DRV_COMPAT

#endif /* CONFIG_ESPI_HOST_TEMP_CPU */

/* ------------------------------------------------------------------------
 * pch child: eSPI OOB HW temperature request
 * ------------------------------------------------------------------------
 */
#ifdef CONFIG_ESPI_HOST_TEMP_PCH

static int read_pch_temp(struct espi_host_temp_child_data *data)
{
	uint8_t req_buf[PCH_TEMP_REQ_LEN] = {
		OOB_DST_ADDR(OOB_MASTER_ADDR_HW),
		OOB_CMD_CODE_HW_TEMP,
		OOB_BYTE_CNT_HW_REQ_MSG,
		OOB_SRC_ADDR(OOB_SLAVE_ADDR_EC),
	};
	uint8_t resp_buf[PCH_TEMP_RESP_LEN] = {0};
	struct espi_oob_packet req = {.buf = req_buf, .len = sizeof(req_buf)};
	struct espi_oob_packet resp = {.buf = resp_buf, .len = sizeof(resp_buf)};
	struct oob_msg_str *msg = (struct oob_msg_str *)resp_buf;
	int ret;

	ret = oob_send_sync(&req, &resp, OOB_MSG_SYNC_WAIT_TIME_DFLT);
	if (ret) {
		return ret;
	}

	/* Bring-up: raw reply (hdr: dest, cmd, byte cnt, src; then payload) */
	LOG_HEXDUMP_DBG(resp_buf, resp.len, "pch oob rx");

	if ((resp.len <= OOB_IDX_HDR_SIZE) ||
	    (msg->cmd_code != OOB_CMD_CODE_HW_TEMP)) {
		LOG_WRN("Unexpected PCH temp response: len %d cmd 0x%02x",
			resp.len, msg->cmd_code);
		return -EIO;
	}

	/* Whole degrees C, unsigned */
	data->temp.val1 = msg->payload[0];
	data->temp.val2 = 0;
	data->has_value = true;
	LOG_DBG("PCH temp %u C", msg->payload[0]);

	return 0;
}

#define DT_DRV_COMPAT silicom_espi_host_temp_pch
#define ESPI_HOST_TEMP_PCH_DEFINE(inst)						\
	ESPI_HOST_TEMP_CHILD_DEFINE(inst, espi_host_temp_pch, read_pch_temp)
DT_INST_FOREACH_STATUS_OKAY(ESPI_HOST_TEMP_PCH_DEFINE)
#undef DT_DRV_COMPAT

#endif /* CONFIG_ESPI_HOST_TEMP_PCH */

#endif /* CONFIG_ESPI_HOST_TEMP_CPU || CONFIG_ESPI_HOST_TEMP_PCH */
