/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Back-end API of the Semtech SX1262 emulator.
 * @ingroup sx126x_emul
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_LORA_SX126X_EMUL_H_
#define ZEPHYR_INCLUDE_DRIVERS_LORA_SX126X_EMUL_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/drivers/emul.h>
#include <zephyr/drivers/lora/sx127x_emul.h>
#include <zephyr/sys/util.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Back-end API of the Semtech SX1262 emulator
 * @defgroup sx126x_emul SX1262 emulator
 * @ingroup io_emulators
 * @ingroup lora_interface
 * @since 4.6
 * @version 0.1.0
 *
 * The GFSK modem is emulated byte by byte, the LoRa modem packet by packet. The LoRa modem has no
 * channel activity detection.
 *
 * When a carrier ends, the receiver goes on with noise up to the end of the packet it expects,
 * see sx126x_emul_set_idle_noise(). Noise never passes for a preamble or a sync word. The length
 * of the preamble the receiver is set to has no effect: the emulator does not start the search
 * for a sync word over after that time. The sleep phases of a duty cycled reception take no time,
 * but what the chip does not keep in sleep mode is lost.
 *
 * The timeout of SetRx stops with the sync word of a GFSK packet and with the header of a LoRa
 * packet, or with its sync word if it has no header. After StopTimerOnPreamble, it stops with the
 * preamble. A packet that has not got that far by then is lost.
 *
 * The following is not stated clearly by the manuals. It was measured on an STM32WLE5 of revision
 * Y, which has the same radio, but not on an SX1262:
 *
 * - the buffer address registers hold the address of the next byte;
 * - a packet received ends when its address reaches start + length, and one that was moved behind
 *   the address ends a whole buffer later: @ref SX126X_EMUL_LEN_MATCH_POINTER;
 * - with the infinite sequence bit, the payload length can move during a transmission;
 * - after TxDone, the transmit address stays at the end of the packet, or 1 past it with the
 *   infinite sequence bit;
 * - in GFSK reception, the instantaneous RSSI is the lowest value, -127.5 dBm, until 150 us and
 *   11 periods of the receiver bandwidth after SetRx;
 * - in LoRa reception, it is until 128 periods of the bandwidth after the start, whatever the
 *   spreading factor;
 * - after a reset, every LoRa reception ends with a timeout at once until SetLoRaSymbNumTimeout
 *   has been sent. A change of modem and sleep with warm start keep what it set;
 * - sleep with warm start loses the buffer;
 * - a LoRa reception that follows CalibrateImage without a SetStandby in between sometimes never
 *   receives anything. The emulator does not do that: a test has to look at the commands.
 *
 * These have not been confirmed by a measurement:
 *
 * - the payload length does not move without the infinite sequence bit, nor on revision Z;
 * - sleep with warm start loses the base addresses and the analog registers outside the retention
 *   list, in a duty cycle too. The STM32WLE5 kept them in sleep mode. The manuals do not promise
 *   that, and the emulator is as strict as they are.
 *
 * Tests against the emulator do not prove any of these.
 *
 * The BUSY and DIO1 lines change on system clock ticks when nothing accesses the chip. The
 * mode changes of the chip take tens of microseconds: use a tick of that order for BUSY not to
 * last much longer than on hardware.
 * @{
 */

/** Chip mode: sleep. */
#define SX126X_EMUL_MODE_SLEEP      0U
/** Chip mode: standby on the RC oscillator. */
#define SX126X_EMUL_MODE_STDBY_RC   2U
/** Chip mode: standby on the crystal oscillator. */
#define SX126X_EMUL_MODE_STDBY_XOSC 3U
/** Chip mode: frequency synthesis. */
#define SX126X_EMUL_MODE_FS         4U
/** Chip mode: reception. */
#define SX126X_EMUL_MODE_RX         5U
/** Chip mode: transmission. */
#define SX126X_EMUL_MODE_TX         6U

/** Fault: the chip was accessed while BUSY was high. The command is ignored. */
#define SX126X_EMUL_FAULT_BUSY              BIT(0)
/** Fault: NSS went low less than 500 us after SetSleep. The chip stays asleep. */
#define SX126X_EMUL_FAULT_SLEEP_ACCESS      BIT(1)
/** Fault: the transfer waking the chip held NSS low for less than 20 us. The chip wakes. */
#define SX126X_EMUL_FAULT_SHORT_WAKE        BIT(2)
/** Fault: unknown, truncated or, in the state the chip is in, invalid command, ignored. */
#define SX126X_EMUL_FAULT_COMMAND           BIT(3)
/**
 * Fault: the infinite sequence bit was still set when an operation was started or the chip put
 * to sleep. A transmission started so never ends by itself.
 */
#define SX126X_EMUL_FAULT_INFINITE_SEQUENCE BIT(4)

/** Bytes kept of the parameters of a recorded command. */
#define SX126X_EMUL_CMD_DATA_SIZE 16U
/** Number of commands kept, the oldest are overwritten. */
#define SX126X_EMUL_CMD_COUNT     256U

/** @brief Silicon revision. */
enum sx126x_emul_revision {
	/** The length of a packet is latched when its transmission starts. */
	SX126X_EMUL_REVISION_Z,
	/** With the infinite sequence bit, the length can change during a transmission. */
	SX126X_EMUL_REVISION_Y,
};

/** @brief How the chip compares its buffer pointer with the end of the packet. */
enum sx126x_emul_len_match {
	/**
	 * The packet ends when the pointer, moving to the next byte, reaches start + length. A
	 * length written behind the pointer, even by one, is reached a whole buffer later.
	 */
	SX126X_EMUL_LEN_MATCH_POINTER,
	/**
	 * The packet ends, at once in reception, whenever the pointer or the address of the last
	 * byte is start + length: a length written one behind the pointer ends the packet.
	 */
	SX126X_EMUL_LEN_MATCH_LAST_BYTE,
};

/** @brief How a transfer on the SPI bus fails. */
enum sx126x_emul_transfer_fault {
	/** It does not. */
	SX126X_EMUL_TRANSFER_OK,
	/** The chip does not get it, and the bus returns an error. */
	SX126X_EMUL_TRANSFER_LOST,
	/** The chip handles it, but the bus returns an error. */
	SX126X_EMUL_TRANSFER_REPORTED,
};

/** @brief A transfer on the SPI bus, as recorded. */
struct sx126x_emul_cmd {
	/** Time of the transfer in nanoseconds since boot. */
	int64_t time_ns;
	/** Bytes that followed the opcode, including those clocked to read. */
	uint16_t len;
	/** Opcode. */
	uint8_t opcode;
	/** Mode of the chip before the transfer: in sleep mode, it only wakes the chip. */
	uint8_t mode;
	/** The first bytes that followed the opcode. */
	uint8_t data[SX126X_EMUL_CMD_DATA_SIZE];
};

/**
 * @brief Callback receiving the bytes the emulated chip puts on air with its GFSK modem.
 *
 * Called while a transmission progresses, in order, with the raw over-the-air byte stream:
 * preamble, sync word, length byte of a variable length packet, payload and CRC, whitened when
 * the chip is set to. A transmission may be split in any number of calls. The last call of a
 * transmission has @p end set; it is made when TxDone is raised or when the transmission is
 * aborted, and may carry no data.
 *
 * The callback may be invoked from interrupt context and must not block. It may call
 * sx126x_emul_air_receive().
 *
 * @param target Emulator instance that transmits.
 * @param freq_hz Carrier frequency in Hz.
 * @param bitrate Bit rate in bit/s.
 * @param data Bytes put on air.
 * @param len Number of bytes in @p data.
 * @param end True on the last call of a transmission.
 * @param user_data User data given to sx126x_emul_set_tx_callback().
 */
typedef void (*sx126x_emul_tx_cb_t)(const struct emul *target, uint32_t freq_hz, uint32_t bitrate,
				    const uint8_t *data, size_t len, bool end, void *user_data);

/**
 * @brief Callback receiving the packets the emulated chip sends with its LoRa modem.
 *
 * Called once per packet, when it starts on air: the packet then takes
 * sx126x_emul_lora_airtime_ns(). The sync word is in the format of the SX127x, as in
 * lora_modem_config.sync_word: 0x12 for 0x1424 in the registers of the chip.
 *
 * The callback may be invoked from interrupt context and must not block. It may call
 * sx126x_emul_air_receive_lora() and sx127x_emul_air_receive_lora().
 *
 * @param target Emulator instance that transmits.
 * @param freq_hz Carrier frequency in Hz.
 * @param params Modulation of the packet.
 * @param data Payload.
 * @param len Number of bytes in @p data.
 * @param user_data User data given to sx126x_emul_set_lora_tx_callback().
 */
typedef void (*sx126x_emul_lora_tx_cb_t)(const struct emul *target, uint32_t freq_hz,
					 const struct sx127x_emul_lora_params *params,
					 const uint8_t *data, size_t len, void *user_data);

/**
 * @brief Callback called before the emulated chip handles a command.
 *
 * Called in the context of the SPI transfer, for every transfer. It may use the back-end API,
 * and block to delay the command.
 *
 * @param target Emulator instance.
 * @param cmd The command.
 * @param user_data User data given to sx126x_emul_set_cmd_callback().
 */
typedef void (*sx126x_emul_cmd_cb_t)(const struct emul *target, const struct sx126x_emul_cmd *cmd,
				     void *user_data);

/**
 * @brief Set the callback receiving bytes transmitted with the GFSK modem.
 *
 * @param target Emulator instance.
 * @param cb Callback, or NULL to discard transmitted bytes.
 * @param user_data Opaque pointer passed to @p cb.
 */
void sx126x_emul_set_tx_callback(const struct emul *target, sx126x_emul_tx_cb_t cb,
				 void *user_data);

/**
 * @brief Set the callback receiving packets transmitted with the LoRa modem.
 *
 * @param target Emulator instance.
 * @param cb Callback, or NULL to discard transmitted packets.
 * @param user_data Opaque pointer passed to @p cb.
 */
void sx126x_emul_set_lora_tx_callback(const struct emul *target, sx126x_emul_lora_tx_cb_t cb,
				      void *user_data);

/**
 * @brief Make an over-the-air GFSK byte stream arrive at the emulated chip.
 *
 * Behaves as sx127x_emul_air_receive(): what the transmission callback of an emulator of either
 * chip gives can be handed to the emulator of the other one.
 *
 * The bytes are queued and played at @p bitrate, starting now or, if earlier bytes of the
 * same source with the same frequency and bit rate are still being played, right after them.
 * While bytes are played, and for two more byte times or kernel ticks, whichever is longer, the
 * carrier is present: the instantaneous RSSI is @p rssi_dbm when the chip is tuned within 5 kHz
 * of @p freq_hz. A byte is demodulated only if, when it ends, the chip is in GFSK reception mode,
 * tuned within 5 kHz of @p freq_hz and set to the same bit rate. Bytes arriving otherwise are
 * lost.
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
int sx126x_emul_air_receive(const struct emul *target, uint32_t source, uint32_t freq_hz,
			    uint32_t bitrate, const uint8_t *data, size_t len, int16_t rssi_dbm);

/**
 * @brief Make a LoRa packet arrive at the emulated chip.
 *
 * Behaves as sx127x_emul_air_receive_lora(), whose parameters it takes: what the LoRa
 * transmission callback of an emulator of either chip gives can be handed to the emulator of the
 * other one. A spreading factor of 5 is accepted too.
 *
 * The packet starts now and lasts sx126x_emul_lora_airtime_ns(). It is received when it ends if
 * the chip is then in LoRa reception mode, set to the same modulation and to a length that allows
 * it, and has been listening since early enough to see at least four symbols of the preamble. The
 * carrier raises the RSSI of a chip tuned to it with either modem. Packets with the same spreading
 * factor overlapping on a channel are received corrupted.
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
int sx126x_emul_air_receive_lora(const struct emul *target, uint32_t source, uint32_t freq_hz,
				 const struct sx127x_emul_lora_params *params, const uint8_t *data,
				 size_t len, int16_t rssi_dbm);

/**
 * @brief Time on air of a LoRa packet, from the data sheet of the SX1262.
 *
 * @param params Modulation of the packet.
 * @param len Payload length in bytes.
 *
 * @return Time on air in nanoseconds, 0 for invalid parameters.
 */
int64_t sx126x_emul_lora_airtime_ns(const struct sx127x_emul_lora_params *params, size_t len);

/**
 * @brief Set the noise floor, the instantaneous RSSI without a carrier.
 *
 * The default is -120 dBm.
 *
 * @param target Emulator instance.
 * @param dbm Noise floor in dBm, -127 to 0.
 */
void sx126x_emul_set_noise_floor(const struct emul *target, int16_t dbm);

/**
 * @brief Select whether the receiver demodulates noise when a carrier ends.
 *
 * Past the sync word, the chip does not know that a carrier is gone: it takes noise for the rest
 * of the packet, or for the length of one. The noise starts when the carrier is no longer
 * present, two byte times or kernel ticks after its last byte, whichever is longer. The default
 * is true. False makes the receiver wait for the next bytes instead, for a back-end that cannot
 * give the bytes of a carrier in time. A reset does not change it.
 *
 * @param target Emulator instance.
 * @param enable True to demodulate noise.
 */
void sx126x_emul_set_idle_noise(const struct emul *target, bool enable);

/**
 * @brief Select the silicon revision.
 *
 * The default is revision Y. A reset does not change it.
 *
 * @param target Emulator instance.
 * @param revision Silicon revision.
 */
void sx126x_emul_set_revision(const struct emul *target, enum sx126x_emul_revision revision);

/**
 * @brief Get the silicon revision.
 *
 * @param target Emulator instance.
 *
 * @return Silicon revision.
 */
enum sx126x_emul_revision sx126x_emul_get_revision(const struct emul *target);

/**
 * @brief Select how the chip finds the end of a packet.
 *
 * The documentation of the chip allows both readings. The default is
 * @ref SX126X_EMUL_LEN_MATCH_POINTER, which is what an STM32WLE5 does. The other one lets a test
 * check that a driver depends on neither. A reset does not change it.
 *
 * @param target Emulator instance.
 * @param match Comparison of the pointer with the length.
 */
void sx126x_emul_set_len_match(const struct emul *target, enum sx126x_emul_len_match match);

/**
 * @brief Select what the chip does after a reset.
 *
 * The chip starts in standby by itself, with BUSY high meanwhile. The same radio in the STM32WL
 * does so too, except when the reset finds it in sleep mode with retention: it then stays asleep,
 * with BUSY high, until NSS goes low. The default is false.
 *
 * @param target Emulator instance.
 * @param sleep True to stay in sleep mode after the next resets.
 */
void sx126x_emul_set_reset_to_sleep(const struct emul *target, bool sleep);

/**
 * @brief Select whether the crystal oscillator, or the TCXO, fails to start.
 *
 * The chip then reports the error XOSC_START each time it needs the oscillator, and works
 * otherwise. The default is false. A reset does not change it.
 *
 * @param target Emulator instance.
 * @param enable True for the next starts to fail.
 */
void sx126x_emul_set_xosc_fault(const struct emul *target, bool enable);

/**
 * @brief Make a transfer on the SPI bus fail.
 *
 * It is the next one, or the one in progress when called from the callback set with
 * sx126x_emul_set_cmd_callback(). The ones after it work again.
 *
 * @param target Emulator instance.
 * @param fault How the transfer fails.
 */
void sx126x_emul_fail_transfer(const struct emul *target, enum sx126x_emul_transfer_fault fault);

/**
 * @brief Put the emulated chip in its power-on reset state.
 *
 * An ongoing transmission is aborted. Carriers on air, recorded commands and faults are not
 * affected. The GPIO emulator does not report changes of its outputs, so the reset line of the
 * chip has no effect.
 *
 * @param target Emulator instance.
 */
void sx126x_emul_reset(const struct emul *target);

/**
 * @brief Read a register without side effects.
 *
 * @param target Emulator instance.
 * @param addr Register address.
 *
 * @return Register value, 0 above address 0x0FFF.
 */
uint8_t sx126x_emul_reg_peek(const struct emul *target, uint16_t addr);

/**
 * @brief Write a register without side effects.
 *
 * @param target Emulator instance.
 * @param addr Register address, ignored above 0x0FFF.
 * @param val Value to store.
 */
void sx126x_emul_reg_poke(const struct emul *target, uint16_t addr, uint8_t val);

/**
 * @brief Read a byte of the 256-byte data buffer.
 *
 * @param target Emulator instance.
 * @param offset Offset in the buffer.
 *
 * @return Value.
 */
uint8_t sx126x_emul_buffer_peek(const struct emul *target, uint8_t offset);

/**
 * @brief Get the mode of the chip.
 *
 * @param target Emulator instance.
 *
 * @return Mode, see SX126X_EMUL_MODE_SLEEP and the following definitions. While BUSY is high
 *         for a change of mode, the new mode.
 */
uint8_t sx126x_emul_get_mode(const struct emul *target);

/**
 * @brief Raise interrupts as if their event had just happened.
 *
 * @param target Emulator instance.
 * @param irq Bits of the interrupt status. Those the interrupt mask of the chip excludes are
 *            ignored.
 */
void sx126x_emul_raise_irq(const struct emul *target, uint16_t irq);

/**
 * @brief Set the callback called before each command.
 *
 * @param target Emulator instance.
 * @param cb Callback, or NULL for none.
 * @param user_data Opaque pointer passed to @p cb.
 */
void sx126x_emul_set_cmd_callback(const struct emul *target, sx126x_emul_cmd_cb_t cb,
				  void *user_data);

/**
 * @brief Forget the recorded commands.
 *
 * @param target Emulator instance.
 */
void sx126x_emul_clear_cmds(const struct emul *target);

/**
 * @brief Get the number of transfers on the SPI bus since the last sx126x_emul_clear_cmds().
 *
 * @param target Emulator instance.
 *
 * @return Number of transfers, including the ignored ones and those waking the chip.
 */
size_t sx126x_emul_get_cmd_count(const struct emul *target);

/**
 * @brief Get a recorded command.
 *
 * @param target Emulator instance.
 * @param idx Index, 0 for the first command since the last sx126x_emul_clear_cmds().
 * @param cmd Where to store the command.
 *
 * @retval 0 Success.
 * @retval -ENOENT No such command, or one that has been overwritten.
 */
int sx126x_emul_get_cmd(const struct emul *target, size_t idx, struct sx126x_emul_cmd *cmd);

/**
 * @brief Get the faults the software made since the last sx126x_emul_clear_faults().
 *
 * @param target Emulator instance.
 *
 * @return Faults, see SX126X_EMUL_FAULT_BUSY and the following definitions.
 */
uint32_t sx126x_emul_get_faults(const struct emul *target);

/**
 * @brief Forget the faults.
 *
 * @param target Emulator instance.
 */
void sx126x_emul_clear_faults(const struct emul *target);

/**
 * @}
 */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DRIVERS_LORA_SX126X_EMUL_H_ */
