/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/printk.h>

/*
 * Count the seconds in the memory shared with the host, and increment a
 * counter in the memory shared between the guests. Print to the console when
 * the host assigns a UART to this virtual machine.
 */
int main(void)
{
	mm_reg_t host_shm;
	mm_reg_t vm_shm;

	device_map(&host_shm, DT_REG_ADDR(DT_ALIAS(host_shm)), KB(4), K_MEM_CACHE_WB);
	device_map(&vm_shm, DT_REG_ADDR(DT_CHOSEN(zephyr_ipc_shm)), KB(4), K_MEM_CACHE_WB);

	for (uint32_t seconds = 0;; seconds++) {
		sys_write32(seconds, host_shm);
		(void)atomic_inc((atomic_t *)vm_shm);
		if (IS_ENABLED(CONFIG_CONSOLE)) {
			printk("guest: up %u s\n", seconds);
		}
		k_sleep(K_SECONDS(1));
	}
}
