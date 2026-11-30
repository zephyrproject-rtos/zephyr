/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/devicetree/sram.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/hwinfo.h>
#include <zephyr/drivers/reset.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/dt-bindings/clock/qcr373-clock.h>
#include <zephyr/dt-bindings/reset/qcr373-reset.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/reboot.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#include <qualcomm/qcr373/bflb_soc.h>
#include <qualcomm/qcr373/glb_reg.h>
#include <bouffalolab/common/uart_reg.h>

/* The AP writes through the uncached SRAM alias and starts the NP at the cached alias. */
#define NP_SRAM_BASE     0x21050000U
#define NP_ENTRY         0xa1050000U
#define NP_MAILBOX       0x2106ff00U
#define NP_BOOT_MAGIC    0x52534e50U
#define NP_RESET_VECTOR  0x24001144U
#define NP_MASTER_GROUP  0x20006100U
#define NP_CLK_CTRL      (GLB_WL_BASE + GLB_WL_CLK_CTRL_CPU_OFFSET)
#define NP_CLK_DIV       (GLB_WL_BASE + GLB_WL_CLK_CPU_OFFSET)

BUILD_ASSERT(DT_CHOSEN_SRAM_ADDR + DT_CHOSEN_SRAM_SIZE <= NP_ENTRY,
	     "Build the reset test for qcr373_evk/qcr373/ap to reserve NP SRAM");

static const struct device *const console = DEVICE_DT_GET(DT_CHOSEN(zephyr_console));
static const struct device *const reset_controller = DEVICE_DT_GET(DT_NODELABEL(qcr373_reset));
static const struct device *const clocks = DEVICE_DT_GET(DT_NODELABEL(qcr373_clocks));

extern const uint8_t np_image_start[], np_image_end[];

static int read_cause(uint32_t *mapped)
{
	uint32_t supported = 0U;
	uint32_t raw = sys_read32(GLB_BASE + GLB_RESET_STS0_OFFSET);
	int ret = hwinfo_get_reset_cause(mapped);
	int support_ret = hwinfo_get_supported_reset_cause(&supported);

	printk("RESET CAUSE raw=%08x mapped=%08x supported=%08x ret=%d support_ret=%d\n",
	       raw, *mapped, supported, ret, support_ret);
	if (ret != 0 || support_ret != 0 || (*mapped & ~supported) != 0U) {
		return -EIO;
	}
	return 0;
}

static int clear_cause(void)
{
	uint32_t cause = 0U;
	int ret = hwinfo_clear_reset_cause();

	if (ret != 0) {
		return ret;
	}
	ret = read_cause(&cause);
	if (ret != 0) {
		return ret;
	}
	return cause == 0U &&
		(sys_read32(GLB_BASE + GLB_RESET_STS0_OFFSET) & GLB_TOP_RESET_RECORDER_MSK) == 0U
		? 0 : -EIO;
}

static bool line_state(uint32_t id, uint8_t expected)
{
	uint8_t state = 0xffU;
	int ret = reset_status(reset_controller, id, &state);

	if (ret != 0 || state != expected) {
		printk("RESET LINE id=%u expected=%u actual=%u ret=%d\n",
		       id, expected, state, ret);
		return false;
	}
	return true;
}

static int test_uart(void)
{
	const uint32_t id = QCR373_RESET_UART1;
	const uintptr_t bit_prd = DT_REG_ADDR(DT_NODELABEL(uart1)) + UART_BIT_PRD_OFFSET;
	const clock_control_subsys_t gate = (clock_control_subsys_t)QCR373_CLK_UART1;
	const uint32_t pattern = 0x01230234U;
	uint32_t defaults, after_assert, after_release, after_toggle;
	int ret = clock_control_on(clocks, gate);

	if (ret != 0 || reset_line_toggle(reset_controller, id) != 0 || !line_state(id, 0U)) {
		return -EIO;
	}
	defaults = sys_read32(bit_prd);
	if (defaults == pattern) {
		return -EIO;
	}
	sys_write32(pattern, bit_prd);
	if (sys_read32(bit_prd) != pattern) {
		return -EIO;
	}
	ret = reset_line_assert(reset_controller, id);
	if (ret != 0 || !line_state(id, 1U)) {
		(void)reset_line_deassert(reset_controller, id);
		return -EIO;
	}
	after_assert = sys_read32(bit_prd);
	ret = reset_line_deassert(reset_controller, id);
	if (ret != 0 || !line_state(id, 0U)) {
		return -EIO;
	}
	after_release = sys_read32(bit_prd);
	sys_write32(pattern, bit_prd);
	if (sys_read32(bit_prd) != pattern || reset_line_toggle(reset_controller, id) != 0 ||
	    !line_state(id, 0U)) {
		return -EIO;
	}
	after_toggle = sys_read32(bit_prd);
	printk("RESET UART1 defaults=%08x assert=%08x release=%08x toggle=%08x\n",
	       defaults, after_assert, after_release, after_toggle);
	return after_release == defaults && after_toggle == defaults ? 0 : -EIO;
}

static int test_radio(void)
{
	const uint32_t id = QCR373_RESET_WIFI;
	const uintptr_t gate = GLB_BASE + GLB_CGEN_CFG2_OFFSET;
	uint32_t old = sys_read32(gate);
	bool passed;

	sys_set_bits(gate, GLB_CGEN_S2_WIFI_MSK);
	passed = reset_line_assert(reset_controller, id) == 0 && line_state(id, 1U);
	k_busy_wait(5U);
	passed = (reset_line_deassert(reset_controller, id) == 0 && line_state(id, 0U)) && passed;
	passed = (reset_line_toggle(reset_controller, id) == 0 && line_state(id, 0U)) && passed;
	sys_write32(old, gate);
	return passed ? 0 : -EIO;
}

static bool wait_np(void)
{
	for (int i = 0; i < 100; i++) {
		if (sys_read32(NP_MAILBOX) == NP_BOOT_MAGIC) {
			return true;
		}
		k_msleep(1);
	}
	return false;
}

static int test_np(void)
{
	const uint32_t id = QCR373_RESET_NP;
	const uint32_t control_bits = GLB_WL_REG_CPU_CLK_EN_MSK | GLB_WL_REG_BCLK_EN_MSK |
				      GLB_WL_REG_PLL_EN_MSK;
	const uintptr_t bmx = GLB_BASE + GLB_BMX_CFG7_OFFSET;
	uint32_t old_group, old_bmx, old_vector, old_clk, prior_word, saved_words[16];
	const size_t word_count = ((uintptr_t)np_image_end - (uintptr_t)np_image_start) / 4;
	int ret = -EIO;

	if (word_count == 0U || word_count > ARRAY_SIZE(saved_words) || !line_state(id, 1U) ||
	    reset_line_assert(reset_controller, id) != 0 ||
	    reset_line_toggle(reset_controller, id) != -EBUSY || !line_state(id, 1U)) {
		return -EIO;
	}

	old_group = sys_read32(NP_MASTER_GROUP);
	old_bmx = sys_read32(bmx);
	old_vector = sys_read32(NP_RESET_VECTOR);
	old_clk = sys_read32(NP_CLK_CTRL);
	sys_write32(0U, bmx);
	sys_set_bits(NP_MASTER_GROUP, BIT(1) | BIT(17));
	prior_word = sys_read32(NP_MAILBOX);
	sys_write32(0U, NP_MAILBOX);
	for (size_t i = 0; i < word_count; i++) {
		const uintptr_t at = NP_SRAM_BASE + i * 4U;

		saved_words[i] = sys_read32(at);
		sys_write32(sys_get_le32(np_image_start + i * 4U), at);
	}
	sys_set_bits(NP_CLK_CTRL, control_bits);
	sys_write32(NP_ENTRY, NP_RESET_VECTOR);
	__asm__ volatile("fence iorw, iorw" ::: "memory");

	if (reset_line_deassert(reset_controller, id) != 0 || !line_state(id, 0U) || !wait_np()) {
		printk("RESET NP first boot mailbox=%08x clk=%08x div=%08x\n",
		       sys_read32(NP_MAILBOX), sys_read32(NP_CLK_CTRL), sys_read32(NP_CLK_DIV));
		goto restore;
	}
	sys_write32(0U, NP_MAILBOX);
	if (reset_line_toggle(reset_controller, id) != 0 || !line_state(id, 0U) || !wait_np()) {
		printk("RESET NP second boot mailbox=%08x\n", sys_read32(NP_MAILBOX));
		goto restore;
	}
	ret = 0;
restore:
	if (reset_line_assert(reset_controller, id) != 0 || !line_state(id, 1U)) {
		return -EIO;
	}
	sys_write32(old_clk, NP_CLK_CTRL);
	sys_write32(old_vector, NP_RESET_VECTOR);
	for (size_t i = 0; i < word_count; i++) {
		sys_write32(saved_words[i], NP_SRAM_BASE + i * 4U);
	}
	sys_write32(prior_word, NP_MAILBOX);
	sys_write32(old_group, NP_MASTER_GROUP);
	sys_write32(old_bmx, bmx);
	return ret;
}

static void handle_reset(unsigned char command)
{
	uint32_t id;
	int ret = clear_cause();

	if (ret != 0) {
		printk("RESET CASE %c FAIL clear=%d\n", command, ret);
		return;
	}
	printk("RESET REQUEST %c\n", command);
	k_msleep(30);
	switch (command) {
	case 'w':
		sys_reboot(SYS_REBOOT_WARM);
		break;
	case 'd':
		sys_reboot(SYS_REBOOT_COLD);
		break;
	case 'a':
		id = QCR373_RESET_AP;
		break;
	case 's':
		id = QCR373_RESET_SYSTEM;
		break;
	default:
		id = QCR373_RESET_CHIP;
		break;
	}
	ret = reset_line_toggle(reset_controller, id);
	printk("RESET CASE %c FAIL returned=%d\n", command, ret);
}

int main(void)
{
	uint32_t cause = 0U;
	unsigned char command;
	int ret;

	if (!device_is_ready(console) || !device_is_ready(reset_controller) ||
	    !device_is_ready(clocks)) {
		return -ENODEV;
	}

	ret = read_cause(&cause);
	if (ret != 0) {
		return ret;
	}
	printk("RESET PROBE READY\n");
	for (;;) {
		if (uart_poll_in(console, &command) != 0) {
			k_msleep(10);
			continue;
		}

		switch (command) {
		case 'c':
			ret = read_cause(&cause);
			break;
		case 'x':
			ret = clear_cause();
			break;
		case 'p':
			ret = test_uart();
			break;
		case 'r':
			ret = test_radio();
			break;
		case 'n':
			ret = test_np();
			break;
		case 'a':
		case 's':
		case 'h':
		case 'w':
		case 'd':
			handle_reset(command);
			continue;
		default:
			continue;
		}
		printk("RESET CASE %c %s ret=%d\n", command, ret == 0 ? "PASS" : "FAIL", ret);
	}
}
