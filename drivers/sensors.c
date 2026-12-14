/*
 * Copyright (c) 2020 Intel Corporation
 * Copyright (c) 2024 Silicom Connectivity Solutions Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 */


#include <stdlib.h>
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <soc.h>
#include <zephyr/logging/log.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/drivers/espi.h>
#include <zephyr/drivers/adc.h>
#include <zephyr/drivers/fan.h>
#include <zephyr/drivers/adc/voltage_divider.h>
#include <zephyr/drivers/adc/current_sense_amplifier.h>
#include <zephyr/pm/device_runtime.h>
#include <zephyr/sys/barrier.h>
#include <stddef.h>
#include "hwmon.h"
#include "board_config.h"
#include "peci_hub.h"
#include "pwrplane.h"
#include "system.h"

struct hwmon_sram *hwmon_data;

LOG_MODULE_REGISTER(thrmsens, CONFIG_THERMAL_SENSOR_LOG_LEVEL);

/*
 * Not every declared sensor is populated on every board revision (e.g. an
 * optional rail monitor left unpopulated, or a part swapped between revs).
 * Probe each one once at init so an absent sensor is skipped by the periodic
 * update paths below instead of logging a fetch error every cycle.
 */
static bool probe_sensor(const struct device *dev, enum sensor_channel chan,
			  const char *name)
{
	struct sensor_value val;
	int err;

	if (!device_is_ready(dev)) {
		LOG_WRN("Sensor %s: device not ready, marking absent", name);
		return false;
	}

	err = sensor_sample_fetch_chan(dev, chan);
	if (!err)
		err = sensor_channel_get(dev, chan, &val);

	if (err)
		LOG_WRN("Sensor %s: not responding (err %d), marking absent", name, err);

	return err == 0;
}

/*
 * The board-sensors node (out_of_tree_boards/.../mec172x_adl_n_cadiz.dts)
 * curates, per hwmon class, which already-declared sensor channels are
 * reported to the host and in what order. Reading it here instead of
 * enumerating every enabled node of a given compatible (voltage-divider,
 * current-sense-amplifier, ntc-thermistor) keeps board membership and
 * reporting order explicit rather than implied by devicetree node order.
 * See out_of_tree_boards/.../dts/bindings/sensor/silicom,board-sensors.yaml
 */
#define BOARD_SENSORS_NODE DT_COMPAT_GET_ANY_STATUS_OKAY(silicom_board_sensors)

#define THERMAL_SENSOR_DECLARE(node_id, prop, idx) \
	DEVICE_DT_GET(DT_PHANDLE_BY_IDX(node_id, prop, idx)),

#if DT_NODE_HAS_PROP(BOARD_SENSORS_NODE, board_die_temp_sensors)
#define BOARD_DIE_TEMP_SENSORS_INIT \
	DT_FOREACH_PROP_ELEM(BOARD_SENSORS_NODE, board_die_temp_sensors, THERMAL_SENSOR_DECLARE)
#else
#define BOARD_DIE_TEMP_SENSORS_INIT
#endif

#if DT_NODE_HAS_PROP(BOARD_SENSORS_NODE, board_amb_temp_sensors)
#define BOARD_AMB_TEMP_SENSORS_INIT \
	DT_FOREACH_PROP_ELEM(BOARD_SENSORS_NODE, board_amb_temp_sensors, THERMAL_SENSOR_DECLARE)
#else
#define BOARD_AMB_TEMP_SENSORS_INIT
#endif

static const struct device *ntc_thermal_sensors[] = {
	BOARD_DIE_TEMP_SENSORS_INIT
	BOARD_AMB_TEMP_SENSORS_INIT
};

static bool thermal_sensor_valid[ARRAY_SIZE(ntc_thermal_sensors)];

int thermal_sensors_init(void)
{
	int i, num_sensors = ARRAY_SIZE(ntc_thermal_sensors);
	int present = 0;

	for (i = 0; i < num_sensors; i++) {
		thermal_sensor_valid[i] = probe_sensor(ntc_thermal_sensors[i],
			SENSOR_CHAN_AMBIENT_TEMP, ntc_thermal_sensors[i]->name);
		if (thermal_sensor_valid[i])
			present++;
	}
	LOG_INF("NTC thermal sensors: %d/%d present", present, num_sensors);

	return 0;
}

void thermal_sensors_update(void)
{
	int i, num_sensors = ARRAY_SIZE(ntc_thermal_sensors);
	struct sensor_value temp;
	unsigned int temp_val;
	int multiplier, old_multiplier;
	struct adc_dt_spec *adc_dt;
	volatile struct hwmon_sdata *sdata;
	int err;

	if (hwmon_data == NULL) {
		return; // espi emi not configured yet
	}

	for (i = 0; i < num_sensors; i++) {
		if (!thermal_sensor_valid[i])
			continue;

		adc_dt = (struct adc_dt_spec *)ntc_thermal_sensors[i]->config;

		sdata = &hwmon_data->mon[adc_dt->channel_cfg.channel_id];

		err = sensor_sample_fetch_chan(ntc_thermal_sensors[i], SENSOR_CHAN_AMBIENT_TEMP);
		if (err) {
			LOG_WRN("ADC Sensor reading failed %d, %s\n", i, ntc_thermal_sensors[i]->name);
			continue;
		}
		sensor_channel_get(ntc_thermal_sensors[i], SENSOR_CHAN_AMBIENT_TEMP, &temp);
		LOG_DBG("Sensor %d thermistor read: %d.%03dC", adc_dt->channel_cfg.channel_id, temp.val1, temp.val2);

		old_multiplier = sdata->multiplier;
		multiplier = 0;
		temp_val = (temp.val1 * 1000) + (temp.val2 / 1000);
		while (temp_val & 0xFFFF0000) {
			temp_val >>= 1;
			if (!multiplier)
				multiplier = 1;
			else
				multiplier <<= 1;
		}

		sdata->mon_in = temp_val;
		if (multiplier > old_multiplier) {
			sdata->multiplier = multiplier;
			sdata->mon_max = temp_val;
		} else if (sdata->mon_in > sdata->mon_max) {
		LOG_DBG("\tUpdating memory @ 0x%08x with %d, mult: %d\n",(unsigned int)&sdata->mon_in, sdata->mon_in, multiplier);
			sdata->mon_max = sdata->mon_in;
		}
		if ((sdata->mon_min == 0) || (sdata->mon_in < sdata->mon_min))
			sdata->mon_min = sdata->mon_in;
		if (multiplier < old_multiplier) {
			sdata->multiplier = multiplier;
			sdata->mon_min = temp_val;
		}

		if (sdata->mon_in + sdata->mon_hyst)
			; /* place saver for hysteresis action ? */
	}
}

#define VOLTAGE_SENSOR_DECLARE(node_id, prop, idx) \
	DEVICE_DT_GET(DT_PHANDLE_BY_IDX(node_id, prop, idx)),

#define VOLTAGE_SENSOR_DT_DECLARE(node_id, prop, idx) \
	VOLTAGE_DIVIDER_DT_SPEC_GET(DT_PHANDLE_BY_IDX(node_id, prop, idx)),

static const struct device *voltage_sensors[] = {
	DT_FOREACH_PROP_ELEM(BOARD_SENSORS_NODE, board_volt_sensors, VOLTAGE_SENSOR_DECLARE)
};

static struct voltage_divider_dt_spec data[] = {
	DT_FOREACH_PROP_ELEM(BOARD_SENSORS_NODE, board_volt_sensors, VOLTAGE_SENSOR_DT_DECLARE)
};

static bool voltage_sensor_valid[ARRAY_SIZE(voltage_sensors)];

int voltage_monitor_init(void)
{
	int i, num_sensors = ARRAY_SIZE(voltage_sensors);
	int present = 0;

	for (i = 0; i < num_sensors; i++) {
		voltage_sensor_valid[i] = probe_sensor(voltage_sensors[i],
			SENSOR_CHAN_VOLTAGE, voltage_sensors[i]->name);
		if (voltage_sensor_valid[i])
			present++;
	}
	LOG_INF("Voltage sensors: %d/%d present", present, num_sensors);

	return 0;
}


void voltage_monitor_update(void)
{
	int i, num_sensors = ARRAY_SIZE(voltage_sensors);
	struct sensor_value volts;
	struct voltage_divider_dt_spec *voltage;
	volatile struct hwmon_sdata *sdata;
	int err;

	if (hwmon_data == NULL) {
		return; // espi emi not configured yet
	}
	else {
		LOG_INF("ESPI EC1_SRAM: 0x%08x\n",(uint32_t)hwmon_data);
	}

	for (i = 0; i < num_sensors; i++) {
		if (!voltage_sensor_valid[i])
			continue;

		voltage = &data[i];

		sdata = &hwmon_data->mon[voltage->port.channel_id];

		err = sensor_sample_fetch_chan(voltage_sensors[i], SENSOR_CHAN_VOLTAGE);
		if (err) {
			LOG_WRN("ADC voltage reading failed %d, %s\n", i, voltage_sensors[i]->name);
			continue;
		}
		sensor_channel_get(voltage_sensors[i], SENSOR_CHAN_VOLTAGE, &volts);
		LOG_DBG("ADC %d voltage read: %d.%03d V", voltage->port.channel_id, volts.val1, volts.val2);

		//sdata->mon_in = (volts.val1 << 16) | (volts.val2 / 16);
		sdata->mon_in = (volts.val1 * 1000) + (volts.val2 / 1000);
		LOG_DBG("\tUpdating memory @ 0x%08x with %d\n",(unsigned int)&sdata->mon_in, sdata->mon_in);
		if (sdata->mon_in > sdata->mon_max)
			sdata->mon_max = sdata->mon_in;
		if ((sdata->mon_min == 0) || (sdata->mon_in < sdata->mon_min))
			sdata->mon_min = sdata->mon_in;
		if (sdata->mon_in + sdata->mon_hyst)
			; /* place saver for hysteresis action ? */
		sdata->multiplier = 0;
	}
}

#define CURRENT_SENSOR_DECLARE(node_id, prop, idx) \
	DEVICE_DT_GET(DT_PHANDLE_BY_IDX(node_id, prop, idx)),

#define CURRENT_SENSOR_DT_DECLARE(node_id, prop, idx) \
	CURRENT_SENSE_AMPLIFIER_DT_SPEC_GET(DT_PHANDLE_BY_IDX(node_id, prop, idx)),

static const struct device *current_sensors[] = {
	DT_FOREACH_PROP_ELEM(BOARD_SENSORS_NODE, board_curr_sensors, CURRENT_SENSOR_DECLARE)
};

static struct current_sense_amplifier_dt_spec current_data[] = {
	DT_FOREACH_PROP_ELEM(BOARD_SENSORS_NODE, board_curr_sensors, CURRENT_SENSOR_DT_DECLARE)
};

static bool current_sensor_valid[ARRAY_SIZE(current_sensors)];

int current_sense_init(void)
{
	int i, num_sensors = ARRAY_SIZE(current_sensors);
	int present = 0;

	for (i = 0; i < num_sensors; i++) {
		current_sensor_valid[i] = probe_sensor(current_sensors[i],
			SENSOR_CHAN_CURRENT, current_sensors[i]->name);
		if (current_sensor_valid[i])
			present++;
	}
	LOG_INF("Current sensors: %d/%d present", present, num_sensors);

	return 0;
}

void current_sense_update(void)
{
	int i, num_sensors = ARRAY_SIZE(current_sensors);
	struct sensor_value amps;
	struct current_sense_amplifier_dt_spec *current;
	volatile struct hwmon_sdata *sdata;
	unsigned int temp_val;
	int multiplier, old_multiplier;
	int err;

	if (hwmon_data == NULL) {
		return; // espi emi not configured yet
	}

	for (i = 0; i < num_sensors; i++) {
		if (!current_sensor_valid[i])
			continue;

		current = &current_data[i];

		sdata = &hwmon_data->mon[current->port.channel_id];

		err = sensor_sample_fetch_chan(current_sensors[i], SENSOR_CHAN_CURRENT);
		if (err) {
			LOG_WRN("ADC current reading failed %d, %s\n", i, current_sensors[i]->name);
			continue;
		}
		sensor_channel_get(current_sensors[i], SENSOR_CHAN_CURRENT, &amps);
		LOG_DBG("ADC %d current read: %d.%d mA", current->port.channel_id, amps.val1, amps.val2);

		old_multiplier = sdata->multiplier;
		multiplier = 0;
		temp_val = amps.val1;
		while (temp_val & 0xFFFF0000) {
			temp_val >>= 1;
			if (!multiplier)
				multiplier = 1;
			else
				multiplier <<= 1;
		}
		sdata->mon_in = temp_val;
		sdata->multiplier = multiplier;

		LOG_DBG("\tUpdating memory @ 0x%08x with %d\n", (unsigned int)&sdata->mon_in, sdata->mon_in);
		if (sdata->mon_in > sdata->mon_max)
			sdata->mon_max = sdata->mon_in;
		if ((sdata->mon_min == 0) || (sdata->mon_in < sdata->mon_min))
			sdata->mon_min = sdata->mon_in;
		if (sdata->mon_min + sdata->mon_hyst)
			; /* place saver for hysteresis action ? */
	}
}

/*
 * CPU die temperature via PECI, into the signed slot at EMI 0x300
 * (hwmon_data->peci_sdata, format in hwmon.h) -- a single
 * dedicated slot for this one reading, distinct from the mon[] array the
 * other board-*-sensors above populate. Every path below writes the same
 * format.
 *
 * Two mutually exclusive mechanisms exist in this codebase -- enforced
 * mutually exclusive by "depends on !DT_HAS_X86_PECI_TEMP_ENABLED" on
 * CONFIG_PECI_OVER_ESPI_ENABLE (app/thermal_management/Kconfig), so at most
 * one of these two branches is ever compiled in:
 *  - board-peci-temp-sensor points at an enabled sensor device: the Zephyr
 *    sensor-model driver (../zephyr/drivers/sensor/x86_peci_temp,
 *    "x86-peci-temp", the cadiz default) or "silicom,espi-host-temp-cpu".
 *    It is resolved with DEVICE_DT_GET and read like the other
 *    board-*-sensors above via sensor_sample_fetch/channel_get;
 *  - CONFIG_PECI_OVER_ESPI_ENABLE, where drivers/peci_hub.c's own
 *    PECI-over-eSPI OOB implementation is used instead -- it doesn't go
 *    through the Zephyr device model at all and resolves its own PECI bus
 *    device internally via PECI_0_INST, so board-peci-temp-sensor's target
 *    isn't actually consumed there; it only gates whether this board
 *    reports PECI CPU temp at all.
 */
/*
 * Signed temperature slot: struct hwmon_sdata in the format hwmon.h gives at
 * HWMON_SDATA_TYPE_PECI (signed 0.01 C, 0x8000 = no reading, mon_sts
 * valid/reason, seq). Used by the CPU PECI slot (0x300) and the PCH slot
 * (mon[15], 0x2e0), so the host and the BMC decode both the same way.
 */
#if DT_NODE_HAS_PROP(BOARD_SENSORS_NODE, board_peci_temp_sensor) || \
	DT_NODE_HAS_PROP(BOARD_SENSORS_NODE, board_pch_temp_sensor)

BUILD_ASSERT(offsetof(struct hwmon_sdata, mon_sts) == 0x10, "hwmon_sdata layout");
BUILD_ASSERT(offsetof(struct hwmon_sdata, type) == 0x14, "hwmon_sdata layout");
BUILD_ASSERT(offsetof(struct hwmon_sdata, seq) == 0x16, "hwmon_sdata layout");
#if defined(CONFIG_LOM_MGMT_PROC) && !defined(CONFIG_LOM_MGMT_LARGE_SENSOR_VALUE)
#error "Signed temp slot format needs CONFIG_LOM_MGMT_LARGE_SENSOR_VALUE (signed sensor record type)"
#endif

/*
 * sensor_value to 0.01 C. Returns false if it doesn't fit the slot
 * (-327.67 to +327.67 C; 0x8000 is reserved for HWMON_TEMP_NONE).
 */
static bool temp_to_centi(const struct sensor_value *val, int16_t *centi)
{
	/* val1 and val2 carry the same sign (sensor_value convention) */
	int64_t c = (int64_t)val->val1 * 100 + val->val2 / 10000;

	if (c < -32767 || c > 32767) {
		return false;
	}
	*centi = (int16_t)c;

	return true;
}

/*
 * Sets up a signed temp slot once per EC boot: no reading yet (mon_in and
 * max/min/crit = HWMON_TEMP_NONE), type written last. Called when the EMI
 * window is mapped, before hwmon_data is published, so no reader sees the
 * zeroed slot; a no-op once type is set.
 */
static void temp_slot_setup(volatile struct hwmon_sdata *s)
{
	if (s->type == HWMON_SDATA_TYPE_PECI) {
		return;
	}
	s->seq = 0;
	s->mon_in = (uint16_t)HWMON_TEMP_NONE;
	s->mon_max = (uint16_t)HWMON_TEMP_NONE;
	s->mon_crit = (uint16_t)HWMON_TEMP_NONE;
	s->mon_hyst = 0;
	s->mon_min = (uint16_t)HWMON_TEMP_NONE;
	s->mon_alarm = 0;
	s->mon_target = 0;
	s->multiplier = 0;
	s->mon_sts = 0;
	s->mon_cfg = 0;
	barrier_dmem_fence_full();
	s->type = HWMON_SDATA_TYPE_PECI;
}

/*
 * Publishes one reading (or its absence, with a reason) to a signed temp
 * slot. Only the peci_monitor thread calls this. The host reads the window
 * byte by byte at any time, so updates follow seq (odd while writing).
 * LOM-MGMT reads it from another cooperative thread, which can't run in the
 * middle of this.
 */
static void temp_slot_publish(volatile struct hwmon_sdata *s, bool valid,
			      uint8_t reason, int16_t temp, int16_t crit)
{
	temp_slot_setup(s);

	s->seq = s->seq + 1;	/* odd: update in progress */
	barrier_dmem_fence_full();

	if (valid) {
		int16_t max = (int16_t)s->mon_max;
		int16_t min = (int16_t)s->mon_min;

		s->mon_in = (uint16_t)temp;
		if (max == HWMON_TEMP_NONE || temp > max) {
			s->mon_max = (uint16_t)temp;
		}
		if (min == HWMON_TEMP_NONE || temp < min) {
			s->mon_min = (uint16_t)temp;
		}
	} else {
		s->mon_in = (uint16_t)HWMON_TEMP_NONE;
	}
	s->mon_crit = (uint16_t)crit;
	s->mon_sts = (valid ? HWMON_STS_VALID : 0) |
		     ((reason << HWMON_STS_REASON_POS) & HWMON_STS_REASON_MASK);

	barrier_dmem_fence_full();
	s->seq = s->seq + 1;	/* even: done */
}

/* Maps a sensor error to the slot's reason code */
static uint8_t temp_err_reason(int err)
{
	switch (err) {
	case -EAGAIN:
		return HWMON_STS_REASON_HOST_OFF;
	case -ENODEV:
		return HWMON_STS_REASON_NOT_READY;
	case -EBADMSG:
		/* Error-code reply 0x8000-0x81FF or bad FCS (x86_peci_temp) */
		return HWMON_STS_REASON_BAD_REPLY;
	default:
		return HWMON_STS_REASON_BUS_ERROR;
	}
}

#endif /* board-peci-temp-sensor || board-pch-temp-sensor */

#if DT_NODE_HAS_PROP(BOARD_SENSORS_NODE, board_peci_temp_sensor)

#define PECI_CPU_TEMP_NODE DT_PHANDLE(BOARD_SENSORS_NODE, board_peci_temp_sensor)

BUILD_ASSERT(offsetof(struct hwmon_sram, peci_sdata) == 0x300, "PECI slot moved");

/*
 * Sensor-model path: board-peci-temp-sensor points at an enabled sensor
 * device reporting SENSOR_CHAN_DIE_TEMP -- "x86-peci-temp" (legacy PECI
 * wire) or "silicom,espi-host-temp-cpu" (PECI over eSPI OOB,
 * drivers/espi_host_temp.c).
 */
#if DT_NODE_HAS_STATUS(PECI_CPU_TEMP_NODE, okay)

static const struct device *peci_cpu_temp_dev = DEVICE_DT_GET(PECI_CPU_TEMP_NODE);

/*
 * Unlike the other board-*-sensors above, this isn't probe_sensor()'d once
 * at init: PECI only responds once the CPU is powered (S0), which isn't
 * guaranteed yet at sensors_init() time, and a probe failure there would
 * permanently mark it absent. Instead peci_temp_update() checks on every
 * call that the host is up: through the node's power domain (e.g. the host
 * power domain, drivers/host_power_domain.c) when it has one, else by
 * checking system state directly.
 */
int peci_temp_init(void)
{
	if (!device_is_ready(peci_cpu_temp_dev)) {
		LOG_WRN("board-peci-temp-sensor (%s): device not ready",
			peci_cpu_temp_dev->name);
		return -ENODEV;
	}

	return 0;
}

/*
 * Writes the CPU PECI slot (EMI 0x300) read by the host driver and, through
 * LOM-MGMT, the BMC. This copy doesn't feed the fans; they use the LM75
 * target. Only the peci_monitor thread calls this.
 */
static void peci_slot_publish(bool valid, uint8_t reason, int16_t temp)
{
	struct sensor_value tjmax;
	int16_t crit = HWMON_TEMP_NONE;

	/*
	 * x86_peci_temp and silicom,espi-host-temp-cpu report TjMax as the
	 * upper threshold once they have read it
	 */
	if (sensor_attr_get(peci_cpu_temp_dev, SENSOR_CHAN_DIE_TEMP,
			    SENSOR_ATTR_UPPER_THRESH, &tjmax) == 0 &&
	    !temp_to_centi(&tjmax, &crit)) {
		crit = HWMON_TEMP_NONE;
	}

	temp_slot_publish(&hwmon_data->peci_sdata, valid, reason, temp, crit);
}

void peci_temp_update(void)
{
	struct sensor_value temp;
	int16_t centi;
	int err;

	if (hwmon_data == NULL) {
		return; // espi emi not configured yet
	}

#if DT_NODE_HAS_PROP(PECI_CPU_TEMP_NODE, power_domain)
	/* The domain refuses the claim while the host is off */
	err = pm_device_runtime_get(peci_cpu_temp_dev);
	if (err == -EAGAIN) {
		LOG_DBG("PECI CPU temp skipped, host power off");
		peci_slot_publish(false, HWMON_STS_REASON_HOST_OFF, 0);
		return;
	} else if (err) {
		LOG_WRN("PECI CPU temp resume failed: %d", err);
		peci_slot_publish(false, HWMON_STS_REASON_BUS_ERROR, 0);
		return;
	}
#else
	if (pwrseq_system_state() != SYSTEM_S0_STATE) {
		LOG_DBG("PECI CPU temp skipped, system state %d != SYSTEM_S0_STATE",
			pwrseq_system_state());
		peci_slot_publish(false, HWMON_STS_REASON_HOST_OFF, 0);
		return; // PECI only responds to the CPU while it's powered
	}
#endif

	err = sensor_sample_fetch_chan(peci_cpu_temp_dev, SENSOR_CHAN_DIE_TEMP);
	if (!err)
		err = sensor_channel_get(peci_cpu_temp_dev, SENSOR_CHAN_DIE_TEMP, &temp);
	(void)pm_device_runtime_put(peci_cpu_temp_dev);
	if (err) {
		/* Includes -EBADMSG: the sensor's safe value is not a reading */
		LOG_WRN("PECI CPU temp read failed: %d", err);
		peci_slot_publish(false, temp_err_reason(err), 0);
		return;
	}
	LOG_DBG("PECI CPU temp: %s%d.%06d C",
		(temp.val1 < 0 || temp.val2 < 0) ? "-" : "",
		abs(temp.val1), abs(temp.val2));

	if (!temp_to_centi(&temp, &centi)) {
		LOG_WRN("PECI CPU temp %d C out of range", temp.val1);
		peci_slot_publish(false, HWMON_STS_REASON_BAD_REPLY, 0);
		return;
	}

	peci_slot_publish(true, HWMON_STS_REASON_OK, centi);
}

#elif defined(CONFIG_PECI_OVER_ESPI_ENABLE)

int peci_temp_init(void)
{
	int err = peci_init();

	if (err)
		LOG_WRN("PECI init failed: %d, CPU temp will not be reported", err);

	return err;
}

/*
 * No sensor device: peci_hub.c reads the CPU over eSPI OOB itself, in whole
 * degrees, and never writes the window, so the slot is written here in the
 * same signed format as the sensor-model path. This path has no TjMax to
 * offer, so mon_crit stays HWMON_TEMP_NONE.
 */
static void peci_slot_publish(bool valid, uint8_t reason, int16_t temp)
{
	temp_slot_publish(&hwmon_data->peci_sdata, valid, reason, temp,
			  HWMON_TEMP_NONE);
}

void peci_temp_update(void)
{
	int temp, err;

	if (hwmon_data == NULL) {
		return; // espi emi not configured yet
	}

	if (pwrseq_system_state() != SYSTEM_S0_STATE) {
		peci_slot_publish(false, HWMON_STS_REASON_HOST_OFF, 0);
		return; // PECI only responds to the CPU while it's powered
	}

	err = peci_get_temp(CPU, &temp);
	if (err) {
		LOG_WRN("PECI CPU temp read failed: %d", err);
		peci_slot_publish(false, temp_err_reason(err), 0);
		return;
	}

	LOG_DBG("PECI CPU temp: %d C", temp);

	if (temp < -327 || temp > 327) {
		LOG_WRN("PECI CPU temp %d C out of range", temp);
		peci_slot_publish(false, HWMON_STS_REASON_BAD_REPLY, 0);
		return;
	}

	peci_slot_publish(true, HWMON_STS_REASON_OK, (int16_t)(temp * 100));
}

#endif /* sensor-model PECI node vs CONFIG_PECI_OVER_ESPI_ENABLE */

#else

/* No CPU temp on this build (e.g. eSPI host-temp mode with only the PCH) */
int peci_temp_init(void)
{
	return 0;
}

void peci_temp_update(void)
{
}

#endif /* DT_NODE_HAS_PROP(BOARD_SENSORS_NODE, board_peci_temp_sensor) */

/*
 * PCH temperature, from the sensor device board-pch-temp-sensor points at
 * (e.g. "silicom,espi-host-temp-pch", drivers/espi_host_temp.c), into a
 * mon[] entry. Like PECI it only answers in S0, so it is gated the same way
 * rather than probe_sensor()'d at init.
 */
#if DT_NODE_HAS_PROP(BOARD_SENSORS_NODE, board_pch_temp_sensor)

#define PCH_TEMP_NODE DT_PHANDLE(BOARD_SENSORS_NODE, board_pch_temp_sensor)

/*
 * hwmon_sram slot: mon[15] (EMI offset 0x2e0), which belongs to ADC channel
 * 15, unused on this board. Written as a signed temp slot, the same format
 * as the CPU PECI slot. Keep in sync with app/lom_mgmt/hwmon_sens_cadiz.c.
 */
#define HWMON_PCH_TEMP_MON_IDX 15
BUILD_ASSERT(HWMON_PCH_TEMP_MON_IDX < ARRAY_SIZE(((struct hwmon_sram *)0)->mon));

static const struct device *pch_temp_dev = DEVICE_DT_GET(PCH_TEMP_NODE);

int pch_temp_init(void)
{
	if (!device_is_ready(pch_temp_dev)) {
		LOG_WRN("board-pch-temp-sensor (%s): device not ready",
			pch_temp_dev->name);
		return -ENODEV;
	}

	return 0;
}

/* mon[15] as a signed temp slot; no threshold from this sensor, so no crit */
static void pch_slot_publish(bool valid, uint8_t reason, int16_t temp)
{
	temp_slot_publish(&hwmon_data->mon[HWMON_PCH_TEMP_MON_IDX], valid,
			  reason, temp, HWMON_TEMP_NONE);
}

void pch_temp_update(void)
{
	struct sensor_value temp;
	int16_t centi;
	int err;

	if (hwmon_data == NULL) {
		return; // espi emi not configured yet
	}

#if DT_NODE_HAS_PROP(PCH_TEMP_NODE, power_domain)
	err = pm_device_runtime_get(pch_temp_dev);
	if (err == -EAGAIN) {
		LOG_DBG("PCH temp skipped, host power off");
		pch_slot_publish(false, HWMON_STS_REASON_HOST_OFF, 0);
		return;
	} else if (err) {
		LOG_WRN("PCH temp resume failed: %d", err);
		pch_slot_publish(false, HWMON_STS_REASON_BUS_ERROR, 0);
		return;
	}
#else
	if (pwrseq_system_state() != SYSTEM_S0_STATE) {
		pch_slot_publish(false, HWMON_STS_REASON_HOST_OFF, 0);
		return;
	}
#endif

	err = sensor_sample_fetch_chan(pch_temp_dev, SENSOR_CHAN_DIE_TEMP);
	if (!err)
		err = sensor_channel_get(pch_temp_dev, SENSOR_CHAN_DIE_TEMP, &temp);
	(void)pm_device_runtime_put(pch_temp_dev);
	if (err) {
		LOG_WRN("PCH temp read failed: %d", err);
		pch_slot_publish(false, temp_err_reason(err), 0);
		return;
	}
	LOG_DBG("PCH temp: %d.%03d C", temp.val1, temp.val2);

	if (!temp_to_centi(&temp, &centi)) {
		LOG_WRN("PCH temp %d C out of range", temp.val1);
		pch_slot_publish(false, HWMON_STS_REASON_BAD_REPLY, 0);
		return;
	}

	pch_slot_publish(true, HWMON_STS_REASON_OK, centi);
}

#else

int pch_temp_init(void)
{
	return 0;
}

void pch_temp_update(void)
{
}

#endif /* DT_NODE_HAS_PROP(BOARD_SENSORS_NODE, board_pch_temp_sensor) */

static const struct device *fan_dev[] = {
        DEVICE_DT_GET(DT_ALIAS(fan0)),
        DEVICE_DT_GET(DT_ALIAS(fan1)),
        DEVICE_DT_GET(DT_ALIAS(fan2)),
        DEVICE_DT_GET(DT_ALIAS(fan3)),
        DEVICE_DT_GET(DT_ALIAS(fan4)),
        DEVICE_DT_GET(DT_ALIAS(fan5)),
};

void fan_update(void)
{
	int ret;
	int i;
	struct sensor_value val;
	struct hwmon_fdata *fdata;

	if (hwmon_data == NULL) {
		return; // espi emi not configured yet
	}

	for (i = 0; i < ARRAY_SIZE(fan_dev); i++) {
		fdata = &hwmon_data->fan[i];

		if (!device_is_ready(fan_dev[i])) {
			/* Fan controller held in reset (fans at 100%), see
			 * drivers/fan_reset_hold.c
			 */
			fdata->fan_rpm = 0;
			continue;
		}

		ret = fan_get_speed(fan_dev[i], &val);
		if (ret != 0) {
			LOG_ERR("fan %d (%s) read failed: %d, reporting 0",
				i, fan_dev[i]->name, ret);
			fdata->fan_rpm = 0;
			continue;
		}

		LOG_DBG("fan index %d, name: %s, speed: %d", i, fan_dev[i]->name, val.val1);

		fdata->fan_rpm = val.val1;
	}

}

static const struct device *espi_dev = DEVICE_DT_GET(DT_NODELABEL(espi0));

struct espi_callback pltrst_cb;

static void init_hwmon_data(const struct device *dev, struct espi_callback *cb,
			    struct espi_event event)
{
	int ret;
	uint32_t hwmon_d = 0;

	if (event.evt_type == ESPI_BUS_EVENT_VWIRE_RECEIVED) {
		if ((event.evt_details == ESPI_VWIRE_SIGNAL_PLTRST)) {
			if ((event.evt_data == 1)) {
				ret = espi_read_lpc_request(espi_dev, EMI1_GET_SHARED_MEMORY, &hwmon_d);
				if (ret != 0)
					LOG_INF("Error %d returned from read_lpc_request", ret);
#if DT_NODE_HAS_PROP(BOARD_SENSORS_NODE, board_peci_temp_sensor)
				/* Readers must never see the zeroed PECI slot */
				if (hwmon_d != 0) {
					temp_slot_setup(&((struct hwmon_sram *)hwmon_d)->peci_sdata);
					barrier_dmem_fence_full();
				}
#endif
#if DT_NODE_HAS_PROP(BOARD_SENSORS_NODE, board_pch_temp_sensor)
				/* Same for the PCH slot */
				if (hwmon_d != 0) {
					temp_slot_setup(&((struct hwmon_sram *)hwmon_d)->mon[HWMON_PCH_TEMP_MON_IDX]);
					barrier_dmem_fence_full();
				}
#endif
				hwmon_data = (struct hwmon_sram *)hwmon_d;
			}
		}
	}
}

int sensors_init()
{
	espi_init_callback(&pltrst_cb, init_hwmon_data,
			ESPI_BUS_EVENT_VWIRE_RECEIVED);
	espi_add_callback(espi_dev, &pltrst_cb);

	thermal_sensors_init();
	voltage_monitor_init();
	current_sense_init();
	peci_temp_init();
	pch_temp_init();

	return 0;
}

void sensors_update()
{
	voltage_monitor_update();
	thermal_sensors_update();
	current_sense_update();
	fan_update();
	peci_temp_update();
	pch_temp_update();
}
