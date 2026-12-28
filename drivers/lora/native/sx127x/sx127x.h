/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_LORA_NATIVE_SX127X_SX127X_H_
#define ZEPHYR_DRIVERS_LORA_NATIVE_SX127X_SX127X_H_

#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/lora.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/kernel.h>

#include "lora_radio.h"
#include "sx127x_regs.h"

/* Interrupt status bits the driver reports to the common code */
#define SX127X_IRQ_TX_DONE   BIT(0)
#define SX127X_IRQ_RX_DONE   BIT(1)
#define SX127X_IRQ_TIMEOUT   BIT(2)
#define SX127X_IRQ_CRC_ERROR BIT(3)

#define SX127X_FIFO_SIZE 64U

/* Registers a GFSK configuration sets, apart from the carrier and the sync word */
#define SX127X_GFSK_REGS 15U

/* Power amplifier output, values of the power-amplifier-output property */
enum sx127x_pa_output {
	SX127X_PA_RFO = 0,
	SX127X_PA_BOOST = 1,
	/* Both outputs are switched by GPIOs: PA_BOOST above 14 dBm */
	SX127X_PA_AUTO = 2,
};

struct sx127x_config {
	/* Must be first */
	struct lora_radio_config common;

	struct spi_dt_spec spi;
	struct gpio_dt_spec reset;
	struct gpio_dt_spec dio0;
	struct gpio_dt_spec dio1;
	struct gpio_dt_spec antenna_enable;
	struct gpio_dt_spec rfi_enable;
	struct gpio_dt_spec rfo_enable;
	struct gpio_dt_spec pa_boost_enable;
	struct gpio_dt_spec tcxo_power;
	uint32_t freq_max_hz;
	uint16_t tcxo_startup_delay_ms;
	enum sx127x_pa_output pa_output;
	bool force_ldro;
};

/* A GFSK packet going through the 64-byte FIFO */
struct sx127x_fsk_xfer {
	/* The packet as the FIFO holds it, length byte included */
	uint8_t buf[LORA_RADIO_MAX_PAYLOAD_LEN + 1U];
	/* Bytes the FIFO takes or gives for the packet, 0 while not known */
	uint16_t len;
	/* Bytes written to or read from the FIFO so far */
	uint16_t pos;
	/* Current FIFO threshold */
	uint8_t threshold;
	bool active;
	bool tx;
	/* Sending: more of the packet may come from the TX fill callback */
	bool fill;
	/* Received: the signal level was sampled */
	bool rssi_done;
	int16_t rssi;
	bool crc_error;
};

struct sx127x_data {
	/* Must be first */
	struct lora_radio_data common;

	const struct device *dev;
	struct gpio_callback dio0_cb;
	struct gpio_callback dio1_cb;

	/* Current configuration */
	struct lora_modem_config config;
	/* Set when the GFSK configuration, rather than the LoRa one,
	 * describes the radio
	 */
	struct lora_modem_config_gfsk gfsk_config;
	bool gfsk;
	/* A configuration was stored, to restore after a continuous wave */
	bool has_config;

	/* The LoRa modem is selected in the chip */
	bool lora_modem;
	/* The power amplifier output in use is PA_BOOST */
	bool pa_boost;
	bool tcxo_on;
	/* Out of sleep mode for an operation, its clock running */
	bool awake;
	/* Frequency of the last image calibration, 0 for none */
	uint32_t cal_freq;

	/*
	 * The chip keeps its registers in sleep mode too: a configuration only writes what
	 * changed. Each register access costs a bus transfer, which adds up to milliseconds when
	 * a dialog switches between receiving and sending.
	 */
	/* The modem, frequency and power below are in the chip */
	bool carrier_valid;
	int8_t carrier_power;
	/* Frequency the chip is tuned to, 0 when not known */
	uint32_t carrier_freq;
	/* The GFSK registers hold gfsk_regs */
	bool gfsk_regs_valid;
	uint8_t gfsk_regs[SX127X_GFSK_REGS];

	/* The LoRa registers hold config */
	bool lora_regs_valid;

	/* Cycle count at the last start of the oscillator, while no reception followed it */
	uint32_t wake_cyc;
	bool woken;
	/* Cycle count at the last start of the receiver */
	uint32_t rx_start_cyc;
	/* What was left of the start-up time of the oscillator then */
	uint32_t rx_osc_us;
	/* The RSSI is valid since that start, see sx127x_wait_rssi() */
	bool rssi_settled;

	struct sx127x_fsk_xfer fsk;
};

int sx127x_read_regs(const struct device *dev, uint8_t addr, uint8_t *buf, size_t len);
int sx127x_write_regs(const struct device *dev, uint8_t addr, const uint8_t *buf, size_t len);
int sx127x_read_reg(const struct device *dev, uint8_t addr, uint8_t *val);
int sx127x_write_reg(const struct device *dev, uint8_t addr, uint8_t val);

/*
 * Select a modem, tune the chip and set it to transmit at tx_power, leaving it asleep or in
 * standby as it was
 */
int sx127x_config_carrier(const struct device *dev, bool lora, uint32_t frequency, int8_t tx_power);
/* Whether the chip can be tuned to freq */
int sx127x_check_frequency(const struct device *dev, uint32_t freq);
/* Write RegOpMode for the selected modem */
int sx127x_set_mode(const struct device *dev, uint8_t mode);
void sx127x_set_rf_path(const struct device *dev, bool enable, bool tx);
/* Set the radio to receive, and note when */
int sx127x_set_mode_rx(const struct device *dev);
/* Wait until the reception has gone on for wait_us, for a valid RSSI */
void sx127x_wait_rssi(const struct device *dev, uint32_t wait_us);

/* GFSK modem, sx127x_gfsk.c */
int sx127x_lora_config_gfsk(const struct device *dev, const struct lora_modem_config_gfsk *config);
int sx127x_gfsk_apply(const struct device *dev, const void *cfg);
int sx127x_gfsk_tx_check(const struct device *dev, uint32_t len);
int sx127x_gfsk_tx_start(const struct device *dev, const uint8_t *buf, uint32_t len);
int sx127x_gfsk_rx_prepare(const struct device *dev);
int sx127x_gfsk_rx_start(const struct device *dev);
int sx127x_gfsk_irq_get(const struct device *dev, uint32_t *irq);
int sx127x_gfsk_rx_read(const struct device *dev, uint32_t irq, uint8_t *buf, uint8_t size,
			int16_t *rssi, int8_t *snr);
uint32_t sx127x_gfsk_airtime(const struct device *dev, uint32_t len);
int sx127x_gfsk_rssi(const struct device *dev, int16_t *rssi);

#endif /* ZEPHYR_DRIVERS_LORA_NATIVE_SX127X_SX127X_H_ */
