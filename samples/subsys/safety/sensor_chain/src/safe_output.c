/*
 * Copyright (c) 2026 Aerlync Labs Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The safe output: one pin, driven through its registers. The red LED stands in for it, and
 * LED on is the safe level. No other code in this image may touch this pin.
 */

#include <stdbool.h>

#include <zephyr/init.h>
#include <zephyr/irq.h>
#include <zephyr/sys/util.h>

#include <fsl_clock.h>
#include <fsl_reset.h>
#include <soc.h>

#include "sample_common.h"

/* P3_12, active low. boards/frdm_mcxa156.overlay takes it out of devicetree. */
#define SAFE_PIN 12U

static void drive(bool safe)
{
	unsigned int key = k_irq_lock();

	/* The board code does this too, but only after the EARLY level. */
	RESET_ReleasePeripheralReset(kPORT3_RST_SHIFT_RSTn);
	RESET_ReleasePeripheralReset(kGPIO3_RST_SHIFT_RSTn);
	CLOCK_EnableClock(kCLOCK_GatePORT3);
	CLOCK_EnableClock(kCLOCK_GateGPIO3);

	/* Level first, so the pin never drives the wrong one. */
	if (safe) {
		GPIO3->PCOR = BIT(SAFE_PIN);
	} else {
		GPIO3->PSOR = BIT(SAFE_PIN);
	}

	/* GPIO function, locked until the next reset. */
	PORT3->PCR[SAFE_PIN] = PORT_PCR_MUX(0U) | PORT_PCR_LK_MASK;
	GPIO3->PDDR |= BIT(SAFE_PIN);

	k_irq_unlock(key);
}

void sample_safe_output_set(void)
{
	drive(true);
}

void sample_safe_output_release(void)
{
	drive(false);
}

/*
 * Start at the safe level. If a fault survives a reset, releasing the output here would switch
 * it on again at every boot, before the test that finds the fault.
 *
 * Claim the pin before any driver runs. The GPIO driver reads PDDR and writes it back to
 * configure the other LEDs, so a direction bit set in between would be lost.
 */
static int safe_output_init(void)
{
	drive(true);

	return 0;
}

SYS_INIT(safe_output_init, EARLY, 0);
