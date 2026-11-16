/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/* Tests of the LTKs and IRKs, which are only held by PSA keys */

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/bluetooth/addr.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/psa/key_ids.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include <psa/crypto.h>

#include <host/hci_core.h>
#include <host/id.h>
#include <host/keys.h>
#include <host/keys_psa.h>
#include <host/settings.h>

#define LTK_FILL 0x11
#define IRK_FILL 0x22

/* A bit that is not a defined enum bt_keys_type value. */
#define UNSUPPORTED_KEY_TYPE ((enum bt_keys_type)BIT(15))

static const bt_addr_le_t peer_a = {.type = BT_ADDR_LE_PUBLIC,
				    .a.val = {0xa0, 0xa1, 0xa2, 0xa3, 0xa4, 0xa5}};
static const bt_addr_le_t peer_b = {.type = BT_ADDR_LE_PUBLIC,
				    .a.val = {0xb0, 0xb1, 0xb2, 0xb3, 0xb4, 0xb5}};

/* Sample data for the random address hash function ah, from the Bluetooth Core
 * Specification, Vol 3, Part H, Appendix D.7, least significant octet first.
 */
static const uint8_t spec_irk[BT_KEYS_PSA_KEY_SIZE] = {
	0x9b, 0x7d, 0x39, 0x0a, 0xa6, 0x10, 0x10, 0x34,
	0x05, 0xad, 0xc8, 0x57, 0xa3, 0x34, 0x02, 0xec,
};

static const bt_addr_t spec_rpa = {{0xaa, 0xfb, 0x0d, 0x94, 0x81, 0x70}};

static void *psa_setup(void)
{
	int err = settings_subsys_init();

	zassert_true(err == 0 || err == -EALREADY, "settings_subsys_init() failed (%d)", err);

	/* bt_enable() does this, but the suite must also pass when run alone */
	zassert_ok(bt_keys_psa_init());

	return NULL;
}

static void forget_peer(const bt_addr_le_t *peer)
{
	struct bt_keys *keys = bt_keys_find_addr(BT_ID_DEFAULT, peer);
	char name[BT_SETTINGS_KEY_MAX];

	if (keys != NULL) {
		bt_keys_clear(keys);
	}

	/* Also remove what a test left in the storage after bt_keys_reset() */
	zassert_ok(bt_settings_encode_key(name, sizeof(name), "keys", peer, NULL));
	zassert_ok(settings_delete(name));
}

static void psa_before(void *fixture)
{
	ARG_UNUSED(fixture);

	bt_keys_reset();
}

static void psa_after(void *fixture)
{
	ARG_UNUSED(fixture);

	forget_peer(&peer_a);
	forget_peer(&peer_b);
	bt_keys_reset();
}

ZTEST_SUITE(bt_keys_psa, NULL, psa_setup, psa_before, psa_after, NULL);

static void import_val(struct bt_keys *keys, enum bt_keys_type type, uint8_t fill)
{
	uint8_t val[BT_KEYS_PSA_KEY_SIZE];

	(void)memset(val, fill, sizeof(val));
	zassert_ok(bt_keys_val_import(keys, type, val), "Failed to import key type 0x%04x", type);
}

/* Create the keys of a pairing with an LTK and an IRK of known values, in volatile PSA keys. */
static struct bt_keys *create_keys(const bt_addr_le_t *peer, uint8_t ltk_fill, uint8_t irk_fill)
{
	struct bt_keys *keys = bt_keys_get_type(BT_KEYS_LTK_P256, BT_ID_DEFAULT, peer);

	zassert_not_null(keys, "No room for the keys");
	import_val(keys, BT_KEYS_LTK_P256, ltk_fill);
	keys->enc_size = BT_KEYS_PSA_KEY_SIZE;

	keys = bt_keys_get_type(BT_KEYS_IRK, BT_ID_DEFAULT, peer);
	zassert_not_null(keys, "No room for the keys");
	import_val(keys, BT_KEYS_IRK, irk_fill);

	return keys;
}

/* Create and store a bond with an LTK and an IRK of known values. */
static struct bt_keys *store_bond(const bt_addr_le_t *peer, uint8_t ltk_fill, uint8_t irk_fill)
{
	struct bt_keys *keys = create_keys(peer, ltk_fill, irk_fill);

	zassert_ok(bt_keys_store(keys), "Failed to store the keys");

	return keys;
}

static void load_bond(const bt_addr_le_t *peer)
{
	char name[BT_SETTINGS_KEY_MAX];

	zassert_ok(bt_settings_encode_key(name, sizeof(name), "keys", peer, NULL));
	zassert_ok(settings_load_subtree(name));
}

struct stored_record {
	struct bt_keys keys;
	size_t len;
};

static int record_cb(const char *key, size_t len, settings_read_cb read_cb, void *cb_arg,
		     void *param)
{
	struct stored_record *rec = param;
	const size_t read_len = MIN(len, BT_KEYS_STORAGE_LEN);
	const ssize_t read = read_cb(cb_arg, rec->keys.storage_start, read_len);

	rec->len = len;

	return (read < 0) ? read : 0;
}

static void read_record(const bt_addr_le_t *peer, struct stored_record *rec)
{
	char name[BT_SETTINGS_KEY_MAX];

	(void)memset(rec, 0, sizeof(*rec));
	zassert_ok(bt_settings_encode_key(name, sizeof(name), "keys", peer, NULL));
	zassert_ok(settings_load_subtree_direct(name, record_cb, rec));
}

/* Whether `len` bytes at `data` contain a key whose bytes all equal `fill` */
static bool has_key_bytes(const void *data, size_t len, uint8_t fill)
{
	uint8_t key[BT_KEYS_PSA_KEY_SIZE];
	const uint8_t *bytes = data;

	(void)memset(key, fill, sizeof(key));

	for (size_t i = 0; (i + sizeof(key)) <= len; i++) {
		if (memcmp(&bytes[i], key, sizeof(key)) == 0) {
			return true;
		}
	}

	return false;
}

static void zassert_key_value(psa_key_id_t id, uint8_t fill)
{
	uint8_t expected[BT_KEYS_PSA_KEY_SIZE];
	uint8_t key[BT_KEYS_PSA_KEY_SIZE];

	(void)memset(expected, fill, sizeof(expected));

	zassert_ok(bt_keys_psa_get(id, key), "Failed to read the PSA key 0x%08x", id);
	zassert_mem_equal(key, expected, sizeof(key), "The PSA key 0x%08x has a wrong value", id);
}

static void zassert_secrets(struct bt_keys *keys, uint8_t ltk_fill, uint8_t irk_fill)
{
	uint8_t expected[BT_KEYS_PSA_KEY_SIZE];
	uint8_t val[BT_KEYS_PSA_KEY_SIZE];

	zassert_not_null(keys);

	(void)memset(expected, ltk_fill, sizeof(expected));
	zassert_ok(bt_keys_val_export(keys, BT_KEYS_LTK_P256, val), "Failed to export the LTK");
	zassert_mem_equal(val, expected, sizeof(val), "Wrong LTK");

	(void)memset(expected, irk_fill, sizeof(expected));
	zassert_ok(bt_keys_val_export(keys, BT_KEYS_IRK, val), "Failed to export the IRK");
	zassert_mem_equal(val, expected, sizeof(val), "Wrong IRK");
}

static void zassert_key_missing(psa_key_id_t id)
{
	uint8_t key[BT_KEYS_PSA_KEY_SIZE];

	zassert_not_equal(id, PSA_KEY_ID_NULL);
	zassert_equal(bt_keys_psa_get(id, key), -ENOENT, "The PSA key 0x%08x exists", id);
}

static void zassert_volatile_key(psa_key_id_t id, uint8_t fill)
{
	zassert_not_equal(id, PSA_KEY_ID_NULL, "No PSA key");
	zassert_false(bt_keys_psa_is_persistent(id), "The PSA key 0x%08x is persistent", id);
	zassert_key_value(id, fill);
}

static void zassert_volatile_key_missing(psa_key_id_t id)
{
	psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
	psa_status_t status;

	zassert_not_equal(id, PSA_KEY_ID_NULL);
	zassert_false(bt_keys_psa_is_persistent(id));

	status = psa_get_key_attributes(id, &attr);
	psa_reset_key_attributes(&attr);

	zassert_true((status == PSA_ERROR_INVALID_HANDLE) || (status == PSA_ERROR_DOES_NOT_EXIST),
		     "The PSA key 0x%08x exists (status %d)", id, status);
}

/* The keys structure in RAM has the IDs of the PSA keys and no secrets. */
ZTEST(bt_keys_psa, test_keys_have_no_secrets)
{
	const struct bt_keys *keys = create_keys(&peer_a, LTK_FILL, IRK_FILL);

	zassert_false(has_key_bytes(keys, sizeof(*keys), LTK_FILL), "The LTK is in RAM");
	zassert_false(has_key_bytes(keys, sizeof(*keys), IRK_FILL), "The IRK is in RAM");
	zassert_not_equal(keys->ltk_psa_id, PSA_KEY_ID_NULL);
	zassert_not_equal(keys->irk_psa_id, PSA_KEY_ID_NULL);
}

/* The settings record has the IDs of the PSA keys and no secrets. */
ZTEST(bt_keys_psa, test_record_has_no_secrets)
{
	struct stored_record rec;

	(void)store_bond(&peer_a, LTK_FILL, IRK_FILL);
	read_record(&peer_a, &rec);

	zassert_equal(rec.len, BT_KEYS_STORAGE_LEN, "Record length %zu", rec.len);
	zassert_false(has_key_bytes(rec.keys.storage_start, rec.len, LTK_FILL), "LTK stored");
	zassert_false(has_key_bytes(rec.keys.storage_start, rec.len, IRK_FILL), "IRK stored");
	zassert_true(bt_keys_psa_is_persistent(rec.keys.ltk_psa_id));
	zassert_true(bt_keys_psa_is_persistent(rec.keys.irk_psa_id));
	zassert_not_equal(rec.keys.ltk_psa_id, rec.keys.irk_psa_id);
}

/* The secrets are available from the PSA keys after the key pool is lost. */
ZTEST(bt_keys_psa, test_load_restores_secrets)
{
	struct bt_keys *keys;
	psa_key_id_t ltk_id;
	psa_key_id_t irk_id;

	keys = store_bond(&peer_a, LTK_FILL, IRK_FILL);
	ltk_id = keys->ltk_psa_id;
	irk_id = keys->irk_psa_id;

	bt_keys_reset();
	zassert_is_null(bt_keys_find_addr(BT_ID_DEFAULT, &peer_a));

	load_bond(&peer_a);

	keys = bt_keys_find(BT_KEYS_LTK_P256 | BT_KEYS_IRK, BT_ID_DEFAULT, &peer_a);
	zassert_not_null(keys, "The bond was not restored");
	zassert_secrets(keys, LTK_FILL, IRK_FILL);
	zassert_equal(keys->ltk_psa_id, ltk_id);
	zassert_equal(keys->irk_psa_id, irk_id);
}

/* A stored secret keeps its PSA key. A new value replaces the PSA key, which is persistent again
 * once stored.
 */
ZTEST(bt_keys_psa, test_changed_secret_replaces_psa_key)
{
	struct bt_keys *keys = store_bond(&peer_a, LTK_FILL, IRK_FILL);
	const psa_key_id_t ltk_id = keys->ltk_psa_id;
	const psa_key_id_t irk_id = keys->irk_psa_id;

	zassert_ok(bt_keys_store(keys));
	zassert_equal(keys->ltk_psa_id, ltk_id, "The unchanged LTK got a new PSA key");
	zassert_equal(keys->irk_psa_id, irk_id, "The unchanged IRK got a new PSA key");

	import_val(keys, BT_KEYS_IRK, IRK_FILL + 1);
	zassert_volatile_key(keys->irk_psa_id, IRK_FILL + 1);
	zassert_key_missing(irk_id);

	zassert_ok(bt_keys_store(keys));

	zassert_equal(keys->ltk_psa_id, ltk_id, "The unchanged LTK got a new PSA key");
	zassert_true(bt_keys_psa_is_persistent(keys->irk_psa_id), "The new IRK is not persistent");
	zassert_key_value(keys->irk_psa_id, IRK_FILL + 1);
}

/* A secret that is no longer there loses its PSA key. */
ZTEST(bt_keys_psa, test_removed_secret_destroys_psa_key)
{
	struct bt_keys *keys = store_bond(&peer_a, LTK_FILL, IRK_FILL);
	const psa_key_id_t irk_id = keys->irk_psa_id;

	keys->keys &= ~BT_KEYS_IRK;
	zassert_ok(bt_keys_store(keys));

	zassert_equal(keys->irk_psa_id, PSA_KEY_ID_NULL);
	zassert_key_missing(irk_id);
	zassert_not_equal(keys->ltk_psa_id, PSA_KEY_ID_NULL);
}

/* Removing a bond destroys its PSA keys. */
ZTEST(bt_keys_psa, test_clear_destroys_psa_keys)
{
	struct bt_keys *keys = store_bond(&peer_a, LTK_FILL, IRK_FILL);
	const psa_key_id_t ltk_id = keys->ltk_psa_id;
	const psa_key_id_t irk_id = keys->irk_psa_id;

	bt_keys_clear(keys);

	zassert_key_missing(ltk_id);
	zassert_key_missing(irk_id);
	zassert_is_null(bt_keys_find_addr(BT_ID_DEFAULT, &peer_a));
}

/* A bond whose PSA key is gone is dropped, and so are its other PSA keys. */
ZTEST(bt_keys_psa, test_load_drops_bond_with_missing_psa_key)
{
	struct bt_keys *keys = store_bond(&peer_a, LTK_FILL, IRK_FILL);
	const psa_key_id_t ltk_id = keys->ltk_psa_id;
	const psa_key_id_t irk_id = keys->irk_psa_id;

	bt_keys_psa_del(irk_id);
	bt_keys_reset();

	load_bond(&peer_a);

	zassert_is_null(bt_keys_find_addr(BT_ID_DEFAULT, &peer_a), "The bond was restored");
	zassert_key_missing(ltk_id);
}

/* A stored PSA key ID outside of the range of the host is not used. */
ZTEST(bt_keys_psa, test_load_rejects_foreign_psa_key_id)
{
	struct stored_record rec;
	char name[BT_SETTINGS_KEY_MAX];

	(void)store_bond(&peer_a, LTK_FILL, IRK_FILL);
	read_record(&peer_a, &rec);
	bt_keys_reset();

	rec.keys.irk_psa_id = 1;
	zassert_ok(bt_settings_encode_key(name, sizeof(name), "keys", &peer_a, NULL));
	zassert_ok(settings_save_one(name, rec.keys.storage_start, BT_KEYS_STORAGE_LEN));

	load_bond(&peer_a);

	zassert_is_null(bt_keys_find_addr(BT_ID_DEFAULT, &peer_a), "The bond was restored");
}

/* The PSA key IDs that are in use after a reset and a load are not handed out again. */
ZTEST(bt_keys_psa, test_load_reserves_psa_key_ids)
{
	const struct bt_keys *keys = store_bond(&peer_a, LTK_FILL, IRK_FILL);
	const struct bt_keys *keys_b;
	const psa_key_id_t ltk_id = keys->ltk_psa_id;
	const psa_key_id_t irk_id = keys->irk_psa_id;

	bt_keys_reset();
	load_bond(&peer_a);

	keys_b = store_bond(&peer_b, LTK_FILL + 1, IRK_FILL + 1);

	zassert_not_equal(keys_b->ltk_psa_id, ltk_id);
	zassert_not_equal(keys_b->ltk_psa_id, irk_id);
	zassert_not_equal(keys_b->irk_psa_id, ltk_id);
	zassert_not_equal(keys_b->irk_psa_id, irk_id);

	zassert_secrets(bt_keys_find(BT_KEYS_LTK_P256 | BT_KEYS_IRK, BT_ID_DEFAULT, &peer_a),
			LTK_FILL, IRK_FILL);
	bt_keys_reset();
	load_bond(&peer_a);
	load_bond(&peer_b);
	zassert_secrets(bt_keys_find_addr(BT_ID_DEFAULT, &peer_a), LTK_FILL, IRK_FILL);
	zassert_secrets(bt_keys_find_addr(BT_ID_DEFAULT, &peer_b), LTK_FILL + 1, IRK_FILL + 1);
}

/* A PSA key that is left over, which the host does not reference, is replaced. */
ZTEST(bt_keys_psa, test_put_replaces_leftover_psa_key)
{
	uint8_t key[BT_KEYS_PSA_KEY_SIZE];
	psa_key_id_t leftover;
	psa_key_id_t id;

	(void)memset(key, LTK_FILL, sizeof(key));
	zassert_ok(bt_keys_psa_put(key, BT_KEYS_PSA_LTK, true, &leftover));

	/* Forgetting the IDs in use makes the next put pick the same ID */
	bt_keys_psa_reset();
	(void)memset(key, LTK_FILL + 1, sizeof(key));
	zassert_ok(bt_keys_psa_put(key, BT_KEYS_PSA_LTK, true, &id));
	zassert_equal(id, leftover, "The ID was not reused");
	zassert_key_value(id, LTK_FILL + 1);

	bt_keys_psa_del(id);
	zassert_key_missing(id);
}

/* The keys of a pairing are in volatile PSA keys before they are stored, if ever. */
ZTEST(bt_keys_psa, test_import_creates_volatile_keys)
{
	struct bt_keys *keys = create_keys(&peer_a, LTK_FILL, IRK_FILL);

	zassert_volatile_key(keys->ltk_psa_id, LTK_FILL);
	zassert_volatile_key(keys->irk_psa_id, IRK_FILL);
	zassert_not_equal(keys->ltk_psa_id, keys->irk_psa_id);
#if !defined(CONFIG_BT_SMP_SC_PAIR_ONLY)
	zassert_equal(keys->periph_ltk_psa_id, PSA_KEY_ID_NULL, "A missing key got a PSA key");
#endif /* !CONFIG_BT_SMP_SC_PAIR_ONLY */
	zassert_secrets(keys, LTK_FILL, IRK_FILL);
}

/* A new value of a key gets a new volatile PSA key, the old one is destroyed. */
ZTEST(bt_keys_psa, test_import_replaces_volatile_key)
{
	struct bt_keys *keys = create_keys(&peer_a, LTK_FILL, IRK_FILL);
	const psa_key_id_t ltk_id = keys->ltk_psa_id;
	const psa_key_id_t irk_id = keys->irk_psa_id;

	import_val(keys, BT_KEYS_IRK, IRK_FILL + 1);

	zassert_equal(keys->ltk_psa_id, ltk_id, "The unchanged LTK got a new PSA key");
	zassert_volatile_key(keys->irk_psa_id, IRK_FILL + 1);
	zassert_volatile_key_missing(irk_id);
}

/* A key without a value, or without a PSA key, is not exported. */
ZTEST(bt_keys_psa, test_export_missing_key)
{
	struct bt_keys *keys = create_keys(&peer_a, LTK_FILL, IRK_FILL);
	uint8_t val[BT_KEYS_PSA_KEY_SIZE];
	static const uint8_t zeros[BT_KEYS_PSA_KEY_SIZE];

	(void)memset(val, 0xff, sizeof(val));
	zassert_equal(bt_keys_val_export(keys, UNSUPPORTED_KEY_TYPE, val), -EINVAL);
	zassert_mem_equal(val, zeros, sizeof(val), "The buffer was not cleared");

#if !defined(CONFIG_BT_SMP_SC_PAIR_ONLY)
	(void)memset(val, 0xff, sizeof(val));
	zassert_equal(bt_keys_val_export(keys, BT_KEYS_PERIPH_LTK, val), -ENOENT);
	zassert_mem_equal(val, zeros, sizeof(val), "The buffer was not cleared");
#endif /* !CONFIG_BT_SMP_SC_PAIR_ONLY */
}

/* Storing the keys moves them from the volatile PSA keys to persistent ones. */
ZTEST(bt_keys_psa, test_store_replaces_volatile_keys)
{
	struct bt_keys *keys = create_keys(&peer_a, LTK_FILL, IRK_FILL);
	const psa_key_id_t ltk_id = keys->ltk_psa_id;
	const psa_key_id_t irk_id = keys->irk_psa_id;
	struct stored_record rec;

	zassert_ok(bt_keys_store(keys));

	zassert_true(bt_keys_psa_is_persistent(keys->ltk_psa_id), "The LTK is not persistent");
	zassert_true(bt_keys_psa_is_persistent(keys->irk_psa_id), "The IRK is not persistent");
	zassert_volatile_key_missing(ltk_id);
	zassert_volatile_key_missing(irk_id);
	zassert_secrets(keys, LTK_FILL, IRK_FILL);

	read_record(&peer_a, &rec);
	zassert_equal(rec.keys.ltk_psa_id, keys->ltk_psa_id);
	zassert_equal(rec.keys.irk_psa_id, keys->irk_psa_id);
}

/* Removing the keys of a pairing destroys their volatile PSA keys. */
ZTEST(bt_keys_psa, test_clear_destroys_volatile_keys)
{
	struct bt_keys *keys = create_keys(&peer_a, LTK_FILL, IRK_FILL);
	const psa_key_id_t ltk_id = keys->ltk_psa_id;
	const psa_key_id_t irk_id = keys->irk_psa_id;

	bt_keys_clear(keys);

	zassert_volatile_key_missing(ltk_id);
	zassert_volatile_key_missing(irk_id);
}

/* A reset destroys the volatile PSA keys, which nothing references afterwards, and keeps the
 * persistent ones.
 */
ZTEST(bt_keys_psa, test_reset_destroys_volatile_keys)
{
	const struct bt_keys *bond = store_bond(&peer_a, LTK_FILL, IRK_FILL);
	const psa_key_id_t bond_ltk_id = bond->ltk_psa_id;
	const struct bt_keys *keys = create_keys(&peer_b, LTK_FILL + 1, IRK_FILL + 1);
	const psa_key_id_t ltk_id = keys->ltk_psa_id;
	const psa_key_id_t irk_id = keys->irk_psa_id;

	bt_keys_reset();

	zassert_volatile_key_missing(ltk_id);
	zassert_volatile_key_missing(irk_id);
	zassert_key_value(bond_ltk_id, LTK_FILL);

	/* Let psa_after() destroy the persistent keys */
	load_bond(&peer_a);
}

/* The RPA of the sample data of the specification resolves with the IRK in PSA. */
ZTEST(bt_keys_psa, test_irk_matches_rpa)
{
	struct bt_keys *keys = bt_keys_get_type(BT_KEYS_IRK, BT_ID_DEFAULT, &peer_a);
	bt_addr_t rpa = spec_rpa;
	uint8_t hash[3];

	zassert_not_null(keys);
	zassert_ok(bt_keys_val_import(keys, BT_KEYS_IRK, spec_irk));

	zassert_ok(bt_keys_psa_ah(keys->irk_psa_id, &spec_rpa.val[3], hash));
	zassert_mem_equal(hash, spec_rpa.val, sizeof(hash), "Wrong hash");
	zassert_true(bt_keys_irk_matches(keys, &spec_rpa), "The sample RPA does not match");

	rpa.val[0] ^= 0x01;
	zassert_false(bt_keys_irk_matches(keys, &rpa), "An RPA with a modified hash matches");

	rpa = spec_rpa;
	rpa.val[3] ^= 0x01;
	zassert_false(bt_keys_irk_matches(keys, &rpa), "An RPA with a modified prand matches");

	rpa = spec_rpa;
	rpa.val[5] &= 0x3f;
	zassert_false(bt_keys_irk_matches(keys, &rpa), "An address that is not an RPA matches");

	keys = bt_keys_get_type(BT_KEYS_LTK_P256, BT_ID_DEFAULT, &peer_b);
	zassert_not_null(keys);
	zassert_false(bt_keys_irk_matches(keys, &spec_rpa), "Keys without an IRK match");
}

/* A persisted key has the value and the usage of the volatile one, which is kept. */
ZTEST(bt_keys_psa, test_persist_copies_volatile_key)
{
	psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
	psa_key_id_t volatile_id;
	psa_key_id_t id;
	uint8_t hash[3];

	zassert_ok(bt_keys_psa_put(spec_irk, BT_KEYS_PSA_IRK, false, &volatile_id));
	zassert_ok(bt_keys_psa_persist(volatile_id, &id));

	zassert_true(bt_keys_psa_is_persistent(id), "The copy is not persistent");
	zassert_ok(bt_keys_psa_ah(id, &spec_rpa.val[3], hash), "The copy cannot compute ah");
	zassert_mem_equal(hash, spec_rpa.val, sizeof(hash), "The copy has a wrong value");
	zassert_ok(bt_keys_psa_ah(volatile_id, &spec_rpa.val[3], hash), "The original is gone");

	zassert_equal(psa_get_key_attributes(id, &attr), PSA_SUCCESS);
	zassert_equal(psa_get_key_usage_flags(&attr) & PSA_KEY_USAGE_COPY, 0,
		      "The persistent key can be copied");
	psa_reset_key_attributes(&attr);

	bt_keys_psa_del(id);
	bt_keys_psa_del(volatile_id);
	zassert_key_missing(id);
	zassert_volatile_key_missing(volatile_id);
}

#if defined(CONFIG_BT_PRIVACY)
struct stored_irk_record {
	psa_key_id_t ids[CONFIG_BT_ID_MAX];
};

static int irk_record_cb(const char *key, size_t len, settings_read_cb read_cb, void *cb_arg,
			 void *param)
{
	struct stored_irk_record *rec = param;

	zassert_equal(len, sizeof(*rec), "Unexpected IRK record length %zu", len);

	return (read_cb(cb_arg, rec, sizeof(*rec)) < 0) ? -EIO : 0;
}

static void read_irk_record(struct stored_irk_record *rec)
{
	(void)memset(rec, 0, sizeof(*rec));
	zassert_ok(settings_load_subtree_direct("bt/irk", irk_record_cb, rec));
}

static void store_local_irk(uint8_t fill)
{
	uint8_t irk[BT_IRK_SIZE];
	int err;

	(void)memset(irk, fill, sizeof(irk));
	err = bt_id_reset_irk(BT_ID_DEFAULT, irk);
	zassert_ok(err, "Failed to set the IRK (err %d)", err);
	bt_settings_flush();
}

static void zassert_local_irk(uint8_t fill)
{
	uint8_t expected[BT_IRK_SIZE];
	uint8_t irk[BT_IRK_SIZE];

	(void)memset(expected, fill, sizeof(expected));
	zassert_ok(bt_id_irk_export(BT_ID_DEFAULT, irk), "Failed to export the local IRK");
	zassert_mem_equal(irk, expected, sizeof(irk), "Wrong local IRK");
}

static void enable_bt(void)
{
	int err = bt_enable(NULL);

	zassert_true(err == 0 || err == -EALREADY, "bt_enable failed (%d)", err);
	zassert_ok(settings_load(), "settings_load() failed");

	/* bt_id_reset_irk() refuses an identity with bonds, which other suites leave in storage */
	zassert_ok(bt_unpair(BT_ID_DEFAULT, NULL), "Failed to remove the bonds");
}

/* Store the IRK record `stored`, load it and commit the Bluetooth settings, as at boot. */
static void load_irk_record(const struct stored_irk_record *stored)
{
	zassert_ok(settings_save_one("bt/irk", stored, sizeof(*stored)));
	zassert_ok(settings_load_subtree("bt/irk"));
	zassert_ok(settings_commit_subtree("bt"));
	bt_settings_flush();
}

/* An ID of the Bluetooth host key ID range that has no PSA key */
static psa_key_id_t missing_key_id(void)
{
	psa_key_id_t id;

	zassert_ok(bt_keys_psa_put(spec_irk, BT_KEYS_PSA_IRK, true, &id));
	bt_keys_psa_del(id);
	zassert_key_missing(id);

	return id;
}

/* A volatile PSA key of an IRK of known value */
static psa_key_id_t volatile_irk(uint8_t fill)
{
	uint8_t irk[BT_IRK_SIZE];
	psa_key_id_t id;

	(void)memset(irk, fill, sizeof(irk));
	zassert_ok(bt_keys_psa_put(irk, BT_KEYS_PSA_IRK, false, &id));

	return id;
}

/* Store the local IRK `fill` and return the ID of its PSA key in the record */
static psa_key_id_t stored_local_irk(uint8_t fill)
{
	struct stored_irk_record rec;

	store_local_irk(fill);
	read_irk_record(&rec);
	zassert_true(bt_keys_psa_is_persistent(rec.ids[BT_ID_DEFAULT]));
	zassert_equal(bt_dev.irk[BT_ID_DEFAULT], rec.ids[BT_ID_DEFAULT]);

	return rec.ids[BT_ID_DEFAULT];
}

/* The local IRK is in a volatile PSA key, which is replaced with a persistent one when stored. */
ZTEST(bt_keys_psa, test_local_irk_round_trip)
{
	struct stored_irk_record rec;
	uint8_t irk[BT_IRK_SIZE];
	psa_key_id_t live_id;
	psa_key_id_t old_id;
	int err;

	err = bt_enable(NULL);
	zassert_true(err == 0 || err == -EALREADY, "bt_enable failed (%d)", err);
	zassert_ok(settings_load(), "settings_load() failed");

	live_id = volatile_irk(IRK_FILL);
	bt_id_irk_set(BT_ID_DEFAULT, live_id);
	zassert_ok(bt_settings_store_irk());
	bt_settings_flush();
	read_irk_record(&rec);
	old_id = rec.ids[0];

	zassert_true(bt_keys_psa_is_persistent(old_id), "The stored IRK is not persistent");
	zassert_key_value(old_id, IRK_FILL);
	zassert_equal(bt_dev.irk[BT_ID_DEFAULT], old_id, "The stored PSA key is not used");
	zassert_volatile_key_missing(live_id);

	/* The loaded IRK is the persistent PSA key, which is kept by the next store */
	zassert_ok(settings_load_subtree("bt/irk"));
	zassert_equal(bt_dev.irk[BT_ID_DEFAULT], old_id, "The stored PSA key is not used");
	zassert_local_irk(IRK_FILL);

	zassert_ok(bt_settings_store_irk());
	bt_settings_flush();
	read_irk_record(&rec);
	zassert_equal(rec.ids[0], old_id, "The unchanged IRK got a new PSA key");

	/* A new IRK replaces the PSA key */
	store_local_irk(IRK_FILL + 1);
	read_irk_record(&rec);

	zassert_true(bt_keys_psa_is_persistent(rec.ids[0]));
	zassert_not_equal(rec.ids[0], old_id, "The new IRK kept the PSA key");
	zassert_key_missing(old_id);
	zassert_key_value(rec.ids[0], IRK_FILL + 1);
	zassert_local_irk(IRK_FILL + 1);

	/* A record that is not written by this configuration is not used */
	live_id = bt_dev.irk[BT_ID_DEFAULT];
	(void)memset(irk, IRK_FILL + 2, sizeof(irk));
	zassert_ok(settings_save_one("bt/irk", irk, sizeof(irk)));
	zassert_ok(settings_load_subtree("bt/irk"));
	zassert_equal(bt_dev.irk[BT_ID_DEFAULT], live_id, "The IRK of another storage was used");
	zassert_local_irk(IRK_FILL + 1);

	/* Leave a valid record behind */
	store_local_irk(IRK_FILL);
}

/* With privacy, a new IRK is generated when the settings are committed, which may reuse the ID of
 * the dropped one. Otherwise, the identity has no IRK.
 */
static void zassert_irk_dropped(void)
{
	struct stored_irk_record rec = {0};
	uint8_t irk[BT_IRK_SIZE];

	if (IS_ENABLED(CONFIG_BT_PRIVACY)) {
		zassert_ok(bt_id_irk_export(BT_ID_DEFAULT, irk), "No usable IRK after the drop");
	} else {
		zassert_equal(bt_dev.irk[BT_ID_DEFAULT], PSA_KEY_ID_NULL,
			      "The dropped IRK is used");
	}

	read_irk_record(&rec);
	zassert_equal(rec.ids[BT_ID_DEFAULT], bt_dev.irk[BT_ID_DEFAULT],
		      "The record does not match the IRK in use");
}

/* An IRK whose PSA key cannot be loaded is dropped, also from the record. */
ZTEST(bt_keys_psa, test_unusable_local_irk_is_dropped)
{
	struct stored_irk_record rec = {0};

	enable_bt();

	rec.ids[BT_ID_DEFAULT] = missing_key_id();
	load_irk_record(&rec);

	zassert_irk_dropped();

	/* Leave a valid record behind */
	store_local_irk(IRK_FILL);
}

/* An ID outside of the Bluetooth host key ID range is dropped, its PSA key is not destroyed. */
ZTEST(bt_keys_psa, test_foreign_local_irk_is_not_destroyed)
{
	const psa_key_id_t foreign = ZEPHYR_PSA_APPLICATION_KEY_ID_RANGE_BEGIN;
	psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
	struct stored_irk_record rec = {0};
	psa_key_id_t id;

	enable_bt();

	psa_set_key_lifetime(&attr, PSA_KEY_LIFETIME_PERSISTENT);
	psa_set_key_id(&attr, foreign);
	psa_set_key_type(&attr, PSA_KEY_TYPE_AES);
	psa_set_key_bits(&attr, BT_KEYS_PSA_KEY_SIZE * 8);
	psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_EXPORT);
	zassert_equal(psa_import_key(&attr, spec_irk, sizeof(spec_irk), &id), PSA_SUCCESS);
	psa_reset_key_attributes(&attr);

	rec.ids[BT_ID_DEFAULT] = foreign;
	load_irk_record(&rec);

	zassert_irk_dropped();
	zassert_equal(psa_get_key_attributes(foreign, &attr), PSA_SUCCESS,
		      "The foreign PSA key is destroyed");
	psa_reset_key_attributes(&attr);

	zassert_equal(psa_destroy_key(foreign), PSA_SUCCESS);

	/* Leave a valid record behind */
	store_local_irk(IRK_FILL);
}

/* The PSA key of the record is kept when the IRK is replaced while the record is written. */
ZTEST(bt_keys_psa, test_stored_irk_kept_when_replaced_during_store)
{
	psa_key_id_t ids[CONFIG_BT_ID_MAX];
	struct stored_irk_record rec;
	psa_key_id_t stored_id;
	psa_key_id_t new_id;

	enable_bt();
	stored_id = stored_local_irk(IRK_FILL);

	zassert_ok(bt_id_irk_record_prepare(ids));
	zassert_equal(ids[BT_ID_DEFAULT], stored_id, "The unchanged IRK got a new PSA key");

	new_id = volatile_irk(IRK_FILL + 1);
	bt_id_irk_set(BT_ID_DEFAULT, new_id);
	zassert_key_value(stored_id, IRK_FILL);

	bt_id_irk_record_done(0);
	zassert_key_value(stored_id, IRK_FILL);
	zassert_volatile_key(new_id, IRK_FILL + 1);

	/* The next store replaces the record and destroys both previous PSA keys */
	zassert_ok(bt_settings_store_irk());
	bt_settings_flush();
	read_irk_record(&rec);

	zassert_not_equal(rec.ids[BT_ID_DEFAULT], stored_id);
	zassert_key_value(rec.ids[BT_ID_DEFAULT], IRK_FILL + 1);
	zassert_key_missing(stored_id);
	zassert_volatile_key_missing(new_id);
	zassert_local_irk(IRK_FILL + 1);
}

/* The PSA key of a record being written is kept until the write ends, even if it is replaced. */
ZTEST(bt_keys_psa, test_pending_irk_kept_until_store_ends)
{
	psa_key_id_t ids[CONFIG_BT_ID_MAX];
	struct stored_irk_record rec;
	psa_key_id_t pending_id;
	psa_key_id_t stored_id;

	enable_bt();
	stored_id = stored_local_irk(IRK_FILL);

	bt_id_irk_set(BT_ID_DEFAULT, volatile_irk(IRK_FILL + 1));
	zassert_ok(bt_id_irk_record_prepare(ids));
	pending_id = ids[BT_ID_DEFAULT];

	zassert_true(bt_keys_psa_is_persistent(pending_id), "The prepared IRK is not persistent");
	zassert_not_equal(pending_id, stored_id);
	zassert_equal(bt_dev.irk[BT_ID_DEFAULT], pending_id, "The persistent copy is not used");

	bt_id_irk_set(BT_ID_DEFAULT, volatile_irk(IRK_FILL + 2));
	zassert_key_value(pending_id, IRK_FILL + 1);
	zassert_key_value(stored_id, IRK_FILL);

	/* The failed write leaves the previous record usable */
	bt_id_irk_record_done(-EIO);
	zassert_key_missing(pending_id);
	zassert_key_value(stored_id, IRK_FILL);
	zassert_local_irk(IRK_FILL + 2);

	zassert_ok(bt_settings_store_irk());
	bt_settings_flush();
	read_irk_record(&rec);

	zassert_key_value(rec.ids[BT_ID_DEFAULT], IRK_FILL + 2);
	zassert_key_missing(stored_id);
}

/* A failed write keeps the previous record and the persistent copy in use, reused by the next. */
ZTEST(bt_keys_psa, test_failed_irk_store_keeps_keys)
{
	psa_key_id_t ids[CONFIG_BT_ID_MAX];
	struct stored_irk_record rec;
	psa_key_id_t pending_id;
	psa_key_id_t stored_id;

	enable_bt();
	stored_id = stored_local_irk(IRK_FILL);

	bt_id_irk_set(BT_ID_DEFAULT, volatile_irk(IRK_FILL + 1));
	zassert_ok(bt_id_irk_record_prepare(ids));
	pending_id = ids[BT_ID_DEFAULT];
	bt_id_irk_record_done(-EIO);

	zassert_key_value(stored_id, IRK_FILL);
	zassert_equal(bt_dev.irk[BT_ID_DEFAULT], pending_id, "The persistent copy is not used");
	zassert_key_value(pending_id, IRK_FILL + 1);

	zassert_ok(bt_settings_store_irk());
	bt_settings_flush();
	read_irk_record(&rec);

	zassert_equal(rec.ids[BT_ID_DEFAULT], pending_id, "The persistent copy is not reused");
	zassert_key_missing(stored_id);
}

/* The IRK in use is kept in a volatile PSA key when the record is deleted. */
ZTEST(bt_keys_psa, test_irk_record_delete)
{
	struct stored_irk_record rec;
	psa_key_id_t stored_id;

	enable_bt();
	stored_id = stored_local_irk(IRK_FILL);

	zassert_ok(bt_settings_delete_irk());

	zassert_volatile_key(bt_dev.irk[BT_ID_DEFAULT], IRK_FILL);
	zassert_key_missing(stored_id);
	read_irk_record(&rec);
	zassert_equal(rec.ids[BT_ID_DEFAULT], PSA_KEY_ID_NULL, "The record is not deleted");

	/* Leave a valid record behind */
	store_local_irk(IRK_FILL);
}

#if CONFIG_BT_ID_MAX > 1
/* The usable IRKs of the record are kept when another one is dropped. */
ZTEST(bt_keys_psa, test_usable_local_irks_are_kept)
{
	struct stored_irk_record rec = {0};
	uint8_t irk[BT_IRK_SIZE];
	psa_key_id_t usable;

	enable_bt();

	zassert_ok(bt_keys_psa_put(spec_irk, BT_KEYS_PSA_IRK, true, &usable));
	rec.ids[0] = usable;
	rec.ids[1] = missing_key_id();
	load_irk_record(&rec);

	zassert_equal(bt_dev.irk[0], usable, "The usable IRK is not used");
	zassert_ok(bt_id_irk_export(0, irk), "Failed to export the usable IRK");
	zassert_mem_equal(irk, spec_irk, sizeof(irk), "The usable IRK has a wrong value");
	zassert_equal(bt_dev.irk[1], PSA_KEY_ID_NULL, "The unusable IRK is used");

	read_irk_record(&rec);
	zassert_equal(rec.ids[0], usable, "The record lost the usable IRK");
	zassert_equal(rec.ids[1], PSA_KEY_ID_NULL, "The record keeps the unusable IRK");

	/* Leave a valid record behind */
	store_local_irk(IRK_FILL);
}
#endif /* CONFIG_BT_ID_MAX > 1 */
#endif /* CONFIG_BT_PRIVACY */
