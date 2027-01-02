/*
 * Copyright (c) 2022 Trackunit Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*************************************************************************************************/
/*                                        Dependencies                                           */
/*************************************************************************************************/
#include <zephyr/ztest.h>
#include <zephyr/kernel.h>
#include <string.h>

#include <zephyr/modem/cmux.h>
#include <modem_backend_mock.h>

/*************************************************************************************************/
/*                                         Definitions                                           */
/*************************************************************************************************/
#define EVENT_CMUX_CONNECTED           BIT(0)
#define EVENT_CMUX_DLCI1_OPEN          BIT(1)
#define EVENT_CMUX_DLCI2_OPEN          BIT(2)
#define EVENT_CMUX_DLCI1_RECEIVE_READY BIT(3)
#define EVENT_CMUX_DLCI1_TRANSMIT_IDLE BIT(4)
#define EVENT_CMUX_DLCI2_RECEIVE_READY BIT(5)
#define EVENT_CMUX_DLCI2_TRANSMIT_IDLE BIT(6)
#define EVENT_CMUX_DLCI1_CLOSED        BIT(7)
#define EVENT_CMUX_DLCI2_CLOSED        BIT(8)
#define EVENT_CMUX_DISCONNECTED        BIT(9)
#define CMUX_BASIC_HRD_SMALL_SIZE      6
#define CMUX_BASIC_HRD_LARGE_SIZE      7
#define TRANSMISSION_DELAY_MS          10
#define TRANSMISSION_DELAY             K_MSEC(TRANSMISSION_DELAY_MS)
#define PIPE_EVENT_OPENED_BIT          BIT(0)
#define MODEM_CMUX_T1_TIMEOUT          (K_MSEC(CONFIG_MODEM_CMUX_T1_TIMEOUT))
#define MODEM_CMUX_T2_TIMEOUT          (K_MSEC(CONFIG_MODEM_CMUX_T2_TIMEOUT))
#define MODEM_CMUX_T3_TIMEOUT          (K_SECONDS(CONFIG_MODEM_CMUX_T3_TIMEOUT))
#define MODEM_CMUX_N2_RETRIES          3

/*************************************************************************************************/
/*                                          Instances                                            */
/*************************************************************************************************/
static struct modem_cmux cmux;
static uint8_t cmux_receive_buf[127];
static uint8_t cmux_transmit_buf[149];
static struct modem_cmux_dlci dlci1;
static struct modem_cmux_dlci dlci2;
static struct modem_pipe *dlci1_pipe;
static struct modem_pipe *dlci2_pipe;

static struct k_event cmux_event;

static struct modem_backend_mock bus_mock;
static uint8_t bus_mock_rx_buf[4096];
static uint8_t bus_mock_tx_buf[4096];
static struct modem_pipe *bus_mock_pipe;

static uint8_t dlci1_receive_buf[127];
static uint8_t dlci2_receive_buf[127];

static uint8_t buffer1[4096];
static uint8_t buffer2[4096];

/*************************************************************************************************/
/*                                          Callbacks                                            */
/*************************************************************************************************/
static void test_modem_dlci1_pipe_callback(struct modem_pipe *pipe, enum modem_pipe_event event,
					   void *user_data)
{
	switch (event) {
	case MODEM_PIPE_EVENT_OPENED:
		k_event_post(&cmux_event, EVENT_CMUX_DLCI1_OPEN);
		break;

	case MODEM_PIPE_EVENT_RECEIVE_READY:
		k_event_post(&cmux_event, EVENT_CMUX_DLCI1_RECEIVE_READY);
		break;

	case MODEM_PIPE_EVENT_TRANSMIT_IDLE:
		k_event_post(&cmux_event, EVENT_CMUX_DLCI1_TRANSMIT_IDLE);
		break;

	case MODEM_PIPE_EVENT_CLOSED:
		k_event_post(&cmux_event, EVENT_CMUX_DLCI1_CLOSED);
		break;

	default:
		break;
	}
}

static void test_modem_dlci2_pipe_callback(struct modem_pipe *pipe, enum modem_pipe_event event,
					   void *user_data)
{
	switch (event) {
	case MODEM_PIPE_EVENT_OPENED:
		k_event_post(&cmux_event, EVENT_CMUX_DLCI2_OPEN);
		break;

	case MODEM_PIPE_EVENT_RECEIVE_READY:
		k_event_post(&cmux_event, EVENT_CMUX_DLCI2_RECEIVE_READY);
		break;

	case MODEM_PIPE_EVENT_TRANSMIT_IDLE:
		k_event_post(&cmux_event, EVENT_CMUX_DLCI2_TRANSMIT_IDLE);
		break;

	case MODEM_PIPE_EVENT_CLOSED:
		k_event_post(&cmux_event, EVENT_CMUX_DLCI2_CLOSED);
		break;

	default:
		break;
	}
}

/*************************************************************************************************/
/*                                         CMUX frames                                           */
/*************************************************************************************************/
static uint8_t cmux_frame_control_sabm_cmd[] = {0xF9, 0x03, 0x3F, 0x01, 0x1C, 0xF9};
static uint8_t cmux_frame_control_sabm_ack[] = {0xF9, 0x03, 0x73, 0x01, 0xD7, 0xF9};
static uint8_t cmux_frame_control_cld_cmd[] = {0xF9, 0x03, 0xEF, 0x05, 0xC3, 0x01, 0xF2, 0xF9};
static uint8_t cmux_frame_control_cld_ack[] = {0xF9, 0x03, 0xEF, 0x05, 0xC1, 0x01, 0xF2, 0xF9};
static uint8_t cmux_frame_control_peer_cld_cmd[] = {0xF9, 0x01, 0xEF, 0x05,
						    0xC3, 0x01, 0x93, 0xF9};
static uint8_t cmux_frame_control_peer_cld_ack[] = {0xF9, 0x01, 0xEF, 0x05,
						    0xC1, 0x01, 0x93, 0xF9};
static uint8_t cmux_frame_dlci0_disc_cmd[] = {0xF9, 0x01, 0x53, 0x01, 0x9C, 0xF9};
static uint8_t cmux_frame_dlci0_ua_ack[] = {0xF9, 0x01, 0x73, 0x01, 0xB6, 0xF9};
static uint8_t cmux_frame_dlci0_dm_rsp[] = {0xF9, 0x03, 0x1F, 0x01, 0x36, 0xF9};
static uint8_t cmux_frame_dlci0_sabm_cmd[] = {0xF9, 0x01, 0x3F, 0x01, 0x7D, 0xF9};
static uint8_t cmux_frame_dlci1_sabm_cmd[] = {0xF9, 0x07, 0x3F, 0x01, 0xDE, 0xF9};
static uint8_t cmux_frame_dlci1_sabm_ack[] = {0xF9, 0x07, 0x73, 0x01, 0x15, 0xF9};
static uint8_t cmux_frame_dlci1_disc_cmd[] = {0xF9, 0x07, 0x53, 0x01, 0x3F, 0xF9};
static uint8_t cmux_frame_dlci1_msc_cmd[] = {0xF9, 0x03, 0xEF, 0x09, 0xE3,
					     0x05, 0x07, 0x8D, 0xFB, 0xF9};
static uint8_t cmux_frame_dlci1_ua_ack[] = {0xF9, 0x07, 0x73, 0x01, 0x15, 0xF9};
static uint8_t cmux_frame_dlci1_peer_sabm_cmd[] = {0xF9, 0x05, 0x3F, 0x01, 0xBF, 0xF9};
static uint8_t cmux_frame_dlci1_peer_disc_cmd[] = {0xF9, 0x05, 0x53, 0x01, 0x5E, 0xF9};
static uint8_t cmux_frame_dlci1_peer_ua_rsp[] = {0xF9, 0x05, 0x73, 0x01, 0x74, 0xF9};
static uint8_t cmux_frame_dlci1_peer_dm_rsp[] = {0xF9, 0x05, 0x1F, 0x01, 0x95, 0xF9};
static uint8_t cmux_frame_dlci2_sabm_cmd[] = {0xF9, 0x0B, 0x3F, 0x01, 0x59, 0xF9};
static uint8_t cmux_frame_dlci2_sabm_ack[] = {0xF9, 0x0B, 0x73, 0x01, 0x92, 0xF9};
static uint8_t cmux_frame_dlci2_disc_cmd[] = {0xF9, 0x0B, 0x53, 0x01, 0xB8, 0xF9};
static uint8_t cmux_frame_dlci2_msc_cmd[] = {0xF9, 0x03, 0xEF, 0x09, 0xE3,
					     0x05, 0x0B, 0x8D, 0xFB, 0xF9};
static uint8_t cmux_frame_dlci2_msc_ack[] = {0xF9, 0x03, 0xEF, 0x09, 0xE1,
					     0x05, 0x0B, 0x8D, 0xFB, 0xF9};
static uint8_t cmux_frame_dlci2_msc_fcon_cmd[] = {0xF9, 0x03, 0xEF, 0x09, 0xE3,
						  0x05, 0x0B, 0x8F, 0xFB, 0xF9};
static uint8_t cmux_frame_dlci2_msc_fcon_ack[] = {0xF9, 0x03, 0xEF, 0x09, 0xE1,
						  0x05, 0x0B, 0x8F, 0xFB, 0xF9};
static uint8_t cmux_frame_dlci2_ua_ack[] = {0xF9, 0x0B, 0x73, 0x01, 0x92, 0xF9};
static uint8_t cmux_frame_control_msc_cmd[] = {0xF9, 0x01, 0xEF, 0x09, 0xE3,
					       0x05, 0x07, 0x01, 0x9A, 0xF9};
static uint8_t cmux_frame_control_msc_ack[] = {0xF9, 0x01, 0xEF, 0x09, 0xE1,
					       0x05, 0x07, 0x01, 0x9A, 0xF9};
static uint8_t cmux_frame_control_fcon_cmd[] = {0xF9, 0x01, 0xFF, 0x05, 0xA3, 0x01, 0x86, 0xF9};
static uint8_t cmux_frame_control_fcon_ack[] = {0xF9, 0x01, 0xFF, 0x05, 0xA1, 0x01, 0x86, 0xF9};
static uint8_t cmux_frame_control_fcoff_cmd[] = {0xF9, 0x01, 0xFF, 0x05, 0x63, 0x01, 0x86, 0xF9};
static uint8_t cmux_frame_control_fcoff_ack[] = {0xF9, 0x01, 0xFF, 0x05, 0x61, 0x01, 0x86, 0xF9};

/*************************************************************************************************/
/*                                     DLCI2 AT CMUX frames                                      */
/*************************************************************************************************/
static uint8_t cmux_frame_dlci2_at_cgdcont[] = {
	0xF9, 0x0B, 0xEF, 0x43, 0x41, 0x54, 0x2B, 0x43, 0x47, 0x44, 0x43, 0x4F, 0x4E,
	0x54, 0x3D, 0x31, 0x2C, 0x22, 0x49, 0x50, 0x22, 0x2C, 0x22, 0x74, 0x72, 0x61,
	0x63, 0x6B, 0x75, 0x6E, 0x69, 0x74, 0x2E, 0x6D, 0x32, 0x6D, 0x22, 0x23, 0xF9};

static uint8_t cmux_frame_data_dlci2_at_cgdcont[] = {
	0x41, 0x54, 0x2B, 0x43, 0x47, 0x44, 0x43, 0x4F, 0x4E, 0x54, 0x3D,
	0x31, 0x2C, 0x22, 0x49, 0x50, 0x22, 0x2C, 0x22, 0x74, 0x72, 0x61,
	0x63, 0x6B, 0x75, 0x6E, 0x69, 0x74, 0x2E, 0x6D, 0x32, 0x6D, 0x22};

static uint8_t cmux_frame_dlci2_at_newline[] = {0xF9, 0x0B, 0xEF, 0x05, 0x0D, 0x0A, 0xB7, 0xF9};

static uint8_t cmux_frame_data_dlci2_at_newline[] = {0x0D, 0x0A};

/*************************************************************************************************/
/*                                     DLCI2 AT CMUX error frames				 */
/*************************************************************************************************/
static uint8_t cmux_frame_dlci2_at_cgdcont_invalid_length[] = {
	0xF9, 0x0B, 0xEF, 0xFE, 0x41, 0x54, 0x2B, 0x43, 0x47, 0x44, 0x43, 0x4F, 0x4E,
	0x54, 0x3D, 0x31, 0x2C, 0x22, 0x49, 0x50, 0x22, 0x2C, 0x22, 0x74, 0x72, 0x61,
	0x63, 0x6B, 0x75, 0x6E, 0x69, 0x74, 0x2E, 0x6D, 0x32, 0x6D, 0x22, 0x23, 0xF9};

/*************************************************************************************************/
/*                                    DLCI1 AT CMUX frames                                       */
/*************************************************************************************************/
static uint8_t cmux_frame_dlci1_at_at[] = {0xF9, 0x07, 0xEF, 0x05, 0x41, 0x54, 0x30, 0xF9};

static uint8_t cmux_frame_data_dlci1_at_at[] = {0x41, 0x54};

static uint8_t cmux_frame_dlci1_at_newline[] = {0xF9, 0x07, 0xEF, 0x05, 0x0D, 0x0A, 0x30, 0xF9};

static uint8_t cmux_frame_data_dlci1_at_newline[] = {0x0D, 0x0A};

/*************************************************************************************************/
/*                                DLCI1 AT CMUX Desync frames                                    */
/*************************************************************************************************/
static uint8_t cmux_frame_dlci1_at_at_desync[] = {0x41, 0x54, 0x30, 0xF9};

/*************************************************************************************************/
/*                                   DLCI2 PPP CMUX frames                                       */
/*************************************************************************************************/
static uint8_t cmux_frame_dlci2_ppp_52[] = {
	0xF9, 0x0B, 0xEF, 0x69, 0x7E, 0xFF, 0x7D, 0x23, 0xC0, 0x21, 0x7D, 0x21, 0x7D, 0x20, 0x7D,
	0x20, 0x7D, 0x38, 0x7D, 0x22, 0x7D, 0x26, 0x7D, 0x20, 0x7D, 0x20, 0x7D, 0x20, 0x7D, 0x20,
	0x7D, 0x23, 0x7D, 0x24, 0xC0, 0x23, 0x7D, 0x25, 0x7D, 0x26, 0x53, 0x96, 0x7D, 0x38, 0xAA,
	0x7D, 0x27, 0x7D, 0x22, 0x7D, 0x28, 0x7D, 0x22, 0xD5, 0xA8, 0x7E, 0xF6, 0xF9};

static uint8_t cmux_frame_data_dlci2_ppp_52[] = {
	0x7E, 0xFF, 0x7D, 0x23, 0xC0, 0x21, 0x7D, 0x21, 0x7D, 0x20, 0x7D, 0x20, 0x7D,
	0x38, 0x7D, 0x22, 0x7D, 0x26, 0x7D, 0x20, 0x7D, 0x20, 0x7D, 0x20, 0x7D, 0x20,
	0x7D, 0x23, 0x7D, 0x24, 0xC0, 0x23, 0x7D, 0x25, 0x7D, 0x26, 0x53, 0x96, 0x7D,
	0x38, 0xAA, 0x7D, 0x27, 0x7D, 0x22, 0x7D, 0x28, 0x7D, 0x22, 0xD5, 0xA8, 0x7E};

static uint8_t cmux_frame_dlci2_ppp_18[] = {0xF9, 0x0B, 0xEF, 0x25, 0x7E, 0xFF, 0x7D, 0x23,
					    0xC0, 0x21, 0x7D, 0x22, 0x7D, 0x21, 0x7D, 0x20,
					    0x7D, 0x24, 0x7D, 0x3C, 0x90, 0x7E, 0x8F, 0xF9};

static uint8_t cmux_frame_data_dlci2_ppp_18[] = {0x7E, 0xFF, 0x7D, 0x23, 0xC0, 0x21,
						 0x7D, 0x22, 0x7D, 0x21, 0x7D, 0x20,
						 0x7D, 0x24, 0x7D, 0x3C, 0x90, 0x7E};

static uint8_t cmux_frame_data_large[127] = {[0 ... 126] = 0xAA};

/*************************************************************************************************/
/*                                   Power Save CMUX frames                                      */
/*************************************************************************************************/

/*
 * PSC command from peer/MS to CMUX.
 * DLCI=0, CR=0 in address (MS/DCE sends commands with C/R=0), UIH+PF control,
 * PSC command type (ea=1, cr=1, value=0x10 -> 0x43), length=0 (0x01).
 * FCS computed over header {0x01, 0xFF, 0x05}.
 */
static uint8_t cmux_frame_control_psc_cmd[] = {0xF9, 0x01, 0xFF, 0x05, 0x43, 0x01, 0x86, 0xF9};

/*
 * PSC ack from CMUX to peer.
 * Mirrored frame: same address and control, PSC type with cr cleared (0x41).
 */
static uint8_t cmux_frame_control_psc_ack[] = {0xF9, 0x01, 0xFF, 0x05, 0x41, 0x01, 0x86, 0xF9};

/*
 * PSC command from CMUX acting as initiator (runtime power management).
 * DLCI=0, CR=1 in address (TE/initiator sends commands with C/R=1), UIH+PF,
 * PSC command type (0x43), length=0 (0x01).
 * FCS computed over header {0x03, 0xFF, 0x05}.
 */
static uint8_t cmux_frame_control_psc_initiator_cmd[] = {0xF9, 0x03, 0xFF, 0x05,
							 0x43, 0x01, 0xE7, 0xF9};

/*
 * PSC ack from peer to CMUX initiator.
 * DCE sends responses with C/R=1, so address stays 0x03; PSC type cr cleared (0x41).
 */
static uint8_t cmux_frame_control_psc_initiator_ack[] = {0xF9, 0x03, 0xFF, 0x05,
							 0x41, 0x01, 0xE7, 0xF9};

/*
 * NSC response from peer to the PSC command of the CMUX initiator.
 * NSC response type (ea=1, cr=0, value=0x04 -> 0x11), length=1 (0x03),
 * value is the PSC command type (0x43).
 */
static uint8_t cmux_frame_control_psc_initiator_nsc[] = {0xF9, 0x03, 0xEF, 0x07, 0x11,
							 0x03, 0x43, 0x11, 0xF9};

/*
 * Three flags should trigger peer to start retrying flag characters.
 * This is used for wakeup sequence.
 */
static const uint8_t wakeup_pattern[] = {0xF9, 0xF9, 0xF9};
static const uint8_t sof[] = {0xF9};

const static struct modem_backend_mock_transaction transaction_control_cld = {
	.get = cmux_frame_control_cld_cmd,
	.get_size = sizeof(cmux_frame_control_cld_cmd),
	.put = cmux_frame_control_cld_ack,
	.put_size = sizeof(cmux_frame_control_cld_ack)};

const static struct modem_backend_mock_transaction transaction_control_sabm = {
	.get = cmux_frame_control_sabm_cmd,
	.get_size = sizeof(cmux_frame_control_sabm_cmd),
	.put = cmux_frame_control_sabm_ack,
	.put_size = sizeof(cmux_frame_control_sabm_ack)};

const static struct modem_backend_mock_transaction transaction_dlci1_disc = {
	.get = cmux_frame_dlci1_disc_cmd,
	.get_size = sizeof(cmux_frame_dlci1_disc_cmd),
	.put = cmux_frame_dlci1_ua_ack,
	.put_size = sizeof(cmux_frame_dlci1_ua_ack)};

const static struct modem_backend_mock_transaction transaction_dlci2_disc = {
	.get = cmux_frame_dlci2_disc_cmd,
	.get_size = sizeof(cmux_frame_dlci2_disc_cmd),
	.put = cmux_frame_dlci2_ua_ack,
	.put_size = sizeof(cmux_frame_dlci2_ua_ack)};

const static struct modem_backend_mock_transaction transaction_dlci1_msc = {
	.get = cmux_frame_dlci1_msc_cmd,
	.get_size = sizeof(cmux_frame_dlci1_msc_cmd),
	.put = NULL,
	.put_size = 0};

const static struct modem_backend_mock_transaction transaction_dlci2_msc = {
	.get = cmux_frame_dlci2_msc_cmd,
	.get_size = sizeof(cmux_frame_dlci2_msc_cmd),
	.put = cmux_frame_dlci2_msc_ack,
	.put_size = sizeof(cmux_frame_dlci2_msc_ack)};

const static struct modem_backend_mock_transaction transaction_dlci1_sabm = {
	.get = cmux_frame_dlci1_sabm_cmd,
	.get_size = sizeof(cmux_frame_dlci1_sabm_cmd),
	.put = cmux_frame_dlci1_ua_ack,
	.put_size = sizeof(cmux_frame_dlci1_ua_ack),
	.next = &transaction_dlci1_msc};

const static struct modem_backend_mock_transaction transaction_dlci2_sabm = {
	.get = cmux_frame_dlci2_sabm_cmd,
	.get_size = sizeof(cmux_frame_dlci2_sabm_cmd),
	.put = cmux_frame_dlci2_ua_ack,
	.put_size = sizeof(cmux_frame_dlci2_ua_ack),
	.next = &transaction_dlci2_msc};

const static struct modem_backend_mock_transaction transaction_dlci2_ppp_with_msc = {
	.get = cmux_frame_dlci2_msc_fcon_cmd,
	.get_size = sizeof(cmux_frame_dlci2_msc_fcon_cmd),
	.put = cmux_frame_dlci2_msc_fcon_ack,
	.put_size = sizeof(cmux_frame_dlci2_msc_fcon_ack),
	.next = &transaction_dlci2_msc};

const static struct modem_backend_mock_transaction transaction_control_psc_initiator = {
	.get = cmux_frame_control_psc_initiator_cmd,
	.get_size = sizeof(cmux_frame_control_psc_initiator_cmd),
	.put = cmux_frame_control_psc_initiator_ack,
	.put_size = sizeof(cmux_frame_control_psc_initiator_ack),
};

const static struct modem_backend_mock_transaction transaction_retry_sof = {
	.get = sof,
	.get_size = sizeof(sof),
	.put = sof,
	.put_size = sizeof(sof),
	.next = &transaction_retry_sof,
	.optional = true};

const static struct modem_backend_mock_transaction transaction_wakeup_flags = {
	.get = wakeup_pattern,
	.get_size = sizeof(wakeup_pattern),
	.put = sof,
	.put_size = sizeof(sof),
	.next = &transaction_retry_sof};

static void test_modem_cmux_callback(struct modem_cmux *cmux, enum modem_cmux_event event,
				     void *user_data)
{
	if (event == MODEM_CMUX_EVENT_CONNECTED) {
		k_event_post(&cmux_event, EVENT_CMUX_CONNECTED);
		return;
	}

	if (event == MODEM_CMUX_EVENT_DISCONNECTED) {
		k_event_post(&cmux_event, EVENT_CMUX_DISCONNECTED);
		return;
	}
}

static bool wait_cmux_state(enum modem_cmux_state state, k_timeout_t timeout)
{
	return k_event_wait(&cmux.event, BIT(state), false, timeout) == BIT(state);
}

static void *test_modem_cmux_setup(void)
{
	uint32_t events;

	struct modem_cmux_dlci_config dlci1_config = {
		.dlci_address = 1,
		.receive_buf = dlci1_receive_buf,
		.receive_buf_size = sizeof(dlci1_receive_buf),
	};

	struct modem_cmux_dlci_config dlci2_config = {
		.dlci_address = 2,
		.receive_buf = dlci2_receive_buf,
		.receive_buf_size = sizeof(dlci2_receive_buf),
	};

	k_event_init(&cmux_event);

	struct modem_cmux_config cmux_config = {
		.callback = test_modem_cmux_callback,
		.user_data = NULL,
		.receive_buf = cmux_receive_buf,
		.receive_buf_size = sizeof(cmux_receive_buf),
		.transmit_buf = cmux_transmit_buf,
		.transmit_buf_size = ARRAY_SIZE(cmux_transmit_buf),
	};

	modem_cmux_init(&cmux, &cmux_config);
	dlci1_pipe = modem_cmux_dlci_init(&cmux, &dlci1, &dlci1_config);
	dlci2_pipe = modem_cmux_dlci_init(&cmux, &dlci2, &dlci2_config);

	const struct modem_backend_mock_config bus_mock_config = {
		.rx_buf = bus_mock_rx_buf,
		.rx_buf_size = sizeof(bus_mock_rx_buf),
		.tx_buf = bus_mock_tx_buf,
		.tx_buf_size = sizeof(bus_mock_tx_buf),
		.limit = 32,
	};

	bus_mock_pipe = modem_backend_mock_init(&bus_mock, &bus_mock_config);
	__ASSERT_NO_MSG(modem_pipe_open(bus_mock_pipe, K_SECONDS(10)) == 0);

	/* Connect CMUX */
	__ASSERT_NO_MSG(modem_cmux_attach(&cmux, bus_mock_pipe) == 0);
	modem_backend_mock_prime(&bus_mock, &transaction_control_sabm);
	__ASSERT_NO_MSG(modem_cmux_connect_async(&cmux) == 0);
	events = k_event_wait(&cmux_event, EVENT_CMUX_CONNECTED, false, K_MSEC(100));
	__ASSERT_NO_MSG(events == EVENT_CMUX_CONNECTED);

	/* Open DLCI channels */
	modem_pipe_attach(dlci1_pipe, test_modem_dlci1_pipe_callback, NULL);
	modem_backend_mock_prime(&bus_mock, &transaction_dlci1_sabm);
	__ASSERT_NO_MSG(modem_pipe_open_async(dlci1_pipe) == 0);
	events = k_event_wait(&cmux_event, EVENT_CMUX_DLCI1_OPEN, false, K_MSEC(100));
	__ASSERT_NO_MSG((events & EVENT_CMUX_DLCI1_OPEN));

	modem_pipe_attach(dlci2_pipe, test_modem_dlci2_pipe_callback, NULL);
	modem_backend_mock_prime(&bus_mock, &transaction_dlci2_sabm);
	__ASSERT_NO_MSG(modem_pipe_open_async(dlci2_pipe) == 0);
	events = k_event_wait(&cmux_event, EVENT_CMUX_DLCI2_OPEN, false, K_MSEC(100));
	__ASSERT_NO_MSG((events & EVENT_CMUX_DLCI2_OPEN));

	/* Consume the MSC command sent after DLCI opening */
	modem_backend_mock_wait_for_transaction(&bus_mock);

	return NULL;
}

static void test_modem_cmux_before(void *f)
{
	/* Reset events */
	k_event_clear(&cmux_event, UINT32_MAX);

	/* Reset mock pipes */
	modem_backend_mock_reset(&bus_mock);

	/* Start each test at the same transmit buffer offset. The mock matches
	 * transactions per write, and a frame that wraps around the end of the
	 * buffer is written in two parts.
	 */
	ring_buf_reset(&cmux.transmit_rb);

	cmux.state = MODEM_CMUX_STATE_CONNECTED;
	cmux.flow_control_on = true;
	k_event_set(&cmux.event, BIT(cmux.state));
	k_event_set(&dlci1_pipe->event, PIPE_EVENT_OPENED_BIT);
	k_event_set(&dlci2_pipe->event, PIPE_EVENT_OPENED_BIT);
	k_event_set(&bus_mock_pipe->event, PIPE_EVENT_OPENED_BIT);
}

static void test_modem_cmux_after(void *f)
{
	/* Restore the DLCI1 callback a test may have replaced */
	modem_pipe_attach(dlci1_pipe, test_modem_dlci1_pipe_callback, NULL);
}

ZTEST(modem_cmux, test_modem_cmux_receive_dlci2_at)
{
	int ret;
	uint32_t events;

	modem_backend_mock_put(&bus_mock, cmux_frame_dlci2_at_cgdcont,
			       sizeof(cmux_frame_dlci2_at_cgdcont));

	modem_backend_mock_put(&bus_mock, cmux_frame_dlci2_at_newline,
			       sizeof(cmux_frame_dlci2_at_newline));

	k_msleep(TRANSMISSION_DELAY_MS);

	events = k_event_test(&cmux_event, EVENT_CMUX_DLCI2_RECEIVE_READY);
	zassert_equal(events, EVENT_CMUX_DLCI2_RECEIVE_READY,
		      "Receive ready event not received for DLCI2 pipe");

	ret = modem_pipe_receive(dlci2_pipe, buffer2, sizeof(buffer2));
	zassert_true(ret == (sizeof(cmux_frame_data_dlci2_at_cgdcont) +
			     sizeof(cmux_frame_data_dlci2_at_newline)),
		     "Incorrect number of bytes received");

	zassert_true(memcmp(buffer2, cmux_frame_data_dlci2_at_cgdcont,
			    sizeof(cmux_frame_data_dlci2_at_cgdcont)) == 0,
		     "Incorrect data received");

	zassert_true(memcmp(&buffer2[sizeof(cmux_frame_data_dlci2_at_cgdcont)],
			    cmux_frame_data_dlci2_at_newline,
			    sizeof(cmux_frame_data_dlci2_at_newline)) == 0,
		     "Incorrect data received");
}

ZTEST(modem_cmux, test_modem_cmux_receive_dlci1_at)
{
	int ret;
	uint32_t events;

	modem_backend_mock_put(&bus_mock, cmux_frame_dlci1_at_at, sizeof(cmux_frame_dlci1_at_at));
	modem_backend_mock_put(&bus_mock, cmux_frame_dlci1_at_newline,
			       sizeof(cmux_frame_dlci1_at_newline));

	k_msleep(TRANSMISSION_DELAY_MS);

	events = k_event_test(&cmux_event, EVENT_CMUX_DLCI1_RECEIVE_READY);
	zassert_equal(events, EVENT_CMUX_DLCI1_RECEIVE_READY,
		      "Receive ready event not received for DLCI1 pipe");

	ret = modem_pipe_receive(dlci1_pipe, buffer1, sizeof(buffer1));
	zassert_true(ret == (sizeof(cmux_frame_data_dlci1_at_at) +
			     sizeof(cmux_frame_data_dlci1_at_newline)),
		     "Incorrect number of bytes received");

	zassert_true(memcmp(buffer1, cmux_frame_data_dlci1_at_at,
			    sizeof(cmux_frame_data_dlci1_at_at)) == 0,
		     "Incorrect data received");

	zassert_true(memcmp(&buffer1[sizeof(cmux_frame_data_dlci1_at_at)],
			    cmux_frame_data_dlci1_at_newline,
			    sizeof(cmux_frame_data_dlci1_at_newline)) == 0,
		     "Incorrect data received");
}

ZTEST(modem_cmux, test_modem_cmux_receive_dlci2_ppp)
{
	int ret;
	uint32_t events;

	/* Expect MSC command with FC bit on as we push 70 bytes into buffer of 127 and
	 * threshold is set to 65 bytes
	 */
	modem_backend_mock_prime(&bus_mock, &transaction_dlci2_ppp_with_msc);
	modem_backend_mock_put(&bus_mock, cmux_frame_dlci2_ppp_52, sizeof(cmux_frame_dlci2_ppp_52));
	modem_backend_mock_put(&bus_mock, cmux_frame_dlci2_ppp_18, sizeof(cmux_frame_dlci2_ppp_18));
	k_msleep(TRANSMISSION_DELAY_MS);

	events = k_event_test(&cmux_event, EVENT_CMUX_DLCI2_RECEIVE_READY);
	zassert_equal(events, EVENT_CMUX_DLCI2_RECEIVE_READY,
		      "Receive ready event not received for DLCI2 pipe");

	ret = modem_pipe_receive(dlci2_pipe, buffer2, sizeof(buffer2));
	zassert_true(ret == (sizeof(cmux_frame_data_dlci2_ppp_52) +
			     sizeof(cmux_frame_data_dlci2_ppp_18)),
		     "Incorrect number of bytes received");

	zassert_true(memcmp(buffer2, cmux_frame_data_dlci2_ppp_52,
			    sizeof(cmux_frame_data_dlci2_ppp_52)) == 0,
		     "Incorrect data received");

	zassert_true(memcmp(&buffer2[sizeof(cmux_frame_data_dlci2_ppp_52)],
			    cmux_frame_data_dlci2_ppp_18,
			    sizeof(cmux_frame_data_dlci2_ppp_18)) == 0,
		     "Incorrect data received");

	modem_backend_mock_wait_for_transaction(&bus_mock);
}

ZTEST(modem_cmux, test_modem_cmux_transmit_dlci2_ppp)
{
	int ret;
	uint32_t events;

	ret = modem_pipe_transmit(dlci2_pipe, cmux_frame_data_dlci2_ppp_52,
				  sizeof(cmux_frame_data_dlci2_ppp_52));
	zassert_true(ret == sizeof(cmux_frame_data_dlci2_ppp_52), "Failed to send DLCI2 PPP 52");

	events = k_event_wait(&cmux_event, EVENT_CMUX_DLCI2_TRANSMIT_IDLE, false, K_MSEC(200));
	zassert_equal(events, EVENT_CMUX_DLCI2_TRANSMIT_IDLE,
		      "Transmit idle event not received for DLCI2 pipe");

	k_event_clear(&cmux_event, EVENT_CMUX_DLCI2_TRANSMIT_IDLE);

	ret = modem_pipe_transmit(dlci2_pipe, cmux_frame_data_dlci2_ppp_18,
				  sizeof(cmux_frame_data_dlci2_ppp_18));
	zassert_true(ret == sizeof(cmux_frame_data_dlci2_ppp_18), "Failed to send DLCI2 PPP 18");

	events = k_event_wait(&cmux_event, EVENT_CMUX_DLCI2_TRANSMIT_IDLE, false, K_MSEC(200));
	zassert_equal(events, EVENT_CMUX_DLCI2_TRANSMIT_IDLE,
		      "Transmit idle event not received for DLCI2 pipe");

	ret = modem_backend_mock_get(&bus_mock, buffer2, sizeof(buffer2));
	zassert_true(ret == (sizeof(cmux_frame_dlci2_ppp_52) + sizeof(cmux_frame_dlci2_ppp_18)),
		     "Incorrect number of bytes transmitted");
}

ZTEST(modem_cmux, test_modem_cmux_resync)
{
	int ret;

	modem_backend_mock_put(&bus_mock, cmux_frame_dlci1_at_at_desync,
			       sizeof(cmux_frame_dlci1_at_at_desync));
	modem_backend_mock_put(&bus_mock, cmux_frame_dlci1_at_at, sizeof(cmux_frame_dlci1_at_at));
	modem_backend_mock_put(&bus_mock, cmux_frame_dlci1_at_newline,
			       sizeof(cmux_frame_dlci1_at_newline));

	k_msleep(TRANSMISSION_DELAY_MS);

	ret = modem_pipe_receive(dlci1_pipe, buffer1, sizeof(buffer1));

	zassert_true(ret == (sizeof(cmux_frame_data_dlci1_at_at) +
			     sizeof(cmux_frame_data_dlci1_at_newline)),
		     "Incorrect number of bytes received");

	zassert_true(memcmp(buffer1, cmux_frame_data_dlci1_at_at,
			    sizeof(cmux_frame_data_dlci1_at_at)) == 0,
		     "Incorrect data received");

	zassert_true(memcmp(&buffer1[sizeof(cmux_frame_data_dlci1_at_at)],
			    cmux_frame_data_dlci1_at_newline,
			    sizeof(cmux_frame_data_dlci1_at_newline)) == 0,
		     "Incorrect data received");
}

ZTEST(modem_cmux, test_modem_cmux_flow_control_dlci2)
{
	int ret;

	modem_backend_mock_put(&bus_mock, cmux_frame_control_fcoff_cmd,
			       sizeof(cmux_frame_control_fcoff_cmd));

	k_msleep(TRANSMISSION_DELAY_MS);

	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_true(ret == sizeof(cmux_frame_control_fcoff_ack),
		     "Incorrect number of bytes received");

	zassert_true(memcmp(buffer1, cmux_frame_control_fcoff_ack,
			    sizeof(cmux_frame_control_fcoff_ack)) == 0,
		     "Incorrect data received");

	ret = modem_pipe_transmit(dlci2_pipe, cmux_frame_data_dlci2_ppp_52,
				  sizeof(cmux_frame_data_dlci2_ppp_52));

	zassert_true(ret == 0, "Failed to block transmit while flow control is off");

	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_true(ret == 0, "FCOFF failed to prevent transmission of data");
	modem_backend_mock_put(&bus_mock, cmux_frame_control_fcon_cmd,
			       sizeof(cmux_frame_control_fcon_cmd));

	k_msleep(TRANSMISSION_DELAY_MS);

	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_true(ret == sizeof(cmux_frame_control_fcon_ack),
		     "Incorrect number of bytes received");

	zassert_true(memcmp(buffer1, cmux_frame_control_fcon_ack,
			    sizeof(cmux_frame_control_fcon_ack)) == 0,
		     "Incorrect data received");

	ret = modem_pipe_transmit(dlci2_pipe, cmux_frame_data_dlci2_ppp_52,
				  sizeof(cmux_frame_data_dlci2_ppp_52));

	zassert_true(ret == sizeof(cmux_frame_data_dlci2_ppp_52),
		     "Transmit failed after flow control is enabled");

	k_msleep(TRANSMISSION_DELAY_MS);

	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_true(ret == sizeof(cmux_frame_dlci2_ppp_52),
		     "Transmit failed after flow control is enabled");

	zassert_true(memcmp(buffer1, cmux_frame_dlci2_ppp_52, sizeof(cmux_frame_dlci2_ppp_52)) == 0,
		     "Incorrect data received");
}

ZTEST(modem_cmux, test_modem_cmux_receive_flow_control_dlci2)
{
	int ret;

	/* Start with an empty receive buffer */
	modem_pipe_receive(dlci2_pipe, buffer2, sizeof(buffer2));
	k_msleep(TRANSMISSION_DELAY_MS);
	modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));

	/* Fill the receive buffer above the flow control threshold */
	modem_backend_mock_put(&bus_mock, cmux_frame_dlci2_ppp_52, sizeof(cmux_frame_dlci2_ppp_52));
	modem_backend_mock_put(&bus_mock, cmux_frame_dlci2_ppp_18, sizeof(cmux_frame_dlci2_ppp_18));
	k_msleep(TRANSMISSION_DELAY_MS);

	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_equal(ret, sizeof(cmux_frame_dlci2_msc_fcon_cmd), "MSC with FC set not sent");
	zassert_mem_equal(buffer1, cmux_frame_dlci2_msc_fcon_cmd,
			  sizeof(cmux_frame_dlci2_msc_fcon_cmd), "Incorrect MSC with FC set");

	/* Draining the receive buffer clears flow control */
	ret = modem_pipe_receive(dlci2_pipe, buffer2, sizeof(buffer2));
	zassert_equal(ret,
		      sizeof(cmux_frame_data_dlci2_ppp_52) + sizeof(cmux_frame_data_dlci2_ppp_18),
		      "Incorrect number of bytes received");
	k_msleep(TRANSMISSION_DELAY_MS);

	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_equal(ret, sizeof(cmux_frame_dlci2_msc_cmd), "MSC with FC cleared not sent");
	zassert_mem_equal(buffer1, cmux_frame_dlci2_msc_cmd, sizeof(cmux_frame_dlci2_msc_cmd),
			  "Incorrect MSC with FC cleared");
}

ZTEST(modem_cmux, test_modem_cmux_reopen_clears_receive_flow_control_dlci2)
{
	uint32_t events;
	int ret;

	/* Start with an empty receive buffer */
	modem_pipe_receive(dlci2_pipe, buffer2, sizeof(buffer2));
	k_msleep(TRANSMISSION_DELAY_MS);
	modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));

	/* Fill the receive buffer above the flow control threshold */
	modem_backend_mock_put(&bus_mock, cmux_frame_dlci2_ppp_52, sizeof(cmux_frame_dlci2_ppp_52));
	modem_backend_mock_put(&bus_mock, cmux_frame_dlci2_ppp_18, sizeof(cmux_frame_dlci2_ppp_18));
	k_msleep(TRANSMISSION_DELAY_MS);

	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_equal(ret, sizeof(cmux_frame_dlci2_msc_fcon_cmd), "MSC with FC set not sent");

	/* Close the DLCI without draining the receive buffer */
	modem_backend_mock_prime(&bus_mock, &transaction_dlci2_disc);
	zassert_ok(modem_pipe_close(dlci2_pipe, K_SECONDS(10)), "Failed to close DLCI2");

	/* Reopening resets the receive buffer, so flow control must be cleared */
	zassert_ok(modem_pipe_open_async(dlci2_pipe), "Failed to open DLCI2 pipe");
	k_msleep(TRANSMISSION_DELAY_MS);

	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_equal(ret, sizeof(cmux_frame_dlci2_sabm_cmd), "SABM not sent");
	modem_backend_mock_put(&bus_mock, cmux_frame_dlci2_ua_ack, sizeof(cmux_frame_dlci2_ua_ack));
	events = k_event_wait(&cmux_event, EVENT_CMUX_DLCI2_OPEN, false, K_MSEC(100));
	zassert_true(events & EVENT_CMUX_DLCI2_OPEN, "DLCI2 not opened");
	k_msleep(TRANSMISSION_DELAY_MS);

	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_equal(ret, sizeof(cmux_frame_dlci2_msc_cmd), "MSC not sent after open");
	zassert_mem_equal(buffer1, cmux_frame_dlci2_msc_cmd, sizeof(cmux_frame_dlci2_msc_cmd),
			  "MSC after open has FC set");
}

ZTEST(modem_cmux, test_modem_cmux_receive_overrun_dlci2)
{
	uint32_t receive_dropped;
	int ret;

	/* Start with an empty receive buffer */
	modem_pipe_receive(dlci2_pipe, buffer2, sizeof(buffer2));
	k_msleep(TRANSMISSION_DELAY_MS);
	modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));

	receive_dropped = modem_cmux_get_receive_dropped(&cmux);

	/* Three frames do not fit in the DLCI receive buffer */
	for (int i = 0; i < 3; i++) {
		modem_backend_mock_put(&bus_mock, cmux_frame_dlci2_ppp_52,
				       sizeof(cmux_frame_dlci2_ppp_52));
	}
	k_msleep(TRANSMISSION_DELAY_MS);

	ret = modem_pipe_receive(dlci2_pipe, buffer2, sizeof(buffer2));
	zassert_true(ret > 0, "No data received");
	zassert_true(ret < 3 * sizeof(cmux_frame_data_dlci2_ppp_52), "No data dropped");
	zassert_equal(modem_cmux_get_receive_dropped(&cmux) - receive_dropped,
		      3 * sizeof(cmux_frame_data_dlci2_ppp_52) - ret,
		      "Incorrect number of dropped bytes");

	/* Consume the MSC commands sent for flow control */
	k_msleep(TRANSMISSION_DELAY_MS);
	modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
}

/* Stop the bus transmitting and fill the CMUX transmit buffer with data */
static void test_modem_cmux_fill_transmit_buffer(void)
{
	bus_mock.transmit_paused = true;

	while (modem_pipe_transmit(dlci2_pipe, cmux_frame_data_large,
				   sizeof(cmux_frame_data_large)) > 0) {
	}
}

/* Let the bus transmit the CMUX transmit buffer again */
static void test_modem_cmux_resume_transmit(void)
{
	bus_mock.transmit_pause_after = 0;
	bus_mock.transmit_paused = false;
	zassert_ok(modem_pipe_transmit(dlci2_pipe, NULL, 0));
	k_msleep(TRANSMISSION_DELAY_MS * 5);
}

ZTEST(modem_cmux, test_modem_cmux_receive_flow_control_retry)
{
	int ret;

	/* Start with an empty receive buffer */
	modem_pipe_receive(dlci2_pipe, buffer2, sizeof(buffer2));
	k_msleep(TRANSMISSION_DELAY_MS);

	/* Fill the receive buffer above the flow control threshold */
	modem_backend_mock_put(&bus_mock, cmux_frame_dlci2_ppp_52, sizeof(cmux_frame_dlci2_ppp_52));
	modem_backend_mock_put(&bus_mock, cmux_frame_dlci2_ppp_18, sizeof(cmux_frame_dlci2_ppp_18));
	k_msleep(TRANSMISSION_DELAY_MS);
	modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));

	/* Draining the receive buffer while the transmit buffer is full */
	test_modem_cmux_fill_transmit_buffer();
	modem_pipe_receive(dlci2_pipe, buffer2, sizeof(buffer2));
	k_msleep(TRANSMISSION_DELAY_MS);

	/* The MSC clearing flow control follows the queued data */
	test_modem_cmux_resume_transmit();
	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_true(ret > (int)sizeof(cmux_frame_dlci2_msc_cmd), "Queued data not sent");
	zassert_mem_equal(&buffer1[ret - sizeof(cmux_frame_dlci2_msc_cmd)],
			  cmux_frame_dlci2_msc_cmd, sizeof(cmux_frame_dlci2_msc_cmd),
			  "MSC with FC cleared not sent");
}

ZTEST(modem_cmux, test_modem_cmux_receive_flow_control_retry_not_drained)
{
	int ret;

	/* Start with an empty receive buffer */
	modem_pipe_receive(dlci2_pipe, buffer2, sizeof(buffer2));
	k_msleep(TRANSMISSION_DELAY_MS);

	/* Fill the receive buffer above the flow control threshold */
	modem_backend_mock_put(&bus_mock, cmux_frame_dlci2_ppp_52, sizeof(cmux_frame_dlci2_ppp_52));
	modem_backend_mock_put(&bus_mock, cmux_frame_dlci2_ppp_18, sizeof(cmux_frame_dlci2_ppp_18));
	k_msleep(TRANSMISSION_DELAY_MS);
	modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));

	/* Draining the receive buffer while the transmit buffer is full */
	test_modem_cmux_fill_transmit_buffer();
	modem_pipe_receive(dlci2_pipe, buffer2, sizeof(buffer2));
	k_msleep(TRANSMISSION_DELAY_MS);
	zassert_true(dlci2.msc_pending, "MSC with FC cleared should be pending");

	/* Free some space, without letting the transmit buffer drain */
	bus_mock.transmit_pause_after = 1;
	bus_mock.transmit_paused = false;
	zassert_ok(modem_pipe_transmit(dlci2_pipe, NULL, 0));
	k_msleep(TRANSMISSION_DELAY_MS);
	zassert_false(ring_buf_is_empty(&cmux.transmit_rb), "Transmit buffer should not drain");
	zassert_false(dlci2.msc_pending, "MSC should be queued once space is freed");

	/* The MSC clearing flow control follows the queued data */
	test_modem_cmux_resume_transmit();
	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_true(ret > (int)sizeof(cmux_frame_dlci2_msc_cmd), "Queued data not sent");
	zassert_mem_equal(&buffer1[ret - sizeof(cmux_frame_dlci2_msc_cmd)],
			  cmux_frame_dlci2_msc_cmd, sizeof(cmux_frame_dlci2_msc_cmd),
			  "MSC with FC cleared not sent");
}

ZTEST(modem_cmux, test_modem_cmux_power_save_psc_not_sent)
{
	bool saved_rpm = cmux.config.enable_runtime_power_management;
	k_timeout_t saved_timeout = cmux.config.idle_timeout;

	test_modem_cmux_fill_transmit_buffer();

	/* PSC cannot be queued when the idle timeout expires */
	cmux.config.enable_runtime_power_management = true;
	cmux.config.idle_timeout = K_MSEC(100);
	zassert_ok(modem_pipe_transmit(dlci1_pipe, NULL, 0),
		   "Empty transmit to arm idle timer should succeed");
	k_msleep(150);
	zassert_equal(cmux.state, MODEM_CMUX_STATE_CONNECTED,
		      "CMUX should stay CONNECTED when PSC is not sent");

	cmux.config.enable_runtime_power_management = saved_rpm;
	cmux.config.idle_timeout = saved_timeout;
	k_work_cancel_delayable(&cmux.runtime_pm_work);
	test_modem_cmux_resume_transmit();
}

ZTEST(modem_cmux, test_modem_cmux_msc_cmd_ack)
{
	int ret;

	modem_backend_mock_put(&bus_mock, cmux_frame_control_msc_cmd,
			       sizeof(cmux_frame_control_msc_cmd));

	k_msleep(TRANSMISSION_DELAY_MS);

	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_true(ret == sizeof(cmux_frame_control_msc_ack),
		     "Incorrect number of bytes received");

	zassert_true(memcmp(buffer1, cmux_frame_control_msc_ack,
			    sizeof(cmux_frame_control_msc_ack)) == 0,
		     "Incorrect MSC ACK received");
}

ZTEST(modem_cmux, test_modem_cmux_flow_control_reset_on_open)
{
	/* Peer MSC with RTR cleared stops transmission on DLCI1 */
	modem_backend_mock_put(&bus_mock, cmux_frame_control_msc_cmd,
			       sizeof(cmux_frame_control_msc_cmd));
	k_msleep(TRANSMISSION_DELAY_MS);
	zassert_equal(modem_pipe_transmit(dlci1_pipe, cmux_frame_data_dlci1_at_at,
					  sizeof(cmux_frame_data_dlci1_at_at)),
		      0, "Transmit should be blocked by flow control");

	/* Flow control from the previous session does not apply after reopening */
	modem_backend_mock_prime(&bus_mock, &transaction_dlci1_disc);
	zassert_ok(modem_pipe_close(dlci1_pipe, K_SECONDS(10)), "Failed to close DLCI1");
	modem_backend_mock_prime(&bus_mock, &transaction_dlci1_sabm);
	zassert_ok(modem_pipe_open(dlci1_pipe, K_SECONDS(10)), "Failed to open DLCI1 pipe");
	modem_backend_mock_wait_for_transaction(&bus_mock);

	zassert_equal(modem_pipe_transmit(dlci1_pipe, cmux_frame_data_dlci1_at_at,
					  sizeof(cmux_frame_data_dlci1_at_at)),
		      sizeof(cmux_frame_data_dlci1_at_at),
		      "Transmit should not be blocked after reopening");
}

ZTEST(modem_cmux, test_modem_cmux_dlci1_close_open)
{
	int ret;
	uint32_t events;

	/* Close DLCI1 */
	zassert_true(modem_pipe_close_async(dlci1_pipe) == 0, "Failed to close DLCI1 pipe");

	k_msleep(TRANSMISSION_DELAY_MS);

	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_true(ret == sizeof(cmux_frame_dlci1_disc_cmd),
		     "Incorrect number of bytes received for DLCI1 close cmd");

	zassert_true(
		memcmp(buffer1, cmux_frame_dlci1_disc_cmd, sizeof(cmux_frame_dlci1_disc_cmd)) == 0,
		"Incorrect DLCI1 close cmd received");

	modem_backend_mock_put(&bus_mock, cmux_frame_dlci1_ua_ack, sizeof(cmux_frame_dlci1_ua_ack));

	events = k_event_wait_all(&cmux_event, (EVENT_CMUX_DLCI1_CLOSED), false, K_MSEC(100));

	zassert_true((events & EVENT_CMUX_DLCI1_CLOSED), "DLCI1 not closed as expected");

	/* Wait for potential T2 timeout */
	k_msleep(CONFIG_MODEM_CMUX_T2_TIMEOUT + TRANSMISSION_DELAY_MS);

	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_true(ret == 0, "Received unexpected data");

	/* Open DLCI1 */
	zassert_true(modem_pipe_open_async(dlci1_pipe) == 0, "Failed to open DLCI1 pipe");

	k_msleep(TRANSMISSION_DELAY_MS);

	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_true(ret == sizeof(cmux_frame_dlci1_sabm_cmd),
		     "Incorrect number of bytes received for DLCI1 open cmd");

	zassert_true(
		memcmp(buffer1, cmux_frame_dlci1_sabm_cmd, sizeof(cmux_frame_dlci1_sabm_cmd)) == 0,
		"Incorrect DLCI1 open cmd received");

	modem_backend_mock_put(&bus_mock, cmux_frame_dlci1_sabm_ack,
			       sizeof(cmux_frame_dlci1_sabm_ack));

	events = k_event_wait_all(&cmux_event, (EVENT_CMUX_DLCI1_OPEN), false, K_MSEC(100));

	zassert_true((events & EVENT_CMUX_DLCI1_OPEN), "DLCI1 not opened as expected");

	modem_backend_mock_prime(&bus_mock, &transaction_dlci1_msc);
	modem_backend_mock_wait_for_transaction(&bus_mock);

	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_true(ret == 0, "Received unexpected data");
}

ZTEST(modem_cmux, test_modem_cmux_disconnect_connect)
{
	uint32_t events;
	int ret;

	/* Disconnect CMUX */
	zassert_true(modem_pipe_close_async(dlci1_pipe) == 0, "Failed to close DLCI1");
	zassert_true(modem_pipe_close_async(dlci2_pipe) == 0, "Failed to close DLCI2");

	modem_backend_mock_put(&bus_mock, cmux_frame_dlci1_ua_ack, sizeof(cmux_frame_dlci1_ua_ack));

	modem_backend_mock_put(&bus_mock, cmux_frame_dlci2_ua_ack, sizeof(cmux_frame_dlci2_ua_ack));

	events = k_event_wait_all(&cmux_event, (EVENT_CMUX_DLCI1_CLOSED | EVENT_CMUX_DLCI2_CLOSED),
				  false, K_MSEC(100));

	zassert_true((events & EVENT_CMUX_DLCI1_CLOSED), "Failed to close DLCI1");
	zassert_true((events & EVENT_CMUX_DLCI2_CLOSED), "Failed to close DLCI2");

	/* Discard CMUX DLCI DISC commands */
	modem_backend_mock_reset(&bus_mock);
	zassert_true(modem_cmux_disconnect_async(&cmux) == 0, "Failed to disconnect CMUX");

	k_msleep(TRANSMISSION_DELAY_MS);

	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));

	zassert_true(ret == sizeof(cmux_frame_control_cld_cmd),
		     "Incorrect number of bytes received for CLD cmd");

	zassert_true(memcmp(buffer1, cmux_frame_control_cld_cmd,
			    sizeof(cmux_frame_control_cld_cmd)) == 0,
		     "Incorrect DLC cmd received");

	modem_backend_mock_put(&bus_mock, cmux_frame_control_cld_ack,
			       sizeof(cmux_frame_control_cld_ack));

	events = k_event_wait_all(&cmux_event, (EVENT_CMUX_DISCONNECTED), false, K_MSEC(100));
	zassert_true((events & EVENT_CMUX_DISCONNECTED), "Failed to disconnect CMUX");

	/* Wait for potential T2 timeout */
	k_msleep(CONFIG_MODEM_CMUX_T2_TIMEOUT + TRANSMISSION_DELAY_MS);

	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_true(ret == 0, "Received unexpected data");

	/* Reconnect CMUX */
	zassert_true(modem_cmux_connect_async(&cmux) == 0, "Failed to connect CMUX");

	k_msleep(TRANSMISSION_DELAY_MS);

	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_true(ret == sizeof(cmux_frame_control_sabm_cmd),
		     "Incorrect number of bytes received for SABM cmd");

	zassert_true(memcmp(buffer1, cmux_frame_control_sabm_cmd,
			    sizeof(cmux_frame_control_sabm_cmd)) == 0,
		     "Incorrect SABM cmd received");

	modem_backend_mock_put(&bus_mock, cmux_frame_control_sabm_ack,
			       sizeof(cmux_frame_control_sabm_ack));

	events = k_event_wait_all(&cmux_event, (EVENT_CMUX_CONNECTED), false, K_MSEC(100));
	zassert_true((events & EVENT_CMUX_CONNECTED), "Failed to connect CMUX");

	/* Wait for potential T2 timeout */
	k_msleep(CONFIG_MODEM_CMUX_T2_TIMEOUT + TRANSMISSION_DELAY_MS);

	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_true(ret == 0, "Received unexpected data");

	/* Open DLCI1 */
	zassert_true(modem_pipe_open_async(dlci1_pipe) == 0, "Failed to open DLCI1 pipe");

	k_msleep(TRANSMISSION_DELAY_MS);

	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_true(ret == sizeof(cmux_frame_dlci1_sabm_cmd),
		     "Incorrect number of bytes received for DLCI1 open cmd");

	zassert_true(
		memcmp(buffer1, cmux_frame_dlci1_sabm_cmd, sizeof(cmux_frame_dlci1_sabm_cmd)) == 0,
		"Incorrect DLCI1 open cmd received");

	modem_backend_mock_put(&bus_mock, cmux_frame_dlci1_sabm_ack,
			       sizeof(cmux_frame_dlci1_sabm_ack));

	events = k_event_wait_all(&cmux_event, (EVENT_CMUX_DLCI1_OPEN), false, K_MSEC(100));

	zassert_true((events & EVENT_CMUX_DLCI1_OPEN), "DLCI1 not opened as expected");

	modem_backend_mock_prime(&bus_mock, &transaction_dlci1_msc);
	modem_backend_mock_wait_for_transaction(&bus_mock);

	/* Wait for potential T2 timeout */
	k_msleep(CONFIG_MODEM_CMUX_T2_TIMEOUT + TRANSMISSION_DELAY_MS);

	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_true(ret == 0, "Received unexpected data");

	/* Open DLCI2 */
	zassert_true(modem_pipe_open_async(dlci2_pipe) == 0, "Failed to open DLCI2 pipe");

	k_msleep(TRANSMISSION_DELAY_MS);

	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_true(ret == sizeof(cmux_frame_dlci2_sabm_cmd),
		     "Incorrect number of bytes received for DLCI1 open cmd");

	zassert_true(
		memcmp(buffer1, cmux_frame_dlci2_sabm_cmd, sizeof(cmux_frame_dlci2_sabm_cmd)) == 0,
		"Incorrect DLCI1 open cmd received");

	modem_backend_mock_put(&bus_mock, cmux_frame_dlci2_sabm_ack,
			       sizeof(cmux_frame_dlci2_sabm_ack));

	events = k_event_wait_all(&cmux_event, (EVENT_CMUX_DLCI2_OPEN), false, K_MSEC(100));

	zassert_true((events & EVENT_CMUX_DLCI2_OPEN), "DLCI2 not opened as expected");

	modem_backend_mock_prime(&bus_mock, &transaction_dlci2_msc);
	modem_backend_mock_wait_for_transaction(&bus_mock);

	/* Wait for potential T2 timeout */
	k_msleep(CONFIG_MODEM_CMUX_T2_TIMEOUT + TRANSMISSION_DELAY_MS);

	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_true(ret == 0, "Received unexpected data");
}

ZTEST(modem_cmux, test_modem_cmux_disconnect_connect_sync)
{
	modem_backend_mock_prime(&bus_mock, &transaction_dlci1_disc);
	zassert_true(modem_pipe_close(dlci1_pipe, K_SECONDS(10)) == 0, "Failed to close DLCI1");
	modem_backend_mock_prime(&bus_mock, &transaction_dlci2_disc);
	zassert_true(modem_pipe_close(dlci2_pipe, K_SECONDS(10)) == 0, "Failed to close DLCI2");

	/* Clear any pending data before CLD transaction */
	modem_backend_mock_reset(&bus_mock);

	modem_backend_mock_prime(&bus_mock, &transaction_control_cld);
	zassert_true(modem_cmux_disconnect(&cmux) == 0, "Failed to disconnect CMUX");
	zassert_true(modem_cmux_disconnect(&cmux) == -EALREADY, "Should already be disconnected");

	modem_backend_mock_prime(&bus_mock, &transaction_control_sabm);
	zassert_true(modem_cmux_connect(&cmux) == 0, "Failed to connect CMUX");
	zassert_true(modem_cmux_connect(&cmux) == -EALREADY, "Should already be connected");

	modem_backend_mock_prime(&bus_mock, &transaction_dlci1_sabm);
	zassert_true(modem_pipe_open(dlci1_pipe, K_SECONDS(10)) == 0, "Failed to open DLCI1 pipe");
	modem_backend_mock_wait_for_transaction(&bus_mock);
	modem_backend_mock_prime(&bus_mock, &transaction_dlci2_sabm);
	zassert_true(modem_pipe_open(dlci2_pipe, K_SECONDS(10)) == 0, "Failed to open DLCI2 pipe");
	modem_backend_mock_wait_for_transaction(&bus_mock);
}

ZTEST(modem_cmux, test_modem_cmux_dlci_close_open_sync)
{
	modem_backend_mock_prime(&bus_mock, &transaction_dlci1_disc);
	zassert_true(modem_pipe_close(dlci1_pipe, K_SECONDS(10)) == 0, "Failed to close DLCI1");
	modem_backend_mock_prime(&bus_mock, &transaction_dlci2_disc);
	zassert_true(modem_pipe_close(dlci2_pipe, K_SECONDS(10)) == 0, "Failed to close DLCI2");
	modem_backend_mock_prime(&bus_mock, &transaction_dlci1_sabm);
	zassert_true(modem_pipe_open(dlci1_pipe, K_SECONDS(10)) == 0, "Failed to open DLCI1 pipe");
	modem_backend_mock_wait_for_transaction(&bus_mock);
	modem_backend_mock_prime(&bus_mock, &transaction_dlci2_sabm);
	zassert_true(modem_pipe_open(dlci2_pipe, K_SECONDS(10)) == 0, "Failed to open DLCI2 pipe");
	modem_backend_mock_wait_for_transaction(&bus_mock);
}

static int count_frames(const uint8_t *buf, int len, const uint8_t *frame, size_t frame_len)
{
	int count = 0;

	for (int i = 0; (i + frame_len) <= len; i += frame_len) {
		if (memcmp(&buf[i], frame, frame_len) == 0) {
			count++;
		}
	}

	return count;
}

ZTEST(modem_cmux, test_modem_cmux_dlci_open_retries)
{
	uint32_t events;
	int ret;

	modem_backend_mock_prime(&bus_mock, &transaction_dlci1_disc);
	zassert_ok(modem_pipe_close(dlci1_pipe, K_SECONDS(10)), "Failed to close DLCI1");
	modem_backend_mock_prime(&bus_mock, &transaction_dlci2_disc);
	zassert_ok(modem_pipe_close(dlci2_pipe, K_SECONDS(10)), "Failed to close DLCI2");
	modem_backend_mock_reset(&bus_mock);
	k_event_clear(&cmux_event, UINT32_MAX);

	/* Open both DLCIs at once, the peer never responds */
	zassert_ok(modem_pipe_open_async(dlci1_pipe));
	zassert_ok(modem_pipe_open_async(dlci2_pipe));
	events = k_event_wait_all(&cmux_event, EVENT_CMUX_DLCI1_CLOSED | EVENT_CMUX_DLCI2_CLOSED,
				  false, K_MSEC(CONFIG_MODEM_CMUX_T1_TIMEOUT *
						(MODEM_CMUX_N2_RETRIES + 2)));
	zassert_equal(events, EVENT_CMUX_DLCI1_CLOSED | EVENT_CMUX_DLCI2_CLOSED,
		      "DLCI open should fail");

	/* Each DLCI sends SABM once and retries it N2 times */
	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_equal(count_frames(buffer1, ret, cmux_frame_dlci1_sabm_cmd,
				   sizeof(cmux_frame_dlci1_sabm_cmd)),
		      MODEM_CMUX_N2_RETRIES + 1, "Incorrect number of DLCI1 SABM frames");
	zassert_equal(count_frames(buffer1, ret, cmux_frame_dlci2_sabm_cmd,
				   sizeof(cmux_frame_dlci2_sabm_cmd)),
		      MODEM_CMUX_N2_RETRIES + 1, "Incorrect number of DLCI2 SABM frames");

	/* Restore DLCIs */
	modem_backend_mock_prime(&bus_mock, &transaction_dlci1_sabm);
	zassert_ok(modem_pipe_open(dlci1_pipe, K_SECONDS(10)), "Failed to open DLCI1 pipe");
	modem_backend_mock_wait_for_transaction(&bus_mock);
	modem_backend_mock_prime(&bus_mock, &transaction_dlci2_sabm);
	zassert_ok(modem_pipe_open(dlci2_pipe, K_SECONDS(10)), "Failed to open DLCI2 pipe");
	modem_backend_mock_wait_for_transaction(&bus_mock);
}

ZTEST(modem_cmux, test_modem_cmux_dlci_close_while_opening)
{
	uint32_t events;
	int ret;

	modem_backend_mock_prime(&bus_mock, &transaction_dlci1_disc);
	zassert_ok(modem_pipe_close(dlci1_pipe, K_SECONDS(10)), "Failed to close DLCI1");
	modem_backend_mock_reset(&bus_mock);
	k_event_clear(&cmux_event, UINT32_MAX);

	/* Pipe state as for a pipe that has never been opened, otherwise the pipe
	 * reports it is already closed without requesting the close from CMUX.
	 */
	k_event_clear(&dlci1_pipe->event, UINT32_MAX);

	/* Start opening, the peer does not respond */
	zassert_ok(modem_pipe_open_async(dlci1_pipe));
	k_msleep(TRANSMISSION_DELAY_MS);
	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_equal(ret, sizeof(cmux_frame_dlci1_sabm_cmd), "SABM not sent");

	/* Close while opening */
	zassert_ok(modem_pipe_close_async(dlci1_pipe));
	k_msleep(TRANSMISSION_DELAY_MS);
	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_equal(ret, sizeof(cmux_frame_dlci1_disc_cmd), "DISC not sent");
	zassert_mem_equal(buffer1, cmux_frame_dlci1_disc_cmd, sizeof(cmux_frame_dlci1_disc_cmd),
			  "Incorrect DISC sent");

	/* The peer answers the SABM, then the DISC */
	modem_backend_mock_put(&bus_mock, cmux_frame_dlci1_ua_ack, sizeof(cmux_frame_dlci1_ua_ack));
	events = k_event_wait(&cmux_event, EVENT_CMUX_DLCI1_CLOSED, false,
			      K_MSEC(TRANSMISSION_DELAY_MS));
	zassert_equal(events, 0, "DLCI1 closed by the UA to its SABM");

	modem_backend_mock_put(&bus_mock, cmux_frame_dlci1_ua_ack, sizeof(cmux_frame_dlci1_ua_ack));
	events = k_event_wait(&cmux_event, EVENT_CMUX_DLCI1_CLOSED, false, K_MSEC(100));
	zassert_equal(events, EVENT_CMUX_DLCI1_CLOSED, "DLCI1 not closed");

	/* Neither opening nor closing is retried */
	k_msleep(CONFIG_MODEM_CMUX_T1_TIMEOUT + TRANSMISSION_DELAY_MS);
	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_equal(ret, 0, "Unexpected data sent after close");

	modem_backend_mock_prime(&bus_mock, &transaction_dlci1_sabm);
	zassert_ok(modem_pipe_open(dlci1_pipe, K_SECONDS(10)), "Failed to open DLCI1 pipe");
	modem_backend_mock_wait_for_transaction(&bus_mock);
}

ZTEST(modem_cmux, test_modem_cmux_dlci_close_while_opening_disc_lost)
{
	uint32_t events;
	int ret;

	modem_backend_mock_prime(&bus_mock, &transaction_dlci1_disc);
	zassert_ok(modem_pipe_close(dlci1_pipe, K_SECONDS(10)), "Failed to close DLCI1");
	modem_backend_mock_reset(&bus_mock);
	k_event_clear(&cmux_event, UINT32_MAX);

	/* Pipe state as for a pipe that has never been opened, otherwise the pipe
	 * reports it is already closed without requesting the close from CMUX.
	 */
	k_event_clear(&dlci1_pipe->event, UINT32_MAX);

	/* Start opening, the peer has not responded yet */
	zassert_ok(modem_pipe_open_async(dlci1_pipe));
	k_msleep(TRANSMISSION_DELAY_MS);
	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_equal(ret, sizeof(cmux_frame_dlci1_sabm_cmd), "SABM not sent");

	/* Close while opening, the peer never receives the DISC */
	zassert_ok(modem_pipe_close_async(dlci1_pipe));
	k_msleep(TRANSMISSION_DELAY_MS);
	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_equal(ret, sizeof(cmux_frame_dlci1_disc_cmd), "DISC not sent");

	/* The peer answers the SABM and opens the DLCI on its side. The DLCI is
	 * still open on the peer, so the close continues.
	 */
	modem_backend_mock_put(&bus_mock, cmux_frame_dlci1_ua_ack, sizeof(cmux_frame_dlci1_ua_ack));
	events = k_event_wait(&cmux_event, EVENT_CMUX_DLCI1_CLOSED, false,
			      K_MSEC(TRANSMISSION_DELAY_MS));
	zassert_equal(events, 0, "DLCI1 closed by the UA to its SABM");

	/* DISC is retried */
	k_msleep(CONFIG_MODEM_CMUX_T1_TIMEOUT + TRANSMISSION_DELAY_MS);
	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_equal(ret, sizeof(cmux_frame_dlci1_disc_cmd), "DISC not retried");
	zassert_mem_equal(buffer1, cmux_frame_dlci1_disc_cmd, sizeof(cmux_frame_dlci1_disc_cmd),
			  "Incorrect DISC sent");

	/* The UA to the DISC closes the DLCI */
	modem_backend_mock_put(&bus_mock, cmux_frame_dlci1_ua_ack, sizeof(cmux_frame_dlci1_ua_ack));
	events = k_event_wait(&cmux_event, EVENT_CMUX_DLCI1_CLOSED, false, K_MSEC(100));
	zassert_equal(events, EVENT_CMUX_DLCI1_CLOSED, "DLCI1 not closed");

	modem_backend_mock_prime(&bus_mock, &transaction_dlci1_sabm);
	zassert_ok(modem_pipe_open(dlci1_pipe, K_SECONDS(10)), "Failed to open DLCI1 pipe");
	modem_backend_mock_wait_for_transaction(&bus_mock);
}

ZTEST(modem_cmux, test_modem_cmux_dlci_peer_disc)
{
	uint32_t events;
	int ret;

	/* Start closing */
	zassert_ok(modem_pipe_close_async(dlci1_pipe));
	k_msleep(TRANSMISSION_DELAY_MS);
	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_equal(ret, sizeof(cmux_frame_dlci1_disc_cmd), "DISC not sent");

	/* Peer closes at the same time, confirm with UA and close */
	modem_backend_mock_put(&bus_mock, cmux_frame_dlci1_peer_disc_cmd,
			       sizeof(cmux_frame_dlci1_peer_disc_cmd));
	events = k_event_wait(&cmux_event, EVENT_CMUX_DLCI1_CLOSED, false, K_MSEC(100));
	zassert_equal(events, EVENT_CMUX_DLCI1_CLOSED, "DLCI1 not closed");
	k_msleep(TRANSMISSION_DELAY_MS);
	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_equal(ret, sizeof(cmux_frame_dlci1_peer_ua_rsp), "Only UA should be sent");
	zassert_mem_equal(buffer1, cmux_frame_dlci1_peer_ua_rsp,
			  sizeof(cmux_frame_dlci1_peer_ua_rsp), "Incorrect UA sent");

	/* Closing is not retried */
	k_msleep(CONFIG_MODEM_CMUX_T1_TIMEOUT + TRANSMISSION_DELAY_MS);
	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_equal(ret, 0, "Unexpected data sent after close");

	/* DISC while closed is answered with DM only */
	modem_backend_mock_put(&bus_mock, cmux_frame_dlci1_peer_disc_cmd,
			       sizeof(cmux_frame_dlci1_peer_disc_cmd));
	k_msleep(TRANSMISSION_DELAY_MS);
	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_equal(ret, sizeof(cmux_frame_dlci1_peer_dm_rsp), "Only DM should be sent");
	zassert_mem_equal(buffer1, cmux_frame_dlci1_peer_dm_rsp,
			  sizeof(cmux_frame_dlci1_peer_dm_rsp), "Incorrect DM sent");

	modem_backend_mock_prime(&bus_mock, &transaction_dlci1_sabm);
	zassert_ok(modem_pipe_open(dlci1_pipe, K_SECONDS(10)), "Failed to open DLCI1 pipe");
	modem_backend_mock_wait_for_transaction(&bus_mock);
}

ZTEST(modem_cmux, test_modem_cmux_dlci_peer_sabm)
{
	uint32_t events;
	int ret;

	/* Start closing, the peer tries to open at the same time */
	zassert_ok(modem_pipe_close_async(dlci1_pipe));
	k_msleep(TRANSMISSION_DELAY_MS);
	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_equal(ret, sizeof(cmux_frame_dlci1_disc_cmd), "DISC not sent");

	modem_backend_mock_put(&bus_mock, cmux_frame_dlci1_peer_sabm_cmd,
			       sizeof(cmux_frame_dlci1_peer_sabm_cmd));
	k_msleep(TRANSMISSION_DELAY_MS);
	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_equal(ret, sizeof(cmux_frame_dlci1_peer_dm_rsp), "SABM should be rejected");
	zassert_mem_equal(buffer1, cmux_frame_dlci1_peer_dm_rsp,
			  sizeof(cmux_frame_dlci1_peer_dm_rsp), "Incorrect DM sent");

	modem_backend_mock_put(&bus_mock, cmux_frame_dlci1_ua_ack, sizeof(cmux_frame_dlci1_ua_ack));
	events = k_event_wait(&cmux_event, EVENT_CMUX_DLCI1_CLOSED, false, K_MSEC(100));
	zassert_equal(events, EVENT_CMUX_DLCI1_CLOSED, "DLCI1 not closed");

	/* Start opening, the peer opens at the same time */
	zassert_ok(modem_pipe_open_async(dlci1_pipe));
	k_msleep(TRANSMISSION_DELAY_MS);
	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_equal(ret, sizeof(cmux_frame_dlci1_sabm_cmd), "SABM not sent");

	modem_backend_mock_put(&bus_mock, cmux_frame_dlci1_peer_sabm_cmd,
			       sizeof(cmux_frame_dlci1_peer_sabm_cmd));
	events = k_event_wait(&cmux_event, EVENT_CMUX_DLCI1_OPEN, false, K_MSEC(100));
	zassert_equal(events, EVENT_CMUX_DLCI1_OPEN, "DLCI1 not opened");
	k_msleep(TRANSMISSION_DELAY_MS);
	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_equal(ret, sizeof(cmux_frame_dlci1_peer_ua_rsp) + sizeof(cmux_frame_dlci1_msc_cmd),
		      "UA and MSC not sent");
	zassert_mem_equal(buffer1, cmux_frame_dlci1_peer_ua_rsp,
			  sizeof(cmux_frame_dlci1_peer_ua_rsp), "Incorrect UA sent");
	zassert_mem_equal(&buffer1[sizeof(cmux_frame_dlci1_peer_ua_rsp)], cmux_frame_dlci1_msc_cmd,
			  sizeof(cmux_frame_dlci1_msc_cmd), "Incorrect MSC sent");

	/* Our SABM is not retried */
	k_msleep(CONFIG_MODEM_CMUX_T1_TIMEOUT + TRANSMISSION_DELAY_MS);
	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_equal(ret, 0, "Unexpected data sent after open");
}

ZTEST(modem_cmux, test_modem_cmux_dlci_peer_sabm_while_disconnecting)
{
	uint32_t events;
	int ret;

	modem_backend_mock_prime(&bus_mock, &transaction_dlci1_disc);
	zassert_ok(modem_pipe_close(dlci1_pipe, K_SECONDS(10)), "Failed to close DLCI1");
	modem_backend_mock_prime(&bus_mock, &transaction_dlci2_disc);
	zassert_ok(modem_pipe_close(dlci2_pipe, K_SECONDS(10)), "Failed to close DLCI2");
	modem_backend_mock_reset(&bus_mock);
	k_event_clear(&cmux_event, UINT32_MAX);

	/* Start closing down the CMUX */
	zassert_ok(modem_cmux_disconnect_async(&cmux), "Failed to disconnect CMUX");
	k_msleep(TRANSMISSION_DELAY_MS);
	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_equal(ret, sizeof(cmux_frame_control_cld_cmd), "CLD not sent");
	zassert_mem_equal(buffer1, cmux_frame_control_cld_cmd, sizeof(cmux_frame_control_cld_cmd),
			  "Incorrect CLD sent");

	/* The peer tries to open DLCI1 before the close down completes */
	modem_backend_mock_put(&bus_mock, cmux_frame_dlci1_peer_sabm_cmd,
			       sizeof(cmux_frame_dlci1_peer_sabm_cmd));
	k_msleep(TRANSMISSION_DELAY_MS);
	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_equal(ret, sizeof(cmux_frame_dlci1_peer_dm_rsp), "SABM should be rejected");
	zassert_mem_equal(buffer1, cmux_frame_dlci1_peer_dm_rsp,
			  sizeof(cmux_frame_dlci1_peer_dm_rsp), "Incorrect DM sent");
	zassert_false(k_event_test(&cmux_event, EVENT_CMUX_DLCI1_OPEN), "DLCI1 should stay closed");

	modem_backend_mock_put(&bus_mock, cmux_frame_control_cld_ack,
			       sizeof(cmux_frame_control_cld_ack));
	events = k_event_wait(&cmux_event, EVENT_CMUX_DISCONNECTED, false, K_MSEC(100));
	zassert_equal(events, EVENT_CMUX_DISCONNECTED, "Failed to disconnect CMUX");
	zassert_false(k_event_test(&cmux_event, EVENT_CMUX_DLCI1_OPEN),
		      "DLCI1 should not have been opened");

	/* Restore the connection for the following tests */
	modem_backend_mock_prime(&bus_mock, &transaction_control_sabm);
	zassert_ok(modem_cmux_connect(&cmux), "Failed to connect CMUX");
	modem_backend_mock_prime(&bus_mock, &transaction_dlci1_sabm);
	zassert_ok(modem_pipe_open(dlci1_pipe, K_SECONDS(10)), "Failed to open DLCI1 pipe");
	modem_backend_mock_wait_for_transaction(&bus_mock);
	modem_backend_mock_prime(&bus_mock, &transaction_dlci2_sabm);
	zassert_ok(modem_pipe_open(dlci2_pipe, K_SECONDS(10)), "Failed to open DLCI2 pipe");
	modem_backend_mock_wait_for_transaction(&bus_mock);
}

/* Transmit user data on DLCI1 as soon as it is opened */
static void test_modem_dlci1_transmit_on_open_callback(struct modem_pipe *pipe,
						       enum modem_pipe_event event, void *user_data)
{
	if (event == MODEM_PIPE_EVENT_OPENED) {
		modem_pipe_transmit(pipe, cmux_frame_data_dlci1_at_at,
				    sizeof(cmux_frame_data_dlci1_at_at));
	}

	test_modem_dlci1_pipe_callback(pipe, event, user_data);
}

static void test_modem_cmux_dlci1_close(void)
{
	uint32_t events;

	k_event_clear(&cmux_event, EVENT_CMUX_DLCI1_CLOSED);
	zassert_ok(modem_pipe_close_async(dlci1_pipe));
	k_msleep(TRANSMISSION_DELAY_MS);
	modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	modem_backend_mock_put(&bus_mock, cmux_frame_dlci1_ua_ack, sizeof(cmux_frame_dlci1_ua_ack));
	events = k_event_wait(&cmux_event, EVENT_CMUX_DLCI1_CLOSED, false, K_MSEC(100));
	zassert_equal(events, EVENT_CMUX_DLCI1_CLOSED, "DLCI1 not closed");
}

ZTEST(modem_cmux, test_modem_cmux_dlci_msc_before_data_on_open)
{
	uint32_t events;
	int ret;

	modem_pipe_attach(dlci1_pipe, test_modem_dlci1_transmit_on_open_callback, NULL);

	/* Opened by our SABM */
	test_modem_cmux_dlci1_close();
	k_event_clear(&cmux_event, EVENT_CMUX_DLCI1_OPEN);
	zassert_ok(modem_pipe_open_async(dlci1_pipe));
	k_msleep(TRANSMISSION_DELAY_MS);
	modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	modem_backend_mock_put(&bus_mock, cmux_frame_dlci1_ua_ack, sizeof(cmux_frame_dlci1_ua_ack));
	events = k_event_wait(&cmux_event, EVENT_CMUX_DLCI1_OPEN, false, K_MSEC(100));
	zassert_equal(events, EVENT_CMUX_DLCI1_OPEN, "DLCI1 not opened");
	k_msleep(TRANSMISSION_DELAY_MS);
	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_equal(ret, sizeof(cmux_frame_dlci1_msc_cmd) + sizeof(cmux_frame_dlci1_at_at),
		      "MSC and data not sent");
	zassert_mem_equal(buffer1, cmux_frame_dlci1_msc_cmd, sizeof(cmux_frame_dlci1_msc_cmd),
			  "MSC not sent before data");
	zassert_mem_equal(&buffer1[sizeof(cmux_frame_dlci1_msc_cmd)], cmux_frame_dlci1_at_at,
			  sizeof(cmux_frame_dlci1_at_at), "Incorrect data sent");

	/* Opened by the peer's SABM */
	test_modem_cmux_dlci1_close();
	k_event_clear(&cmux_event, EVENT_CMUX_DLCI1_OPEN);
	modem_backend_mock_put(&bus_mock, cmux_frame_dlci1_peer_sabm_cmd,
			       sizeof(cmux_frame_dlci1_peer_sabm_cmd));
	events = k_event_wait(&cmux_event, EVENT_CMUX_DLCI1_OPEN, false, K_MSEC(100));
	zassert_equal(events, EVENT_CMUX_DLCI1_OPEN, "DLCI1 not opened");
	k_msleep(TRANSMISSION_DELAY_MS);
	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_equal(ret,
		      sizeof(cmux_frame_dlci1_peer_ua_rsp) + sizeof(cmux_frame_dlci1_msc_cmd) +
			      sizeof(cmux_frame_dlci1_at_at),
		      "UA, MSC and data not sent");
	zassert_mem_equal(&buffer1[sizeof(cmux_frame_dlci1_peer_ua_rsp)], cmux_frame_dlci1_msc_cmd,
			  sizeof(cmux_frame_dlci1_msc_cmd), "MSC not sent before data");
}

/*
 * Test: MSC pending when the session ends.
 *
 * A pending MSC belongs to the session it was queued in and must not be sent
 * after reconnecting, before the DLCI has been reopened.
 */
ZTEST(modem_cmux, test_modem_cmux_msc_pending_cleared_on_disconnect)
{
	dlci1.msc_pending = true;

	modem_backend_mock_prime(&bus_mock, &transaction_control_cld);
	zassert_ok(modem_cmux_disconnect(&cmux));
	zassert_false(dlci1.msc_pending, "Pending MSC should be dropped on disconnect");
}

ZTEST(modem_cmux, test_modem_cmux_prevent_work_while_released)
{
	const uint8_t transmit[2];
	uint8_t receive[2];

	/* Disconnect CMUX */
	modem_backend_mock_prime(&bus_mock, &transaction_control_cld);
	zassert_ok(modem_cmux_disconnect(&cmux));

	/* Start work to connect CMUX and open DLCI channels */
	zassert_ok(modem_cmux_connect_async(&cmux));
	zassert_ok(modem_pipe_open_async(dlci1_pipe));
	zassert_ok(modem_pipe_open_async(dlci2_pipe));

	/* Wait for and validate CMUX is sending requests */
	k_msleep(CONFIG_MODEM_CMUX_T2_TIMEOUT + TRANSMISSION_DELAY_MS);
	zassert_true(modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1)) > 0);

	/* Release CMUX and validate no more requests are sent */
	modem_cmux_release(&cmux);
	modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	k_msleep(CONFIG_MODEM_CMUX_T2_TIMEOUT + TRANSMISSION_DELAY_MS);
	zassert_true(modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1)) == 0);

	/* Validate no new requests can be submitted */
	modem_cmux_connect(&cmux);
	modem_cmux_disconnect(&cmux);
	modem_pipe_open(dlci1_pipe, K_SECONDS(10));
	modem_pipe_open(dlci2_pipe, K_SECONDS(10));
	modem_pipe_transmit(dlci1_pipe, transmit, sizeof(transmit));
	modem_pipe_transmit(dlci2_pipe, transmit, sizeof(transmit));
	modem_pipe_receive(dlci1_pipe, receive, sizeof(receive));
	modem_pipe_receive(dlci2_pipe, receive, sizeof(receive));
	modem_pipe_close(dlci1_pipe, K_SECONDS(10));
	modem_pipe_close(dlci2_pipe, K_SECONDS(10));
	k_msleep(CONFIG_MODEM_CMUX_T2_TIMEOUT + TRANSMISSION_DELAY_MS);
	zassert_true(modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1)) == 0);

	/* Restore CMUX */
	zassert_ok(modem_cmux_attach(&cmux, bus_mock_pipe));
	modem_backend_mock_prime(&bus_mock, &transaction_control_sabm);
	zassert_ok(modem_cmux_connect(&cmux));
	modem_backend_mock_wait_for_transaction(&bus_mock);
	modem_backend_mock_prime(&bus_mock, &transaction_dlci1_sabm);
	zassert_ok(modem_pipe_open(dlci1_pipe, K_SECONDS(10)));
	modem_backend_mock_wait_for_transaction(&bus_mock);
	modem_backend_mock_prime(&bus_mock, &transaction_dlci2_sabm);
	zassert_ok(modem_pipe_open(dlci2_pipe, K_SECONDS(10)));
	modem_backend_mock_wait_for_transaction(&bus_mock);
}

ZTEST(modem_cmux, test_modem_cmux_connect_peer_sabm)
{
	uint32_t events;
	int ret;

	/* Disconnect CMUX */
	modem_backend_mock_prime(&bus_mock, &transaction_control_cld);
	zassert_ok(modem_cmux_disconnect(&cmux));
	modem_backend_mock_reset(&bus_mock);

	/* Start connecting, discard our SABM */
	zassert_ok(modem_cmux_connect_async(&cmux));
	k_msleep(TRANSMISSION_DELAY_MS);
	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_equal(ret, sizeof(cmux_frame_control_sabm_cmd), "SABM not sent");

	/* Peer connects first, accept it */
	modem_backend_mock_put(&bus_mock, cmux_frame_control_sabm_cmd,
			       sizeof(cmux_frame_control_sabm_cmd));
	events = k_event_wait(&cmux_event, EVENT_CMUX_CONNECTED, false, K_MSEC(100));
	zassert_equal(events, EVENT_CMUX_CONNECTED, "Failed to connect CMUX");

	/* Only the UA response may be sent, our SABM must not be retried */
	k_msleep(CONFIG_MODEM_CMUX_T1_TIMEOUT + TRANSMISSION_DELAY_MS);
	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_equal(ret, sizeof(cmux_frame_control_sabm_ack), "Unexpected data sent");
	zassert_mem_equal(buffer1, cmux_frame_control_sabm_ack, sizeof(cmux_frame_control_sabm_ack),
			  "Incorrect UA sent");
	zassert_equal(cmux.state, MODEM_CMUX_STATE_CONNECTED, "CMUX should stay connected");

	/* Restore CMUX as initiator */
	modem_cmux_release(&cmux);
	zassert_ok(modem_cmux_attach(&cmux, bus_mock_pipe));
	modem_backend_mock_prime(&bus_mock, &transaction_control_sabm);
	zassert_ok(modem_cmux_connect(&cmux));
	modem_backend_mock_wait_for_transaction(&bus_mock);
	modem_backend_mock_prime(&bus_mock, &transaction_dlci1_sabm);
	zassert_ok(modem_pipe_open(dlci1_pipe, K_SECONDS(10)));
	modem_backend_mock_wait_for_transaction(&bus_mock);
	modem_backend_mock_prime(&bus_mock, &transaction_dlci2_sabm);
	zassert_ok(modem_pipe_open(dlci2_pipe, K_SECONDS(10)));
	modem_backend_mock_wait_for_transaction(&bus_mock);
}

ZTEST(modem_cmux, test_modem_drop_frames_with_invalid_length)
{
	uint32_t frames_dropped = modem_cmux_get_frames_dropped(&cmux);
	int ret;
	uint32_t events;

	modem_backend_mock_put(&bus_mock, cmux_frame_dlci2_at_cgdcont_invalid_length,
			       sizeof(cmux_frame_dlci2_at_cgdcont_invalid_length));

	k_msleep(TRANSMISSION_DELAY_MS);

	events = k_event_test(&cmux_event, EVENT_CMUX_DLCI2_RECEIVE_READY);

	zassert_false(events & EVENT_CMUX_DLCI2_RECEIVE_READY,
		      "Receive event should not have been received for DLCI2 pipe");
	zassert_equal(modem_cmux_get_frames_dropped(&cmux) - frames_dropped, 1,
		      "Dropped frame not counted");

	modem_backend_mock_put(&bus_mock, cmux_frame_dlci2_at_cgdcont,
			       sizeof(cmux_frame_dlci2_at_cgdcont));

	modem_backend_mock_put(&bus_mock, cmux_frame_dlci2_at_newline,
			       sizeof(cmux_frame_dlci2_at_newline));

	k_msleep(TRANSMISSION_DELAY_MS);

	events = k_event_test(&cmux_event, EVENT_CMUX_DLCI2_RECEIVE_READY);
	zassert_equal(events, EVENT_CMUX_DLCI2_RECEIVE_READY,
		      "Receive ready event not received for DLCI2 pipe");

	ret = modem_pipe_receive(dlci2_pipe, buffer2, sizeof(buffer2));
	zassert_true(ret == (sizeof(cmux_frame_data_dlci2_at_cgdcont) +
			     sizeof(cmux_frame_data_dlci2_at_newline)),
		     "Incorrect number of bytes received");

	zassert_true(memcmp(buffer2, cmux_frame_data_dlci2_at_cgdcont,
			    sizeof(cmux_frame_data_dlci2_at_cgdcont)) == 0,
		     "Incorrect data received");

	zassert_true(memcmp(&buffer2[sizeof(cmux_frame_data_dlci2_at_cgdcont)],
			    cmux_frame_data_dlci2_at_newline,
			    sizeof(cmux_frame_data_dlci2_at_newline)) == 0,
		     "Incorrect data received");
}

ZTEST(modem_cmux, test_modem_cmux_split_large_data)
{
	int ret;
	uint32_t events;

	ret = modem_pipe_transmit(dlci2_pipe, cmux_frame_data_large, sizeof(cmux_frame_data_large));
	zassert_true(ret == CONFIG_MODEM_CMUX_MTU, "Failed to split large data %d", ret);

	events = k_event_wait(&cmux_event, EVENT_CMUX_DLCI2_TRANSMIT_IDLE, false, K_MSEC(200));
	zassert_equal(events, EVENT_CMUX_DLCI2_TRANSMIT_IDLE,
		      "Transmit idle event not received for DLCI2 pipe");

	ret = modem_backend_mock_get(&bus_mock, buffer2, sizeof(buffer2));
	zassert_true(ret == CONFIG_MODEM_CMUX_MTU + CMUX_BASIC_HRD_SMALL_SIZE,
		     "Incorrect number of bytes transmitted %d", ret);
}

ZTEST(modem_cmux, test_modem_cmux_chain_send)
{
	const struct modem_pipe_data_fragment frags[2] = {
		[0] = {.data = "ATE0", .size = 4},
		[1] = {.data = "\r", .size = 1},
	};
	uint32_t events;
	int ret;

	ret = modem_pipe_transmit_chain(dlci2_pipe, frags, ARRAY_SIZE(frags));
	zassert_true(ret == 5, "Failed to transmit both buffers %d", ret);

	events = k_event_wait(&cmux_event, EVENT_CMUX_DLCI2_TRANSMIT_IDLE, false, K_MSEC(200));
	zassert_equal(events, EVENT_CMUX_DLCI2_TRANSMIT_IDLE,
		      "Transmit idle event not received for DLCI2 pipe");

	ret = modem_backend_mock_get(&bus_mock, buffer2, sizeof(buffer2));
	zassert_true(ret == CMUX_BASIC_HRD_SMALL_SIZE + 5,
		     "Incorrect number of bytes transmitted %d", ret);
}

ZTEST(modem_cmux, test_modem_cmux_invalid_cr)
{
	uint32_t events;

	/* We are initiator, so any CMD with CR set should be dropped */
	modem_backend_mock_put(&bus_mock, cmux_frame_control_cld_cmd,
			       sizeof(cmux_frame_control_cld_cmd));

	modem_backend_mock_put(&bus_mock, cmux_frame_control_sabm_cmd,
			       sizeof(cmux_frame_control_sabm_cmd));

	events = k_event_wait_all(&cmux_event,
				  (MODEM_CMUX_EVENT_CONNECTED | MODEM_CMUX_EVENT_DISCONNECTED),
				  false, K_MSEC(100));

	zassert_false(events, "Wrong CMD should have been ignored");
}

ZTEST(modem_cmux, test_modem_cmux_invalid_command)
{
	static uint8_t invalid_cmd[] = {0xF9, 0x03, 0xEF, 0x09, 0x00, 0x00, 0x00, 0x00, 0xFB, 0xF9};
	uint32_t events;

	modem_backend_mock_put(&bus_mock, invalid_cmd, sizeof(invalid_cmd));

	events = k_event_wait_all(&cmux_event,
				  (MODEM_CMUX_EVENT_CONNECTED | MODEM_CMUX_EVENT_DISCONNECTED),
				  false, K_SECONDS(1));

	zassert_false(events, "Wrong CMD should have been ignored");

	/* Invalid command should not cause any response */
	zassert_equal(0, modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1)));
}

ZTEST(modem_cmux, test_modem_cmux_dlc0_disc)
{
	int ret;
	uint32_t events;

	/* Retry count as left by a successful connect */
	cmux.retry_count = 0;

	modem_backend_mock_put(&bus_mock, cmux_frame_dlci0_disc_cmd,
			       sizeof(cmux_frame_dlci0_disc_cmd));

	k_msleep(TRANSMISSION_DELAY_MS);

	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_true(ret == sizeof(cmux_frame_dlci0_ua_ack), "Incorrect number of bytes received");

	zassert_mem_equal(buffer1, cmux_frame_dlci0_ua_ack, sizeof(cmux_frame_dlci0_ua_ack),
			  "Incorrect UA ACK received");
	events = k_event_wait(&cmux_event, EVENT_CMUX_DISCONNECTED, false, K_SECONDS(1));
	zassert_equal(events, EVENT_CMUX_DISCONNECTED,
		      "DLCI0 DISC should cause CMUX disconnection");

	/* The peer has already closed the multiplexer, no CLD may be sent */
	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_equal(ret, 0, "Unexpected data sent after DLCI0 DISC");
}

/* Reconnect CMUX as initiator and open both DLCIs */
static void test_modem_cmux_restore(void)
{
	modem_cmux_release(&cmux);
	zassert_ok(modem_cmux_attach(&cmux, bus_mock_pipe));
	modem_backend_mock_prime(&bus_mock, &transaction_control_sabm);
	zassert_ok(modem_cmux_connect(&cmux));
	modem_backend_mock_wait_for_transaction(&bus_mock);
	modem_backend_mock_prime(&bus_mock, &transaction_dlci1_sabm);
	zassert_ok(modem_pipe_open(dlci1_pipe, K_SECONDS(10)));
	modem_backend_mock_wait_for_transaction(&bus_mock);
	modem_backend_mock_prime(&bus_mock, &transaction_dlci2_sabm);
	zassert_ok(modem_pipe_open(dlci2_pipe, K_SECONDS(10)));
	modem_backend_mock_wait_for_transaction(&bus_mock);
}

ZTEST(modem_cmux, test_modem_cmux_dlc0_dm)
{
	uint32_t events;
	int ret;

	/* Peer is in disconnected mode */
	modem_backend_mock_put(&bus_mock, cmux_frame_dlci0_dm_rsp, sizeof(cmux_frame_dlci0_dm_rsp));
	events = k_event_wait(&cmux_event, EVENT_CMUX_DISCONNECTED, false, K_MSEC(100));
	zassert_equal(events, EVENT_CMUX_DISCONNECTED, "DLCI0 DM should disconnect CMUX");

	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_equal(ret, 0, "Unexpected data sent after DLCI0 DM");
}

static void test_modem_cmux_force_state(enum modem_cmux_state state)
{
	k_event_clear(&cmux_event, UINT32_MAX);
	modem_backend_mock_reset(&bus_mock);
	cmux.state = state;
	k_event_set(&cmux.event, BIT(state));
}

ZTEST(modem_cmux, test_modem_cmux_close_down_entering_power_save)
{
	uint32_t events;
	int ret;

	/* Peer closes the multiplexer with DISC while we request power saving */
	test_modem_cmux_force_state(MODEM_CMUX_STATE_ENTER_POWERSAVE);
	modem_backend_mock_put(&bus_mock, cmux_frame_dlci0_disc_cmd,
			       sizeof(cmux_frame_dlci0_disc_cmd));
	events = k_event_wait(&cmux_event, EVENT_CMUX_DISCONNECTED, false, K_SECONDS(1));
	zassert_equal(events, EVENT_CMUX_DISCONNECTED, "DISC should disconnect CMUX");
	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_equal(ret, sizeof(cmux_frame_dlci0_ua_ack), "Only UA should be sent");
	zassert_mem_equal(buffer1, cmux_frame_dlci0_ua_ack, sizeof(cmux_frame_dlci0_ua_ack),
			  "Incorrect UA sent");

	/* Peer closes the multiplexer with CLD while we confirm power saving */
	test_modem_cmux_force_state(MODEM_CMUX_STATE_CONFIRM_POWERSAVE);
	modem_backend_mock_put(&bus_mock, cmux_frame_control_peer_cld_cmd,
			       sizeof(cmux_frame_control_peer_cld_cmd));
	events = k_event_wait(&cmux_event, EVENT_CMUX_DISCONNECTED, false, K_SECONDS(1));
	zassert_equal(events, EVENT_CMUX_DISCONNECTED, "CLD should disconnect CMUX");
	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_equal(ret, sizeof(cmux_frame_control_peer_cld_ack), "Only CLD ack should be sent");
	zassert_mem_equal(buffer1, cmux_frame_control_peer_cld_ack,
			  sizeof(cmux_frame_control_peer_cld_ack), "Incorrect CLD ack sent");
}

ZTEST(modem_cmux, test_modem_cmux_receive_while_changing_state)
{
	static const enum modem_cmux_state states[] = {
		MODEM_CMUX_STATE_ENTER_POWERSAVE,
		MODEM_CMUX_STATE_CONFIRM_POWERSAVE,
		MODEM_CMUX_STATE_DISCONNECTING,
	};
	uint32_t events;
	int ret;

	ARRAY_FOR_EACH(states, i) {
		/* Data from the peer is still delivered */
		test_modem_cmux_force_state(states[i]);
		modem_backend_mock_put(&bus_mock, cmux_frame_dlci1_at_at,
				       sizeof(cmux_frame_dlci1_at_at));
		events = k_event_wait(&cmux_event, EVENT_CMUX_DLCI1_RECEIVE_READY, false,
				      K_MSEC(100));
		zassert_equal(events, EVENT_CMUX_DLCI1_RECEIVE_READY,
			      "Data not received in state %d", states[i]);

		ret = modem_pipe_receive(dlci1_pipe, buffer1, sizeof(buffer1));
		zassert_equal(ret, sizeof(cmux_frame_data_dlci1_at_at),
			      "Incorrect number of bytes received in state %d", states[i]);
		zassert_mem_equal(buffer1, cmux_frame_data_dlci1_at_at,
				  sizeof(cmux_frame_data_dlci1_at_at),
				  "Incorrect data received in state %d", states[i]);
	}
}

ZTEST(modem_cmux, test_modem_cmux_dlc0_sabm_connected)
{
	uint32_t events;
	int ret;

	/* SABM from the peer while connected is confirmed with UA */
	modem_backend_mock_put(&bus_mock, cmux_frame_dlci0_sabm_cmd,
			       sizeof(cmux_frame_dlci0_sabm_cmd));
	k_msleep(TRANSMISSION_DELAY_MS);

	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_equal(ret, sizeof(cmux_frame_dlci0_ua_ack), "UA not sent");
	zassert_mem_equal(buffer1, cmux_frame_dlci0_ua_ack, sizeof(cmux_frame_dlci0_ua_ack),
			  "Incorrect UA sent");

	/* The existing connection is kept */
	events = k_event_test(&cmux_event, EVENT_CMUX_CONNECTED | EVENT_CMUX_DISCONNECTED);
	zassert_equal(events, 0, "Connection state should not change");
	zassert_equal(cmux.state, MODEM_CMUX_STATE_CONNECTED, "CMUX should stay connected");
	zassert_true(cmux.initiator, "CMUX should stay initiator");
}

ZTEST(modem_cmux, test_modem_cmux_bus_pipe_closed)
{
	uint32_t events;

	/* Bus pipe closed underneath the connected CMUX */
	zassert_ok(modem_pipe_close(bus_mock_pipe, K_SECONDS(10)), "Failed to close bus pipe");
	events = k_event_wait(&cmux_event, EVENT_CMUX_DISCONNECTED, false, K_MSEC(100));
	zassert_equal(events, EVENT_CMUX_DISCONNECTED, "Bus pipe close should disconnect CMUX");

	zassert_ok(modem_pipe_open(bus_mock_pipe, K_SECONDS(10)), "Failed to open bus pipe");
}

/*
 * Test: bus pipe fails to close when entering power save.
 *
 * A failed close emits no closed event, so a later unexpected bus pipe close
 * must still disconnect CMUX.
 */
ZTEST(modem_cmux, test_modem_cmux_power_save_close_failed)
{
	bool saved_rpm = cmux.config.enable_runtime_power_management;
	bool saved_cpp = cmux.config.close_pipe_on_power_save;
	k_timeout_t saved_timeout = cmux.config.idle_timeout;
	uint32_t events;

	cmux.config.enable_runtime_power_management = true;
	cmux.config.close_pipe_on_power_save = true;
	cmux.config.idle_timeout = K_MSEC(100);

	/* Enter power saving, the bus pipe fails to close */
	bus_mock.close_error = -EIO;
	modem_backend_mock_prime(&bus_mock, &transaction_control_psc_initiator);
	zassert_ok(modem_pipe_transmit(dlci1_pipe, NULL, 0),
		   "Empty transmit to arm idle timer should succeed");
	zassert_true(wait_cmux_state(MODEM_CMUX_STATE_POWERSAVE, K_MSEC(300)),
		     "CMUX should enter POWERSAVE after idle timeout and PSC ack");
	zassert_true(k_event_test(&bus_mock_pipe->event, BIT(0)), "Bus pipe should still be open");
	bus_mock.close_error = 0;

	/* Bus pipe closed underneath CMUX */
	zassert_ok(modem_pipe_close(bus_mock_pipe, K_SECONDS(10)), "Failed to close bus pipe");
	events = k_event_wait(&cmux_event, EVENT_CMUX_DISCONNECTED, false, K_MSEC(100));
	zassert_equal(events, EVENT_CMUX_DISCONNECTED, "Bus pipe close should disconnect CMUX");

	/* Restore */
	zassert_ok(modem_pipe_open(bus_mock_pipe, K_SECONDS(10)), "Failed to open bus pipe");
	cmux.config.enable_runtime_power_management = saved_rpm;
	cmux.config.close_pipe_on_power_save = saved_cpp;
	cmux.config.idle_timeout = saved_timeout;
	k_work_cancel_delayable(&cmux.runtime_pm_work);
}

ZTEST(modem_cmux, test_modem_cmux_connect_rejected)
{
	uint32_t events;
	int ret;

	modem_backend_mock_prime(&bus_mock, &transaction_control_cld);
	zassert_ok(modem_cmux_disconnect(&cmux));
	modem_backend_mock_reset(&bus_mock);
	k_event_clear(&cmux_event, UINT32_MAX);

	zassert_ok(modem_cmux_connect_async(&cmux));
	k_msleep(TRANSMISSION_DELAY_MS);
	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_equal(ret, sizeof(cmux_frame_control_sabm_cmd), "SABM not sent");

	/* Peer rejects the connection, fail without retrying */
	modem_backend_mock_put(&bus_mock, cmux_frame_dlci0_dm_rsp, sizeof(cmux_frame_dlci0_dm_rsp));
	events = k_event_wait(&cmux_event, EVENT_CMUX_DISCONNECTED, false,
			      K_MSEC(CONFIG_MODEM_CMUX_T1_TIMEOUT / 2));
	zassert_equal(events, EVENT_CMUX_DISCONNECTED, "DM should fail the connection");

	k_msleep(CONFIG_MODEM_CMUX_T1_TIMEOUT + TRANSMISSION_DELAY_MS);
	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_equal(ret, 0, "SABM retried after DM");

	test_modem_cmux_restore();
}

/*
 * Test: work is scheduled on the dedicated modem workqueue.
 *
 * All CMUX work must run on the same workqueue, otherwise handlers run
 * concurrently and race on the CMUX state.
 */
ZTEST(modem_cmux, test_modem_cmux_dedicated_workqueue)
{
	bool saved_rpm = cmux.config.enable_runtime_power_management;
	k_timeout_t saved_timeout = cmux.config.idle_timeout;
	uint32_t events;

	if (!IS_ENABLED(CONFIG_MODEM_DEDICATED_WORKQUEUE)) {
		ztest_test_skip();
	}

	/* Empty transmit request schedules the transmit and runtime PM work */
	cmux.config.enable_runtime_power_management = true;
	cmux.config.idle_timeout = K_MSEC(100);
	zassert_ok(modem_pipe_transmit(dlci1_pipe, NULL, 0));
	zassert_not_equal(cmux.transmit_work.work.queue, &k_sys_work_q,
			  "Transmit work scheduled on system workqueue");
	zassert_not_equal(cmux.runtime_pm_work.queue, &k_sys_work_q,
			  "Runtime PM work scheduled on system workqueue");
	k_work_cancel_delayable(&cmux.runtime_pm_work);
	cmux.config.enable_runtime_power_management = saved_rpm;
	cmux.config.idle_timeout = saved_timeout;

	/* Peer closing the multiplexer schedules the disconnect work */
	modem_backend_mock_put(&bus_mock, cmux_frame_dlci0_disc_cmd,
			       sizeof(cmux_frame_dlci0_disc_cmd));
	k_msleep(TRANSMISSION_DELAY_MS);
	zassert_not_equal(cmux.disconnect_work.queue, &k_sys_work_q,
			  "Disconnect work scheduled on system workqueue");

	events = k_event_wait(&cmux_event, EVENT_CMUX_DISCONNECTED, false, K_SECONDS(1));
	zassert_equal(events, EVENT_CMUX_DISCONNECTED,
		      "DLCI0 DISC should cause CMUX disconnection");
}

/*
 * Test: peer-initiated power save.
 *
 * The peer sends a PSC command to CMUX. CMUX acknowledges with a PSC response
 * frame and transitions to POWERSAVE state once the transmit buffer is flushed.
 */
ZTEST(modem_cmux, test_modem_cmux_power_save_peer_initiated)
{
	int ret;

	/* Peer sends PSC power save command to CMUX */
	modem_backend_mock_put(&bus_mock, cmux_frame_control_psc_cmd,
			       sizeof(cmux_frame_control_psc_cmd));

	k_msleep(TRANSMISSION_DELAY_MS);

	/* CMUX must respond with a PSC ack frame */
	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_equal(ret, sizeof(cmux_frame_control_psc_ack), "Unexpected PSC ack byte count: %d",
		      ret);
	zassert_mem_equal(buffer1, cmux_frame_control_psc_ack, sizeof(cmux_frame_control_psc_ack),
			  "Incorrect PSC ack frame");

	/*
	 * State transitions CONFIRM_POWERSAVE -> POWERSAVE after the transmit
	 * buffer is flushed by the transmit handler.
	 */
	k_msleep(TRANSMISSION_DELAY_MS);
	zassert_equal(cmux.state, MODEM_CMUX_STATE_POWERSAVE,
		      "CMUX should be in POWERSAVE state after PSC ack flushed");
}

/*
 * Test: wakeup from power save on received frame.
 *
 * When CMUX is in POWERSAVE state and a complete CMUX frame arrives from the
 * peer, CMUX must immediately transition back to CONNECTED and deliver the
 * frame payload to the associated DLCI pipe.
 */
ZTEST(modem_cmux, test_modem_cmux_power_save_wakeup_on_receive)
{
	int ret;
	uint32_t events;

	/* Force POWERSAVE state directly to isolate the wakeup-on-receive path */
	cmux.state = MODEM_CMUX_STATE_POWERSAVE;
	k_event_set(&cmux.event, BIT(MODEM_CMUX_STATE_POWERSAVE));

	/* Peer transmits a data frame to CMUX while CMUX is asleep */
	modem_backend_mock_put(&bus_mock, cmux_frame_dlci1_at_at, sizeof(cmux_frame_dlci1_at_at));

	k_msleep(TRANSMISSION_DELAY_MS);

	/* Any received frame must wake CMUX from power save */
	zassert_equal(cmux.state, MODEM_CMUX_STATE_CONNECTED,
		      "CMUX should be CONNECTED after receiving frame during power save");

	/* The frame payload must be available on DLCI1 */
	events = k_event_test(&cmux_event, EVENT_CMUX_DLCI1_RECEIVE_READY);
	zassert_equal(events, EVENT_CMUX_DLCI1_RECEIVE_READY,
		      "Receive ready event not raised on DLCI1 after power save wakeup");

	ret = modem_pipe_receive(dlci1_pipe, buffer1, sizeof(buffer1));
	zassert_equal(ret, (int)sizeof(cmux_frame_data_dlci1_at_at),
		      "Incorrect byte count received after power save wakeup");
	zassert_mem_equal(buffer1, cmux_frame_data_dlci1_at_at, sizeof(cmux_frame_data_dlci1_at_at),
			  "Incorrect data received after power save wakeup");
}

/*
 * Test: wakeup triggered by a transmit attempt during power save.
 *
 * When a DLCI pipe transmits data while CMUX is in POWERSAVE, CMUX must
 * transition to WAKEUP and send the wakeup flag sequence to the peer. Once
 * the peer echoes flag bytes back (receive state becomes RESYNC), CMUX exits
 * WAKEUP, returns to CONNECTED, and transmits the queued data frame.
 */
ZTEST(modem_cmux, test_modem_cmux_power_save_wakeup_on_transmit)
{
	int ret;
	int data_offset;

	/* Force POWERSAVE state directly to isolate the wakeup-on-transmit path */
	cmux.state = MODEM_CMUX_STATE_POWERSAVE;
	k_event_set(&cmux.event, BIT(MODEM_CMUX_STATE_POWERSAVE));

	/* Prime the mock backend with the wakeup flags transaction */
	modem_backend_mock_prime(&bus_mock, &transaction_wakeup_flags);

	/* Transmitting while in POWERSAVE queues the data and triggers wakeup */
	ret = modem_pipe_transmit(dlci2_pipe, cmux_frame_data_dlci2_ppp_18,
				  sizeof(cmux_frame_data_dlci2_ppp_18));
	zassert_equal(ret, (int)sizeof(cmux_frame_data_dlci2_ppp_18),
		      "Transmit during power save should succeed (data is queued)");

	/* Transmit handler must have entered WAKEUP and sent the wakeup pattern */
	wait_cmux_state(MODEM_CMUX_STATE_WAKEUP, TRANSMISSION_DELAY);

	/* After wake-up flags, CMUX should transition to CONNECTED */
	wait_cmux_state(MODEM_CMUX_STATE_CONNECTED, TRANSMISSION_DELAY);

	k_msleep(TRANSMISSION_DELAY_MS);

	/*
	 * The queued data frame should have been transmitted after wakeup.
	 * The transmit buffer may be preceded by additional wakeup SOF bytes
	 * from retry attempts before the RESYNC was detected.
	 */
	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_true(ret >= (int)sizeof(cmux_frame_dlci2_ppp_18),
		     "Queued data frame should have been transmitted after wakeup");
	data_offset = ret - sizeof(cmux_frame_dlci2_ppp_18);
	for (int i = 0; i < data_offset; i++) {
		zassert_equal(buffer1[i], 0xF9, "Pre-frame byte %d should be a SOF wakeup retry",
			      i);
	}
	zassert_mem_equal(&buffer1[data_offset], cmux_frame_dlci2_ppp_18,
			  sizeof(cmux_frame_dlci2_ppp_18),
			  "Incorrect data frame transmitted after wakeup");
}

/*
 * Test: CMUX-initiated power save via idle timeout (runtime power management).
 *
 * When runtime power management is enabled, CMUX autonomously enters power
 * save after the configured idle period by sending a PSC command. Upon
 * receiving the PSC ack from the peer, CMUX transitions to POWERSAVE.
 */
ZTEST(modem_cmux, test_modem_cmux_power_save_cmux_initiated)
{
	int ret;
	bool saved_rpm = cmux.config.enable_runtime_power_management;
	k_timeout_t saved_timeout = cmux.config.idle_timeout;

	/* Enable runtime power management with a short idle timeout */
	cmux.config.enable_runtime_power_management = true;
	cmux.config.idle_timeout = K_MSEC(100);

	/*
	 * Trigger the idle timer via an empty transmit request.
	 * modem_cmux_dlci_pipe_api_transmit() calls runtime_pm_keepalive() for
	 * size==0 / buf==NULL, scheduling runtime_pm_work after idle_timeout.
	 */
	ret = modem_pipe_transmit(dlci1_pipe, NULL, 0);
	zassert_ok(ret, "Empty transmit to arm idle timer should succeed");

	/* Wait for the idle timeout to expire and the PSC command to be sent */
	k_msleep(150);

	zassert_equal(cmux.state, MODEM_CMUX_STATE_ENTER_POWERSAVE,
		      "CMUX should be in ENTER_POWERSAVE after idle timeout");

	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_equal(ret, (int)sizeof(cmux_frame_control_psc_initiator_cmd),
		      "PSC command should have been sent by CMUX, got %d bytes", ret);
	zassert_mem_equal(buffer1, cmux_frame_control_psc_initiator_cmd,
			  sizeof(cmux_frame_control_psc_initiator_cmd),
			  "Incorrect PSC command sent by CMUX");

	/* Peer acknowledges the PSC command */
	modem_backend_mock_put(&bus_mock, cmux_frame_control_psc_initiator_ack,
			       sizeof(cmux_frame_control_psc_initiator_ack));

	k_msleep(TRANSMISSION_DELAY_MS);

	zassert_equal(cmux.state, MODEM_CMUX_STATE_POWERSAVE,
		      "CMUX should be in POWERSAVE state after PSC ack received");

	/* Restore config to avoid affecting subsequent tests */
	cmux.config.enable_runtime_power_management = saved_rpm;
	cmux.config.idle_timeout = saved_timeout;
}

/*
 * Test: PSC response without a PSC command.
 *
 * A PSC response received while CMUX did not request power saving, for
 * example one arriving after the T3 timeout, must not enter power save.
 */
ZTEST(modem_cmux, test_modem_cmux_power_save_unexpected_response)
{
	modem_backend_mock_put(&bus_mock, cmux_frame_control_psc_ack,
			       sizeof(cmux_frame_control_psc_ack));
	k_msleep(TRANSMISSION_DELAY_MS);

	zassert_equal(cmux.state, MODEM_CMUX_STATE_CONNECTED,
		      "CMUX should ignore a PSC response it did not request");
}

/*
 * Test: power save not supported by peer.
 *
 * When the peer responds to the PSC command with NSC, CMUX must return to
 * CONNECTED immediately rather than waiting for the T3 timeout.
 */
ZTEST(modem_cmux, test_modem_cmux_power_save_not_supported)
{
	bool saved_rpm = cmux.config.enable_runtime_power_management;
	k_timeout_t saved_timeout = cmux.config.idle_timeout;
	int ret;

	cmux.config.enable_runtime_power_management = true;
	cmux.config.idle_timeout = K_MSEC(100);

	zassert_ok(modem_pipe_transmit(dlci1_pipe, NULL, 0),
		   "Empty transmit to arm idle timer should succeed");
	zassert_true(wait_cmux_state(MODEM_CMUX_STATE_ENTER_POWERSAVE, K_MSEC(150)),
		     "CMUX should be in ENTER_POWERSAVE after idle timeout");
	k_msleep(TRANSMISSION_DELAY_MS);

	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_equal(ret, (int)sizeof(cmux_frame_control_psc_initiator_cmd),
		      "PSC command should have been sent by CMUX, got %d bytes", ret);

	/* Writers are blocked while entering power saving */
	dlci1.flow_control = false;
	k_event_clear(&cmux_event, EVENT_CMUX_DLCI1_TRANSMIT_IDLE);
	zassert_equal(modem_pipe_transmit(dlci1_pipe, buffer2, 1), 0,
		      "Transmit should be blocked while entering power saving");

	/* Peer does not support power saving */
	modem_backend_mock_put(&bus_mock, cmux_frame_control_psc_initiator_nsc,
			       sizeof(cmux_frame_control_psc_initiator_nsc));
	zassert_true(wait_cmux_state(MODEM_CMUX_STATE_CONNECTED, TRANSMISSION_DELAY),
		     "CMUX should return to CONNECTED on NSC");

	/* Blocked writers are resumed */
	zassert_true(k_event_wait(&cmux_event, EVENT_CMUX_DLCI1_TRANSMIT_IDLE, false, K_MSEC(100)),
		     "Blocked writer not resumed after NSC");

	cmux.config.enable_runtime_power_management = saved_rpm;
	cmux.config.idle_timeout = saved_timeout;
	k_work_cancel_delayable(&cmux.runtime_pm_work);
}

/*
 * Test: close_pipe_on_power_save.
 *
 * When both runtime power management and close_pipe_on_power_save are enabled,
 * CMUX must close the underlying bus pipe once it enters POWERSAVE. When data
 * is later transmitted on a DLCI, CMUX transitions to WAKEUP and re-opens the
 * bus pipe before sending the wakeup flag sequence.
 */
ZTEST(modem_cmux, test_modem_cmux_power_save_close_pipe)
{
	bool saved_rpm = cmux.config.enable_runtime_power_management;
	bool saved_cpp = cmux.config.close_pipe_on_power_save;
	k_timeout_t saved_timeout = cmux.config.idle_timeout;

	/* Enable runtime power management with close_pipe_on_power_save */
	cmux.config.enable_runtime_power_management = true;
	cmux.config.close_pipe_on_power_save = true;
	cmux.config.idle_timeout = K_MSEC(100);

	/* Prime mock to auto-reply PSC ack when CMUX sends PSC cmd */
	modem_backend_mock_prime(&bus_mock, &transaction_control_psc_initiator);

	/* Arm idle timer via empty transmit */
	zassert_ok(modem_pipe_transmit(dlci1_pipe, NULL, 0),
		   "Empty transmit to arm idle timer should succeed");

	/* Wait for idle timeout, PSC exchange, and POWERSAVE state */
	zassert_true(wait_cmux_state(MODEM_CMUX_STATE_POWERSAVE, K_MSEC(300)),
		     "CMUX should enter POWERSAVE after idle timeout and PSC ack");

	/* Bus pipe must have been closed */
	zassert_true(k_event_test(&bus_mock_pipe->event, BIT(1)),
		     "Bus pipe should be closed when close_pipe_on_power_save is set");

	/*
	 * Prime the mock with the wakeup transaction so that when CMUX sends
	 * the 3-flag wakeup pattern the mock replies with a single SOF flag,
	 * then keeps echoing SOF flags on each retry until CMUX detects RESYNC
	 * and transitions back to CONNECTED.
	 */
	modem_backend_mock_prime(&bus_mock, &transaction_wakeup_flags);

	/* Transmitting data triggers WAKEUP, which re-opens the bus pipe */
	zassert_equal(modem_pipe_transmit(dlci2_pipe, cmux_frame_data_dlci2_ppp_18,
					  sizeof(cmux_frame_data_dlci2_ppp_18)),
		      (int)sizeof(cmux_frame_data_dlci2_ppp_18),
		      "Transmit during POWERSAVE should queue data");

	/* Wait for WAKEUP — pipe re-open and wakeup pattern transmission happen here */
	zassert_true(wait_cmux_state(MODEM_CMUX_STATE_WAKEUP, TRANSMISSION_DELAY),
		     "CMUX should enter WAKEUP state after transmit during power save");

	/* Bus pipe must have been re-opened for the wakeup sequence */
	zassert_true(k_event_test(&bus_mock_pipe->event, BIT(0)),
		     "Bus pipe should be re-opened during WAKEUP");

	/* Wait for CMUX to exit WAKEUP and return to CONNECTED */
	zassert_true(wait_cmux_state(MODEM_CMUX_STATE_CONNECTED, MODEM_CMUX_T2_TIMEOUT),
		     "CMUX should return to CONNECTED after wakeup resync");

	k_msleep(TRANSMISSION_DELAY_MS);

	/* Verify the queued data frame was transmitted after wakeup */
	int ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	int data_offset = ret - sizeof(cmux_frame_dlci2_ppp_18);

	zassert_true(ret >= (int)sizeof(cmux_frame_dlci2_ppp_18),
		     "Queued data frame should have been transmitted after wakeup");
	zassert_mem_equal(&buffer1[data_offset], cmux_frame_dlci2_ppp_18,
			  sizeof(cmux_frame_dlci2_ppp_18),
			  "Incorrect data frame transmitted after wakeup");

	/* Restore config */
	cmux.config.enable_runtime_power_management = saved_rpm;
	cmux.config.close_pipe_on_power_save = saved_cpp;
	cmux.config.idle_timeout = saved_timeout;
	k_work_cancel_delayable(&cmux.runtime_pm_work);
}

/*
 * Test: bus pipe fails to re-open on wakeup.
 *
 * When the bus pipe closed for power save cannot be re-opened, CMUX must
 * disconnect and close the DLCI pipes.
 */
ZTEST(modem_cmux, test_modem_cmux_power_save_reopen_failed)
{
	bool saved_rpm = cmux.config.enable_runtime_power_management;
	bool saved_cpp = cmux.config.close_pipe_on_power_save;
	k_timeout_t saved_timeout = cmux.config.idle_timeout;
	uint32_t events;

	cmux.config.enable_runtime_power_management = true;
	cmux.config.close_pipe_on_power_save = true;
	cmux.config.idle_timeout = K_MSEC(100);

	modem_backend_mock_prime(&bus_mock, &transaction_control_psc_initiator);
	zassert_ok(modem_pipe_transmit(dlci1_pipe, NULL, 0),
		   "Empty transmit to arm idle timer should succeed");
	zassert_true(wait_cmux_state(MODEM_CMUX_STATE_POWERSAVE, K_MSEC(300)),
		     "CMUX should enter POWERSAVE after idle timeout and PSC ack");

	/* Transmitting data triggers wakeup, the bus pipe fails to open */
	bus_mock.open_error = -EIO;
	zassert_equal(modem_pipe_transmit(dlci2_pipe, cmux_frame_data_dlci2_ppp_18,
					  sizeof(cmux_frame_data_dlci2_ppp_18)),
		      (int)sizeof(cmux_frame_data_dlci2_ppp_18),
		      "Transmit during POWERSAVE should queue data");

	events = k_event_wait_all(&cmux_event,
				  EVENT_CMUX_DISCONNECTED | EVENT_CMUX_DLCI1_CLOSED |
				  EVENT_CMUX_DLCI2_CLOSED,
				  false, K_MSEC(100));
	zassert_equal(events,
		      EVENT_CMUX_DISCONNECTED | EVENT_CMUX_DLCI1_CLOSED | EVENT_CMUX_DLCI2_CLOSED,
		      "CMUX should disconnect and close DLCIs");

	/* Restore */
	bus_mock.open_error = 0;
	zassert_ok(modem_pipe_open(bus_mock_pipe, K_SECONDS(10)), "Failed to open bus pipe");
	cmux.config.enable_runtime_power_management = saved_rpm;
	cmux.config.close_pipe_on_power_save = saved_cpp;
	cmux.config.idle_timeout = saved_timeout;
	k_work_cancel_delayable(&cmux.runtime_pm_work);
}

/*
 * Test: no_powersave_handshake.
 *
 * When no_powersave_handshake is set, CMUX must skip the in-band handshake
 * on both halves of power save: enter POWERSAVE directly after the idle
 * timeout (no PSC frame on the bus, no T3 wait) and exit POWERSAVE directly
 * once the bus pipe re-opens on transmit (no wakeup pattern, no
 * STATE_RESYNC wait). The queued data frame is the first thing that appears
 * on the bus after resume.
 */
ZTEST(modem_cmux, test_modem_cmux_power_save_no_powersave_handshake)
{
	bool saved_rpm = cmux.config.enable_runtime_power_management;
	bool saved_cpp = cmux.config.close_pipe_on_power_save;
	bool saved_nwh = cmux.config.no_powersave_handshake;
	k_timeout_t saved_timeout = cmux.config.idle_timeout;
	int ret;

	/* Enable runtime power management with close_pipe + no_powersave_handshake */
	cmux.config.enable_runtime_power_management = true;
	cmux.config.close_pipe_on_power_save = true;
	cmux.config.no_powersave_handshake = true;
	cmux.config.idle_timeout = K_MSEC(100);

	/* Arm idle timer via empty transmit. The bus mock is intentionally not
	 * primed for a PSC reply; no_powersave_handshake expects CMUX not to
	 * send one.
	 */
	zassert_ok(modem_pipe_transmit(dlci1_pipe, NULL, 0),
		   "Empty transmit to arm idle timer should succeed");

	/* Wait for idle timeout and POWERSAVE state */
	zassert_true(wait_cmux_state(MODEM_CMUX_STATE_POWERSAVE, K_MSEC(300)),
		     "CMUX should enter POWERSAVE directly without an in-band handshake");

	/* Bus pipe must have been closed */
	zassert_true(k_event_test(&bus_mock_pipe->event, BIT(1)),
		     "Bus pipe should be closed when close_pipe_on_power_save is set");

	/* Bus must be empty on entry; no PSC frame should have been sent */
	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_equal(ret, 0, "Bus must be empty on entry; no PSC frame was expected");

	/* Transmitting data during POWERSAVE re-opens the pipe and resumes */
	zassert_equal(modem_pipe_transmit(dlci2_pipe, cmux_frame_data_dlci2_ppp_18,
					  sizeof(cmux_frame_data_dlci2_ppp_18)),
		      (int)sizeof(cmux_frame_data_dlci2_ppp_18),
		      "Transmit during POWERSAVE should queue data");

	/* With no_powersave_handshake, CMUX reaches CONNECTED without an in-band exchange */
	zassert_true(wait_cmux_state(MODEM_CMUX_STATE_CONNECTED, TRANSMISSION_DELAY),
		     "CMUX should return to CONNECTED without sending a wakeup pattern");

	/* Bus pipe must have been re-opened */
	zassert_true(k_event_test(&bus_mock_pipe->event, BIT(0)),
		     "Bus pipe should be re-opened during wakeup");

	k_msleep(TRANSMISSION_DELAY_MS);

	/* The queued data frame should be the only thing on the bus */
	ret = modem_backend_mock_get(&bus_mock, buffer1, sizeof(buffer1));
	zassert_equal(ret, (int)sizeof(cmux_frame_dlci2_ppp_18),
		      "Bus should contain only the data frame; no wakeup pattern was sent");
	zassert_mem_equal(buffer1, cmux_frame_dlci2_ppp_18, sizeof(cmux_frame_dlci2_ppp_18),
			  "Incorrect data frame transmitted after wakeup");

	/* Restore config */
	cmux.config.enable_runtime_power_management = saved_rpm;
	cmux.config.close_pipe_on_power_save = saved_cpp;
	cmux.config.no_powersave_handshake = saved_nwh;
	cmux.config.idle_timeout = saved_timeout;
	k_work_cancel_delayable(&cmux.runtime_pm_work);
}

/*
 * Test: disconnect while in power save with close_pipe_on_power_save.
 *
 * CMUX module should re-open pipe and wakeup the peer before
 * sending the disconnect command.
 */

ZTEST(modem_cmux, test_modem_cmux_power_save_disconnect)
{
	bool saved_rpm = cmux.config.enable_runtime_power_management;
	bool saved_cpp = cmux.config.close_pipe_on_power_save;
	k_timeout_t saved_timeout = cmux.config.idle_timeout;

	/* Enable runtime power management with close_pipe_on_power_save */
	cmux.config.enable_runtime_power_management = true;
	cmux.config.close_pipe_on_power_save = true;
	cmux.config.idle_timeout = K_MSEC(100);

	/* Prime mock to auto-reply PSC ack when CMUX sends PSC cmd */
	modem_backend_mock_prime(&bus_mock, &transaction_control_psc_initiator);

	/* Arm idle timer via empty transmit */
	zassert_ok(modem_pipe_transmit(dlci1_pipe, NULL, 0),
		   "Empty transmit to arm idle timer should succeed");

	/* Wait for idle timeout, PSC exchange, and POWERSAVE state */
	zassert_true(wait_cmux_state(MODEM_CMUX_STATE_POWERSAVE, K_MSEC(300)),
		     "CMUX should enter POWERSAVE after idle timeout and PSC ack");

	/* Bus pipe must have been closed */
	zassert_true(k_event_test(&bus_mock_pipe->event, BIT(1)),
		     "Bus pipe should be closed when close_pipe_on_power_save is set");

	/* Prime the mock with the wakeup transaction */
	modem_backend_mock_prime(&bus_mock, &transaction_wakeup_flags);

	/* Request disconnect, while still in powersave */
	zassert_equal(modem_cmux_disconnect_async(&cmux), 0, "Failed to request CMUX disconnect");

	/* Wait for WAKEUP — pipe re-open and wakeup pattern transmission happen here */
	zassert_true(wait_cmux_state(MODEM_CMUX_STATE_WAKEUP, TRANSMISSION_DELAY),
		     "CMUX should enter WAKEUP state after transmit during power save");

	/* Bus pipe must have been re-opened for the wakeup sequence */
	zassert_true(k_event_test(&bus_mock_pipe->event, BIT(0)),
		     "Bus pipe should be re-opened during WAKEUP");

	/* Wait for CMUX to exit WAKEUP and go to DISCONNECTING */
	zassert_true(wait_cmux_state(MODEM_CMUX_STATE_DISCONNECTING, MODEM_CMUX_T2_TIMEOUT),
		     "CMUX should start to DISCONNECTING after wakeup resync");

	modem_backend_mock_prime(&bus_mock, &transaction_control_cld);

	k_msleep(TRANSMISSION_DELAY_MS);

	zassert_true(wait_cmux_state(MODEM_CMUX_STATE_DISCONNECTED, MODEM_CMUX_T2_TIMEOUT),
		     "CMUX should be DISCONNECTED after wakeup resync");

	/* Restore config */
	cmux.config.enable_runtime_power_management = saved_rpm;
	cmux.config.close_pipe_on_power_save = saved_cpp;
	cmux.config.idle_timeout = saved_timeout;
	k_work_cancel_delayable(&cmux.runtime_pm_work);
}

ZTEST_SUITE(modem_cmux, NULL, test_modem_cmux_setup, test_modem_cmux_before, test_modem_cmux_after,
	    NULL);
