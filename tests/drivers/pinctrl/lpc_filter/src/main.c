/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/drivers/pinctrl.h>
#include <zephyr/sys/util.h>
#include <soc.h>

#define FILTER_OFF(group)								\
	(Z_PINCTRL_IOCON_PINCFG(DT_NODELABEL(group)) & Z_PINCTRL_IOCON_D_PIN_MASK &	\
	 IOCON_PIO_FILTEROFF_MASK)

BUILD_ASSERT(FILTER_OFF(unfiltered) == IOCON_PIO_FILTEROFF_MASK,
	     "Without nxp,digital-filter the input filter must be off");
BUILD_ASSERT(FILTER_OFF(filtered) == 0U,
	     "With nxp,digital-filter the input filter must be on");

int main(void)
{
	return 0;
}
