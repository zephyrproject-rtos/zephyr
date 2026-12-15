/*
 * Copyright (c) 2025 Silicon Laboratories Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Radio initialization for Silicon Labs Series 2 products
 */

#include <zephyr/kernel.h>
#include <sl_rail.h>
#include <sl_rail_util_rf_path_switch.h>

#include <soc_radio.h>

#define RADIO_IRQN(name)     DT_IRQ_BY_NAME(DT_NODELABEL(radio), name, irq)
#define RADIO_IRQ_PRIO(name) DT_IRQ_BY_NAME(DT_NODELABEL(radio), name, priority)

/* RAIL has the Channel Sounding PHYs of the EFR32xG24 only for a 40 MHz HFXO crystal */
BUILD_ASSERT(!IS_ENABLED(CONFIG_SOC_FAMILY_SILABS_S2_XG24) ||
		     !DT_PROP(DT_NODELABEL(radio), ble_cs_supported) ||
		     DT_PROP(DT_NODELABEL(hfxo), clock_frequency) == MHZ(40),
	     "ble-cs-supported on the radio node requires a 40 MHz HFXO crystal");

void rail_isr_installer(void)
{
	IRQ_CONNECT(RADIO_IRQN(agc), RADIO_IRQ_PRIO(agc), AGC_IRQHandler, NULL, 0);
	IRQ_CONNECT(RADIO_IRQN(bufc), RADIO_IRQ_PRIO(bufc), BUFC_IRQHandler, NULL, 0);
	IRQ_CONNECT(RADIO_IRQN(frc_pri), RADIO_IRQ_PRIO(frc_pri), FRC_PRI_IRQHandler, NULL, 0);
	IRQ_CONNECT(RADIO_IRQN(frc), RADIO_IRQ_PRIO(frc), FRC_IRQHandler, NULL, 0);
	IRQ_CONNECT(RADIO_IRQN(modem), RADIO_IRQ_PRIO(modem), MODEM_IRQHandler, NULL, 0);
	IRQ_CONNECT(RADIO_IRQN(protimer), RADIO_IRQ_PRIO(protimer), PROTIMER_IRQHandler, NULL, 0);
	IRQ_CONNECT(RADIO_IRQN(rac_rsm), RADIO_IRQ_PRIO(rac_rsm), RAC_RSM_IRQHandler, NULL, 0);
	IRQ_CONNECT(RADIO_IRQN(rac_seq), RADIO_IRQ_PRIO(rac_seq), RAC_SEQ_IRQHandler, NULL, 0);
	IRQ_CONNECT(RADIO_IRQN(synth), RADIO_IRQ_PRIO(synth), SYNTH_IRQHandler, NULL, 0);

	/* Depending on the chip family, either HOSTMAILBOX, RDMAILBOX or neither is present */
	IF_ENABLED(DT_IRQ_HAS_NAME(DT_NODELABEL(radio), hostmailbox), ({
		IRQ_CONNECT(RADIO_IRQN(hostmailbox),
			    RADIO_IRQ_PRIO(hostmailbox),
			    HOSTMAILBOX_IRQHandler,
			    NULL, 0);
	}));
	IF_ENABLED(DT_IRQ_HAS_NAME(DT_NODELABEL(radio), rdmailbox), ({
		IRQ_CONNECT(RADIO_IRQN(rdmailbox),
			    RADIO_IRQ_PRIO(rdmailbox),
			    RDMAILBOX_IRQHandler,
			    NULL, 0);
	}));

	/* RFECA is present on some chip families only */
	IF_ENABLED(DT_IRQ_HAS_NAME(DT_NODELABEL(radio), rfeca0), ({
		IRQ_CONNECT(RADIO_IRQN(rfeca0),
			    RADIO_IRQ_PRIO(rfeca0),
			    RFECA0_IRQHandler,
			    NULL, 0);
	}));
	IF_ENABLED(DT_IRQ_HAS_NAME(DT_NODELABEL(radio), rfeca1), ({
		IRQ_CONNECT(RADIO_IRQN(rfeca1),
			    RADIO_IRQ_PRIO(rfeca1),
			    RFECA1_IRQHandler,
			    NULL, 0);
	}));
}

void soc_radio_init(void)
{
	rail_isr_installer();
	sl_rail_util_rf_path_switch_init();
}
