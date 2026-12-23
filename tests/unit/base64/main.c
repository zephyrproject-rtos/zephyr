/*
 * RFC 1521 base64 encoding/decoding
 *
 * Copyright (C) 2018, Nordic Semiconductor ASA
 * Copyright (C) 2006-2015, ARM Limited, All Rights Reserved
 * SPDX-License-Identifier: Apache-2.0
 *
 * Licensed under the Apache License, Version 2.0 (the "License"); you may
 * not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS, WITHOUT
 * WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 *
 * Adapted for Zephyr by Carles Cufi (carles.cufi@nordicsemi.no)
 *  - Removed mbedtls_ prefixes
 *  - Reworked coding style
 */

#include <string.h>
#include <stdbool.h>
#include <zephyr/sys/base64.h>
#include <zephyr/ztest.h>

#include "../../../lib/utils/base64.c"

static const unsigned char base64_test_dec[64] = {
	0x24, 0x48, 0x6E, 0x56, 0x87, 0x62, 0x5A, 0xBD,
	0xBF, 0x17, 0xD9, 0xA2, 0xC4, 0x17, 0x1A, 0x01,
	0x94, 0xED, 0x8F, 0x1E, 0x11, 0xB3, 0xD7, 0x09,
	0x0C, 0xB6, 0xE9, 0x10, 0x6F, 0x22, 0xEE, 0x13,
	0xCA, 0xB3, 0x07, 0x05, 0x76, 0xC9, 0xFA, 0x31,
	0x6C, 0x08, 0x34, 0xFF, 0x8D, 0xC2, 0x6C, 0x38,
	0x00, 0x43, 0xE9, 0x54, 0x97, 0xAF, 0x50, 0x4B,
	0xD1, 0x41, 0xBA, 0x95, 0x31, 0x5A, 0x0B, 0x97
};

static const unsigned char base64_test_enc[] =
	"JEhuVodiWr2/F9mixBcaAZTtjx4Rs9cJDLbpEG8i7hPK"
	"swcFdsn6MWwINP+Nwmw4AEPpVJevUEvRQbqVMVoLlw==";

static const unsigned char base64_test_enc2[] =
	"Jkwo048//dw 0sf356efdaKFLowLKAfJdw410Lw3PdKl"
	"swcFdsn6MWwINP+Nwmw4AEPpVJevUEvRQbqVMVoLlw==";

static const unsigned char base64_test_enc3[] =
	"PsdA1lf04JJ3nc00A30F8ker09i0ldkw36bv=SDW2\r\nv"
	"swcFdsn6MWwINP+Nwmw4AEPpVJevUEvRQbqVMVoLlw==";

static const unsigned char base64_test_enc4[] =
	"===uVodiWr2/F9mixBcaAZTtjx4Rs9cJDLbpEG8i7hPK"
	"swcFdsn6MWwINP+Nwmw4AEPpVJevUEvRQbqVMVoLlw==";

static const unsigned char base64_test_enc5[] =
	"JEhuVodiWr2/F9mixBcaAZTtjx4Rs9cJDLbpEG8i\n\r\ni"
	"swcFdsn6MWwINP+Nwmw4AEPpVJevUEvRQbqVMVoLlw= ";

ZTEST(lib_base64, test_base64_codec)
{
	size_t len;
	int rc;
	const unsigned char *src;
	unsigned char buffer[128];
	int slen;
	int n;

	src = base64_test_dec;

	/* test base64_encode */
	rc = base64_encode(buffer, sizeof(buffer), &len, src, 64);
	zassert_equal(rc, 0, "Encode test return value");
	rc = memcmp(base64_test_enc, buffer, 88);
	zassert_equal(rc, 0, "Encode test comparison");

	src = base64_test_enc;

	/* test base64_decode */
	rc = base64_decode(buffer, sizeof(buffer), &len, src, 88);
	zassert_equal(rc, 0, "Decode test return value");
	rc = memcmp(base64_test_dec, buffer, 64);
	zassert_equal(rc, 0, "Decode test comparison");

	/* test error paths - encode */
	rc = base64_encode(buffer, sizeof(buffer), &len, src, 0);
	zassert_equal(rc, 0, "Error: slen: encode test return value");
	zassert_equal(len, 0, "Error: slen: length value");

	slen = ((-1 - 1) / 4) * 3 - 1;
	rc = base64_encode(buffer, sizeof(buffer), &len, src, slen);
	zassert_equal(rc, -ENOMEM, "Error: n: encode test return value");
	zassert_equal(len, -1, "Error: n: length value");

	slen = 100;
	n = slen / 3 + (slen % 3 != 0);
	n *= 4;
	rc = base64_encode(buffer, sizeof(buffer), &len, src, slen);
	zassert_equal(rc, -ENOMEM, "Error: dlen: encode test return value");
	zassert_equal(len, n + 1, "Error: dlen: length value");

	/* test error paths - decode */
	src = base64_test_enc2;
	rc = base64_decode(buffer, sizeof(buffer), &len, src, 88);
	zassert_equal(rc, -EINVAL, "Error: space: decode test return value");

	src = base64_test_enc3;
	rc = base64_decode(buffer, sizeof(buffer), &len, src, 88);
	zassert_equal(rc, -EINVAL, "Error: dec_map: decode test return value");

	src = base64_test_enc4;
	rc = base64_decode(buffer, sizeof(buffer), &len, src, 88);
	zassert_equal(rc, -EINVAL, "Error: equal: decode test return value");

	src = base64_test_enc5;
	rc = base64_decode(buffer, sizeof(buffer), &len, src, 88);
	zassert_equal(rc, 0, "return, newline: decode test return value");

	src = base64_test_enc;
	rc = base64_decode(buffer, sizeof(buffer), &len, src, 0);
	zassert_equal(rc, 0, "Error: n: decode test return value");
	zassert_equal(len, 0, "Error: n: length value");

	src = base64_test_enc;
	rc = base64_decode(NULL, -1, &len, src, 88);
	zassert_equal(rc, -ENOMEM, "Error: dst NULL: decode test return value");
}

ZTEST(lib_base64, test_base64url_vectors)
{
	/* RFC 4648 section 10 test vectors, without padding */
	static const struct {
		const char *dec;
		const char *enc;
	} base64url_vectors[] = {
		{"", ""},
		{"f", "Zg"},
		{"fo", "Zm8"},
		{"foo", "Zm9v"},
		{"foob", "Zm9vYg"},
		{"fooba", "Zm9vYmE"},
		{"foobar", "Zm9vYmFy"},
	};
	unsigned char buffer[16];
	size_t dec_len, enc_len;
	size_t len;
	int rc;

	for (size_t i = 0U; i < ARRAY_SIZE(base64url_vectors); i++) {
		dec_len = strlen(base64url_vectors[i].dec);
		enc_len = strlen(base64url_vectors[i].enc);

		rc = base64url_encode(buffer, sizeof(buffer), &len,
				      (const uint8_t *)base64url_vectors[i].dec, dec_len);
		zassert_equal(rc, 0, "Encode %zu return value", i);
		zassert_equal(len, enc_len, "Encode %zu length", i);
		zassert_mem_equal(buffer, base64url_vectors[i].enc, enc_len, "Encode %zu", i);
		/* Like base64_encode, empty input produces no terminator */
		if (dec_len != 0U) {
			zassert_equal(buffer[enc_len], '\0', "Encode %zu terminator", i);
		}

		rc = base64url_decode(buffer, sizeof(buffer), &len,
				      (const uint8_t *)base64url_vectors[i].enc, enc_len);
		zassert_equal(rc, 0, "Decode %zu return value", i);
		zassert_equal(len, dec_len, "Decode %zu length", i);
		zassert_mem_equal(buffer, base64url_vectors[i].dec, dec_len, "Decode %zu", i);
	}
}

ZTEST(lib_base64, test_base64url_codec)
{
	unsigned char enc[128], std[128], dec[64];
	size_t len, std_len;
	int rc;

	/* The standard encoding in the URL alphabet without padding, for every tail length */
	for (size_t slen = 0U; slen <= 64; slen++) {
		rc = base64_encode(std, sizeof(std), &std_len, base64_test_dec, slen);
		zassert_equal(rc, 0);
		while ((std_len > 0U) && (std[std_len - 1] == '=')) {
			std_len--;
		}
		for (size_t i = 0U; i < std_len; i++) {
			std[i] = (std[i] == '+') ? '-' : ((std[i] == '/') ? '_' : std[i]);
		}

		rc = base64url_encode(enc, sizeof(enc), &len, base64_test_dec, slen);
		zassert_equal(rc, 0, "Encode %zu return value", slen);
		zassert_equal(len, std_len, "Encode %zu length", slen);
		zassert_mem_equal(enc, std, len, "Encode %zu", slen);

		/* Required size, and the size check including the terminator */
		rc = base64url_encode(enc, 0, &len, base64_test_dec, slen);
		zassert_equal(rc, (slen != 0U) ? -ENOMEM : 0, "Encode %zu size query", slen);
		zassert_equal(len, (slen != 0U) ? std_len + 1 : 0, "Encode %zu size", slen);
		if (slen != 0U) {
			rc = base64url_encode(enc, std_len, &len, base64_test_dec, slen);
			zassert_equal(rc, -ENOMEM, "Encode %zu no terminator space", slen);
		}

		rc = base64url_decode(NULL, 0, &len, std, std_len);
		zassert_equal(rc, (slen != 0U) ? -ENOMEM : 0, "Decode %zu size query", slen);
		zassert_equal(len, slen, "Decode %zu size", slen);

		rc = base64url_decode(dec, sizeof(dec), &len, std, std_len);
		zassert_equal(rc, 0, "Decode %zu return value", slen);
		zassert_equal(len, slen, "Decode %zu length", slen);
		zassert_mem_equal(dec, base64_test_dec, slen, "Decode %zu", slen);
	}
}

ZTEST(lib_base64, test_base64url_decode_padding)
{
	unsigned char buffer[16];
	size_t len;
	int rc;

	/* Complete padding is accepted */
	rc = base64url_decode(buffer, sizeof(buffer), &len, (const uint8_t *)"Zg==", 4);
	zassert_equal(rc, 0);
	zassert_equal(len, 1);
	zassert_equal(buffer[0], 'f');
	rc = base64url_decode(buffer, sizeof(buffer), &len, (const uint8_t *)"Zm8=", 4);
	zassert_equal(rc, 0);
	zassert_equal(len, 2);
	zassert_mem_equal(buffer, "fo", 2);

	/* Incomplete, excess or misplaced padding is rejected */
	rc = base64url_decode(buffer, sizeof(buffer), &len, (const uint8_t *)"Zg=", 3);
	zassert_equal(rc, -EINVAL);
	rc = base64url_decode(buffer, sizeof(buffer), &len, (const uint8_t *)"Z===", 4);
	zassert_equal(rc, -EINVAL);
	rc = base64url_decode(buffer, sizeof(buffer), &len, (const uint8_t *)"Zg==Zm8", 7);
	zassert_equal(rc, -EINVAL);

	/* A single character cannot form a byte */
	rc = base64url_decode(buffer, sizeof(buffer), &len, (const uint8_t *)"Zm9vY", 5);
	zassert_equal(rc, -EINVAL);
}

ZTEST(lib_base64, test_base64url_alphabet)
{
	unsigned char buffer[16];
	size_t len;
	int rc;

	/* 0xfb 0xff encodes to "-_8" in the URL alphabet, "+/8=" in the standard one */
	rc = base64url_decode(buffer, sizeof(buffer), &len, (const uint8_t *)"-_8", 3);
	zassert_equal(rc, 0);
	zassert_equal(len, 2);
	zassert_equal(buffer[0], 0xfb);
	zassert_equal(buffer[1], 0xff);

	/* Each decoder rejects the other alphabet */
	rc = base64url_decode(buffer, sizeof(buffer), &len, (const uint8_t *)"+/8=", 4);
	zassert_equal(rc, -EINVAL);
	rc = base64_decode(buffer, sizeof(buffer), &len, (const uint8_t *)"-_8=", 4);
	zassert_equal(rc, -EINVAL);
}

ZTEST(lib_base64, test_base64url_whitespace)
{
	static const char *const inputs[] = {
		"Zm9v\nYmFy", "Zm9v\r\nYmFy", "Zm9vYmFy\n", "Zm9vYmFy   ", " Zm9vYmFy", "Zm9v YmFy",
	};
	unsigned char buffer[16];
	size_t len;
	int rc;

	/* base64_decode() skips line breaks and trailing spaces */
	rc = base64_decode(buffer, sizeof(buffer), &len, (const uint8_t *)inputs[0],
			   strlen(inputs[0]));
	zassert_equal(rc, 0);
	zassert_equal(len, 6);
	zassert_mem_equal(buffer, "foobar", 6);

	/* base64url_decode() rejects them, with or without a destination buffer */
	for (size_t i = 0U; i < ARRAY_SIZE(inputs); i++) {
		rc = base64url_decode(buffer, sizeof(buffer), &len, (const uint8_t *)inputs[i],
				      strlen(inputs[i]));
		zassert_equal(rc, -EINVAL, "Input %zu", i);
		rc = base64url_decode(NULL, 0, &len, (const uint8_t *)inputs[i],
				      strlen(inputs[i]));
		zassert_equal(rc, -EINVAL, "Input %zu (size check)", i);
	}
}

ZTEST_SUITE(lib_base64, NULL, NULL, NULL, NULL, NULL);
