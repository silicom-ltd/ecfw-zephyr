/*
 * Copyright (c) 2024 Silicom Connectivity Solutions Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef __HWMON_H__
#define __HWMON_H__

#define THERMISTOR_TYPE 16
#define VOLTAGE_TYPE 96
#define CURRENT_TYPE 32
#if 0
enum sensor_type {
	NULL,	/* unimplemented */
	thermistor0 = THERMISTOR_TYPE,
	thermistor1,
	thermistor2,
	thermistor3,
	thermistor4,
	thermistor5,
	thermistor6,
	thermistor7,
	thermistor8,
	thermistor9,
	thermistor10,
	thermistor11,
	thermistor12,
	thermistor13,
	thermistor14,
	thermistor15,
	current0 = CURRENT_TYPE,
	current1,
	current2,
	current3,
	current4,
	current5,
	current6,
	current7,
	current8,
	current9,
	current10,
	current11,
	current12,
	current13,
	current14,
	current15,
	vin0 = VOLTAGE_TYPE,
	vin1,
	vin2,
	vin3,
	vin4,
	vin5,
	vin6,
	vin7,
	vin8,
	vin9,
	vin10,
	vin11,
	vin12,
	vin13,
	vin14,
	vin15,
};
#endif

enum sensor_types {
	hwmon_chip,
	hwmon_temp,
	hwmon_in,
	hwmon_curr,
	hwmon_power,
	hwmon_energy,
	hwmon_humidity,
	hwmon_fan,
	hwmon_pwm,
	hwmon_intrusion,
	hwmon_max,
};

struct hwmon_sdata {
	uint16_t mon_in;	/* 0x0 */
	uint16_t mon_max;	/* 0x2 */
	uint16_t mon_crit;	/* 0x4 */
	uint16_t mon_hyst;	/* 0x6 */
	uint16_t mon_min;	/* 0x8 */
	uint16_t mon_alarm;	/* 0xa */
	uint16_t mon_target;	/* 0xc */
	uint16_t multiplier;	/* 0xe */
	uint16_t mon_sts;	/* 0x10*/
	uint16_t mon_cfg;	/* 0x12 */
	uint16_t type;		/* 0x14 */
	uint16_t seq;		/* 0x16 update counter, see HWMON_SDATA_TYPE_PECI */
} __attribute__ ((packed, aligned(32)));

/*
 * CPU PECI temperature slot (EMI 0x300) as a struct hwmon_sdata, used when
 * the x86-peci-temp sensor driver is in the build (Cadiz):
 *  mon_in, mon_max, mon_min, mon_crit: signed 16-bit, 0.01 C units
 *    (-327.67 to +327.67 C), stored in the u16 fields as two's complement.
 *    mon_in is HWMON_TEMP_NONE unless mon_sts has HWMON_STS_VALID, so the
 *    value alone says whether there is a reading. mon_max/mon_min are the
 *    highest/lowest valid reading since the slot was set up, mon_crit is
 *    TjMax; HWMON_TEMP_NONE (0x8000) = no value yet.
 *  multiplier: always 0. hyst, alarm, target, cfg: 0, reserved.
 *  mon_sts: HWMON_STS_VALID and a HWMON_STS_REASON_* code.
 *  type: HWMON_SDATA_TYPE_PECI. EC images up to 6.7 use struct hwmon_peci
 *    here and leave this offset 0, so readers use it to tell the formats
 *    apart.
 *  seq: incremented before and after every update (odd = update in
 *    progress). A reader accepts a snapshot only if seq was even and the
 *    same before and after it read the other fields.
 * Full spec for host-side readers: EC_PECI_SLOT_SPEC.md in the Cadiz
 * platform driver tree.
 */
#define HWMON_SDATA_TYPE_PECI		6	/* Linux hwmon temp type: Intel PECI */
#define HWMON_TEMP_NONE			((int16_t)0x8000)
#define HWMON_STS_VALID			(1u << 0)
#define HWMON_STS_REASON_POS		4
#define HWMON_STS_REASON_MASK		(0xFu << HWMON_STS_REASON_POS)
#define HWMON_STS_REASON_OK		0
#define HWMON_STS_REASON_HOST_OFF	1	/* host not in S0 */
#define HWMON_STS_REASON_NOT_READY	2	/* sensor not ready (TjMax not read yet) */
#define HWMON_STS_REASON_BUS_ERROR	3	/* PECI transfer, FCS or resume error */
#define HWMON_STS_REASON_BAD_REPLY	4	/* CPU replied with an error or invalid value */

struct hwmon_peci {
	uint16_t peci_in;	/* 0x0, degrees C resolution */
	uint16_t :16;
	uint16_t peci_tjmax;	/* 0x2 */
	uint16_t peci_raw;	/* 0x4 2s complement 1/64 degree */
	uint16_t rsvd[3];
	uint16_t multiplier;
} __attribute__ ((packed, aligned(32)));

struct hwmon_fdata {
	uint16_t fan_rpm;
	uint16_t fan_max;
	uint16_t rsvd0;
	uint16_t rsvd1;
	uint16_t fan_min;
	uint16_t fan_alarm;
	uint16_t fan_target;
	uint16_t rsvd2;
	uint16_t fan_sts;
	uint16_t fan_cfg;
} __attribute__ ((packed, aligned(32)));

struct hwmon_pdata {
	uint16_t pwm_in;
} __attribute__ ((packed, aligned(32)));

struct hwmon_sram {
	uint8_t rsvd[0x100];
	struct hwmon_sdata mon[16];
	union {
		/* Intel peci_hub.c path (CONFIG_PECI_OVER_ESPI_ENABLE) */
		struct hwmon_peci peci;
		/* x86-peci-temp path (Cadiz), see HWMON_SDATA_TYPE_PECI */
		struct hwmon_sdata peci_sdata;
	};
	struct hwmon_fdata fan[6];
	struct hwmon_pdata pwm[6];
} __attribute__ ((packed, aligned(32)));


//struct hwmon_sram *hwmon_data;

int voltage_monitor_init(void);
void voltage_monitor_update(void);
void current_sense_update(void);
void fan_update(void);

/**
 * @brief Initialize sensor module.
 *
 * @return 0 if success, otherwise error code.
 */
int sensors_init(void);


/**
 * @brief  Read all the ADC sensors.
 *
 * This function call reads all ADC sensors enabled in init, and
 * updates hwmon struct for respective ADC channel reads.
 */
void sensors_update(void);

#endif	/* __HWMON_H__ */
