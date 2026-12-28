/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Back-end API of the Semtech SX1276 emulator.
 * @ingroup sx127x_emul
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_LORA_SX127X_EMUL_H_
#define ZEPHYR_INCLUDE_DRIVERS_LORA_SX127X_EMUL_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/drivers/emul.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Back-end API of the Semtech SX1276 emulator
 * @defgroup sx127x_emul SX1276 emulator
 * @ingroup io_emulators
 * @ingroup lora_interface
 * @since 4.6
 * @version 0.1.0
 *
 * In LoRa reception, the RSSI register reads 15 dB too low until 25 periods of the bandwidth after
 * the start, about as measured on an SX1276. With the FSK modem it is right at once.
 * @{
 */

/** RegOpMode mode value: sleep. */
#define SX127X_EMUL_MODE_SLEEP     0U
/** RegOpMode mode value: standby. */
#define SX127X_EMUL_MODE_STANDBY   1U
/** RegOpMode mode value: frequency synthesis for transmission. */
#define SX127X_EMUL_MODE_FSTX      2U
/** RegOpMode mode value: transmission. */
#define SX127X_EMUL_MODE_TX        3U
/** RegOpMode mode value: frequency synthesis for reception. */
#define SX127X_EMUL_MODE_FSRX      4U
/** RegOpMode mode value: (continuous) reception. */
#define SX127X_EMUL_MODE_RX        5U
/** RegOpMode mode value: single reception, LoRa modem only. */
#define SX127X_EMUL_MODE_RX_SINGLE 6U
/** RegOpMode mode value: channel activity detection, LoRa modem only. */
#define SX127X_EMUL_MODE_CAD       7U

/** @brief Modulation parameters of a LoRa packet on air. */
struct sx127x_emul_lora_params {
	/** Bandwidth in Hz, 7810 to 500000. */
	uint32_t bandwidth_hz;
	/** Preamble length in symbols, without the 4.25 symbols the modem adds. */
	uint16_t preamble_len;
	/** Spreading factor, 6 to 12. */
	uint8_t spreading_factor;
	/** Coding rate, 1 to 4 for 4/5 to 4/8. */
	uint8_t coding_rate;
	/** Sync word. */
	uint8_t sync_word;
	/** No header: the receiver must know length, coding rate and CRC. */
	bool implicit_header;
	/** Payload CRC present. */
	bool crc;
	/** I and Q inverted. */
	bool iq_inverted;
	/** Low data rate optimization. */
	bool low_data_rate_optimize;
};

/**
 * @brief Callback receiving the bytes the emulated chip puts on air with its FSK modem.
 *
 * Called while a transmission progresses, in order, with the raw over-the-air byte stream:
 * preamble and sync word inserted by the packet engine, followed by the bytes taken from the
 * FIFO, whitened and followed by the CRC when the packet engine is set to. A transmission may
 * be split in any number of calls. The last call of a transmission has @p end set; it is made
 * when PacketSent asserts or when the transmission is aborted, and may carry no data.
 *
 * The callback may be invoked from interrupt context and must not block. It may call
 * sx127x_emul_air_receive().
 *
 * @param target Emulator instance that transmits.
 * @param freq_hz Carrier frequency in Hz.
 * @param bitrate Bit rate in bit/s.
 * @param data Bytes put on air.
 * @param len Number of bytes in @p data.
 * @param end True on the last call of a transmission.
 * @param user_data User data given to sx127x_emul_set_tx_callback().
 */
typedef void (*sx127x_emul_tx_cb_t)(const struct emul *target, uint32_t freq_hz, uint32_t bitrate,
				    const uint8_t *data, size_t len, bool end, void *user_data);

/**
 * @brief Callback receiving the packets the emulated chip sends with its LoRa modem.
 *
 * Called once per packet, when the transmission starts: the packet then takes
 * sx127x_emul_lora_airtime_ns() on air.
 *
 * The callback may be invoked from interrupt context and must not block. It may call
 * sx127x_emul_air_receive_lora().
 *
 * @param target Emulator instance that transmits.
 * @param freq_hz Carrier frequency in Hz.
 * @param params Modulation of the packet.
 * @param data Payload.
 * @param len Number of bytes in @p data.
 * @param user_data User data given to sx127x_emul_set_lora_tx_callback().
 */
typedef void (*sx127x_emul_lora_tx_cb_t)(const struct emul *target, uint32_t freq_hz,
					 const struct sx127x_emul_lora_params *params,
					 const uint8_t *data, size_t len, void *user_data);

/**
 * @brief Set the callback receiving bytes transmitted with the FSK modem.
 *
 * @param target Emulator instance.
 * @param cb Callback, or NULL to discard transmitted bytes.
 * @param user_data Opaque pointer passed to @p cb.
 */
void sx127x_emul_set_tx_callback(const struct emul *target, sx127x_emul_tx_cb_t cb,
				 void *user_data);

/**
 * @brief Set the callback receiving packets transmitted with the LoRa modem.
 *
 * @param target Emulator instance.
 * @param cb Callback, or NULL to discard transmitted packets.
 * @param user_data Opaque pointer passed to @p cb.
 */
void sx127x_emul_set_lora_tx_callback(const struct emul *target, sx127x_emul_lora_tx_cb_t cb,
				      void *user_data);

/**
 * @brief Make an over-the-air FSK byte stream arrive at the emulated chip.
 *
 * The bytes are queued and played at @p bitrate, starting now or, if earlier bytes of the
 * same source with the same frequency and bit rate are still being played, right after them,
 * so a transmission can be delivered as consecutive chunks. While bytes are played, and for
 * two more byte times, the carrier is present: in reception mode the RSSI register reports
 * @p rssi_dbm when the chip is tuned within 5 kHz of @p freq_hz. A byte is demodulated only
 * if, when it ends, the chip is in FSK reception mode, tuned within 5 kHz of @p freq_hz and
 * set to the same bit rate. Bytes arriving otherwise are lost.
 *
 * Carriers of different sources overlapping in time on the channel the chip is tuned to
 * collide: during the overlap the chip demodulates noise in place of the bytes of the carrier
 * that started first and loses the bytes of the others. There is no capture effect.
 *
 * May be called from interrupt context.
 *
 * @param target Emulator instance.
 * @param source Identifier of the transmitter, chosen by the caller.
 * @param freq_hz Carrier frequency in Hz.
 * @param bitrate Bit rate in bit/s.
 * @param data Bytes on air.
 * @param len Number of bytes in @p data.
 * @param rssi_dbm Received signal strength in dBm.
 *
 * @retval 0 All bytes were queued.
 * @retval -EINVAL Invalid bit rate.
 * @retval -ENOMEM Too many carriers are present at the same time; nothing was queued.
 * @retval -ENOSPC The queue of the carrier is full; the bytes that did not fit were dropped.
 */
int sx127x_emul_air_receive(const struct emul *target, uint32_t source, uint32_t freq_hz,
			    uint32_t bitrate, const uint8_t *data, size_t len, int16_t rssi_dbm);

/**
 * @brief Make a LoRa packet arrive at the emulated chip.
 *
 * The packet starts now and lasts sx127x_emul_lora_airtime_ns(). It is received when it ends
 * if the chip is then in LoRa reception mode, tuned within 5 kHz of @p freq_hz, set to the
 * same spreading factor, bandwidth, sync word, IQ polarity and header mode (and, without
 * header, to the same length), and has been listening since early enough to see at least
 * four symbols of the preamble. The signal-to-noise ratio is the distance to the noise floor,
 * limited to -20 to +10 dB. The carrier raises the RSSI of a chip tuned to it in either modem.
 *
 * Two LoRa packets with the same spreading factor overlapping on a channel collide: both are
 * received corrupted, with a payload CRC error when they carry a CRC.
 *
 * May be called from interrupt context.
 *
 * @param target Emulator instance.
 * @param source Identifier of the transmitter, chosen by the caller.
 * @param freq_hz Carrier frequency in Hz.
 * @param params Modulation of the packet.
 * @param data Payload.
 * @param len Number of bytes in @p data, at most 255.
 * @param rssi_dbm Received signal strength in dBm.
 *
 * @retval 0 The packet is on air.
 * @retval -EINVAL Invalid modulation parameters or length.
 * @retval -ENOMEM Too many LoRa packets are on air at the same time.
 */
int sx127x_emul_air_receive_lora(const struct emul *target, uint32_t source, uint32_t freq_hz,
				 const struct sx127x_emul_lora_params *params, const uint8_t *data,
				 size_t len, int16_t rssi_dbm);

/**
 * @brief Time on air of a LoRa packet.
 *
 * From the SX1276 datasheet.
 *
 * @param params Modulation of the packet.
 * @param len Payload length in bytes.
 *
 * @return Time on air in nanoseconds, 0 for invalid parameters.
 */
int64_t sx127x_emul_lora_airtime_ns(const struct sx127x_emul_lora_params *params, size_t len);

/**
 * @brief Set the noise floor reported by the RSSI register without a carrier.
 *
 * The default is -120 dBm.
 *
 * @param target Emulator instance.
 * @param dbm Noise floor in dBm.
 */
void sx127x_emul_set_noise_floor(const struct emul *target, int16_t dbm);

/**
 * @brief Put the emulated chip in its power-on reset state.
 *
 * Registers get their reset values, the FIFO is emptied and an ongoing transmission is
 * aborted. Carriers on air are not affected.
 *
 * @param target Emulator instance.
 */
void sx127x_emul_reset(const struct emul *target);

/**
 * @brief Read a register without side effects.
 *
 * Reading address 0 returns the oldest FIFO byte without removing it, or 0 if the FIFO is
 * empty. The register bank of the current modem (FSK or LoRa) is read.
 *
 * @param target Emulator instance.
 * @param addr Register address, 0x00 to 0x7F.
 *
 * @return Register value.
 */
uint8_t sx127x_emul_reg_peek(const struct emul *target, uint8_t addr);

/**
 * @brief Write a register without side effects.
 *
 * The value is stored as is: no mode change, receiver restart or flag clearing takes place.
 * Writing address 0 appends a byte to the FIFO. Computed registers (IRQ flags, version)
 * ignore the value.
 *
 * @param target Emulator instance.
 * @param addr Register address, 0x00 to 0x7F.
 * @param val Value to store.
 */
void sx127x_emul_reg_poke(const struct emul *target, uint8_t addr, uint8_t val);

/**
 * @brief Forget how often each register was written.
 *
 * @param target Emulator instance.
 */
void sx127x_emul_clear_write_counts(const struct emul *target);

/**
 * @brief Get how often a register was written on the SPI bus.
 *
 * Counts since the last sx127x_emul_clear_write_counts(), whatever the modem selected. A burst
 * counts once for each register it writes, or for each byte it puts in the FIFO. A reset does not
 * change the counts, and sx127x_emul_reg_poke() is not counted.
 *
 * @param target Emulator instance.
 * @param addr Register address, 0x00 to 0x7F.
 *
 * @return Number of writes.
 */
uint32_t sx127x_emul_get_write_count(const struct emul *target, uint8_t addr);

/**
 * @brief Get the operating mode.
 *
 * @param target Emulator instance.
 *
 * @return RegOpMode bits 2:0, see SX127X_EMUL_MODE_SLEEP and the following definitions.
 */
uint8_t sx127x_emul_get_mode(const struct emul *target);

/**
 * @brief Check whether the LoRa modem is selected.
 *
 * @param target Emulator instance.
 *
 * @return True if RegOpMode LongRangeMode is set.
 */
bool sx127x_emul_is_lora(const struct emul *target);

/**
 * @brief Get the number of bytes in the FIFO.
 *
 * @param target Emulator instance.
 *
 * @return Number of bytes in the 64-byte FSK FIFO.
 */
size_t sx127x_emul_get_fifo_count(const struct emul *target);

/**
 * @}
 */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DRIVERS_LORA_SX127X_EMUL_H_ */
