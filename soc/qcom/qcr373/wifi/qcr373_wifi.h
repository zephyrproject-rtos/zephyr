/* SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors */
/* SPDX-License-Identifier: Apache-2.0 */

#ifndef ZEPHYR_SOC_QCOM_QCR373_WIFI_H_
#define ZEPHYR_SOC_QCOM_QCR373_WIFI_H_

#include <stdint.h>

int qcr373_rf_init(void);
int qcr373_wifi_get_mac(uint8_t mac[6]);
void qcr373_wifi_startup_event(int code);

#endif /* ZEPHYR_SOC_QCOM_QCR373_WIFI_H_ */
