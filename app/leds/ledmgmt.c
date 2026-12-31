/*
 * Copyright (c) 2023 Silicom Connectivity Solutions, Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/drivers/led.h>
#include "ledmgmt.h"
#include "led_mec172x.h"
#include "board_config.h"
#include "board_led.h"
#include "smc.h"
#include "sci.h"
#include "scicodes.h"
#include "smchost.h"
#include "smchost_extended.h"
#include "smchost_commands.h"
#include "pwrplane.h"
#include "memops.h"
#include "gpio_ec.h"
#include "task_handler.h"
//#include "gamma.h"

LOG_MODULE_REGISTER(ledmgmt, CONFIG_LED_MGMT_LOG_LEVEL);

static struct led_dev *led_tbl;
static uint8_t max_led_dev;
#ifdef CONFIG_SMCHOST_EVENT_DRIVEN_TASK
static struct k_sem led_lock;

void led_request()
{
	k_sem_give(&led_lock);
}
#else
static bool led_update;
#endif

#if 0
struct led_device *led_dev_tbl;
static uint8_t max_led_dev;
static uint8_t led_duty_cycle[16];
static bool led_duty_cycle_change;

void get_pwm_led_peripherals_status(uint8_t *hw_peripherals_sts)
{
	uint8_t idx = 0x0;
#if 0
	/* First byte contains led status, bits 0-3 are led index, bit 7 is
	 * led presence, 1 = present, 0 = not present.  2nd byte indicates type 
	 * (bits 3-0, bits 7-4 indicate group if RGB).
	 * 3rd byte indicates color (if 2nd byte is RGB), 4th byte indicates
	 * panel and position (bits 0-2 panel, 3-4 vertical, 5-6 horizontal).
	 * Panel:
	 * 	0 - Top
	 * 	1 - Bottom
	 * 	2 - Left
	 * 	3 - Right
	 * 	4 - Front
	 * 	5 - Back
	 * 	6 - Unknown
	 *
	 * Vertical Position:
	 * 	0 - Upper
	 * 	1 - Center
	 * 	2 - Lower
	 *
	 * Horzontal Position:
	 * 	0 - Left
	 * 	1 - Center
	 * 	2 - Right 
	 */
#endif
	/*
	 * 2 bytes contain bitmap of led pwms
	 */

	/* Update pwm led status */
	for (idx = 0; idx < max_pwm_dev; idx++) {
		if (led_dev_tbl[idx].num.pwm < 8)
			hw_peripherals_sts[0] |= BIT(led_dev_tbl[idx].num.pwm);
		else
			hw_peripherals_sts[1] |= BIT(led_dev_tbl[idx].num.pwm - 8);
	}
}
#endif

static void init_leds(void)
{
	board_led_dev_tbl_init(&max_led_dev, &led_tbl);
	LOG_INF("Found %d leds", max_led_dev);
	led_init(max_led_dev, led_tbl);

}

bool is_led_controlled_by_host(uint8_t idx)
{
	if (!is_system_in_acpi_mode()) {
		LOG_DBG("LED control is over-ridden when not in ACPI mode.");
		return 0;
	}

	if (!led_tbl[idx].owned) {
		LOG_INF("LED %d is not owned by host", idx);
		return 0;
	}
	return 1;
}

void host_update_led_ownership(uint8_t idx)
{
	if (idx < max_led_dev) {
		led_tbl[idx].owned = 1;
	}
}

void host_update_led_color(uint8_t idx, uint16_t greenblue, uint16_t red)
{
	if (!is_led_controlled_by_host(idx)) {
		LOG_INF("LED %d is not in host control", idx);
		return;
	}
	if (!led_tbl[idx].rgb) {
		LOG_INF("LED %d is not an RGB led", idx);
		return;
	}
	if (idx < max_led_dev) {
		led_tbl[idx].color = ((red & 0xFF) << 16) | greenblue;
		led_tbl[idx].update_color = 1;
#ifndef CONFIG_SMCHOST_EVENT_DRIVEN_TASK
		led_update = 1;
#endif
		LOG_INF("Updating led %d color", idx);
	} else {
		LOG_WRN("Invalid led idx %d", idx);
	}
#ifdef CONFIG_SMCHOST_EVENT_DRIVEN_TASK
	led_request();
#endif
}

void host_update_led_brightness(uint8_t idx, uint8_t brightness)
{
	if (!is_led_controlled_by_host(idx)) {
		LOG_INF("LED %d is not in host control", idx);
		return;
	}

	if (idx < max_led_dev) {
		led_tbl[idx].brightness = brightness;
		led_tbl[idx].update_brightness = 1;
#ifndef CONFIG_SMCHOST_EVENT_DRIVEN_TASK
		led_update = 1;
#endif
		LOG_INF("Updating led %d brightness", idx);
	} else {
		LOG_WRN("Invalid led idx %d", idx);
	}
#ifdef CONFIG_SMCHOST_EVENT_DRIVEN_TASK
	led_request();
#endif
}

void host_update_led_blink(uint8_t idx, uint16_t on, uint16_t off)
{
	if (!is_led_controlled_by_host(idx)) {
		LOG_INF("LED %d is not in host control", idx);
		return;
	}
	if (!led_tbl[idx].rgb && !led_tbl[idx].pwm) {
		LOG_INF("LED %d is not PWM-controlled", idx);
		return;
	}
	if (idx < max_led_dev) {
		led_tbl[idx].on = on;
		led_tbl[idx].off = off;
		led_tbl[idx].update_blink = 1;
#ifndef CONFIG_SMCHOST_EVENT_DRIVEN_TASK
		led_update = 1;
#endif
		LOG_INF("Updating led %d blink rate", idx);
	} else {
		LOG_WRN("Invalid led idx %d", idx);
	}
#ifdef CONFIG_SMCHOST_EVENT_DRIVEN_TASK
	led_request();
#endif
}

#ifdef CONFIG_BOARD_MEC172X_ADL_N_CADIZ
/*
 * Cadiz power LED (LED 0) boot status
 *
 *   EC running, host not in S0           solid orange (EC sign of life only)
 *   S0, ACPI not enabled yet             blinking blue
 *   S0, BIOS sent SMCHOST_ENABLE_ACPI    solid blue
 *   S0, host claimed the LED             host's setting (BIOS ASL: green)
 *
 * BIOS sends SMCHOST_ENABLE_ACPI (0xAA) at the end of POST, before it starts
 * the OS loader, and SMCHOST_DISABLE_ACPI (0xAB) at the start of each POST.
 * The host claims the LED with SMCHOST_UPDATE_LED_SET_OWNER (0x1E), then sets
 * it with SMCHOST_UPDATE_LED_COLOR/BRIGHTNESS (0x1B/0x1C).
 */
#define PWR_LED_IDX		0
#define PWR_LED_ORANGE		0xFF7F00
#define PWR_LED_BLUE		0x0000FF
#define PWR_LED_ORANGE_LEVEL	100
#define PWR_LED_BLUE_LEVEL	255	/* same as the BIOS ASL sets */
#define PWR_LED_BLINK_HALF_MS	500

/* What the EC last wrote to the LED. Valid only while the EC drives it. */
static bool pwr_led_painted;
static uint32_t pwr_led_color;
static uint8_t pwr_led_level;

/* Host slept in S3: the OS resumes and does not set the LED up again */
static bool pwr_led_s3_resume;

static void pwr_led_paint(uint32_t rgb, uint8_t level)
{
	uint8_t color[3] = { rgb >> 16, (rgb >> 8) & 0xFF, rgb & 0xFF };

	if (pwr_led_painted && rgb == pwr_led_color && level == pwr_led_level) {
		return;
	}

	/* On failure, try again on the next pass */
	pwr_led_painted = !led_color_set(PWR_LED_IDX, color) &&
			  !led_brightness_set(PWR_LED_IDX, level);
	pwr_led_color = rgb;
	pwr_led_level = level;
}

static bool pwr_led_is_host_driven(void)
{
	return pwrseq_system_state() == SYSTEM_S0_STATE &&
	       is_system_in_acpi_mode() && led_tbl[PWR_LED_IDX].owned;
}

static void manage_local_leds(void)
{
	static int64_t blink_start;
	static bool blinking;
	struct led_dev *led = &led_tbl[PWR_LED_IDX];
	enum system_power_state state = pwrseq_system_state();

	if (state != SYSTEM_S0_STATE) {
		pwr_led_s3_resume = (state == SYSTEM_S3_STATE);
		blinking = false;
		pwr_led_paint(PWR_LED_ORANGE, PWR_LED_ORANGE_LEVEL);
		return;
	}

	if (!is_system_in_acpi_mode()) {
		/* New boot: the previous OS's claim on the LED is stale */
		if (!pwr_led_s3_resume) {
			led->owned = 0;
			led->on = 0;
			led->off = 0;
			led->update_color = 0;
			led->update_brightness = 0;
			led->update_blink = 0;
		}

		if (!blinking) {
			blinking = true;
			blink_start = k_uptime_get();
		}
		/* Starts with the on phase */
		bool on = !(((k_uptime_get() - blink_start) /
			     PWR_LED_BLINK_HALF_MS) & 1);

		pwr_led_paint(PWR_LED_BLUE, on ? PWR_LED_BLUE_LEVEL : 0);
		return;
	}
	blinking = false;

	if (!pwr_led_is_host_driven()) {
		pwr_led_paint(PWR_LED_BLUE, PWR_LED_BLUE_LEVEL);
		return;
	}

	/* Host drives the LED from here, see manage_leds() */
	if (pwr_led_s3_resume) {
		/* Put back what the OS had set before S3 */
		led->update_color = 1;
		led->update_blink = (led->on != 0);
		pwr_led_s3_resume = false;
#ifndef CONFIG_SMCHOST_EVENT_DRIVEN_TASK
		led_update = 1;
#endif
	}
	pwr_led_painted = false;
}
#endif /* CONFIG_BOARD_MEC172X_ADL_N_CADIZ */

static void manage_leds(void)
{
	/* 
	 * ignore any attempt to control leds outside of S0
	 */
	if ((pwrseq_system_state() != SYSTEM_S0_STATE) ||
		(smchost_is_system_in_cs())) {
		return;
	}
#ifndef CONFIG_SMCHOST_EVENT_DRIVEN_TASK
	if (led_update) {
		led_update = 0;
#endif
		for (uint8_t idx = 0; idx < max_led_dev; idx++) {
#ifdef CONFIG_BOARD_MEC172X_ADL_N_CADIZ
			if (idx == PWR_LED_IDX && !pwr_led_is_host_driven()) {
				continue;
			}
#endif
			if (led_tbl[idx].update_color) {
				uint8_t color[3];
				color[0] = (led_tbl[idx].color) >> 16;
				color[1] = ((led_tbl[idx].color) >> 8) & 0xFF;
				color[2] = led_tbl[idx].color & 0xFF;
				led_color_set(idx, color);
				led_tbl[idx].update_color = 0;
			}	
#if 0
			if (led_tbl[idx].update_brightness) {
				led_brightness_set(idx, led_tbl[idx].brightness);
				led_tbl[idx].update_brightness = 0;
			}
#endif
			if (led_tbl[idx].update_blink) {
				led_blink_set(idx, led_tbl[idx].on, led_tbl[idx].off);
				led_tbl[idx].update_blink = 0;
			}
		}
#ifndef CONFIG_SMCHOST_EVENT_DRIVEN_TASK
	}
#endif
#if 1
	for (uint8_t idx = 0; idx < max_led_dev; idx++) {
#ifdef CONFIG_BOARD_MEC172X_ADL_N_CADIZ
		if (idx == PWR_LED_IDX && !pwr_led_is_host_driven()) {
			continue;
		}
#endif
		if (!led_tbl[idx].on || led_tbl[idx].update_brightness) { // don't change brightness of a blinker
			led_brightness_set(idx, led_tbl[idx].brightness);
			led_tbl[idx].update_brightness = 0;
			if (led_tbl[idx].on) {
				led_tbl[idx].on = 0;
				led_tbl[idx].update_blink = 1;
			}
		}
	}

#endif
}

#if !defined(CONFIG_BOARD_MEC172X_ADL_N_CADIZ) || defined(CONFIG_LED_MANAGEMENT_POST)
static int color_table[] = {
#if 0
	0x9D5FB0, /* magenta-ish */
	0x318261, /* dull green */
	0x0066CC, /* a nice blue */
	0xFF66FF, /* mid pink */
	0xFFFF00, /* strong yellow */
	0x99FF99, /* very light green */
	0xF0183C, /* darkish red */
#endif
	0xFF7F00, /* amber */
};
#endif

#ifndef CONFIG_BOARD_MEC172X_ADL_N_CADIZ
static void manage_local_leds(void)
{
	static uint16_t level = 0;
	static uint16_t countup = 1;
	static const struct device *led_pwm_mc = DEVICE_DT_GET(DT_NODELABEL(pwmmcled0));
	int err;
	static int color_choice = 0;
	static int loops = 0;
	uint8_t colors[3];
	if (pwrseq_system_state() != SYSTEM_S0_STATE) {
		colors[0] = color_table[color_choice] >> 16;
		colors[1] = (color_table[color_choice] >> 8) & 0xFF;
		colors[2] = color_table[color_choice] & 0xFF;
	
		led_set_color(led_pwm_mc, 0, 3, colors);
		err = led_set_brightness(led_pwm_mc, 0, level);
		if (err)
			return;
		if (countup)
			level++;
		else
			level--;

		if (level == 100) {
			countup = 0;
			loops++;
		}
		else if (level == 0)
			countup = 1;
	}
	else if (!is_led_controlled_by_host(0)) {
		colors[0] = color_table[color_choice] >> 16;
		colors[1] = (color_table[color_choice] >> 8) & 0xFF;
		colors[2] = color_table[color_choice] & 0xFF;
		/* set to amber when BIOS booting */
		led_set_color(led_pwm_mc, 0, 3, colors);
		err = led_set_brightness(led_pwm_mc, 0, 100);
	}

	if (loops == 10) {
		color_choice = (color_choice + 1) % ARRAY_SIZE(color_table);
		loops = 0;
	}
}
#endif /* !CONFIG_BOARD_MEC172X_ADL_N_CADIZ */

void ledmgmt_thread(void *p1, void *p2, void *p3)
{
#ifndef CONFIG_SMCHOST_EVENT_DRIVEN_TASK
	uint32_t normal_period = *(uint32_t *)p1;
#endif

	LOG_INF("LEDMGMT thread starting");
	init_leds();

#ifdef CONFIG_SMCHOST_EVENT_DRIVEN_TASK
	k_sem_init(&led_lock, 0, 1);
#endif
	while (true) {
#ifndef CONFIG_SMCHOST_EVENT_DRIVEN_TASK
		k_msleep(normal_period);
		manage_local_leds();
		manage_leds();
#else
		manage_local_leds();
		k_sem_take(&led_lock, Z_TIMEOUT_MS(5));
		manage_leds();
#endif
	}
}

#ifdef CONFIG_LED_MANAGEMENT_POST
void ledmgmt_post_thread(void *p1, void *p2, void *p3)
{
	extern struct acpi_tbl g_acpi_tbl;

	uint32_t normal_period = *(uint32_t *)p1;
	static int color_choice = 0;
	static int blinking = 0;

	LOG_INF("LEDMGMT_POST thread starting");

	while (true) {
#if 0
		if (!blinking) {
			k_msleep(normal_period);
			g_acpi_tbl.acpi_led_val_l = 0;
			g_acpi_tbl.acpi_led_val_h = 0;
			smchost_cmd_led_handler(SMCHOST_UPDATE_LED_BLINK);
		} else {
			k_msleep(normal_period*4);
			blinking++;
			blinking %= 4;
		}
#endif
		if (!blinking) {
			k_msleep(normal_period);
		if (pwrseq_system_state() != SYSTEM_S0_STATE) {
			g_acpi_tbl.acpi_led_val_l = 0;
			g_acpi_tbl.acpi_led_val_h = 0;
			smchost_cmd_led_handler(SMCHOST_UPDATE_LED_BRIGHTNESS);
			continue;
		}
		g_acpi_tbl.acpi_led_val_l = color_table[color_choice] & 0xFFFF;
		g_acpi_tbl.acpi_led_val_h = color_table[color_choice] >> 16;
		g_acpi_tbl.acpi_led_idx = 0;

		smchost_cmd_led_handler(SMCHOST_UPDATE_LED_COLOR);
		g_acpi_tbl.acpi_led_val_l = 50;
		smchost_cmd_led_handler(SMCHOST_UPDATE_LED_BRIGHTNESS);
		color_choice++;
		if (color_choice == 7) {
			g_acpi_tbl.acpi_led_val_l = 100;
			g_acpi_tbl.acpi_led_val_h = 100;
			smchost_cmd_led_handler(SMCHOST_UPDATE_LED_BLINK);
			blinking = 1;
		}
		color_choice %= ARRAY_SIZE(color_table);
		} else {
			k_msleep(normal_period*4);
			blinking++;
			blinking %= 4;
			if (!blinking) {
				g_acpi_tbl.acpi_led_val_l = 1;
				g_acpi_tbl.acpi_led_val_h = 0;
				smchost_cmd_led_handler(SMCHOST_UPDATE_LED_BLINK);
			}
		}
	}
}
#endif
