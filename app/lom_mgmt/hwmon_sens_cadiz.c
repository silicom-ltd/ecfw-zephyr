/*
 * Copyright (c) 2023 Silicom Connectivity Solutions, Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/devicetree.h>
#include <zephyr/logging/log.h>

#include "hwmon_sens.h"

LOG_MODULE_DECLARE(lom_mgmt, CONFIG_LOM_MGMT_PROC_LOG_LEVEL);

/* CPU (0x300) and PCH (0x2e0) temps are signed 0.01 C slots */

static struct hwmon_sram_entry_desc cadiz_sens_descs[LOM_SENSOR_MAX] = {
	/* hwmon_sdata[16]: 0x100 */
	SENS(0x100, hwmon_in,    1, SENS_DTYPE_FLOAT), /* 12V             */
	SENS(0x120, hwmon_in,    2, SENS_DTYPE_FLOAT), /* 5V              */
	SENS(0x140, hwmon_in,    3, SENS_DTYPE_FLOAT), /* 3.3V            */
	SENS(0x160, hwmon_in,    4, SENS_DTYPE_FLOAT), /* 0.85V           */

	SENS(0x1a0, hwmon_in,    5, SENS_DTYPE_FLOAT), /* 1.8V Processor  */

	SENS(0x220, hwmon_in,    6, SENS_DTYPE_FLOAT), /* 1.8V            */
	SENS(0x240, hwmon_curr,  7, SENS_DTYPE_FLOAT), /* EXP_B_POWER_MON */
	SENS(0x260, hwmon_in,    8, SENS_DTYPE_FLOAT), /* VCCIN_AUX       */
	SENS(0x280, hwmon_in,    9, SENS_DTYPE_FLOAT), /* 1.065V VDD2     */
	SENS(0x2a0, hwmon_curr, 10, SENS_DTYPE_FLOAT), /* VOUT_PWR_MON    */
	SENS(0x2c0, hwmon_in,   11, SENS_DTYPE_FLOAT), /* VDDQ 0.5V       */

#if DT_NODE_HAS_PROP(DT_NODELABEL(board_sensors), board_peci_temp_sensor)
	SENS(0x300, hwmon_temp, 12, SENS_DTYPE_SFIX_CENTI), /* PECI_CPU_Temp   */
#endif

	/* hwmon_fdata[4]:  0x320 */
	SENS(0x320, hwmon_fan,  13, SENS_DTYPE_INTEG), /* Fan1_Speed    */
	SENS(0x340, hwmon_fan,  14, SENS_DTYPE_INTEG), /* Fan2_Speed    */
	SENS(0x360, hwmon_fan,  15, SENS_DTYPE_INTEG), /* Fan3_Speed    */
	SENS(0x380, hwmon_fan,  16, SENS_DTYPE_INTEG), /* Fan4_Speed    */
	SENS(0x3a0, hwmon_fan,  17, SENS_DTYPE_INTEG), /* Fan5_Speed    */
	SENS(0x3c0, hwmon_fan,  18, SENS_DTYPE_INTEG), /* Fan6_Speed    */

#ifdef CONFIG_ESPI_HOST_TEMP_PCH
	/* mon[15], signed temp slot like PECI: drivers/sensors.c pch_temp_update() */
	SENS(0x2e0, hwmon_temp, 19, SENS_DTYPE_SFIX_CENTI), /* PCH_Temp      */
#endif

	SENS_END,
};


int lom_mgmt_sens_desc_init(struct hwmon_sram_entry_desc ** descs)
{
	*descs = cadiz_sens_descs;

	DUMP_SENS_DESCS(*descs);

	LOG_INF("Cadiz sensor table init OK");

	return 0;
}
