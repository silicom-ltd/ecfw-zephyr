/*
 * Copyright (c) 2023 Silicom Connectivity Solutions, Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>

#include "hwmon_sens.h"

LOG_MODULE_DECLARE(lom_mgmt, CONFIG_LOM_MGMT_PROC_LOG_LEVEL);

static struct hwmon_sram_entry_desc ibiza_sens_descs[LOM_SENSOR_MAX] = {
	/* hwmon_sdata[16]: 0x100 */
	SENS(0x100, hwmon_in,    6, SENS_DTYPE_FLOAT), /* P12V0A        */
	SENS(0x120, hwmon_in,    7, SENS_DTYPE_FLOAT), /* P5V0A         */
	SENS(0x140, hwmon_in,    8, SENS_DTYPE_FLOAT), /* P3V3_ALW_ON   */
	SENS(0x160, hwmon_in,    9, SENS_DTYPE_FLOAT), /* P1V8_ALW_ON   */
	SENS(0x180, hwmon_temp,  1, SENS_DTYPE_FLOAT), /* AmbientTemp   */
	SENS(0x1a0, hwmon_temp,  2, SENS_DTYPE_FLOAT), /* VR_Temp       */
	SENS(0x1c0, hwmon_temp,  3, SENS_DTYPE_FLOAT), /* DDR_Temp      */
	SENS(0x220, hwmon_in,   10, SENS_DTYPE_FLOAT), /* P1V8A         */
	SENS(0x240, hwmon_temp,  4, SENS_DTYPE_FLOAT), /* CPU_Temp      */
	SENS(0x260, hwmon_in,   11, SENS_DTYPE_FLOAT), /* VCCIN_AUX     */
	SENS(0x280, hwmon_in,   12, SENS_DTYPE_FLOAT), /* 1.2V_VDD2     */
	SENS(0x2a0, hwmon_in,   13, SENS_DTYPE_FLOAT), /* P0V95S        */
	SENS(0x2c0, hwmon_in,   14, SENS_DTYPE_FLOAT), /* VTT_SODIMM    */

	SENS(0x2e0, hwmon_curr, 17, SENS_DTYPE_FLOAT), /* PWR_MON       */

	/* hwmon_peci:      0x300 */
	SENS(0x300, hwmon_temp,  5, SENS_DTYPE_FLOAT), /* CPU_PECI_Temp */

	/* hwmon_fdata[4]:  0x320 */
	SENS(0x320, hwmon_fan,  15, SENS_DTYPE_INTEG), /* Fan1_Speed    */
	SENS(0x340, hwmon_fan,  16, SENS_DTYPE_INTEG), /* Fan2_Speed    */

	SENS_END,
};


int lom_mgmt_sens_desc_init(struct hwmon_sram_entry_desc ** descs)
{
	*descs = ibiza_sens_descs;

	DUMP_SENS_DESCS(*descs);

	LOG_INF("Ibiza sensor table init OK");

	return 0;
}
