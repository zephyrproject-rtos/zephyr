/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <inttypes.h>

#include <zephyr/device.h>
#include <zephyr/drivers/input/qcr373_ir.h>
#include <zephyr/input/input.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>

#define IR_DEVICE DEVICE_DT_GET(DT_NODELABEL(ir0))
#define NEC_FRAME 0xe916ff00U
#define NEC_PERIOD K_SECONDS(1)
#define NEC_RX_TIMEOUT K_MSEC(150)

static K_TIMER_DEFINE(tx_timer, NULL, NULL);
static K_SEM_DEFINE(rx_match, 0, 1);

static void report_frame(struct input_event *event, void *user_data)
{
	ARG_UNUSED(user_data);

	if (event->type == INPUT_EV_MSC && event->code == INPUT_MSC_SCAN) {
		uint32_t frame = (uint32_t)event->value;

		printk("NEC RX: 0x%08" PRIx32 "\n", frame);
		if (frame == NEC_FRAME) {
			k_sem_give(&rx_match);
		}
	}
}

INPUT_CALLBACK_DEFINE(IR_DEVICE, report_frame, NULL);

int main(void)
{
	const struct device *ir = IR_DEVICE;

	if (!device_is_ready(ir)) {
		printk("IR device initialization failed\n");
		return 0;
	}

	printk("NEC receiver ready\n");

	if (DT_PROP(DT_NODELABEL(ir0), tx_enabled)) {
		k_timer_start(&tx_timer, NEC_PERIOD, NEC_PERIOD);

		for (;;) {
			int ret;

			(void)k_timer_status_sync(&tx_timer);
			k_sem_reset(&rx_match);
			ret = qcr373_ir_send_nec(ir, NEC_FRAME);

			if (ret == 0) {
				printk("NEC TX: 0x%08" PRIx32 "\n", (uint32_t)NEC_FRAME);
				if (k_sem_take(&rx_match, NEC_RX_TIMEOUT) == 0) {
					printk("NEC loopback OK\n");
				} else {
					printk("NEC loopback: no matching frame\n");
				}
			} else {
				printk("NEC TX failed: %d\n", ret);
			}
		}
	}

	return 0;
}
