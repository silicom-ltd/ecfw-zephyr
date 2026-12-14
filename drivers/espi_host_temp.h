/*
 * Copyright (c) 2026 Silicom Connectivity Solutions, Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef __ESPI_HOST_TEMP_H__
#define __ESPI_HOST_TEMP_H__

#include <zephyr/device.h>

/*
 * "silicom,espi-host-temp" parent: arbitrates the eSPI OOB channel for its
 * child sensors ("silicom,espi-host-temp-cpu", "silicom,espi-host-temp-pch").
 * Children hold the lock across each OOB temperature transaction and while
 * reading back their cached value, so only one request is outstanding at a
 * time and a reader never sees a half-updated value.
 */
void espi_host_temp_lock(const struct device *parent);
void espi_host_temp_unlock(const struct device *parent);

#endif /* __ESPI_HOST_TEMP_H__ */
