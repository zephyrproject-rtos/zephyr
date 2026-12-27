/*
 * Copyright (c) 2019 Manivannan Sadhasivam
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @ingroup lora_interface
 * @brief Main header file for LoRa driver API.
 */
#ifndef ZEPHYR_INCLUDE_DRIVERS_LORA_H_
#define ZEPHYR_INCLUDE_DRIVERS_LORA_H_

/**
 * @brief Interfaces for LoRa transceivers.
 * @defgroup lora_interface LoRa
 * @since 2.2
 * @version 0.9.0
 * @ingroup io_interfaces
 * @{
 */

#include <stdint.h>
#include <zephyr/kernel.h>
#include <zephyr/device.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief LoRa signal bandwidth
 *
 * This enumeration defines the bandwidth of a LoRa signal.
 *
 * The bandwidth determines how much spectrum is used to transmit data. Wider bandwidths enable
 * higher data rates but typically reduce sensitivity and range.
 */
enum lora_signal_bandwidth {
	BW_7_KHZ = 7,		/**< 7.81 kHz */
	BW_10_KHZ = 10,		/**< 10.42 kHz */
	BW_15_KHZ = 15,		/**< 15.63 kHz */
	BW_20_KHZ = 20,		/**< 20.83 kHz */
	BW_31_KHZ = 31,		/**< 31.25 kHz */
	BW_41_KHZ = 41,		/**< 41.67 kHz */
	BW_62_KHZ = 62,		/**< 62.5 kHz */
	BW_125_KHZ = 125,	/**< 125 kHz */
	BW_200_KHZ = 200,	/**< 203 kHz */
	BW_250_KHZ = 250,	/**< 250 kHz */
	BW_400_KHZ = 400,	/**< 406 kHz */
	BW_500_KHZ = 500,	/**< 500 kHz */
	BW_800_KHZ = 800,	/**< 812 kHz */
	BW_1000_KHZ = 1000,	/**< 1000 kHz */
	BW_1600_KHZ = 1600,	/**< 1625 kHz */
};

/**
 * @brief LoRa data-rate
 *
 * This enumeration represents the data rate of a LoRa signal, expressed as a Spreading Factor (SF).
 *
 * The Spreading Factor determines how many chirps are used to encode each symbol (2^SF chips per
 * symbol). Higher values result in lower data rates but increased range and robustness.
 */
enum lora_datarate {
	SF_5 = 5,	/**< Spreading factor 5 (fastest, shortest range) */
	SF_6 = 6,	/**< Spreading factor 6 */
	SF_7 = 7,	/**< Spreading factor 7 */
	SF_8 = 8,	/**< Spreading factor 8 */
	SF_9 = 9,	/**< Spreading factor 9 */
	SF_10 = 10,	/**< Spreading factor 10 */
	SF_11 = 11,	/**< Spreading factor 11 */
	SF_12 = 12,	/**< Spreading factor 12 (slowest, longest range) */
};

/**
 * @brief LoRa coding rate
 *
 * This enumeration defines the LoRa coding rate, used for forward error correction (FEC).
 *
 * The coding rate is expressed as 4/x, where a lower denominator (e.g., 4/5) means less redundancy,
 * resulting in a higher data rate but reduced robustness. Higher redundancy (e.g., 4/8) improves
 * error tolerance at the cost of data rate.
 */
enum lora_coding_rate {
	CR_4_5 = 1,  /**< Coding rate 4/5 (4 information bits, 1 error correction bit) */
	CR_4_6 = 2,  /**< Coding rate 4/6 (4 information bits, 2 error correction bits) */
	CR_4_7 = 3,  /**< Coding rate 4/7 (4 information bits, 3 error correction bits) */
	CR_4_8 = 4,  /**< Coding rate 4/8 (4 information bits, 4 error correction bits) */
};

/**
 * @brief Number of symbols used for Channel Activity Detection
 *
 * More symbols improve detection reliability at the cost of increased latency and power
 * consumption.
 */
enum lora_cad_symbol_num {
	LORA_CAD_SYMB_1 = 1,	/**< 1 symbol */
	LORA_CAD_SYMB_2 = 2,	/**< 2 symbols */
	LORA_CAD_SYMB_4 = 4,	/**< 4 symbols */
	LORA_CAD_SYMB_8 = 8,	/**< 8 symbols */
	LORA_CAD_SYMB_16 = 16,	/**< 16 symbols */
};

/**
 * @brief Channel Activity Detection mode
 *
 * Controls whether send/recv operations perform CAD before the actual
 * operation.
 */
enum lora_cad_mode {
	/** No CAD (default) */
	LORA_CAD_MODE_NONE = 0,

	/**
	 * CAD before receive: lora_recv() performs CAD first and
	 * returns 0 immediately if no activity is detected.
	 * For continuous low-power listening, prefer
	 * @ref lora_recv_duty_cycle_async instead.
	 */
	LORA_CAD_MODE_RX,

	/**
	 * Listen Before Talk: lora_send() performs CAD before
	 * transmitting and returns -EBUSY if the channel is busy.
	 */
	LORA_CAD_MODE_LBT,
};

/** @brief Gaussian filter applied to the GFSK transmit pulse */
enum lora_gfsk_pulse_shape {
	/** No filtering */
	LORA_GFSK_PULSE_SHAPE_NONE,
	/** Gaussian, BT = 0.3 */
	LORA_GFSK_PULSE_SHAPE_BT_0_3,
	/** Gaussian, BT = 0.5 */
	LORA_GFSK_PULSE_SHAPE_BT_0_5,
	/** Gaussian, BT = 0.7 */
	LORA_GFSK_PULSE_SHAPE_BT_0_7,
	/** Gaussian, BT = 1.0 */
	LORA_GFSK_PULSE_SHAPE_BT_1_0,
};

/** Longest sync word the GFSK modem will match on, in bytes */
#define LORA_GFSK_SYNC_WORD_MAX 8

/**
 * Longest preamble the GFSK modem will transmit, in bytes.
 *
 * A radio counts the preamble in bits over 16 bits, so a byte count past
 * this one does not fit.
 */
#define LORA_GFSK_PREAMBLE_MAX (UINT16_MAX / BITS_PER_BYTE)

/** Most bytes a GFSK packet length callback can take, see @ref lora_gfsk_packet_len_cb */
#define LORA_GFSK_PACKET_LEN_HDR_MAX 16U

/**
 * @brief Get the length of a received GFSK packet from its first bytes
 *
 * For framing whose length field the radio cannot read itself, for example a
 * length that is coded or whitened in software along with the rest of the
 * frame.
 *
 * Called by the driver in thread context, from its interrupt handling and with
 * the driver locked, while the packet is still coming in: it must return
 * quickly and must not call the LoRa API.
 *
 * @param dev       LoRa device
 * @param hdr       First bytes of the packet, as they were received
 * @param hdr_len   Number of bytes in @p hdr, @ref lora_modem_config_gfsk.packet_len_hdr
 * @param user_data @ref lora_modem_config_gfsk.packet_len_user_data
 * @return Length of the whole packet in bytes, @p hdr included, from @p hdr_len
 *         to 255, or to 65535 with @ref lora_modem_config_gfsk.rx_drain_cb, or a
 *         negative value to drop the packet and keep listening
 */
typedef int (*lora_gfsk_packet_len_cb)(const struct device *dev, const uint8_t *hdr, size_t hdr_len,
				       void *user_data);

/**
 * @brief Continue a GFSK packet while it is being sent
 *
 * For packets that are longer than the driver holds, or that are built while
 * they go out, such as a stream of frames timed against the end of the
 * transmission. The bytes given to lora_send() go out first, then the bytes
 * this callback gives, until it returns 0.
 *
 * Called by the driver in thread context with the driver locked: first from
 * lora_send() or lora_send_async(), before the transmission starts, to fill
 * the buffer of the driver, then from its interrupt handling whenever the
 * radio has room for more bytes. The driver can ask for bytes well before the
 * radio sends them: content timed against the air follows from the number of
 * bytes given, not from the time of the call. The callback must return
 * quickly and must not call the LoRa API. A callback that is too slow lets
 * the radio run out of data, and the transmission fails with -EIO.
 * lora_send() waits for the packet for a time the driver bounds:
 * lora_send_async() suits packets that take long to send.
 *
 * @param dev       LoRa device
 * @param buf       Where to write the next bytes of the packet
 * @param size      Room in @p buf, at least 1 byte
 * @param user_data @ref lora_modem_config_gfsk.tx_fill_user_data
 * @return Number of bytes written to @p buf, 0 to end the packet after the
 *         bytes given so far, or a negative value to abort the transmission,
 *         which then fails with -ECANCELED
 */
typedef int (*lora_gfsk_tx_fill_cb)(const struct device *dev, uint8_t *buf, size_t size,
				    void *user_data);

/**
 * @brief Take the bytes of a GFSK packet while it is received
 *
 * For packets that are longer than the driver holds, or decoded while they
 * come in. Gets all the bytes of each packet, in order, once
 * @ref lora_gfsk_packet_len_cb has given its length. The receive callback
 * then marks the end of the packet, with the first bytes of it, as many as
 * the driver holds, or drops it as usual.
 *
 * Called by the driver in thread context, from its interrupt handling and with
 * the driver locked, while the packet is still coming in: it must return
 * quickly and must not call the LoRa API. A callback that is too slow lets the
 * radio's buffer overflow, and the packet is lost.
 *
 * @param dev       LoRa device
 * @param data      Next bytes of the packet
 * @param len       Number of bytes in @p data
 * @param user_data @ref lora_modem_config_gfsk.rx_drain_user_data
 */
typedef void (*lora_gfsk_rx_drain_cb)(const struct device *dev, const uint8_t *data, size_t len,
				      void *user_data);

/**
 * @struct lora_modem_config_gfsk
 * Structure containing the configuration of a GFSK modem
 */
struct lora_modem_config_gfsk {
	/** Frequency in Hz to use for transceiving */
	uint32_t frequency;

	/** Bit rate in bits per second */
	uint32_t bitrate;

	/** Transmit frequency deviation in Hz */
	uint32_t freq_deviation;

	/**
	 * Receive bandwidth in Hz, measured across both sidebands.
	 *
	 * Radio datasheets state their channel filters this way, so a value
	 * copied from one needs no conversion. A regulation that states a
	 * single-sideband figure does: it is half of this.
	 *
	 * A radio offers a fixed set of filters, so the driver takes the
	 * narrowest one that is at least this wide, and refuses the
	 * configuration when it has none wide enough.
	 */
	uint32_t bandwidth;

	/** Pulse shaping filter */
	enum lora_gfsk_pulse_shape pulse_shape;

	/** Sync word to transmit and to match on */
	uint8_t sync_word[LORA_GFSK_SYNC_WORD_MAX];

	/**
	 * Sync word length in bytes; 0 leaves the sync word out. A driver may
	 * then receive no packets, and only measure the signal strength.
	 */
	uint8_t sync_word_len;

	/** Length of the preamble in bytes, at most @ref LORA_GFSK_PREAMBLE_MAX */
	uint16_t preamble_len;

	/**
	 * Optional. Preamble bytes the receiver must find before it looks for
	 * the sync word; 0 leaves the choice to the driver.
	 *
	 * A longer detector triggers less often on noise, after which the
	 * receiver can match the sync word on noise and miss a packet while it
	 * takes in one that is not there. It needs a longer preamble. A driver
	 * shortens the detector to the longest one it has, and to
	 * @ref preamble_len; without a preamble, the choice is left to the
	 * driver. A driver whose radio asks for it also keeps the detector
	 * shorter than the sync word, or off for a sync word of one byte. Not
	 * every driver supports it: one that does not ignores it.
	 */
	uint8_t preamble_detect_len;

	/**
	 * Errors the preamble detector tolerates, in chips of a quarter bit,
	 * 0 included, when @a preamble_detect_len is set; otherwise the driver
	 * chooses it too. A driver that cannot set it ignores it, and one that
	 * can refuses a tolerance it cannot set with -EINVAL.
	 */
	uint8_t preamble_detect_tol;

	/** TX-power in dBm to use for transmission */
	int8_t tx_power;

	/** Set to true for transmission, false for receiving */
	bool tx;

	/** Whiten the payload to keep the transmitted spectrum flat */
	bool whitening;

	/**
	 * Send and expect a fixed payload length rather than a length byte
	 * ahead of the payload
	 */
	bool fixed_len;

	/**
	 * Payload length in bytes, used only when @ref fixed_len is set.
	 *
	 * The frame carries no length byte, so the radio clocks out exactly
	 * this many bytes and a transmission of any other length is refused.
	 */
	uint8_t payload_len;

	/** Set to true to disable the CRC-16-CCITT over the payload */
	bool packet_crc_disable;

	/**
	 * Optional. Leave the length of a packet to the caller, for framing
	 * the radio does not know.
	 *
	 * The radio then neither sends nor reads a length byte: a transmission
	 * goes out as it is given, and a reception ends at the length this
	 * callback gets from the first @ref packet_len_hdr bytes. Not used with
	 * @ref fixed_len. The radio checks no CRC on such packets, and a driver
	 * can require @ref packet_crc_disable, and @ref whitening to be off: it
	 * refuses the configuration with -ENOTSUP otherwise. A driver can also
	 * refuse a duty cycled reception of such packets:
	 * lora_recv_duty_cycle() and lora_recv_duty_cycle_async() then return
	 * -ENOTSUP. Drivers that select CONFIG_LORA_HAS_GFSK_PACKET_LEN_CB
	 * support this callback, others refuse the configuration with -ENOTSUP.
	 */
	lora_gfsk_packet_len_cb packet_len_cb;

	/** User data passed to @ref packet_len_cb */
	void *packet_len_user_data;

	/**
	 * Number of bytes @ref packet_len_cb takes, 1 to
	 * @ref LORA_GFSK_PACKET_LEN_HDR_MAX
	 */
	uint8_t packet_len_hdr;

	/**
	 * Optional, with @ref packet_len_cb only. Continue the packets sent with
	 * lora_send() and lora_send_async() past the bytes given to them, with
	 * the bytes this callback gives, so that a packet can be longer than 255
	 * bytes. Some radios cannot send such a packet: lora_send() and
	 * lora_send_async() then return -ENOTSUP, before anything is on air.
	 * Drivers that select CONFIG_LORA_HAS_GFSK_STREAM support it, others
	 * refuse the configuration with -ENOTSUP.
	 */
	lora_gfsk_tx_fill_cb tx_fill_cb;

	/** User data passed to @ref tx_fill_cb */
	void *tx_fill_user_data;

	/**
	 * Optional, with @ref packet_len_cb only. Hand the bytes of the packets
	 * received to this callback as they come in, so that a packet can be
	 * longer than the driver holds. Drivers that select
	 * CONFIG_LORA_HAS_GFSK_STREAM support it, others refuse the configuration
	 * with -ENOTSUP.
	 */
	lora_gfsk_rx_drain_cb rx_drain_cb;

	/** User data passed to @ref rx_drain_cb */
	void *rx_drain_user_data;
};

/**
 * @struct lora_modem_config
 * Structure containing the configuration of a LoRa modem
 */
struct lora_modem_config {
	/** Frequency in Hz to use for transceiving */
	uint32_t frequency;

	/** The bandwidth to use for transceiving */
	enum lora_signal_bandwidth bandwidth;

	/** The data-rate to use for transceiving */
	enum lora_datarate datarate;

	/** The coding rate to use for transceiving */
	enum lora_coding_rate coding_rate;

	/** Length of the preamble */
	uint16_t preamble_len;

	/** TX-power in dBm to use for transmission */
	int8_t tx_power;

	/**
	 * Override 'public_network' with an explicit sync word.
	 * Not valid for the legacy loramac-node backend.
	 * Must be a value other than 0x00.
	 */
	uint8_t sync_word;

	/** Set to true for transmission, false for receiving */
	bool tx;

	/**
	 * Invert the In-Phase and Quadrature (IQ) signals. Normally this
	 * should be set to false. In advanced use-cases where a
	 * differentation is needed between "uplink" and "downlink" traffic,
	 * the IQ can be inverted to create two different channels on the
	 * same frequency
	 */
	bool iq_inverted;

	/**
	 * Sets the sync-byte to use:
	 *  - false: for using the private network sync-byte
	 *  - true:  for using the public network sync-byte
	 * The public network sync-byte is only intended for advanced usage.
	 * Normally the private network sync-byte should be used for peer
	 * to peer communications and the LoRaWAN APIs should be used for
	 * interacting with a public network.
	 */
	bool public_network;

	/** Set to true to disable the 16-bit payload CRC */
	bool packet_crc_disable;

	/** Set to true to disable the explicit lora header */
	bool explicit_header_disable;

	/**
	 * Fixed packet length when explicit lora header is disabled.
	 * Make sure that @a data_len from @ref lora_send and @ref lora_send_async
	 * matches this setting. Otherwise @c -EINVAL is returned.
	 * Ignored when @c explicit_header_disable is false.
	 */
	uint8_t implicit_packet_length;

	/** Channel Activity Detection parameters. */
	struct {
		/** CAD mode. See @ref lora_cad_mode for details. */
		enum lora_cad_mode mode;

		/** Number of symbols for CAD detection. 0 = driver default. */
		enum lora_cad_symbol_num symbol_num;

		/**
		 * Detection peak threshold (hardware-specific, dimensionless).
		 * Passed directly to the radio. 0 = auto-derive from SF/BW.
		 */
		uint8_t detection_peak;

		/**
		 * Minimum detection threshold (hardware-specific, dimensionless).
		 * Passed directly to the radio. 0 = auto-derive from SF/BW.
		 */
		uint8_t detection_minimum;
	} cad;
};

/**
 * @def_driverbackendgroup{LoRa,lora_interface}
 * @ingroup lora_interface
 * @{
 */

/**
 * @brief Callback API for receiving data asynchronously
 *
 * @see lora_recv() for argument descriptions.
 */
typedef void (*lora_recv_cb)(const struct device *dev, uint8_t *data, uint16_t size,
			     int16_t rssi, int8_t snr, void *user_data);

/**
 * @brief Callback API for channel activity detection asynchronously
 *
 * @param dev               LoRa device
 * @param activity_detected true if LoRa activity was detected on the channel
 * @param user_data         User data passed to @ref lora_cad_async
 */
typedef void (*lora_cad_cb)(const struct device *dev, bool activity_detected,
			    void *user_data);

/**
 * @brief Callback API for configuring the LoRa module
 *
 * @see lora_config() for argument descriptions.
 */
typedef int (*lora_api_config)(const struct device *dev,
			       const struct lora_modem_config *config);

/**
 * @brief Callback API for configuring the GFSK modem
 *
 * @see lora_config_gfsk() for argument descriptions.
 */
typedef int (*lora_api_config_gfsk)(const struct device *dev,
				    const struct lora_modem_config_gfsk *config);

/**
 * @brief Callback API for querying packet airtime
 *
 * @see lora_airtime() for argument descriptions.
 */
typedef uint32_t (*lora_api_airtime)(const struct device *dev, uint32_t data_len);

/**
 * @brief Callback API for sending data over LoRa
 *
 * @see lora_send() for argument descriptions.
 */
typedef int (*lora_api_send)(const struct device *dev,
			     uint8_t *data, uint32_t data_len);

/**
 * @brief Callback API for sending data asynchronously over LoRa
 *
 * @see lora_send_async() for argument descriptions.
 */
typedef int (*lora_api_send_async)(const struct device *dev,
				   uint8_t *data, uint32_t data_len,
				   struct k_poll_signal *async);

/**
 * @brief Callback API for receiving data over LoRa
 *
 * @see lora_recv() for argument descriptions.
 */
typedef int (*lora_api_recv)(const struct device *dev, uint8_t *data,
			     uint8_t size,
			     k_timeout_t timeout, int16_t *rssi, int8_t *snr);

/**
 * @brief Callback API for receiving data asynchronously over LoRa
 *
 * @param dev Modem to receive data on.
 * @param cb Callback to run on receiving data.
 * @param user_data User data passed to callback
 */
typedef int (*lora_api_recv_async)(const struct device *dev, lora_recv_cb cb,
			     void *user_data);

/**
 * @brief Callback API for channel activity detection
 *
 * @see lora_cad() for argument descriptions.
 */
typedef int (*lora_api_cad)(const struct device *dev, k_timeout_t timeout);

/**
 * @brief Callback API for channel activity detection asynchronously
 *
 * @see lora_cad_async() for argument descriptions.
 */
typedef int (*lora_api_cad_async)(const struct device *dev, lora_cad_cb cb,
				  void *user_data);

/**
 * @brief Callback API for reading the instantaneous RSSI
 *
 * @see lora_rssi() for argument descriptions.
 */
typedef int (*lora_api_rssi)(const struct device *dev, int16_t *rssi);

/**
 * @typedef lora_api_keep_awake()
 * @brief Callback API for keeping the radio awake between operations
 *
 * @see lora_keep_awake() for argument descriptions.
 */
typedef int (*lora_api_keep_awake)(const struct device *dev, bool enable);

/**
 * @typedef lora_api_recv_duty_cycle()
 * @brief Callback API for blocking receive with duty cycling
 *
 * @see lora_recv_duty_cycle() for argument descriptions.
 */
typedef int (*lora_api_recv_duty_cycle)(const struct device *dev,
					k_timeout_t rx_period,
					k_timeout_t sleep_period,
					uint8_t *data, uint8_t size,
					k_timeout_t timeout,
					int16_t *rssi, int8_t *snr);

/**
 * @typedef lora_api_recv_duty_cycle_async()
 * @brief Callback API for receive duty cycling (wake-on-radio)
 *
 * @see lora_recv_duty_cycle_async() for argument descriptions.
 */
typedef int (*lora_api_recv_duty_cycle_async)(const struct device *dev,
					      k_timeout_t rx_period,
					      k_timeout_t sleep_period,
					      lora_recv_cb cb, void *user_data);

/**
 * @brief Callback API for transmitting a continuous wave
 *
 * @see lora_test_cw() for argument descriptions.
 */
typedef int (*lora_api_test_cw)(const struct device *dev, uint32_t frequency,
				int8_t tx_power, uint16_t duration);

/**
 * @driver_ops{LoRa}
 */
__subsystem struct lora_driver_api {
	/** @driver_ops_mandatory @copybrief lora_config */
	lora_api_config config;
	/** @driver_ops_optional @copybrief lora_config_gfsk */
	lora_api_config_gfsk config_gfsk;
	/** @driver_ops_mandatory @copybrief lora_airtime */
	lora_api_airtime airtime;
	/** @driver_ops_mandatory @copybrief lora_send */
	lora_api_send send;
	/** @driver_ops_mandatory @copybrief lora_send_async */
	lora_api_send_async send_async;
	/** @driver_ops_mandatory @copybrief lora_recv */
	lora_api_recv recv;
	/** @driver_ops_mandatory @copybrief lora_recv_async */
	lora_api_recv_async recv_async;
	/** @driver_ops_optional @copybrief lora_cad */
	lora_api_cad cad;
	/** @driver_ops_optional @copybrief lora_cad_async */
	lora_api_cad_async cad_async;
	/** @driver_ops_optional @copybrief lora_rssi */
	lora_api_rssi rssi;
	/** @driver_ops_optional @copybrief lora_recv_duty_cycle_async */
	lora_api_recv_duty_cycle_async recv_duty_cycle_async;
	/** @driver_ops_optional @copybrief lora_recv_duty_cycle */
	lora_api_recv_duty_cycle recv_duty_cycle;
	/** @driver_ops_optional @copybrief lora_test_cw */
	lora_api_test_cw test_cw;
	/** @driver_ops_optional @copybrief lora_keep_awake */
	lora_api_keep_awake keep_awake;
};

/** @} */

/**
 * @brief Configure the LoRa modem
 *
 * LoRa configuration overrides any previous GFSK configuration from @ref lora_config_gfsk.
 *
 * @param dev     LoRa device
 * @param config  Data structure containing the intended configuration for the
		  modem
 * @return 0 on success, negative on error
 */
static inline int lora_config(const struct device *dev,
			      const struct lora_modem_config *config)
{
	return DEVICE_API_GET(lora, dev)->config(dev, config);
}

/**
 * @brief Configure the GFSK modem
 *
 * GFSK configuration overrides any previous LoRa configuration from @ref lora_config.
 *
 * @param dev     LoRa device
 * @param config  Data structure containing the intended configuration for the
		  modem
 * @return 0 on success, -ENOSYS if the driver has no GFSK modem, negative on
 *	   error
 */
static inline int lora_config_gfsk(const struct device *dev,
				   const struct lora_modem_config_gfsk *config)
{
	const struct lora_driver_api *api = DEVICE_API_GET(lora, dev);

	if (api->config_gfsk == NULL) {
		return -ENOSYS;
	}

	return api->config_gfsk(dev, config);
}

/**
 * @brief Query the airtime of a packet with a given length
 *
 * @note Uses the current radio configuration from @ref lora_config
 *
 * @param dev       LoRa device
 * @param data_len  Length of the data
 * @return Airtime of packet in milliseconds
 */
static inline uint32_t lora_airtime(const struct device *dev, uint32_t data_len)
{
	return DEVICE_API_GET(lora, dev)->airtime(dev, data_len);
}

/**
 * @brief Send data over LoRa
 *
 * @note This blocks until transmission is complete.
 * @note When cad.mode is LORA_CAD_MODE_LBT, performs CAD before transmitting.
 *       Returns -EBUSY if the channel is busy.
 *
 * @param dev       LoRa device
 * @param data      Data to be sent
 * @param data_len  Length of the data to be sent
 * @retval 0 Success
 * @retval -ENOTSUP The radio cannot send a packet this long, see
 *         @ref lora_modem_config_gfsk.tx_fill_cb
 * @return Another negative errno value on other failures
 */
static inline int lora_send(const struct device *dev,
			    uint8_t *data, uint32_t data_len)
{
	return DEVICE_API_GET(lora, dev)->send(dev, data, data_len);
}

/**
 * @brief Asynchronously send data over LoRa
 *
 * @note This returns immediately after starting transmission, and locks
 *       the LoRa modem until the transmission completes.
 * @note When cad.mode is LORA_CAD_MODE_LBT, performs CAD before transmitting.
 *       The signal result carries -EBUSY if the channel is busy.
 *
 * @param dev       LoRa device
 * @param data      Data to be sent
 * @param data_len  Length of the data to be sent
 * @param async A pointer to a valid and ready to be signaled
 *        struct k_poll_signal. (Note: if NULL this function will not
 *        notify the end of the transmission).
 * @retval 0 Success
 * @retval -ENOTSUP The radio cannot send a packet this long, see
 *         @ref lora_modem_config_gfsk.tx_fill_cb
 * @return Another negative errno value on other failures
 */
static inline int lora_send_async(const struct device *dev,
				  uint8_t *data, uint32_t data_len,
				  struct k_poll_signal *async)
{
	return DEVICE_API_GET(lora, dev)->send_async(dev, data, data_len, async);
}

/**
 * @brief Receive data over LoRa
 *
 * @note This is a blocking call.
 * @note When cad.mode is LORA_CAD_MODE_RX, performs CAD before receiving.
 *       Returns 0 immediately if no activity is detected.
 *
 * @param dev       LoRa device
 * @param data      Buffer to hold received data
 * @param size      Size of the buffer to hold the received data. Max size
		    allowed is 255.
 * @param timeout   Duration to wait for a packet.
 * @param rssi      RSSI of received data
 * @param snr       SNR of received data
 * @return Length of the data received on success, negative on error
 */
static inline int lora_recv(const struct device *dev, uint8_t *data,
			    uint8_t size,
			    k_timeout_t timeout, int16_t *rssi, int8_t *snr)
{
	return DEVICE_API_GET(lora, dev)->recv(dev, data, size, timeout, rssi, snr);
}

/**
 * @brief Receive data asynchronously over LoRa
 *
 * Receive packets continuously under the configuration previously setup
 * by @ref lora_config.
 *
 * Reception is cancelled by calling this function again with @p cb = NULL.
 * This can be done within the callback handler.
 *
 * @param dev Modem to receive data on.
 * @param cb Callback to run on receiving data. If NULL, any pending
 *	     asynchronous receptions will be cancelled.
 * @param user_data User data passed to callback
 * @return 0 when reception successfully setup, negative on error
 */
static inline int lora_recv_async(const struct device *dev, lora_recv_cb cb,
			       void *user_data)
{
	return DEVICE_API_GET(lora, dev)->recv_async(dev, cb, user_data);
}

/**
 * @brief Perform Channel Activity Detection
 *
 * Checks whether a LoRa signal is present on the channel using the modem
 * configuration previously set by @ref lora_config (including CAD parameters).
 *
 * @note This is a blocking call.
 *
 * @param dev      LoRa device
 * @param timeout  Maximum time to wait for CAD to complete
 * @return 0 if no activity detected (channel free)
 * @return 1 if activity detected (channel busy)
 * @return -EBUSY if the modem is in use
 * @return -ETIMEDOUT if the operation timed out
 * @return negative on other errors
 */
static inline int lora_cad(const struct device *dev, k_timeout_t timeout)
{
	const struct lora_driver_api *api = DEVICE_API_GET(lora, dev);

	if (api->cad == NULL) {
		return -ENOSYS;
	}

	return api->cad(dev, timeout);
}

/**
 * @brief Perform Channel Activity Detection asynchronously
 *
 * Starts a single CAD operation using the CAD parameters from
 * @ref lora_config. When complete, invokes @p cb with the result.
 *
 * Cancel a pending operation by calling this function again with
 * @p cb = NULL.
 *
 * @param dev        LoRa device
 * @param cb         Callback invoked on completion. NULL to cancel.
 * @param user_data  User data passed to callback
 * @return 0 on success, negative on error
 */
static inline int lora_cad_async(const struct device *dev, lora_cad_cb cb,
				 void *user_data)
{
	const struct lora_driver_api *api = DEVICE_API_GET(lora, dev);

	if (api->cad_async == NULL) {
		return -ENOSYS;
	}

	return api->cad_async(dev, cb, user_data);
}

/**
 * @brief Read the instantaneous RSSI of the current channel
 *
 * Samples the receiver's signal strength once, at the bandwidth configured by
 * @ref lora_config or @ref lora_config_gfsk.
 *
 * The level is only valid once the receiver has settled. If the reception has
 * only just started, a driver that knows how long this takes blocks until
 * then, so that the value read is a settled one. A driver that does not know it
 * returns what the radio reports, which can be too low right after the start.
 *
 * The radio must already be receiving, set up by @ref lora_recv_async. The
 * value read outside of receive mode is undefined; the driver does not detect
 * this.
 *
 * @param dev  LoRa device
 * @param rssi Sampled level in dBm
 * @return 0 on success
 * @return -EBUSY if the modem is in use
 * @return -ENOSYS if the operation is not supported by the driver
 * @return negative on other errors
 */
static inline int lora_rssi(const struct device *dev, int16_t *rssi)
{
	const struct lora_driver_api *api = DEVICE_API_GET(lora, dev);

	if (api->rssi == NULL) {
		return -ENOSYS;
	}

	return api->rssi(dev, rssi);
}

/**
 * @brief Keep the radio awake between operations
 *
 * A driver may put the radio to sleep once an operation is over, and wake it
 * for the next one, which then waits for the radio's oscillator to start. While
 * kept awake, the radio stays in standby between operations instead: the next
 * one starts at once, for the standby current meanwhile. This suits a protocol
 * that runs operations shortly after one another, such as a clear channel
 * assessment and the transmission that follows it.
 *
 * This does not wake a radio that is asleep: the first operation after it still
 * waits for the oscillator, and the radio stays in standby from the end of that
 * operation on.
 *
 * It may be called while an operation runs: the operation is not affected, and
 * the radio sleeps or stays in standby as set when it ends.
 *
 * @param dev    LoRa device
 * @param enable true to keep the radio awake, false to let it sleep again, at
 *               once if it has no operation
 * @retval 0 Success
 * @retval -ENOSYS Driver does not implement the operation
 * @return Another negative errno value on other failures
 */
static inline int lora_keep_awake(const struct device *dev, bool enable)
{
	const struct lora_driver_api *api = DEVICE_API_GET(lora, dev);

	if (api->keep_awake == NULL) {
		return -ENOSYS;
	}

	return api->keep_awake(dev, enable);
}

/**
 * @brief Perform energy-detection carrier sense
 *
 * Puts the radio into receive mode and samples the RSSI repeatedly for
 * @p duration. The channel is reported busy as soon as one sample reaches
 * @p rssi_threshold, and clear if the window elapses without that happening.
 *
 * Unlike @ref lora_cad this reacts to any energy on the channel, not only to
 * a LoRa preamble. Sensing happens at the bandwidth the modem was last set
 * to, by @ref lora_config or @ref lora_config_gfsk.
 *
 * @note This is a blocking call.
 *
 * @param dev            LoRa device
 * @param rssi_threshold Level in dBm at or above which the channel is busy
 * @param duration       Carrier sense window, neither K_NO_WAIT nor K_FOREVER
 * @return 0 if the channel is clear
 * @return 1 if the channel is busy
 * @return -EINVAL if @p duration is K_NO_WAIT or K_FOREVER
 * @return -EBUSY if the modem is in use
 * @return -ENOSYS if the driver supports neither RSSI nor asynchronous receive
 * @return negative on other errors
 */
int lora_energy_detect(const struct device *dev, int16_t rssi_threshold, k_timeout_t duration);

/**
 * @brief Receive data using duty cycling (wake-on-radio)
 *
 * The radio autonomously alternates between sleep and listening for
 * a LoRa preamble. Blocks until a valid packet is received or the
 * operation times out, then stops the duty cycle.
 *
 * @note This is a blocking call.
 *
 * The transmitter must use a preamble longer than
 * (@p sleep_period + @p rx_period) to guarantee detection.
 *
 * @param dev           LoRa device
 * @param rx_period     Listen window duration
 * @param sleep_period  Sleep duration between listen windows
 * @param data          Buffer to hold received data
 * @param size          Size of the buffer. Max 255.
 * @param timeout       Duration to wait for a packet
 * @param rssi          RSSI of received data
 * @param snr           SNR of received data
 * @return Length of the data received on success, negative on error
 */
static inline int lora_recv_duty_cycle(const struct device *dev,
				       k_timeout_t rx_period,
				       k_timeout_t sleep_period,
				       uint8_t *data, uint8_t size,
				       k_timeout_t timeout,
				       int16_t *rssi, int8_t *snr)
{
	const struct lora_driver_api *api = DEVICE_API_GET(lora, dev);

	if (api->recv_duty_cycle == NULL) {
		return -ENOSYS;
	}

	return api->recv_duty_cycle(dev, rx_period, sleep_period,
				    data, size, timeout, rssi, snr);
}

/**
 * @brief Start receive duty cycling (wake-on-radio)
 *
 * The radio autonomously alternates between sleep and listening for
 * a LoRa preamble. When a valid packet is received, @p cb is invoked.
 * The duty cycle continues until cancelled by calling this function
 * with @p cb = NULL.
 *
 * The transmitter must use a preamble longer than
 * (@p sleep_period + @p rx_period) to guarantee detection.
 *
 * @param dev           LoRa device
 * @param rx_period     Listen window duration
 * @param sleep_period  Sleep duration between listen windows
 * @param cb            Callback on packet reception. NULL to cancel.
 * @param user_data     User data passed to callback
 * @return 0 on success, negative on error
 */
static inline int lora_recv_duty_cycle_async(const struct device *dev,
					     k_timeout_t rx_period,
					     k_timeout_t sleep_period,
					     lora_recv_cb cb, void *user_data)
{
	const struct lora_driver_api *api = DEVICE_API_GET(lora, dev);

	if (api->recv_duty_cycle_async == NULL) {
		return -ENOSYS;
	}

	return api->recv_duty_cycle_async(dev, rx_period, sleep_period, cb, user_data);
}

/**
 * @brief Transmit an unmodulated continuous wave at a given frequency
 *
 * @note Only use this functionality in a test setup where the
 * transmission does not interfere with other devices.
 *
 * @param dev       LoRa device
 * @param frequency Output frequency (Hertz)
 * @param tx_power  TX power (dBm)
 * @param duration  Transmission duration in seconds.
 * @return 0 on success, negative on error
 */
static inline int lora_test_cw(const struct device *dev, uint32_t frequency,
			       int8_t tx_power, uint16_t duration)
{
	const struct lora_driver_api *api = DEVICE_API_GET(lora, dev);

	if (api->test_cw == NULL) {
		return -ENOSYS;
	}

	return api->test_cw(dev, frequency, tx_power, duration);
}

#ifdef __cplusplus
}
#endif

/**
 * @}
 */

#endif	/* ZEPHYR_INCLUDE_DRIVERS_LORA_H_ */
