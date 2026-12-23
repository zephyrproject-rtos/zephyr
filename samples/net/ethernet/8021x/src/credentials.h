/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Basalte bv
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef CREDENTIALS_H_
#define CREDENTIALS_H_

/* The files of the credentials directory, with the terminating null character the PEM
 * format requires. They are for testing only, their private keys are public.
 */

/* CA that issued the certificate of the authentication server */
static const unsigned char ca_cert[] = {
#include "ca.pem.inc"
	0x00,
};

/* Certificate of the device, issued by the same CA */
static const unsigned char device_cert[] = {
#include "device.pem.inc"
	0x00,
};

static const unsigned char device_key[] = {
#include "device.key.inc"
	0x00,
};

#endif /* CREDENTIALS_H_ */
