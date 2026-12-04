/*
 * Copyright (c) 2023 Silicom Connectivity Solutions, Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>

#include "hwmon_cp.h"
#include "hwmon_sens.h"

LOG_MODULE_DECLARE(lom_mgmt, CONFIG_LOM_MGMT_PROC_LOG_LEVEL);

#if defined(CONFIG_BOARD_MEC172X_ADL_N_CP) && !defined(CONFIG_LOM_MGMT_LARGE_SENSOR_VALUE)
#error "Error: CONFIG_LOM_MGMT_LARGE_SENSOR_VALUE must be enabled"
#endif

/*
  The new added sensors always be stored in contiguous memory locations and at the end,
  so the sensor_id could be calculated by sequence
*/
static struct hwmon_sram_entry_desc maestro_sens_descs[LOM_SENSOR_MAX] = {
	/* hwmon_sdata[16]: 0x100 */
	SENS(0x100, hwmon_in,    6, SENS_DTYPE_FLOAT), /* 12V */
	SENS(0x120, hwmon_in,    7, SENS_DTYPE_FLOAT), /* 5V */
	SENS(0x140, hwmon_in,    8, SENS_DTYPE_FLOAT), /* 3.3V Always On */
	SENS(0x160, hwmon_in,    9, SENS_DTYPE_FLOAT), /* 1.8V Always On */
	SENS(0x180, hwmon_temp,  1, SENS_DTYPE_FLOAT), /* Ambient */
	SENS(0x1a0, hwmon_temp,  2, SENS_DTYPE_FLOAT), /* Core VR */
	SENS(0x1c0, hwmon_temp,  3, SENS_DTYPE_FLOAT), /* DDR */
	SENS(0x220, hwmon_in,   10, SENS_DTYPE_FLOAT), /* 1.8V */
	SENS(0x240, hwmon_temp,  4, SENS_DTYPE_FLOAT), /* CPU */
	SENS(0x260, hwmon_in,   11, SENS_DTYPE_FLOAT), /* VCCIN_AUX */
	SENS(0x280, hwmon_in,   12, SENS_DTYPE_FLOAT), /* 1.2V_VDD2 */
	SENS(0x2c0, hwmon_in,   14, SENS_DTYPE_FLOAT), /* VTT_SODIMM */
	SENS(0x2e0, hwmon_curr, 17, SENS_DTYPE_FLOAT), /* Board Power */

	/* hwmon_peci:      0x300 */
	SENS(0x300, hwmon_temp,  5, SENS_DTYPE_FLOAT), /* CPU PECI */

	/*
	 * !! new sens_id should start from 18 !!
	 */

	/* hwmon.emc230x_fan@33, 8 entries*/
	SENS(0x420, hwmon_fan,  18, SENS_DTYPE_INTEG), /* Fan1_RPM    */
	SENS(0x440, hwmon_fan,  19, SENS_DTYPE_INTEG), /* Fan2_RPM    */
	SENS(0x460, hwmon_fan,  20, SENS_DTYPE_INTEG), /* Fan3_RPM    */
	SENS(0x480, hwmon_fan,  21, SENS_DTYPE_INTEG), /* Fan4_RPM    */
	SENS(0x4a0, hwmon_fan,  22, SENS_DTYPE_INTEG), /* Fan5_RPM    */
	SENS(0x4c0, hwmon_fan,  23, SENS_DTYPE_INTEG), /* Fan6_RPM    */
	SENS(0x4e0, hwmon_fan,  24, SENS_DTYPE_INTEG), /* Fan7_RPM    */
	SENS(0x500, hwmon_fan,  25, SENS_DTYPE_INTEG), /* Fan8_RPM    */

	SENS_END,
};

#define DYN_SENSOR_HWMON_IDX_BASE 43

int lom_mgmt_sens_desc_init(struct hwmon_sram_entry_desc ** descs)
{
	int start_idx;
	int used_max_sens_id = 0;
	int entry_idx = DYN_SENSOR_HWMON_IDX_BASE;
	int i;

	for (i = 0; i < LOM_SENSOR_MAX; i++) {
		if (maestro_sens_descs[i].entry_idx == 0xFFFF) {
			break;
		}
		if (maestro_sens_descs[i].sens_id > used_max_sens_id) {
			used_max_sens_id = maestro_sens_descs[i].sens_id;
		}
	}
	start_idx = i;

	for (i = 0; i < SW_THERMAL_SENSOR_NUM; i++, entry_idx++) {
		maestro_sens_descs[start_idx + i].entry_idx = entry_idx;
		maestro_sens_descs[start_idx + i].sens_type = hwmon_temp;
		maestro_sens_descs[start_idx + i].sens_id   = ++used_max_sens_id;
		maestro_sens_descs[start_idx + i].data_format = SENS_DTYPE_FLOAT;

		LOG_DBG_SENS("<TEMP> SENS[%02d]: { %d, %d, %3d }", start_idx +i,
			maestro_sens_descs[start_idx + i].entry_idx,
			maestro_sens_descs[start_idx + i].sens_type,
			maestro_sens_descs[start_idx + i].sens_id);
	}
	start_idx += SW_THERMAL_SENSOR_NUM;

	for (i = 0; i < SW_VOLTAGE_SENSOR_NUM; i++, entry_idx++) {
		maestro_sens_descs[start_idx + i].entry_idx = entry_idx;
		maestro_sens_descs[start_idx + i].sens_type = hwmon_in;
		maestro_sens_descs[start_idx + i].sens_id   = ++used_max_sens_id;
		maestro_sens_descs[start_idx + i].data_format = SENS_DTYPE_FLOAT;

		LOG_DBG_SENS("<VOLT> SENS[%02d]: { %d, %d, %3d }", start_idx +i,
			maestro_sens_descs[start_idx + i].entry_idx,
			maestro_sens_descs[start_idx + i].sens_type,
			maestro_sens_descs[start_idx + i].sens_id);
	}
	start_idx += SW_VOLTAGE_SENSOR_NUM;

	for (i = 0; i < SW_CURRENT_SENSOR_NUM; i++, entry_idx++) {
		maestro_sens_descs[start_idx + i].entry_idx = entry_idx;
		maestro_sens_descs[start_idx + i].sens_type = hwmon_curr;
		maestro_sens_descs[start_idx + i].sens_id   = ++used_max_sens_id;
		maestro_sens_descs[start_idx + i].data_format = SENS_DTYPE_FLOAT;

		LOG_DBG_SENS("<CURR> SENS[%02d]: { %d, %d, %3d }", start_idx +i,
			maestro_sens_descs[start_idx + i].entry_idx,
			maestro_sens_descs[start_idx + i].sens_type,
			maestro_sens_descs[start_idx + i].sens_id);
	}
	start_idx += SW_CURRENT_SENSOR_NUM;

	for (i = 0; i < SW_POWER_SENSOR_NUM; i++, entry_idx++) {
		maestro_sens_descs[start_idx + i].entry_idx = entry_idx;
		maestro_sens_descs[start_idx + i].sens_type = hwmon_power;
		maestro_sens_descs[start_idx + i].sens_id   = ++used_max_sens_id;
		maestro_sens_descs[start_idx + i].data_format = SENS_DTYPE_FLOAT;

		LOG_DBG_SENS("<POWR> SENS[%02d]: { %d, %d, %3d }", start_idx +i,
			maestro_sens_descs[start_idx + i].entry_idx,
			maestro_sens_descs[start_idx + i].sens_type,
			maestro_sens_descs[start_idx + i].sens_id);
	}
	start_idx += SW_POWER_SENSOR_NUM;

	maestro_sens_descs[start_idx].entry_idx = 0xFFFF;

	LOG_DBG_SENS("<LAST> SENS[%02d]: { -1, %d, %3d }", start_idx,
		maestro_sens_descs[start_idx].sens_type,
		maestro_sens_descs[start_idx].sens_id);


	*descs = maestro_sens_descs;

	DUMP_SENS_DESCS(*descs);

	LOG_INF("Maestro sensor table init OK");

	return 0;
}
