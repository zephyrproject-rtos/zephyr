/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Basalte bv
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef TEST_CREDENTIALS_H_
#define TEST_CREDENTIALS_H_

/* The files of the credentials directory, with the terminating null character the PEM
 * format requires.
 */

/* CA of the authentication server and of the peer */
static const unsigned char test_ca_cert[] = {
#include "ca.pem.inc"
	0x00,
};

/* CA that issued neither of the certificates below */
static const unsigned char test_other_ca_cert[] = {
#include "other_ca.pem.inc"
	0x00,
};

/* Certificate of the authentication server, for radius.example.com */
static const unsigned char test_server_cert[] = {
#include "server.pem.inc"
	0x00,
};

static const unsigned char test_server_key[] = {
#include "server.key.inc"
	0x00,
};

/* Certificate of the peer, for device.example.com */
static const unsigned char test_peer_cert[] = {
#include "peer.pem.inc"
	0x00,
};

static const unsigned char test_peer_key[] = {
#include "peer.key.inc"
	0x00,
};

#endif /* TEST_CREDENTIALS_H_ */
