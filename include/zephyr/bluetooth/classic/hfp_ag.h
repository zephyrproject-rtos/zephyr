/** @file
 *  @brief Handsfree Profile Audio Gateway handling.
 */

/*
 * Copyright (c) 2015-2016 Intel Corporation
 * Copyright 2023-2024 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef ZEPHYR_INCLUDE_BLUETOOTH_CLASSIC_HFP_AG_H_
#define ZEPHYR_INCLUDE_BLUETOOTH_CLASSIC_HFP_AG_H_

/**
 * @brief Hands Free Profile - Audio Gateway (HFP-AG)
 * @defgroup bt_hfp_ag Hands Free Profile - Audio Gateway (HFP-AG)
 * @ingroup bluetooth
 * @{
 */

#include <zephyr/bluetooth/bluetooth.h>

#ifdef __cplusplus
extern "C" {
#endif

/* HFP AG Indicators */
enum bt_hfp_ag_indicator {
	BT_HFP_AG_SERVICE_IND = 0,    /* Service availability indicator */
	BT_HFP_AG_CALL_IND = 1,       /* call status indicator */
	BT_HFP_AG_CALL_SETUP_IND = 2, /* Call set up status indicator */
	BT_HFP_AG_CALL_HELD_IND = 3,  /* Call hold status indicator */
	BT_HFP_AG_SIGNAL_IND = 4,    /* Signal strength indicator */
	BT_HFP_AG_ROAM_IND = 5,       /* Roaming status indicator */
	BT_HFP_AG_BATTERY_IND = 6,    /* Battery change indicator */
	BT_HFP_AG_IND_MAX             /* Indicator MAX value */
};

/* HFP CODEC */
#define BT_HFP_AG_CODEC_CVSD    0x01
#define BT_HFP_AG_CODEC_MSBC    0x02
#define BT_HFP_AG_CODEC_LC3_SWB 0x03

/**
 * @struct bt_hfp_ag
 * @brief HFP AG structure
 */
struct bt_hfp_ag;

/**
 * @struct bt_hfp_ag_call
 * @brief HFP AG call structure
 */
struct bt_hfp_ag_call;

/** @typedef bt_hfp_ag_query_subscriber_func_t
 *  @brief Query subscriber number callback function
 *
 *  When AG wants to send subscriber number information, all information
 *  will be passed through the callback. And the subscriber number
 *  information will be sent out in this function.
 *
 *  @param ag HFP AG object.
 *  @param number Subscriber number.
 *  @param type Type of subscriber number specifies the format of the phone number provided,
 *              and can be one of the following values:
 *              - values 128-143: The phone number format may be a national or international
 *                format, and may contain prefix and/or escape digits. No changes on the number
 *                presentation are required.
 *              - values 144-159: The phone number format is an international number, including
 *                the country code prefix. If the plus sign ("+") is not included as part of the
 *                number and shall be added by the AG as needed.
 *              - values 160-175: National number. No prefix nor escape digits included.
 *  @param service Service of subscriber number indicates which service this phone number relates
 *                 to. Shall be either 4 (voice) or 5 (fax).
 *
 *  @return 0 if should continue to the next subscriber number information.
 *  @return negative value to stop.
 */
typedef int (*bt_hfp_ag_query_subscriber_func_t)(struct bt_hfp_ag *ag, char *number, uint8_t type,
						 uint8_t service);

/* HF indicators */
enum hfp_ag_hf_indicators {
	HFP_AG_ENHANCED_SAFETY_IND = 1, /* Enhanced Safety */
	HFP_AG_BATTERY_LEVEL_IND = 2,   /* Remaining level of Battery */
};

/* The status of the call */
enum __packed bt_hfp_ag_call_status {
	BT_HFP_AG_CALL_STATUS_ACTIVE = 0,       /* Call is active */
	BT_HFP_AG_CALL_STATUS_HELD = 1,         /* Call is on hold */
	BT_HFP_AG_CALL_STATUS_DIALING = 2,      /* Outgoing call is being dialed */
	BT_HFP_AG_CALL_STATUS_ALERTING = 3,     /* Outgoing call is being alerted */
	BT_HFP_AG_CALL_STATUS_INCOMING = 4,     /* Incoming call is came */
	BT_HFP_AG_CALL_STATUS_WAITING = 5,      /* Incoming call is waiting */
	BT_HFP_AG_CALL_STATUS_INCOMING_HELD = 6 /* Call held by Response and Hold */
};

/* The direction of the call */
enum __packed bt_hfp_ag_call_dir {
	BT_HFP_AG_CALL_DIR_OUTGOING = 0, /* It is a outgoing call */
	BT_HFP_AG_CALL_DIR_INCOMING = 1, /* It is a incoming call */
};

/** @brief The ongoing call
 *
 *  @param number Phone number terminated with '\0' of the call.
 *  @param type Specify the format of the phone number.
 *  @param dir Call direction.
 *  @param status The status of the call.
 */
struct bt_hfp_ag_ongoing_call {
	char number[CONFIG_BT_HFP_AG_PHONE_NUMBER_MAX_LEN + 1];
	uint8_t type;
	enum bt_hfp_ag_call_dir dir;
	enum bt_hfp_ag_call_status status;
};

/** @brief HFP profile AG application callback */
struct bt_hfp_ag_cb {
	/** HF AG connected callback to application
	 *
	 *  If this callback is provided it will be called whenever the
	 *  AG connection completes.
	 *
	 *  @param conn Connection object.
	 *  @param ag HFP AG object.
	 */
	void (*connected)(struct bt_conn *conn, struct bt_hfp_ag *ag);
	/** HF disconnected callback to application
	 *
	 *  If this callback is provided it will be called whenever the
	 *  connection gets disconnected, including when a connection gets
	 *  rejected or cancelled or any error in SLC establishment.
	 *
	 *  @param ag HFP AG object.
	 */
	void (*disconnected)(struct bt_hfp_ag *ag);
	/** HF SCO/eSCO connected Callback
	 *
	 *  If this callback is provided it will be called whenever the
	 *  SCO/eSCO connection completes.
	 *
	 *  @param ag HFP AG object.
	 *  @param sco_conn SCO/eSCO Connection object.
	 */
	void (*sco_connected)(struct bt_hfp_ag *ag, struct bt_conn *sco_conn);
	/** HF SCO/eSCO disconnected Callback
	 *
	 *  If this callback is provided it will be called whenever the
	 *  SCO/eSCO connection gets disconnected.
	 *
	 *  @param conn SCO/eSCO Connection object.
	 *  @param reason BT_HCI_ERR_* reason for the disconnection.
	 */
	void (*sco_disconnected)(struct bt_conn *sco_conn, uint8_t reason);

	/** Get indicator values callback
	 *
	 *  If this callback is provided it will be called whenever the AG needs to provide current
	 *  indicator values to the HF.
	 *  This typically occurs when the HF sends `AT+CIND?` command to query the current status
	 *  of AG indicators.
	 *
	 *  The application should populate the indicator values through the provided pointers. All
	 *  indicator values should be set according to the current status of the AG.
	 *
	 *  @param ag HFP AG object.
	 *  @param service Pointer to store service availability indicator value.
	 *                 0 = service is not available, 1 = service is available.
	 *  @param strength Pointer to store signal strength indicator value.
	 *                Range: 0-5 (0 = no signal, 5 = maximum signal).
	 *  @param roam Pointer to store roaming status indicator value.
	 *              0 = not roaming, 1 = roaming.
	 *  @param battery Pointer to store battery level indicator value.
	 *                 Range: 0-5 (0 = battery exhausted, 5 = battery full).
	 *
	 *  @note The AG is in SLC establishment phase. The AG callback `connected()` is not
	 *        notified at this time.
	 *
	 *  @note If the callback is not provided by the application or the returned error is no
	 *        zero, the value of these all indicators will be set to 0 by default. And the
	 *        specific can be set and notified by calling the dedicated function. Such as
	 *        `service availability indicator value` can be set by calling the function
	 *        `bt_hfp_ag_service_availability()`. The `signal strength value` can be set
	 *        by calling `bt_hfp_ag_signal_strength()`, and so on.
	 *
	 *  @return 0 in case of success or negative value in case of error.
	 */
	int (*get_indicator_value)(struct bt_hfp_ag *ag, uint8_t *service, uint8_t *strength,
				   uint8_t *roam, uint8_t *battery);

	/** Get ongoing call information Callback
	 *
	 *  If this callback is provided it will be called whenever the AT command `AT+CIND?` is
	 *  received from HF has been sent.
	 *  After the callback notified, the ongoing calls should be set via function
	 *  `bt_hfp_ag_ongoing_calls()` within the timeout
	 *  @kconfig{CONFIG_BT_HFP_AG_GET_ONGOING_CALL_TIMEOUT}.
	 *
	 *  @param ag HFP AG object.
	 *
	 *  @note The AG is in SLC establishment phase. The AG callback `connected()` is not
	 *        notified at this time.
	 *
	 *  @return 0 in case of success. The response `+CIND` will be sent after the function
	 *          `bt_hfp_ag_ongoing_calls()` called or after the time exceeds
	 *          @kconfig{CONFIG_BT_HFP_AG_GET_ONGOING_CALL_TIMEOUT}. Or negative value in case
	 *          of error. The response `+CIND` will be replied immediately.
	 */
	int (*get_ongoing_call)(struct bt_hfp_ag *ag);

	/** HF memory dialing request Callback
	 *
	 *  If this callback is provided it will be called whenever a
	 *  new call is requested with memory dialing from HF.
	 *  Get the phone number according to the given AG memory location.
	 *
	 *  @param ag HFP AG object.
	 *  @param location AG memory location
	 *  @param number Dialing number
	 *
	 *  @return 0 in case of success or negative value in case of error.
	 */
	int (*memory_dial)(struct bt_hfp_ag *ag, const char *location, char **number);

	/** HF phone number calling request Callback
	 *
	 *  If this callback is provided it will be called whenever a
	 *  new call is requested with specific phone number from HF.
	 *  When the callback is triggered, the application needs to start
	 *  dialing the number with the passed phone number.
	 *  If the callback is invalid, the phone number dialing from HF
	 *  cannot be supported.
	 *
	 *  @param ag HFP AG object.
	 *  @param number Dialing number
	 *
	 *  @return 0 in case of success or negative value in case of error.
	 */
	int (*number_call)(struct bt_hfp_ag *ag, const char *number);

	/** HF last number redial request Callback
	 *
	 *  If this callback is provided it will be called whenever a
	 *  last number redial request is received from HF via `AT+BLDN` command.
	 *  When the callback is triggered, the application needs to provide
	 *  the last dialed phone number.
	 *  If the callback is invalid, the last number redial from HF
	 *  cannot be supported.
	 *
	 *  The application should:
	 *  1. Retrieve the last dialed phone number from its call history
	 *  2. Copy the phone number to the provided buffer
	 *
	 *  @param ag HFP AG object.
	 *  @param number Buffer to store the last dialed phone number.
	 *                The buffer size is @kconfig{CONFIG_BT_HFP_AG_PHONE_NUMBER_MAX_LEN} + 1,
	 *                and should be null-terminated.
	 *
	 *  @return 0 in case of success or negative value in case of error.
	 *          If successful, the AG will proceed with the call setup procedure.
	 *          If error, an ERROR response will be sent to HF.
	 */
	int (*redial)(struct bt_hfp_ag *ag, char number[CONFIG_BT_HFP_AG_PHONE_NUMBER_MAX_LEN + 1]);

	/** HF outgoing Callback
	 *
	 *  If this callback is provided it will be called whenever a
	 *  new call is outgoing.
	 *
	 *  @param ag HFP AG object.
	 *  @param call HFP AG call object.
	 *  @param number Dialing number
	 */
	void (*outgoing)(struct bt_hfp_ag *ag, struct bt_hfp_ag_call *call, const char *number);

	/** HF incoming Callback
	 *
	 *  If this callback is provided it will be called whenever a
	 *  new call is incoming.
	 *
	 *  @param ag HFP AG object.
	 *  @param call HFP AG call object.
	 *  @param number Incoming number
	 */
	void (*incoming)(struct bt_hfp_ag *ag, struct bt_hfp_ag_call *call, const char *number);

	/** HF incoming call is held Callback
	 *
	 *  If this callback is provided it will be called whenever the
	 *  incoming call is held but not accepted.
	 *
	 *  @param call HFP AG call object.
	 */
	void (*incoming_held)(struct bt_hfp_ag_call *call);

	/** HF ringing Callback
	 *
	 *  If this callback is provided it will be called whenever the
	 *  call is in the ringing
	 *
	 *  @param call HFP AG call object.
	 *  @param in_band true - in-band ringing, false - No in-band ringing
	 */
	void (*ringing)(struct bt_hfp_ag_call *call, bool in_band);

	/** HF call accept Callback
	 *
	 *  If this callback is provided it will be called whenever the
	 *  call is accepted.
	 *
	 *  @param call HFP AG call object.
	 */
	void (*accept)(struct bt_hfp_ag_call *call);

	/** HF call held Callback
	 *
	 *  If this callback is provided it will be called whenever the
	 *  call is held.
	 *
	 *  @param call HFP AG call object.
	 */
	void (*held)(struct bt_hfp_ag_call *call);

	/** HF call retrieve Callback
	 *
	 *  If this callback is provided it will be called whenever the
	 *  call is retrieved.
	 *
	 *  @param call HFP AG call object.
	 */
	void (*retrieve)(struct bt_hfp_ag_call *call);

	/** HF call reject Callback
	 *
	 *  If this callback is provided it will be called whenever the
	 *  call is rejected.
	 *
	 *  @param call HFP AG call object.
	 */
	void (*reject)(struct bt_hfp_ag_call *call);

	/** HF call terminate Callback
	 *
	 *  If this callback is provided it will be called whenever the
	 *  call is terminated.
	 *
	 *  @param call HFP AG call object.
	 */
	void (*terminate)(struct bt_hfp_ag_call *call);

	/** Supported codec Ids callback
	 *
	 *  If this callback is provided it will be called whenever the
	 *  supported codec ids are updated.
	 *
	 *  @param ag HFP AG object.
	 *  @param ids Bitmap of supported codec IDs.
	 */
	void (*codec)(struct bt_hfp_ag *ag, uint32_t ids);

	/** Codec negotiate callback
	 *
	 *  If this callback is provided it will be called whenever the
	 *  codec negotiation succeeded or failed.
	 *
	 *  @param ag HFP AG object.
	 *  @param err Result of codec negotiation.
	 */
	void (*codec_negotiate)(struct bt_hfp_ag *ag, int err);

	/** Audio connection request callback
	 *
	 *  If this callback is provided it will be called whenever the
	 *  audio connection request is triggered by HF.
	 *  When AT+BCC AT command received, it means the procedure of
	 *  establishment of audio connection is triggered by HF.
	 *  If the callback is provided by application, AG needs to
	 *  start the codec connection procedure by calling
	 *  function `bt_hfp_ag_audio_connect` in application layer.
	 *  Or, the codec connection procedure will be started with
	 *  default codec id `BT_HFP_AG_CODEC_CVSD`.
	 *
	 *  @param ag HFP AG object.
	 */
	void (*audio_connect_req)(struct bt_hfp_ag *ag);

	/** HF VGM setting callback
	 *
	 *  If this callback is provided it will be called whenever the
	 *  VGM gain setting is informed from HF.
	 *
	 *  @param ag HFP AG object.
	 *  @param gain HF microphone gain value.
	 */
	void (*vgm)(struct bt_hfp_ag *ag, uint8_t gain);

	/** HF VGS setting callback
	 *
	 *  If this callback is provided it will be called whenever the
	 *  VGS gain setting is informed from HF.
	 *
	 *  @param ag HFP AG object.
	 *  @param gain HF speaker gain value.
	 */
	void (*vgs)(struct bt_hfp_ag *ag, uint8_t gain);

	/** HF ECNR turns off callback
	 *
	 *  If this callback is provided it will be called whenever the
	 *  ECNR turning off request is received from HF.
	 *  If the callback is NULL or @kconfig{CONFIG_BT_HFP_AG_ECNR}
	 *  is not enabled, the response result code of AT command
	 *  will be an AT ERROR.
	 *
	 *  @param ag HFP AG object.
	 */
	void (*ecnr_turn_off)(struct bt_hfp_ag *ag);

	/** HF explicit call transfer callback
	 *
	 *  If this callback is provided it will be called whenever the
	 *  AT+CHLD=4 is sent from HF.
	 *  When the callback is notified, the application should connect
	 *  the two calls and disconnects the subscriber from both calls
	 *  (Explicit Call Transfer).
	 *  After the callback returned, the call objects will be invalid.
	 *  If the callback is NULL, the response result code of AT command
	 *  will be an AT ERROR.
	 *  If @kconfig{CONFIG_BT_HFP_AG_3WAY_CALL} is not enabled, the
	 *  callback will not be notified.
	 *
	 *  @param ag HFP AG object.
	 */
	void (*explicit_call_transfer)(struct bt_hfp_ag *ag);

	/** Voice recognition activation/deactivation callback
	 *
	 *  If this callback is provided it will be called whenever the
	 *  voice recognition activation is changed.
	 *  If voice recognition is activated, the upper layer should
	 *  call `bt_hfp_ag_audio_connect` with appropriate codec ID to
	 *  setup audio connection.
	 *  If the callback is not provided by upper layer, the function
	 *  `bt_hfp_ag_audio_connect` will be called with default codec
	 *  ID `BT_HFP_AG_CODEC_CVSD`.
	 *  If @kconfig{CONFIG_BT_HFP_AG_VOICE_RECG} is not enabled,
	 *  the callback will not be notified.
	 *
	 *  @param ag HFP AG object.
	 *  @param activate Voice recognition activation/deactivation.
	 */
	void (*voice_recognition)(struct bt_hfp_ag *ag, bool activate);

	/** Ready to accept audio callback
	 *
	 *  If this callback is provided it will be called whenever the
	 *  HF is ready to accept audio.
	 *  If the feature `Enhanced Voice Recognition Status` is supported
	 *  by HF, the callback will be notified if the AT command `AT+BVRA=2`
	 *  is received. The HF may send this value during an ongoing VR
	 *  (Voice Recognition) session to terminate audio output from the
	 *  AG (if there is any) and prepare the AG for new audio input.
	 *  Or, the callback will be notified after the voice recognition
	 *  is activated.
	 *  If @kconfig{CONFIG_BT_HFP_AG_ENH_VOICE_RECG} is not enabled,
	 *  the callback will not be notified.
	 *
	 *  @param ag HFP AG object.
	 */
	void (*ready_to_accept_audio)(struct bt_hfp_ag *ag);

	/** Request phone number callback
	 *
	 *  If this callback is provided it will be called whenever the
	 *  AT command `AT+BINP=1` is received.
	 *  If the upper layer accepts the request, it shall obtain a
	 *  phone number.
	 *  If the upper layer rejects the request, it shall return a
	 *  an error.
	 *  If @kconfig{CONFIG_BT_HFP_AG_VOICE_TAG} is not enabled,
	 *  the callback will not be notified.
	 *
	 *  @param ag HFP AG object.
	 *  @param number Phone number of voice tag.
	 *
	 *  @return 0 in case of success or negative value in case of error.
	 */
	int (*request_phone_number)(struct bt_hfp_ag *ag, char **number);

	/** Transmit a DTMF Code callback
	 *
	 *  If this callback is provided it will be called whenever the
	 *  AT command `AT+VTS=<code>` is received.
	 *  During an ongoing call, the HF transmits the AT+VTS command
	 *  to instruct the AG to transmit a specific DTMF code to its
	 *  network connection.
	 *
	 *  @param ag HFP AG object.
	 *  @param code A specific DTMF code.
	 */
	void (*transmit_dtmf_code)(struct bt_hfp_ag *ag, char code);

	/** Get subscriber number callback
	 *
	 *  If this callback is provided it will be called whenever the
	 *  AT command `AT+CNUM` is received.
	 *
	 *  @param ag HFP AG object.
	 *  @param func Query subscriber number callback.
	 *
	 *  @return 0 in case of success or negative value in case of error.
	 */
	int (*subscriber_number)(struct bt_hfp_ag *ag, bt_hfp_ag_query_subscriber_func_t func);

	/** HF indicator value callback
	 *
	 *  If this callback is provided it will be called whenever the
	 *  AT command `AT+BIEV` is received.
	 *  If @kconfig{CONFIG_BT_HFP_AG_HF_INDICATORS} is not enabled,
	 *  the callback will not be notified.
	 *
	 *  @param ag HFP AG object.
	 *  @param indicator HF indicator
	 *  @param value The value of specific indicator
	 */
	void (*hf_indicator_value)(struct bt_hfp_ag *ag, enum hfp_ag_hf_indicators indicator,
				   uint32_t value);
};

/** @brief Register HFP AG profile
 *
 *  Register Handsfree profile AG callbacks to monitor the state and get the
 *  required HFP details to display.
 *
 *  @param cb callback structure.
 *
 *  @return 0 in case of success or negative value in case of error.
 */
int bt_hfp_ag_register(struct bt_hfp_ag_cb *cb);

/** @brief Create the hfp ag session
 *
 *  Create the hfp ag session
 *
 *  @param conn ACL connection object.
 *  @param ag Created HFP AG object.
 *  @param channel Peer rfcomm channel to be connected.
 *
 *  @return 0 in case of success or negative value in case of error.
 */
int bt_hfp_ag_connect(struct bt_conn *conn, struct bt_hfp_ag **ag, uint8_t channel);

/** @brief Disconnect the hfp ag session
 *
 *  Disconnect the hfp ag session
 *
 *  @param ag HFP AG object.
 *
 *  @return 0 in case of success or negative value in case of error.
 */
int bt_hfp_ag_disconnect(struct bt_hfp_ag *ag);

/** @brief Notify HFP Unit of an incoming call
 *
 *  Notify HFP Unit of an incoming call.
 *  If @kconfig{CONFIG_BT_HFP_AG_NATIVE_CALL_CONTROL} is enabled, the error
 *  `-ENOTSUP` will be returned if the function called.
 *
 *  @param ag HFP AG object.
 *  @param number Dialing number.
 *
 *  @return 0 in case of success or negative value in case of error.
 */
int bt_hfp_ag_remote_incoming(struct bt_hfp_ag *ag, const char *number);

/** @brief Put the incoming call on hold
 *
 *  Put the incoming call on hold.
 *  If @kconfig{CONFIG_BT_HFP_AG_NATIVE_CALL_CONTROL} is enabled, the error
 *  `-ENOTSUP` will be returned if the function called.
 *
 *  @param call HFP AG call object.
 *
 *  @return 0 in case of success or negative value in case of error.
 */
int bt_hfp_ag_hold_incoming(struct bt_hfp_ag_call *call);

/** @brief Reject the incoming call
 *
 *  Reject the incoming call.
 *  If @kconfig{CONFIG_BT_HFP_AG_NATIVE_CALL_CONTROL} is enabled, the error
 *  `-ENOTSUP` will be returned if the function called.
 *
 *  @param call HFP AG call object.
 *
 *  @return 0 in case of success or negative value in case of error.
 */
int bt_hfp_ag_reject(struct bt_hfp_ag_call *call);

/** @brief Accept the incoming call
 *
 *  Accept the incoming call.
 *  If @kconfig{CONFIG_BT_HFP_AG_NATIVE_CALL_CONTROL} is enabled, the error
 *  `-ENOTSUP` will be returned if the function called.
 *
 *  @param call HFP AG call object.
 *
 *  @return 0 in case of success or negative value in case of error.
 */
int bt_hfp_ag_accept(struct bt_hfp_ag_call *call);

/** @brief Terminate the active/hold call
 *
 *  Terminate the active/hold call.
 *  If @kconfig{CONFIG_BT_HFP_AG_NATIVE_CALL_CONTROL} is enabled, the error
 *  `-ENOTSUP` will be returned if the function called.
 *
 *  @param call HFP AG call object.
 *
 *  @return 0 in case of success or negative value in case of error.
 */
int bt_hfp_ag_terminate(struct bt_hfp_ag_call *call);

/** @brief Retrieve the held call
 *
 *  Retrieve the held call.
 *  If @kconfig{CONFIG_BT_HFP_AG_NATIVE_CALL_CONTROL} is enabled, the error
 *  `-ENOTSUP` will be returned if the function called.
 *
 *  @param call HFP AG call object.
 *
 *  @return 0 in case of success or negative value in case of error.
 */
int bt_hfp_ag_retrieve(struct bt_hfp_ag_call *call);

/** @brief Hold the active call
 *
 *  Hold the active call.
 *  If @kconfig{CONFIG_BT_HFP_AG_NATIVE_CALL_CONTROL} is enabled, the error
 *  `-ENOTSUP` will be returned if the function called.
 *
 *  @param call HFP AG call object.
 *
 *  @return 0 in case of success or negative value in case of error.
 */
int bt_hfp_ag_hold(struct bt_hfp_ag_call *call);

/** @brief Dial a call
 *
 *  Dial a call.
 *  If @kconfig{CONFIG_BT_HFP_AG_NATIVE_CALL_CONTROL} is enabled, the error
 *  `-ENOTSUP` will be returned if the function called.
 *
 *  @param ag HFP AG object.
 *  @param number Dialing number.
 *
 *  @return 0 in case of success or negative value in case of error.
 */
int bt_hfp_ag_outgoing(struct bt_hfp_ag *ag, const char *number);

/** @brief Notify HFP Unit that the remote starts ringing
 *
 *  Notify HFP Unit that the remote starts ringing.
 *  If @kconfig{CONFIG_BT_HFP_AG_NATIVE_CALL_CONTROL} is enabled, the error
 *  `-ENOTSUP` will be returned if the function called.
 *
 *  @param call HFP AG call object.
 *
 *  @return 0 in case of success or negative value in case of error.
 */
int bt_hfp_ag_remote_ringing(struct bt_hfp_ag_call *call);

/** @brief Notify HFP Unit that the remote rejects the call
 *
 *  Notify HFP Unit that the remote rejects the call.
 *  If @kconfig{CONFIG_BT_HFP_AG_NATIVE_CALL_CONTROL} is enabled, the error
 *  `-ENOTSUP` will be returned if the function called.
 *
 *  @param call HFP AG call object.
 *
 *  @return 0 in case of success or negative value in case of error.
 */
int bt_hfp_ag_remote_reject(struct bt_hfp_ag_call *call);

/** @brief Notify HFP Unit that the remote accepts the call
 *
 *  Notify HFP Unit that the remote accepts the call.
 *  If @kconfig{CONFIG_BT_HFP_AG_NATIVE_CALL_CONTROL} is enabled, the error
 *  `-ENOTSUP` will be returned if the function called.
 *
 *  @param call HFP AG call object.
 *
 *  @return 0 in case of success or negative value in case of error.
 */
int bt_hfp_ag_remote_accept(struct bt_hfp_ag_call *call);

/** @brief Notify HFP Unit that the remote terminates the active/hold call
 *
 *  Notify HFP Unit that the remote terminates the active/hold call.
 *  If @kconfig{CONFIG_BT_HFP_AG_NATIVE_CALL_CONTROL} is enabled, the error
 *  `-ENOTSUP` will be returned if the function called.
 *
 *  @param call HFP AG call object.
 *
 *  @return 0 in case of success or negative value in case of error.
 */
int bt_hfp_ag_remote_terminate(struct bt_hfp_ag_call *call);

/** @brief explicit call transfer
 *
 *  Connects the two calls and disconnects the subscriber from
 *  both calls (Explicit Call Transfer).
 *  If @kconfig{CONFIG_BT_HFP_AG_3WAY_CALL} is not enabled, the error
 *  `-ENOTSUP` will be returned if the function called.
 *  If @kconfig{CONFIG_BT_HFP_AG_NATIVE_CALL_CONTROL} is enabled, the error
 *  `-ENOTSUP` will be returned if the function called.
 *
 *  @param ag HFP AG object.
 *
 *  @return 0 in case of success or negative value in case of error.
 */
int bt_hfp_ag_explicit_call_transfer(struct bt_hfp_ag *ag);

/** @brief Set the HF microphone gain
 *
 *  Set the HF microphone gain
 *
 *  @param ag HFP AG object.
 *  @param vgm Microphone gain value.
 *
 *  @return 0 in case of success or negative value in case of error.
 */
int bt_hfp_ag_vgm(struct bt_hfp_ag *ag, uint8_t vgm);

/** @brief Set the HF speaker gain
 *
 *  Set the HF speaker gain
 *
 *  @param ag HFP AG object.
 *  @param vgs Speaker gain value.
 *
 *  @return 0 in case of success or negative value in case of error.
 */
int bt_hfp_ag_vgs(struct bt_hfp_ag *ag, uint8_t vgs);

/** @brief Set currently network operator
 *
 *  Set currently network operator.
 *
 *  @param ag HFP AG object.
 *  @param mode Current mode and provides no information with regard
 *              to the name of the operator.
 *  @param name A string in alphanumeric format representing the
 *                  name of the network operator. This string shall
 *                  not exceed 16 characters.
 *
 *  @return 0 in case of success or negative value in case of error.
 */
int bt_hfp_ag_set_operator(struct bt_hfp_ag *ag, uint8_t mode, char *name);

/** @brief Create audio connection
 *
 *  Create audio connection by HFP AG. There are two setups included,
 *  Codec connection and audio connection.
 *  The codec connection will be established firstly if the codec
 *  negotiation are supported by both side. If the passed codec id
 *  is not same as the last codec connection, the codec connection
 *  procedure will be triggered.
 *  After the codec connection is established, the audio connection
 *  will be started.
 *  The passed codec id could be one of BT_HFP_AG_CODEC_XXX. If the
 *  codec negotiation feature is supported by both side, the codec id
 *  could be one of the bitmaps of `ids` notified by callback `codec`.
 *  Or, the `id` should be BT_HFP_AG_CODEC_CVSD.
 *
 *  @param ag HFP AG object.
 *  @param id Codec Id.
 *
 *  @return 0 in case of success or negative value in case of error.
 */
int bt_hfp_ag_audio_connect(struct bt_hfp_ag *ag, uint8_t id);

/** @brief Set In-Band Ring Tone
 *
 *  Set In-Band Ring Tone.
 *
 *  @param ag HFP AG object.
 *  @param inband In-band or no in-band.
 *
 *  @return 0 in case of success or negative value in case of error.
 */
int bt_hfp_ag_inband_ringtone(struct bt_hfp_ag *ag, bool inband);

/** @brief Enable/disable the voice recognition function
 *
 *  Enables/disables the voice recognition function.
 *  If @kconfig{CONFIG_BT_HFP_AG_VOICE_RECG} is not enabled, the error
 *  `-ENOTSUP` will be returned if the function called.
 *
 *  @param ag HFP AG object.
 *  @param activate Activate/deactivate the voice recognition function.
 *
 *  @return 0 in case of success or negative value in case of error.
 */
int bt_hfp_ag_voice_recognition(struct bt_hfp_ag *ag, bool activate);

/** @brief set voice recognition engine state
 *
 *  It is used to set the voice recognition engine state.
 *  The unsolicited result code `+BVRA: 1,<vrecstate>` will be sent.
 *  `<vrecstate>`: Bitmask that reflects the current state of the voice
 *  recognition engine on the AG.
 *  Bit 0 - If it is 1, the AG is ready to accept audio input
 *  Bit 1 - If it is 1, the AG is sending audio to the HF
 *  Bit 2 - If it is 1, the AG is processing the audio input
 *  If @kconfig{CONFIG_BT_HFP_AG_ENH_VOICE_RECG} is not enabled, the error
 *  `-ENOTSUP` will be returned if the function called.
 *
 *  @param ag HFP AG object.
 *  @param state The value of `<vrecstate>`.
 *
 *  @return 0 in case of success or negative value in case of error.
 */
int bt_hfp_ag_vre_state(struct bt_hfp_ag *ag, uint8_t state);

/** @brief set voice recognition engine state and textual representation
 *
 *  It is used to set the voice recognition engine state with
 *  textual representation.
 *  unsolicited result code `+BVRA: 1,<vrecstate>,
 *  <textualRepresentation>` will be sent.
 *  `<vrecstate>` is same as parameter `state` of function
 *  `bt_hfp_ag_vre_state`.
 *  `<textualRepresentation>: <textID>,<textType>,<textOperation>,
 *  <string>`.
 *  `<textID>`: Unique ID of the current text as a hexadecimal string
 *  (a maximum of 4 characters in length, but less than 4 characters
 *  in length is valid).
 *  `<textType>`: ID of the textType from the following list:
 *  0 - Text recognized by the AG from the audio input provided by the HF
 *  1 - Text of the audio output from the AG
 *  2 - Text of the audio output from the AG that contains a question
 *  3 - Text of the audio output from the AG that contains an error
 *      description
 *  `<textOperation>`: ID of the operation of the text
 *  1 - NewText: Indicates that a new text started. Shall be used when the
 *               `<textID>` changes
 *  2 - Replace: Replace any existing text with the same `<textID>` and
 *               same `<textType>`
 *  3 - Append: Attach new text to existing text and keep the same
 *              `<textID>` and same `<textType>`
 *  `<string>`: The `<string>` parameter shall be a UTF-8 text string and
 *  shall always be contained within double quotes.
 *  If @kconfig{CONFIG_BT_HFP_AG_VOICE_RECG_TEXT} is not enabled, the error
 *  `-ENOTSUP` will be returned if the function called.
 *
 *  @param ag HFP AG object.
 *  @param state The value of `<vrecstate>`.
 *  @param id Value of `<textID>`.
 *  @param type Value of `<textType>`.
 *  @param operation Value of `<textOperation>`.
 *  @param text Value of `<string>`.
 *
 *  @return 0 in case of success or negative value in case of error.
 */
int bt_hfp_ag_vre_textual_representation(struct bt_hfp_ag *ag, uint8_t state, const char *id,
					 uint8_t type, uint8_t operation, const char *text);

/** @brief Set signal strength
 *
 *  Set signal strength.
 *
 *  @param ag HFP AG object.
 *  @param strength Signal strength.
 *
 *  @return 0 in case of success or negative value in case of error.
 */
int bt_hfp_ag_signal_strength(struct bt_hfp_ag *ag, uint8_t strength);

/** @brief Set roaming status
 *
 *  Set roaming status.
 *
 *  @param ag HFP AG object.
 *  @param status Roaming status.
 *
 *  @return 0 in case of success or negative value in case of error.
 */
int bt_hfp_ag_roaming_status(struct bt_hfp_ag *ag, uint8_t status);

/** @brief Set battery level
 *
 *  Set battery level.
 *
 *  @param ag HFP AG object.
 *  @param level battery level.
 *
 *  @return 0 in case of success or negative value in case of error.
 */
int bt_hfp_ag_battery_level(struct bt_hfp_ag *ag, uint8_t level);

/** @brief Set service availability
 *
 *  Set service availability.
 *
 *  @param ag HFP AG object.
 *  @param available service availability
 *
 *  @return 0 in case of success or negative value in case of error.
 */
int bt_hfp_ag_service_availability(struct bt_hfp_ag *ag, bool available);

/** @brief Activate/deactivate HF indicator
 *
 *  It allows HF to issue the +BIND unsolicited result code to
 *  activate/deactivate of the AG’s supported HF Indicators.
 *  The indicator of supported indicators can be activated/deactivated
 *  are defined in `enum hfp_ag_hf_indicators`.
 *  `BT_HFP_AG_HF_INDICATOR_ENH_SAFETY` is used to support
 *  `Enhanced Safety`. Only the configuration has been enabled, the
 *  `indicator` can be HFP_AG_ENHANCED_SAFETY_IND.
 *  `BT_HFP_AG_HF_INDICATOR_BATTERY` is used to support
 *  `Remaining level of Battery`. Only the configuration has been
 *  enabled, the `indicator` can be HFP_AG_BATTERY_LEVEL_IND.
 *  If @kconfig{CONFIG_BT_HFP_HF_HF_INDICATORS} is not enabled, the error
 *  `-ENOTSUP` will be returned if the function called.
 *
 *  @param ag HFP AG object.
 *  @param indicator The indicator of the AG’s supported HF Indicators.
 *  @param enable enable/disable specific HF Indicator.
 *
 *  @return 0 in case of success or negative value in case of error.
 */
int bt_hfp_ag_hf_indicator(struct bt_hfp_ag *ag, enum hfp_ag_hf_indicators indicator, bool enable);

/** @brief Set the ongoing calls
 *
 *  It is used to set the ongoing calls when AT command `AT+CIND?` is received.
 *
 *  @param ag HFP AG object.
 *  @param calls Ongoing calls.
 *  @param count Ongoing call count.
 *
 *  @return 0 in case of success or negative value in case of error.
 */
int bt_hfp_ag_ongoing_calls(struct bt_hfp_ag *ag, struct bt_hfp_ag_ongoing_call *calls,
			    size_t count);

/** @brief Call hold and multiparty operation requested by AT+CHLD */
enum __packed bt_hfp_ag_chld {
	/** AT+CHLD=0, release all held calls or reject the waiting call */
	BT_HFP_AG_CHLD_RELEASE_ALL = 0,
	/** AT+CHLD=1, release all active calls and accept the other call */
	BT_HFP_AG_CHLD_RELEASE_ACTIVE_ACCEPT_OTHER = 1,
	/** AT+CHLD=2, hold all active calls and accept the other call */
	BT_HFP_AG_CHLD_HOLD_ACTIVE_ACCEPT_OTHER = 2,
	/** AT+CHLD=3, add a held call to the conversation */
	BT_HFP_AG_CHLD_ADD_HELD_CALL = 3,
	/** AT+CHLD=4, connect the two calls and leave them (Explicit Call Transfer) */
	BT_HFP_AG_CHLD_EXPLICIT_CALL_TRANSFER = 4,
};

/** @brief Response and Hold state of AT+BTRH and +BTRH */
enum __packed bt_hfp_ag_btrh {
	/** The incoming call is put on hold */
	BT_HFP_AG_BTRH_ON_HOLD = 0,
	/** The held incoming call is accepted */
	BT_HFP_AG_BTRH_ACCEPTED = 1,
	/** The held incoming call is rejected */
	BT_HFP_AG_BTRH_REJECTED = 2,
};

/** @brief HFP AG native call control callbacks
 *
 *  Used when @kconfig{CONFIG_BT_HFP_AG_NATIVE_CALL_CONTROL} is enabled. The
 *  application owns the call list and the stack passes the call related AT
 *  commands to these callbacks after checking their syntax.
 *
 *  Every callback returns one of:
 *  - 0: the stack sends OK immediately.
 *  - -EINPROGRESS: the command is deferred. The stack sends no final result
 *    and the application shall call bt_hfp_ag_native_call_control_complete()
 *    exactly once. If it does not do so within
 *    @kconfig{CONFIG_BT_HFP_AG_NATIVE_CALL_CONTROL_TIMEOUT}, the stack sends
 *    ERROR (or `+CME ERROR:<n>`, see below) and the command has failed.
 *  - Another negative error code: the stack sends ERROR, or
 *    `+CME ERROR:<n>` if the HF enabled extended error result codes. For
 *    example, -ENOTSUP maps to "operation not allowed", -ENOEXEC to
 *    "operation not supported" and -ENAMETOOLONG to "dial string too long".
 *
 *  If a callback is NULL, or no callback structure is registered, the
 *  command is answered with -ENOTSUP, except that `clcc` and `btrh_query`
 *  answer OK (no call), and `call_control_index` answers -ENOEXEC.
 *
 *  While a command is deferred, every further AT command from the HF is
 *  answered with ERROR (or `+CME ERROR:<n>`, see above) without being
 *  processed. The HF is expected to wait for the final result of a command
 *  before it sends the next one. An HF whose command timeout is shorter
 *  than @kconfig{CONFIG_BT_HFP_AG_NATIVE_CALL_CONTROL_TIMEOUT} may take the
 *  late final result of the deferred command for that of a new one.
 *
 *  The callbacks are called from the Bluetooth RX workqueue and shall not
 *  block: no data is sent to the HF and no deferred command times out while
 *  a callback runs. Return -EINPROGRESS for a command that takes time. The
 *  `number` and `location` strings are only valid during the callback, so
 *  copy them if the command is deferred.
 *
 *  bt_hfp_ag_native_call_control_set_indicator(),
 *  bt_hfp_ag_native_call_control_ring() and
 *  bt_hfp_ag_native_call_control_ccwa() send their result code immediately,
 *  also while a command is processed. Called from a callback, or before
 *  bt_hfp_ag_native_call_control_complete(), the result code may reach the
 *  HF before the final result of that command.
 *
 *  The following callbacks of @ref bt_hfp_ag_cb are not called in this mode:
 *  `memory_dial`, `number_call`, `redial`, `outgoing`, `incoming`,
 *  `incoming_held`, `ringing`, `accept`, `held`, `retrieve`, `reject`,
 *  `terminate` and `explicit_call_transfer`. AT+VTS is passed to
 *  `transmit_dtmf_code` only while the call indicator is 1 and the call held
 *  indicator is not 2, which includes an incoming call held with AT+BTRH;
 *  otherwise it is answered with an error.
 *
 *  The native call control functions that take an HFP AG object may be called
 *  from another thread, but the application shall serialize those calls with
 *  the disconnection of the HFP AG: no call shall overlap with the connection
 *  teardown that ends with the `disconnected` callback of @ref bt_hfp_ag_cb,
 *  and the `ag` object shall not be used after that callback has returned.
 */
struct bt_hfp_ag_native_call_control_cb {
	/** Answer the incoming call (ATA)
	 *
	 *  @param ag HFP AG object.
	 *
	 *  @retval 0 Success, the stack sends OK.
	 *  @retval -EINPROGRESS The command is deferred.
	 *  @return Another negative error code to reject the command, as described
	 *          above.
	 */
	int (*answer)(struct bt_hfp_ag *ag);

	/** Hang up the call (AT+CHUP)
	 *
	 *  @param ag HFP AG object.
	 *
	 *  @retval 0 Success, the stack sends OK.
	 *  @retval -EINPROGRESS The command is deferred.
	 *  @return Another negative error code to reject the command, as described
	 *          above.
	 */
	int (*hangup)(struct bt_hfp_ag *ag);

	/** Dial a phone number (ATD<number>;)
	 *
	 *  @param ag HFP AG object.
	 *  @param number Phone number terminated with '\0'.
	 *
	 *  @retval 0 Success, the stack sends OK.
	 *  @retval -EINPROGRESS The command is deferred.
	 *  @return Another negative error code to reject the command, as described
	 *          above.
	 */
	int (*number_call)(struct bt_hfp_ag *ag, const char *number);

	/** Dial the number stored in a memory location (`ATD><location>;`)
	 *
	 *  @param ag HFP AG object.
	 *  @param location Memory location terminated with '\0'.
	 *
	 *  @retval 0 Success, the stack sends OK.
	 *  @retval -EINPROGRESS The command is deferred.
	 *  @return Another negative error code to reject the command, as described
	 *          above.
	 */
	int (*memory_dial)(struct bt_hfp_ag *ag, const char *location);

	/** Redial the last dialed number (AT+BLDN)
	 *
	 *  @param ag HFP AG object.
	 *
	 *  @retval 0 Success, the stack sends OK.
	 *  @retval -EINPROGRESS The command is deferred.
	 *  @return Another negative error code to reject the command, as described
	 *          above.
	 */
	int (*redial)(struct bt_hfp_ag *ag);

	/** Call hold and multiparty operation (AT+CHLD=0..4)
	 *
	 *  Only called if @kconfig{CONFIG_BT_HFP_AG_3WAY_CALL} is enabled.
	 *
	 *  @param ag HFP AG object.
	 *  @param chld Requested operation.
	 *
	 *  @retval 0 Success, the stack sends OK.
	 *  @retval -EINPROGRESS The command is deferred.
	 *  @return Another negative error code to reject the command, as described
	 *          above.
	 */
	int (*call_control)(struct bt_hfp_ag *ag, enum bt_hfp_ag_chld chld);

	/** Enhanced call control on a specific call (`AT+CHLD=1<idx>` / `AT+CHLD=2<idx>`)
	 *
	 *  Only called if @kconfig{CONFIG_BT_HFP_AG_3WAY_CALL} and
	 *  @kconfig{CONFIG_BT_HFP_AG_ECC} are enabled.
	 *
	 *  @param ag HFP AG object.
	 *  @param chld @ref BT_HFP_AG_CHLD_RELEASE_ACTIVE_ACCEPT_OTHER to release
	 *              the call, or @ref BT_HFP_AG_CHLD_HOLD_ACTIVE_ACCEPT_OTHER
	 *              to hold all calls except it.
	 *  @param index Index of the call, starting from 1.
	 *
	 *  @retval 0 Success, the stack sends OK.
	 *  @retval -EINPROGRESS The command is deferred.
	 *  @return Another negative error code to reject the command, as described
	 *          above.
	 */
	int (*call_control_index)(struct bt_hfp_ag *ag, enum bt_hfp_ag_chld chld, uint8_t index);

	/** Response and Hold action on the incoming call (`AT+BTRH=<n>`)
	 *
	 *  The application reports the new state with
	 *  bt_hfp_ag_native_call_control_btrh().
	 *
	 *  @param ag HFP AG object.
	 *  @param action Requested action.
	 *
	 *  @retval 0 Success, the stack sends OK.
	 *  @retval -EINPROGRESS The command is deferred.
	 *  @return Another negative error code to reject the command, as described
	 *          above.
	 */
	int (*btrh)(struct bt_hfp_ag *ag, enum bt_hfp_ag_btrh action);

	/** Query the Response and Hold state (AT+BTRH?)
	 *
	 *  If an incoming call is on hold, the application reports it with
	 *  bt_hfp_ag_native_call_control_btrh() before the command completes.
	 *
	 *  @param ag HFP AG object.
	 *
	 *  @retval 0 Success, the stack sends OK.
	 *  @retval -EINPROGRESS The command is deferred.
	 *  @return Another negative error code to reject the command, as described
	 *          above.
	 */
	int (*btrh_query)(struct bt_hfp_ag *ag);

	/** List the current calls (AT+CLCC)
	 *
	 *  The application reports each call with
	 *  bt_hfp_ag_native_call_control_clcc() before the command completes.
	 *
	 *  @param ag HFP AG object.
	 *
	 *  @retval 0 Success, the stack sends OK.
	 *  @retval -EINPROGRESS The command is deferred.
	 *  @return Another negative error code to reject the command, as described
	 *          above.
	 */
	int (*clcc)(struct bt_hfp_ag *ag);
};

/** @brief Register the native call control callbacks
 *
 *  Only available if @kconfig{CONFIG_BT_HFP_AG_NATIVE_CALL_CONTROL} is
 *  enabled. It can be called before or after bt_hfp_ag_register().
 *
 *  @param cb Callback structure.
 *
 *  @retval 0 Success.
 *  @retval -EINVAL @p cb is NULL.
 *  @retval -EALREADY The callbacks are already registered.
 */
int bt_hfp_ag_native_call_control_register(const struct bt_hfp_ag_native_call_control_cb *cb);

/** @brief Complete the deferred native call control command
 *
 *  Sends the final result of the command for which a callback of
 *  @ref bt_hfp_ag_native_call_control_cb returned -EINPROGRESS: OK if @p err
 *  is 0, otherwise ERROR or `+CME ERROR:<n>` mapped as for the callback
 *  return value. Lines sent before this call reach the HF before the final
 *  result.
 *
 *  The application may call this function before the callback returns, from
 *  the callback itself or from another thread; the return value of the
 *  callback is then ignored. The application shall serialize calls to this
 *  function with the disconnection of the HFP AG: no call shall overlap with
 *  the connection teardown that ends with the `disconnected` callback of
 *  @ref bt_hfp_ag_cb, and the `ag` object shall not be used after that callback
 *  has returned.
 *
 *  If the command timed out, the HF has already received ERROR (or
 *  `+CME ERROR:<n>`) and the command has failed. This function then returns
 *  -ESRCH, and the application should roll back the state it reported for
 *  the command, for example the call setup indicator set for a dial
 *  command.
 *
 *  Only available if @kconfig{CONFIG_BT_HFP_AG_NATIVE_CALL_CONTROL} is
 *  enabled.
 *
 *  @param ag HFP AG object.
 *  @param err 0 or a negative error code.
 *
 *  @retval 0 Success.
 *  @retval -EINVAL Invalid argument:
 *          - @p ag is NULL.
 *          - @p err is positive or -EINPROGRESS.
 *  @retval -ESRCH No command is deferred:
 *          - The command timed out. It has failed, see above.
 *          - The command has already been completed.
 *  @return Another negative error code if the final result cannot be sent.
 *          The command is finished anyway and the connection is released.
 */
int bt_hfp_ag_native_call_control_complete(struct bt_hfp_ag *ag, int err);

/** @brief Report a current call in response to AT+CLCC
 *
 *  Sends `+CLCC:<idx>,<dir>,<status>,0,<mpty>[,"<number>",<type>]`. It can
 *  only be called while AT+CLCC is processed: from the `clcc` callback, or
 *  after the callback returned -EINPROGRESS and before
 *  bt_hfp_ag_native_call_control_complete(). The number is omitted if
 *  @p number is NULL, empty or longer than
 *  @kconfig{CONFIG_BT_HFP_AG_PHONE_NUMBER_MAX_LEN}.
 *
 *  Only available if @kconfig{CONFIG_BT_HFP_AG_NATIVE_CALL_CONTROL} is
 *  enabled. The application shall serialize calls to this function with the
 *  disconnection of the HFP AG; see @ref bt_hfp_ag_native_call_control_cb.
 *
 *  @param ag HFP AG object.
 *  @param index Index of the call, starting from 1.
 *  @param dir Direction of the call.
 *  @param status Status of the call.
 *  @param mpty True if the call is part of a multiparty call.
 *  @param number Phone number terminated with '\0', or NULL.
 *  @param type Format of the phone number.
 *
 *  @retval 0 Success.
 *  @retval -EINVAL Invalid argument:
 *          - @p ag is NULL.
 *          - @p index, @p dir or @p status is out of range.
 *  @retval -ENOTCONN The service level connection is not established.
 *  @retval -ESRCH AT+CLCC is not processed.
 *  @return Another negative error code if the line cannot be sent. The
 *          connection is released in this case.
 */
int bt_hfp_ag_native_call_control_clcc(struct bt_hfp_ag *ag, uint8_t index,
				       enum bt_hfp_ag_call_dir dir,
				       enum bt_hfp_ag_call_status status, bool mpty,
				       const char *number, uint8_t type);

/** @brief Set a call related indicator
 *
 *  Sends `+CIEV:<ind>,<value>` for the call, call setup or call held
 *  indicator. It is sent even if the value has not changed, since the HF
 *  expects a repeated call held indicator after swapping the calls. The
 *  value is also used to answer AT+CIND?.
 *
 *  Only available if @kconfig{CONFIG_BT_HFP_AG_NATIVE_CALL_CONTROL} is
 *  enabled. The application shall serialize calls to this function with the
 *  disconnection of the HFP AG; see @ref bt_hfp_ag_native_call_control_cb.
 *
 *  @param ag HFP AG object.
 *  @param index @ref BT_HFP_AG_CALL_IND, @ref BT_HFP_AG_CALL_SETUP_IND or
 *               @ref BT_HFP_AG_CALL_HELD_IND.
 *  @param value Value of the indicator.
 *
 *  @retval 0 Success.
 *  @retval -EINVAL Invalid argument:
 *          - @p ag is NULL.
 *          - @p index or @p value is out of range.
 *  @retval -ENOTCONN The service level connection is not established.
 *  @return Another negative error code if the indicator cannot be sent. The
 *          connection is released in this case.
 */
int bt_hfp_ag_native_call_control_set_indicator(struct bt_hfp_ag *ag,
						enum bt_hfp_ag_indicator index, uint8_t value);

/** @brief Send an incoming call alert
 *
 *  Sends RING, followed by `+CLIP:"<number>",<type>` if the HF enabled the
 *  calling line identification and @p number is not empty. The application
 *  calls it once per ring.
 *
 *  Only available if @kconfig{CONFIG_BT_HFP_AG_NATIVE_CALL_CONTROL} is
 *  enabled. The application shall serialize calls to this function with the
 *  disconnection of the HFP AG; see @ref bt_hfp_ag_native_call_control_cb.
 *
 *  @param ag HFP AG object.
 *  @param number Phone number terminated with '\0', or NULL.
 *  @param type Format of the phone number.
 *
 *  @retval 0 Success.
 *  @retval -EINVAL Invalid argument:
 *          - @p ag is NULL.
 *          - @p number is longer than
 *            @kconfig{CONFIG_BT_HFP_AG_PHONE_NUMBER_MAX_LEN}.
 *  @retval -ENOTCONN The service level connection is not established.
 *  @return Another negative error code if the alert cannot be sent. The
 *          connection is released in this case.
 */
int bt_hfp_ag_native_call_control_ring(struct bt_hfp_ag *ag, const char *number, uint8_t type);

/** @brief Send a call waiting notification
 *
 *  Sends `+CCWA:"<number>",<type>`.
 *
 *  Only available if @kconfig{CONFIG_BT_HFP_AG_NATIVE_CALL_CONTROL} is
 *  enabled. The application shall serialize calls to this function with the
 *  disconnection of the HFP AG; see @ref bt_hfp_ag_native_call_control_cb.
 *
 *  @param ag HFP AG object.
 *  @param number Phone number terminated with '\0'.
 *  @param type Format of the phone number.
 *
 *  @retval 0 Success.
 *  @retval -EINVAL Invalid argument:
 *          - @p ag is NULL.
 *          - @p number is NULL, empty or longer than
 *            @kconfig{CONFIG_BT_HFP_AG_PHONE_NUMBER_MAX_LEN}.
 *  @retval -ENOTCONN The service level connection is not established.
 *  @retval -EAGAIN The HF has not enabled the call waiting notification.
 *          Nothing is sent.
 *  @return Another negative error code if the notification cannot be sent.
 *          The connection is released in this case.
 */
int bt_hfp_ag_native_call_control_ccwa(struct bt_hfp_ag *ag, const char *number, uint8_t type);

/** @brief Send the Response and Hold state
 *
 *  Sends `+BTRH:<state>`, either as an unsolicited result code or as the
 *  response of AT+BTRH while it is processed.
 *
 *  Only available if @kconfig{CONFIG_BT_HFP_AG_NATIVE_CALL_CONTROL} is
 *  enabled. The application shall serialize calls to this function with the
 *  disconnection of the HFP AG; see @ref bt_hfp_ag_native_call_control_cb.
 *
 *  @param ag HFP AG object.
 *  @param state Response and Hold state.
 *
 *  @retval 0 Success.
 *  @retval -EINVAL Invalid argument:
 *          - @p ag is NULL.
 *          - @p state is out of range.
 *  @retval -ENOTCONN The service level connection is not established.
 *  @return Another negative error code if the line cannot be sent. The
 *          connection is released in this case.
 */
int bt_hfp_ag_native_call_control_btrh(struct bt_hfp_ag *ag, enum bt_hfp_ag_btrh state);

/** @brief Release the audio connection
 *
 *  Disconnects the SCO connection. Use bt_hfp_ag_audio_connect() to create
 *  it.
 *
 *  An SCO connection that the AG or the HF is still setting up cannot be
 *  aborted. It is left untouched and -EBUSY is returned: call this function
 *  again once the `sco_connected` callback of @ref bt_hfp_ag_cb has been
 *  called. If the setup fails, the `sco_disconnected` callback is called
 *  instead of `sco_connected`.
 *
 *  Only available if @kconfig{CONFIG_BT_HFP_AG_NATIVE_CALL_CONTROL} is
 *  enabled. The application shall serialize calls to this function with the
 *  disconnection of the HFP AG; see @ref bt_hfp_ag_native_call_control_cb.
 *
 *  @param ag HFP AG object.
 *
 *  @retval 0 Success.
 *  @retval -EINVAL @p ag is NULL.
 *  @retval -EBUSY The SCO connection is still being set up.
 *  @retval -ENOTCONN There is no audio connection.
 *  @return Another negative error code returned by bt_conn_disconnect().
 */
int bt_hfp_ag_native_call_control_audio_disconnect(struct bt_hfp_ag *ag);

#ifdef __cplusplus
}
#endif

/**
 * @}
 */

#endif /* ZEPHYR_INCLUDE_BLUETOOTH_CLASSIC_HFP_AG_H_ */
