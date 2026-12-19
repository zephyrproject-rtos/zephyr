/*
 * Copyright The Zephyr Project Contributors
 * Copyright (c) 2026 Siemens AG
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>
LOG_MODULE_DECLARE(net_coap, CONFIG_COAP_LOG_LEVEL);

#include <errno.h>
#include <string.h>

#include <zephyr/net/coap.h>
#include <zephyr/net/coap_edhoc.h>
#include <zephyr/net/tls_credentials.h>
#include <zephyr/toolchain.h>

#include <mbedtls/pk.h>
#include <mbedtls/x509_crt.h>
#include <psa/crypto.h>
#include <zcbor_encode.h>

#include "coap_edhoc.h"

/* Cipher suites 2 and 3 use P-256. The static Diffie-Hellman keys are 32-byte
 * X-coordinates and the private scalar is 32 bytes.
 */
#define EDHOC_P256_COORD_LEN 32U

/* ID_CRED encoded as a COSE x5t thumbprint map: {34: [-15, h'<8 bytes>']}. */
#define COSE_HEADER_X5T       34
#define COSE_ALG_SHA_256_64   (-15)
#define EDHOC_X5T_HASH_LEN    8U
#define EDHOC_X5T_ID_CRED_LEN 14U

/* CRED_x is the DER certificate wrapped in a CBOR byte string. The header is
 * at most 3 bytes for certificates shorter than 64 KiB, so the certificate is
 * fetched behind that much space and wrapped in place.
 */
#define EDHOC_CRED_HDR_MAX_LEN 3U
#define EDHOC_CRED_MAX_LEN     (CONFIG_COAP_EDHOC_MAX_CERT_SIZE + EDHOC_CRED_HDR_MAX_LEN)

BUILD_ASSERT(CONFIG_COAP_EDHOC_MAX_CERT_SIZE < 65536, "CBOR header limited to 3 bytes");

/* A DER-encoded P-256 private key is 121 bytes as SEC1 and 138 bytes as
 * PKCS#8, both with the optional public key. Leave room for optional curve
 * parameters inside a PKCS#8 wrapped key.
 */
#define EDHOC_P256_PRIVKEY_DER_MAX_LEN 160U

/* Long-lived, service-owned storage for the converted credentials. References
 * handed to the uoscore-uedhoc backend point here, so it must outlive the
 * handshake.
 */
struct edhoc_sec_tag_store {
	uint8_t cred_r[EDHOC_CRED_MAX_LEN];
	size_t cred_r_len;
	uint8_t id_cred_r[EDHOC_X5T_ID_CRED_LEN];
	uint8_t g_r[EDHOC_P256_COORD_LEN];
	uint8_t r[EDHOC_P256_COORD_LEN];
	uint8_t cred_i[EDHOC_CRED_MAX_LEN];
	size_t cred_i_len;
	uint8_t id_cred_i[EDHOC_X5T_ID_CRED_LEN];
	uint8_t g_i[EDHOC_P256_COORD_LEN];
	bool valid;
};

static struct coap_edhoc_sec_tag_config sec_tag_config;
static bool sec_tag_config_set;
static struct edhoc_sec_tag_store sec_tag_store;

/* Export the static Diffie-Hellman public key (X-coordinate) of a P-256 key
 * and, for a key pair, its private scalar. The key is loaded into PSA as a
 * volatile key, which also checks that it is a valid P-256 key.
 */
static int pk_export_p256(const mbedtls_pk_context *pk, bool key_pair, uint8_t *x, uint8_t *d)
{
	psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
	mbedtls_svc_key_id_t key_id = MBEDTLS_SVC_KEY_ID_INIT;
	psa_key_type_t type = key_pair ? PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1)
				       : PSA_KEY_TYPE_ECC_PUBLIC_KEY(PSA_ECC_FAMILY_SECP_R1);
	/* Uncompressed point: 0x04 || X || Y. */
	uint8_t point[1U + 2U * EDHOC_P256_COORD_LEN];
	size_t len;
	int ret = -EINVAL;

	if (mbedtls_pk_get_psa_attributes(pk, key_pair ? PSA_KEY_USAGE_SIGN_HASH
						       : PSA_KEY_USAGE_VERIFY_HASH,
					  &attr) != 0 ||
	    psa_get_key_type(&attr) != type || psa_get_key_bits(&attr) != 256U) {
		LOG_ERR("EDHOC sec_tag: not a P-256 key");
		goto out;
	}

	if (key_pair) {
		psa_set_key_usage_flags(&attr, psa_get_key_usage_flags(&attr) |
						       PSA_KEY_USAGE_EXPORT);
	}

	if (mbedtls_pk_import_into_psa(pk, &attr, &key_id) != 0) {
		goto out;
	}

	if (psa_export_public_key(key_id, point, sizeof(point), &len) != PSA_SUCCESS ||
	    len != sizeof(point) || point[0] != 0x04U) {
		goto out;
	}
	memcpy(x, point + 1, EDHOC_P256_COORD_LEN);

	if (key_pair && (psa_export_key(key_id, d, EDHOC_P256_COORD_LEN, &len) != PSA_SUCCESS ||
			 len != EDHOC_P256_COORD_LEN)) {
		goto out;
	}

	ret = 0;

out:
	(void)psa_destroy_key(key_id);
	psa_reset_key_attributes(&attr);

	return ret;
}

/* Wrap the DER certificate stored at cred + EDHOC_CRED_HDR_MAX_LEN in a CBOR
 * byte string, in place, to form CRED_x. zcbor moves the string behind the
 * header it writes.
 */
static int cred_wrap(uint8_t *cred, size_t der_len, size_t *cred_len)
{
	ZCBOR_STATE_E(zs, 0, cred, EDHOC_CRED_MAX_LEN, 1);

	if (!zcbor_bstr_encode_ptr(zs, (const char *)cred + EDHOC_CRED_HDR_MAX_LEN, der_len)) {
		return -EINVAL;
	}

	*cred_len = (size_t)(zs->payload - cred);

	return 0;
}

/* Build ID_CRED_x as the COSE x5t thumbprint {34: [-15, h'<SHA-256/64>']}. */
static int id_cred_x5t(const uint8_t *der, size_t der_len, uint8_t *out)
{
	uint8_t digest[32];
	size_t digest_len;
	psa_status_t status;

	status = psa_hash_compute(PSA_ALG_SHA_256, der, der_len, digest, sizeof(digest),
				  &digest_len);
	if (status != PSA_SUCCESS || digest_len < EDHOC_X5T_HASH_LEN) {
		return -EIO;
	}

	ZCBOR_STATE_E(zs, 2, out, EDHOC_X5T_ID_CRED_LEN, 1);

	if (!zcbor_map_start_encode(zs, 1) || !zcbor_uint32_put(zs, COSE_HEADER_X5T) ||
	    !zcbor_list_start_encode(zs, 2) || !zcbor_int32_put(zs, COSE_ALG_SHA_256_64) ||
	    !zcbor_bstr_encode_ptr(zs, (const char *)digest, EDHOC_X5T_HASH_LEN) ||
	    !zcbor_list_end_encode(zs, 2) || !zcbor_map_end_encode(zs, 1) ||
	    zs->payload != out + EDHOC_X5T_ID_CRED_LEN) {
		return -EINVAL;
	}

	return 0;
}

/* Fetch a credential blob using a two-pass size query then retrieval. */
static int fetch_cred(sec_tag_t tag, enum tls_credential_type type, uint8_t *buf, size_t cap,
		      size_t *len)
{
	size_t need = 0U;
	int ret;

	ret = tls_credential_get(tag, type, NULL, &need);
	if (ret == -ENOENT) {
		return -ENOENT;
	}
	/* A nonempty credential reports its size with -EFBIG for a zero-size buffer. */
	if (ret != -EFBIG || need == 0U) {
		LOG_ERR("EDHOC sec_tag: bad credential (tag %d type %d ret %d)", tag, (int)type,
			ret);
		return -EINVAL;
	}
	if (need > cap) {
		LOG_ERR("EDHOC sec_tag: credential too large (%zu > %zu)", need, cap);
		return -EFBIG;
	}

	*len = cap;
	ret = tls_credential_get(tag, type, buf, len);
	if (ret < 0) {
		return ret;
	}

	return 0;
}

/* Convert one certificate into the CRED, ID_CRED and static DH public key. */
static int convert_cert(sec_tag_t tag, enum tls_credential_type type, uint8_t *cred,
			size_t *cred_len, uint8_t *id_cred, uint8_t *g)
{
	uint8_t *der = cred + EDHOC_CRED_HDR_MAX_LEN;
	mbedtls_x509_crt crt;
	size_t der_len;
	int ret;

	/* Fetch the certificate behind the space reserved for the CBOR header,
	 * so that it is wrapped in place without a separate DER buffer.
	 */
	ret = fetch_cred(tag, type, der, CONFIG_COAP_EDHOC_MAX_CERT_SIZE, &der_len);
	if (ret < 0) {
		return ret;
	}

	mbedtls_x509_crt_init(&crt);
	ret = mbedtls_x509_crt_parse_der_nocopy(&crt, der, der_len);
	if (ret != 0) {
		LOG_ERR("EDHOC sec_tag: invalid certificate (%d)", ret);
		ret = -EINVAL;
	} else {
		ret = pk_export_p256(&crt.pk, false, g, NULL);
	}
	mbedtls_x509_crt_free(&crt);
	if (ret < 0) {
		return ret;
	}

	ret = id_cred_x5t(der, der_len, id_cred);
	if (ret < 0) {
		return ret;
	}

	return cred_wrap(cred, der_len, cred_len);
}

/* Fetch the responder private key and extract its scalar R. The key must
 * belong to the responder certificate, whose public key is G_R.
 */
static int convert_privkey(sec_tag_t tag, const uint8_t *g_r, uint8_t *r)
{
	uint8_t der[EDHOC_P256_PRIVKEY_DER_MAX_LEN];
	uint8_t g[EDHOC_P256_COORD_LEN];
	mbedtls_pk_context pk;
	size_t der_len;
	int ret;

	ret = fetch_cred(tag, TLS_CREDENTIAL_PRIVATE_KEY, der, sizeof(der), &der_len);
	if (ret < 0) {
		return ret;
	}

	mbedtls_pk_init(&pk);
	ret = mbedtls_pk_parse_key(&pk, der, der_len, NULL, 0);
	(void)memset(der, 0, sizeof(der));
	if (ret != 0) {
		LOG_ERR("EDHOC sec_tag: invalid private key (%d)", ret);
		ret = -EINVAL;
	} else {
		ret = pk_export_p256(&pk, true, g, r);
	}
	mbedtls_pk_free(&pk);
	if (ret < 0) {
		return ret;
	}

	if (memcmp(g, g_r, sizeof(g)) != 0) {
		LOG_ERR("EDHOC sec_tag: private key does not match the certificate");
		(void)memset(r, 0, EDHOC_P256_COORD_LEN);
		return -EINVAL;
	}

	return 0;
}

/* Fetch and convert all sec_tag material into the long-lived store. */
static int sec_tag_convert(struct edhoc_sec_tag_store *store)
{
	int ret;

	if (psa_crypto_init() != PSA_SUCCESS) {
		return -EIO;
	}

	/* Responder certificate: CRED_R, ID_CRED_R and G_R. */
	ret = convert_cert(sec_tag_config.responder_sec_tag, TLS_CREDENTIAL_PUBLIC_CERTIFICATE,
			   store->cred_r, &store->cred_r_len, store->id_cred_r, store->g_r);
	if (ret < 0) {
		return ret;
	}

	/* Responder private key: R. */
	ret = convert_privkey(sec_tag_config.responder_sec_tag, store->g_r, store->r);
	if (ret < 0) {
		return ret;
	}

	/* Trusted initiator certificate: CRED_I, ID_CRED_I and G_I. Accept the
	 * peer material from a CA slot first, then a public certificate slot.
	 */
	ret = convert_cert(sec_tag_config.initiator_sec_tag, TLS_CREDENTIAL_CA_CERTIFICATE,
			   store->cred_i, &store->cred_i_len, store->id_cred_i, store->g_i);
	if (ret == -ENOENT) {
		ret = convert_cert(sec_tag_config.initiator_sec_tag,
				   TLS_CREDENTIAL_PUBLIC_CERTIFICATE, store->cred_i,
				   &store->cred_i_len, store->id_cred_i, store->g_i);
	}
	if (ret < 0) {
		return ret;
	}

	store->valid = true;

	return 0;
}

static void sec_tag_populate(const struct edhoc_sec_tag_store *store,
			     struct coap_edhoc_credentials *creds)
{
	creds->id_cred_r = store->id_cred_r;
	creds->id_cred_r_len = sizeof(store->id_cred_r);
	creds->cred_r = store->cred_r;
	creds->cred_r_len = store->cred_r_len;
	creds->g_r = store->g_r;
	creds->g_r_len = sizeof(store->g_r);
	creds->r = store->r;
	creds->r_len = sizeof(store->r);

	creds->id_cred_i = store->id_cred_i;
	creds->id_cred_i_len = sizeof(store->id_cred_i);
	creds->cred_i = store->cred_i;
	creds->cred_i_len = store->cred_i_len;
	creds->g_i = store->g_i;
	creds->g_i_len = sizeof(store->g_i);
}

static int sec_tag_load(struct coap_edhoc_credentials *creds)
{
	int ret;

	if (!sec_tag_store.valid) {
		ret = sec_tag_convert(&sec_tag_store);
		if (ret < 0) {
			return ret;
		}
	}

	sec_tag_populate(&sec_tag_store, creds);

	return 0;
}

int coap_edhoc_set_sec_tag_config(const struct coap_edhoc_sec_tag_config *config)
{
	if (config == NULL) {
		sec_tag_config_set = false;
	} else {
		sec_tag_config = *config;
		sec_tag_config_set = true;
	}

	/* Force a re-conversion on the next handshake. */
	(void)memset(&sec_tag_store, 0, sizeof(sec_tag_store));

	return 0;
}

int coap_edhoc_acquire_credentials(struct coap_edhoc_credentials *creds)
{
	if (creds == NULL) {
		return -EINVAL;
	}

	if (!sec_tag_config_set) {
		LOG_WRN("EDHOC credentials not available (no sec_tag configured)");
		return -ENOENT;
	}

	return sec_tag_load(creds);
}

int coap_edhoc_encode_error(int err_code, const char *diag_msg,
			    uint8_t *out_buf, size_t *inout_len)
{
	if (out_buf == NULL || inout_len == NULL || diag_msg == NULL) {
		return -EINVAL;
	}

	ZCBOR_STATE_E(zs, 0, out_buf, *inout_len, 2);

	if (!zcbor_int32_put(zs, err_code) ||
	    !zcbor_tstr_encode_ptr(zs, diag_msg, strlen(diag_msg))) {
		return -ENOMEM;
	}

	*inout_len = (size_t)(zs->payload - out_buf);

	return 0;
}
