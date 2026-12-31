/*
 * Copyright (c) 2019 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/espi.h>
#include <zephyr/logging/log.h>
#include "gpio_ec.h"
#include "espi_hub.h"
#include "espioob_mngr.h"
#ifdef CONFIG_ESPI_SAF
#include "saf_config.h"
#endif
#include "system.h"
#include "pwrplane.h"
#include "pwrseq_utils.h"
#include "board_config.h"
#include "postcodemgmt.h"
#include "port80display.h"
#include "sci.h"
#include "smc.h"
#include "scicodes.h"
#include "deepsx.h"
#include "dswmode.h"
#include "pseudog3.h"
#ifdef CONFIG_SOC_DEBUG_AWARENESS
#include "soc_debug.h"
#endif
#include "pwrseq_timeouts.h"
#include "errcodes.h"
#include "vci.h"
#ifdef CONFIG_THERMAL_MANAGEMENT
#include "fan.h"
#endif
#ifdef CONFIG_THERMAL_MANAGEMENT_V2
#include "rpmfan.h"
#endif
#include "kbchost.h"
#include "task_handler.h"
#include "softstrap.h"
#include "smchost.h"
#ifdef CONFIG_DNX_SUPPORT
#include "dnx.h"
#endif
#include "vrtt.h"
#ifdef CONFIG_HOST_POWER_DOMAIN
#include "host_power_domain.h"
#endif

LOG_MODULE_REGISTER(pwrmgmt, CONFIG_PWRMGT_LOG_LEVEL);

/* Tell host-dependent devices whether the host is powered */
#ifdef CONFIG_HOST_POWER_DOMAIN
static const struct device *const host_pd =
	DEVICE_DT_GET_ONE(silicom_host_power_domain);
#define host_pd_set(on)	(void)host_power_domain_set(host_pd, (on))
#else
#define host_pd_set(on)	do { } while (0)
#endif

/* For more details for below signals refer to platform design guidelines
 * If not explicitly indicated delays are in miliseconds.
 */

/* VCCST_PWRGD & PM_PCH_PWROK to be generated together 2ms after
 * ALL_SYS_PWRGD (6ms on Cadiz)
 */
#ifdef CONFIG_BOARD_MEC172X_ADL_N_CADIZ
#define VR_ON_RAMP_DELAY_US    6000U
#else
#define VR_ON_RAMP_DELAY_US    2000U
#endif

#define PM_PWROFF_DELAY_US     500U

/* PCH_PWROK to be generated T36 = 99 ms after SYS_PWROK */
#define SYS_PWR_OK_DELAY       99U

/* PM_RSMRST_ should be released 200 ms after PM_RSMRST_PWRGD */
#define PM_RSMRST_DELAY        200U

/* Different types of chargers that will be used to indicate over 0x89.
 * 0x01 -> Traditional Type
 * 0x02 -> Hybrid Type
 * 0x03 -> NVDC
 */
#define CTYPE_NVDC	0x03

/* Track power sequencing events */
struct pwr_flags g_pwrflags;
static bool pwrseq_timeout_disabled;
static bool pwrseq_failure;

/* System state machine */
static enum system_power_state current_state;
static enum system_power_state next_state;

#ifdef CONFIG_TRACK_ALL_ACPI_SLEEP_SIGNALS
#define SLP_SIG_S3 0x1
#define SLP_SIG_S4 0x2
#define SLP_SIG_S5 0x4
static int asserted_slp_sigs;
#endif

/* Handle S5 entry/exit and G3 exit */
static void power_off(void);
static int power_on(void);
static void suspend(void);
static int resume(void);
static void pwrseq_reset(void);

/* This global variable is used mostly for pin configuration in board init */
uint8_t boot_mode_maf;

enum system_power_state pwrseq_system_state(void)
{
	return current_state;
}

void disable_ec_timeout(void)
{
	if (!pwrseq_timeout_disabled) {
		pwrseq_timeout_disabled = true;
	}
}

bool ec_timeout_status(void)
{
	return pwrseq_timeout_disabled;
}

void ec_evaluate_timeout(void)
{
	int level;

	level = gpio_read_pin(TIMEOUT_DISABLE);
	LOG_WRN("%s pmc_gpio: %d", __func__, level);
	if (level < 0) {
		LOG_ERR("Fail to read timeout HW strap");
	} else if (level == 0) {
		pwrseq_timeout_disabled = true;
		LOG_WRN("EC WDT disabled");
	} else {
		pwrseq_timeout_disabled = false;
		LOG_WRN("EC WDT enabled");
	}
}

static void pwrseq_slp_handler(uint32_t signal, uint32_t status)
{
	/* De-assert always indicates transition to S0 */
	if (status) {
		switch (current_state) {
		case SYSTEM_G3_STATE:
		case SYSTEM_S3_STATE:
		case SYSTEM_S4_STATE:
		case SYSTEM_S5_STATE:
			next_state = SYSTEM_S0_STATE;
			break;
		default:
			LOG_WRN("<UP> SLP_SX[%d] while at %x", signal, current_state);
			break;
		}
	} else {
		/* SLPx assertion indicates a specific power system state */
#ifndef CONFIG_TRACK_ALL_ACPI_SLEEP_SIGNALS
		switch (current_state) {
		case SYSTEM_S0_STATE:
			if (signal == ESPI_VWIRE_SIGNAL_SLP_S3) {
				LOG_DBG("SLP S3 asserted");
				next_state = SYSTEM_S3_STATE;
			} else if (signal == ESPI_VWIRE_SIGNAL_SLP_S4) {
				LOG_DBG("SLP S4 asserted");
		//		if (next_state != SYSTEM_S5_STATE)
					next_state = SYSTEM_S4_STATE;
			} else if (signal == ESPI_VWIRE_SIGNAL_SLP_S5) {
				LOG_DBG("SLP S5 asserted");
				next_state = SYSTEM_S5_STATE;
			}
			break;
		default:
			LOG_WRN("<DN> SLP_SX[%d] while at %x", signal, current_state);
		}
#else
		if (current_state >= SYSTEM_S0_STATE && current_state <= SYSTEM_S5_STATE) {
			switch (signal) {
			case ESPI_VWIRE_SIGNAL_SLP_S3:
				LOG_DBG("SLP S3 asserted");
				if (current_state > SYSTEM_S3_STATE) {
					LOG_WRN("<DN> SLP_SX[%d] rewind: curr %d",
						signal, current_state);
				}
				asserted_slp_sigs |= SLP_SIG_S3;
				break;
			case ESPI_VWIRE_SIGNAL_SLP_S4:
				LOG_DBG("SLP S4 asserted");
				if (current_state > SYSTEM_S4_STATE) {
					LOG_WRN("<DN> SLP_SX[%d] rewind: curr %d",
						signal, current_state);
				}
				asserted_slp_sigs |= SLP_SIG_S4;
				break;
			case ESPI_VWIRE_SIGNAL_SLP_S5:
				LOG_DBG("SLP S5 asserted");
				asserted_slp_sigs |= SLP_SIG_S5;
				break;
			default:
				LOG_ERR("Unexpected signal %d", signal);
				return;
			}

			/* Got SLP_SX, host already leaved from S0 state, disable SCI */
			if (asserted_slp_sigs) {
				g_acpi_state_flags.sci_enabled = 0;
			}

			/* Update state, when have received all three SLP_SX signals */
			if (asserted_slp_sigs == (SLP_SIG_S3 | SLP_SIG_S4 | SLP_SIG_S5)) {
				next_state = SYSTEM_S5_STATE;
			}
		}
		else {
			LOG_WRN("<DN> SLP_SX[%d] while at %x", signal, current_state);
		}
#endif
	}
}

static void pwrseq_sus_handler(uint8_t status)
{
	/*For PG3, send SUS ACK for SUS WARN*/
	if (!dsw_enabled()) {
		LOG_DBG("Send ACK SUS WARN %d", status);
		espihub_send_vw(ESPI_VWIRE_SIGNAL_SUS_ACK, status);
	}
}

static void handle_spi_sharing(uint8_t boot_mode)
{
	switch (boot_mode) {
	case FLASH_BOOT_MODE_SAF:
		LOG_DBG("Booted in SAF mode");
		/* TODO: set FET HIGH, not possible in MECC card */
#ifdef CONFIG_ESPI_SAF
		initialize_saf_bridge();
#endif
		break;
	case FLASH_BOOT_MODE_G3_SHARING:
		LOG_DBG("Booted in G3 mode");
		/* TODO: set FET LOW, not possible in MECC card */
		break;
	case FLASH_BOOT_MODE_MAF:
		boot_mode_maf = 1;
		LOG_DBG("Booted in MAF mode");
		break;
	default:
		LOG_DBG("Boot in %x mode", boot_mode);
		break;
	}
}

static int wait_for_pin_level(uint32_t port_pin, uint16_t timeout,
			uint32_t exp_level)
{
	uint16_t loop_cnt = timeout;
	int level;

	do {
		/* Passes the enconded gpio(port_pin) to the gpio driver */
		level = gpio_read_pin(port_pin);
		if (level < 0) {
			LOG_ERR("Failed to read %x ", gpio_get_pin(port_pin));
			return -EIO;
		}

		if (exp_level == level) {
			LOG_DBG("Pin [%d]: %x",
				get_absolute_gpio_num(port_pin), exp_level);
			break;
		}

		k_usleep(100);
		loop_cnt--;
	} while (loop_cnt > 0 || (timeout == PWR_SEQ_TIMEOUT_FOREVER) ||
		ec_timeout_status());

	if (loop_cnt == 0) {
		LOG_DBG("Timeout [%x]: %x", gpio_get_pin(port_pin), level);
		return -ETIMEDOUT;
	}

	return 0;
}

static inline int wait_for_pin(uint32_t port_pin, uint16_t timeout,
			       uint32_t exp_level)
{
	if (pwrseq_timeout_disabled) {
		timeout = PWR_SEQ_TIMEOUT_FOREVER;
	}

	return wait_for_pin_level(port_pin, timeout, exp_level);
}

static inline int wait_for_vwire(uint8_t signal, uint16_t timeout,
				uint8_t exp_level, bool ack_req)
{
	if (pwrseq_timeout_disabled) {
		timeout = PWR_SEQ_TIMEOUT_FOREVER;
	}

	return espihub_wait_for_vwire(signal, timeout, exp_level, ack_req);
}

static inline int wait_for_espi_reset(uint8_t exp_sts, uint16_t timeout)
{
	if (pwrseq_timeout_disabled) {
		timeout = PWR_SEQ_TIMEOUT_FOREVER;
	}

	return espihub_wait_for_espi_reset(exp_sts, timeout);
}

static int check_slp_signals(void)
{
	int ret;

	/* Check for SLPS5#, SLPS4#, SLPS3# signals */
	ret = wait_for_vwire(ESPI_VWIRE_SIGNAL_SLP_S5,
			     TIMEOUT_TO_US(sw_strps()->timeouts.slp_s5),
			     ESPIHUB_VW_HIGH, false);
	if (ret) {
		pwrseq_error(ERR_PM_SLPS5);
		return ret;
	}

	ret = wait_for_vwire(ESPI_VWIRE_SIGNAL_SLP_S4,
			     TIMEOUT_TO_US(sw_strps()->timeouts.slp_s4),
			     ESPIHUB_VW_HIGH, false);
	if (ret) {
		pwrseq_error(ERR_PM_SLPS4);
		return ret;
	}

	ret = wait_for_vwire(ESPI_VWIRE_SIGNAL_SLP_S3, SLPS3_TIMEOUT,
			     ESPIHUB_VW_HIGH, false);
	if (ret) {
		pwrseq_error(ERR_PM_SLPS3);
		return ret;
	}

	return 0;
}

void pwrseq_error(uint8_t error_code)
{
	LOG_ERR("%s: %d", __func__, error_code);

	pwrseq_failure = true;
	host_pd_set(false);
#ifdef CONFIG_POSTCODE_MANAGEMENT
	update_error(error_code);
#endif
	k_msleep(100);
	gpio_write_pin(PCH_PWROK, 0);
	gpio_write_pin(SYS_PWROK, 0);
}

void pwrseq_reset(void)
{
	LOG_DBG("%s", __func__);

	pwrseq_failure = false;

#ifdef CONFIG_POSTCODE_MANAGEMENT
	/* Clear port 80 */
	update_error(ERR_NONE);
#endif
}

static inline int pwrseq_task_init(void)
{
	int ret;

	LOG_DBG("Power initialization...");

#ifdef CONFIG_SOC_DEBUG_AWARENESS
	soc_debug_init();
#endif
#ifdef CONFIG_DNX_EC_ASSISTED_TRIGGER
	dnx_ec_assisted_init();
#endif

	/* the charger type as of now is updated with a static value */
	g_acpi_tbl.acpi_ctype_value = CTYPE_NVDC;

	/* SW strap always takes precedence */
#ifdef CONFIG_POWER_SEQUENCE_DISABLE_TIMEOUTS
	pwrseq_timeout_disabled = true;
	LOG_WRN("SW timeouts disabled: %d", pwrseq_timeout_disabled);
#else
#ifndef CONFIG_SOC_DEBUG_CONSENT_GPIO
	/* Intel SoC debug consent is communicated via SoC-bootstall pin and
	 * connected to same path for legacy EC WDT HW strap.
	 * However, Soc-bootstall is stable only have predetermined time,
	 * EC WDT can be sampled immediately only if SoC debug consent is not
	 * supported.
	 */
	ec_evaluate_timeout();
#endif /* CONFIG_SOC_DEBUG_CONSENT_GPIO */
#endif /* CONFIG_POWER_SEQUENCE_DISABLE_TIMEOUTS */

	handle_spi_sharing(espihub_boot_mode());
	gpio_write_pin(PM_PWRBTN, 1);

	/* Disable VBAT powered VCI logic */
	//vci_disable();

	ret = wait_for_pin(RSMRST_PWRGD,
			   RSMRST_PWRDG_TIMEOUT, 1);
	if (ret) {
		pwrseq_error(ERR_RSMRST_PWRGD);
		return ret;
	}

	if (espihub_boot_mode() == FLASH_BOOT_MODE_MAF) {
		/* If the board is in MAF mode and the execution reached this
		 * point, then it is obvious ESPI_RESET already ocurred.
		 * However, we read the reset signal as GPIO061 even when the
		 * pin is in alt mode 1(ESPI_RST#). Bear in mind this is may
		 * not be portable across SOCs.
		 */
		ret = wait_for_pin(ESPI_RESET_MAF,
				   TIMEOUT_TO_US(sw_strps()->timeouts.espi_rst),
				   1);
		if (ret) {
			pwrseq_error(ERR_ESPIRESET);
			return ret;
		}
#if defined(CONFIG_BOARD_MEC172X_AZBEACH) || defined(CONFIG_BOARD_MEC172X_ADL_N) || \
	defined(CONFIG_BOARD_MEC172X_ADL_N_CADIZ)
	} else if (espihub_boot_mode() == FLASH_BOOT_MODE_OWN) {
		/* be aware that pvt flash boot mode is used in both VRTT test
		 * and early board debug
		 */
		LOG_DBG("PM_RSMRST_PVT_BOOT");
		ret = gpio_write_pin(PM_RSMRST, 1);
		if (ret) {
			LOG_ERR("Failed to write PM_RSMRST");
			return ret;
		}
#if CONFIG_VRTT_TESTING
		vrtt_test_init();
#endif
#endif
	} else {
		LOG_DBG("PM_RSMRST_G3SAF_P");
		ret = gpio_write_pin(PM_RSMRST, 1);
		if (ret) {
			LOG_ERR("Failed to write PM_RSMRST");
			return ret;
		}

		ret = wait_for_espi_reset(ESPI_WAIT_TRUE,
				TIMEOUT_TO_US(sw_strps()->timeouts.espi_rst));
		if (ret) {
			pwrseq_error(ERR_ESPIRESET);
			return ret;
		}
	}

#ifdef CONFIG_DNX_SUPPORT
	dnx_handle_early_handshake();
#endif

	/* In MAF mode, manually send the SUS_ACK if automatic ACK
	 * is diabled in the espi driver. This is because the SUS_WARN
	 * isr event arrives before the ESPI callbacks are configured
	 * in the EC app; therefore the notification never reaches the
	 * EC application.
	 * For G3 exit same approach can be be used to simplify logic.
	 */

#ifndef CONFIG_ESPI_AUTOMATIC_WARNING_ACKNOWLEDGE
	/* This function performs when required SUS_ACK */
	ret = wait_for_vwire(ESPI_VWIRE_SIGNAL_SUS_WARN,
			TIMEOUT_TO_US(sw_strps()->timeouts.sus_wrn),
			ESPIHUB_VW_HIGH, true);
	/* Only perform SUS_WRN timeout if DSx is enabled */
	if (ret && dsw_enabled()) {
		pwrseq_error(ERR_PM_SUS_WARN);
		return ret;
	}
#endif
	espihub_add_state_handler(pwrseq_slp_handler);
	espihub_add_warn_handler(ESPIHUB_SUSPEND_WARNING, pwrseq_sus_handler);

	return ret;
}

static bool pwrseq_handle_transition_to_s0(void)
{
	bool valid_transition = false;
	int ret;

	switch (current_state) {
	case SYSTEM_G3_STATE: /* G3 -> S0 */
	case SYSTEM_S5_STATE: /* S5 -> S0 */
	case SYSTEM_S4_STATE: /* S4 -> S0 */
		ret = check_slp_signals();
		if (ret) {
			LOG_ERR("SLP signal timeout error");
			break;
		}
		ret = power_on();
		if (ret) {
			LOG_ERR("power_on() error");
			break;
		}
		valid_transition = true;
		break;
	case SYSTEM_S3_STATE: /* S3 -> S0 */
		ret = resume();
		if (ret) {
			LOG_ERR("resume() error");
			break;
		}
		valid_transition = true;
		break;
	case SYSTEM_S0_STATE: /* S0 -> S0 */
	default:
		/* No action */
		break;
	}

	return valid_transition;
}

static bool pwrseq_handle_transition_to_s3(void)
{
	bool valid_transition = false;

	switch (current_state) {
	case SYSTEM_S0_STATE: /* S0 -> S3 */
		suspend();
		valid_transition = true;
	case SYSTEM_G3_STATE: /* G3 -> S3 */
	case SYSTEM_S5_STATE: /* S5 -> S3 */
	case SYSTEM_S4_STATE: /* S4 -> S3 */
		/* valid transition with no action */
		valid_transition = true;
		break;
	case SYSTEM_S3_STATE: /* S3 -> S3 */
	default:
		break;
	}

	return valid_transition;
}

static bool pwrseq_handle_transition_to_s4(void)
{
	bool valid_transition = false;

	switch (current_state) {
	case SYSTEM_S3_STATE: /* S3 -> S4 */
	case SYSTEM_S0_STATE: /* S0 -> S4 */
		power_off();
		valid_transition = true;
		break;
	case SYSTEM_G3_STATE: /* G3 -> S4 */
	case SYSTEM_S5_STATE: /* S5 -> S4 */
		/* valid transition with no action */
		valid_transition = true;
		break;
	case SYSTEM_S4_STATE: /* S4 -> S4 */
	default:
		break;
	}

	return valid_transition;
}

static bool pwrseq_handle_transition_to_s5(void)
{
	bool valid_transition = false;

	switch (current_state) {
	case SYSTEM_S3_STATE: /* S3 -> S5 */
	case SYSTEM_S0_STATE: /* S0 -> S5 */
		power_off();
		valid_transition = true;
		break;
	case SYSTEM_G3_STATE: /* G3 -> S5 */
	case SYSTEM_S4_STATE: /* S4 -> S5 */
		/* valid transition with no action */
		valid_transition = true;
		break;
	case SYSTEM_S5_STATE: /* S5 -> S5 */
	default:
		/* No action */
		break;
	}
	return valid_transition;
}

static void pwrseq_update(void)
{
	bool valid_sx_transition = false;

	/* Stop host-dependent devices before the host rails drop */
	if ((current_state == SYSTEM_S0_STATE) && (next_state != SYSTEM_S0_STATE)) {
		host_pd_set(false);
	}

	switch (next_state) {
	case SYSTEM_S0_STATE:
		valid_sx_transition = pwrseq_handle_transition_to_s0();
		break;
	case SYSTEM_S3_STATE:
		valid_sx_transition = pwrseq_handle_transition_to_s3();
		break;
	case SYSTEM_S4_STATE:
		valid_sx_transition = pwrseq_handle_transition_to_s4();
		break;
	case SYSTEM_S5_STATE:
		valid_sx_transition = pwrseq_handle_transition_to_s5();
		break;
	default:
		break;
	}

	if (valid_sx_transition) {
		LOG_WRN("System transition %d->%d", current_state, next_state);
		current_state = next_state;
#ifdef CONFIG_TRACK_ALL_ACPI_SLEEP_SIGNALS
		asserted_slp_sigs = 0;
#endif
	} else {
		LOG_ERR("Unsupported next state: %d", next_state);
		/* Do not transition to invalid state,
		 * stay in current valid role.
		 */
		next_state = current_state;
	}

	/* Also restores S0 if a transition out of it failed */
	host_pd_set(current_state == SYSTEM_S0_STATE);
}

bool atx_detect(void)
{
#ifdef CONFIG_ATX_SUPPORT
	/* If ATX present, the ATX_DETECT gpio will be pulled low */
	return !gpio_read_pin(ATX_DETECT);
#endif
	/* Return by default as ATX not present */
	return false;
}

static bool pwrpln_check_power_adapter_levels(void)
{
	if (atx_detect() == true) {
		return true;
	}

	if (gpio_read_pin(BC_ACOK)) {
		return true;
	}

	return false;
}

static void pwrpln_check_power_critical_levels(void)
{
	bool power_good = false;

	/* Assert SOC bat low either for power adapter below the
	 * threshold power limit or low battery condition
	 */
	power_good = pwrpln_check_power_adapter_levels();

	gpio_write_pin(PM_BATLOW, (power_good) ? 1 : 0);
}

void set_next_state_to_S5(void)
{
	next_state = SYSTEM_S5_STATE;
}

void pwrseq_thread(void *p1, void *p2, void *p3)
{
	int level;
	uint32_t period = *(uint32_t *)p1;

	pwrseq_task_init();
	dsw_read_mode();

	while (true) {
		k_msleep(period);

		level = gpio_read_pin(RSMRST_PWRGD);

		if (level < 0) {
			LOG_ERR("Failed to read RSMRST_PWRGD %d", level);
			continue;
		} else if (level != g_pwrflags.pm_rsmrst) {
			LOG_DBG("RSMRST_PWRGD=%d", level);
			if (level) {
				/* PM_RSMRST_ should be delayed to allow
				 * enough time for poewr rail rampup.
				 */
				k_msleep(PM_RSMRST_DELAY);
				LOG_DBG("Delayed PM_RSMRST_ HIGH");
			} else {
				/* Debug indication to check if this toggles
				 * when power is cut-off in G3 cycling
				 */
				LOG_DBG("Immediate PM_RSMRST LOW");
			}
		}
		g_pwrflags.pm_rsmrst = level;

		gpio_write_pin(PM_RSMRST, level);

		/* Update AC present ACPI flag */
		g_acpi_tbl.acpi_flags.ac_prsnt = gpio_read_pin(BC_ACOK);

		/* Check if power button was pressed */
		if (g_pwrflags.turn_pwr_on) {
			next_state = SYSTEM_S0_STATE;
			/* Indicate power button request has been processed */
			g_pwrflags.turn_pwr_on = 0;
		}

		if (g_pwrflags.turn_pwr_off) {
			LOG_DBG("turn_pwr_off true");
			next_state = SYSTEM_S5_STATE;
			/* Indicate power button request has been processed */
			g_pwrflags.turn_pwr_off = 0;
		}

		if (current_state == SYSTEM_G3_STATE &&
		    	next_state == SYSTEM_G3_STATE &&
			level)
			next_state = SYSTEM_S5_STATE;

		/* DeepSx is sub-state for S4/S5 */
		if (dsw_enabled() &&
		   ((pwrseq_system_state() == SYSTEM_S4_STATE) ||
		   (pwrseq_system_state() == SYSTEM_S5_STATE))) {
			manage_deep_s4s5();
		}

		/* Allow system to resume/boot after previous failure S4/S5
		 * during power sequencing
		 */
#if 0
		if ((next_state != current_state) &&
		    ((current_state == SYSTEM_S4_STATE) ||
		     (current_state == SYSTEM_S5_STATE) || (!pwrseq_failure))) {
			pwrseq_update();
		}
#else
		if ((next_state != current_state) && (!pwrseq_failure))
			pwrseq_update();
#endif

		/* Update EEPROM if required */
		dsw_save_mode();

		pwrpln_check_power_critical_levels();

#ifndef CONFIG_ESPI_OOB_CHANNEL_RX_ASYNC
		/*
		 * When eSPI OOB RX callback is not enabled, downstream OOBs
		 * need to be polled within the thread. This is blocking call.
		 */
		oob_rx_cb_handler();
#endif
#ifdef CONFIG_PWRMGMT_PG3_EXIT_WAKE_FROM_SX
		manage_pseudog3();
#endif
	}
}

void therm_shutdown(void)
{
	suspend_all_tasks();

	/* Turn off power */
	power_off();

	/* Assert RSMRST */
	gpio_write_pin(PM_RSMRST, LOW);

	while (true) {
		if (gpio_read_pin(PWRBTN_EC_IN_N) == LOW) {
			/* Rotate fan and toggle leds until pwr btn pressed */
			break;
		}
#if 0
		fan_set_duty_cycle(FAN_LEFT, 50);
		fan_set_duty_cycle(FAN_RIGHT, 50);
#endif

		/* EC initiated shutdown is indicated by flashing of NUM and
		 * CAPS lock LEDs alternatively.
		 */
#ifdef CONFIG_ESPI_PERIPHERAL_8042_KBC
		kbc_set_leds(BIT(NUM_LOCK_POS));
#endif
		k_msleep(KBC_LED_FLASH_DELAY_MS);
#ifdef CONFIG_ESPI_PERIPHERAL_8042_KBC
		kbc_set_leds(BIT(CAPS_LOCK_POS));
#endif
		k_msleep(KBC_LED_FLASH_DELAY_MS);
	}

	/* Pwr btn pressed. Resume suspended tasks to allow boot */
	resume_all_tasks();
}

static void power_off(void)
{
	int level;

	/* Also reached directly from therm_shutdown() */
	host_pd_set(false);

#ifdef VCCST_PWRGD
	gpio_write_pin(VCCST_PWRGD, 0);
#endif
	gpio_write_pin(SYS_PWROK, 0);
	gpio_write_pin(PCH_PWROK, 0);

	k_busy_wait(PM_PWROFF_DELAY_US);

	g_pwrflags.pwr_sw_enabled = 1;

	level = gpio_read_pin(PWRBTN_EC_IN_N);
	if (level < 0) {
		LOG_ERR("Fail to read pwr_btn %d", level);
	}

#ifdef CONFIG_ESPI_PERIPHERAL_8042_KBC
	kbc_disable_interface();
#endif
	board_suspend();

	LOG_DBG("Shutting down %d", level);
#if defined(CONFIG_BOARD_MEC172X_AZBEACH) || defined(CONFIG_BOARD_MEC172X_ADL_N)
//	gpio_write_pin(EC_PWRBTN_LED, HIGH);
//	fan_set_duty_cycle(FAN_LEFT, 0);
//	fan_set_duty_cycle(FAN_RIGHT, 0);
#else
	gpio_write_pin(EC_PWRBTN_LED, LOW);
#endif
	do {
		level = gpio_read_pin(PWRBTN_EC_IN_N);
	} while (!level);
#ifdef CONFIG_POSTCODE_MANAGEMENT
	port80_display_off();
#endif

	LOG_DBG("Power off complete");
}


static int power_on(void)
{
	int ret;

	LOG_INF("%s", __func__);

	pwrseq_reset();

#ifdef CONFIG_SOC_DEBUG_AWARENESS
	soc_debug_consent_kbs();
#endif
#ifdef CONFIG_DNX_EC_ASSISTED_TRIGGER
	dnx_ec_assisted_manage();
#endif
	ret = wait_for_pin(RSMRST_PWRGD,
			   RSMRST_PWRDG_TIMEOUT, 1);
	if (ret) {
		LOG_ERR("RSMRST_PWRGD timeout");
		pwrseq_error(ERR_RSMRST_PWRGD);
		return ret;
	}

	ret = gpio_write_pin(PM_RSMRST, 1);
	if (ret) {
		LOG_ERR("Unable to initialize %d ", gpio_get_pin(PM_RSMRST));
		return ret;
	}
#ifdef CONFIG_POSTCODE_MANAGEMENT
	port80_display_on();
#endif

	/* Check for SLPS5#, SLPS4#, SLPS3# signals */
	ret = check_slp_signals();
	if (ret) {
		return ret;
	}

	ret = wait_for_vwire(ESPI_VWIRE_SIGNAL_SLP_A,
			     TIMEOUT_TO_US(sw_strps()->timeouts.slp_m),
			     ESPIHUB_VW_HIGH, false);
	if (ret) {
		pwrseq_error(ERR_PM_SLP_M);
		return ret;
	}


	LOG_DBG("Waiting for ALL_SYS_PWRGD to go HIGH");
	ret = wait_for_pin(ALL_SYS_PWRGD,
			   TIMEOUT_TO_US(sw_strps()->timeouts.all_sys_pwrg),
			   1);
	if (ret) {
		pwrseq_error(ERR_ALL_SYS_PWRGD);
		LOG_ERR("ALL_SYS_PWRGD timed out\n");
		return ret;
	}

	LOG_DBG("ALL_SYS_PWRGD is HIGH");
	k_busy_wait(VR_ON_RAMP_DELAY_US);

#ifdef CONFIG_BOARD_MEC172X_ADL_N_CADIZ
	/* Expansion slot power before PCH_PWROK (as on Maestro), leaving
	 * the >= 100 ms PCIe power-valid time before PLTRST deasserts.
	 */
	board_exp_slot_power_on();
#endif

#if defined(CONFIG_BOARD_MEC172X_AZBEACH) || defined(CONFIG_BOARD_MEC172X_ADL_N) || \
	defined(CONFIG_BOARD_MEC172X_ADL_N_CADIZ)
	LOG_DBG("Set PS_ON_UC");
	ret = gpio_write_pin(PS_ON_OUT, 1);
	if (ret) {
		LOG_ERR("Failed to driver PS_ON_OUT");
	}
#endif

#ifdef VCCST_PWRGD
	ret = gpio_write_pin(VCCST_PWRGD, 1);
	if (ret) {
		LOG_ERR("Failed to drive VCCST_PWRGD");
		return ret;
	}
#endif
	ret = gpio_write_pin(PCH_PWROK, 1);
	if (ret) {
		LOG_ERR("Failed to indicate eSPI master to run");
		return ret;
	}

	k_msleep(SYS_PWR_OK_DELAY);

	ret = gpio_write_pin(SYS_PWROK, 1);
	if (ret) {
		LOG_ERR("Failed to indicate system power is ok");
		return ret;
	}

	ret = gpio_write_pin(WAKE_SCI, 1);
	if (ret) {
		LOG_ERR("Failed to indicate eSPI master to wake");
		return ret;
	}

	ret = wait_for_vwire(ESPI_VWIRE_SIGNAL_PLTRST,
			     TIMEOUT_TO_US(sw_strps()->timeouts.plt_rst),
			     ESPIHUB_VW_HIGH, false);
	if (ret) {
		pwrseq_error(ERR_PLT_RST);
		return ret;
	}
#if defined(CONFIG_BOARD_MEC172X_AZBEACH) || defined(CONFIG_BOARD_MEC172X_ADL_N)
	gpio_write_pin(EC_PWRBTN_LED, LOW);
#else
	gpio_write_pin(EC_PWRBTN_LED, HIGH);
#endif

#ifdef CONFIG_ESPI_PERIPHERAL_8042_KBC
	kbc_enable_interface();
#endif
	LOG_INF("%s new state %d", __func__, current_state);

	return 0;
}

static void suspend(void)
{
	LOG_DBG("%s", __func__);

	gpio_write_pin(PCH_PWROK, 0);
	gpio_write_pin(SYS_PWROK, 0);
	board_suspend();
#ifdef CONFIG_POSTCODE_MANAGEMENT
	port80_display_off();
#endif
}

static int resume(void)
{
	int ret;

	LOG_DBG("%s", __func__);

	/* Perform power on sequence. If no errors, notify BIOS */
	ret = power_on();
	if (!ret) {
		enqueue_sci(SCI_RESUME);
	}

	board_resume();
	return ret;
}
