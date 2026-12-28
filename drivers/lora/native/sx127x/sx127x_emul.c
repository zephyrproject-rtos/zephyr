/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * Register level emulator of the Semtech SX1276: the FSK modem in packet mode, byte by byte,
 * and the LoRa modem packet by packet.
 *
 * Over-the-air timing is evaluated lazily: every access (SPI transfer, back-end call, timer
 * expiry) first plays all events whose time has passed, in order, so FIFO and flag changes are
 * byte accurate whatever the kernel tick. A timer wakes the emulator for the next event so DIO
 * lines change without being polled. When the tick is longer than a byte, a timer expiry may
 * find several events due; the batch is then cut at the first DIO change (other than FifoEmpty
 * on DIO3) and the remaining events are delayed, so the MCU can react to every DIO edge before
 * the next byte is played, as it would on hardware.
 */

#define DT_DRV_COMPAT semtech_sx1276

#include <errno.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/emul.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/gpio/gpio_emul.h>
#include <zephyr/drivers/lora/sx127x_emul.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/drivers/spi_emul.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(sx127x_emul, CONFIG_LORA_SX127X_EMUL_LOG_LEVEL);

#define SX127X_REG_COUNT       128U
#define SX127X_FIFO_SIZE       64U
#define SX127X_LORA_FIFO_SIZE  256U
#define SX127X_DIO_COUNT       6U
#define SX127X_XTAL_HZ         32000000ULL
#define SX127X_FREQ_TOLERANCE  5000U
#define SX127X_NOISE_FLOOR_DBM (-120)
#define SX127X_VERSION         0x12U

/* Over-the-air carriers that can be received at the same time */
#define SX127X_CARRIER_COUNT     4U
/* Bytes queued per carrier */
#define SX127X_CARRIER_SIZE      1024U
/* Byte times a carrier stays present after its last byte, for the RSSI */
#define SX127X_CARRIER_HOLD      2
/* Transmitted bytes waiting to be handed to the TX callback */
#define SX127X_TX_CHUNK_COUNT    8U
#define SX127X_TX_CHUNK_SIZE     64U
/* LoRa packets that can be on air at the same time */
#define SX127X_LORA_PACKET_COUNT 4U
#define SX127X_LORA_MAX_LEN      255U

/* Registers */
#define REG_FIFO           0x00U
#define REG_OPMODE         0x01U
#define REG_BITRATEMSB     0x02U
#define REG_BITRATELSB     0x03U
#define REG_FRFMSB         0x06U
#define REG_FRFMID         0x07U
#define REG_FRFLSB         0x08U
#define REG_RXCONFIG       0x0DU
#define REG_RSSITHRESH     0x10U
#define REG_RSSIVALUE      0x11U
#define REG_PREAMBLEDETECT 0x1FU
#define REG_PREAMBLEMSB    0x25U
#define REG_PREAMBLELSB    0x26U
#define REG_SYNCCONFIG     0x27U
#define REG_SYNCVALUE1     0x28U
#define REG_PACKETCONFIG1  0x30U
#define REG_PACKETCONFIG2  0x31U
#define REG_PAYLOADLENGTH  0x32U
#define REG_FIFOTHRESH     0x35U
#define REG_IMAGECAL       0x3BU
#define REG_TEMP           0x3CU
#define REG_IRQFLAGS1      0x3EU
#define REG_IRQFLAGS2      0x3FU
#define REG_DIOMAPPING1    0x40U
#define REG_DIOMAPPING2    0x41U
#define REG_VERSION        0x42U

/* Registers 0x0D to 0x3F belong to the selected modem: the LoRa modem has its own bank */
#define REG_MODEM_FIRST       0x0DU
#define REG_MODEM_LAST        0x3FU
#define REG_MODEM_COUNT       (REG_MODEM_LAST - REG_MODEM_FIRST + 1U)
#define REG_LR_FIFOADDRPTR    0x0DU
#define REG_LR_FIFOTXBASEADDR 0x0EU
#define REG_LR_FIFORXBASEADDR 0x0FU
#define REG_LR_FIFORXCURRENT  0x10U
#define REG_LR_IRQFLAGSMASK   0x11U
#define REG_LR_IRQFLAGS       0x12U
#define REG_LR_RXNBBYTES      0x13U
#define REG_LR_PKTSNRVALUE    0x19U
#define REG_LR_PKTRSSIVALUE   0x1AU
#define REG_LR_RSSIVALUE      0x1BU
#define REG_LR_HOPCHANNEL     0x1CU
#define REG_LR_MODEMCONFIG1   0x1DU
#define REG_LR_MODEMCONFIG2   0x1EU
#define REG_LR_SYMBTIMEOUTLSB 0x1FU
#define REG_LR_PREAMBLEMSB    0x20U
#define REG_LR_PREAMBLELSB    0x21U
#define REG_LR_PAYLOADLENGTH  0x22U
#define REG_LR_MODEMCONFIG3   0x26U
#define REG_LR_RSSIWIDEBAND   0x2CU
#define REG_LR_DETECTOPTIMIZE 0x31U
#define REG_LR_INVERTIQ       0x33U
#define REG_LR_SYNCWORD       0x39U

/* Register fields */
#define OPMODE_LONGRANGE       BIT(7)
#define OPMODE_MODE_MASK       GENMASK(2, 0)
#define RXCONFIG_RESTART_MASK  (BIT(6) | BIT(5))
#define PREAMBLEDETECT_ON      BIT(7)
#define PREAMBLEDETECT_SIZE    GENMASK(6, 5)
#define SYNCCONFIG_AUTORESTART GENMASK(7, 6)
#define SYNCCONFIG_POLARITY    BIT(5)
#define SYNCCONFIG_SYNC_ON     BIT(4)
#define SYNCCONFIG_SYNC_SIZE   GENMASK(2, 0)
#define PACKETCONFIG1_VARIABLE BIT(7)
#define PACKETCONFIG1_DCFREE   GENMASK(6, 5)
#define PACKETCONFIG1_CRC_ON   BIT(4)
#define PACKETCONFIG1_CRC_KEEP BIT(3)
#define PACKETCONFIG1_CRC_IBM  BIT(0)
#define DCFREE_WHITENING       2U
#define PACKETCONFIG2_PACKET   BIT(6)
#define PACKETCONFIG2_LEN_MSB  GENMASK(2, 0)
#define FIFOTHRESH_TXSTART     BIT(7)
#define FIFOTHRESH_THRESHOLD   GENMASK(5, 0)
#define IMAGECAL_START         BIT(6)
#define IMAGECAL_RUNNING       BIT(5)
#define IMAGECAL_TEMPCHANGE    BIT(3)
#define DIOMAPPING2_PREAMBLE   BIT(0)

#define LR_MODEMCONFIG1_BW       GENMASK(7, 4)
#define LR_MODEMCONFIG1_CR       GENMASK(3, 1)
#define LR_MODEMCONFIG1_IMPLICIT BIT(0)
#define LR_MODEMCONFIG2_SF       GENMASK(7, 4)
#define LR_MODEMCONFIG2_CRC      BIT(2)
#define LR_MODEMCONFIG2_TIMEOUT  GENMASK(1, 0)
#define LR_MODEMCONFIG3_LDRO     BIT(3)
#define LR_INVERTIQ_RX           BIT(6)
#define LR_INVERTIQ_TX_OFF       BIT(0)
#define LR_HOPCHANNEL_CRC_ON     BIT(6)
#define LR_DETECTOPTIMIZE_AUTOIF BIT(7)
/* Widest bandwidth the receiver is tuned off the channel for with a fixed IF (errata 2.3) */
#define LR_IF_SHIFT_MAX_BW       5U

#define IRQ1_MODE_READY      BIT(7)
#define IRQ1_RX_READY        BIT(6)
#define IRQ1_TX_READY        BIT(5)
#define IRQ1_PLL_LOCK        BIT(4)
#define IRQ1_RSSI            BIT(3)
#define IRQ1_PREAMBLE_DETECT BIT(1)
#define IRQ1_SYNC_MATCH      BIT(0)
#define IRQ1_CLEARABLE       (IRQ1_RSSI | IRQ1_PREAMBLE_DETECT | IRQ1_SYNC_MATCH)

#define IRQ2_FIFO_FULL     BIT(7)
#define IRQ2_FIFO_EMPTY    BIT(6)
#define IRQ2_FIFO_LEVEL    BIT(5)
#define IRQ2_FIFO_OVERRUN  BIT(4)
#define IRQ2_PACKET_SENT   BIT(3)
#define IRQ2_PAYLOAD_READY BIT(2)
#define IRQ2_CRC_OK        BIT(1)
#define IRQ2_LOW_BAT       BIT(0)

#define LR_IRQ_RX_TIMEOUT   BIT(7)
#define LR_IRQ_RX_DONE      BIT(6)
#define LR_IRQ_CRC_ERROR    BIT(5)
#define LR_IRQ_VALID_HEADER BIT(4)
#define LR_IRQ_TX_DONE      BIT(3)
#define LR_IRQ_CAD_DONE     BIT(2)

/* CRC of the FSK packet engine */
#define CRC_CCITT_POLY 0x1021U
#define CRC_CCITT_SEED 0x1D0FU
#define CRC_IBM_POLY   0x8005U
#define CRC_IBM_SEED   0xFFFFU
#define PN9_SEED       0x1FFU

/* Frequency below which the LoRa RSSI registers use the low band offset */
#define LORA_HF_THRESHOLD_HZ 525000000U
#define LORA_RSSI_OFFSET_HF  157
#define LORA_RSSI_OFFSET_LF  164
#define LORA_SNR_MAX_DB      10
#define LORA_SNR_MIN_DB      (-20)
/* Preamble symbols the receiver needs to lock on a packet */
#define LORA_LOCK_SYMBOLS    4U
/*
 * For this many periods of the bandwidth after the start of a LoRa reception, the RSSI reads too
 * low, by about that much: measured on an SX1276
 */
#define LORA_RSSI_START_PERIODS 25ULL
#define LORA_RSSI_START_ERR_DB  15

/* DIO lines whose change cuts a batch of events: all but DIO3 (FifoEmpty) */
#define DIO_EVENT_MASK (BIT(0) | BIT(1) | BIT(2) | BIT(4) | BIT(5))

enum sx127x_rx_state {
	RX_OFF,
	RX_PREAMBLE,
	RX_SYNC,
	RX_PAYLOAD,
	RX_CRC,
	RX_DONE,
};

enum sx127x_tx_state {
	TX_OFF,
	TX_WAIT,
	TX_PREAMBLE,
	TX_SYNC,
	TX_PAYLOAD,
	TX_CRC,
	TX_DONE,
};

enum sx127x_event {
	EVENT_NONE,
	EVENT_TX_BYTE,
	EVENT_CARRIER_BYTE,
	EVENT_LORA_TX_DONE,
	EVENT_LORA_PACKET_END,
	EVENT_LORA_RX_TIMEOUT,
	EVENT_DCLK,
};

struct sx127x_emul_carrier {
	uint8_t buf[SX127X_CARRIER_SIZE];
	uint16_t head;
	uint16_t count;
	uint32_t source;
	uint32_t freq_hz;
	uint32_t bitrate;
	int16_t rssi_dbm;
	int64_t byte_ns;
	/* Start of the first byte */
	int64_t start_ns;
	/* End of the byte at the head of the queue */
	int64_t next_ns;
	/* The carrier is present until then once its queue is empty */
	int64_t hold_ns;
};

struct sx127x_emul_lora_packet {
	struct sx127x_emul_lora_params params;
	uint32_t source;
	uint32_t freq_hz;
	int16_t rssi_dbm;
	bool used;
	bool collided;
	uint8_t len;
	int64_t start_ns;
	int64_t end_ns;
	uint8_t data[SX127X_LORA_MAX_LEN];
};

struct sx127x_emul_lora_tx {
	struct sx127x_emul_lora_params params;
	uint32_t freq_hz;
	uint8_t len;
	uint8_t data[SX127X_LORA_MAX_LEN];
};

struct sx127x_emul_chunk {
	uint32_t freq_hz;
	uint32_t bitrate;
	uint8_t len;
	bool end;
	uint8_t data[SX127X_TX_CHUNK_SIZE];
};

struct sx127x_emul_data {
	const struct emul *target;
	struct k_spinlock lock;
	struct k_timer timer;
	int64_t timer_deadline;
	int64_t now_ns;

	uint8_t regs[SX127X_REG_COUNT];
	/* Writes to each address on the SPI bus */
	uint32_t write_counts[SX127X_REG_COUNT];
	uint8_t lora_regs[REG_MODEM_COUNT];
	uint8_t lora_fifo[SX127X_LORA_FIFO_SIZE];

	uint8_t fifo[SX127X_FIFO_SIZE];
	uint8_t fifo_head;
	uint8_t fifo_count;
	/* FifoLevel, as of the last byte that entered or left the FIFO */
	bool fifo_level;

	/* Sticky IRQ flags, the others are computed */
	uint8_t flags1;
	uint8_t flags2;
	uint8_t lora_flags;

	enum sx127x_rx_state rx_state;
	uint16_t rx_count;
	uint64_t rx_sync_shift;
	/* Bytes of a variable length packet, length byte included */
	uint16_t rx_len;
	uint16_t rx_crc;
	uint16_t rx_crc_received;
	uint16_t rx_pn9;

	enum sx127x_tx_state tx_state;
	uint16_t tx_count;
	uint16_t tx_len;
	uint16_t tx_crc;
	uint16_t tx_pn9;
	uint32_t tx_freq_hz;
	uint32_t tx_bitrate;
	int64_t tx_byte_ns;
	int64_t tx_next_ns;

	int16_t noise_dbm;
	uint32_t rng;
	struct sx127x_emul_carrier carriers[SX127X_CARRIER_COUNT];

	struct sx127x_emul_chunk chunks[SX127X_TX_CHUNK_COUNT];
	uint8_t chunk_head;
	uint8_t chunk_count;
	sx127x_emul_tx_cb_t tx_cb;
	void *tx_cb_data;

	/* Data clock of the continuous mode, as DIO1 shows it */
	int64_t dclk_next_ns;
	bool dclk;

	/* LoRa modem */
	struct sx127x_emul_lora_packet lora_packets[SX127X_LORA_PACKET_COUNT];
	int64_t lora_tx_end_ns;
	int64_t lora_rx_since_ns;
	int64_t lora_rx_timeout_ns;
	struct sx127x_emul_lora_tx lora_tx;
	struct sx127x_emul_lora_tx lora_tx_flushed;
	bool lora_tx_pending;
	sx127x_emul_lora_tx_cb_t lora_tx_cb;
	void *lora_tx_cb_data;

	uint8_t pins_applied;
	uint8_t pins_valid;
	bool flushing;
	bool flush_again;
};

struct sx127x_emul_cfg {
	struct gpio_dt_spec dio[SX127X_DIO_COUNT];
};

/* Power-on reset values (FSK modem) */
static const uint8_t sx127x_reset_regs[SX127X_REG_COUNT] = {
	[0x01] = 0x09, [0x02] = 0x1A, [0x03] = 0x0B, [0x05] = 0x52, [0x06] = 0x6C, [0x07] = 0x80,
	[0x09] = 0x4F, [0x0A] = 0x09, [0x0B] = 0x2B, [0x0C] = 0x20, [0x0D] = 0x08, [0x0E] = 0x02,
	[0x0F] = 0x0A, [0x10] = 0xFF, [0x12] = 0x15, [0x13] = 0x0B, [0x14] = 0x28, [0x15] = 0x0C,
	[0x16] = 0x12, [0x1F] = 0x40, [0x24] = 0x05, [0x26] = 0x03, [0x27] = 0x93, [0x28] = 0x01,
	[0x29] = 0x01, [0x2A] = 0x01, [0x2B] = 0x01, [0x2C] = 0x01, [0x2D] = 0x01, [0x2E] = 0x01,
	[0x2F] = 0x01, [0x30] = 0x90, [0x31] = 0x40, [0x32] = 0x40, [0x35] = 0x0F, [0x39] = 0xF5,
	[0x3A] = 0x20, [0x3B] = 0x82, [0x3D] = 0x02, [0x42] = 0x12, [0x44] = 0x2D, [0x4B] = 0x09,
	[0x4D] = 0x84, [0x61] = 0x13, [0x62] = 0x0E, [0x63] = 0x5B, [0x64] = 0xDB, [0x70] = 0xD0,
};

/* Power-on reset values of the LoRa modem bank, indexed from REG_MODEM_FIRST */
static const uint8_t sx127x_reset_lora_regs[REG_MODEM_COUNT] = {
	[0x0E - REG_MODEM_FIRST] = 0x80, [0x1D - REG_MODEM_FIRST] = 0x72,
	[0x1E - REG_MODEM_FIRST] = 0x70, [0x1F - REG_MODEM_FIRST] = 0x64,
	[0x21 - REG_MODEM_FIRST] = 0x08, [0x22 - REG_MODEM_FIRST] = 0x01,
	[0x23 - REG_MODEM_FIRST] = 0xFF, [0x26 - REG_MODEM_FIRST] = 0x04,
	[0x31 - REG_MODEM_FIRST] = 0xC3, [0x33 - REG_MODEM_FIRST] = 0x27,
	[0x37 - REG_MODEM_FIRST] = 0x0A, [0x39 - REG_MODEM_FIRST] = 0x12,
};

/* LoRa bandwidths by RegModemConfig1 Bw value */
static const uint32_t sx127x_lora_bw_hz[] = {
	7810, 10420, 15630, 20830, 31250, 41670, 62500, 125000, 250000, 500000,
};

/* Conversions split in whole seconds and remainder: count * NSEC_PER_SEC would overflow */
static int64_t counter_to_ns_floor(uint64_t count, uint64_t hz)
{
	return (int64_t)((count / hz) * NSEC_PER_SEC + ((count % hz) * NSEC_PER_SEC) / hz);
}

#ifdef CONFIG_TIMEOUT_64BIT
static int64_t ns_to_ticks_ceil(int64_t ns)
{
	uint64_t hz = CONFIG_SYS_CLOCK_TICKS_PER_SEC;
	uint64_t t = (uint64_t)MAX(ns, 0);

	return (int64_t)((t / NSEC_PER_SEC) * hz +
			 DIV_ROUND_UP((t % NSEC_PER_SEC) * hz, NSEC_PER_SEC));
}
#endif

static int64_t sx127x_now_ns(void)
{
	if (IS_ENABLED(CONFIG_TIMER_HAS_64BIT_CYCLE_COUNTER)) {
		return counter_to_ns_floor(k_cycle_get_64(), sys_clock_hw_cycles_per_sec());
	}

	return counter_to_ns_floor((uint64_t)k_uptime_ticks(), CONFIG_SYS_CLOCK_TICKS_PER_SEC);
}

/* Thermal noise: xorshift32 */
static uint8_t noise_byte(struct sx127x_emul_data *data)
{
	data->rng ^= data->rng << 13;
	data->rng ^= data->rng >> 17;
	data->rng ^= data->rng << 5;

	return (uint8_t)data->rng;
}

static bool is_lora(const struct sx127x_emul_data *data)
{
	return (data->regs[REG_OPMODE] & OPMODE_LONGRANGE) != 0U;
}

static uint8_t get_mode(const struct sx127x_emul_data *data)
{
	return data->regs[REG_OPMODE] & OPMODE_MODE_MASK;
}

static bool in_fsk_mode(const struct sx127x_emul_data *data, uint8_t mode)
{
	return !is_lora(data) && get_mode(data) == mode;
}

static bool in_lora_rx(const struct sx127x_emul_data *data)
{
	return is_lora(data) && (get_mode(data) == SX127X_EMUL_MODE_RX ||
				 get_mode(data) == SX127X_EMUL_MODE_RX_SINGLE);
}

static uint32_t get_freq_hz(const struct sx127x_emul_data *data)
{
	uint32_t frf = ((uint32_t)data->regs[REG_FRFMSB] << 16) |
		       ((uint32_t)data->regs[REG_FRFMID] << 8) | data->regs[REG_FRFLSB];

	return (uint32_t)(((uint64_t)frf * SX127X_XTAL_HZ) >> 19);
}

static uint32_t get_bitrate(const struct sx127x_emul_data *data)
{
	uint32_t divider = ((uint32_t)data->regs[REG_BITRATEMSB] << 8) | data->regs[REG_BITRATELSB];

	return (uint32_t)(SX127X_XTAL_HZ / MAX(divider, 1U));
}

static int64_t byte_duration_ns(uint32_t bitrate)
{
	return (int64_t)DIV_ROUND_UP(8ULL * NSEC_PER_SEC, (uint64_t)bitrate);
}

static uint16_t get_payload_length(const struct sx127x_emul_data *data)
{
	return ((uint16_t)(data->regs[REG_PACKETCONFIG2] & PACKETCONFIG2_LEN_MSB) << 8) |
	       data->regs[REG_PAYLOADLENGTH];
}

/* Transmitting in continuous mode: DIO1 mapped to 00 shows the data clock */
static bool dclk_running(const struct sx127x_emul_data *data)
{
	return in_fsk_mode(data, SX127X_EMUL_MODE_TX) &&
	       (data->regs[REG_PACKETCONFIG2] & PACKETCONFIG2_PACKET) == 0U;
}

/*
 * Half a period of the data clock. It runs at one cycle per byte rather than per bit, which
 * keeps the emulation cheap and still shows a driver taking interrupts on it.
 */
static int64_t dclk_half_ns(const struct sx127x_emul_data *data)
{
	return MAX(byte_duration_ns(get_bitrate(data)) / 2, 1);
}

static uint8_t get_sync_size(const struct sx127x_emul_data *data)
{
	return (data->regs[REG_SYNCCONFIG] & SYNCCONFIG_SYNC_SIZE) + 1U;
}

static bool sync_enabled(const struct sx127x_emul_data *data)
{
	return (data->regs[REG_SYNCCONFIG] & SYNCCONFIG_SYNC_ON) != 0U;
}

static bool packet_variable(const struct sx127x_emul_data *data)
{
	return (data->regs[REG_PACKETCONFIG1] & PACKETCONFIG1_VARIABLE) != 0U;
}

static bool crc_enabled(const struct sx127x_emul_data *data)
{
	return (data->regs[REG_PACKETCONFIG1] & PACKETCONFIG1_CRC_ON) != 0U;
}

static bool whitening_enabled(const struct sx127x_emul_data *data)
{
	return FIELD_GET(PACKETCONFIG1_DCFREE, data->regs[REG_PACKETCONFIG1]) == DCFREE_WHITENING;
}

static bool crc_ibm(const struct sx127x_emul_data *data)
{
	return (data->regs[REG_PACKETCONFIG1] & PACKETCONFIG1_CRC_IBM) != 0U;
}

static uint16_t crc_seed(const struct sx127x_emul_data *data)
{
	return crc_ibm(data) ? CRC_IBM_SEED : CRC_CCITT_SEED;
}

static uint16_t crc_update(const struct sx127x_emul_data *data, uint16_t crc, uint8_t val)
{
	return crc16(crc_ibm(data) ? CRC_IBM_POLY : CRC_CCITT_POLY, crc, &val, 1U);
}

/* The CCITT variant is sent inverted */
static uint16_t crc_final(const struct sx127x_emul_data *data, uint16_t crc)
{
	return crc_ibm(data) ? crc : (uint16_t)~crc;
}

/* PN9 data whitening, x^9 + x^5 + 1, applied to everything after the sync word */
static uint8_t pn9_apply(const struct sx127x_emul_data *data, uint16_t *lfsr, uint8_t val)
{
	uint8_t out;

	if (!whitening_enabled(data)) {
		return val;
	}

	out = val ^ (uint8_t)*lfsr;
	for (uint8_t i = 0U; i < 8U; i++) {
		uint16_t bit = (*lfsr ^ (*lfsr >> 5)) & 1U;

		*lfsr = (*lfsr >> 1) | (bit << 8);
	}

	return out;
}

static bool freq_matches(uint32_t a, uint32_t b)
{
	uint32_t diff = (a > b) ? (a - b) : (b - a);

	return diff <= SX127X_FREQ_TOLERANCE;
}

/*
 * The SX1276 compares the FIFO with its threshold as a byte enters or leaves it, not when the
 * threshold changes: a threshold raised over a FIFO holding bytes leaves FifoLevel set until
 * the next byte moves. Drivers must not take the flag at its word right after a change.
 */
static void fifo_level_update(struct sx127x_emul_data *data)
{
	data->fifo_level = data->fifo_count > (data->regs[REG_FIFOTHRESH] & FIFOTHRESH_THRESHOLD);
}

static bool fifo_level(const struct sx127x_emul_data *data)
{
	return data->fifo_level;
}

static uint8_t *lora_reg(struct sx127x_emul_data *data, uint8_t addr)
{
	return &data->lora_regs[addr - REG_MODEM_FIRST];
}

static uint8_t lora_reg_get(const struct sx127x_emul_data *data, uint8_t addr)
{
	return data->lora_regs[addr - REG_MODEM_FIRST];
}

static uint8_t get_irq_flags1(const struct sx127x_emul_data *data)
{
	uint8_t flags = IRQ1_MODE_READY | data->flags1;
	uint8_t mode = get_mode(data);

	if (is_lora(data)) {
		return flags;
	}

	if (mode >= SX127X_EMUL_MODE_FSTX && mode <= SX127X_EMUL_MODE_RX) {
		flags |= IRQ1_PLL_LOCK;
	}

	if (mode == SX127X_EMUL_MODE_RX) {
		flags |= IRQ1_RX_READY;
	} else if (mode == SX127X_EMUL_MODE_TX) {
		flags |= IRQ1_TX_READY;
	} else {
		/* Nothing to add */
	}

	return flags;
}

static uint8_t get_irq_flags2(const struct sx127x_emul_data *data)
{
	uint8_t flags = data->flags2;

	if (data->fifo_count == SX127X_FIFO_SIZE) {
		flags |= IRQ2_FIFO_FULL;
	}

	if (data->fifo_count == 0U) {
		flags |= IRQ2_FIFO_EMPTY;
	}

	if (fifo_level(data)) {
		flags |= IRQ2_FIFO_LEVEL;
	}

	return flags;
}

/* Levels of DIO0..DIO5 (bit n is DIOn) for the LoRa mappings */
static uint8_t get_lora_dio_levels(const struct sx127x_emul_data *data)
{
	uint8_t map1 = data->regs[REG_DIOMAPPING1];
	uint8_t map2 = data->regs[REG_DIOMAPPING2];
	uint8_t flags = data->lora_flags;
	uint8_t mode = get_mode(data);
	uint8_t levels = 0U;
	static const uint8_t dio0[] = {LR_IRQ_RX_DONE, LR_IRQ_TX_DONE, LR_IRQ_CAD_DONE, 0U};
	static const uint8_t dio3[] = {LR_IRQ_CAD_DONE, LR_IRQ_VALID_HEADER, LR_IRQ_CRC_ERROR, 0U};

	levels |= ((flags & dio0[FIELD_GET(GENMASK(7, 6), map1)]) != 0U) ? BIT(0) : 0U;
	if (FIELD_GET(GENMASK(5, 4), map1) == 0U) {
		levels |= ((flags & LR_IRQ_RX_TIMEOUT) != 0U) ? BIT(1) : 0U;
	}
	levels |= ((flags & dio3[FIELD_GET(GENMASK(1, 0), map1)]) != 0U) ? BIT(3) : 0U;

	if (FIELD_GET(GENMASK(7, 6), map2) != 0U && mode >= SX127X_EMUL_MODE_FSTX) {
		/* PllLock */
		levels |= BIT(4);
	}

	if (FIELD_GET(GENMASK(5, 4), map2) == 0U) {
		/* ModeReady */
		levels |= BIT(5);
	}

	return levels;
}

/* Levels of DIO0..DIO5 (bit n is DIOn) for the FSK packet mode mappings */
static uint8_t get_dio_levels(const struct sx127x_emul_data *data)
{
	uint8_t map1 = data->regs[REG_DIOMAPPING1];
	uint8_t map2 = data->regs[REG_DIOMAPPING2];
	uint8_t f1 = get_irq_flags1(data);
	uint8_t f2 = get_irq_flags2(data);
	uint8_t rssi_or_preamble;
	uint8_t levels = 0U;
	bool tx = in_fsk_mode(data, SX127X_EMUL_MODE_TX);
	bool rx = in_fsk_mode(data, SX127X_EMUL_MODE_RX);

	if (is_lora(data)) {
		return get_lora_dio_levels(data);
	}

	rssi_or_preamble = ((map2 & DIOMAPPING2_PREAMBLE) != 0U) ? IRQ1_PREAMBLE_DETECT : IRQ1_RSSI;

	switch (FIELD_GET(GENMASK(7, 6), map1)) {
	case 0U:
		if ((tx && (f2 & IRQ2_PACKET_SENT) != 0U) ||
		    (rx && (f2 & IRQ2_PAYLOAD_READY) != 0U)) {
			levels |= BIT(0);
		}
		break;
	case 1U:
		if (rx && (f2 & IRQ2_CRC_OK) != 0U) {
			levels |= BIT(0);
		}
		break;
	default:
		/* TempChange/LowBat (never set) */
		break;
	}

	switch (FIELD_GET(GENMASK(5, 4), map1)) {
	case 0U:
		if (dclk_running(data)) {
			levels |= data->dclk ? BIT(1) : 0U;
			break;
		}
		levels |= ((f2 & IRQ2_FIFO_LEVEL) != 0U) ? BIT(1) : 0U;
		break;
	case 1U:
		levels |= ((f2 & IRQ2_FIFO_EMPTY) != 0U) ? BIT(1) : 0U;
		break;
	case 2U:
		levels |= ((f2 & IRQ2_FIFO_FULL) != 0U) ? BIT(1) : 0U;
		break;
	default:
		break;
	}

	switch (FIELD_GET(GENMASK(3, 2), map1)) {
	case 1U:
		if (rx) {
			levels |= ((f1 & IRQ1_RX_READY) != 0U) ? BIT(2) : 0U;
			break;
		}
		levels |= ((f2 & IRQ2_FIFO_FULL) != 0U) ? BIT(2) : 0U;
		break;
	case 2U:
		if (rx) {
			/* Timeout, not emulated */
			break;
		}
		levels |= ((f2 & IRQ2_FIFO_FULL) != 0U) ? BIT(2) : 0U;
		break;
	case 3U:
		if (rx) {
			levels |= ((f1 & IRQ1_SYNC_MATCH) != 0U) ? BIT(2) : 0U;
			break;
		}
		levels |= ((f2 & IRQ2_FIFO_FULL) != 0U) ? BIT(2) : 0U;
		break;
	default:
		levels |= ((f2 & IRQ2_FIFO_FULL) != 0U) ? BIT(2) : 0U;
		break;
	}

	switch (FIELD_GET(GENMASK(1, 0), map1)) {
	case 1U:
		if (tx) {
			levels |= ((f1 & IRQ1_TX_READY) != 0U) ? BIT(3) : 0U;
			break;
		}
		levels |= ((f2 & IRQ2_FIFO_EMPTY) != 0U) ? BIT(3) : 0U;
		break;
	case 3U:
		if (rx) {
			levels |= ((f1 & rssi_or_preamble) != 0U) ? BIT(3) : 0U;
			break;
		}
		levels |= ((f2 & IRQ2_FIFO_EMPTY) != 0U) ? BIT(3) : 0U;
		break;
	default:
		levels |= ((f2 & IRQ2_FIFO_EMPTY) != 0U) ? BIT(3) : 0U;
		break;
	}

	switch (FIELD_GET(GENMASK(7, 6), map2)) {
	case 1U:
		levels |= ((f1 & IRQ1_PLL_LOCK) != 0U) ? BIT(4) : 0U;
		break;
	case 3U:
		if (rx) {
			levels |= ((f1 & rssi_or_preamble) != 0U) ? BIT(4) : 0U;
		}
		break;
	default:
		/* TempChange/LowBat (never set), Timeout (not emulated) */
		break;
	}

	switch (FIELD_GET(GENMASK(5, 4), map2)) {
	case 1U:
		levels |= ((f1 & IRQ1_PLL_LOCK) != 0U) ? BIT(5) : 0U;
		break;
	case 3U:
		levels |= ((f1 & IRQ1_MODE_READY) != 0U) ? BIT(5) : 0U;
		break;
	default:
		/* ClkOut and Data are not emulated */
		break;
	}

	return levels;
}

static void fifo_clear(struct sx127x_emul_data *data)
{
	data->fifo_head = 0U;
	data->fifo_count = 0U;
	data->fifo_level = false;
	data->flags2 &= ~(IRQ2_FIFO_OVERRUN | IRQ2_PAYLOAD_READY | IRQ2_CRC_OK);
}

static void fifo_push(struct sx127x_emul_data *data, uint8_t val)
{
	if (data->fifo_count == SX127X_FIFO_SIZE) {
		data->flags2 |= IRQ2_FIFO_OVERRUN;
		return;
	}

	data->fifo[(data->fifo_head + data->fifo_count) % SX127X_FIFO_SIZE] = val;
	data->fifo_count++;
	fifo_level_update(data);
}

static uint8_t fifo_pop(struct sx127x_emul_data *data)
{
	uint8_t val;

	if (data->fifo_count == 0U) {
		/* What the radio gives is not data: a driver that gets here lost track */
		LOG_WRN("Read from the empty FIFO");
		return 0U;
	}

	val = data->fifo[data->fifo_head];
	data->fifo_head = (data->fifo_head + 1U) % SX127X_FIFO_SIZE;
	data->fifo_count--;
	fifo_level_update(data);

	return val;
}

static uint32_t lora_bw_hz(uint8_t reg)
{
	return sx127x_lora_bw_hz[MIN(reg, ARRAY_SIZE(sx127x_lora_bw_hz) - 1U)];
}

/* Modulation the LoRa modem is set to */
static void lora_get_params(const struct sx127x_emul_data *data,
			    struct sx127x_emul_lora_params *params, bool tx)
{
	uint8_t mc1 = lora_reg_get(data, REG_LR_MODEMCONFIG1);
	uint8_t mc2 = lora_reg_get(data, REG_LR_MODEMCONFIG2);
	uint8_t iq = lora_reg_get(data, REG_LR_INVERTIQ);

	params->bandwidth_hz = lora_bw_hz(FIELD_GET(LR_MODEMCONFIG1_BW, mc1));
	params->coding_rate = FIELD_GET(LR_MODEMCONFIG1_CR, mc1);
	params->implicit_header = (mc1 & LR_MODEMCONFIG1_IMPLICIT) != 0U;
	params->spreading_factor = FIELD_GET(LR_MODEMCONFIG2_SF, mc2);
	params->crc = (mc2 & LR_MODEMCONFIG2_CRC) != 0U;
	params->low_data_rate_optimize =
		(lora_reg_get(data, REG_LR_MODEMCONFIG3) & LR_MODEMCONFIG3_LDRO) != 0U;
	params->preamble_len = ((uint16_t)lora_reg_get(data, REG_LR_PREAMBLEMSB) << 8) |
			       lora_reg_get(data, REG_LR_PREAMBLELSB);
	params->sync_word = lora_reg_get(data, REG_LR_SYNCWORD);
	params->iq_inverted = tx ? (iq & LR_INVERTIQ_TX_OFF) == 0U : (iq & LR_INVERTIQ_RX) != 0U;
}

static int64_t lora_symbol_ns(const struct sx127x_emul_lora_params *params)
{
	return (int64_t)((BIT64(params->spreading_factor) * NSEC_PER_SEC) / params->bandwidth_hz);
}

static bool lora_params_valid(const struct sx127x_emul_lora_params *params)
{
	return params->spreading_factor >= 6U && params->spreading_factor <= 12U &&
	       params->coding_rate >= 1U && params->coding_rate <= 4U && params->bandwidth_hz != 0U;
}

int64_t sx127x_emul_lora_airtime_ns(const struct sx127x_emul_lora_params *params, size_t len)
{
	int32_t sf = params->spreading_factor;
	int32_t de = params->low_data_rate_optimize ? 1 : 0;
	int32_t tmp;
	int64_t symbols4;

	if (!lora_params_valid(params) || sf - 2 * de <= 0) {
		return 0;
	}

	/* Payload symbols, from the SX1276 datasheet */
	tmp = 8 * (int32_t)len - 4 * sf + 28 + (params->crc ? 16 : 0) -
	      (params->implicit_header ? 20 : 0);
	tmp = MAX(tmp, 0);
	tmp = 8 + DIV_ROUND_UP(tmp, 4 * (sf - 2 * de)) * (params->coding_rate + 4);

	/* In quarter symbols: preamble, 4.25 symbols of sync, payload */
	symbols4 = 4 * ((int64_t)params->preamble_len + tmp) + 17;

	return (int64_t)((symbols4 * BIT64(sf) * NSEC_PER_SEC) / (4ULL * params->bandwidth_hz));
}

static bool lora_carrier_present(const struct sx127x_emul_lora_packet *p, int64_t now)
{
	return p->used && p->start_ns <= now && now < p->end_ns;
}

static bool carrier_present(const struct sx127x_emul_carrier *c, int64_t now)
{
	return c->count != 0U || now < c->hold_ns;
}

/*
 * Channel the chip receives. A LoRa receiver with a fixed IF and up to 41.67 kHz of
 * bandwidth is tuned one bandwidth above it (SX1276 errata 2.3).
 */
static uint32_t rx_freq_hz(const struct sx127x_emul_data *data)
{
	uint8_t bw = FIELD_GET(LR_MODEMCONFIG1_BW, lora_reg_get(data, REG_LR_MODEMCONFIG1));

	if (is_lora(data) &&
	    (lora_reg_get(data, REG_LR_DETECTOPTIMIZE) & LR_DETECTOPTIMIZE_AUTOIF) == 0U &&
	    bw <= LR_IF_SHIFT_MAX_BW) {
		return get_freq_hz(data) - lora_bw_hz(bw);
	}

	return get_freq_hz(data);
}

static int32_t channel_rssi(const struct sx127x_emul_data *data)
{
	uint32_t freq_hz = rx_freq_hz(data);
	int32_t rssi = data->noise_dbm;

	ARRAY_FOR_EACH_PTR(data->carriers, c) {
		if (carrier_present(c, data->now_ns) && freq_matches(c->freq_hz, freq_hz)) {
			rssi = MAX(rssi, c->rssi_dbm);
		}
	}

	ARRAY_FOR_EACH_PTR(data->lora_packets, p) {
		if (lora_carrier_present(p, data->now_ns) && freq_matches(p->freq_hz, freq_hz)) {
			rssi = MAX(rssi, p->rssi_dbm);
		}
	}

	return rssi;
}

static int32_t lora_rssi_offset(const struct sx127x_emul_data *data)
{
	return (get_freq_hz(data) < LORA_HF_THRESHOLD_HZ) ? LORA_RSSI_OFFSET_LF
							  : LORA_RSSI_OFFSET_HF;
}

/* End of the time the RSSI takes to rise in a LoRa reception */
static int64_t lora_rssi_since_ns(const struct sx127x_emul_data *data)
{
	uint8_t bw = FIELD_GET(LR_MODEMCONFIG1_BW, lora_reg_get(data, REG_LR_MODEMCONFIG1));

	return data->lora_rx_since_ns +
	       (int64_t)(LORA_RSSI_START_PERIODS * NSEC_PER_SEC / lora_bw_hz(bw));
}

static void update_rssi(struct sx127x_emul_data *data)
{
	int32_t rssi;
	uint8_t val;

	if (in_lora_rx(data)) {
		rssi = channel_rssi(data);
		if (data->now_ns < lora_rssi_since_ns(data)) {
			rssi -= LORA_RSSI_START_ERR_DB;
		}
		*lora_reg(data, REG_LR_RSSIVALUE) =
			(uint8_t)CLAMP(rssi + lora_rssi_offset(data), 0, UINT8_MAX);
		return;
	}

	if (!in_fsk_mode(data, SX127X_EMUL_MODE_RX)) {
		return;
	}

	rssi = channel_rssi(data);
	val = (uint8_t)CLAMP(-2 * rssi, 0, UINT8_MAX);
	data->regs[REG_RSSIVALUE] = val;
	if (val <= data->regs[REG_RSSITHRESH]) {
		data->flags1 |= IRQ1_RSSI;
	}
}

static void rx_start_sync_search(struct sx127x_emul_data *data)
{
	data->rx_count = 0U;
	data->rx_sync_shift = 0U;
	if (sync_enabled(data)) {
		data->rx_state = RX_SYNC;
		return;
	}

	data->rx_state = RX_PAYLOAD;
	data->rx_len = 0U;
	data->rx_crc = crc_seed(data);
	data->rx_pn9 = PN9_SEED;
}

static void rx_restart(struct sx127x_emul_data *data)
{
	if (!in_fsk_mode(data, SX127X_EMUL_MODE_RX)) {
		return;
	}

	data->flags1 &= ~IRQ1_CLEARABLE;
	data->flags2 &= ~(IRQ2_PAYLOAD_READY | IRQ2_CRC_OK);
	if ((data->regs[REG_PREAMBLEDETECT] & PREAMBLEDETECT_ON) != 0U) {
		data->rx_state = RX_PREAMBLE;
		data->rx_count = 0U;
	} else {
		rx_start_sync_search(data);
	}

	update_rssi(data);
}

static void rx_payload_ready(struct sx127x_emul_data *data)
{
	data->flags2 |= IRQ2_PAYLOAD_READY;
	data->rx_state = RX_DONE;
}

/* Received CRC checked: deliver or drop the packet */
static void rx_crc_done(struct sx127x_emul_data *data)
{
	if (data->rx_crc_received == crc_final(data, data->rx_crc)) {
		data->flags2 |= IRQ2_CRC_OK;
		rx_payload_ready(data);
	} else if ((data->regs[REG_PACKETCONFIG1] & PACKETCONFIG1_CRC_KEEP) != 0U) {
		rx_payload_ready(data);
	} else {
		/* CrcAutoClear: the packet is dropped and the reception restarts */
		fifo_clear(data);
		rx_restart(data);
	}
}

/* Expected payload length, length byte included: 0 for unknown or unlimited */
static uint16_t rx_expected(const struct sx127x_emul_data *data)
{
	return packet_variable(data) ? data->rx_len : get_payload_length(data);
}

static void rx_check_length(struct sx127x_emul_data *data)
{
	uint16_t len = rx_expected(data);

	if (data->rx_state != RX_PAYLOAD || len == 0U || data->rx_count < len) {
		return;
	}

	if (crc_enabled(data)) {
		data->rx_state = RX_CRC;
		data->rx_count = 0U;
		data->rx_crc_received = 0U;
		return;
	}

	rx_payload_ready(data);
}

static bool rx_sync_matches(const struct sx127x_emul_data *data)
{
	uint8_t size = get_sync_size(data);
	uint64_t expected = 0U;
	uint64_t mask = (size == 8U) ? UINT64_MAX : (BIT64(8U * size) - 1U);

	if (data->rx_count < size) {
		return false;
	}

	for (uint8_t i = 0U; i < size; i++) {
		expected = (expected << 8) | data->regs[REG_SYNCVALUE1 + i];
	}

	return (data->rx_sync_shift & mask) == expected;
}

static void rx_payload_byte(struct sx127x_emul_data *data, uint8_t val)
{
	val = pn9_apply(data, &data->rx_pn9, val);
	if (packet_variable(data) && data->rx_count == 0U) {
		if (val > data->regs[REG_PAYLOADLENGTH]) {
			/* Longer than allowed: dropped */
			rx_restart(data);
			return;
		}

		data->rx_len = (uint16_t)val + 1U;
	}

	fifo_push(data, val);
	data->rx_crc = crc_update(data, data->rx_crc, val);
	data->rx_count++;
	rx_check_length(data);
}

static void rx_byte(struct sx127x_emul_data *data, uint8_t val)
{
	uint8_t detect_size;

	switch (data->rx_state) {
	case RX_PREAMBLE:
		if (val != 0xAAU && val != 0x55U) {
			data->rx_count = 0U;
			break;
		}

		data->rx_count++;
		detect_size = FIELD_GET(PREAMBLEDETECT_SIZE, data->regs[REG_PREAMBLEDETECT]) + 1U;
		if (data->rx_count >= detect_size) {
			data->flags1 |= IRQ1_PREAMBLE_DETECT;
			rx_start_sync_search(data);
		}
		break;
	case RX_SYNC:
		data->rx_sync_shift = (data->rx_sync_shift << 8) | val;
		if (data->rx_count < UINT8_MAX) {
			data->rx_count++;
		}

		if (rx_sync_matches(data)) {
			data->flags1 |= IRQ1_SYNC_MATCH;
			data->rx_count = 0U;
			data->rx_len = 0U;
			data->rx_crc = crc_seed(data);
			data->rx_pn9 = PN9_SEED;
			data->rx_state = RX_PAYLOAD;
		}
		break;
	case RX_PAYLOAD:
		rx_payload_byte(data, val);
		break;
	case RX_CRC:
		val = pn9_apply(data, &data->rx_pn9, val);
		data->rx_crc_received = (data->rx_crc_received << 8) | val;
		data->rx_count++;
		if (data->rx_count == 2U) {
			rx_crc_done(data);
		}
		break;
	default:
		break;
	}
}

static size_t chunks_free(const struct sx127x_emul_data *data)
{
	return SX127X_TX_CHUNK_COUNT - data->chunk_count;
}

static struct sx127x_emul_chunk *chunk_tail(struct sx127x_emul_data *data)
{
	if (data->chunk_count == 0U) {
		return NULL;
	}

	return &data->chunks[(data->chunk_head + data->chunk_count - 1U) % SX127X_TX_CHUNK_COUNT];
}

static struct sx127x_emul_chunk *chunk_new(struct sx127x_emul_data *data)
{
	struct sx127x_emul_chunk *chunk;

	if (chunks_free(data) == 0U) {
		return NULL;
	}

	chunk = &data->chunks[(data->chunk_head + data->chunk_count) % SX127X_TX_CHUNK_COUNT];
	data->chunk_count++;
	chunk->freq_hz = data->tx_freq_hz;
	chunk->bitrate = data->tx_bitrate;
	chunk->len = 0U;
	chunk->end = false;

	return chunk;
}

static void tx_emit(struct sx127x_emul_data *data, uint8_t val)
{
	struct sx127x_emul_chunk *chunk = chunk_tail(data);

	if (chunk == NULL || chunk->end || chunk->len == SX127X_TX_CHUNK_SIZE) {
		chunk = chunk_new(data);
		if (chunk == NULL) {
			/* Prevented by the batch cut in advance() */
			return;
		}
	}

	chunk->data[chunk->len] = val;
	chunk->len++;
}

static void tx_emit_end(struct sx127x_emul_data *data)
{
	struct sx127x_emul_chunk *chunk = chunk_tail(data);

	if (chunk == NULL || chunk->end) {
		chunk = chunk_new(data);
		if (chunk == NULL) {
			return;
		}
	}

	chunk->end = true;
}

static bool tx_running(const struct sx127x_emul_data *data)
{
	return data->tx_state == TX_PREAMBLE || data->tx_state == TX_SYNC ||
	       data->tx_state == TX_PAYLOAD || data->tx_state == TX_CRC;
}

static void tx_check_start(struct sx127x_emul_data *data)
{
	bool start;

	if (data->tx_state != TX_WAIT) {
		return;
	}

	if ((data->regs[REG_FIFOTHRESH] & FIFOTHRESH_TXSTART) != 0U) {
		start = data->fifo_count != 0U;
	} else {
		start = fifo_level(data);
	}

	if (start) {
		data->tx_state = TX_PREAMBLE;
		data->tx_count = 0U;
		data->tx_next_ns = data->now_ns + data->tx_byte_ns;
	}
}

static void tx_begin(struct sx127x_emul_data *data)
{
	data->tx_freq_hz = get_freq_hz(data);
	data->tx_bitrate = get_bitrate(data);
	data->tx_byte_ns = byte_duration_ns(data->tx_bitrate);
	data->tx_state = TX_WAIT;
	tx_check_start(data);
}

static void tx_stop(struct sx127x_emul_data *data)
{
	if (tx_running(data)) {
		tx_emit_end(data);
	}

	data->tx_state = TX_OFF;
	data->flags2 &= ~IRQ2_PACKET_SENT;
}

static void tx_packet_sent(struct sx127x_emul_data *data)
{
	data->flags2 |= IRQ2_PACKET_SENT;
	data->tx_state = TX_DONE;
	tx_emit_end(data);
}

/* Payload bytes of the packet being sent, length byte included: 0 for unlimited */
static uint16_t tx_expected(const struct sx127x_emul_data *data)
{
	return packet_variable(data) ? data->tx_len : get_payload_length(data);
}

static void tx_payload_slot(struct sx127x_emul_data *data)
{
	uint16_t len = tx_expected(data);
	uint8_t val;

	if (data->fifo_count == 0U) {
		/* FIFO flushed while transmitting in unlimited length mode */
		if (!packet_variable(data) && len == 0U) {
			tx_packet_sent(data);
		}

		/* On a FIFO underflow, nothing is sent in this slot */
		return;
	}

	val = fifo_pop(data);
	if (packet_variable(data) && data->tx_count == 0U) {
		data->tx_len = (uint16_t)val + 1U;
		len = data->tx_len;
	}

	data->tx_crc = crc_update(data, data->tx_crc, val);
	tx_emit(data, pn9_apply(data, &data->tx_pn9, val));
	data->tx_count++;

	if (len == 0U) {
		if (data->fifo_count == 0U) {
			tx_packet_sent(data);
		}
	} else if (data->tx_count >= len) {
		if (crc_enabled(data)) {
			data->tx_state = TX_CRC;
			data->tx_count = 0U;
			data->tx_crc = crc_final(data, data->tx_crc);
		} else {
			tx_packet_sent(data);
		}
	} else {
		/* More payload to come */
	}
}

/* Transmit the byte ending at tx_next_ns */
static void tx_slot(struct sx127x_emul_data *data)
{
	uint16_t preamble_len =
		((uint16_t)data->regs[REG_PREAMBLEMSB] << 8) | data->regs[REG_PREAMBLELSB];

	if (data->tx_state == TX_PREAMBLE && data->tx_count >= preamble_len) {
		data->tx_state = TX_SYNC;
		data->tx_count = 0U;
	}

	if (data->tx_state == TX_SYNC &&
	    (!sync_enabled(data) || data->tx_count >= get_sync_size(data))) {
		data->tx_state = TX_PAYLOAD;
		data->tx_count = 0U;
		data->tx_len = 0U;
		data->tx_crc = crc_seed(data);
		data->tx_pn9 = PN9_SEED;
	}

	switch (data->tx_state) {
	case TX_PREAMBLE:
		tx_emit(data,
			((data->regs[REG_SYNCCONFIG] & SYNCCONFIG_POLARITY) != 0U) ? 0x55U : 0xAAU);
		data->tx_count++;
		break;
	case TX_SYNC:
		tx_emit(data, data->regs[REG_SYNCVALUE1 + data->tx_count]);
		data->tx_count++;
		break;
	case TX_CRC:
		tx_emit(data, pn9_apply(data, &data->tx_pn9,
					(data->tx_count == 0U) ? (uint8_t)(data->tx_crc >> 8)
							       : (uint8_t)data->tx_crc));
		data->tx_count++;
		if (data->tx_count == 2U) {
			tx_packet_sent(data);
			return;
		}
		break;
	default:
		tx_payload_slot(data);
		if (data->tx_state == TX_DONE) {
			return;
		}
		break;
	}

	data->tx_next_ns += data->tx_byte_ns;
}

static bool carrier_demodulated(const struct sx127x_emul_data *data,
				const struct sx127x_emul_carrier *c)
{
	uint32_t bitrate = get_bitrate(data);
	uint32_t diff = (bitrate > c->bitrate) ? (bitrate - c->bitrate) : (c->bitrate - bitrate);

	return in_fsk_mode(data, SX127X_EMUL_MODE_RX) &&
	       freq_matches(c->freq_hz, get_freq_hz(data)) && diff <= c->bitrate / 50U;
}

static bool started_before(const struct sx127x_emul_carrier *a, const struct sx127x_emul_carrier *b)
{
	return (a->start_ns < b->start_ns) || (a->start_ns == b->start_ns && a < b);
}

/* End of the last byte queued on a carrier, or of the last one played when none is left */
static int64_t carrier_end_ns(const struct sx127x_emul_carrier *c)
{
	return c->next_ns + ((int64_t)c->count - 1) * c->byte_ns;
}

/*
 * Carrier the receiver stays on when other carriers on its channel overlap the byte of c
 * ending at c->next_ns: the one that started first. NULL if no carrier overlaps. A carrier
 * whose byte ending at the same time was played first still counts.
 */
static const struct sx127x_emul_carrier *collision_lock(const struct sx127x_emul_data *data,
							const struct sx127x_emul_carrier *c)
{
	const struct sx127x_emul_carrier *lock = NULL;
	uint32_t freq_hz = get_freq_hz(data);
	int64_t start_ns = c->next_ns - c->byte_ns;

	ARRAY_FOR_EACH_PTR(data->carriers, o) {
		if (o == c || !freq_matches(o->freq_hz, freq_hz) || o->start_ns >= c->next_ns ||
		    carrier_end_ns(o) <= start_ns) {
			continue;
		}

		if (lock == NULL || started_before(o, lock)) {
			lock = o;
		}
	}

	if (lock != NULL && started_before(c, lock)) {
		lock = c;
	}

	return lock;
}

/*
 * Receive the byte of a carrier ending at its next_ns. Overlapping carriers on the channel
 * collide: the receiver stays on the carrier that started first and gets noise instead of
 * its bytes, the bytes of the other carriers are lost.
 */
static void carrier_slot(struct sx127x_emul_data *data, struct sx127x_emul_carrier *c)
{
	uint8_t val = c->buf[c->head];
	bool demodulated = carrier_demodulated(data, c);
	const struct sx127x_emul_carrier *lock = NULL;

	if (demodulated) {
		lock = collision_lock(data, c);
	}

	c->head = (c->head + 1U) % SX127X_CARRIER_SIZE;
	c->count--;
	if (c->count == 0U) {
		c->hold_ns = c->next_ns + SX127X_CARRIER_HOLD * c->byte_ns;
	}
	c->next_ns += c->byte_ns;

	if (!demodulated) {
		return;
	}

	if (lock == NULL) {
		rx_byte(data, val);
	} else if (lock == c) {
		rx_byte(data, noise_byte(data));
	} else {
		/* Byte lost */
	}
}

static void lora_set_flags(struct sx127x_emul_data *data, uint8_t flags)
{
	data->lora_flags |= flags & ~lora_reg_get(data, REG_LR_IRQFLAGSMASK);
}

static void lora_to_standby(struct sx127x_emul_data *data)
{
	data->regs[REG_OPMODE] =
		(data->regs[REG_OPMODE] & ~OPMODE_MODE_MASK) | SX127X_EMUL_MODE_STANDBY;
	data->lora_rx_timeout_ns = INT64_MAX;
}

static void lora_tx_done(struct sx127x_emul_data *data)
{
	data->lora_tx_end_ns = INT64_MAX;
	lora_set_flags(data, LR_IRQ_TX_DONE);
	lora_to_standby(data);
}

/* Last moment the receiver may start listening and still lock on a packet */
static int64_t lora_lock_deadline(const struct sx127x_emul_lora_packet *p)
{
	uint16_t symbols = (p->params.preamble_len > LORA_LOCK_SYMBOLS)
				   ? p->params.preamble_len - LORA_LOCK_SYMBOLS
				   : 0U;

	return p->start_ns + symbols * lora_symbol_ns(&p->params);
}

/* Whether the receiver, as it is set now, gets the packet */
static bool lora_packet_matches(struct sx127x_emul_data *data,
				const struct sx127x_emul_lora_packet *p)
{
	struct sx127x_emul_lora_params rx;

	if (!in_lora_rx(data) || !freq_matches(p->freq_hz, rx_freq_hz(data)) ||
	    data->lora_rx_since_ns > lora_lock_deadline(p)) {
		return false;
	}

	lora_get_params(data, &rx, false);
	if (rx.spreading_factor != p->params.spreading_factor ||
	    rx.bandwidth_hz != p->params.bandwidth_hz || rx.sync_word != p->params.sync_word ||
	    rx.iq_inverted != p->params.iq_inverted ||
	    rx.implicit_header != p->params.implicit_header) {
		return false;
	}

	return !rx.implicit_header || lora_reg_get(data, REG_LR_PAYLOADLENGTH) == p->len;
}

static void lora_packet_end(struct sx127x_emul_data *data, struct sx127x_emul_lora_packet *p)
{
	uint8_t base = lora_reg_get(data, REG_LR_FIFORXBASEADDR);
	int32_t snr;
	int32_t pkt_rssi;
	uint8_t flags = LR_IRQ_RX_DONE;

	p->used = false;
	if (!lora_packet_matches(data, p)) {
		return;
	}

	for (uint16_t i = 0U; i < p->len; i++) {
		data->lora_fifo[(uint8_t)(base + i)] = p->collided ? noise_byte(data) : p->data[i];
	}

	snr = CLAMP((int32_t)p->rssi_dbm - data->noise_dbm, LORA_SNR_MIN_DB, LORA_SNR_MAX_DB);
	/*
	 * Inverse of the datasheet packet strength: PacketRssi scaled by 16/15 above the noise
	 * floor, with the SNR added below it
	 */
	pkt_rssi = (int32_t)p->rssi_dbm + lora_rssi_offset(data);
	pkt_rssi = (snr < 0) ? (pkt_rssi - snr) : (((pkt_rssi * 15) + 8) / 16);

	*lora_reg(data, REG_LR_FIFORXCURRENT) = base;
	*lora_reg(data, REG_LR_RXNBBYTES) = p->len;
	*lora_reg(data, REG_LR_PKTSNRVALUE) = (uint8_t)(int8_t)(snr * 4);
	*lora_reg(data, REG_LR_PKTRSSIVALUE) = (uint8_t)CLAMP(pkt_rssi, 0, UINT8_MAX);
	*lora_reg(data, REG_LR_HOPCHANNEL) = p->params.crc ? LR_HOPCHANNEL_CRC_ON : 0U;

	if (!p->params.implicit_header) {
		flags |= LR_IRQ_VALID_HEADER;
	}

	if (p->collided && p->params.crc) {
		flags |= LR_IRQ_CRC_ERROR;
	}

	lora_set_flags(data, flags);
	if (get_mode(data) == SX127X_EMUL_MODE_RX_SINGLE) {
		lora_to_standby(data);
	}
}

static void lora_rx_timeout(struct sx127x_emul_data *data)
{
	data->lora_rx_timeout_ns = INT64_MAX;

	/* A packet the receiver locked on stops the timer */
	ARRAY_FOR_EACH_PTR(data->lora_packets, p) {
		if (p->used && p->start_ns <= data->now_ns && lora_packet_matches(data, p)) {
			return;
		}
	}

	lora_set_flags(data, LR_IRQ_RX_TIMEOUT);
	lora_to_standby(data);
}

/* Earliest event due at or before limit */
static enum sx127x_event next_event(struct sx127x_emul_data *data, int64_t limit, int64_t *at,
				    void **obj)
{
	enum sx127x_event event = EVENT_NONE;
	int64_t next = INT64_MAX;

	if (tx_running(data) && data->tx_next_ns <= limit) {
		next = data->tx_next_ns;
		event = EVENT_TX_BYTE;
	}

	ARRAY_FOR_EACH_PTR(data->carriers, c) {
		if (c->count != 0U && c->next_ns <= limit && c->next_ns < next) {
			next = c->next_ns;
			event = EVENT_CARRIER_BYTE;
			*obj = c;
		}
	}

	if (data->lora_tx_end_ns <= limit && data->lora_tx_end_ns < next) {
		next = data->lora_tx_end_ns;
		event = EVENT_LORA_TX_DONE;
	}

	ARRAY_FOR_EACH_PTR(data->lora_packets, p) {
		if (p->used && p->end_ns <= limit && p->end_ns < next) {
			next = p->end_ns;
			event = EVENT_LORA_PACKET_END;
			*obj = p;
		}
	}

	if (data->lora_rx_timeout_ns <= limit && data->lora_rx_timeout_ns < next) {
		next = data->lora_rx_timeout_ns;
		event = EVENT_LORA_RX_TIMEOUT;
	}

	if (data->dclk_next_ns <= limit && data->dclk_next_ns < next) {
		next = data->dclk_next_ns;
		event = EVENT_DCLK;
	}

	*at = next;

	return event;
}

static bool events_due(struct sx127x_emul_data *data, int64_t now)
{
	int64_t at;
	void *obj = NULL;

	return next_event(data, now, &at, &obj) != EVENT_NONE;
}

/* Delay the events that are due, so they happen after the MCU reacted to a DIO change */
static void rebase(struct sx127x_emul_data *data, int64_t now)
{
	if (tx_running(data) && data->tx_next_ns <= now) {
		data->tx_next_ns = now + data->tx_byte_ns;
	}

	ARRAY_FOR_EACH_PTR(data->carriers, c) {
		if (c->count != 0U && c->next_ns <= now) {
			c->next_ns = now + c->byte_ns;
		}
	}

	if (data->lora_tx_end_ns <= now) {
		data->lora_tx_end_ns = now + 1;
	}

	ARRAY_FOR_EACH_PTR(data->lora_packets, p) {
		if (p->used && p->end_ns <= now) {
			p->end_ns = now + 1;
		}
	}

	if (data->lora_rx_timeout_ns <= now) {
		data->lora_rx_timeout_ns = now + 1;
	}

	if (data->dclk_next_ns <= now) {
		data->dclk_next_ns = now + dclk_half_ns(data);
	}
}

/* Play all events happening at or before now, in order */
static void advance(struct sx127x_emul_data *data, int64_t now)
{
	data->now_ns = now;

	while (true) {
		enum sx127x_event event;
		void *obj = NULL;
		int64_t at;
		uint8_t levels;
		uint8_t fifo_count;
		bool cut;

		event = next_event(data, now, &at, &obj);
		if (event == EVENT_NONE) {
			break;
		}

		if (event == EVENT_TX_BYTE && chunks_free(data) < 2U) {
			/* Let the TX callback consume the queued bytes first */
			rebase(data, now);
			break;
		}

		levels = get_dio_levels(data);
		fifo_count = data->fifo_count;
		switch (event) {
		case EVENT_TX_BYTE:
			tx_slot(data);
			break;
		case EVENT_CARRIER_BYTE:
			carrier_slot(data, obj);
			break;
		case EVENT_LORA_TX_DONE:
			lora_tx_done(data);
			break;
		case EVENT_LORA_PACKET_END:
			lora_packet_end(data, obj);
			break;
		case EVENT_DCLK:
			data->dclk = !data->dclk;
			data->dclk_next_ns += dclk_half_ns(data);
			break;
		default:
			lora_rx_timeout(data);
			break;
		}

		cut = ((levels ^ get_dio_levels(data)) & DIO_EVENT_MASK) != 0U;
		cut = cut ||
		      (data->fifo_count == SX127X_FIFO_SIZE && fifo_count < SX127X_FIFO_SIZE);
		cut = cut || chunks_free(data) < 2U;
		if (cut && events_due(data, now)) {
			rebase(data, now);
			break;
		}
	}

	update_rssi(data);
}

static void schedule(struct sx127x_emul_data *data)
{
	int64_t next;
	void *obj = NULL;

	(void)next_event(data, INT64_MAX - 1, &next, &obj);

	if (next == data->timer_deadline) {
		return;
	}

	data->timer_deadline = next;
	if (next == INT64_MAX) {
		k_timer_stop(&data->timer);
		return;
	}

#ifdef CONFIG_TIMEOUT_64BIT
	k_timer_start(&data->timer, K_TIMEOUT_ABS_TICKS(ns_to_ticks_ceil(next)), K_NO_WAIT);
#else
	k_timer_start(&data->timer, K_NSEC(MAX(next - data->now_ns, 0)), K_NO_WAIT);
#endif
}

/* Hand transmitted bytes and packets to the TX callbacks and update the DIO lines, unlocked */
static void flush(const struct emul *target)
{
	const struct sx127x_emul_cfg *cfg = target->cfg;
	struct sx127x_emul_data *data = target->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	if (data->flushing) {
		/* Called back from a callback below: let the outer call do the work */
		data->flush_again = true;
		k_spin_unlock(&data->lock, key);
		return;
	}

	data->flushing = true;
	do {
		uint8_t levels;
		uint8_t changed = 0U;

		data->flush_again = false;
		while (data->chunk_count != 0U) {
			struct sx127x_emul_chunk chunk = data->chunks[data->chunk_head];
			sx127x_emul_tx_cb_t cb = data->tx_cb;
			void *user_data = data->tx_cb_data;

			data->chunk_head = (data->chunk_head + 1U) % SX127X_TX_CHUNK_COUNT;
			data->chunk_count--;
			k_spin_unlock(&data->lock, key);
			if (cb != NULL) {
				cb(target, chunk.freq_hz, chunk.bitrate, chunk.data, chunk.len,
				   chunk.end, user_data);
			}
			key = k_spin_lock(&data->lock);
		}

		if (data->lora_tx_pending) {
			/* Only the flushing context uses lora_tx_flushed */
			struct sx127x_emul_lora_tx *tx = &data->lora_tx_flushed;
			sx127x_emul_lora_tx_cb_t cb = data->lora_tx_cb;
			void *user_data = data->lora_tx_cb_data;

			*tx = data->lora_tx;
			data->lora_tx_pending = false;
			k_spin_unlock(&data->lock, key);
			if (cb != NULL) {
				cb(target, tx->freq_hz, &tx->params, tx->data, tx->len, user_data);
			}
			key = k_spin_lock(&data->lock);
		}

		levels = get_dio_levels(data);
		for (uint8_t i = 0U; i < SX127X_DIO_COUNT; i++) {
			const struct gpio_dt_spec *dio = &cfg->dio[i];
			gpio_flags_t flags;

			if (dio->port == NULL) {
				continue;
			}

			/* gpio_emul only accepts levels on pins configured as inputs */
			if (gpio_emul_flags_get(dio->port, dio->pin, &flags) != 0 ||
			    (flags & GPIO_INPUT) == 0U) {
				data->pins_valid &= ~BIT(i);
				continue;
			}

			if ((data->pins_valid & BIT(i)) == 0U ||
			    ((data->pins_applied ^ levels) & BIT(i)) != 0U) {
				changed |= BIT(i);
			}
		}

		data->pins_valid |= changed;
		data->pins_applied = (data->pins_applied & ~changed) | (levels & changed);
		k_spin_unlock(&data->lock, key);

		for (uint8_t i = 0U; i < SX127X_DIO_COUNT; i++) {
			if ((changed & BIT(i)) != 0U) {
				(void)gpio_emul_input_set(cfg->dio[i].port, cfg->dio[i].pin,
							  ((levels & BIT(i)) != 0U) ? 1 : 0);
			}
		}

		key = k_spin_lock(&data->lock);
	} while (data->flush_again || data->chunk_count != 0U || data->lora_tx_pending);

	data->flushing = false;
	k_spin_unlock(&data->lock, key);
}

/* Start sending the LoRa packet in the FIFO */
static void lora_tx_begin(struct sx127x_emul_data *data)
{
	struct sx127x_emul_lora_tx *tx = &data->lora_tx;
	uint8_t base = lora_reg_get(data, REG_LR_FIFOTXBASEADDR);

	tx->freq_hz = get_freq_hz(data);
	tx->len = lora_reg_get(data, REG_LR_PAYLOADLENGTH);
	lora_get_params(data, &tx->params, true);
	for (uint16_t i = 0U; i < tx->len; i++) {
		tx->data[i] = data->lora_fifo[(uint8_t)(base + i)];
	}

	data->lora_tx_pending = true;
	data->lora_tx_end_ns =
		data->now_ns + MAX(sx127x_emul_lora_airtime_ns(&tx->params, tx->len), 1);
}

static void lora_rx_begin(struct sx127x_emul_data *data)
{
	struct sx127x_emul_lora_params params;
	uint16_t symbols;

	data->lora_rx_since_ns = data->now_ns;
	data->lora_rx_timeout_ns = INT64_MAX;
	if (get_mode(data) != SX127X_EMUL_MODE_RX_SINGLE) {
		return;
	}

	lora_get_params(data, &params, false);
	symbols = ((uint16_t)(lora_reg_get(data, REG_LR_MODEMCONFIG2) & LR_MODEMCONFIG2_TIMEOUT)
		   << 8) |
		  lora_reg_get(data, REG_LR_SYMBTIMEOUTLSB);
	if (lora_params_valid(&params)) {
		data->lora_rx_timeout_ns = data->now_ns + symbols * lora_symbol_ns(&params);
	}
}

static void set_opmode(struct sx127x_emul_data *data, uint8_t val)
{
	uint8_t old = data->regs[REG_OPMODE];
	bool old_fsk = (old & OPMODE_LONGRANGE) == 0U;
	uint8_t old_mode = old & OPMODE_MODE_MASK;

	/* The modem can only be changed in sleep mode, or when going to sleep */
	if (old_mode != SX127X_EMUL_MODE_SLEEP && (val & OPMODE_MODE_MASK) != 0U) {
		val = (val & ~OPMODE_LONGRANGE) | (old & OPMODE_LONGRANGE);
	}

	data->regs[REG_OPMODE] = val;
	if (((old ^ val) & (OPMODE_LONGRANGE | OPMODE_MODE_MASK)) == 0U) {
		return;
	}

	if (old_fsk && old_mode == SX127X_EMUL_MODE_TX) {
		tx_stop(data);
	}

	if (old_fsk && old_mode == SX127X_EMUL_MODE_RX) {
		data->rx_state = RX_OFF;
		data->flags1 &= ~IRQ1_CLEARABLE;
	}

	if (!old_fsk && old_mode == SX127X_EMUL_MODE_TX) {
		/* Aborted: no TxDone */
		data->lora_tx_end_ns = INT64_MAX;
	}

	data->lora_rx_timeout_ns = INT64_MAX;

	if (get_mode(data) == SX127X_EMUL_MODE_SLEEP) {
		/* The FIFO content is lost in sleep mode */
		fifo_clear(data);
	}

	if (in_fsk_mode(data, SX127X_EMUL_MODE_RX)) {
		rx_restart(data);
	} else if (in_fsk_mode(data, SX127X_EMUL_MODE_TX)) {
		tx_begin(data);
	} else if (is_lora(data) && get_mode(data) == SX127X_EMUL_MODE_TX) {
		lora_tx_begin(data);
	} else if (in_lora_rx(data)) {
		lora_rx_begin(data);
	} else {
		/* No activity in the other modes */
	}

	data->dclk = false;
	data->dclk_next_ns = dclk_running(data) ? data->now_ns + dclk_half_ns(data) : INT64_MAX;
	update_rssi(data);
}

static uint8_t lora_reg_read(struct sx127x_emul_data *data, uint8_t addr)
{
	uint8_t val;

	switch (addr) {
	case REG_FIFO: {
		uint8_t *ptr = lora_reg(data, REG_LR_FIFOADDRPTR);

		val = data->lora_fifo[*ptr];
		(*ptr)++;
		return val;
	}
	case REG_LR_RSSIWIDEBAND:
		/* Used as an entropy source */
		return noise_byte(data);
	case REG_LR_IRQFLAGS:
		return data->lora_flags;
	case REG_LR_RSSIVALUE:
		update_rssi(data);
		return lora_reg_get(data, addr);
	default:
		break;
	}

	if (addr >= REG_MODEM_FIRST && addr <= REG_MODEM_LAST) {
		return lora_reg_get(data, addr);
	}

	return data->regs[addr];
}

static uint8_t reg_read(struct sx127x_emul_data *data, uint8_t addr)
{
	uint8_t val;

	if (is_lora(data)) {
		return lora_reg_read(data, addr);
	}

	switch (addr) {
	case REG_FIFO:
		val = fifo_pop(data);
		if (data->fifo_count == 0U && (data->flags2 & IRQ2_PAYLOAD_READY) != 0U) {
			data->flags2 &= ~(IRQ2_PAYLOAD_READY | IRQ2_CRC_OK);
			if ((data->regs[REG_SYNCCONFIG] & SYNCCONFIG_AUTORESTART) != 0U) {
				rx_restart(data);
			}
		}
		return val;
	case REG_RSSIVALUE:
		update_rssi(data);
		return data->regs[REG_RSSIVALUE];
	case REG_IRQFLAGS1:
		return get_irq_flags1(data);
	case REG_IRQFLAGS2:
		return get_irq_flags2(data);
	default:
		return data->regs[addr];
	}
}

static void lora_reg_write(struct sx127x_emul_data *data, uint8_t addr, uint8_t val)
{
	switch (addr) {
	case REG_FIFO: {
		uint8_t *ptr = lora_reg(data, REG_LR_FIFOADDRPTR);

		data->lora_fifo[*ptr] = val;
		(*ptr)++;
		break;
	}
	case REG_LR_IRQFLAGS:
		data->lora_flags &= ~val;
		break;
	case REG_LR_FIFORXCURRENT:
	case REG_LR_RXNBBYTES:
	case REG_LR_PKTSNRVALUE:
	case REG_LR_PKTRSSIVALUE:
	case REG_LR_RSSIVALUE:
	case REG_LR_HOPCHANNEL:
	case REG_VERSION:
		/* Read-only */
		break;
	default:
		if (addr >= REG_MODEM_FIRST && addr <= REG_MODEM_LAST) {
			*lora_reg(data, addr) = val;
		} else {
			data->regs[addr] = val;
		}
		break;
	}
}

static void reg_write(struct sx127x_emul_data *data, uint8_t addr, uint8_t val)
{
	if (addr == REG_OPMODE) {
		set_opmode(data, val);
		return;
	}

	if (is_lora(data)) {
		lora_reg_write(data, addr, val);
		return;
	}

	switch (addr) {
	case REG_FIFO:
		fifo_push(data, val);
		tx_check_start(data);
		break;
	case REG_RXCONFIG:
		/* The restart bits trigger an action and read back as 0 */
		data->regs[addr] = val & ~RXCONFIG_RESTART_MASK;
		if ((val & RXCONFIG_RESTART_MASK) != 0U) {
			rx_restart(data);
		}
		break;
	case REG_PACKETCONFIG2:
	case REG_PAYLOADLENGTH:
		/*
		 * A packet being received is checked against the new length from its next byte
		 * on: the datasheet does not tell whether the chip ends it right away.
		 */
		data->regs[addr] = val;
		break;
	case REG_FIFOTHRESH:
		data->regs[addr] = val;
		tx_check_start(data);
		break;
	case REG_IMAGECAL:
		/* Calibration completes instantly */
		data->regs[addr] = val & ~(IMAGECAL_START | IMAGECAL_RUNNING | IMAGECAL_TEMPCHANGE);
		break;
	case REG_IRQFLAGS1:
		data->flags1 &= ~(val & IRQ1_CLEARABLE);
		break;
	case REG_IRQFLAGS2:
		if ((val & IRQ2_FIFO_OVERRUN) != 0U) {
			fifo_clear(data);
		}
		break;
	case REG_RSSIVALUE:
	case REG_TEMP:
	case REG_VERSION:
		/* Read-only */
		break;
	default:
		data->regs[addr] = val;
		break;
	}
}

static uint8_t *spi_buf_set_byte(const struct spi_buf_set *set, size_t idx)
{
	if (set == NULL || set->buffers == NULL) {
		return NULL;
	}

	for (size_t i = 0U; i < set->count; i++) {
		const struct spi_buf *buf = &set->buffers[i];

		if (idx < buf->len) {
			return (buf->buf == NULL) ? NULL : (uint8_t *)buf->buf + idx;
		}

		idx -= buf->len;
	}

	return NULL;
}

static size_t spi_buf_set_len(const struct spi_buf_set *set)
{
	size_t len = 0U;

	if (set == NULL || set->buffers == NULL) {
		return 0U;
	}

	for (size_t i = 0U; i < set->count; i++) {
		len += set->buffers[i].len;
	}

	return len;
}

static void lock_and_advance(struct sx127x_emul_data *data, k_spinlock_key_t *key)
{
	*key = k_spin_lock(&data->lock);
	advance(data, sx127x_now_ns());
}

static void schedule_and_unlock(struct sx127x_emul_data *data, k_spinlock_key_t key)
{
	schedule(data);
	k_spin_unlock(&data->lock, key);
}

static int sx127x_emul_io(const struct emul *target, const struct spi_config *config,
			  const struct spi_buf_set *tx_bufs, const struct spi_buf_set *rx_bufs)
{
	struct sx127x_emul_data *data = target->data;
	size_t len = MAX(spi_buf_set_len(tx_bufs), spi_buf_set_len(rx_bufs));
	k_spinlock_key_t key;
	uint8_t *tx;
	uint8_t *rx;
	uint8_t addr;
	bool write;

	ARG_UNUSED(config);

	if (len == 0U) {
		return 0;
	}

	/* Let the MCU see what happened on air up to now before the access */
	lock_and_advance(data, &key);
	schedule_and_unlock(data, key);
	flush(target);

	key = k_spin_lock(&data->lock);
	tx = spi_buf_set_byte(tx_bufs, 0U);
	rx = spi_buf_set_byte(rx_bufs, 0U);
	addr = (tx != NULL) ? *tx : 0U;
	write = (addr & BIT(7)) != 0U;
	addr &= (uint8_t)(SX127X_REG_COUNT - 1U);
	if (rx != NULL) {
		*rx = 0U;
	}

	for (size_t i = 1U; i < len; i++) {
		tx = spi_buf_set_byte(tx_bufs, i);
		rx = spi_buf_set_byte(rx_bufs, i);
		if (write) {
			data->write_counts[addr]++;
			reg_write(data, addr, (tx != NULL) ? *tx : 0U);
			if (rx != NULL) {
				*rx = 0U;
			}
		} else {
			uint8_t val = reg_read(data, addr);

			if (rx != NULL) {
				*rx = val;
			}
		}

		/* Bursts on the FIFO address keep accessing the FIFO */
		if (addr != REG_FIFO) {
			addr = (addr + 1U) & (uint8_t)(SX127X_REG_COUNT - 1U);
		}
	}

	schedule_and_unlock(data, key);
	flush(target);

	return 0;
}

static void sx127x_emul_timer_expiry(struct k_timer *timer)
{
	struct sx127x_emul_data *data = CONTAINER_OF(timer, struct sx127x_emul_data, timer);
	k_spinlock_key_t key;

	lock_and_advance(data, &key);
	data->timer_deadline = INT64_MAX;
	schedule_and_unlock(data, key);
	flush(data->target);
}

void sx127x_emul_set_tx_callback(const struct emul *target, sx127x_emul_tx_cb_t cb, void *user_data)
{
	struct sx127x_emul_data *data = target->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	data->tx_cb = cb;
	data->tx_cb_data = user_data;
	k_spin_unlock(&data->lock, key);
}

void sx127x_emul_set_lora_tx_callback(const struct emul *target, sx127x_emul_lora_tx_cb_t cb,
				      void *user_data)
{
	struct sx127x_emul_data *data = target->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	data->lora_tx_cb = cb;
	data->lora_tx_cb_data = user_data;
	k_spin_unlock(&data->lock, key);
}

static struct sx127x_emul_carrier *carrier_get(struct sx127x_emul_data *data, uint32_t source,
					       uint32_t freq_hz, uint32_t bitrate)
{
	struct sx127x_emul_carrier *idle = NULL;

	/* Bytes of the same source, frequency and bit rate continue the stream being played */
	ARRAY_FOR_EACH_PTR(data->carriers, c) {
		if (carrier_present(c, data->now_ns) && c->source == source &&
		    c->freq_hz == freq_hz && c->bitrate == bitrate) {
			if (c->count == 0U) {
				c->head = 0U;
				c->next_ns = data->now_ns + c->byte_ns;
			}
			return c;
		}

		/* Prefer a carrier that is gone to one that is still present */
		if (c->count == 0U && (idle == NULL || !carrier_present(c, data->now_ns))) {
			idle = c;
		}
	}

	if (idle != NULL) {
		idle->head = 0U;
		idle->source = source;
		idle->freq_hz = freq_hz;
		idle->bitrate = bitrate;
		idle->byte_ns = byte_duration_ns(bitrate);
		idle->start_ns = data->now_ns;
		idle->next_ns = data->now_ns + idle->byte_ns;
	}

	return idle;
}

int sx127x_emul_air_receive(const struct emul *target, uint32_t source, uint32_t freq_hz,
			    uint32_t bitrate, const uint8_t *buf, size_t len, int16_t rssi_dbm)
{
	struct sx127x_emul_data *data = target->data;
	struct sx127x_emul_carrier *carrier;
	k_spinlock_key_t key;
	size_t queued;
	int ret = 0;

	if (bitrate == 0U) {
		return -EINVAL;
	}

	if (len == 0U) {
		return 0;
	}

	lock_and_advance(data, &key);

	carrier = carrier_get(data, source, freq_hz, bitrate);
	if (carrier == NULL) {
		ret = -ENOMEM;
		queued = 0U;
	} else {
		queued = MIN(len, SX127X_CARRIER_SIZE - carrier->count);
		for (size_t i = 0U; i < queued; i++) {
			size_t pos = (carrier->head + carrier->count) % SX127X_CARRIER_SIZE;

			carrier->buf[pos] = buf[i];
			carrier->count++;
		}

		carrier->rssi_dbm = rssi_dbm;
		if (queued < len) {
			ret = -ENOSPC;
		}
	}

	update_rssi(data);
	schedule_and_unlock(data, key);
	flush(target);

	if (ret != 0) {
		LOG_WRN_RATELIMIT("Dropped %zu bytes on air at %u Hz", len - queued, freq_hz);
	}

	return ret;
}

int sx127x_emul_air_receive_lora(const struct emul *target, uint32_t source, uint32_t freq_hz,
				 const struct sx127x_emul_lora_params *params, const uint8_t *buf,
				 size_t len, int16_t rssi_dbm)
{
	struct sx127x_emul_data *data = target->data;
	struct sx127x_emul_lora_packet *packet = NULL;
	int64_t airtime = sx127x_emul_lora_airtime_ns(params, len);
	k_spinlock_key_t key;

	if (airtime == 0 || len > SX127X_LORA_MAX_LEN) {
		return -EINVAL;
	}

	lock_and_advance(data, &key);

	ARRAY_FOR_EACH_PTR(data->lora_packets, p) {
		if (!p->used) {
			packet = p;
			break;
		}
	}

	if (packet != NULL) {
		packet->params = *params;
		packet->source = source;
		packet->freq_hz = freq_hz;
		packet->rssi_dbm = rssi_dbm;
		packet->len = (uint8_t)len;
		packet->start_ns = data->now_ns;
		packet->end_ns = data->now_ns + airtime;
		packet->collided = false;
		memcpy(packet->data, buf, len);

		/* Packets of the same spreading factor on the channel collide */
		ARRAY_FOR_EACH_PTR(data->lora_packets, p) {
			if (p->used && freq_matches(p->freq_hz, freq_hz) &&
			    p->params.spreading_factor == params->spreading_factor) {
				p->collided = true;
				packet->collided = true;
			}
		}

		packet->used = true;
	}

	update_rssi(data);
	schedule_and_unlock(data, key);
	flush(target);

	if (packet == NULL) {
		LOG_WRN_RATELIMIT("Dropped LoRa packet on air at %u Hz", freq_hz);
		return -ENOMEM;
	}

	return 0;
}

void sx127x_emul_set_noise_floor(const struct emul *target, int16_t dbm)
{
	struct sx127x_emul_data *data = target->data;
	k_spinlock_key_t key;

	lock_and_advance(data, &key);
	data->noise_dbm = dbm;
	update_rssi(data);
	schedule_and_unlock(data, key);
	flush(target);
}

static void reset_locked(struct sx127x_emul_data *data)
{
	if (tx_running(data)) {
		tx_emit_end(data);
	}

	memcpy(data->regs, sx127x_reset_regs, sizeof(data->regs));
	memcpy(data->lora_regs, sx127x_reset_lora_regs, sizeof(data->lora_regs));
	memset(data->lora_fifo, 0, sizeof(data->lora_fifo));
	data->fifo_head = 0U;
	data->fifo_count = 0U;
	data->fifo_level = false;
	data->flags1 = 0U;
	data->flags2 = 0U;
	data->lora_flags = 0U;
	data->rx_state = RX_OFF;
	data->rx_count = 0U;
	data->rx_sync_shift = 0U;
	data->tx_state = TX_OFF;
	data->tx_count = 0U;
	data->lora_tx_end_ns = INT64_MAX;
	data->lora_rx_timeout_ns = INT64_MAX;
	data->lora_rx_since_ns = 0;
	data->dclk = false;
	data->dclk_next_ns = INT64_MAX;
}

void sx127x_emul_reset(const struct emul *target)
{
	struct sx127x_emul_data *data = target->data;
	k_spinlock_key_t key;

	lock_and_advance(data, &key);
	reset_locked(data);
	schedule_and_unlock(data, key);
	flush(target);
}

uint8_t sx127x_emul_reg_peek(const struct emul *target, uint8_t addr)
{
	struct sx127x_emul_data *data = target->data;
	k_spinlock_key_t key;
	uint8_t val;

	addr &= (uint8_t)(SX127X_REG_COUNT - 1U);
	lock_and_advance(data, &key);
	if (addr == REG_FIFO) {
		if (is_lora(data)) {
			val = data->lora_fifo[*lora_reg(data, REG_LR_FIFOADDRPTR)];
		} else {
			val = (data->fifo_count != 0U) ? data->fifo[data->fifo_head] : 0U;
		}
	} else if (is_lora(data) && addr == REG_LR_IRQFLAGS) {
		val = data->lora_flags;
	} else if (is_lora(data) && addr >= REG_MODEM_FIRST && addr <= REG_MODEM_LAST) {
		val = *lora_reg(data, addr);
	} else if (!is_lora(data) && addr == REG_IRQFLAGS1) {
		val = get_irq_flags1(data);
	} else if (!is_lora(data) && addr == REG_IRQFLAGS2) {
		val = get_irq_flags2(data);
	} else {
		val = data->regs[addr];
	}

	schedule_and_unlock(data, key);
	flush(target);

	return val;
}

void sx127x_emul_reg_poke(const struct emul *target, uint8_t addr, uint8_t val)
{
	struct sx127x_emul_data *data = target->data;
	k_spinlock_key_t key;

	addr &= (uint8_t)(SX127X_REG_COUNT - 1U);
	lock_and_advance(data, &key);
	if (addr == REG_FIFO) {
		fifo_push(data, val);
	} else if (is_lora(data) && addr == REG_LR_IRQFLAGS) {
		/* Computed */
	} else if (is_lora(data) && addr >= REG_MODEM_FIRST && addr <= REG_MODEM_LAST) {
		*lora_reg(data, addr) = val;
	} else if (addr != REG_IRQFLAGS1 && addr != REG_IRQFLAGS2 && addr != REG_VERSION) {
		data->regs[addr] = val;
	} else {
		/* Computed or read-only */
	}

	schedule_and_unlock(data, key);
	flush(target);
}

void sx127x_emul_clear_write_counts(const struct emul *target)
{
	struct sx127x_emul_data *data = target->data;

	K_SPINLOCK(&data->lock) {
		memset(data->write_counts, 0, sizeof(data->write_counts));
	}
}

uint32_t sx127x_emul_get_write_count(const struct emul *target, uint8_t addr)
{
	struct sx127x_emul_data *data = target->data;
	uint32_t count = 0U;

	K_SPINLOCK(&data->lock) {
		count = data->write_counts[addr & (uint8_t)(SX127X_REG_COUNT - 1U)];
	}

	return count;
}

uint8_t sx127x_emul_get_mode(const struct emul *target)
{
	struct sx127x_emul_data *data = target->data;
	k_spinlock_key_t key;
	uint8_t mode;

	/* The LoRa modem changes mode by itself when a packet is done */
	lock_and_advance(data, &key);
	mode = get_mode(data);
	schedule_and_unlock(data, key);
	flush(target);

	return mode;
}

bool sx127x_emul_is_lora(const struct emul *target)
{
	struct sx127x_emul_data *data = target->data;

	return is_lora(data);
}

size_t sx127x_emul_get_fifo_count(const struct emul *target)
{
	struct sx127x_emul_data *data = target->data;
	k_spinlock_key_t key;
	size_t count;

	lock_and_advance(data, &key);
	count = data->fifo_count;
	schedule_and_unlock(data, key);
	flush(target);

	return count;
}

static int sx127x_emul_init(const struct emul *target, const struct device *parent)
{
	struct sx127x_emul_data *data = target->data;

	ARG_UNUSED(parent);

	data->target = target;
	data->noise_dbm = SX127X_NOISE_FLOOR_DBM;
	data->rng = 0x2545F491U;
	data->timer_deadline = INT64_MAX;
	k_timer_init(&data->timer, sx127x_emul_timer_expiry, NULL);
	reset_locked(data);

	return 0;
}

static const struct spi_emul_api sx127x_emul_spi_api = {
	.io = sx127x_emul_io,
};

#define SX127X_EMUL_DIO_CHECK(node_id, prop, idx)                                                  \
	BUILD_ASSERT(                                                                              \
		DT_NODE_HAS_COMPAT(DT_GPIO_CTLR_BY_IDX(node_id, prop, idx), zephyr_gpio_emul),     \
		"SX127x emulator DIO lines must be on a zephyr,gpio-emul controller");

#define SX127X_EMUL_DIO(node_id, prop, idx) GPIO_DT_SPEC_GET_BY_IDX(node_id, prop, idx),

/*
 * The SPI emulator controller links every child node to a device. Unless the native driver
 * provides it, as for software that accesses the chip through the SPI bus on its own, the
 * device is an empty one.
 */
#ifdef CONFIG_LORA_SX127X_NATIVE
#define SX127X_EMUL_DEVICE(n)
#else
#define SX127X_EMUL_DEVICE(n)                                                                      \
	DEVICE_DT_INST_DEFINE(n, NULL, NULL, NULL, NULL, POST_KERNEL,                              \
			      CONFIG_KERNEL_INIT_PRIORITY_DEVICE, NULL);
#endif

#define SX127X_EMUL_DEFINE(n)                                                                      \
	SX127X_EMUL_DEVICE(n)                                                                      \
	BUILD_ASSERT(DT_INST_ON_BUS(n, spi), "SX127x emulator must be on a SPI bus");              \
	BUILD_ASSERT(DT_INST_PROP_LEN(n, dio_gpios) <= SX127X_DIO_COUNT,                           \
		     "SX127x has at most 6 DIO lines");                                            \
	DT_INST_FOREACH_PROP_ELEM(n, dio_gpios, SX127X_EMUL_DIO_CHECK)                             \
	static const struct sx127x_emul_cfg sx127x_emul_cfg_##n = {                                \
		.dio = {DT_INST_FOREACH_PROP_ELEM(n, dio_gpios, SX127X_EMUL_DIO)},                 \
	};                                                                                         \
	static struct sx127x_emul_data sx127x_emul_data_##n;                                       \
	EMUL_DT_INST_DEFINE(n, sx127x_emul_init, &sx127x_emul_data_##n, &sx127x_emul_cfg_##n,      \
			    &sx127x_emul_spi_api, NULL)

DT_INST_FOREACH_STATUS_OKAY(SX127X_EMUL_DEFINE)
