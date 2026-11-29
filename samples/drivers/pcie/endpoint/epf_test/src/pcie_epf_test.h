/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SAMPLES_DRIVERS_PCIE_ENDPOINT_EPF_TEST_H_
#define ZEPHYR_SAMPLES_DRIVERS_PCIE_ENDPOINT_EPF_TEST_H_

struct device;

int pcie_epf_test_add(const struct device *epc);
void pcie_epf_test_remove(const struct device *epc);

#endif /* ZEPHYR_SAMPLES_DRIVERS_PCIE_ENDPOINT_EPF_TEST_H_ */
