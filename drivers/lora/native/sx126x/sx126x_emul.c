/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * Command level emulator of the Semtech SX1262: the GFSK modem byte by byte, and the LoRa modem
 * packet by packet.
 *
 * Time is evaluated lazily: every access (SPI transfer, back-end call, timer expiry) first plays
 * all events whose time has passed, in order and each at its own time, so the buffer, its
 * pointers and the interrupt status are byte accurate whatever the kernel tick. A timer wakes
 * the emulator for the next event so BUSY and DIO1 change without an access.
 *
 * The register and command definitions are the emulator's own, to not share a mistake with the
 * driver it tests.
 */

#define DT_DRV_COMPAT semtech_sx1262

#include <errno.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/emul.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/gpio/gpio_emul.h>
#include <zephyr/drivers/lora/sx126x_emul.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/drivers/spi_emul.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(sx126x_emul, CONFIG_LORA_SX126X_EMUL_LOG_LEVEL);

#define SX126X_XTAL_HZ         32000000ULL
#define SX126X_FREQ_TOLERANCE  5000U
#define SX126X_NOISE_FLOOR_DBM (-120)
#define SX126X_REG_SPACE       0x1000U
#define SX126X_BUFFER_SIZE     256U
/* The longest transfer: ReadBuffer of the whole buffer */
#define SX126X_SPI_SIZE        (SX126X_BUFFER_SIZE + 3U)

/* Over-the-air carriers that can be received at the same time */
#define SX126X_CARRIER_COUNT  4U
/* Bytes queued per carrier */
#define SX126X_CARRIER_SIZE   1024U
/*
 * Byte times a carrier stays present after its last byte, for the RSSI, and ticks at least: another
 * emulator gives the bytes it sends on ticks, which can be further apart than the bytes on air
 */
#define SX126X_CARRIER_HOLD       2
#define SX126X_CARRIER_HOLD_TICKS 2
/* Transmitted bytes waiting to be handed to the TX callback */
#define SX126X_TX_CHUNK_COUNT 8U
#define SX126X_TX_CHUNK_SIZE  64U

/* LoRa packets that can be on air at the same time */
#define SX126X_LORA_PACKET_COUNT 4U
#define SX126X_LORA_MAX_LEN      255U

/* Commands */
#define CMD_RESET_STATS          0x00U
#define CMD_CLR_IRQ_STATUS       0x02U
#define CMD_CLR_DEVICE_ERRORS    0x07U
#define CMD_SET_DIO_IRQ_PARAMS   0x08U
#define CMD_WRITE_REGISTER       0x0DU
#define CMD_WRITE_BUFFER         0x0EU
#define CMD_GET_STATS            0x10U
#define CMD_GET_PACKET_TYPE      0x11U
#define CMD_GET_IRQ_STATUS       0x12U
#define CMD_GET_RX_BUFFER_STATUS 0x13U
#define CMD_GET_PACKET_STATUS    0x14U
#define CMD_GET_RSSI_INST        0x15U
#define CMD_GET_DEVICE_ERRORS    0x17U
#define CMD_READ_REGISTER        0x1DU
#define CMD_READ_BUFFER          0x1EU
#define CMD_SET_STANDBY          0x80U
#define CMD_SET_RX               0x82U
#define CMD_SET_TX               0x83U
#define CMD_SET_SLEEP            0x84U
#define CMD_SET_RF_FREQUENCY     0x86U
#define CMD_SET_CAD_PARAMS       0x88U
#define CMD_CALIBRATE            0x89U
#define CMD_SET_PACKET_TYPE      0x8AU
#define CMD_SET_MODULATION       0x8BU
#define CMD_SET_PACKET_PARAMS    0x8CU
#define CMD_SET_TX_PARAMS        0x8EU
#define CMD_SET_BUFFER_BASE      0x8FU
#define CMD_SET_FALLBACK_MODE    0x93U
#define CMD_SET_RX_DUTY_CYCLE    0x94U
#define CMD_SET_PA_CONFIG        0x95U
#define CMD_SET_REGULATOR_MODE   0x96U
#define CMD_SET_DIO3_AS_TCXO     0x97U
#define CMD_CALIBRATE_IMAGE      0x98U
#define CMD_SET_DIO2_AS_SWITCH   0x9DU
#define CMD_STOP_TIMER_PREAMBLE  0x9FU
#define CMD_SET_LORA_SYMB_NUM    0xA0U
#define CMD_GET_STATUS           0xC0U
#define CMD_SET_FS               0xC1U
#define CMD_SET_TX_CW            0xD1U
#define CMD_SET_TX_PREAMBLE      0xD2U

/* Registers */
#define REG_RETENTION_LIST 0x029FU
#define REG_PKT_CTRL1A     0x06B4U
#define REG_PKT_CTRL1      0x06B8U
#define REG_WHITENING_LSB  0x06B9U
#define REG_PAYLOAD_LEN    0x06BBU
#define REG_CRC_INIT       0x06BCU
#define REG_CRC_POLY       0x06BEU
#define REG_SYNC_WORD      0x06C0U
#define REG_LORA_SYNC_WORD 0x0740U
#define REG_ANALOG_FIRST   0x0800U
#define REG_TX_ADDR_PTR    0x0802U
#define REG_RX_ADDR_PTR    0x0803U
#define REG_OCP            0x08E7U

/* Register fields */
#define PKT_CTRL1A_DETECT       GENMASK(2, 0)
#define PKT_CTRL1_INFINITE_SEQ  BIT(1)
#define PKT_CTRL1_WHITENING_MSB BIT(0)
#define RETENTION_MAX           4U
#define OCP_SX1262              0x38U

/* Command parameters */
#define PACKET_TYPE_GFSK      0x00U
#define PACKET_TYPE_LORA      0x01U
#define STANDBY_XOSC          0x01U
#define SLEEP_WARM_START      BIT(2)
#define FALLBACK_STDBY_RC     0x20U
#define FALLBACK_STDBY_XOSC   0x30U
#define FALLBACK_FS           0x40U
#define GFSK_DETECT_ON        BIT(2)
#define GFSK_DETECT_SIZE      GENMASK(1, 0)
#define GFSK_CRC_OFF          BIT(0)
#define GFSK_CRC_2_BYTES      BIT(1)
#define GFSK_CRC_INVERTED     BIT(2)
#define TIMEOUT_NONE          0x000000U
#define TIMEOUT_RX_CONTINUOUS 0xFFFFFFU
/* Unit of the timeouts */
#define TIMEOUT_STEP_NS       15625

#define IRQ_TX_DONE           BIT(0)
#define IRQ_RX_DONE           BIT(1)
#define IRQ_PREAMBLE_DETECTED BIT(2)
#define IRQ_SYNC_WORD_VALID   BIT(3)
#define IRQ_HEADER_VALID      BIT(4)
#define IRQ_CRC_ERR           BIT(6)
#define IRQ_TIMEOUT           BIT(9)

#define DEVICE_ERROR_XOSC_START BIT(5)

#define STATUS_CHIP_MODE      GENMASK(6, 4)
#define STATUS_CMD            GENMASK(3, 1)
#define CMD_STATUS_DATA_READY 2U
#define CMD_STATUS_TIMEOUT    3U
#define CMD_STATUS_ERROR      4U
#define CMD_STATUS_TX_DONE    6U

#define RX_STATUS_PACKET_RECEIVED BIT(1)
#define RX_STATUS_CRC_ERROR       BIT(4)

/* Durations of the mode changes, from the data sheet: typical values */
#define SWITCH_COLD_START_NS 3500000
#define SWITCH_WARM_START_NS 340000
#define SWITCH_RC_TO_XOSC_NS 31000
#define SWITCH_RC_TO_FS_NS   50000
#define SWITCH_RC_TO_RX_NS   83000
#define SWITCH_RC_TO_TX_NS   126000
#define SWITCH_XOSC_TO_FS_NS 40000
#define SWITCH_XOSC_TO_RX_NS 62000
#define SWITCH_XOSC_TO_TX_NS 105000
#define SWITCH_FS_TO_RX_NS   41000
#define SWITCH_FS_TO_TX_NS   76000
#define SWITCH_RX_TO_FS_NS   15000
#define SWITCH_RX_TO_TX_NS   92000
/* All blocks: the data sheet gives no time for some of them, nor for an image calibration */
#define CALIBRATION_NS       3500000
/*
 * In GFSK reception, the RSSI is the lowest value there is until this long after SetRx in standby
 * on the crystal, plus this many periods of the receiver bandwidth: measured on an STM32WLE5. In
 * LoRa reception, it is until that many periods after the start.
 */
#define RSSI_START_NS           150000
#define RSSI_START_PERIODS      11ULL
#define RSSI_LORA_START_PERIODS 128ULL
/* Range of the signal-to-noise ratio of a LoRa packet */
#define LORA_SNR_MAX_DB         10
#define LORA_SNR_MIN_DB         (-20)
/* Preamble symbols a LoRa receiver needs to lock on a packet */
#define LORA_LOCK_SYMBOLS       4U
/* Symbols of the header of a LoRa packet, with the start of the payload they carry */
#define LORA_HEADER_SYMBOLS     8
/* NSS must stay high after SetSleep, and low to leave sleep mode */
#define SLEEP_ENTRY_NS       500000
#define WAKE_NSS_LOW_NS      20000

enum sx126x_rx_state {
	RX_OFF,
	RX_PREAMBLE,
	RX_SYNC,
	RX_LENGTH,
	RX_PAYLOAD,
	RX_CRC,
};

enum sx126x_tx_state {
	TX_OFF,
	TX_PREAMBLE,
	TX_SYNC,
	TX_LENGTH,
	TX_PAYLOAD,
	TX_CRC,
	/* On air without bytes to give to the TX callback: continuous wave, LoRa */
	TX_CARRIER,
};

enum sx126x_event {
	EVENT_NONE,
	EVENT_BUSY_END,
	EVENT_TX_BYTE,
	EVENT_CARRIER_BYTE,
	EVENT_NOISE_BYTE,
	EVENT_LORA_TX_START,
	EVENT_LORA_TX_DONE,
	EVENT_LORA_PACKET_END,
	EVENT_LORA_SYMB_TIMEOUT,
	EVENT_TIMEOUT,
};

struct sx126x_emul_carrier {
	uint8_t buf[SX126X_CARRIER_SIZE];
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

struct sx126x_emul_chunk {
	uint32_t freq_hz;
	uint32_t bitrate;
	uint8_t len;
	bool end;
	uint8_t data[SX126X_TX_CHUNK_SIZE];
};

struct sx126x_emul_gfsk {
	uint32_t bitrate;
	uint32_t bandwidth_hz;
	uint16_t preamble_len;
	uint8_t sync_len;
	bool variable;
	uint8_t crc_type;
	bool whitening;
	/* Longest packet accepted in reception with variable length */
	uint8_t max_len;
};

struct sx126x_emul_lora_packet {
	struct sx127x_emul_lora_params params;
	uint32_t source;
	uint32_t freq_hz;
	int16_t rssi_dbm;
	bool used;
	bool collided;
	uint8_t len;
	int64_t start_ns;
	int64_t end_ns;
	uint8_t data[SX126X_LORA_MAX_LEN];
};

struct sx126x_emul_lora_tx {
	struct sx127x_emul_lora_params params;
	uint32_t freq_hz;
	uint8_t len;
	uint8_t data[SX126X_LORA_MAX_LEN];
};

/* What a reset sets to 0 */
struct sx126x_emul_chip {
	uint8_t mode;
	/* BUSY is high until then, INT64_MIN when it is low */
	int64_t busy_until_ns;
	/* BUSY is high because the chip starts */
	bool starting;
	bool cold_start;
	int64_t sleep_ns;

	uint8_t packet_type;
	bool modulation_set;
	bool packet_set;
	uint32_t freq_hz;
	uint32_t ramp_ns;
	uint8_t tx_base;
	uint8_t rx_base;
	uint8_t fallback_mode;
	bool tcxo;
	int64_t tcxo_ns;
	bool stop_timer_on_preamble;
	uint16_t device_errors;
	uint8_t cmd_status;
	struct sx126x_emul_gfsk gfsk;
	/* Without the sync word, which is in registers */
	struct sx127x_emul_lora_params lora;
	uint8_t lora_len;
	/* SetLoRaSymbNumTimeout has been sent, and its parameter */
	bool lora_symb_num_set;
	uint8_t lora_symb_num;

	uint16_t irq_status;
	uint16_t irq_mask;
	uint16_t dio1_mask;
	int64_t timeout_ns;

	enum sx126x_rx_state rx_state;
	bool rx_continuous;
	int64_t rx_since_ns;
	/* GetRssiInst gives the signal from then on */
	int64_t rssi_since_ns;
	/* End of the last byte demodulated */
	int64_t rx_byte_ns;
	uint16_t rx_count;
	uint64_t rx_sync_shift;
	uint8_t rx_start;
	uint8_t rx_len;
	uint16_t rx_crc;
	uint16_t rx_crc_received;
	uint16_t rx_pn9;
	int32_t rx_rssi_sync;
	/* Reception without a LoRa packet ends then, whatever the timeout of SetRx */
	int64_t lora_symb_timeout_ns;
	/* The last packet received, and what GetPacketStatus tells of it */
	uint8_t packet_status[3];
	uint8_t packet_len;
	uint8_t packet_start;

	enum sx126x_tx_state tx_state;
	uint32_t tx_count;
	uint8_t tx_len;
	/* SetTxInfinitePreamble */
	bool tx_endless_preamble;
	/* The length does not end the packet */
	bool tx_endless;
	uint8_t tx_byte;
	uint16_t tx_crc;
	uint16_t tx_pn9;
	uint32_t tx_bitrate;
	int64_t tx_byte_ns;
	int64_t tx_next_ns;
	int64_t lora_tx_start_ns;
	int64_t lora_tx_end_ns;
};

struct sx126x_emul_data {
	const struct emul *target;
	struct k_spinlock lock;
	struct k_timer timer;
	int64_t timer_deadline;
	int64_t now_ns;

	struct sx126x_emul_chip chip;
	uint8_t regs[SX126X_REG_SPACE];
	uint8_t buffer[SX126X_BUFFER_SIZE];

	enum sx126x_emul_revision revision;
	enum sx126x_emul_len_match len_match;
	bool reset_to_sleep;
	bool xosc_fault;
	enum sx126x_emul_transfer_fault transfer_fault;

	int16_t noise_dbm;
	/* Noise is demodulated when a carrier ends */
	bool idle_noise;
	uint32_t rng;
	struct sx126x_emul_carrier carriers[SX126X_CARRIER_COUNT];
	struct sx126x_emul_lora_packet lora_packets[SX126X_LORA_PACKET_COUNT];

	struct sx126x_emul_chunk chunks[SX126X_TX_CHUNK_COUNT];
	uint8_t chunk_head;
	uint8_t chunk_count;
	/* Events are held until the TX callback took the queued chunks */
	bool paused;
	sx126x_emul_tx_cb_t tx_cb;
	void *tx_cb_data;
	struct sx126x_emul_lora_tx lora_tx;
	struct sx126x_emul_lora_tx lora_tx_flushed;
	bool lora_tx_pending;
	sx126x_emul_lora_tx_cb_t lora_tx_cb;
	void *lora_tx_cb_data;

	struct sx126x_emul_cmd cmds[SX126X_EMUL_CMD_COUNT];
	size_t cmd_count;
	sx126x_emul_cmd_cb_t cmd_cb;
	void *cmd_cb_data;
	uint32_t faults;
	/* Of the transfer in progress: the SPI bus has one at a time */
	uint8_t spi_tx[SX126X_SPI_SIZE];
	uint8_t spi_rx[SX126X_SPI_SIZE];

	uint8_t pins_applied;
	uint8_t pins_valid;
	bool flushing;
	bool flush_again;
};

enum sx126x_pin {
	PIN_BUSY,
	PIN_DIO1,
	PIN_COUNT,
};

struct sx126x_emul_cfg {
	struct gpio_dt_spec pins[PIN_COUNT];
	/* The board has a TCXO supplied by DIO3 */
	bool tcxo;
};

/* Reset values of the registers that do not reset to 0 */
static const struct {
	uint16_t addr;
	uint8_t val;
} sx126x_reset_regs[] = {
	{REG_PKT_CTRL1A, 0x04U}, {0x06B8U, 0x21U}, {REG_PAYLOAD_LEN, 0x0FU}, {0x06BCU, 0x1DU},
	{0x06BDU, 0x0FU},        {0x06BEU, 0x10U}, {0x06BFU, 0x21U},         {0x06C0U, 0x97U},
	{0x06C1U, 0x23U},        {0x06C2U, 0x52U}, {0x06C3U, 0x25U},         {0x06C4U, 0x56U},
	{0x06C5U, 0x53U},        {0x06C6U, 0x65U}, {0x06C7U, 0x64U},         {0x0736U, 0x0DU},
	{0x0740U, 0x14U},        {0x0741U, 0x24U}, {0x0889U, 0x01U},         {0x08ACU, 0x94U},
	{0x08D8U, 0xC8U},        {0x08E7U, 0x18U}, {0x0911U, 0x05U},         {0x0912U, 0x05U},
};

/* Bytes a command needs after its opcode */
static const struct {
	uint8_t opcode;
	uint8_t min_len;
} sx126x_cmd_len[] = {
	{CMD_RESET_STATS, 6U},
	{CMD_CLR_IRQ_STATUS, 2U},
	{CMD_CLR_DEVICE_ERRORS, 2U},
	{CMD_SET_DIO_IRQ_PARAMS, 8U},
	{CMD_WRITE_REGISTER, 3U},
	{CMD_WRITE_BUFFER, 2U},
	{CMD_GET_STATS, 2U},
	{CMD_GET_PACKET_TYPE, 2U},
	{CMD_GET_IRQ_STATUS, 3U},
	{CMD_GET_RX_BUFFER_STATUS, 2U},
	{CMD_GET_PACKET_STATUS, 2U},
	{CMD_GET_RSSI_INST, 2U},
	{CMD_GET_DEVICE_ERRORS, 3U},
	{CMD_READ_REGISTER, 4U},
	{CMD_READ_BUFFER, 3U},
	{CMD_SET_STANDBY, 1U},
	{CMD_SET_RX, 3U},
	{CMD_SET_TX, 3U},
	{CMD_SET_SLEEP, 1U},
	{CMD_SET_RF_FREQUENCY, 4U},
	{CMD_SET_CAD_PARAMS, 7U},
	{CMD_CALIBRATE, 1U},
	{CMD_SET_PACKET_TYPE, 1U},
	{CMD_SET_MODULATION, 4U},
	{CMD_SET_PACKET_PARAMS, 6U},
	{CMD_SET_TX_PARAMS, 2U},
	{CMD_SET_BUFFER_BASE, 2U},
	{CMD_SET_FALLBACK_MODE, 1U},
	{CMD_SET_RX_DUTY_CYCLE, 6U},
	{CMD_SET_PA_CONFIG, 4U},
	{CMD_SET_REGULATOR_MODE, 1U},
	{CMD_SET_DIO3_AS_TCXO, 4U},
	{CMD_CALIBRATE_IMAGE, 2U},
	{CMD_SET_DIO2_AS_SWITCH, 1U},
	{CMD_STOP_TIMER_PREAMBLE, 1U},
	{CMD_SET_LORA_SYMB_NUM, 1U},
	{CMD_GET_STATUS, 1U},
	{CMD_SET_FS, 0U},
	{CMD_SET_TX_CW, 0U},
	{CMD_SET_TX_PREAMBLE, 0U},
};

static const uint32_t sx126x_ramp_us[] = {10U, 20U, 40U, 80U, 200U, 800U, 1700U, 3400U};

/* LoRa bandwidths by their code */
static const uint32_t sx126x_lora_bw_hz[] = {
	[0x00] = 7810U,   [0x01] = 15630U,  [0x02] = 31250U, [0x03] = 62500U, [0x04] = 125000U,
	[0x05] = 250000U, [0x06] = 500000U, [0x08] = 10420U, [0x09] = 20830U, [0x0A] = 41670U,
};

/* GFSK receiver bandwidths by their code */
static const uint32_t sx126x_gfsk_bw_hz[] = {
	[0x09] = 467000U, [0x0A] = 234300U, [0x0B] = 117300U, [0x0C] = 58600U,  [0x0D] = 29300U,
	[0x0E] = 14600U,  [0x0F] = 7300U,   [0x11] = 373600U, [0x12] = 187200U, [0x13] = 93800U,
	[0x14] = 46900U,  [0x15] = 23400U,  [0x16] = 11700U,  [0x17] = 5800U,   [0x19] = 312000U,
	[0x1A] = 156200U, [0x1B] = 78200U,  [0x1C] = 39000U,  [0x1D] = 19500U,  [0x1E] = 9700U,
	[0x1F] = 4800U,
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

static int64_t sx126x_now_ns(void)
{
	if (IS_ENABLED(CONFIG_TIMER_HAS_64BIT_CYCLE_COUNTER)) {
		return counter_to_ns_floor(k_cycle_get_64(), sys_clock_hw_cycles_per_sec());
	}

	return counter_to_ns_floor((uint64_t)k_uptime_ticks(), CONFIG_SYS_CLOCK_TICKS_PER_SEC);
}

/* Thermal noise: xorshift32 */
static uint8_t noise_byte(struct sx126x_emul_data *data)
{
	data->rng ^= data->rng << 13;
	data->rng ^= data->rng >> 17;
	data->rng ^= data->rng << 5;

	return (uint8_t)data->rng;
}

static void fault(struct sx126x_emul_data *data, uint32_t faults, uint8_t opcode)
{
	data->faults |= faults;
	LOG_WRN("Fault 0x%02x on command 0x%02x in mode %u", faults, opcode, data->chip.mode);
}

static bool is_gfsk(const struct sx126x_emul_data *data)
{
	return data->chip.packet_type == PACKET_TYPE_GFSK;
}

static bool infinite_sequence(const struct sx126x_emul_data *data)
{
	return (data->regs[REG_PKT_CTRL1] & PKT_CTRL1_INFINITE_SEQ) != 0U;
}

static int64_t byte_duration_ns(uint32_t bitrate)
{
	return (int64_t)DIV_ROUND_UP(8ULL * NSEC_PER_SEC, (uint64_t)bitrate);
}

static bool freq_matches(uint32_t a, uint32_t b)
{
	uint32_t diff = (a > b) ? (a - b) : (b - a);

	return diff <= SX126X_FREQ_TOLERANCE;
}

static bool carrier_present(const struct sx126x_emul_carrier *c, int64_t now)
{
	return c->count != 0U || now < c->hold_ns;
}

static bool lora_carrier_present(const struct sx126x_emul_lora_packet *p, int64_t now)
{
	return p->used && p->start_ns <= now && now < p->end_ns;
}

static int32_t channel_rssi(const struct sx126x_emul_data *data)
{
	int32_t rssi = data->noise_dbm;

	ARRAY_FOR_EACH_PTR(data->carriers, c) {
		if (carrier_present(c, data->now_ns) &&
		    freq_matches(c->freq_hz, data->chip.freq_hz)) {
			rssi = MAX(rssi, c->rssi_dbm);
		}
	}

	ARRAY_FOR_EACH_PTR(data->lora_packets, p) {
		if (lora_carrier_present(p, data->now_ns) &&
		    freq_matches(p->freq_hz, data->chip.freq_hz)) {
			rssi = MAX(rssi, p->rssi_dbm);
		}
	}

	return rssi;
}

static uint8_t rssi_to_reg(int32_t rssi)
{
	return (uint8_t)CLAMP(-2 * rssi, 0, UINT8_MAX);
}

static void raise_irq(struct sx126x_emul_data *data, uint16_t irq)
{
	data->chip.irq_status |= irq & data->chip.irq_mask;
}

/* PN9 data whitening, x^9 + x^5 + 1, applied to everything after the sync word */
static uint8_t pn9_apply(const struct sx126x_emul_data *data, uint16_t *lfsr, uint8_t val)
{
	uint8_t out;

	if (!data->chip.gfsk.whitening) {
		return val;
	}

	out = val ^ (uint8_t)*lfsr;
	for (uint8_t i = 0U; i < 8U; i++) {
		uint16_t bit = (*lfsr ^ (*lfsr >> 5)) & 1U;

		*lfsr = (*lfsr >> 1) | (bit << 8);
	}

	return out;
}

static uint16_t pn9_seed(const struct sx126x_emul_data *data)
{
	return ((uint16_t)(data->regs[REG_PKT_CTRL1] & PKT_CTRL1_WHITENING_MSB) << 8) |
	       data->regs[REG_WHITENING_LSB];
}

static uint8_t crc_size(const struct sx126x_emul_data *data)
{
	uint8_t type = data->chip.gfsk.crc_type;

	if ((type & GFSK_CRC_OFF) != 0U) {
		return 0U;
	}

	return ((type & GFSK_CRC_2_BYTES) != 0U) ? 2U : 1U;
}

/* A CRC of one byte takes the low bytes of the registers */
static uint16_t crc_seed(const struct sx126x_emul_data *data)
{
	return (crc_size(data) == 2U) ? sys_get_be16(&data->regs[REG_CRC_INIT])
				      : data->regs[REG_CRC_INIT + 1U];
}

static uint16_t crc_update(const struct sx126x_emul_data *data, uint16_t crc, uint8_t val)
{
	switch (crc_size(data)) {
	case 1U:
		return crc8(&val, 1U, data->regs[REG_CRC_POLY + 1U], (uint8_t)crc, false);
	case 2U:
		return crc16(sys_get_be16(&data->regs[REG_CRC_POLY]), crc, &val, 1U);
	default:
		return crc;
	}
}

static uint16_t crc_final(const struct sx126x_emul_data *data, uint16_t crc)
{
	if ((data->chip.gfsk.crc_type & GFSK_CRC_INVERTED) != 0U) {
		crc = ~crc;
	}

	return (crc_size(data) == 1U) ? (crc & UINT8_MAX) : crc;
}

/* Whether a packet whose pointer is ptr is over, end being its start + length */
static bool len_matches(const struct sx126x_emul_data *data, uint8_t ptr, uint8_t end)
{
	return ptr == end ||
	       (data->len_match == SX126X_EMUL_LEN_MATCH_LAST_BYTE && (uint8_t)(ptr - 1U) == end);
}

static void set_mode(struct sx126x_emul_data *data, uint8_t mode, int64_t busy_ns)
{
	data->chip.mode = mode;
	data->chip.busy_until_ns = (busy_ns > 0) ? data->now_ns + busy_ns : INT64_MIN;
}

static bool is_busy(const struct sx126x_emul_data *data)
{
	return data->chip.mode == SX126X_EMUL_MODE_SLEEP || data->chip.busy_until_ns != INT64_MIN;
}

/* The mode the chip falls back to by itself after a packet */
static uint8_t fallback_mode(const struct sx126x_emul_data *data)
{
	switch (data->chip.fallback_mode) {
	case FALLBACK_FS:
		return SX126X_EMUL_MODE_FS;
	case FALLBACK_STDBY_XOSC:
		return SX126X_EMUL_MODE_STDBY_XOSC;
	default:
		return SX126X_EMUL_MODE_STDBY_RC;
	}
}

static uint8_t *rx_ptr(struct sx126x_emul_data *data)
{
	return &data->regs[REG_RX_ADDR_PTR];
}

static void rx_start_payload(struct sx126x_emul_data *data)
{
	struct sx126x_emul_chip *chip = &data->chip;

	chip->rx_state = chip->gfsk.variable ? RX_LENGTH : RX_PAYLOAD;
	chip->rx_count = 0U;
	chip->rx_start = *rx_ptr(data);
	chip->rx_crc = crc_seed(data);
	chip->rx_pn9 = pn9_seed(data);
	chip->rx_rssi_sync = channel_rssi(data);
}

static void rx_start_sync_search(struct sx126x_emul_data *data)
{
	struct sx126x_emul_chip *chip = &data->chip;

	chip->rx_count = 0U;
	chip->rx_sync_shift = 0U;
	if (chip->gfsk.sync_len == 0U) {
		rx_start_payload(data);
	} else {
		chip->rx_state = RX_SYNC;
	}
}

/* Search for a packet, to be stored from the RX pointer on */
static void rx_search(struct sx126x_emul_data *data)
{
	data->chip.rx_count = 0U;
	if ((data->regs[REG_PKT_CTRL1A] & GFSK_DETECT_ON) != 0U) {
		data->chip.rx_state = RX_PREAMBLE;
	} else {
		rx_start_sync_search(data);
	}
}

static void rx_done(struct sx126x_emul_data *data, bool crc_ok)
{
	struct sx126x_emul_chip *chip = &data->chip;

	chip->packet_status[0] = RX_STATUS_PACKET_RECEIVED | (crc_ok ? 0U : RX_STATUS_CRC_ERROR);
	chip->packet_status[1] = rssi_to_reg(chip->rx_rssi_sync);
	chip->packet_status[2] = rssi_to_reg(channel_rssi(data));
	chip->packet_start = chip->rx_start;
	chip->packet_len = *rx_ptr(data) - chip->rx_start;
	chip->cmd_status = CMD_STATUS_DATA_READY;
	raise_irq(data, IRQ_RX_DONE | (crc_ok ? 0U : IRQ_CRC_ERR));

	if (chip->rx_continuous) {
		/* The next packet is stored after this one */
		rx_search(data);
		return;
	}

	chip->rx_state = RX_OFF;
	chip->timeout_ns = INT64_MAX;
	set_mode(data, fallback_mode(data), 0);
}

static void rx_payload_done(struct sx126x_emul_data *data)
{
	if (crc_size(data) == 0U) {
		rx_done(data, true);
		return;
	}

	data->chip.rx_state = RX_CRC;
	data->chip.rx_count = 0U;
	data->chip.rx_crc_received = 0U;
}

/* End of a fixed length packet: the length register is compared as the packet comes in */
static bool rx_len_matches(struct sx126x_emul_data *data)
{
	return len_matches(data, *rx_ptr(data), data->chip.rx_start + data->regs[REG_PAYLOAD_LEN]);
}

static bool rx_sync_matches(const struct sx126x_emul_data *data)
{
	uint8_t size = data->chip.gfsk.sync_len;
	uint64_t expected = 0U;
	uint64_t mask = (size == 8U) ? UINT64_MAX : (BIT64(8U * size) - 1U);

	if (data->chip.rx_count < size) {
		return false;
	}

	for (uint8_t i = 0U; i < size; i++) {
		expected = (expected << 8) | data->regs[REG_SYNC_WORD + i];
	}

	return (data->chip.rx_sync_shift & mask) == expected;
}

static void rx_payload_byte(struct sx126x_emul_data *data, uint8_t val)
{
	struct sx126x_emul_chip *chip = &data->chip;
	uint8_t *ptr = rx_ptr(data);

	val = pn9_apply(data, &chip->rx_pn9, val);
	chip->rx_crc = crc_update(data, chip->rx_crc, val);
	data->buffer[*ptr] = val;
	(*ptr)++;
	chip->rx_count++;

	if (chip->gfsk.variable ? (chip->rx_count >= chip->rx_len) : rx_len_matches(data)) {
		rx_payload_done(data);
	}
}

static void rx_length_byte(struct sx126x_emul_data *data, uint8_t val)
{
	struct sx126x_emul_chip *chip = &data->chip;

	/* The length byte is part of the CRC, but not stored */
	val = pn9_apply(data, &chip->rx_pn9, val);
	chip->rx_crc = crc_update(data, chip->rx_crc, val);
	if (val > chip->gfsk.max_len) {
		/* Longer than allowed: dropped */
		rx_search(data);
		return;
	}

	chip->rx_len = val;
	chip->rx_state = RX_PAYLOAD;
	if (val == 0U) {
		rx_payload_done(data);
	}
}

static void rx_byte(struct sx126x_emul_data *data, uint8_t val)
{
	struct sx126x_emul_chip *chip = &data->chip;
	uint8_t detect;

	chip->rx_byte_ns = data->now_ns;
	switch (chip->rx_state) {
	case RX_PREAMBLE:
		if (val != 0xAAU && val != 0x55U) {
			chip->rx_count = 0U;
			break;
		}

		chip->rx_count++;
		detect = FIELD_GET(GFSK_DETECT_SIZE, data->regs[REG_PKT_CTRL1A]) + 1U;
		if (chip->rx_count >= detect) {
			raise_irq(data, IRQ_PREAMBLE_DETECTED);
			if (chip->stop_timer_on_preamble) {
				chip->timeout_ns = INT64_MAX;
			}
			rx_start_sync_search(data);
		}
		break;
	case RX_SYNC:
		chip->rx_sync_shift = (chip->rx_sync_shift << 8) | val;
		if (chip->rx_count < UINT8_MAX) {
			chip->rx_count++;
		}

		if (rx_sync_matches(data)) {
			raise_irq(data, IRQ_SYNC_WORD_VALID);
			chip->timeout_ns = INT64_MAX;
			rx_start_payload(data);
		}
		break;
	case RX_LENGTH:
		rx_length_byte(data, val);
		break;
	case RX_PAYLOAD:
		rx_payload_byte(data, val);
		break;
	case RX_CRC:
		val = pn9_apply(data, &chip->rx_pn9, val);
		chip->rx_crc_received = (chip->rx_crc_received << 8) | val;
		chip->rx_count++;
		if (chip->rx_count == crc_size(data)) {
			rx_done(data, chip->rx_crc_received == crc_final(data, chip->rx_crc));
		}
		break;
	default:
		break;
	}
}

static size_t chunks_free(const struct sx126x_emul_data *data)
{
	return SX126X_TX_CHUNK_COUNT - data->chunk_count;
}

/* The chunk to append to. Never fails: advance() keeps two free while transmitting. */
static struct sx126x_emul_chunk *chunk_get(struct sx126x_emul_data *data)
{
	struct sx126x_emul_chunk *chunk;

	if (data->chunk_count != 0U) {
		chunk = &data->chunks[(data->chunk_head + data->chunk_count - 1U) %
				      SX126X_TX_CHUNK_COUNT];
		if (!chunk->end && chunk->len < SX126X_TX_CHUNK_SIZE) {
			return chunk;
		}
	}

	__ASSERT_NO_MSG(chunks_free(data) != 0U);
	chunk = &data->chunks[(data->chunk_head + data->chunk_count) % SX126X_TX_CHUNK_COUNT];
	data->chunk_count++;
	chunk->freq_hz = data->chip.freq_hz;
	chunk->bitrate = data->chip.tx_bitrate;
	chunk->len = 0U;
	chunk->end = false;

	return chunk;
}

static void tx_emit(struct sx126x_emul_data *data, uint8_t val)
{
	struct sx126x_emul_chunk *chunk = chunk_get(data);

	chunk->data[chunk->len] = val;
	chunk->len++;
}

static bool tx_running(const struct sx126x_emul_data *data)
{
	return data->chip.tx_state != TX_OFF && data->chip.tx_state != TX_CARRIER;
}

static void tx_done(struct sx126x_emul_data *data)
{
	struct sx126x_emul_chip *chip = &data->chip;

	if (tx_running(data)) {
		chunk_get(data)->end = true;
	}

	chip->tx_state = TX_OFF;
	chip->lora_tx_end_ns = INT64_MAX;
	chip->timeout_ns = INT64_MAX;
	chip->cmd_status = CMD_STATUS_TX_DONE;
	raise_irq(data, IRQ_TX_DONE);
	set_mode(data, fallback_mode(data), 0);
}

/* Whether the payload ends with the byte whose transmission is over */
static bool tx_payload_over(const struct sx126x_emul_data *data)
{
	const struct sx126x_emul_chip *chip = &data->chip;

	if (chip->tx_endless) {
		return false;
	}

	if (data->revision == SX126X_EMUL_REVISION_Y && infinite_sequence(data) &&
	    !chip->gfsk.variable && chip->tx_count != 0U) {
		return len_matches(data, data->regs[REG_TX_ADDR_PTR],
				   chip->tx_base + data->regs[REG_PAYLOAD_LEN]);
	}

	/* The length was latched at the start */
	return chip->tx_count >= chip->tx_len;
}

/* Select the byte to transmit next. False at the end of the packet. */
static bool tx_next_byte(struct sx126x_emul_data *data)
{
	struct sx126x_emul_chip *chip = &data->chip;
	uint8_t *ptr = &data->regs[REG_TX_ADDR_PTR];
	uint8_t val;

	if (chip->tx_state == TX_PREAMBLE) {
		if (chip->tx_endless_preamble || chip->tx_count < chip->gfsk.preamble_len) {
			chip->tx_byte = 0x55U;
			return true;
		}
		chip->tx_state = TX_SYNC;
		chip->tx_count = 0U;
	}

	if (chip->tx_state == TX_SYNC) {
		if (chip->tx_count < chip->gfsk.sync_len) {
			chip->tx_byte = data->regs[REG_SYNC_WORD + chip->tx_count];
			return true;
		}
		chip->tx_state = chip->gfsk.variable ? TX_LENGTH : TX_PAYLOAD;
		chip->tx_count = 0U;
		chip->tx_crc = crc_seed(data);
		chip->tx_pn9 = pn9_seed(data);
	}

	if (chip->tx_state == TX_LENGTH) {
		if (chip->tx_count == 0U) {
			chip->tx_crc = crc_update(data, chip->tx_crc, chip->tx_len);
			chip->tx_byte = pn9_apply(data, &chip->tx_pn9, chip->tx_len);
			return true;
		}
		chip->tx_state = TX_PAYLOAD;
		chip->tx_count = 0U;
	}

	if (chip->tx_state == TX_PAYLOAD) {
		if (!tx_payload_over(data)) {
			val = data->buffer[*ptr];
			(*ptr)++;
			chip->tx_crc = crc_update(data, chip->tx_crc, val);
			chip->tx_byte = pn9_apply(data, &chip->tx_pn9, val);
			return true;
		}
		/* In an infinite sequence, the chip has gone on to the next byte by then */
		if (infinite_sequence(data)) {
			(*ptr)++;
		}
		chip->tx_state = TX_CRC;
		chip->tx_count = 0U;
		chip->tx_crc = crc_final(data, chip->tx_crc);
	}

	if (chip->tx_count < crc_size(data)) {
		val = (uint8_t)(chip->tx_crc >> (8U * (crc_size(data) - 1U - chip->tx_count)));
		chip->tx_byte = pn9_apply(data, &chip->tx_pn9, val);
		return true;
	}

	return false;
}

/* End of a byte on air */
static void tx_slot(struct sx126x_emul_data *data)
{
	tx_emit(data, data->chip.tx_byte);
	data->chip.tx_count++;
	data->chip.tx_next_ns += data->chip.tx_byte_ns;
	if (!tx_next_byte(data)) {
		tx_done(data);
	}
}

static int64_t lora_symbol_ns(const struct sx127x_emul_lora_params *params)
{
	return (int64_t)((BIT64(params->spreading_factor) * NSEC_PER_SEC) / params->bandwidth_hz);
}

/* From the data sheet of the SX1262 */
int64_t sx126x_emul_lora_airtime_ns(const struct sx127x_emul_lora_params *params, size_t len)
{
	int32_t sf = params->spreading_factor;
	bool low_sf = sf < 7;
	int32_t bits_per_symbol = 4 * (sf - (params->low_data_rate_optimize ? 2 : 0));
	int32_t bits;
	int64_t symbols4;

	if (sf < 5 || sf > 12 || !IN_RANGE(params->coding_rate, 1U, 4U) ||
	    params->bandwidth_hz == 0U) {
		return 0;
	}

	bits = 8 * (int32_t)len + (params->crc ? 16 : 0) - 4 * sf + (low_sf ? 0 : 8) +
	       (params->implicit_header ? 0 : 20);
	/* In quarter symbols: preamble, sync word, header and payload */
	symbols4 = 4LL * params->preamble_len + (low_sf ? 25 : 17) +
		   4LL * (8 + DIV_ROUND_UP(MAX(bits, 0), bits_per_symbol) *
				      (params->coding_rate + 4));

	return (int64_t)((symbols4 * BIT64(sf) * NSEC_PER_SEC) / (4ULL * params->bandwidth_hz));
}

/* Sync word in the format of the SX127x: its digits are the high ones of both registers */
static uint8_t lora_sync_word(const struct sx126x_emul_data *data)
{
	return (data->regs[REG_LORA_SYNC_WORD] & 0xF0U) |
	       (data->regs[REG_LORA_SYNC_WORD + 1U] >> 4);
}

/* The LoRa packet in the buffer goes on air */
static void lora_tx_start(struct sx126x_emul_data *data)
{
	struct sx126x_emul_chip *chip = &data->chip;
	struct sx126x_emul_lora_tx *tx = &data->lora_tx;

	tx->freq_hz = chip->freq_hz;
	tx->params = chip->lora;
	tx->params.sync_word = lora_sync_word(data);
	tx->len = chip->lora_len;
	for (uint16_t i = 0U; i < tx->len; i++) {
		tx->data[i] = data->buffer[(uint8_t)(chip->tx_base + i)];
	}

	data->lora_tx_pending = true;
	chip->lora_tx_start_ns = INT64_MAX;
}

/* Last moment the receiver may start listening and still lock on a packet */
static int64_t lora_lock_deadline(const struct sx126x_emul_lora_packet *p)
{
	uint16_t symbols = (p->params.preamble_len > LORA_LOCK_SYMBOLS)
				   ? p->params.preamble_len - LORA_LOCK_SYMBOLS
				   : 0U;

	return p->start_ns + symbols * lora_symbol_ns(&p->params);
}

/* Whether the receiver, as it is set now, gets the packet */
static bool lora_packet_matches(const struct sx126x_emul_data *data,
				const struct sx126x_emul_lora_packet *p)
{
	const struct sx126x_emul_chip *chip = &data->chip;
	const struct sx127x_emul_lora_params *rx = &chip->lora;

	if (chip->mode != SX126X_EMUL_MODE_RX || is_gfsk(data) ||
	    !freq_matches(p->freq_hz, chip->freq_hz) || chip->rx_since_ns > lora_lock_deadline(p)) {
		return false;
	}

	if (rx->spreading_factor != p->params.spreading_factor ||
	    rx->bandwidth_hz != p->params.bandwidth_hz ||
	    lora_sync_word(data) != p->params.sync_word ||
	    rx->iq_inverted != p->params.iq_inverted ||
	    rx->implicit_header != p->params.implicit_header) {
		return false;
	}

	/* With a header, the longest packet to accept */
	return rx->implicit_header ? (chip->lora_len == p->len) : (chip->lora_len >= p->len);
}

/* End of a LoRa packet on air */
static void lora_packet_end(struct sx126x_emul_data *data, struct sx126x_emul_lora_packet *p)
{
	struct sx126x_emul_chip *chip = &data->chip;
	uint16_t irq = IRQ_RX_DONE | IRQ_PREAMBLE_DETECTED;
	uint8_t *ptr = rx_ptr(data);
	int32_t snr;

	p->used = false;
	if (!lora_packet_matches(data, p)) {
		return;
	}

	chip->packet_start = *ptr;
	chip->packet_len = p->len;
	for (uint16_t i = 0U; i < p->len; i++) {
		data->buffer[*ptr] = p->collided ? noise_byte(data) : p->data[i];
		(*ptr)++;
	}

	/* RSSI of the channel during the packet, SNR in quarters of a dB, RSSI of the signal */
	snr = CLAMP((int32_t)p->rssi_dbm - data->noise_dbm, LORA_SNR_MIN_DB, LORA_SNR_MAX_DB);
	chip->packet_status[0] = rssi_to_reg(MAX(p->rssi_dbm, data->noise_dbm));
	chip->packet_status[1] = (uint8_t)(int8_t)(snr * 4);
	chip->packet_status[2] = rssi_to_reg(p->rssi_dbm);
	chip->cmd_status = CMD_STATUS_DATA_READY;

	irq |= p->params.implicit_header ? 0U : IRQ_HEADER_VALID;
	irq |= (p->collided && p->params.crc) ? IRQ_CRC_ERR : 0U;
	raise_irq(data, irq);

	if (!chip->rx_continuous) {
		chip->timeout_ns = INT64_MAX;
		chip->lora_symb_timeout_ns = INT64_MAX;
		set_mode(data, fallback_mode(data), 0);
	}
}

/* When the receiver has seen enough of the preamble of a packet to detect it */
static int64_t lora_preamble_ns(const struct sx126x_emul_data *data,
				const struct sx126x_emul_lora_packet *p)
{
	return MAX(p->start_ns, data->chip.rx_since_ns) +
	       LORA_LOCK_SYMBOLS * lora_symbol_ns(&p->params);
}

/* When the receiver has got the header of a packet, or its sync word if it has no header */
static int64_t lora_header_ns(const struct sx126x_emul_lora_packet *p)
{
	/* In quarter symbols, as in sx126x_emul_lora_airtime_ns() */
	int64_t symbols4 = 4LL * p->params.preamble_len +
			   ((p->params.spreading_factor < 7U) ? 25 : 17) +
			   (p->params.implicit_header ? 0 : 4 * LORA_HEADER_SYMBOLS);

	return p->start_ns + symbols4 * lora_symbol_ns(&p->params) / 4;
}

/*
 * Whether a packet stops a timer of the LoRa receiver by now: from its preamble on, or only from
 * its header on
 */
static bool lora_locked(const struct sx126x_emul_data *data, bool preamble)
{
	ARRAY_FOR_EACH_PTR(data->lora_packets, p) {
		if (lora_carrier_present(p, data->now_ns) && lora_packet_matches(data, p) &&
		    data->now_ns >= (preamble ? lora_preamble_ns(data, p) : lora_header_ns(p))) {
			return true;
		}
	}

	return false;
}

/* Whether the receiver is set to the channel and to the bit rate of a carrier */
static bool carrier_tuned(const struct sx126x_emul_data *data, const struct sx126x_emul_carrier *c)
{
	uint32_t bitrate = data->chip.gfsk.bitrate;
	uint32_t diff = (bitrate > c->bitrate) ? (bitrate - c->bitrate) : (c->bitrate - bitrate);

	return freq_matches(c->freq_hz, data->chip.freq_hz) && diff <= c->bitrate / 50U;
}

static bool carrier_demodulated(const struct sx126x_emul_data *data,
				const struct sx126x_emul_carrier *c)
{
	return data->chip.rx_state != RX_OFF && c->next_ns >= data->chip.rx_since_ns &&
	       carrier_tuned(data, c);
}

/*
 * End of the next byte the receiver makes of noise, INT64_MAX for none. Past the sync word it
 * does not know that the carrier is gone: it goes on up to the end of the packet it expects. The
 * search for a preamble or sync word is left out, which noise is taken not to pass for.
 */
static int64_t noise_byte_ns(const struct sx126x_emul_data *data)
{
	const struct sx126x_emul_chip *chip = &data->chip;
	int64_t at;

	if (!data->idle_noise || !is_gfsk(data) ||
	    (chip->rx_state != RX_LENGTH && chip->rx_state != RX_PAYLOAD &&
	     chip->rx_state != RX_CRC)) {
		return INT64_MAX;
	}

	at = chip->rx_byte_ns + byte_duration_ns(chip->gfsk.bitrate);
	ARRAY_FOR_EACH_PTR(data->carriers, c) {
		if (!carrier_tuned(data, c)) {
			continue;
		}

		if (c->count != 0U) {
			return INT64_MAX;
		}

		/* More bytes may continue the carrier until then */
		at = MAX(at, c->hold_ns);
	}

	return at;
}

static bool started_before(const struct sx126x_emul_carrier *a, const struct sx126x_emul_carrier *b)
{
	return (a->start_ns < b->start_ns) || (a->start_ns == b->start_ns && a < b);
}

/* End of the last byte queued on a carrier, or of the last one played when none is left */
static int64_t carrier_end_ns(const struct sx126x_emul_carrier *c)
{
	return c->next_ns + ((int64_t)c->count - 1) * c->byte_ns;
}

/*
 * Carrier the receiver stays on when other carriers on its channel overlap the byte of c
 * ending at c->next_ns: the one that started first. NULL if no carrier overlaps. A carrier
 * whose byte ending at the same time was played first still counts.
 */
static const struct sx126x_emul_carrier *collision_lock(const struct sx126x_emul_data *data,
							const struct sx126x_emul_carrier *c)
{
	const struct sx126x_emul_carrier *lock = NULL;
	int64_t start_ns = c->next_ns - c->byte_ns;

	ARRAY_FOR_EACH_PTR(data->carriers, o) {
		if (o == c || !freq_matches(o->freq_hz, data->chip.freq_hz) ||
		    o->start_ns >= c->next_ns || carrier_end_ns(o) <= start_ns) {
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
static void carrier_slot(struct sx126x_emul_data *data, struct sx126x_emul_carrier *c)
{
	uint8_t val = c->buf[c->head];
	bool demodulated = carrier_demodulated(data, c);
	const struct sx126x_emul_carrier *lock = demodulated ? collision_lock(data, c) : NULL;

	c->head = (c->head + 1U) % SX126X_CARRIER_SIZE;
	c->count--;
	if (c->count == 0U) {
		int64_t hold_ns = k_ticks_to_ns_ceil64(SX126X_CARRIER_HOLD_TICKS);

		c->hold_ns = c->next_ns + MAX(SX126X_CARRIER_HOLD * c->byte_ns, hold_ns);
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

/* Leave the reception or transmission in progress */
static void stop_radio(struct sx126x_emul_data *data)
{
	struct sx126x_emul_chip *chip = &data->chip;

	if (tx_running(data)) {
		chunk_get(data)->end = true;
	}

	chip->tx_state = TX_OFF;
	chip->rx_state = RX_OFF;
	chip->lora_tx_start_ns = INT64_MAX;
	chip->lora_tx_end_ns = INT64_MAX;
	chip->lora_symb_timeout_ns = INT64_MAX;
	chip->timeout_ns = INT64_MAX;
}

static void timeout_elapsed(struct sx126x_emul_data *data)
{
	stop_radio(data);
	data->chip.cmd_status = CMD_STATUS_TIMEOUT;
	raise_irq(data, IRQ_TIMEOUT);
	/* The fallback mode is for a packet sent or received */
	set_mode(data, SX126X_EMUL_MODE_STDBY_RC, 0);
}

/* Earliest event, and the carrier or LoRa packet it is of */
static enum sx126x_event next_event(struct sx126x_emul_data *data, int64_t *at, void **obj)
{
	const struct sx126x_emul_chip *chip = &data->chip;
	enum sx126x_event event = EVENT_NONE;
	int64_t noise_ns = noise_byte_ns(data);
	int64_t next = INT64_MAX;

	if (chip->busy_until_ns != INT64_MIN) {
		next = chip->busy_until_ns;
		event = EVENT_BUSY_END;
	}

	if (tx_running(data) && chip->tx_next_ns < next) {
		next = chip->tx_next_ns;
		event = EVENT_TX_BYTE;
	}

	ARRAY_FOR_EACH_PTR(data->carriers, c) {
		if (c->count != 0U && c->next_ns < next) {
			next = c->next_ns;
			event = EVENT_CARRIER_BYTE;
			*obj = c;
		}
	}

	if (noise_ns < next) {
		next = noise_ns;
		event = EVENT_NOISE_BYTE;
	}

	if (chip->lora_tx_start_ns < next) {
		next = chip->lora_tx_start_ns;
		event = EVENT_LORA_TX_START;
	}

	if (chip->lora_tx_end_ns < next) {
		next = chip->lora_tx_end_ns;
		event = EVENT_LORA_TX_DONE;
	}

	ARRAY_FOR_EACH_PTR(data->lora_packets, p) {
		if (p->used && p->end_ns < next) {
			next = p->end_ns;
			event = EVENT_LORA_PACKET_END;
			*obj = p;
		}
	}

	if (chip->lora_symb_timeout_ns < next) {
		next = chip->lora_symb_timeout_ns;
		event = EVENT_LORA_SYMB_TIMEOUT;
	}

	if (chip->timeout_ns < next) {
		next = chip->timeout_ns;
		event = EVENT_TIMEOUT;
	}

	*at = next;

	return event;
}

/* Play all events happening at or before now, in order */
static void advance(struct sx126x_emul_data *data, int64_t now)
{
	enum sx126x_event event;
	void *obj = NULL;
	int64_t at;

	data->paused = false;
	while (true) {
		event = next_event(data, &at, &obj);
		if (event == EVENT_NONE || at > now) {
			break;
		}

		if (chunks_free(data) < 2U) {
			/* Let the TX callback consume the queued bytes first */
			data->paused = true;
			return;
		}

		data->now_ns = at;
		switch (event) {
		case EVENT_BUSY_END:
			data->chip.busy_until_ns = INT64_MIN;
			data->chip.starting = false;
			break;
		case EVENT_TX_BYTE:
			tx_slot(data);
			break;
		case EVENT_CARRIER_BYTE:
			carrier_slot(data, obj);
			break;
		case EVENT_NOISE_BYTE:
			rx_byte(data, noise_byte(data));
			break;
		case EVENT_LORA_TX_START:
			lora_tx_start(data);
			break;
		case EVENT_LORA_TX_DONE:
			tx_done(data);
			break;
		case EVENT_LORA_PACKET_END:
			lora_packet_end(data, obj);
			break;
		case EVENT_LORA_SYMB_TIMEOUT:
			if (data->chip.lora_symb_num_set && lora_locked(data, true)) {
				data->chip.lora_symb_timeout_ns = INT64_MAX;
			} else {
				timeout_elapsed(data);
			}
			break;
		default:
			if (lora_locked(data, data->chip.stop_timer_on_preamble)) {
				data->chip.timeout_ns = INT64_MAX;
			} else {
				timeout_elapsed(data);
			}
			break;
		}
	}

	data->now_ns = now;
}

static void schedule(struct sx126x_emul_data *data)
{
	void *obj;
	int64_t next;

	(void)next_event(data, &next, &obj);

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

static uint8_t get_levels(const struct sx126x_emul_data *data)
{
	uint8_t levels = 0U;

	levels |= is_busy(data) ? BIT(PIN_BUSY) : 0U;
	levels |= ((data->chip.irq_status & data->chip.dio1_mask) != 0U) ? BIT(PIN_DIO1) : 0U;

	return levels;
}

/* Hand transmitted bytes to the TX callback and update BUSY and DIO1, unlocked */
static void flush(const struct emul *target)
{
	const struct sx126x_emul_cfg *cfg = target->cfg;
	struct sx126x_emul_data *data = target->data;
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
			struct sx126x_emul_chunk chunk = data->chunks[data->chunk_head];
			sx126x_emul_tx_cb_t cb = data->tx_cb;
			void *user_data = data->tx_cb_data;

			data->chunk_head = (data->chunk_head + 1U) % SX126X_TX_CHUNK_COUNT;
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
			struct sx126x_emul_lora_tx *tx = &data->lora_tx_flushed;
			sx126x_emul_lora_tx_cb_t cb = data->lora_tx_cb;
			void *user_data = data->lora_tx_cb_data;

			*tx = data->lora_tx;
			data->lora_tx_pending = false;
			k_spin_unlock(&data->lock, key);
			if (cb != NULL) {
				cb(target, tx->freq_hz, &tx->params, tx->data, tx->len, user_data);
			}
			key = k_spin_lock(&data->lock);
		}

		levels = get_levels(data);
		for (uint8_t i = 0U; i < PIN_COUNT; i++) {
			const struct gpio_dt_spec *pin = &cfg->pins[i];
			gpio_flags_t flags;

			/* gpio_emul only accepts levels on pins configured as inputs */
			if (gpio_emul_flags_get(pin->port, pin->pin, &flags) != 0 ||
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

		for (uint8_t i = 0U; i < PIN_COUNT; i++) {
			if ((changed & BIT(i)) != 0U) {
				(void)gpio_emul_input_set(cfg->pins[i].port, cfg->pins[i].pin,
							  ((levels & BIT(i)) != 0U) ? 1 : 0);
			}
		}

		key = k_spin_lock(&data->lock);
	} while (data->flush_again || data->chunk_count != 0U || data->lora_tx_pending);

	data->flushing = false;
	k_spin_unlock(&data->lock, key);
}

/* Play what happened up to now and let the MCU see it */
static void play(const struct emul *target)
{
	struct sx126x_emul_data *data = target->data;
	bool again;

	do {
		k_spinlock_key_t key = k_spin_lock(&data->lock);

		advance(data, sx126x_now_ns());
		schedule(data);
		/* Within a callback, the outer flush() empties the queue: the timer goes on */
		again = data->paused && !data->flushing;
		k_spin_unlock(&data->lock, key);
		flush(target);
	} while (again);
}

static k_spinlock_key_t play_and_lock(const struct emul *target)
{
	struct sx126x_emul_data *data = target->data;
	k_spinlock_key_t key;

	play(target);
	key = k_spin_lock(&data->lock);
	advance(data, sx126x_now_ns());

	return key;
}

static void unlock_and_flush(const struct emul *target, k_spinlock_key_t key)
{
	struct sx126x_emul_data *data = target->data;

	schedule(data);
	k_spin_unlock(&data->lock, key);
	flush(target);
}

static void sx126x_emul_timer_expiry(struct k_timer *timer)
{
	struct sx126x_emul_data *data = CONTAINER_OF(timer, struct sx126x_emul_data, timer);
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	data->timer_deadline = INT64_MAX;
	k_spin_unlock(&data->lock, key);
	play(data->target);
}

static uint8_t reg_reset_value(uint16_t addr)
{
	ARRAY_FOR_EACH_PTR(sx126x_reset_regs, r) {
		if (r->addr == addr) {
			return r->val;
		}
	}

	return 0U;
}

static void reset_locked(struct sx126x_emul_data *data)
{
	const struct sx126x_emul_cfg *cfg = data->target->cfg;
	struct sx126x_emul_chip *chip = &data->chip;

	stop_radio(data);
	memset(chip, 0, sizeof(*chip));
	chip->timeout_ns = INT64_MAX;
	chip->lora_tx_start_ns = INT64_MAX;
	chip->lora_tx_end_ns = INT64_MAX;
	chip->lora_symb_timeout_ns = INT64_MAX;
	chip->fallback_mode = FALLBACK_STDBY_RC;
	chip->ramp_ns = sx126x_ramp_us[0] * NSEC_PER_USEC;
	chip->tx_base = 0x80U;
	/* The chip looks for a crystal first, which a board with a TCXO does not have */
	chip->device_errors = cfg->tcxo ? DEVICE_ERROR_XOSC_START : 0U;

	memset(data->regs, 0, sizeof(data->regs));
	ARRAY_FOR_EACH_PTR(sx126x_reset_regs, r) {
		data->regs[r->addr] = r->val;
	}
	memset(data->buffer, 0, sizeof(data->buffer));
}

/* Reset or cold start: standby on the RC oscillator after the start-up */
static void start_cold(struct sx126x_emul_data *data)
{
	reset_locked(data);
	set_mode(data, SX126X_EMUL_MODE_STDBY_RC, SWITCH_COLD_START_NS);
	data->chip.starting = true;
}

static bool reg_retained(const struct sx126x_emul_data *data, uint16_t addr)
{
	uint8_t count = MIN(data->regs[REG_RETENTION_LIST], RETENTION_MAX);

	for (uint8_t i = 0U; i < count; i++) {
		if (sys_get_be16(&data->regs[REG_RETENTION_LIST + 1U + 2U * i]) == addr) {
			return true;
		}
	}

	return false;
}

/*
 * What sleep mode with warm start loses. What commands configured is kept. The registers of the
 * analog part are not, unless in the retention list, nor are the base addresses: what the manuals
 * do not promise is lost, even if a chip has been seen to keep it.
 */
static void lose_in_sleep(struct sx126x_emul_data *data)
{
	for (uint16_t addr = REG_ANALOG_FIRST; addr < SX126X_REG_SPACE; addr++) {
		if (!reg_retained(data, addr)) {
			data->regs[addr] = reg_reset_value(addr);
		}
	}

	data->chip.tx_base = 0x80U;
	data->chip.rx_base = 0x00U;
}

/* Falling edge of NSS in sleep mode */
static void wake(struct sx126x_emul_data *data, uint8_t opcode, int64_t nss_low_ns)
{
	if (data->now_ns - data->chip.sleep_ns < SLEEP_ENTRY_NS) {
		fault(data, SX126X_EMUL_FAULT_SLEEP_ACCESS, opcode);
		return;
	}

	if (nss_low_ns < WAKE_NSS_LOW_NS) {
		fault(data, SX126X_EMUL_FAULT_SHORT_WAKE, opcode);
	}

	if (data->chip.cold_start) {
		start_cold(data);
		return;
	}

	lose_in_sleep(data);
	set_mode(data, SX126X_EMUL_MODE_STDBY_RC, SWITCH_WARM_START_NS);
	data->chip.starting = true;
}

static void set_sleep(struct sx126x_emul_data *data, uint8_t config)
{
	if (data->chip.mode != SX126X_EMUL_MODE_STDBY_RC &&
	    data->chip.mode != SX126X_EMUL_MODE_STDBY_XOSC) {
		fault(data, SX126X_EMUL_FAULT_COMMAND, CMD_SET_SLEEP);
		return;
	}

	if (infinite_sequence(data)) {
		fault(data, SX126X_EMUL_FAULT_INFINITE_SEQUENCE, CMD_SET_SLEEP);
	}

	data->chip.cold_start = (config & SLEEP_WARM_START) == 0U;
	data->chip.sleep_ns = data->now_ns;
	set_mode(data, SX126X_EMUL_MODE_SLEEP, 0);

	/* The buffer is not powered in sleep mode */
	for (size_t i = 0U; i < sizeof(data->buffer); i++) {
		data->buffer[i] = noise_byte(data);
	}
}

/* Time to leave the RC oscillator for the crystal, or for the TCXO DIO3 supplies */
static int64_t xosc_start(struct sx126x_emul_data *data)
{
	const struct sx126x_emul_cfg *cfg = data->target->cfg;

	if (data->xosc_fault || (cfg->tcxo && !data->chip.tcxo)) {
		data->chip.device_errors |= DEVICE_ERROR_XOSC_START;
	}

	return data->chip.tcxo ? data->chip.tcxo_ns : 0;
}

/* Time to go to mode from the current mode. The data sheet gives none for other changes. */
static int64_t switch_ns(struct sx126x_emul_data *data, uint8_t mode)
{
	switch (data->chip.mode) {
	case SX126X_EMUL_MODE_STDBY_RC:
		switch (mode) {
		case SX126X_EMUL_MODE_STDBY_XOSC:
			return SWITCH_RC_TO_XOSC_NS + xosc_start(data);
		case SX126X_EMUL_MODE_FS:
			return SWITCH_RC_TO_FS_NS + xosc_start(data);
		case SX126X_EMUL_MODE_RX:
			return SWITCH_RC_TO_RX_NS + xosc_start(data);
		case SX126X_EMUL_MODE_TX:
			return SWITCH_RC_TO_TX_NS + xosc_start(data);
		default:
			return 0;
		}
	case SX126X_EMUL_MODE_STDBY_XOSC:
		switch (mode) {
		case SX126X_EMUL_MODE_FS:
			return SWITCH_XOSC_TO_FS_NS;
		case SX126X_EMUL_MODE_RX:
			return SWITCH_XOSC_TO_RX_NS;
		case SX126X_EMUL_MODE_TX:
			return SWITCH_XOSC_TO_TX_NS;
		default:
			return 0;
		}
	case SX126X_EMUL_MODE_FS:
		switch (mode) {
		case SX126X_EMUL_MODE_RX:
			return SWITCH_FS_TO_RX_NS;
		case SX126X_EMUL_MODE_TX:
			return SWITCH_FS_TO_TX_NS;
		default:
			return 0;
		}
	case SX126X_EMUL_MODE_RX:
		switch (mode) {
		case SX126X_EMUL_MODE_FS:
			return SWITCH_RX_TO_FS_NS;
		case SX126X_EMUL_MODE_TX:
			return SWITCH_RX_TO_TX_NS;
		default:
			return 0;
		}
	default:
		return 0;
	}
}

static void change_mode(struct sx126x_emul_data *data, uint8_t mode)
{
	int64_t busy_ns = switch_ns(data, mode);

	stop_radio(data);
	set_mode(data, mode, busy_ns);
}

/* The parameters SetTx and SetRx need. SetPacketType discards those of the other modem. */
static bool ready_for_packet(struct sx126x_emul_data *data, uint8_t opcode)
{
	if (!data->chip.modulation_set || !data->chip.packet_set || data->chip.freq_hz == 0U) {
		fault(data, SX126X_EMUL_FAULT_COMMAND, opcode);
		return false;
	}

	return true;
}

/* Turn the transmitter on. Returns when the packet starts. */
static int64_t tx_begin(struct sx126x_emul_data *data, enum sx126x_tx_state state)
{
	struct sx126x_emul_chip *chip = &data->chip;
	int64_t start_ns;

	change_mode(data, SX126X_EMUL_MODE_TX);
	start_ns = MAX(chip->busy_until_ns, data->now_ns) + chip->ramp_ns;
	chip->tx_state = state;
	chip->tx_count = 0U;
	chip->tx_endless_preamble = false;
	chip->tx_endless = false;
	chip->tx_bitrate = chip->gfsk.bitrate;
	chip->tx_byte_ns = (chip->tx_bitrate != 0U) ? byte_duration_ns(chip->tx_bitrate) : 0;
	chip->tx_next_ns = start_ns + chip->tx_byte_ns;

	return start_ns;
}

static void set_tx(struct sx126x_emul_data *data, uint32_t timeout)
{
	struct sx126x_emul_chip *chip = &data->chip;
	int64_t start_ns;

	if (!ready_for_packet(data, CMD_SET_TX)) {
		return;
	}

	start_ns = tx_begin(data, is_gfsk(data) ? TX_PREAMBLE : TX_CARRIER);
	if (timeout != TIMEOUT_NONE) {
		chip->timeout_ns = start_ns + (int64_t)timeout * TIMEOUT_STEP_NS;
	}

	if (!is_gfsk(data)) {
		chip->lora_tx_start_ns = start_ns;
		chip->lora_tx_end_ns =
			start_ns + sx126x_emul_lora_airtime_ns(&chip->lora, chip->lora_len);
		return;
	}

	chip->tx_len = data->regs[REG_PAYLOAD_LEN];
	data->regs[REG_TX_ADDR_PTR] = chip->tx_base;
	if (infinite_sequence(data)) {
		fault(data, SX126X_EMUL_FAULT_INFINITE_SEQUENCE, CMD_SET_TX);
		chip->tx_endless = true;
	}

	if (!tx_next_byte(data)) {
		/* Not a single byte to send */
		tx_done(data);
	}
}

static void set_rx(struct sx126x_emul_data *data, uint32_t timeout, bool continuous)
{
	struct sx126x_emul_chip *chip = &data->chip;

	if (!ready_for_packet(data, CMD_SET_RX)) {
		return;
	}

	if (infinite_sequence(data)) {
		fault(data, SX126X_EMUL_FAULT_INFINITE_SEQUENCE, CMD_SET_RX);
	}

	change_mode(data, SX126X_EMUL_MODE_RX);
	chip->rx_since_ns = MAX(chip->busy_until_ns, data->now_ns);
	chip->rx_byte_ns = chip->rx_since_ns;
	chip->rssi_since_ns = chip->rx_since_ns;
	if (is_gfsk(data)) {
		chip->rssi_since_ns += RSSI_START_NS - SWITCH_XOSC_TO_RX_NS;
		chip->rssi_since_ns +=
			(int64_t)(RSSI_START_PERIODS * NSEC_PER_SEC / chip->gfsk.bandwidth_hz);
	} else {
		chip->rssi_since_ns +=
			(int64_t)(RSSI_LORA_START_PERIODS * NSEC_PER_SEC / chip->lora.bandwidth_hz);
	}
	chip->rx_continuous = continuous;
	if (!continuous && timeout != TIMEOUT_NONE) {
		chip->timeout_ns = chip->rx_since_ns + (int64_t)timeout * TIMEOUT_STEP_NS;
	}

	*rx_ptr(data) = chip->rx_base;
	if (is_gfsk(data)) {
		rx_search(data);
	} else if (!chip->lora_symb_num_set) {
		chip->lora_symb_timeout_ns = chip->rx_since_ns;
	} else if (chip->lora_symb_num != 0U) {
		chip->lora_symb_timeout_ns =
			chip->rx_since_ns + chip->lora_symb_num * lora_symbol_ns(&chip->lora);
	} else {
		/* No limit */
	}
}

static void set_packet_type(struct sx126x_emul_data *data, uint8_t type)
{
	if (type > PACKET_TYPE_LORA) {
		fault(data, SX126X_EMUL_FAULT_COMMAND, CMD_SET_PACKET_TYPE);
		return;
	}

	if (type != data->chip.packet_type) {
		data->chip.packet_type = type;
		data->chip.modulation_set = false;
		data->chip.packet_set = false;
	}
}

static void set_modulation(struct sx126x_emul_data *data, const uint8_t *args, size_t len)
{
	struct sx126x_emul_chip *chip = &data->chip;
	struct sx127x_emul_lora_params lora = chip->lora;
	uint32_t bandwidth_hz;
	uint32_t divider;

	if (is_gfsk(data)) {
		divider = (len >= 8U) ? sys_get_be24(&args[0]) : 0U;
		bandwidth_hz = (len >= 8U && args[4] < ARRAY_SIZE(sx126x_gfsk_bw_hz))
				       ? sx126x_gfsk_bw_hz[args[4]]
				       : 0U;
		if (divider == 0U || bandwidth_hz == 0U) {
			fault(data, SX126X_EMUL_FAULT_COMMAND, CMD_SET_MODULATION);
			return;
		}

		chip->gfsk.bitrate = (uint32_t)(32U * SX126X_XTAL_HZ / divider);
		chip->gfsk.bandwidth_hz = bandwidth_hz;
	} else {
		lora.spreading_factor = args[0];
		lora.bandwidth_hz =
			(args[1] < ARRAY_SIZE(sx126x_lora_bw_hz)) ? sx126x_lora_bw_hz[args[1]] : 0U;
		lora.coding_rate = args[2];
		lora.low_data_rate_optimize = args[3] != 0U;
		if (sx126x_emul_lora_airtime_ns(&lora, 0U) == 0) {
			fault(data, SX126X_EMUL_FAULT_COMMAND, CMD_SET_MODULATION);
			return;
		}

		chip->lora = lora;
	}

	chip->modulation_set = true;
}

static void set_packet_params(struct sx126x_emul_data *data, const uint8_t *args, size_t len)
{
	struct sx126x_emul_chip *chip = &data->chip;

	if (is_gfsk(data)) {
		if (len < 9U || args[3] > 64U) {
			fault(data, SX126X_EMUL_FAULT_COMMAND, CMD_SET_PACKET_PARAMS);
			return;
		}

		/* Given in bits, emulated in bytes */
		chip->gfsk.preamble_len = DIV_ROUND_UP(sys_get_be16(&args[0]), 8U);
		chip->gfsk.sync_len = DIV_ROUND_UP(args[3], 8U);
		chip->gfsk.variable = args[5] != 0U;
		chip->gfsk.max_len = args[6];
		chip->gfsk.crc_type = args[7];
		chip->gfsk.whitening = args[8] != 0U;
		data->regs[REG_PKT_CTRL1A] = (data->regs[REG_PKT_CTRL1A] & ~PKT_CTRL1A_DETECT) |
					     (args[2] & PKT_CTRL1A_DETECT);
		data->regs[REG_PAYLOAD_LEN] = args[6];
	} else {
		chip->lora.preamble_len = sys_get_be16(&args[0]);
		chip->lora.implicit_header = args[2] != 0U;
		chip->lora_len = args[3];
		chip->lora.crc = args[4] != 0U;
		chip->lora.iq_inverted = args[5] != 0U;
	}

	chip->packet_set = true;
}

static void write_registers(struct sx126x_emul_data *data, uint16_t addr, const uint8_t *vals,
			    size_t len)
{
	for (size_t i = 0U; i < len; i++) {
		if (addr + i < SX126X_REG_SPACE) {
			data->regs[addr + i] = vals[i];
		}
	}

	/* This reading of the length match looks at the pointer without waiting for a byte */
	if (IN_RANGE(REG_PAYLOAD_LEN, addr, addr + len - 1U) &&
	    data->len_match == SX126X_EMUL_LEN_MATCH_LAST_BYTE &&
	    data->chip.rx_state == RX_PAYLOAD && !data->chip.gfsk.variable &&
	    data->chip.rx_count != 0U && rx_len_matches(data)) {
		rx_payload_done(data);
	}
}

static void calibrate(struct sx126x_emul_data *data, uint8_t opcode)
{
	if (data->chip.mode != SX126X_EMUL_MODE_STDBY_RC &&
	    (opcode == CMD_CALIBRATE || data->chip.mode != SX126X_EMUL_MODE_STDBY_XOSC)) {
		fault(data, SX126X_EMUL_FAULT_COMMAND, opcode);
		return;
	}

	set_mode(data, data->chip.mode,
		 CALIBRATION_NS +
			 ((data->chip.mode == SX126X_EMUL_MODE_STDBY_RC) ? xosc_start(data) : 0));
}

static uint8_t get_status(const struct sx126x_emul_data *data)
{
	return (uint8_t)(FIELD_PREP(STATUS_CHIP_MODE, data->chip.mode) |
			 FIELD_PREP(STATUS_CMD, data->chip.cmd_status));
}

/* Commands that read: fills what the chip sends after the opcode and the status */
static void read_command(struct sx126x_emul_data *data, uint8_t opcode, uint8_t *out, size_t len)
{
	const struct sx126x_emul_chip *chip = &data->chip;
	uint8_t vals[6] = {0};

	switch (opcode) {
	case CMD_GET_PACKET_TYPE:
		vals[0] = chip->packet_type;
		break;
	case CMD_GET_IRQ_STATUS:
		sys_put_be16(chip->irq_status, vals);
		break;
	case CMD_GET_RX_BUFFER_STATUS:
		vals[0] = chip->packet_len;
		vals[1] = chip->packet_start;
		break;
	case CMD_GET_PACKET_STATUS:
		memcpy(vals, chip->packet_status, sizeof(chip->packet_status));
		break;
	case CMD_GET_RSSI_INST:
		/* Without the receiver, or before it measures, no signal: the lowest value */
		vals[0] = (chip->mode == SX126X_EMUL_MODE_RX && data->now_ns >= chip->rssi_since_ns)
				  ? rssi_to_reg(channel_rssi(data))
				  : UINT8_MAX;
		break;
	case CMD_GET_DEVICE_ERRORS:
		sys_put_be16(chip->device_errors, vals);
		break;
	default:
		/* Statistics are not emulated */
		break;
	}

	for (size_t i = 0U; i < len; i++) {
		out[i] = (i < sizeof(vals)) ? vals[i] : 0U;
	}
}

/* Handle a command: args is what follows the opcode, rx what the chip sends meanwhile */
static void run_command(struct sx126x_emul_data *data, uint8_t opcode, const uint8_t *args,
			uint8_t *rx, size_t len)
{
	struct sx126x_emul_chip *chip = &data->chip;
	uint16_t addr;

	switch (opcode) {
	case CMD_GET_STATUS:
	case CMD_RESET_STATS:
	case CMD_SET_CAD_PARAMS:
	case CMD_SET_REGULATOR_MODE:
	case CMD_SET_DIO2_AS_SWITCH:
		break;
	case CMD_SET_LORA_SYMB_NUM:
		chip->lora_symb_num_set = true;
		chip->lora_symb_num = args[0];
		break;
	case CMD_GET_STATS:
	case CMD_GET_PACKET_TYPE:
	case CMD_GET_IRQ_STATUS:
	case CMD_GET_RX_BUFFER_STATUS:
	case CMD_GET_PACKET_STATUS:
	case CMD_GET_RSSI_INST:
	case CMD_GET_DEVICE_ERRORS:
		read_command(data, opcode, &rx[1], len - 1U);
		break;
	case CMD_CLR_IRQ_STATUS:
		chip->irq_status &= ~sys_get_be16(args);
		break;
	case CMD_CLR_DEVICE_ERRORS:
		chip->device_errors = 0U;
		break;
	case CMD_SET_DIO_IRQ_PARAMS:
		chip->irq_mask = sys_get_be16(&args[0]);
		chip->dio1_mask = sys_get_be16(&args[2]);
		break;
	case CMD_WRITE_REGISTER:
		write_registers(data, sys_get_be16(args), &args[2], len - 2U);
		break;
	case CMD_READ_REGISTER:
		addr = sys_get_be16(args);
		for (size_t i = 0U; i < len - 3U; i++) {
			rx[3U + i] = (addr + i < SX126X_REG_SPACE) ? data->regs[addr + i] : 0U;
		}
		break;
	case CMD_WRITE_BUFFER:
		for (size_t i = 0U; i < len - 1U; i++) {
			data->buffer[(uint8_t)(args[0] + i)] = args[1U + i];
		}
		break;
	case CMD_READ_BUFFER:
		for (size_t i = 0U; i < len - 2U; i++) {
			rx[2U + i] = data->buffer[(uint8_t)(args[0] + i)];
		}
		break;
	case CMD_SET_SLEEP:
		set_sleep(data, args[0]);
		break;
	case CMD_SET_STANDBY:
		change_mode(data, (args[0] == STANDBY_XOSC) ? SX126X_EMUL_MODE_STDBY_XOSC
							    : SX126X_EMUL_MODE_STDBY_RC);
		break;
	case CMD_SET_FS:
		change_mode(data, SX126X_EMUL_MODE_FS);
		break;
	case CMD_SET_TX:
		set_tx(data, sys_get_be24(args));
		break;
	case CMD_SET_RX:
		set_rx(data, sys_get_be24(args), sys_get_be24(args) == TIMEOUT_RX_CONTINUOUS);
		break;
	case CMD_SET_RX_DUTY_CYCLE:
		/*
		 * The sleep phases take no time: the chip listens until it gets a packet. What
		 * they lose is lost at once.
		 */
		lose_in_sleep(data);
		set_rx(data, TIMEOUT_NONE, false);
		break;
	case CMD_SET_TX_CW:
		(void)tx_begin(data, TX_CARRIER);
		break;
	case CMD_SET_TX_PREAMBLE:
		if (is_gfsk(data) && ready_for_packet(data, opcode)) {
			(void)tx_begin(data, TX_PREAMBLE);
			chip->tx_endless_preamble = true;
			(void)tx_next_byte(data);
		}
		break;
	case CMD_STOP_TIMER_PREAMBLE:
		chip->stop_timer_on_preamble = args[0] != 0U;
		break;
	case CMD_CALIBRATE:
	case CMD_CALIBRATE_IMAGE:
		calibrate(data, opcode);
		break;
	case CMD_SET_PA_CONFIG:
		data->regs[REG_OCP] = OCP_SX1262;
		break;
	case CMD_SET_FALLBACK_MODE:
		if (args[0] != FALLBACK_STDBY_RC && args[0] != FALLBACK_STDBY_XOSC &&
		    args[0] != FALLBACK_FS) {
			fault(data, SX126X_EMUL_FAULT_COMMAND, opcode);
			break;
		}
		chip->fallback_mode = args[0];
		break;
	case CMD_SET_DIO3_AS_TCXO:
		chip->tcxo = true;
		chip->tcxo_ns = (int64_t)sys_get_be24(&args[1]) * TIMEOUT_STEP_NS;
		break;
	case CMD_SET_RF_FREQUENCY:
		chip->freq_hz = (uint32_t)((sys_get_be32(args) * SX126X_XTAL_HZ) >> 25);
		break;
	case CMD_SET_PACKET_TYPE:
		set_packet_type(data, args[0]);
		break;
	case CMD_SET_TX_PARAMS:
		chip->ramp_ns = sx126x_ramp_us[MIN(args[1], ARRAY_SIZE(sx126x_ramp_us) - 1U)] *
				NSEC_PER_USEC;
		break;
	case CMD_SET_MODULATION:
		set_modulation(data, args, len);
		break;
	case CMD_SET_PACKET_PARAMS:
		set_packet_params(data, args, len);
		break;
	case CMD_SET_BUFFER_BASE:
		chip->tx_base = args[0];
		chip->rx_base = args[1];
		break;
	default:
		break;
	}
}

static bool command_valid(uint8_t opcode, size_t len)
{
	ARRAY_FOR_EACH_PTR(sx126x_cmd_len, c) {
		if (c->opcode == opcode) {
			return len >= c->min_len;
		}
	}

	return false;
}

static void handle_transfer(struct sx126x_emul_data *data, size_t len, int64_t nss_low_ns)
{
	uint8_t opcode = data->spi_tx[0];

	if (data->chip.mode == SX126X_EMUL_MODE_SLEEP) {
		wake(data, opcode, nss_low_ns);
		return;
	}

	if (is_busy(data)) {
		/* The status read that wakes the chip does no harm while it starts */
		if (!data->chip.starting || opcode != CMD_GET_STATUS) {
			fault(data, SX126X_EMUL_FAULT_BUSY, opcode);
		}
		return;
	}

	memset(data->spi_rx, get_status(data), len);
	if (!command_valid(opcode, len - 1U)) {
		data->chip.cmd_status = CMD_STATUS_ERROR;
		fault(data, SX126X_EMUL_FAULT_COMMAND, opcode);
		return;
	}

	run_command(data, opcode, &data->spi_tx[1], &data->spi_rx[1], len - 1U);
}

/* Copy between the transfer and its buffers. Returns the length of the buffers. */
static size_t spi_copy(const struct spi_buf_set *set, uint8_t *bytes, size_t size, bool to_set)
{
	size_t pos = 0U;

	if (set == NULL || set->buffers == NULL) {
		return 0U;
	}

	for (size_t i = 0U; i < set->count; i++) {
		const struct spi_buf *buf = &set->buffers[i];
		size_t len = (pos < size) ? MIN(buf->len, size - pos) : 0U;

		if (buf->buf != NULL && len != 0U) {
			if (to_set) {
				memcpy(buf->buf, &bytes[pos], len);
			} else {
				memcpy(&bytes[pos], buf->buf, len);
			}
		}

		pos += buf->len;
	}

	return pos;
}

static int sx126x_emul_io(const struct emul *target, const struct spi_config *config,
			  const struct spi_buf_set *tx_bufs, const struct spi_buf_set *rx_bufs)
{
	struct sx126x_emul_data *data = target->data;
	struct sx126x_emul_cmd cmd = {0};
	enum sx126x_emul_transfer_fault transfer_fault;
	sx126x_emul_cmd_cb_t cb;
	void *user_data;
	k_spinlock_key_t key;
	size_t len;

	memset(data->spi_tx, 0, sizeof(data->spi_tx));
	memset(data->spi_rx, 0, sizeof(data->spi_rx));
	len = MAX(spi_copy(tx_bufs, data->spi_tx, sizeof(data->spi_tx), false),
		  spi_copy(rx_bufs, NULL, 0U, false));
	if (len == 0U) {
		return 0;
	}

	if (len > SX126X_SPI_SIZE) {
		LOG_ERR("Transfer of %zu bytes", len);
		return -EINVAL;
	}

	cmd.opcode = data->spi_tx[0];
	cmd.len = (uint16_t)(len - 1U);
	memcpy(cmd.data, &data->spi_tx[1], MIN(cmd.len, sizeof(cmd.data)));

	key = play_and_lock(target);
	cmd.time_ns = data->now_ns;
	cmd.mode = data->chip.mode;
	data->cmds[data->cmd_count % SX126X_EMUL_CMD_COUNT] = cmd;
	data->cmd_count++;
	cb = data->cmd_cb;
	user_data = data->cmd_cb_data;
	unlock_and_flush(target, key);

	if (cb != NULL) {
		cb(target, &cmd, user_data);
	}

	key = play_and_lock(target);
	transfer_fault = data->transfer_fault;
	data->transfer_fault = SX126X_EMUL_TRANSFER_OK;
	if (transfer_fault != SX126X_EMUL_TRANSFER_LOST) {
		handle_transfer(data, len,
				(int64_t)((len * 8ULL * NSEC_PER_SEC) /
					  MAX(config->frequency, 1U)));
	}
	unlock_and_flush(target, key);

	if (transfer_fault != SX126X_EMUL_TRANSFER_OK) {
		return -EIO;
	}

	(void)spi_copy(rx_bufs, data->spi_rx, sizeof(data->spi_rx), true);

	return 0;
}

void sx126x_emul_set_tx_callback(const struct emul *target, sx126x_emul_tx_cb_t cb, void *user_data)
{
	struct sx126x_emul_data *data = target->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	data->tx_cb = cb;
	data->tx_cb_data = user_data;
	k_spin_unlock(&data->lock, key);
}

void sx126x_emul_set_lora_tx_callback(const struct emul *target, sx126x_emul_lora_tx_cb_t cb,
				      void *user_data)
{
	struct sx126x_emul_data *data = target->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	data->lora_tx_cb = cb;
	data->lora_tx_cb_data = user_data;
	k_spin_unlock(&data->lock, key);
}

void sx126x_emul_set_cmd_callback(const struct emul *target, sx126x_emul_cmd_cb_t cb,
				  void *user_data)
{
	struct sx126x_emul_data *data = target->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	data->cmd_cb = cb;
	data->cmd_cb_data = user_data;
	k_spin_unlock(&data->lock, key);
}

static struct sx126x_emul_carrier *carrier_get(struct sx126x_emul_data *data, uint32_t source,
					       uint32_t freq_hz, uint32_t bitrate)
{
	struct sx126x_emul_carrier *idle = NULL;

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

int sx126x_emul_air_receive(const struct emul *target, uint32_t source, uint32_t freq_hz,
			    uint32_t bitrate, const uint8_t *buf, size_t len, int16_t rssi_dbm)
{
	struct sx126x_emul_data *data = target->data;
	struct sx126x_emul_carrier *carrier;
	k_spinlock_key_t key;
	size_t queued = 0U;
	int ret = 0;

	if (bitrate == 0U) {
		return -EINVAL;
	}

	if (len == 0U) {
		return 0;
	}

	key = play_and_lock(target);
	carrier = carrier_get(data, source, freq_hz, bitrate);
	if (carrier == NULL) {
		ret = -ENOMEM;
	} else {
		queued = MIN(len, SX126X_CARRIER_SIZE - carrier->count);
		for (size_t i = 0U; i < queued; i++) {
			size_t pos = (carrier->head + carrier->count) % SX126X_CARRIER_SIZE;

			carrier->buf[pos] = buf[i];
			carrier->count++;
		}

		carrier->rssi_dbm = rssi_dbm;
		if (queued < len) {
			ret = -ENOSPC;
		}
	}

	unlock_and_flush(target, key);

	if (ret != 0) {
		LOG_WRN_RATELIMIT("Dropped %zu bytes on air at %u Hz", len - queued, freq_hz);
	}

	return ret;
}

int sx126x_emul_air_receive_lora(const struct emul *target, uint32_t source, uint32_t freq_hz,
				 const struct sx127x_emul_lora_params *params, const uint8_t *buf,
				 size_t len, int16_t rssi_dbm)
{
	struct sx126x_emul_data *data = target->data;
	struct sx126x_emul_lora_packet *packet = NULL;
	int64_t airtime = sx126x_emul_lora_airtime_ns(params, len);
	k_spinlock_key_t key;

	if (airtime == 0 || len > SX126X_LORA_MAX_LEN) {
		return -EINVAL;
	}

	key = play_and_lock(target);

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

	unlock_and_flush(target, key);

	if (packet == NULL) {
		LOG_WRN_RATELIMIT("Dropped LoRa packet on air at %u Hz", freq_hz);
		return -ENOMEM;
	}

	return 0;
}

void sx126x_emul_set_noise_floor(const struct emul *target, int16_t dbm)
{
	struct sx126x_emul_data *data = target->data;
	k_spinlock_key_t key = play_and_lock(target);

	data->noise_dbm = dbm;
	unlock_and_flush(target, key);
}

void sx126x_emul_set_idle_noise(const struct emul *target, bool enable)
{
	struct sx126x_emul_data *data = target->data;
	k_spinlock_key_t key = play_and_lock(target);

	data->idle_noise = enable;
	/* Not for the time that has passed */
	data->chip.rx_byte_ns = MAX(data->chip.rx_byte_ns, data->now_ns);
	unlock_and_flush(target, key);
}

void sx126x_emul_set_revision(const struct emul *target, enum sx126x_emul_revision revision)
{
	struct sx126x_emul_data *data = target->data;
	k_spinlock_key_t key = play_and_lock(target);

	data->revision = revision;
	unlock_and_flush(target, key);
}

enum sx126x_emul_revision sx126x_emul_get_revision(const struct emul *target)
{
	const struct sx126x_emul_data *data = target->data;

	return data->revision;
}

void sx126x_emul_set_len_match(const struct emul *target, enum sx126x_emul_len_match match)
{
	struct sx126x_emul_data *data = target->data;
	k_spinlock_key_t key = play_and_lock(target);

	data->len_match = match;
	unlock_and_flush(target, key);
}

void sx126x_emul_set_reset_to_sleep(const struct emul *target, bool sleep)
{
	struct sx126x_emul_data *data = target->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	data->reset_to_sleep = sleep;
	k_spin_unlock(&data->lock, key);
}

void sx126x_emul_set_xosc_fault(const struct emul *target, bool enable)
{
	struct sx126x_emul_data *data = target->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	data->xosc_fault = enable;
	k_spin_unlock(&data->lock, key);
}

void sx126x_emul_fail_transfer(const struct emul *target, enum sx126x_emul_transfer_fault fault)
{
	struct sx126x_emul_data *data = target->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	data->transfer_fault = fault;
	k_spin_unlock(&data->lock, key);
}

void sx126x_emul_reset(const struct emul *target)
{
	struct sx126x_emul_data *data = target->data;
	k_spinlock_key_t key = play_and_lock(target);

	start_cold(data);
	if (data->reset_to_sleep) {
		set_mode(data, SX126X_EMUL_MODE_SLEEP, 0);
		data->chip.cold_start = true;
		/* No SetSleep to wait for */
		data->chip.sleep_ns = data->now_ns - SLEEP_ENTRY_NS;
	}

	unlock_and_flush(target, key);
}

uint8_t sx126x_emul_reg_peek(const struct emul *target, uint16_t addr)
{
	struct sx126x_emul_data *data = target->data;
	k_spinlock_key_t key = play_and_lock(target);
	uint8_t val = (addr < SX126X_REG_SPACE) ? data->regs[addr] : 0U;

	unlock_and_flush(target, key);

	return val;
}

void sx126x_emul_reg_poke(const struct emul *target, uint16_t addr, uint8_t val)
{
	struct sx126x_emul_data *data = target->data;
	k_spinlock_key_t key = play_and_lock(target);

	if (addr < SX126X_REG_SPACE) {
		data->regs[addr] = val;
	}

	unlock_and_flush(target, key);
}

uint8_t sx126x_emul_buffer_peek(const struct emul *target, uint8_t offset)
{
	struct sx126x_emul_data *data = target->data;
	k_spinlock_key_t key = play_and_lock(target);
	uint8_t val = data->buffer[offset];

	unlock_and_flush(target, key);

	return val;
}

uint8_t sx126x_emul_get_mode(const struct emul *target)
{
	struct sx126x_emul_data *data = target->data;
	k_spinlock_key_t key = play_and_lock(target);
	uint8_t mode = data->chip.mode;

	unlock_and_flush(target, key);

	return mode;
}

void sx126x_emul_raise_irq(const struct emul *target, uint16_t irq)
{
	struct sx126x_emul_data *data = target->data;
	k_spinlock_key_t key = play_and_lock(target);

	raise_irq(data, irq);
	unlock_and_flush(target, key);
}

void sx126x_emul_clear_cmds(const struct emul *target)
{
	struct sx126x_emul_data *data = target->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	data->cmd_count = 0U;
	k_spin_unlock(&data->lock, key);
}

size_t sx126x_emul_get_cmd_count(const struct emul *target)
{
	const struct sx126x_emul_data *data = target->data;

	return data->cmd_count;
}

int sx126x_emul_get_cmd(const struct emul *target, size_t idx, struct sx126x_emul_cmd *cmd)
{
	struct sx126x_emul_data *data = target->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	int ret = 0;

	if (idx >= data->cmd_count || data->cmd_count - idx > SX126X_EMUL_CMD_COUNT) {
		ret = -ENOENT;
	} else {
		*cmd = data->cmds[idx % SX126X_EMUL_CMD_COUNT];
	}

	k_spin_unlock(&data->lock, key);

	return ret;
}

uint32_t sx126x_emul_get_faults(const struct emul *target)
{
	const struct sx126x_emul_data *data = target->data;

	return data->faults;
}

void sx126x_emul_clear_faults(const struct emul *target)
{
	struct sx126x_emul_data *data = target->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	data->faults = 0U;
	k_spin_unlock(&data->lock, key);
}

static int sx126x_emul_init(const struct emul *target, const struct device *parent)
{
	struct sx126x_emul_data *data = target->data;

	ARG_UNUSED(parent);

	data->target = target;
	data->revision = SX126X_EMUL_REVISION_Y;
	data->noise_dbm = SX126X_NOISE_FLOOR_DBM;
	data->idle_noise = true;
	data->rng = 0x2545F491U;
	data->timer_deadline = INT64_MAX;
	k_timer_init(&data->timer, sx126x_emul_timer_expiry, NULL);
	sx126x_emul_reset(target);

	return 0;
}

static const struct spi_emul_api sx126x_emul_spi_api = {
	.io = sx126x_emul_io,
};

/*
 * The SPI emulator controller links every child node to a device. Unless the native driver
 * provides it, as for software that accesses the chip through the SPI bus on its own, the
 * device is an empty one.
 */
#ifdef CONFIG_LORA_SX126X_NATIVE
#define SX126X_EMUL_DEVICE(n)
#else
#define SX126X_EMUL_DEVICE(n)                                                                      \
	DEVICE_DT_INST_DEFINE(n, NULL, NULL, NULL, NULL, POST_KERNEL,                              \
			      CONFIG_KERNEL_INIT_PRIORITY_DEVICE, NULL);
#endif

#define SX126X_EMUL_ON_GPIO_EMUL(n, prop)                                                          \
	DT_NODE_HAS_COMPAT(DT_GPIO_CTLR(DT_DRV_INST(n), prop), zephyr_gpio_emul)

#define SX126X_EMUL_DEFINE(n)                                                                      \
	SX126X_EMUL_DEVICE(n)                                                                      \
	BUILD_ASSERT(DT_INST_ON_BUS(n, spi), "SX126x emulator must be on a SPI bus");              \
	BUILD_ASSERT(SX126X_EMUL_ON_GPIO_EMUL(n, busy_gpios) &&                                    \
			     SX126X_EMUL_ON_GPIO_EMUL(n, dio1_gpios),                              \
		     "SX126x emulator lines must be on a zephyr,gpio-emul controller");            \
	static const struct sx126x_emul_cfg sx126x_emul_cfg_##n = {                                \
		.pins =                                                                            \
			{                                                                          \
				[PIN_BUSY] = GPIO_DT_SPEC_INST_GET(n, busy_gpios),                 \
				[PIN_DIO1] = GPIO_DT_SPEC_INST_GET(n, dio1_gpios),                 \
			},                                                                         \
		.tcxo = DT_INST_NODE_HAS_PROP(n, dio3_tcxo_voltage),                               \
	};                                                                                         \
	static struct sx126x_emul_data sx126x_emul_data_##n;                                       \
	EMUL_DT_INST_DEFINE(n, sx126x_emul_init, &sx126x_emul_data_##n, &sx126x_emul_cfg_##n,      \
			    &sx126x_emul_spi_api, NULL)

DT_INST_FOREACH_STATUS_OKAY(SX126X_EMUL_DEFINE)
