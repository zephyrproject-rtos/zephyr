/*
 * RFC 7519 Json Web Tokens
 *
 * Copyright (C) 2018, Linaro, Ltd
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
 */

#include <zephyr/types.h>
#include <stdbool.h>
#include <zephyr/ztest.h>
#include <zephyr/data/json.h>
#include <zephyr/data/jwt.h>
#include <zephyr/sys/base64.h>
#include <psa/crypto.h>
#include <string.h>
#include <errno.h>

#include "jwt.h"

extern unsigned char jwt_test_private_der[];
extern unsigned int jwt_test_private_der_len;

ZTEST(jwt_tests, test_jwt)
{
	/*
	 * TODO: This length should be computable, based on the length
	 * of the audience string.
	 */
	char buf[460];
	struct jwt_builder build;
	int res;

	res = jwt_init_builder(&build, buf, sizeof(buf));

	zassert_equal(res, 0, "Setting up jwt");

	res = jwt_add_payload(&build, 1530312026, 1530308426,
			      "iot-work-199419");
	zassert_equal(res, 0, "Adding payload");

	res = jwt_sign(&build, jwt_test_private_der, jwt_test_private_der_len);
	zassert_equal(res, 0, "Signing payload");

	zassert_equal(build.overflowed, false, "Not overflow");

	printk("JWT:\n%s\n", buf);
	printk("len: %zd\n", strlen(buf));
}

static void check_payload(const char *token, const char *expected_json)
{
	char decoded[128];
	const char *start = strchr(token, '.') + 1;
	const char *end = strchr(start, '.');
	size_t len = end - start;
	char b64[128];
	size_t olen;

	zassert_true(len + 4 <= sizeof(b64), "payload too long");
	memcpy(b64, start, len);
	b64[len] = '\0';
	for (size_t i = 0; i < len; i++) {
		b64[i] = (b64[i] == '-') ? '+' : (b64[i] == '_') ? '/' : b64[i];
	}
	/* Base64URL carries no padding; add it for the decoder. */
	while ((len % 4) != 0) {
		b64[len] = '=';
		len++;
	}
	b64[len] = '\0';
	zassert_equal(base64_decode(decoded, sizeof(decoded) - 1, &olen, b64, len), 0);
	decoded[olen] = '\0';
	zassert_str_equal(decoded, expected_json);
}

ZTEST(jwt_tests, test_jwt_claims_sub_only)
{
	char buf[460];
	struct jwt_builder build;
	const struct jwt_claims claims = {
		.subject = "dev-1",
		.expiration_time = 100,
		.flags = JWT_CLAIM_EXP,
	};

	zassert_equal(jwt_init_builder(&build, buf, sizeof(buf)), 0);
	zassert_equal(jwt_add_payload_claims(&build, &claims), 0);
	zassert_equal(jwt_sign(&build, jwt_test_private_der, jwt_test_private_der_len), 0);
	check_payload(buf, "{\"exp\":100,\"sub\":\"dev-1\"}");
}

ZTEST(jwt_tests, test_jwt_payload_overflow)
{
	char buf[50];
	struct jwt_builder build;
	const struct jwt_claims claims = {
		.subject = "dev-1",
		.expiration_time = 100,
		.flags = JWT_CLAIM_EXP,
	};

	zassert_equal(jwt_init_builder(&build, buf, sizeof(buf)), 0);
	zassert_equal(jwt_add_payload_claims(&build, &claims), -ENOMEM);
}

ZTEST(jwt_tests, test_jwt_sign_psa_key)
{
	char buf[460];
	struct jwt_builder build;
	psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
	psa_key_id_t key_id;
	unsigned char small_sig[1];
	const struct jwt_claims claims = {.audience = "a", .issued_at = 5, .flags = JWT_CLAIM_IAT};

#if defined(CONFIG_JWT_SIGN_ECDSA_PSA)
	psa_set_key_type(&attr, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1));
	psa_set_key_algorithm(&attr, PSA_ALG_ECDSA(PSA_ALG_SHA_256));
#else
	psa_set_key_type(&attr, PSA_KEY_TYPE_RSA_KEY_PAIR);
	psa_set_key_algorithm(&attr, PSA_ALG_RSA_PKCS1V15_SIGN(PSA_ALG_SHA_256));
#endif
	psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_SIGN_MESSAGE);
	zassert_equal(psa_import_key(&attr, jwt_test_private_der, jwt_test_private_der_len,
				     &key_id), PSA_SUCCESS);

	zassert_equal(jwt_init_builder(&build, buf, sizeof(buf)), 0);
	zassert_equal(jwt_add_payload_claims(&build, &claims), 0);
	zassert_equal(jwt_sign_key_id_impl(&build, key_id, small_sig, sizeof(small_sig)), -ENOBUFS);
	zassert_equal(jwt_sign_psa_key(&build, key_id), 0);
	check_payload(buf, "{\"aud\":\"a\",\"iat\":5}");
#if defined(CONFIG_JWT_SIGN_ECDSA_PSA)
	zassert_equal(strlen(strrchr(buf, '.') + 1), 86);
#else
	zassert_equal(strlen(strrchr(buf, '.') + 1), 342);
#endif

	zassert_equal(jwt_init_builder(&build, buf, 80), 0);
	zassert_equal(jwt_add_payload_claims(&build, &claims), 0);
	zassert_equal(jwt_sign_psa_key(&build, key_id), -ENOMEM);
	zassert_true(build.overflowed);

	/* The key must still exist after signing. */
	zassert_equal(psa_destroy_key(key_id), PSA_SUCCESS);

	zassert_equal(jwt_init_builder(&build, buf, sizeof(buf)), 0);
	zassert_equal(jwt_add_payload_claims(&build, &claims), 0);
	zassert_equal(jwt_sign_psa_key(&build, key_id), -ENOENT);

	psa_set_key_usage_flags(&attr, 0);
	zassert_equal(psa_import_key(&attr, jwt_test_private_der, jwt_test_private_der_len,
				     &key_id), PSA_SUCCESS);
	zassert_equal(jwt_sign_psa_key(&build, key_id), -EACCES);
	zassert_equal(psa_destroy_key(key_id), PSA_SUCCESS);
	psa_reset_key_attributes(&attr);
}

static void check_unsupported_key(psa_key_type_t type, size_t bits, bool test_import)
{
	char buf[460];
	unsigned char key[1024];
	size_t key_len;
	struct jwt_builder build;
	psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
	psa_key_id_t key_id;
	char *end;

	psa_set_key_type(&attr, type);
	psa_set_key_bits(&attr, bits);
#if defined(CONFIG_JWT_SIGN_ECDSA_PSA)
	psa_set_key_algorithm(&attr, PSA_ALG_ECDSA(PSA_ALG_SHA_256));
#else
	psa_set_key_algorithm(&attr, PSA_ALG_RSA_PKCS1V15_SIGN(PSA_ALG_SHA_256));
#endif
	psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_SIGN_MESSAGE | PSA_KEY_USAGE_EXPORT);
	zassert_equal(psa_generate_key(&attr, &key_id), PSA_SUCCESS);
	psa_reset_key_attributes(&attr);

	zassert_equal(jwt_init_builder(&build, buf, sizeof(buf)), 0);
	zassert_equal(jwt_add_payload(&build, 1, 0, "a"), 0);
	end = build.buf;
	zassert_equal(jwt_sign_psa_key(&build, key_id), -EINVAL);
	zassert_equal(build.buf, end);

	if (test_import) {
		zassert_equal(psa_export_key(key_id, key, sizeof(key), &key_len), PSA_SUCCESS);
	}
	zassert_equal(psa_destroy_key(key_id), PSA_SUCCESS);

	if (test_import) {
		zassert_equal(jwt_sign(&build, key, key_len), -EINVAL);
		zassert_equal(build.buf, end);
	}
}

ZTEST(jwt_tests, test_jwt_rejects_unsupported_keys)
{
#if defined(CONFIG_JWT_SIGN_ECDSA_PSA)
	check_unsupported_key(PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1), 384, true);
	check_unsupported_key(PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_K1), 256, false);
#else
	check_unsupported_key(PSA_KEY_TYPE_RSA_KEY_PAIR, 1024, true);
#endif
}

ZTEST_SUITE(jwt_tests, NULL, NULL, NULL, NULL, NULL);
