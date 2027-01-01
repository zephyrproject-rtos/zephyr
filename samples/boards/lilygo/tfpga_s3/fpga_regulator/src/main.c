/*
 * Copyright (c) 2026 Sahaj Sarup
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/regulator.h>

#define DCDC4_NODE DT_CHILD(DT_CHILD(DT_NODELABEL(axp2101), regulators), dcdc4)
#define ALDO1_NODE DT_CHILD(DT_CHILD(DT_NODELABEL(axp2101), regulators), aldo1)
#define ALDO2_NODE DT_CHILD(DT_CHILD(DT_NODELABEL(axp2101), regulators), aldo2)
#define ALDO3_NODE DT_CHILD(DT_CHILD(DT_NODELABEL(axp2101), regulators), aldo3)
#define ALDO4_NODE DT_CHILD(DT_CHILD(DT_NODELABEL(axp2101), regulators), aldo4)

static const struct device *const fpga_vcore = DEVICE_DT_GET(DCDC4_NODE);
static const struct device *const jtag_io = DEVICE_DT_GET(ALDO1_NODE);
static const struct device *const esp32_fpga_io = DEVICE_DT_GET(ALDO2_NODE);
/* UART: IOR17A and IOR17B */
static const struct device *const fpga_uart = DEVICE_DT_GET(ALDO3_NODE);
static const struct device *const fpga_hyperram = DEVICE_DT_GET(ALDO4_NODE);

int main(void)
{
	int ret;

	if (!device_is_ready(fpga_vcore)) {
		printk("Regulator DCDC4 device not ready\n");
		return -ENODEV;
	}

	/* Set voltage to 1v2 */
	ret = regulator_set_voltage(fpga_vcore, 1200000, 1200000);
	if (ret < 0) {
		printk("Failed to set 1v2 on DCDC4: %d\n", ret);
		return ret;
	}

	if (!device_is_ready(jtag_io)) {
		printk("Regulator ALDO1 device not ready\n");
		return -ENODEV;
	}

	/* Set voltage to 3v3 */
	ret = regulator_set_voltage(jtag_io, 3300000, 3300000);
	if (ret < 0) {
		printk("Failed to set 3v3 on ALDO1: %d\n", ret);
		return ret;
	}

	if (!device_is_ready(esp32_fpga_io)) {
		printk("Regulator ALDO2 device not ready\n");
		return -ENODEV;
	}

	/* Set voltage to 3v3 */
	ret = regulator_set_voltage(esp32_fpga_io, 3300000, 3300000);
	if (ret < 0) {
		printk("Failed to set 3v3 on ALDO2: %d\n", ret);
		return ret;
	}

	if (!device_is_ready(fpga_uart)) {
		printk("Regulator ALDO3 device not ready\n");
		return -ENODEV;
	}

	/* Set voltage to 3v3 */
	ret = regulator_set_voltage(fpga_uart, 3300000, 3300000);
	if (ret < 0) {
		printk("Failed to set 3v3 on ALDO3: %d\n", ret);
		return ret;
	}

	if (!device_is_ready(fpga_hyperram)) {
		printk("Regulator ALDO4 device not ready\n");
		return -ENODEV;
	}

	/* Set voltage to 1v8 */
	ret = regulator_set_voltage(fpga_hyperram, 1800000, 1800000);
	if (ret < 0) {
		printk("Failed to set 1v8 on ALDO4: %d\n", ret);
		return ret;
	}

	/* Turn on the regulators */
	ret = regulator_enable(fpga_vcore);
	if (ret < 0) {
		printk("Failed to enable regulator DCDC4: %d\n", ret);
		return ret;
	}

	ret = regulator_enable(jtag_io);
	if (ret < 0) {
		printk("Failed to enable regulator ALDO1: %d\n", ret);
		return ret;
	}

	ret = regulator_enable(esp32_fpga_io);
	if (ret < 0) {
		printk("Failed to enable regulator ALDO2: %d\n", ret);
		return ret;
	}

	ret = regulator_enable(fpga_uart);
	if (ret < 0) {
		printk("Failed to enable regulator ALDO3: %d\n", ret);
		return ret;
	}

	ret = regulator_enable(fpga_hyperram);
	if (ret < 0) {
		printk("Failed to enable regulator ALDO4: %d\n", ret);
		return ret;
	}

	return 0;
}
