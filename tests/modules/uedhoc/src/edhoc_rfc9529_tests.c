/*
 * Copyright (c) 2021 Fraunhofer AISEC.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdio.h>
#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

#include <edhoc.h>
#include "edhoc_test_vectors_rfc9529.h"

static uint8_t msg_cnt = 1;

/* Messages of the RFC 9529 trace that the tx/rx callbacks expect or replay */
struct rfc9529_messages {
	const uint8_t *msg[4];
	const uint32_t *len[4];
};

static const struct rfc9529_messages t2_messages = {
	.msg = { T2_RFC9529__MESSAGE_1, T2_RFC9529__MESSAGE_2,
		 T2_RFC9529__MESSAGE_3, T2_RFC9529__MESSAGE_4 },
	.len = { &T2_RFC9529__MESSAGE_1_LEN, &T2_RFC9529__MESSAGE_2_LEN,
		 &T2_RFC9529__MESSAGE_3_LEN, &T2_RFC9529__MESSAGE_4_LEN },
};

/* RFC 9529 Section 3 with C_R = h'', see edhoc_test_vectors_rfc9529.c */
static const struct rfc9529_messages t2_empty_c_r_messages = {
	.msg = { T2_EMPTY_C_R__MESSAGE_1, T2_EMPTY_C_R__MESSAGE_2,
		 T2_EMPTY_C_R__MESSAGE_3, T2_EMPTY_C_R__MESSAGE_4 },
	.len = { &T2_EMPTY_C_R__MESSAGE_1_LEN, &T2_EMPTY_C_R__MESSAGE_2_LEN,
		 &T2_EMPTY_C_R__MESSAGE_3_LEN, &T2_EMPTY_C_R__MESSAGE_4_LEN },
};

static const struct rfc9529_messages *messages = &t2_messages;

static enum err tx_fkt(void *sock, struct byte_array *data)
{
	if (msg_cnt >= 1 && msg_cnt <= 4) {
		zassert_equal(data->len, *messages->len[msg_cnt - 1],
			      "wrong message%d length", msg_cnt);
		zassert_mem_equal__(data->ptr, messages->msg[msg_cnt - 1],
				    data->len, "wrong message%d", msg_cnt);
	}

	msg_cnt++;
	return ok;
}

static enum err rx_fkt(void *sock, struct byte_array *data)
{
	if (msg_cnt >= 1 && msg_cnt <= 4) {
		TRY(_memcpy_s(data->ptr, data->len, messages->msg[msg_cnt - 1],
			      *messages->len[msg_cnt - 1]));
		data->len = *messages->len[msg_cnt - 1];
	}

	msg_cnt++;
	return ok;
}

static enum err ead_fkt(void *params, struct byte_array *ead13)
{
	return ok;
}

static enum err initiator_static_dh_kid_run(const struct rfc9529_messages *m,
					    const struct byte_array *ead_3,
					    struct byte_array *prk_out)
{
	struct other_party_cred cred_r;
	struct edhoc_initiator_context c_i;

	uint8_t I_err_msg_buf[0];
	struct byte_array I_err_msg = { .ptr = I_err_msg_buf,
					.len = sizeof(I_err_msg_buf) };

	messages = m;
	msg_cnt = 1;

	c_i.sock = NULL;
	c_i.c_i.len = T2_RFC9529__C_I_LEN;
	c_i.c_i.ptr = (uint8_t *)T2_RFC9529__C_I;
	c_i.method = (enum method_type)T2_RFC9529__METHOD;
	c_i.suites_i.len = T2_RFC9529__SUITES_I_LEN;
	c_i.suites_i.ptr = (uint8_t *)T2_RFC9529__SUITES_I;
	c_i.ead_1.len = 0;
	c_i.ead_1.ptr = NULL;
	c_i.ead_3 = *ead_3;
	c_i.id_cred_i.len = T2_RFC9529__ID_CRED_I_LEN;
	c_i.id_cred_i.ptr = (uint8_t *)T2_RFC9529__ID_CRED_I;
	c_i.cred_i.len = T2_RFC9529__CRED_I_LEN;
	c_i.cred_i.ptr = (uint8_t *)T2_RFC9529__CRED_I;
	c_i.g_x.len = T2_RFC9529__G_X_LEN;
	c_i.g_x.ptr = (uint8_t *)T2_RFC9529__G_X;
	c_i.x.len = T2_RFC9529__X_LEN;
	c_i.x.ptr = (uint8_t *)T2_RFC9529__X;
	c_i.g_i.len = T2_RFC9529__G_I_LEN;
	c_i.g_i.ptr = (uint8_t *)T2_RFC9529__G_I;
	c_i.i.len = T2_RFC9529__I_LEN;
	c_i.i.ptr = (uint8_t *)T2_RFC9529__I;
	c_i.sk_i.len = 0;
	c_i.sk_i.ptr = NULL;
	c_i.pk_i.len = 0;
	c_i.pk_i.ptr = NULL;

	cred_r.id_cred.len = T2_RFC9529__ID_CRED_R_LEN;
	cred_r.id_cred.ptr = (uint8_t *)T2_RFC9529__ID_CRED_R;
	cred_r.cred.len = T2_RFC9529__CRED_R_LEN;
	cred_r.cred.ptr = (uint8_t *)T2_RFC9529__CRED_R;
	cred_r.g.len = T2_RFC9529__G_R_LEN;
	cred_r.g.ptr = (uint8_t *)T2_RFC9529__G_R;
	cred_r.pk.len = 0;
	cred_r.pk.ptr = NULL;
	cred_r.ca.len = 0;
	cred_r.ca.ptr = NULL;
	cred_r.ca_pk.len = 0;
	cred_r.ca_pk.ptr = NULL;

	struct cred_array cred_r_array = { .len = 1, .ptr = &cred_r };

	return edhoc_initiator_run(&c_i, &cred_r_array, &I_err_msg, prk_out,
				   tx_fkt, rx_fkt, ead_fkt);
}

static void initiator_static_dh_kid(const struct rfc9529_messages *m,
				    const uint8_t *prk_out)
{
	enum err r;
	struct byte_array ead_3 = { .ptr = NULL, .len = 0 };

	uint8_t I_PRK_out_buf[32];
	struct byte_array I_PRK_out = { .ptr = I_PRK_out_buf,
					.len = sizeof(I_PRK_out_buf) };

	r = initiator_static_dh_kid_run(m, &ead_3, &I_PRK_out);

	zassert_equal(r, ok, "edhoc_initiator_run failed: %d", r);
	zassert_mem_equal__(I_PRK_out.ptr, prk_out, I_PRK_out.len,
			    "wrong PRK_out");

	msg_cnt = 1;
}

static void responder_static_dh_kid(const struct rfc9529_messages *m,
				    const uint8_t *id_c_r, uint32_t id_c_r_len,
				    const uint8_t *prk_out)
{
	enum err r;
	struct other_party_cred cred_i;
	struct edhoc_responder_context c_r;

	uint8_t R_PRK_out_buf[32];
	struct byte_array R_PRK_out = { .ptr = R_PRK_out_buf,
					.len = sizeof(R_PRK_out_buf) };

	uint8_t R_err_msg_buf[0];
	struct byte_array R_err_msg = { .ptr = R_err_msg_buf,
					.len = sizeof(R_err_msg_buf) };

	messages = m;
	msg_cnt = 1;

	c_r.sock = NULL;
	c_r.c_r.ptr = (uint8_t *)id_c_r;
	c_r.c_r.len = id_c_r_len;
	c_r.suites_r.len = T2_RFC9529__SUITES_R_LEN;
	c_r.suites_r.ptr = (uint8_t *)T2_RFC9529__SUITES_R;
	c_r.ead_2.len = 0;
	c_r.ead_2.ptr = NULL;
	c_r.ead_4.len = 0;
	c_r.ead_4.ptr = NULL;
	c_r.id_cred_r.len = T2_RFC9529__ID_CRED_R_LEN;
	c_r.id_cred_r.ptr = (uint8_t *)T2_RFC9529__ID_CRED_R;
	c_r.cred_r.len = T2_RFC9529__CRED_R_LEN;
	c_r.cred_r.ptr = (uint8_t *)T2_RFC9529__CRED_R;
	c_r.g_y.len = T2_RFC9529__G_Y_LEN;
	c_r.g_y.ptr = (uint8_t *)T2_RFC9529__G_Y;
	c_r.y.len = T2_RFC9529__Y_LEN;
	c_r.y.ptr = (uint8_t *)T2_RFC9529__Y;
	c_r.g_r.len = T2_RFC9529__G_R_LEN;
	c_r.g_r.ptr = (uint8_t *)T2_RFC9529__G_R;
	c_r.r.len = T2_RFC9529__R_LEN;
	c_r.r.ptr = (uint8_t *)T2_RFC9529__R;
	c_r.sk_r.len = 0;
	c_r.sk_r.ptr = NULL;
	c_r.pk_r.len = 0;
	c_r.pk_r.ptr = NULL;

	cred_i.id_cred.len = T2_RFC9529__ID_CRED_I_LEN;
	cred_i.id_cred.ptr = (uint8_t *)T2_RFC9529__ID_CRED_I;
	cred_i.cred.len = T2_RFC9529__CRED_I_LEN;
	cred_i.cred.ptr = (uint8_t *)T2_RFC9529__CRED_I;
	cred_i.g.len = T2_RFC9529__G_I_LEN;
	cred_i.g.ptr = (uint8_t *)T2_RFC9529__G_I;
	cred_i.pk.len = 0;
	cred_i.pk.ptr = NULL;
	cred_i.ca.len = 0;
	cred_i.ca.ptr = NULL;
	cred_i.ca_pk.len = 0;
	cred_i.ca_pk.ptr = NULL;

	struct cred_array cred_i_array = { .len = 1, .ptr = &cred_i };

	r = edhoc_responder_run(&c_r, &cred_i_array, &R_err_msg, &R_PRK_out,
				tx_fkt, rx_fkt, ead_fkt);

	zassert_equal(r, ok, "edhoc_responder_run failed: %d", r);
	zassert_mem_equal__(R_PRK_out.ptr, prk_out, R_PRK_out.len,
			    "wrong PRK_out");

	msg_cnt = 1;
}

ZTEST(edhoc_tests, test_edhoc_initiator_static_dh_kid_rfc9529)
{
	initiator_static_dh_kid(&t2_messages, T2_RFC9529__PRK_out);
}

ZTEST(edhoc_tests, test_edhoc_responder_static_dh_kid_rfc9529)
{
	responder_static_dh_kid(&t2_messages, T2_RFC9529__C_R,
				T2_RFC9529__C_R_LEN, T2_RFC9529__PRK_out);
}

ZTEST(edhoc_tests, test_edhoc_initiator_empty_c_r)
{
	initiator_static_dh_kid(&t2_empty_c_r_messages, T2_EMPTY_C_R__PRK_out);
}

ZTEST(edhoc_tests, test_edhoc_responder_empty_c_r)
{
	/* non-NULL pointer, as an application would pass a buffer */
	static const uint8_t empty_c_r[1];

	responder_static_dh_kid(&t2_empty_c_r_messages, empty_c_r, 0,
				T2_EMPTY_C_R__PRK_out);
}

ZTEST(edhoc_tests, test_edhoc_initiator_msg3_gen_error)
{
	enum err r;
	uint32_t sent;

	/* too large for the message 3 buffers */
	static uint8_t ead_3_buf[800];
	struct byte_array ead_3 = { .ptr = ead_3_buf,
				    .len = sizeof(ead_3_buf) };

	uint8_t I_PRK_out_buf[32];
	struct byte_array I_PRK_out = { .ptr = I_PRK_out_buf,
					.len = sizeof(I_PRK_out_buf) };

	r = initiator_static_dh_kid_run(&t2_messages, &ead_3, &I_PRK_out);

	/* message 1 sent and message 2 received */
	sent = msg_cnt;
	msg_cnt = 1;

	zassert_not_equal(r, ok, "message 3 generation error ignored");
	zassert_equal(sent, 3, "unexpected message count %u", sent);
}
