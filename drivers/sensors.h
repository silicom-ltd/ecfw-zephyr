/*
 * Copyright (c) 2024 Silicom Connectivity Solutions Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef __SENSORS_H__
#define __SENSORS_H__

/**
 * @brief Initialize thermal sensor module.
 *
 * @param adc_channel_bits bit field value for the adc channels to be enabled.
 *
 * @return 0 if success, otherwise error code.
 */
int thermal_sensors_init(void);
int voltage_sensors_init(void);
int current_sense_init(void);
int peci_temp_init(void);


/**
 * @brief  Read all the thermal sensors.
 *
 * This function call reads all ADC thermal sensors enabled in init, and
 * updates adc_temp_val array for respective ADC channel reads.
 */
void thermal_sensors_update(void);
void voltage_sensors_update(void);

/**
 * @brief Read CPU die temperature via PECI and update hwmon_data->peci_sdata.
 *
 * No-op unless the board-sensors devicetree node declares
 * board-peci-temp-sensor; see drivers/sensors.c.
 */
void peci_temp_update(void);

/**
 * @brief Read PCH temperature and update its hwmon_data->mon[] entry.
 *
 * No-op unless the board-sensors devicetree node declares
 * board-pch-temp-sensor; see drivers/sensors.c.
 */
int pch_temp_init(void);
void pch_temp_update(void);

#endif	/* __THERMAL_SENSOR_H__ */
