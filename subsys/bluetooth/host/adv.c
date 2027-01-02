/*
 * Copyright (c) 2017-2026 Nordic Semiconductor ASA
 * Copyright (c) 2015-2016 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/autoconf.h>
#include <zephyr/bluetooth/addr.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/buf.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gap.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/hci_types.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net_buf.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/sys/util_macro.h>
#include <sys/types.h>

#include "addr_internal.h"
#include "common/bt_str.h"
#include "conn_internal.h"
#include "hci_core.h"
#include "id.h"
#include "scan.h"
#include "adv.h"

#define LOG_LEVEL CONFIG_BT_HCI_CORE_LOG_LEVEL
LOG_MODULE_REGISTER(bt_adv);

struct bt_ad {
	/* Pointer to an LTV structure */
	const struct bt_data *data;
	/* Number of elements in @p data */
	size_t len;
};

struct ad_stream {
	/* ad is a two dimensional array of struct bt_data elements. */
	const struct bt_ad *ad;
	/* The number of struct bt_ad elements. */
	size_t ad_len;

	/* The current index in the array of struct bt_ad elements */
	size_t ad_index;
	/* The current index in the array of ad.data elements */
	size_t data_index;

	/* Current LTV offset contains the data offset in the ad[x].data[y].data value array
	 * The length and type are included in this offset.
	 */
	uint16_t current_ltv_offset;

	/* The remaining size of total ad[i].data[j].data_len + 2 for LTV header */
	size_t remaining_size;
};

static int ad_stream_new(struct ad_stream *stream,
			 const struct bt_ad *ad, size_t ad_len)
{
	(void)memset(stream, 0, sizeof(*stream));
	stream->ad = ad;
	stream->ad_len = ad_len;

	for (size_t i = 0; i < ad_len; i++) {
		for (size_t j = 0; j < ad[i].len; j++) {
			/* LTV length + type + value */
			stream->remaining_size += ad[i].data[j].data_len + 2;

			if (stream->remaining_size > BT_GAP_ADV_MAX_EXT_ADV_DATA_LEN) {
				return -EINVAL;
			}
		}
	}

	return 0;
}

/**
 * @brief Returns true if the current stream is empty.
 *
 * @param stream AD stream, @ref ad_stream_new
 *
 * @returns true if the stream is now empty.
 */
static bool ad_stream_is_empty(const struct ad_stream *stream)
{
	return stream->remaining_size == 0;
}

/**
 * @brief Returns the bt_data structure that is currently being read
 *
 * If the structure has been fully read, the function iterates to the next
 *
 * @param stream AD stream, @ref ad_stream_new
 *
 * @returns The current LTV structure or NULL if there are no left.
 */
static const struct bt_data *ad_stream_current_ltv_update(struct ad_stream *stream)
{
	const struct bt_data *current_ltv = &stream->ad[stream->ad_index].data[stream->data_index];
	const bool done_reading_ltv = (stream->current_ltv_offset == current_ltv->data_len + 2);

	if (done_reading_ltv) {
		stream->current_ltv_offset = 0;

		if (stream->data_index + 1 == stream->ad[stream->ad_index].len) {
			stream->data_index = 0;
			stream->ad_index++;
		} else {
			stream->data_index++;
		}
	}

	if (stream->ad_index == stream->ad_len) {
		return NULL;
	} else {
		return &stream->ad[stream->ad_index].data[stream->data_index];
	}
}

/**
 * @brief Read at max buf_len data from the flattened AD stream.
 *
 * The read data can contain multiple LTV AD structures.
 *
 * @param stream  AD stream, @ref ad_stream_new
 * @param buf     Buffer where the data will be put
 * @param buf_len Buffer length
 *
 * @returns The number of bytes read from the stream written to the provided buffer
 */
static uint8_t ad_stream_read(struct ad_stream *stream, uint8_t *buf, uint8_t buf_len)
{
	uint8_t read_len = 0;

	while (read_len < buf_len) {
		const struct bt_data *current_ltv = ad_stream_current_ltv_update(stream);

		if (!current_ltv) {
			break;
		}

		if (stream->current_ltv_offset == 0) {
			buf[read_len] = current_ltv->data_len + 1;
			stream->current_ltv_offset++;
			read_len++;
		} else if (stream->current_ltv_offset == 1) {
			buf[read_len] = current_ltv->type;
			stream->current_ltv_offset++;
			read_len++;
		} else {
			const size_t remaining_data_len =
					current_ltv->data_len - stream->current_ltv_offset + 2;
			const size_t size_to_copy = MIN(buf_len - read_len, remaining_data_len);

			(void)memcpy(&buf[read_len],
				&current_ltv->data[stream->current_ltv_offset - 2],
				size_to_copy);
			stream->current_ltv_offset += size_to_copy;
			read_len += size_to_copy;
		}
	}

	__ASSERT_NO_MSG(stream->remaining_size >= read_len);
	stream->remaining_size -= read_len;

	return read_len;
}

#if defined(CONFIG_BT_EXT_ADV)
static struct bt_le_ext_adv adv_pool[CONFIG_BT_EXT_ADV_MAX_ADV_SET];
#endif /* defined(CONFIG_BT_EXT_ADV) */


#if defined(CONFIG_BT_EXT_ADV)
uint8_t bt_le_ext_adv_get_index(const struct bt_le_ext_adv *adv)
{
	__ASSERT(IS_ARRAY_ELEMENT(adv_pool, adv), "Invalid bt_adv pointer");

	return (uint8_t)ARRAY_INDEX(adv_pool, adv);
}

static struct bt_le_ext_adv *adv_new(void)
{
	struct bt_le_ext_adv *adv = NULL;
	int i;

	for (i = 0; i < ARRAY_SIZE(adv_pool); i++) {
		if (!atomic_test_bit(adv_pool[i].flags, BT_ADV_CREATED)) {
			adv = &adv_pool[i];
			break;
		}
	}

	if (!adv) {
		return NULL;
	}

	/* A timeout armed after the previous advertising ended can still be scheduled */
	bt_le_lim_adv_cancel_timeout(adv);
	(void)memset(adv, 0, sizeof(*adv));
	atomic_set_bit(adv_pool[i].flags, BT_ADV_CREATED);
	adv->handle = i;

#if defined(CONFIG_BT_PER_ADV_RSP_REASSEMBLY)
	net_buf_simple_init_with_data(&adv->pawr_rsp_reassembly.buf,
				      adv->pawr_rsp_reassembly.reassembly_data,
				      BT_PER_ADV_RSP_REASSEMBLY_BUF_SIZE);

	net_buf_simple_reset(&adv->pawr_rsp_reassembly.buf);
#endif /* CONFIG_BT_PER_ADV_RSP_REASSEMBLY */

	return adv;
}

static void adv_delete(struct bt_le_ext_adv *adv)
{
	atomic_clear_bit(adv->flags, BT_ADV_CREATED);
}

#if defined(CONFIG_BT_BROADCASTER)
struct bt_le_ext_adv *bt_hci_adv_lookup_handle(uint8_t handle)
{
	if (handle < ARRAY_SIZE(adv_pool) &&
	    atomic_test_bit(adv_pool[handle].flags, BT_ADV_CREATED)) {
		return &adv_pool[handle];
	}

	return NULL;
}
#endif /* CONFIG_BT_BROADCASTER */
#endif /* defined(CONFIG_BT_EXT_ADV) */

void bt_le_ext_adv_foreach(void (*func)(struct bt_le_ext_adv *adv, void *data),
			   void *data)
{
#if defined(CONFIG_BT_EXT_ADV)
	for (size_t i = 0; i < ARRAY_SIZE(adv_pool); i++) {
		if (atomic_test_bit(adv_pool[i].flags, BT_ADV_CREATED)) {
			func(&adv_pool[i], data);
		}
	}
#else
	func(&bt_dev.adv, data);
#endif /* defined(CONFIG_BT_EXT_ADV) */
}

static void clear_ext_adv_instance(struct bt_le_ext_adv *adv, void *data)
{
	bt_le_lim_adv_cancel_timeout(adv);
	memset(adv, 0, sizeof(*adv));
}

void bt_adv_reset_adv_pool(void)
{
	bt_le_ext_adv_foreach(clear_ext_adv_instance, NULL);
	(void)memset(&bt_dev.adv, 0, sizeof(bt_dev.adv));
}

static int adv_create_legacy(void)
{
#if defined(CONFIG_BT_EXT_ADV)
	if (bt_dev.adv) {
		return -EALREADY;
	}

	bt_dev.adv = adv_new();
	if (bt_dev.adv == NULL) {
		return -ENOMEM;
	}
#endif
	return 0;
}

void bt_le_adv_delete_legacy(void)
{
#if defined(CONFIG_BT_EXT_ADV)
	if (bt_dev.adv) {
		atomic_clear_bit(bt_dev.adv->flags, BT_ADV_CREATED);
		bt_dev.adv = NULL;
	}
#endif
}

struct bt_le_ext_adv *bt_le_adv_lookup_legacy(void)
{
#if defined(CONFIG_BT_EXT_ADV)
	return bt_dev.adv;
#else
	return &bt_dev.adv;
#endif
}

int bt_le_adv_set_enable_legacy(struct bt_le_ext_adv *adv, bool enable)
{
	struct net_buf *buf;
	struct bt_hci_cmd_state_set state;
	int err;

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	if (enable) {
		net_buf_add_u8(buf, BT_HCI_LE_ADV_ENABLE);
	} else {
		net_buf_add_u8(buf, BT_HCI_LE_ADV_DISABLE);
	}

	bt_hci_cmd_state_set_init(buf, &state, adv->flags, BT_ADV_ENABLED, enable);

	err = bt_hci_cmd_send_sync(BT_HCI_OP_LE_SET_ADV_ENABLE, net_buf_take_plain(&buf), NULL);
	if (err) {
		return err;
	}

	return 0;
}

int bt_le_adv_set_enable_ext(struct bt_le_ext_adv *adv,
			 bool enable,
			 const struct bt_le_ext_adv_start_param *param)
{
	struct net_buf *buf;
	struct bt_hci_cmd_state_set state;
	int err;

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	if (enable) {
		net_buf_add_u8(buf, BT_HCI_LE_ADV_ENABLE);
	} else {
		net_buf_add_u8(buf, BT_HCI_LE_ADV_DISABLE);
	}

	net_buf_add_u8(buf, 1);

	net_buf_add_u8(buf, adv->handle);
	net_buf_add_le16(buf, param ? param->timeout : 0);
	net_buf_add_u8(buf, param ? param->num_events : 0);

	bt_hci_cmd_state_set_init(buf, &state, adv->flags, BT_ADV_ENABLED, enable);

	err = bt_hci_cmd_send_sync(BT_HCI_OP_LE_SET_EXT_ADV_ENABLE, net_buf_take_plain(&buf), NULL);
	if (err) {
		return err;
	}

	return 0;
}

int bt_le_adv_set_enable(struct bt_le_ext_adv *adv, bool enable)
{
	if (IS_ENABLED(CONFIG_BT_EXT_ADV) &&
	    BT_DEV_FEAT_LE_EXT_ADV(bt_dev.le.features)) {
		return bt_le_adv_set_enable_ext(adv, enable, NULL);
	}

	return bt_le_adv_set_enable_legacy(adv, enable);
}

#define ADV_OPT_DECISION_ALL                                                                       \
	(BT_LE_ADV_OPT_DECISION_PDUS | BT_LE_ADV_OPT_DECISION_ADVA | BT_LE_ADV_OPT_DECISION_ADI)

static bool valid_adv_decision_param(const struct bt_le_adv_param *param)
{
	const uint32_t options = param->options;

	if ((options & ADV_OPT_DECISION_ALL) == 0U) {
		return true;
	}

	if (!IS_ENABLED(CONFIG_BT_DECISION_BASED_ADV_FILTERING) ||
	    (options & BT_LE_ADV_OPT_DECISION_PDUS) == 0U ||
	    (options & BT_LE_ADV_OPT_EXT_ADV) == 0U || param->peer != NULL) {
		return false;
	}

	/* Anonymous advertising omits the address from all PDUs, including decision PDUs */
	if ((options & BT_LE_ADV_OPT_DECISION_ADVA) != 0U &&
	    (options & BT_LE_ADV_OPT_ANONYMOUS) != 0U) {
		return false;
	}

	return true;
}

static bool valid_adv_ext_param(const struct bt_le_adv_param *param)
{
	const bool is_ext_adv = (param->options & BT_LE_ADV_OPT_EXT_ADV) != 0U;

	if (!valid_adv_decision_param(param)) {
		return false;
	}

	if (IS_ENABLED(CONFIG_BT_EXT_ADV) &&
	    BT_DEV_FEAT_LE_EXT_ADV(bt_dev.le.features)) {

		if (param->peer && !is_ext_adv && !(param->options & BT_LE_ADV_OPT_CONN)) {
			/* Cannot do directed non-connectable advertising
			 * without extended advertising.
			 */
			return false;
		}

		if (param->peer && is_ext_adv &&
		    !(param->options & BT_LE_ADV_OPT_DIR_MODE_LOW_DUTY)) {
			/* High duty cycle directed connectable advertising
			 * shall not be used with Extended Advertising.
			 */
			return false;
		}

		if (!is_ext_adv &&
		    param->options & (BT_LE_ADV_OPT_NO_2M | BT_LE_ADV_OPT_CODED |
				      BT_LE_ADV_OPT_ANONYMOUS | BT_LE_ADV_OPT_USE_TX_POWER)) {
			/* Extended options require extended advertising. */
			return false;
		}

		/* For non-ext-adv we ignore the param->sid */
		if (is_ext_adv && param->sid > BT_GAP_SID_MAX) {
			LOG_DBG("Invalid SID 0x%02X", param->sid);
			return false;
		}
	}

	if (IS_ENABLED(CONFIG_BT_PRIVACY) &&
	    param->peer &&
	    (param->options & BT_LE_ADV_OPT_USE_IDENTITY) &&
	    (param->options & BT_LE_ADV_OPT_DIR_ADDR_RPA)) {
		/* own addr type used for both RPAs in directed advertising. */
		return false;
	}

	if (param->id >= bt_dev.id_count ||
	    bt_addr_le_eq(&bt_dev.id_addr[param->id], BT_ADDR_LE_ANY)) {
		return false;
	}

	if (!(param->options & BT_LE_ADV_OPT_CONN)) {
		/*
		 * BT Core 4.2 [Vol 2, Part E, 7.8.5]
		 * The Advertising_Interval_Min and Advertising_Interval_Max
		 * shall not be set to less than 0x00A0 (100 ms) if the
		 * Advertising_Type is set to ADV_SCAN_IND or ADV_NONCONN_IND.
		 */
		if (bt_dev.hci_version < BT_HCI_VERSION_5_0 &&
		    param->interval_min < 0x00a0) {
			return false;
		}
	}

	if ((param->options & (BT_LE_ADV_OPT_DIR_MODE_LOW_DUTY |
			       BT_LE_ADV_OPT_DIR_ADDR_RPA)) &&
	    !param->peer) {
		return false;
	}

	if ((param->options & BT_LE_ADV_OPT_DIR_MODE_LOW_DUTY) ||
	    !param->peer) {
		uint32_t interval_max_limit = BT_LE_ADV_INTERVAL_MAX;

		if (is_ext_adv) {
			/* BT Core [Vol 4, Part E, 7.8.53]: extended advertising uses
			 * a 24-bit interval with a permitted range of 0x000020 to
			 * 0xFFFFFF (~10485s), not the legacy 0x4000 ceiling.
			 */
			interval_max_limit = BT_HCI_LE_PRIM_ADV_INTERVAL_MAX;
		}

		if (param->interval_min > param->interval_max ||
		    param->interval_min < BT_LE_ADV_INTERVAL_MIN ||
		    param->interval_max > interval_max_limit) {
			return false;
		}
	}

	if ((param->options & BT_LE_ADV_OPT_DISABLE_CHAN_37) &&
	    (param->options & BT_LE_ADV_OPT_DISABLE_CHAN_38) &&
	    (param->options & BT_LE_ADV_OPT_DISABLE_CHAN_39)) {
		return false;
	}

	return true;
}

static bool valid_adv_param(const struct bt_le_adv_param *param)
{
	if (param->options & BT_LE_ADV_OPT_EXT_ADV) {
		return false;
	}

	if (param->peer && !(param->options & BT_LE_ADV_OPT_CONN)) {
		return false;
	}

	return valid_adv_ext_param(param);
}

/* A directed advertisement with an RPA target can only be received by a peer
 * that supports address resolution, so when the peer's Central Address
 * Resolution characteristic value is known (see
 * CONFIG_BT_GATT_AUTO_READ_CENTRAL_ADDR_RES), advertising that the peer would
 * be unable to receive is refused. An unknown value does not refuse, as
 * recommended by Core 6.3, Vol 3, Part C, 12.4.
 */
static bool adv_peer_addr_res_ok(const struct bt_le_adv_param *param)
{
	if (!IS_ENABLED(CONFIG_BT_GATT_AUTO_READ_CENTRAL_ADDR_RES)) {
		/* The answer is never known without the option, and this
		 * avoids depending on the key storage when there is none.
		 */
		return true;
	}

	if (param->peer == NULL ||
	    (param->options & BT_LE_ADV_OPT_DIR_ADDR_RPA) == 0) {
		return true;
	}

	return bt_le_bond_addr_res_support(param->id, param->peer) !=
	       BT_LE_ADDR_RES_SUPPORT_NO;
}

static int set_data_add_complete(uint8_t *set_data, uint8_t set_data_len_max,
			const struct bt_ad *ad, size_t ad_len, uint8_t *data_len)
{
	uint8_t set_data_len = 0;

	for (size_t i = 0; i < ad_len; i++) {
		const struct bt_data *data = ad[i].data;

		for (size_t j = 0; j < ad[i].len; j++) {
			size_t len = data[j].data_len;
			uint8_t type = data[j].type;

			/* Check if ad fit in the remaining buffer */
			if ((set_data_len + len + 2) > set_data_len_max) {
				ssize_t shortened_len = set_data_len_max -
							(set_data_len + 2);

				if (!(type == BT_DATA_NAME_COMPLETE &&
				      shortened_len > 0)) {
					LOG_ERR("Too big advertising data");
					return -EINVAL;
				}

				type = BT_DATA_NAME_SHORTENED;
				len = shortened_len;
			}

			set_data[set_data_len++] = len + 1;
			set_data[set_data_len++] = type;

			memcpy(&set_data[set_data_len], data[j].data, len);
			set_data_len += len;
		}
	}

	*data_len = set_data_len;
	return 0;
}

static int hci_set_ad(uint16_t hci_op, const struct bt_ad *ad, size_t ad_len)
{
	struct bt_hci_cp_le_set_adv_data *set_data;
	struct net_buf *buf;
	int err;

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	set_data = net_buf_add(buf, sizeof(*set_data));
	(void)memset(set_data, 0, sizeof(*set_data));

	err = set_data_add_complete(set_data->data, BT_GAP_ADV_MAX_ADV_DATA_LEN,
				    ad, ad_len, &set_data->len);
	if (err) {
		net_buf_unref(buf);
		return err;
	}

	return bt_hci_cmd_send_sync(hci_op, net_buf_take_plain(&buf), NULL);
}

static int hci_set_adv_ext_complete(struct bt_le_ext_adv *adv, uint16_t hci_op,
				    size_t total_data_len, const struct bt_ad *ad, size_t ad_len)
{
	struct bt_hci_cp_le_set_ext_adv_data *set_data;
	struct net_buf *buf;
	size_t cmd_size;
	int err;

	/* Provide the opportunity to truncate the complete name */
	if (!atomic_test_bit(adv->flags, BT_ADV_EXT_ADV) &&
	    total_data_len > BT_GAP_ADV_MAX_ADV_DATA_LEN) {
		total_data_len = BT_GAP_ADV_MAX_ADV_DATA_LEN;
	}

	cmd_size = sizeof(*set_data) + total_data_len;

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	set_data = net_buf_add(buf, cmd_size);
	(void)memset(set_data, 0, cmd_size);

	err = set_data_add_complete(set_data->data, total_data_len,
				    ad, ad_len, &set_data->len);
	if (err) {
		net_buf_unref(buf);
		return err;
	}

	set_data->handle = adv->handle;
	set_data->op = BT_HCI_LE_EXT_ADV_OP_COMPLETE_DATA;
	set_data->frag_pref = BT_HCI_LE_EXT_ADV_FRAG_DISABLED;

	return bt_hci_cmd_send_sync(hci_op, net_buf_take_plain(&buf), NULL);
}

static int hci_set_adv_ext_fragmented(struct bt_le_ext_adv *adv, uint16_t hci_op,
				      const struct bt_ad *ad, size_t ad_len)
{
	int err;
	struct ad_stream stream;
	bool is_first_iteration = true;

	err = ad_stream_new(&stream, ad, ad_len);
	if (err) {
		return err;
	}

	while (!ad_stream_is_empty(&stream)) {
		struct bt_hci_cp_le_set_ext_adv_data *set_data;
		struct net_buf *buf;
		const size_t data_len = MIN(BT_HCI_LE_EXT_ADV_FRAG_MAX_LEN, stream.remaining_size);
		const size_t cmd_size = sizeof(*set_data) + data_len;

		buf = bt_hci_cmd_alloc(K_FOREVER);
		if (!buf) {
			return -ENOBUFS;
		}

		set_data = net_buf_add(buf, cmd_size);

		set_data->handle = adv->handle;
		set_data->frag_pref = BT_HCI_LE_EXT_ADV_FRAG_ENABLED;
		set_data->len = ad_stream_read(&stream, set_data->data, data_len);

		if (is_first_iteration && ad_stream_is_empty(&stream)) {
			set_data->op = BT_HCI_LE_EXT_ADV_OP_COMPLETE_DATA;
		} else if (is_first_iteration) {
			set_data->op = BT_HCI_LE_EXT_ADV_OP_FIRST_FRAG;
		} else if (ad_stream_is_empty(&stream)) {
			set_data->op = BT_HCI_LE_EXT_ADV_OP_LAST_FRAG;
		} else {
			set_data->op = BT_HCI_LE_EXT_ADV_OP_INTERM_FRAG;
		}

		err = bt_hci_cmd_send_sync(hci_op, net_buf_take_plain(&buf), NULL);
		if (err) {
			return err;
		}

		is_first_iteration = false;
	}

	return 0;
}

static int hci_set_ad_ext(struct bt_le_ext_adv *adv, uint16_t hci_op,
			  const struct bt_ad *ad, size_t ad_len)
{
	size_t total_len_bytes = 0;

	for (size_t i = 0; i < ad_len; i++) {
		for (size_t j = 0; j < ad[i].len; j++) {
			total_len_bytes += ad[i].data[j].data_len + 2;
		}
	}

	if ((total_len_bytes > BT_HCI_LE_EXT_ADV_FRAG_MAX_LEN) &&
	    atomic_test_bit(adv->flags, BT_ADV_ENABLED)) {
		/* It is not allowed to set advertising data in multiple
		 * operations while the advertiser is running.
		 */
		return -EAGAIN;
	}

	if (total_len_bytes > bt_dev.le.max_adv_data_len) {
		LOG_WRN("adv or scan rsp data too large (%zu > max %u)", total_len_bytes,
			bt_dev.le.max_adv_data_len);
		return -EDOM;
	}

	if (total_len_bytes <= BT_HCI_LE_EXT_ADV_FRAG_MAX_LEN) {
		/* If possible, set all data at once.
		 * This allows us to update advertising data while advertising.
		 */
		return hci_set_adv_ext_complete(adv, hci_op, total_len_bytes, ad, ad_len);
	} else {
		return hci_set_adv_ext_fragmented(adv, hci_op, ad, ad_len);
	}

	return 0;
}

static int set_ad(struct bt_le_ext_adv *adv, const struct bt_ad *ad,
		  size_t ad_len)
{
	if (IS_ENABLED(CONFIG_BT_EXT_ADV) &&
	    BT_DEV_FEAT_LE_EXT_ADV(bt_dev.le.features)) {
		return hci_set_ad_ext(adv, BT_HCI_OP_LE_SET_EXT_ADV_DATA,
				      ad, ad_len);
	}

	return hci_set_ad(BT_HCI_OP_LE_SET_ADV_DATA, ad, ad_len);
}

static int set_sd(struct bt_le_ext_adv *adv, const struct bt_ad *sd,
		  size_t sd_len)
{
	if (IS_ENABLED(CONFIG_BT_EXT_ADV) &&
	    BT_DEV_FEAT_LE_EXT_ADV(bt_dev.le.features)) {
		return hci_set_ad_ext(adv, BT_HCI_OP_LE_SET_EXT_SCAN_RSP_DATA,
				      sd, sd_len);
	}

	return hci_set_ad(BT_HCI_OP_LE_SET_SCAN_RSP_DATA, sd, sd_len);
}

#if defined(CONFIG_BT_PER_ADV)
static int hci_set_per_adv_data(const struct bt_le_ext_adv *adv,
				const struct bt_data *ad, size_t ad_len)
{
	int err;
	struct ad_stream stream;
	struct bt_ad d = { .data = ad, .len = ad_len };
	bool is_first_iteration = true;

	err = ad_stream_new(&stream, &d, 1);
	if (err) {
		return err;
	}

	while (!ad_stream_is_empty(&stream)) {
		struct bt_hci_cp_le_set_per_adv_data *set_data;
		struct net_buf *buf;
		const size_t data_len = MIN(BT_HCI_LE_PER_ADV_FRAG_MAX_LEN, stream.remaining_size);
		const size_t cmd_size = sizeof(*set_data) + data_len;

		buf = bt_hci_cmd_alloc(K_FOREVER);
		if (!buf) {
			return -ENOBUFS;
		}

		set_data = net_buf_add(buf, cmd_size);
		(void)memset(set_data, 0, cmd_size);

		set_data->handle = adv->handle;
		set_data->len = ad_stream_read(&stream, set_data->data, data_len);

		if (is_first_iteration && ad_stream_is_empty(&stream)) {
			set_data->op = BT_HCI_LE_EXT_ADV_OP_COMPLETE_DATA;
		} else if (is_first_iteration) {
			set_data->op = BT_HCI_LE_EXT_ADV_OP_FIRST_FRAG;
		} else if (ad_stream_is_empty(&stream)) {
			set_data->op = BT_HCI_LE_EXT_ADV_OP_LAST_FRAG;
		} else {
			set_data->op = BT_HCI_LE_EXT_ADV_OP_INTERM_FRAG;
		}

		err = bt_hci_cmd_send_sync(BT_HCI_OP_LE_SET_PER_ADV_DATA, net_buf_take_plain(&buf),
					   NULL);
		if (err) {
			return err;
		}

		is_first_iteration = false;
	}

	return 0;
}
#endif /* CONFIG_BT_PER_ADV */

static bool ad_is_limited(const struct bt_data *ad, size_t ad_len)
{
	size_t i;

	for (i = 0; i < ad_len; i++) {
		if (ad[i].type == BT_DATA_FLAGS &&
		    ad[i].data_len == sizeof(uint8_t) &&
		    ad[i].data != NULL) {
			if (ad[i].data[0] & BT_LE_AD_LIMITED) {
				return true;
			}
		}
	}

	return false;
}

static inline bool adv_is_directed(const struct bt_le_ext_adv *adv)
{
	/* The advertiser is assumed to be directed when the peer address has
	 * been set.
	 */
	return !bt_addr_le_eq(&adv->target_addr, BT_ADDR_LE_ANY);
}

static int le_adv_update(struct bt_le_ext_adv *adv,
			 const struct bt_data *ad, size_t ad_len,
			 const struct bt_data *sd, size_t sd_len,
			 bool ext_adv, bool scannable)
{
	int err;
	struct bt_ad wrapper;

	if (!(ext_adv && scannable)) {
		wrapper.data = ad;
		wrapper.len = ad_len;

		err = set_ad(adv, &wrapper, 1);
		if (err) {
			return err;
		}
	}

	if (scannable) {
		wrapper.data = sd;
		wrapper.len = sd_len;

		err = set_sd(adv, &wrapper, 1);
		if (err) {
			return err;
		}
	}

	atomic_set_bit(adv->flags, BT_ADV_DATA_SET);
	return 0;
}

#if defined(CONFIG_BT_LIM_ADV)
static void adv_timeout(struct k_work *work);

/* The timeout runs from when the advertising data got the flag */
static void lim_adv_timeout_update(struct bt_le_ext_adv *adv, const struct bt_data *ad,
				   size_t ad_len)
{
	/* Directed advertising ignores the data */
	if (adv_is_directed(adv)) {
		return;
	}

	if (!ad_is_limited(ad, ad_len)) {
		bt_le_lim_adv_cancel_timeout(adv);
		return;
	}

	if (!k_work_delayable_is_pending(&adv->lim_adv_timeout_work)) {
		k_work_init_delayable(&adv->lim_adv_timeout_work, adv_timeout);
		(void)bt_work_reschedule(&adv->lim_adv_timeout_work,
					 K_SECONDS(CONFIG_BT_LIM_ADV_TIMEOUT));
	}
}
#endif /* CONFIG_BT_LIM_ADV */

int bt_le_adv_update_data(const struct bt_data *ad, size_t ad_len,
			  const struct bt_data *sd, size_t sd_len)
{
	struct bt_le_ext_adv *adv = bt_le_adv_lookup_legacy();
	struct bt_ad wrapper;
	int err;

	if (!adv) {
		return -EINVAL;
	}

	if (!atomic_test_bit(adv->flags, BT_ADV_ENABLED)) {
		return -EAGAIN;
	}

	/* Nothing would end the limited discoverable mode. Directed advertising
	 * ignores the data.
	 */
	if (!IS_ENABLED(CONFIG_BT_LIM_ADV) && !adv_is_directed(adv) && ad_is_limited(ad, ad_len)) {
		return -ENOTSUP;
	}

	wrapper.data = ad;
	wrapper.len = ad_len;

	err = set_ad(adv, &wrapper, 1);
	if (err != 0) {
		return err;
	}

#if defined(CONFIG_BT_LIM_ADV)
	/* The Controller has the advertising data, also if the scan response then fails */
	lim_adv_timeout_update(adv, ad, ad_len);
#endif /* CONFIG_BT_LIM_ADV */

	if (atomic_test_bit(adv->flags, BT_ADV_SCANNABLE)) {
		wrapper.data = sd;
		wrapper.len = sd_len;

		err = set_sd(adv, &wrapper, 1);
		if (err != 0) {
			return err;
		}
	}

	return 0;
}

static uint8_t get_filter_policy(uint32_t options)
{
	if (!IS_ENABLED(CONFIG_BT_FILTER_ACCEPT_LIST)) {
		return BT_LE_ADV_FP_NO_FILTER;
	} else if ((options & BT_LE_ADV_OPT_FILTER_SCAN_REQ) &&
		   (options & BT_LE_ADV_OPT_FILTER_CONN)) {
		return BT_LE_ADV_FP_FILTER_BOTH;
	} else if (options & BT_LE_ADV_OPT_FILTER_SCAN_REQ) {
		return BT_LE_ADV_FP_FILTER_SCAN_REQ;
	} else if (options & BT_LE_ADV_OPT_FILTER_CONN) {
		return BT_LE_ADV_FP_FILTER_CONN_IND;
	} else {
		return BT_LE_ADV_FP_NO_FILTER;
	}
}

static uint8_t get_adv_channel_map(uint32_t options)
{
	uint8_t channel_map = 0x07;

	if (options & BT_LE_ADV_OPT_DISABLE_CHAN_37) {
		channel_map &= ~0x01;
	}

	if (options & BT_LE_ADV_OPT_DISABLE_CHAN_38) {
		channel_map &= ~0x02;
	}

	if (options & BT_LE_ADV_OPT_DISABLE_CHAN_39) {
		channel_map &= ~0x04;
	}

	return channel_map;
}

static bool adv_is_high_duty_dir(const struct bt_le_ext_adv *adv)
{
	return atomic_test_bit(adv->flags, BT_ADV_CONNECTABLE) && adv_is_directed(adv) &&
	       (adv->options & BT_LE_ADV_OPT_DIR_MODE_LOW_DUTY) == 0U;
}

static void high_duty_dir_enabled(struct bt_le_ext_adv *adv, void *data)
{
	struct bt_le_ext_adv **found = data;

	if (atomic_test_bit(adv->flags, BT_ADV_ENABLED) && adv_is_high_duty_dir(adv)) {
		*found = adv;
	}
}

static struct bt_le_ext_adv *adv_high_duty_dir_lookup(void)
{
	struct bt_le_ext_adv *adv = NULL;

	bt_le_ext_adv_foreach(high_duty_dir_enabled, &adv);

	return adv;
}

static int le_adv_start_add_conn(const struct bt_le_ext_adv *adv,
				 struct bt_conn **out_conn)
{
	struct bt_conn *conn;

	bt_dev.adv_conn_id = adv->id;

	if (!adv_is_directed(adv)) {
		/* Undirected advertising */
		conn = bt_conn_add_le(adv->id, BT_ADDR_LE_NONE);
		if (!conn) {
			return -ENOMEM;
		}

		bt_conn_set_state(conn, BT_CONN_ADV_CONNECTABLE);
		*out_conn = conn;
		return 0;
	}

	if (bt_drv_quirk_no_adv_term_on_dir_timeout() &&
	    (adv->options & BT_LE_ADV_OPT_DIR_MODE_LOW_DUTY) == 0U &&
	    adv_high_duty_dir_lookup() != NULL) {
		/* The connection complete event reporting the timeout names no advertising set */
		return -EBUSY;
	}

	if (bt_conn_exists_le(adv->id, &adv->target_addr)) {
		return -EINVAL;
	}

	conn = bt_conn_add_le(adv->id, &adv->target_addr);
	if (!conn) {
		return -ENOMEM;
	}

	bt_conn_set_state(conn, BT_CONN_ADV_DIR_CONNECTABLE);
	*out_conn = conn;
	return 0;
}

static void le_adv_stop_free_conn(const struct bt_le_ext_adv *adv, uint8_t status)
{
	struct bt_conn *conn;

	if (!adv_is_directed(adv)) {
		conn = bt_conn_lookup_state_le(adv->id, BT_ADDR_LE_NONE,
					       BT_CONN_ADV_CONNECTABLE);
	} else {
		conn = bt_conn_lookup_state_le(adv->id, &adv->target_addr,
					       BT_CONN_ADV_DIR_CONNECTABLE);
	}

	if (conn) {
		conn->err = status;
		bt_conn_set_state(conn, BT_CONN_DISCONNECTED);
		bt_conn_unref(conn);
	}
}

/* A set paused for an RPA update or being stopped counts as started: the
 * rotation resumes a paused set, and a pending stop has not yet finished its
 * disable command. Every snapshot of the flags of a started set has one of
 * these bits set.
 */
#define ADV_STARTED_MASK                                                       \
	(ATOMIC_MASK(BT_ADV_PAUSED_FOR_RPA_UPDATE) |                           \
	 ATOMIC_MASK(BT_ADV_ENABLED) | ATOMIC_MASK(BT_ADV_STOPPING))

BUILD_ASSERT(BT_ADV_PAUSED_FOR_RPA_UPDATE / ATOMIC_BITS ==
		     BT_ADV_ENABLED / ATOMIC_BITS &&
	     BT_ADV_STOPPING / ATOMIC_BITS == BT_ADV_ENABLED / ATOMIC_BITS,
	     "One atomic operation must cover all started flags");

/* Reads all started flags in one snapshot, see ADV_STARTED_MASK */
static bool adv_is_started(const struct bt_le_ext_adv *adv)
{
	const atomic_t *flags_word =
		ATOMIC_ELEM(adv->flags, BT_ADV_PAUSED_FOR_RPA_UPDATE);

	return ((unsigned long)atomic_get(flags_word) &
		ADV_STARTED_MASK) != 0UL;
}

static int adv_start_legacy(struct bt_le_ext_adv *adv,
			   const struct bt_le_adv_param *param,
			   const struct bt_data *ad, size_t ad_len,
			   const struct bt_data *sd, size_t sd_len)
{
	struct bt_hci_cp_le_set_adv_param set_param;
	struct bt_conn *conn = NULL;
	struct net_buf *buf;
	bool dir_adv = (param->peer != NULL), scannable = false;

	int err;

	if (!atomic_test_bit(bt_dev.flags, BT_DEV_READY)) {
		return -EAGAIN;
	}

	if (!bt_dev_le_supported()) {
		return -ENOTSUP;
	}

	if (!valid_adv_param(param)) {
		return -EINVAL;
	}

	if (!adv_peer_addr_res_ok(param)) {
		return -ENOTSUP;
	}

	if (!bt_id_adv_random_addr_check(param)) {
		return -EINVAL;
	}

	if (adv_is_started(adv)) {
		return -EALREADY;
	}

	/* Add any IRK keys that are still pending (e.g. loaded from settings
	 * but not yet pushed to the controller RL) before advertising begins.
	 */
	if (IS_ENABLED(CONFIG_BT_SMP) && atomic_test_bit(bt_dev.flags, BT_DEV_ID_PENDING)) {
		bt_id_pending_keys_update();
	}

	(void)memset(&set_param, 0, sizeof(set_param));

	set_param.min_interval = sys_cpu_to_le16(param->interval_min);
	set_param.max_interval = sys_cpu_to_le16(param->interval_max);
	set_param.channel_map  = get_adv_channel_map(param->options);
	set_param.filter_policy = get_filter_policy(param->options);

	atomic_clear_bit(bt_dev.flags, BT_DEV_RPA_VALID);

	adv->id = param->id;
	bt_dev.adv_conn_id = adv->id;

	err = bt_id_set_adv_own_addr(adv, param->options, dir_adv,
				     &set_param.own_addr_type);
	if (err) {
		return err;
	}

	if (dir_adv) {
		bt_addr_le_copy(&adv->target_addr, param->peer);
	} else {
		bt_addr_le_copy(&adv->target_addr, BT_ADDR_LE_ANY);
	}

	if (param->options & BT_LE_ADV_OPT_CONN) {
		if (dir_adv) {
			if (param->options & BT_LE_ADV_OPT_DIR_MODE_LOW_DUTY) {
				set_param.type = BT_HCI_ADV_DIRECT_IND_LOW_DUTY;
			} else {
				set_param.type = BT_HCI_ADV_DIRECT_IND;
			}

			bt_addr_le_copy(&set_param.direct_addr, param->peer);
		} else {
			scannable = true;
			set_param.type = BT_HCI_ADV_IND;
		}
	} else if ((param->options & BT_LE_ADV_OPT_SCANNABLE) || sd) {
		scannable = true;
		set_param.type = BT_HCI_ADV_SCAN_IND;
	} else {
		set_param.type = BT_HCI_ADV_NONCONN_IND;
	}

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	net_buf_add_mem(buf, &set_param, sizeof(set_param));

	err = bt_hci_cmd_send_sync(BT_HCI_OP_LE_SET_ADV_PARAM, net_buf_take_plain(&buf), NULL);
	if (err) {
		return err;
	}

	bt_id_save_adv_addr(adv, set_param.own_addr_type);

	if (!dir_adv) {
		err = le_adv_update(adv, ad, ad_len, sd, sd_len, false, scannable);
		if (err) {
			return err;
		}
	}

	if (IS_ENABLED(CONFIG_BT_PERIPHERAL) && (param->options & BT_LE_ADV_OPT_CONN)) {
		err = le_adv_start_add_conn(adv, &conn);
		if (err) {
			return err;
		}
	}

	/* Advertising that ended can have left its timeout scheduled. Cancelled only here, as a
	 * start that fails earlier leaves advertising paused for an address update as it was.
	 */
	bt_le_lim_adv_cancel_timeout(adv);

	err = bt_le_adv_set_enable(adv, true);
	if (err) {
		LOG_ERR("Failed to start advertiser");
		if (IS_ENABLED(CONFIG_BT_PERIPHERAL) && conn) {
			bt_conn_set_state(conn, BT_CONN_DISCONNECTED);
			bt_conn_unref(conn);
		}

		return err;
	}

	if (IS_ENABLED(CONFIG_BT_PERIPHERAL) && conn) {
		/* If undirected connectable advertiser we have created a
		 * connection object that we don't yet give to the application.
		 * Since we don't give the application a reference to manage in
		 * this case, we need to release this reference here
		 */
		bt_conn_unref(conn);
	}

#if defined(CONFIG_BT_EXT_ADV)
	adv->sid = BT_GAP_SID_INVALID;
#endif /* CONFIG_BT_EXT_ADV */

	adv->options = param->options;

	atomic_set_bit_to(adv->flags, BT_ADV_CONNECTABLE, param->options & BT_LE_ADV_OPT_CONN);

	atomic_set_bit_to(adv->flags, BT_ADV_SCANNABLE, scannable);

	atomic_set_bit_to(adv->flags, BT_ADV_USE_IDENTITY,
			  param->options & BT_LE_ADV_OPT_USE_IDENTITY);

	return 0;
}

static int le_ext_adv_param_set(struct bt_le_ext_adv *adv,
				const struct bt_le_adv_param *param,
				bool  has_scan_data)
{
	const bool is_ext_adv = (param->options & BT_LE_ADV_OPT_EXT_ADV) != 0U;
	struct bt_hci_cp_le_set_ext_adv_param_v2 *cp;

	uint16_t opcode;
	uint16_t size;
	bool dir_adv = param->peer != NULL, scannable;
	struct net_buf *buf, *rsp;
	uint8_t own_addr_type;
	int err;
	uint16_t props = 0;

	if ((param->options & BT_LE_ADV_OPT_TX_POWER) != 0U) {
		if (!IN_RANGE(param->tx_power, BT_HCI_LE_ADV_TX_POWER_MIN,
			      BT_HCI_LE_ADV_TX_POWER_MAX)) {
			return -EINVAL;
		}
	}

	err = bt_id_set_adv_own_addr(adv, param->options, dir_adv,
				     &own_addr_type);
	if (err) {
		return err;
	}

	if (dir_adv) {
		bt_addr_le_copy(&adv->target_addr, param->peer);
	} else {
		bt_addr_le_copy(&adv->target_addr, BT_ADDR_LE_ANY);
	}

	if (IS_ENABLED(CONFIG_BT_EXT_ADV_CODING_SELECTION) &&
	    BT_FEAT_LE_ADV_CODING_SEL(bt_dev.le.features)) {
		opcode = BT_HCI_OP_LE_SET_EXT_ADV_PARAM_V2;
		size = sizeof(struct bt_hci_cp_le_set_ext_adv_param_v2);
	} else {
		opcode = BT_HCI_OP_LE_SET_EXT_ADV_PARAM;
		size = sizeof(struct bt_hci_cp_le_set_ext_adv_param);
	}

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	cp = net_buf_add(buf, size);
	(void)memset(cp, 0, size);

	cp->handle = adv->handle;
	sys_put_le24(param->interval_min, cp->prim_min_interval);
	sys_put_le24(param->interval_max, cp->prim_max_interval);
	cp->prim_channel_map = get_adv_channel_map(param->options);
	cp->own_addr_type = own_addr_type;
	cp->filter_policy = get_filter_policy(param->options);
	cp->tx_power = (param->options & BT_LE_ADV_OPT_TX_POWER) != 0U ?
		       param->tx_power : BT_HCI_LE_ADV_TX_POWER_NO_PREF;
	cp->prim_adv_phy = BT_HCI_LE_PHY_1M;

	if (is_ext_adv && !(param->options & BT_LE_ADV_OPT_NO_2M)) {
		cp->sec_adv_phy = BT_HCI_LE_PHY_2M;
	} else {
		cp->sec_adv_phy = BT_HCI_LE_PHY_1M;
	}

	if (param->options & BT_LE_ADV_OPT_CODED) {
		cp->prim_adv_phy = BT_HCI_LE_PHY_CODED;
		cp->sec_adv_phy = BT_HCI_LE_PHY_CODED;

		if (IS_ENABLED(CONFIG_BT_EXT_ADV_CODING_SELECTION) &&
		    opcode == BT_HCI_OP_LE_SET_EXT_ADV_PARAM_V2) {
			uint8_t adv_phy_opt;

			if (param->options & BT_LE_ADV_OPT_REQUIRE_S8_CODING) {
				adv_phy_opt = BT_HCI_LE_ADV_PHY_OPTION_REQUIRE_S8;
			} else if (param->options & BT_LE_ADV_OPT_REQUIRE_S2_CODING) {
				adv_phy_opt = BT_HCI_LE_ADV_PHY_OPTION_REQUIRE_S2;
			} else {
				adv_phy_opt = BT_HCI_LE_ADV_PHY_OPTION_NO_REQUIRED;
			}

			cp->prim_adv_phy_opt = adv_phy_opt;
			cp->sec_adv_phy_opt = adv_phy_opt;
		}
	}

	if (!is_ext_adv) {
		props |= BT_HCI_LE_ADV_PROP_LEGACY;
	}

	if (param->options & BT_LE_ADV_OPT_USE_TX_POWER) {
		props |= BT_HCI_LE_ADV_PROP_TX_POWER;
	}

	if (param->options & BT_LE_ADV_OPT_ANONYMOUS) {
		props |= BT_HCI_LE_ADV_PROP_ANON;
	}

	if (param->options & BT_LE_ADV_OPT_DECISION_PDUS) {
		props |= BT_HCI_LE_ADV_PROP_DECISION;
	}

	if (param->options & BT_LE_ADV_OPT_DECISION_ADVA) {
		props |= BT_HCI_LE_ADV_PROP_DECISION_ADVA;
	}

	if (param->options & BT_LE_ADV_OPT_DECISION_ADI) {
		props |= BT_HCI_LE_ADV_PROP_DECISION_ADI;
	}

	if (param->options & BT_LE_ADV_OPT_NOTIFY_SCAN_REQ) {
		cp->scan_req_notify_enable = BT_HCI_LE_ADV_SCAN_REQ_ENABLE;
	}

	if (param->options & BT_LE_ADV_OPT_CONN) {
		props |= BT_HCI_LE_ADV_PROP_CONN;
		if (!dir_adv && !is_ext_adv) {
			/* When using non-extended adv packets then undirected
			 * advertising has to be scannable as well.
			 * We didn't require this option to be set before, so
			 * it is implicitly set instead in this case.
			 */
			props |= BT_HCI_LE_ADV_PROP_SCAN;
		}
	}

	if ((param->options & BT_LE_ADV_OPT_SCANNABLE) || has_scan_data) {
		props |= BT_HCI_LE_ADV_PROP_SCAN;
	}

	scannable = !!(props & BT_HCI_LE_ADV_PROP_SCAN);

	if (dir_adv) {
		props |= BT_HCI_LE_ADV_PROP_DIRECT;
		if (!(param->options & BT_LE_ADV_OPT_DIR_MODE_LOW_DUTY)) {
			props |= BT_HCI_LE_ADV_PROP_HI_DC_CONN;
		}

		bt_addr_le_copy(&cp->peer_addr, param->peer);
	}

	if (is_ext_adv) {
		cp->sid = param->sid;
	} else {
		/* The SID is ignored for legacy advertising, but 0 keeps the parameter valid */
		cp->sid = 0U;
	}

	cp->sec_adv_max_skip = param->secondary_max_skip;

	cp->props = sys_cpu_to_le16(props);

	err = bt_hci_cmd_send_sync(opcode, net_buf_take_plain(&buf), &rsp);
	if (err) {
		return err;
	}

#if defined(CONFIG_BT_EXT_ADV)
	struct bt_hci_rp_le_set_ext_adv_param *rp = (void *)rsp->data;

	adv->tx_power = rp->tx_power;
#endif /* defined(CONFIG_BT_EXT_ADV) */

	net_buf_drop(&rsp);

	atomic_set_bit(adv->flags, BT_ADV_PARAMS_SET);

	if (atomic_test_and_clear_bit(adv->flags, BT_ADV_RANDOM_ADDR_PENDING)) {
		err = bt_id_set_adv_random_addr(adv, &adv->adv_addr.a);
		if (err) {
			return err;
		}
	}

	adv->options = param->options;
#if defined(CONFIG_BT_EXT_ADV)
	/* Only set SID for extended advertising sets, else set BT_GAP_SID_INVALID for legacy adv */
	if (is_ext_adv) {
		adv->sid = param->sid;
	} else {
		adv->sid = BT_GAP_SID_INVALID;
	}
#endif /* CONFIG_BT_EXT_ADV */

	bt_id_save_adv_addr(adv, own_addr_type);

	atomic_set_bit_to(adv->flags, BT_ADV_CONNECTABLE, param->options & BT_LE_ADV_OPT_CONN);

	atomic_set_bit_to(adv->flags, BT_ADV_SCANNABLE, scannable);

	atomic_set_bit_to(adv->flags, BT_ADV_USE_IDENTITY,
			  param->options & BT_LE_ADV_OPT_USE_IDENTITY);

	atomic_set_bit_to(adv->flags, BT_ADV_EXT_ADV, is_ext_adv);

	atomic_set_bit_to(adv->flags, BT_ADV_RANDOM_ADDR_UPDATED,
			  own_addr_type == BT_HCI_OWN_ADDR_RANDOM);

	return 0;
}

static int adv_start_ext(struct bt_le_ext_adv *adv,
			const struct bt_le_adv_param *param,
			const struct bt_data *ad, size_t ad_len,
			const struct bt_data *sd, size_t sd_len)
{
	struct bt_le_ext_adv_start_param start_param = {
		.timeout = 0,
		.num_events = 0,
	};
	bool dir_adv = (param->peer != NULL);
	struct bt_conn *conn = NULL;
	int err;

	if (!atomic_test_bit(bt_dev.flags, BT_DEV_READY)) {
		return -EAGAIN;
	}

	if (!bt_dev_le_supported()) {
		return -ENOTSUP;
	}

	if (!valid_adv_param(param)) {
		return -EINVAL;
	}

	if (!adv_peer_addr_res_ok(param)) {
		return -ENOTSUP;
	}

	if (adv_is_started(adv)) {
		return -EALREADY;
	}

	if (IS_ENABLED(CONFIG_BT_SMP) && atomic_test_bit(bt_dev.flags, BT_DEV_ID_PENDING)) {
		bt_id_pending_keys_update();
	}

	adv->id = param->id;

	err = le_ext_adv_param_set(adv, param, sd != NULL);
	if (err) {
		return err;
	}

	if (!dir_adv) {
		if (IS_ENABLED(CONFIG_BT_EXT_ADV)) {
			err = bt_le_ext_adv_set_data(adv, ad, ad_len, sd, sd_len);
			if (err) {
				return err;
			}
		}
	} else {
		if (!(param->options & BT_LE_ADV_OPT_DIR_MODE_LOW_DUTY)) {
			start_param.timeout =
				BT_GAP_ADV_HIGH_DUTY_CYCLE_MAX_TIMEOUT;
			atomic_set_bit(adv->flags, BT_ADV_LIMITED);
		}
	}

	if (IS_ENABLED(CONFIG_BT_PERIPHERAL) && (param->options & BT_LE_ADV_OPT_CONN)) {
		err = le_adv_start_add_conn(adv, &conn);
		if (err) {
			return err;
		}
	}

	err = bt_le_adv_set_enable_ext(adv, true, &start_param);
	if (err) {
		LOG_ERR("Failed to start advertiser");
		if (IS_ENABLED(CONFIG_BT_PERIPHERAL) && conn) {
			bt_conn_set_state(conn, BT_CONN_DISCONNECTED);
			bt_conn_unref(conn);
		}

		return err;
	}

	if (IS_ENABLED(CONFIG_BT_PERIPHERAL) && conn) {
		/* If undirected connectable advertiser we have created a
		 * connection object that we don't yet give to the application.
		 * Since we don't give the application a reference to manage in
		 * this case, we need to release this reference here
		 */
		bt_conn_unref(conn);
	}

	return 0;
}

#if defined(CONFIG_BT_LIM_ADV)
void bt_le_lim_adv_cancel_timeout(struct bt_le_ext_adv *adv)
{
	(void)k_work_cancel_delayable(&adv->lim_adv_timeout_work);
}
#endif /* CONFIG_BT_LIM_ADV */

int bt_le_adv_start(const struct bt_le_adv_param *param,
		    const struct bt_data *ad, size_t ad_len,
		    const struct bt_data *sd, size_t sd_len)
{
	struct bt_le_ext_adv *adv;
	int err;

	/* Nothing would end the limited discoverable mode. Directed advertising
	 * ignores the data.
	 */
	if (!IS_ENABLED(CONFIG_BT_LIM_ADV) && param->peer == NULL && ad_is_limited(ad, ad_len)) {
		return -ENOTSUP;
	}

	err = adv_create_legacy();
	if (err) {
		return err;
	}

	adv = bt_le_adv_lookup_legacy();

	if (IS_ENABLED(CONFIG_BT_EXT_ADV) &&
	    BT_DEV_FEAT_LE_EXT_ADV(bt_dev.le.features)) {
		err = adv_start_ext(adv, param, ad, ad_len, sd, sd_len);
	} else {
		err = adv_start_legacy(adv, param, ad, ad_len, sd, sd_len);
	}

	if (err != 0) {
		bt_le_adv_delete_legacy();
		return err;
	}

#if defined(CONFIG_BT_LIM_ADV)
	if (param->peer == NULL && ad_is_limited(ad, ad_len)) {
		k_work_init_delayable(&adv->lim_adv_timeout_work, adv_timeout);
		bt_work_reschedule(&adv->lim_adv_timeout_work,
				   K_SECONDS(CONFIG_BT_LIM_ADV_TIMEOUT));
	}
#endif /* CONFIG_BT_LIM_ADV */

	return 0;
}

/* A set paused for an RPA update counts as started: the rotation resumes it, and may have its
 * enable command pending. The rotation sets BT_ADV_PAUSED_FOR_RPA_UPDATE before its disable
 * command clears BT_ADV_ENABLED, and clears it after its enable command has set BT_ADV_ENABLED,
 * so every snapshot of the flags of a started set has one of the two. Two separate reads can miss
 * both.
 */
#define ADV_STARTED_MASK (ATOMIC_MASK(BT_ADV_PAUSED_FOR_RPA_UPDATE) | ATOMIC_MASK(BT_ADV_ENABLED))

BUILD_ASSERT(BT_ADV_PAUSED_FOR_RPA_UPDATE / ATOMIC_BITS == BT_ADV_ENABLED / ATOMIC_BITS,
	     "One atomic operation must cover both flags");

/* Clears BT_ADV_PAUSED_FOR_RPA_UPDATE, which cancels the resume of a paused set, and reports
 * whether the set was started, from the same snapshot of the flags.
 */
static bool adv_begin_stop(struct bt_le_ext_adv *adv)
{
	const atomic_val_t not_paused = (atomic_val_t)~ATOMIC_MASK(BT_ADV_PAUSED_FOR_RPA_UPDATE);
	const atomic_val_t old =
		atomic_and(ATOMIC_ELEM(adv->flags, BT_ADV_PAUSED_FOR_RPA_UPDATE), not_paused);

	return ((unsigned long)old & ADV_STARTED_MASK) != 0UL;
}

/* Mark the set as stopping and cancel any pending RPA resume, reporting
 * whether the set was enabled or paused from the same snapshot of the flags.
 */
static bool adv_begin_stop(struct bt_le_ext_adv *adv)
{
	const unsigned long active =
		ATOMIC_MASK(BT_ADV_PAUSED_FOR_RPA_UPDATE) |
		ATOMIC_MASK(BT_ADV_ENABLED);
	atomic_t *flags_word =
		ATOMIC_ELEM(adv->flags, BT_ADV_PAUSED_FOR_RPA_UPDATE);
	atomic_val_t old_val;
	unsigned long new_flags;

	do {
		unsigned long flags;

		old_val = atomic_get(flags_word);
		flags = (unsigned long)old_val;
		if ((flags & active) == 0UL) {
			return false;
		}

		new_flags = (flags | ATOMIC_MASK(BT_ADV_STOPPING)) &
			    ~ATOMIC_MASK(BT_ADV_PAUSED_FOR_RPA_UPDATE);
	} while (!atomic_cas(flags_word, old_val, (atomic_val_t)new_flags));

	return true;
}

int bt_le_adv_stop(void)
{
	struct bt_le_ext_adv *adv = bt_le_adv_lookup_legacy();
	int err;

	if (!adv) {
		LOG_ERR("No valid legacy adv to stop");
		return 0;
	}

	bt_le_lim_adv_cancel_timeout(adv);

	/* A paused set is stopped like an enabled one, see bt_le_ext_adv_stop() */
	if (!adv_begin_stop(adv)) {
		/* Legacy advertiser exists, but is not currently advertising.
		 * This happens when keep advertising behavior is active but
		 * no conn object is available to do connectable advertising.
		 */
		bt_le_adv_delete_legacy();
		return 0;
	}

	if (IS_ENABLED(CONFIG_BT_PERIPHERAL) &&
	    atomic_test_bit(adv->flags, BT_ADV_CONNECTABLE)) {
		le_adv_stop_free_conn(adv, 0);
	}

	if (IS_ENABLED(CONFIG_BT_EXT_ADV) &&
	    BT_DEV_FEAT_LE_EXT_ADV(bt_dev.le.features)) {
		err = bt_le_adv_set_enable_ext(adv, false, NULL);
	} else {
		err = bt_le_adv_set_enable_legacy(adv, false);
	}

	atomic_clear_bit(adv->flags, BT_ADV_STOPPING);
	if (err) {
		return err;
	}

	bt_le_adv_delete_legacy();

#if defined(CONFIG_BT_OBSERVER)
	if (!(IS_ENABLED(CONFIG_BT_EXT_ADV) &&
	      BT_DEV_FEAT_LE_EXT_ADV(bt_dev.le.features)) &&
	    !IS_ENABLED(CONFIG_BT_PRIVACY) &&
	    !IS_ENABLED(CONFIG_BT_SCAN_WITH_IDENTITY)) {
		/* If scan is ongoing set back NRPA */
		if (atomic_test_bit(bt_dev.flags, BT_DEV_SCANNING)) {
			bt_le_scan_set_enable(BT_HCI_LE_SCAN_DISABLE);
			bt_id_set_private_addr(BT_ID_DEFAULT);
			bt_le_scan_set_enable(BT_HCI_LE_SCAN_ENABLE);
		}
	}
#endif /* defined(CONFIG_BT_OBSERVER) */

	return 0;
}

#if defined(CONFIG_BT_EXT_ADV)
int bt_le_ext_adv_get_info(const struct bt_le_ext_adv *adv,
			   struct bt_le_ext_adv_info *info)
{
	if (!IS_ARRAY_ELEMENT(adv_pool, adv)) {
		LOG_DBG("adv %p is a valid pointer from bt_le_ext_adv_create", adv);
		return -EINVAL;
	}

	if (!atomic_test_bit(adv->flags, BT_ADV_CREATED)) {
		LOG_DBG("Advertising set %p is not created", adv);
		return -EINVAL;
	}

	if (info == NULL) {
		LOG_DBG("info is NULL");
		return -EINVAL;
	}

	info->id = adv->id;
	info->sid = adv->sid;
	info->tx_power = adv->tx_power;
	info->addr = &adv->adv_addr;

	if (atomic_test_bit(adv->flags, BT_ADV_ENABLED)) {
		info->ext_adv_state = BT_LE_EXT_ADV_STATE_ENABLED;
	} else {
		info->ext_adv_state = BT_LE_EXT_ADV_STATE_DISABLED;
	}

	if (IS_ENABLED(CONFIG_BT_PER_ADV)) {
		if (atomic_test_bit(adv->flags, BT_PER_ADV_ENABLED)) {
			info->per_adv_state = BT_LE_PER_ADV_STATE_ENABLED;
		} else if (atomic_test_bit(adv->flags, BT_PER_ADV_PARAMS_SET)) {
			info->per_adv_state = BT_LE_PER_ADV_STATE_DISABLED;
		} else {
			info->per_adv_state = BT_LE_PER_ADV_STATE_NONE;
		}
	} else {
		info->per_adv_state = BT_LE_PER_ADV_STATE_NONE;
	}

	return 0;
}

static bool adv_decision_supported(const struct bt_le_adv_param *param)
{
	return !IS_ENABLED(CONFIG_BT_DECISION_BASED_ADV_FILTERING) ||
	       (param->options & ADV_OPT_DECISION_ALL) == 0U || bt_le_decision_supported();
}

int bt_le_ext_adv_create(const struct bt_le_adv_param *param,
			 const struct bt_le_ext_adv_cb *cb,
			 struct bt_le_ext_adv **out_adv)
{
	struct bt_le_ext_adv *adv;
	int err;

	if (!atomic_test_bit(bt_dev.flags, BT_DEV_READY)) {
		return -EAGAIN;
	}

	if (!bt_dev_le_supported()) {
		return -ENOTSUP;
	}

	if (out_adv == NULL) {
		LOG_DBG("out_adv is NULL");

		return -EINVAL;
	}

	if (!valid_adv_ext_param(param)) {
		return -EINVAL;
	}

	if (!adv_peer_addr_res_ok(param) || !adv_decision_supported(param)) {
		return -ENOTSUP;
	}

	adv = adv_new();
	if (!adv) {
		return -ENOMEM;
	}

	adv->id = param->id;
	adv->cb = cb;

	err = le_ext_adv_param_set(adv, param, false);
	if (err) {
		adv_delete(adv);
		return err;
	}

	*out_adv = adv;
	return 0;
}

/* Reads both flags in one snapshot, see ADV_STARTED_MASK */
static bool adv_is_started(const struct bt_le_ext_adv *adv)
{
	return ((unsigned long)atomic_get(ATOMIC_ELEM(adv->flags, BT_ADV_PAUSED_FOR_RPA_UPDATE)) &
		ADV_STARTED_MASK) != 0UL;
}

int bt_le_ext_adv_update_param(struct bt_le_ext_adv *adv,
			       const struct bt_le_adv_param *param)
{
	if (adv == NULL) {
		LOG_DBG("adv is NULL");

		return -EINVAL;
	}

	if (!valid_adv_ext_param(param)) {
		return -EINVAL;
	}

	if (!adv_peer_addr_res_ok(param) || !adv_decision_supported(param)) {
		return -ENOTSUP;
	}

	if (IS_ENABLED(CONFIG_BT_PER_ADV) &&
	    atomic_test_bit(adv->flags, BT_PER_ADV_PARAMS_SET)) {
		/* If params for per adv has been set, do not allow setting
		 * connectable, scanable or use legacy adv
		 */
		if (param->options & BT_LE_ADV_OPT_CONN ||
		    param->options & BT_LE_ADV_OPT_SCANNABLE ||
		    !(param->options & BT_LE_ADV_OPT_EXT_ADV) ||
		    param->options & BT_LE_ADV_OPT_ANONYMOUS) {
			return -EINVAL;
		}
	}

	if (adv_is_started(adv)) {
		return -EINVAL;
	}

	if (param->id != adv->id) {
		atomic_clear_bit(adv->flags, BT_ADV_RPA_VALID);
	}

	return le_ext_adv_param_set(adv, param, false);
}

int bt_le_ext_adv_start(struct bt_le_ext_adv *adv,
			const struct bt_le_ext_adv_start_param *param)
{
	struct bt_conn *conn = NULL;
	int err = 0;

	if (adv == NULL) {
		LOG_DBG("adv is NULL");

		return -EINVAL;
	}

	if (adv_is_started(adv)) {
		return -EALREADY;
	}

	if (IS_ENABLED(CONFIG_BT_SMP) && atomic_test_bit(bt_dev.flags, BT_DEV_ID_PENDING)) {
		bt_id_pending_keys_update();
	}

	if (IS_ENABLED(CONFIG_BT_PERIPHERAL) &&
	    atomic_test_bit(adv->flags, BT_ADV_CONNECTABLE)) {
		err = le_adv_start_add_conn(adv, &conn);
		if (err) {
			return err;
		}
	}

	/* Before the address setup, which leaves the RPA of a limited set alone */
	atomic_set_bit_to(adv->flags, BT_ADV_LIMITED, param &&
			  (param->timeout > 0 || param->num_events > 0));

	/* With privacy the call is needed also when the set holds a valid RPA: it then only
	 * restarts the RPA timer, which stops at a rotation while nothing uses an RPA.
	 */
	if (atomic_test_bit(adv->flags, BT_ADV_CONNECTABLE)) {
		if (IS_ENABLED(CONFIG_BT_PRIVACY) &&
		    !atomic_test_bit(adv->flags, BT_ADV_USE_IDENTITY)) {
			atomic_clear_bit(adv->flags, BT_ADV_RANDOM_ADDR_UPDATED);
			err = bt_id_set_adv_private_addr(adv, adv->options);
		}
	} else {
		if (!atomic_test_bit(adv->flags, BT_ADV_USE_IDENTITY) &&
		    (!atomic_test_and_clear_bit(adv->flags, BT_ADV_RANDOM_ADDR_UPDATED) ||
		     atomic_test_bit(adv->flags, BT_PER_ADV_ENABLED) ||
		     IS_ENABLED(CONFIG_BT_PRIVACY))) {
			err = bt_id_set_adv_private_addr(adv, adv->options);
		}
	}

	/* A Resolvable Tag generated for another address would let observers link the two
	 * addresses.
	 */
	if (IS_ENABLED(CONFIG_BT_DECISION_BASED_ADV_FILTERING) && err == 0 &&
	    bt_le_decision_tag_in_use(adv)) {
		err = bt_le_decision_data_sync(adv);
	}

	if (err == 0) {
		err = bt_le_adv_set_enable_ext(adv, true, param);
	}

	if (err) {
		LOG_ERR("Failed to start advertiser");
		atomic_clear_bit(adv->flags, BT_ADV_LIMITED);
		if (IS_ENABLED(CONFIG_BT_PERIPHERAL) && conn) {
			bt_conn_set_state(conn, BT_CONN_DISCONNECTED);
			bt_conn_unref(conn);
		}

		return err;
	}

	if (IS_ENABLED(CONFIG_BT_PERIPHERAL) && conn) {
		/* If undirected connectable advertiser we have created a
		 * connection object that we don't yet give to the application.
		 * Since we don't give the application a reference to manage in
		 * this case, we need to release this reference here
		 */
		bt_conn_unref(conn);
	}

	return 0;
}

int bt_le_ext_adv_stop(struct bt_le_ext_adv *adv)
{
	int err;

	if (adv == NULL) {
		LOG_DBG("adv is NULL");

		return -EINVAL;
	}

	bt_le_lim_adv_cancel_timeout(adv);

	/* A set paused for an RPA update is stopped like an enabled one: the rotation may have its
	 * enable command pending, which the disable command below then follows.
	 */
	if (!adv_begin_stop(adv)) {
		return 0;
	}

	if (atomic_test_and_clear_bit(adv->flags, BT_ADV_LIMITED)) {
		bt_id_adv_limited_stopped(adv);

#if defined(CONFIG_BT_SMP)
		bt_id_pending_keys_update();
#endif
	}

	if (IS_ENABLED(CONFIG_BT_PERIPHERAL) &&
	    atomic_test_bit(adv->flags, BT_ADV_CONNECTABLE)) {
		le_adv_stop_free_conn(adv, 0);
	}

	err = bt_le_adv_set_enable_ext(adv, false, NULL);
	atomic_clear_bit(adv->flags, BT_ADV_STOPPING);

	return err;
}

int bt_le_ext_adv_set_data(struct bt_le_ext_adv *adv,
			   const struct bt_data *ad, size_t ad_len,
			   const struct bt_data *sd, size_t sd_len)
{
	bool ext_adv, scannable;

	if (adv == NULL) {
		LOG_DBG("adv is NULL");

		return -EINVAL;
	}

	ext_adv = atomic_test_bit(adv->flags, BT_ADV_EXT_ADV);
	scannable = atomic_test_bit(adv->flags, BT_ADV_SCANNABLE);

	if (ext_adv) {
		if ((scannable && ad_len) ||
		    (!scannable && sd_len)) {
			return -ENOTSUP;
		}
	}

	return le_adv_update(adv, ad, ad_len, sd, sd_len, ext_adv, scannable);
}

int bt_le_ext_adv_delete(struct bt_le_ext_adv *adv)
{
	struct bt_hci_cp_le_remove_adv_set *cp;
	struct net_buf *buf;
	int err;

	if (!BT_DEV_FEAT_LE_EXT_ADV(bt_dev.le.features)) {
		return -ENOTSUP;
	}

	if (adv == NULL) {
		LOG_DBG("adv is NULL");

		return -EINVAL;
	}

	/* Advertising set should be stopped first */
	if (adv_is_started(adv)) {
		return -EINVAL;
	}

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		LOG_WRN("No HCI buffers");
		return -ENOBUFS;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	cp->handle = adv->handle;

	err = bt_hci_cmd_send_sync(BT_HCI_OP_LE_REMOVE_ADV_SET, net_buf_take_plain(&buf), NULL);
	if (err) {
		return err;
	}

	if (IS_ENABLED(CONFIG_BT_DECISION_BASED_ADV_FILTERING)) {
		bt_le_decision_data_clear(adv);
	}

	adv_delete(adv);

	return 0;
}
#endif /* defined(CONFIG_BT_EXT_ADV) */

#if defined(CONFIG_BT_LIM_ADV)
static void adv_timeout(struct k_work *work)
{
	int err = 0;
	struct k_work_delayable *dwork;
	struct bt_le_ext_adv *adv;

	dwork = k_work_delayable_from_work(work);
	adv = CONTAINER_OF(dwork, struct bt_le_ext_adv, lim_adv_timeout_work);

#if defined(CONFIG_BT_EXT_ADV)
	if (adv == bt_dev.adv) {
		err = bt_le_adv_stop();
	} else {
		err = bt_le_ext_adv_stop(adv);
	}
#else
	err = bt_le_adv_stop();
#endif
	if (err) {
		LOG_WRN("Failed to stop advertising: %d", err);
	}
}
#endif /* CONFIG_BT_LIM_ADV */

#if defined(CONFIG_BT_PER_ADV)
int bt_le_per_adv_set_param(struct bt_le_ext_adv *adv,
			    const struct bt_le_per_adv_param *param)
{
#if defined(CONFIG_BT_PER_ADV_RSP)
	/* The v2 struct can be used even if we end up sending a v1 command
	 * because they have the same layout for the common fields.
	 * V2 simply adds fields at the end of the v1 command.
	 */
	struct bt_hci_cp_le_set_per_adv_param_v2 *cp;
#else
	struct bt_hci_cp_le_set_per_adv_param *cp;
#endif /* CONFIG_BT_PER_ADV_RSP */

	uint16_t opcode;
	uint16_t size;
	struct net_buf *buf;
	int err;
	uint16_t props = 0;

	if (IS_ENABLED(CONFIG_BT_PER_ADV_RSP) && BT_FEAT_LE_PAWR_ADVERTISER(bt_dev.le.features)) {
		opcode = BT_HCI_OP_LE_SET_PER_ADV_PARAM_V2;
		size = sizeof(struct bt_hci_cp_le_set_per_adv_param_v2);
	} else if (BT_FEAT_LE_EXT_PER_ADV(bt_dev.le.features)) {
		opcode = BT_HCI_OP_LE_SET_PER_ADV_PARAM;
		size = sizeof(struct bt_hci_cp_le_set_per_adv_param);
	} else {
		return -ENOTSUP;
	}

	if (adv == NULL) {
		LOG_DBG("adv is NULL");

		return -EINVAL;
	}

	if (atomic_test_bit(adv->flags, BT_ADV_SCANNABLE)) {
		return -EINVAL;
	} else if (atomic_test_bit(adv->flags, BT_ADV_CONNECTABLE)) {
		return -EINVAL;
	} else if (!atomic_test_bit(adv->flags, BT_ADV_EXT_ADV)) {
		return -EINVAL;
	}

	if (param->interval_min < BT_GAP_PER_ADV_MIN_INTERVAL ||
	    param->interval_max > BT_GAP_PER_ADV_MAX_INTERVAL ||
	    param->interval_min > param->interval_max) {
		return -EINVAL;
	}

	if (!BT_FEAT_LE_PER_ADV_ADI_SUPP(bt_dev.le.features) &&
	    (param->options & BT_LE_PER_ADV_OPT_INCLUDE_ADI)) {
		return -ENOTSUP;
	}

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	cp = net_buf_add(buf, size);
	(void)memset(cp, 0, size);

	cp->handle = adv->handle;
	cp->min_interval = sys_cpu_to_le16(param->interval_min);
	cp->max_interval = sys_cpu_to_le16(param->interval_max);

	if (param->options & BT_LE_PER_ADV_OPT_USE_TX_POWER) {
		props |= BT_HCI_LE_ADV_PROP_TX_POWER;
	}

	cp->props = sys_cpu_to_le16(props);

#if defined(CONFIG_BT_PER_ADV_RSP)
	if (opcode == BT_HCI_OP_LE_SET_PER_ADV_PARAM_V2) {
		cp->num_subevents = param->num_subevents;
		cp->subevent_interval = param->subevent_interval;
		cp->response_slot_delay = param->response_slot_delay;
		cp->response_slot_spacing = param->response_slot_spacing;
		cp->num_response_slots = param->num_response_slots;
	}
#endif /* CONFIG_BT_PER_ADV_RSP */

	err = bt_hci_cmd_send_sync(opcode, net_buf_take_plain(&buf), NULL);
	if (err) {
		return err;
	}

	if (param->options & BT_LE_PER_ADV_OPT_INCLUDE_ADI) {
		atomic_set_bit(adv->flags, BT_PER_ADV_INCLUDE_ADI);
	} else {
		atomic_clear_bit(adv->flags, BT_PER_ADV_INCLUDE_ADI);
	}

	atomic_set_bit(adv->flags, BT_PER_ADV_PARAMS_SET);

	return 0;
}

int bt_le_per_adv_set_data(const struct bt_le_ext_adv *adv,
			   const struct bt_data *ad, size_t ad_len)
{
	size_t total_len_bytes = 0;

	if (!BT_FEAT_LE_EXT_PER_ADV(bt_dev.le.features)) {
		return -ENOTSUP;
	}

	if (adv == NULL) {
		LOG_DBG("adv is NULL");

		return -EINVAL;
	}

	if (!atomic_test_bit(adv->flags, BT_PER_ADV_PARAMS_SET)) {
		return -EINVAL;
	}

	if (ad_len != 0 && ad == NULL) {
		return -EINVAL;
	}

	for (size_t i = 0; i < ad_len; i++) {
		total_len_bytes += ad[i].data_len + 2;
	}

	if ((total_len_bytes > BT_HCI_LE_PER_ADV_FRAG_MAX_LEN) &&
	    atomic_test_bit(adv->flags, BT_PER_ADV_ENABLED)) {
		/* It is not allowed to set periodic advertising data
		 * in multiple operations while it is running.
		 */
		return -EINVAL;
	}

	return hci_set_per_adv_data(adv, ad, ad_len);
}

int bt_le_per_adv_update_did(const struct bt_le_ext_adv *adv)
{
	struct bt_hci_cp_le_set_per_adv_data *cp;
	struct net_buf *buf;

	if (!BT_FEAT_LE_PER_ADV_ADI_SUPP(bt_dev.le.features)) {
		return -ENOTSUP;
	}

	if (adv == NULL) {
		return -EINVAL;
	}

	if (!atomic_test_bit(adv->flags, BT_PER_ADV_ENABLED)) {
		return -EINVAL;
	}

	if (!atomic_test_bit(adv->flags, BT_PER_ADV_INCLUDE_ADI)) {
		return -EINVAL;
	}

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (buf == NULL) {
		return -ENOBUFS;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	(void)memset(cp, 0, sizeof(*cp));

	cp->handle = adv->handle;
	cp->op = BT_HCI_LE_EXT_ADV_OP_UNCHANGED_DATA;

	return bt_hci_cmd_send_sync(BT_HCI_OP_LE_SET_PER_ADV_DATA, net_buf_take_plain(&buf), NULL);
}

int bt_le_per_adv_set_subevent_data(const struct bt_le_ext_adv *adv, uint8_t num_subevents,
				    const struct bt_le_per_adv_subevent_data_params *params)
{
	struct bt_hci_cp_le_set_pawr_subevent_data *cp;
	struct bt_hci_cp_le_set_pawr_subevent_data_element *element;
	struct net_buf *buf;
	size_t cmd_length = sizeof(*cp);

	if (!BT_FEAT_LE_PAWR_ADVERTISER(bt_dev.le.features)) {
		return -ENOTSUP;
	}

	if (adv == NULL) {
		LOG_DBG("adv is NULL");

		return -EINVAL;
	}

	for (size_t i = 0; i < num_subevents; i++) {
		cmd_length += sizeof(struct bt_hci_cp_le_set_pawr_subevent_data_element);
		cmd_length += params[i].data->len;
	}

	if (cmd_length > 0xFF) {
		return -EINVAL;
	}

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	cp->adv_handle = adv->handle;
	cp->num_subevents = num_subevents;

	for (size_t i = 0; i < num_subevents; i++) {
		element = net_buf_add(buf, sizeof(*element));
		element->subevent = params[i].subevent;
		element->response_slot_start = params[i].response_slot_start;
		element->response_slot_count = params[i].response_slot_count;
		element->subevent_data_length = params[i].data->len;
		net_buf_add_mem(buf, params[i].data->data, params[i].data->len);
	}

	return bt_hci_cmd_send_sync(BT_HCI_OP_LE_SET_PER_ADV_SUBEVENT_DATA,
				    net_buf_take_plain(&buf), NULL);
}

static int bt_le_per_adv_enable(struct bt_le_ext_adv *adv, bool enable)
{
	struct bt_hci_cp_le_set_per_adv_enable *cp;
	struct net_buf *buf;
	struct bt_hci_cmd_state_set state;
	int err;

	if (!BT_FEAT_LE_EXT_PER_ADV(bt_dev.le.features)) {
		return -ENOTSUP;
	}

	if (adv == NULL) {
		LOG_DBG("adv is NULL");

		return -EINVAL;
	}

	/* TODO: We could setup some default ext adv params if not already set*/
	if (!atomic_test_bit(adv->flags, BT_PER_ADV_PARAMS_SET)) {
		return -EINVAL;
	}

	if (atomic_test_bit(adv->flags, BT_PER_ADV_ENABLED) == enable) {
		return -EALREADY;
	}

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	(void)memset(cp, 0, sizeof(*cp));

	cp->handle = adv->handle;

	if (enable) {
		cp->enable = BT_HCI_LE_SET_PER_ADV_ENABLE_ENABLE;

		if (atomic_test_bit(adv->flags, BT_PER_ADV_INCLUDE_ADI)) {
			cp->enable |= BT_HCI_LE_SET_PER_ADV_ENABLE_ADI;
		}
	} else {
		cp->enable = 0U;
	}

	bt_hci_cmd_state_set_init(buf, &state, adv->flags,
				  BT_PER_ADV_ENABLED, enable);

	err = bt_hci_cmd_send_sync(BT_HCI_OP_LE_SET_PER_ADV_ENABLE, net_buf_take_plain(&buf), NULL);
	if (err) {
		return err;
	}

	return 0;
}

int bt_le_per_adv_start(struct bt_le_ext_adv *adv)
{
	return bt_le_per_adv_enable(adv, true);
}

int bt_le_per_adv_stop(struct bt_le_ext_adv *adv)
{
	return bt_le_per_adv_enable(adv, false);
}

#if defined(CONFIG_BT_PER_ADV_RSP)
void bt_hci_le_per_adv_subevent_data_request(struct net_buf *buf)
{
	struct bt_hci_evt_le_per_adv_subevent_data_request *evt;
	struct bt_le_per_adv_data_request request;
	struct bt_le_ext_adv *adv;

	if (buf->len < sizeof(struct bt_hci_evt_le_per_adv_subevent_data_request)) {
		LOG_ERR("Invalid data request");

		return;
	}

	evt = net_buf_pull_mem(buf, sizeof(struct bt_hci_evt_le_per_adv_subevent_data_request));
	adv = bt_hci_adv_lookup_handle(evt->adv_handle);
	if (!adv) {
		LOG_ERR("Unknown advertising handle %d", evt->adv_handle);

		return;
	}

	request.start = evt->subevent_start;
	request.count = evt->subevent_data_count;

	if (adv->cb && adv->cb->pawr_data_request) {
		adv->cb->pawr_data_request(adv, &request);
	}
}

#if defined(CONFIG_BT_PER_ADV_RSP_REASSEMBLY)
static void pawr_rsp_reassembly_reset(struct pawr_rsp_reassembly *reassembly)
{
	net_buf_simple_reset(&reassembly->buf);
	reassembly->report_truncated = false;
}

static bool pawr_rsp_reassembly_active(const struct pawr_rsp_reassembly *reassembly)
{
	return reassembly->buf.len != 0 || reassembly->report_truncated;
}
#endif /* CONFIG_BT_PER_ADV_RSP_REASSEMBLY */

void bt_hci_le_per_adv_response_report(struct net_buf *buf)
{
	struct bt_hci_evt_le_per_adv_response_report *evt;
	struct bt_hci_evt_le_per_adv_response *response;
	struct bt_le_ext_adv *adv;
	struct bt_le_per_adv_response_info info;
	struct net_buf_simple data;

	if (buf->len < sizeof(struct bt_hci_evt_le_per_adv_response_report)) {
		LOG_ERR("Invalid response report");

		return;
	}

	evt = net_buf_pull_mem(buf, sizeof(struct bt_hci_evt_le_per_adv_response_report));
	adv = bt_hci_adv_lookup_handle(evt->adv_handle);
	if (!adv) {
		LOG_ERR("Unknown advertising handle %d", evt->adv_handle);

		return;
	}

	info.subevent = evt->subevent;
	info.tx_status = evt->tx_status;

	for (uint8_t i = 0; i < evt->num_responses; i++) {
		if (buf->len < sizeof(struct bt_hci_evt_le_per_adv_response)) {
			LOG_ERR("Invalid response report");

			return;
		}

		response = net_buf_pull_mem(buf, sizeof(struct bt_hci_evt_le_per_adv_response));
		info.tx_power = response->tx_power;
		info.rssi = response->rssi;
		info.cte_type = bt_get_df_cte_type(response->cte_type);
		info.response_slot = response->response_slot;

		if (buf->len < response->data_length) {
			LOG_ERR("Invalid response report");

			return;
		}

#if defined(CONFIG_BT_PER_ADV_RSP_REASSEMBLY)
		if (pawr_rsp_reassembly_active(&adv->pawr_rsp_reassembly) &&
		    (adv->pawr_rsp_reassembly.subevent != info.subevent ||
		     adv->pawr_rsp_reassembly.response_slot != info.response_slot)) {
			/* A partial chain is buffered (or was truncated) for a
			 * different response. Discard its state and start
			 * reassembling the new one.
			 */
			LOG_WRN("Response reassembly interrupted, discarding");
			pawr_rsp_reassembly_reset(&adv->pawr_rsp_reassembly);
		}
#endif

		if (response->data_status == BT_HCI_LE_ADV_EVT_TYPE_DATA_STATUS_PARTIAL) {
#if defined(CONFIG_BT_PER_ADV_RSP_REASSEMBLY)
			if (net_buf_simple_tailroom(&adv->pawr_rsp_reassembly.buf) <
			    response->data_length) {
				/* The fragment does not fit. Mark the chain truncated so
				 * the remaining fragments, including the terminating
				 * COMPLETE fragment, are dropped instead of reported.
				 */
				LOG_WRN("Response reassembly buffer overflow, discarding");
				net_buf_simple_reset(&adv->pawr_rsp_reassembly.buf);
				adv->pawr_rsp_reassembly.subevent = info.subevent;
				adv->pawr_rsp_reassembly.response_slot = info.response_slot;
				adv->pawr_rsp_reassembly.report_truncated = true;
				(void)net_buf_pull_mem(buf, response->data_length);
			} else {
				/* Record the response identity on the first fragment and
				 * buffer the data. The reassembled data is only reported
				 * once the matching COMPLETE report arrives.
				 */
				adv->pawr_rsp_reassembly.subevent = info.subevent;
				adv->pawr_rsp_reassembly.response_slot = info.response_slot;
				net_buf_simple_add_mem(&adv->pawr_rsp_reassembly.buf,
						       net_buf_pull_mem(buf, response->data_length),
						       response->data_length);
			}
#else
			LOG_WRN("Incomplete response report received, discarding");
			(void)net_buf_pull_mem(buf, response->data_length);
#endif /* CONFIG_BT_PER_ADV_RSP_REASSEMBLY */
		} else if (response->data_status == BT_HCI_LE_ADV_EVT_TYPE_DATA_STATUS_RX_FAILED) {
#if defined(CONFIG_BT_PER_ADV_RSP_REASSEMBLY)
			/* Reception failed, drop any partial chain in progress. */
			pawr_rsp_reassembly_reset(&adv->pawr_rsp_reassembly);
#endif /* CONFIG_BT_PER_ADV_RSP_REASSEMBLY */
			(void)net_buf_pull_mem(buf, response->data_length);

			if (adv->cb && adv->cb->pawr_response) {
				adv->cb->pawr_response(adv, &info, NULL);
			}
		} else if (response->data_status == BT_HCI_LE_ADV_EVT_TYPE_DATA_STATUS_COMPLETE) {
#if defined(CONFIG_BT_PER_ADV_RSP_REASSEMBLY)
			if (adv->pawr_rsp_reassembly.report_truncated ||
			    net_buf_simple_tailroom(&adv->pawr_rsp_reassembly.buf) <
				    response->data_length) {
				/* The chain was already truncated, or the final fragment
				 * does not fit. Drop the chain instead of reporting a
				 * partial response as if it were complete.
				 */
				LOG_WRN("Response reassembly buffer overflow, discarding");
				(void)net_buf_pull_mem(buf, response->data_length);
			} else if (adv->pawr_rsp_reassembly.buf.len != 0) {
				/* Final fragment of a buffered chain. */
				net_buf_simple_add_mem(&adv->pawr_rsp_reassembly.buf,
						       net_buf_pull_mem(buf, response->data_length),
						       response->data_length);

				if (adv->cb && adv->cb->pawr_response) {
					adv->cb->pawr_response(adv, &info,
							       &adv->pawr_rsp_reassembly.buf);
				}
			} else {
				/* Self-contained COMPLETE, no buffered chain. */
				net_buf_simple_init_with_data(
					&data, net_buf_pull_mem(buf, response->data_length),
					response->data_length);

				if (adv->cb && adv->cb->pawr_response) {
					adv->cb->pawr_response(adv, &info, &data);
				}
			}

			pawr_rsp_reassembly_reset(&adv->pawr_rsp_reassembly);
#else
			net_buf_simple_init_with_data(&data,
						      net_buf_pull_mem(buf, response->data_length),
						      response->data_length);

			if (adv->cb && adv->cb->pawr_response) {
				adv->cb->pawr_response(adv, &info, &data);
			}
#endif /* CONFIG_BT_PER_ADV_RSP_REASSEMBLY */
		} else {
			LOG_ERR("Invalid data status %d", response->data_status);
			(void)net_buf_pull_mem(buf, response->data_length);
		}
	}
}
#endif /* CONFIG_BT_PER_ADV_RSP */

#if defined(CONFIG_BT_PER_ADV_SYNC_TRANSFER_SENDER)
int bt_le_per_adv_set_info_transfer(const struct bt_le_ext_adv *adv,
				    const struct bt_conn *conn,
				    uint16_t service_data)
{
	struct bt_hci_cp_le_per_adv_set_info_transfer *cp;
	struct net_buf *buf;


	if (!BT_FEAT_LE_EXT_PER_ADV(bt_dev.le.features)) {
		return -ENOTSUP;
	} else if (!BT_FEAT_LE_PAST_SEND(bt_dev.le.features)) {
		return -ENOTSUP;
	}

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	(void)memset(cp, 0, sizeof(*cp));

	cp->conn_handle = sys_cpu_to_le16(conn->handle);
	cp->adv_handle = adv->handle;
	cp->service_data = sys_cpu_to_le16(service_data);

	return bt_hci_cmd_send_sync(BT_HCI_OP_LE_PER_ADV_SET_INFO_TRANSFER,
				    net_buf_take_plain(&buf), NULL);
}
#endif /* CONFIG_BT_PER_ADV_SYNC_TRANSFER_SENDER */
#endif /* CONFIG_BT_PER_ADV */

#if defined(CONFIG_BT_EXT_ADV)
#if defined(CONFIG_BT_BROADCASTER)
#if defined(CONFIG_BT_CONN) && (CONFIG_BT_EXT_ADV_MAX_ADV_SET > 1)
/* Removes a cached connection complete event and moves the ones after it up.
 * As enh_conn_complete() stores an event in the first free entry, the events
 * stay in the order in which they came, and the first event with a handle is
 * the oldest one. Two cached events can have the same handle when the
 * controller reports a disconnection ahead of the terminated event and gives
 * the handle to the next connection:
 *
 * 1. LE Enhanced Connection Complete, handle H, connection to set A (cached)
 * 2. Disconnection Complete, handle H (the cached event keeps the reason)
 * 3. LE Enhanced Connection Complete, handle H, connection to set B (cached)
 * 4. LE Advertising Set Terminated, set A, handle H (takes event 1)
 * 5. LE Advertising Set Terminated, set B, handle H (takes event 3)
 */
static void cached_conn_complete_remove(size_t index)
{
	const size_t last_index = ARRAY_SIZE(bt_dev.cached_conn_complete) - 1U;
	struct bt_dev_cached_conn_complete *conn_complete = &bt_dev.cached_conn_complete[index];

	(void)memmove(conn_complete, conn_complete + 1,
		      (last_index - index) * sizeof(*conn_complete));
	bt_dev.cached_conn_complete[last_index].valid = false;
}

/* Nothing will take a connection complete event that waits for a set that is gone */
static void cached_conn_complete_drop(const struct bt_hci_evt_le_adv_set_terminated *evt)
{
	ARRAY_FOR_EACH(bt_dev.cached_conn_complete, i) {
		if (evt->status == BT_HCI_ERR_SUCCESS && bt_dev.cached_conn_complete[i].valid &&
		    bt_dev.cached_conn_complete[i].evt.handle == evt->conn_handle) {
			cached_conn_complete_remove(i);
			break;
		}
	}
}
#else
static void cached_conn_complete_drop(const struct bt_hci_evt_le_adv_set_terminated *evt)
{
	ARG_UNUSED(evt);
}
#endif

static void adv_set_terminated(struct bt_le_ext_adv *adv,
			       const struct bt_hci_evt_le_adv_set_terminated *evt)
{
	uint16_t conn_handle = sys_le16_to_cpu(evt->conn_handle);
	uint8_t disconnect_reason = BT_HCI_ERR_SUCCESS;
	/* A cached connection complete event waited for this event */
	bool has_cached_event = false;
	/* The connection that the cached event set up */
	struct bt_conn *cached_conn = NULL;
#if defined(CONFIG_BT_CONN) && (CONFIG_BT_EXT_ADV_MAX_ADV_SET > 1)
	bool was_adv_enabled;
#endif

	bt_le_lim_adv_cancel_timeout(adv);

#if defined(CONFIG_BT_CONN) && (CONFIG_BT_EXT_ADV_MAX_ADV_SET > 1)
	was_adv_enabled = atomic_test_bit(adv->flags, BT_ADV_ENABLED);
#endif

	atomic_clear_bit(adv->flags, BT_ADV_ENABLED);
	/* A set whose pause failed advertises until it ends here: nothing is left to resume */
	atomic_clear_bit(adv->flags, BT_ADV_PAUSED_FOR_RPA_UPDATE);

#if defined(CONFIG_BT_CONN) && (CONFIG_BT_EXT_ADV_MAX_ADV_SET > 1)
	bt_dev.adv_conn_id = adv->id;
	ARRAY_FOR_EACH(bt_dev.cached_conn_complete, i) {
		if (bt_dev.cached_conn_complete[i].valid &&
		    bt_dev.cached_conn_complete[i].evt.handle == evt->conn_handle) {
			has_cached_event = true;
			if (was_adv_enabled) {
				/* Process the cached connection complete event with the
				 * advertising set context.
				 *
				 * If the advertiser has been stopped before the connection
				 * complete event has been raised to the application, we
				 * discard the event.
				 */
				disconnect_reason =
					bt_dev.cached_conn_complete[i].disconnect_reason;
				cached_conn = bt_hci_le_enh_conn_complete(
					&bt_dev.cached_conn_complete[i].evt, adv,
					disconnect_reason);
			}
			cached_conn_complete_remove(i);
			break;
		}
	}
#endif

	if (evt->status && IS_ENABLED(CONFIG_BT_PERIPHERAL) &&
	    atomic_test_bit(adv->flags, BT_ADV_CONNECTABLE)) {
		/* This will call connected callback for high duty cycle
		 * directed advertiser timeout.
		 */
		le_adv_stop_free_conn(adv, evt->status);
	}

	if (IS_ENABLED(CONFIG_BT_CONN) && !evt->status) {
		struct bt_conn *conn = NULL;

		/* After a disconnection reported ahead of this event, a later
		 * connection can hold the handle too. With a cached connection
		 * complete event, the connection is the one that the event set
		 * up, and there is none if the event was dropped.
		 */
		if (cached_conn != NULL) {
			conn = bt_conn_ref(cached_conn);
		} else if (!has_cached_event) {
			conn = bt_conn_lookup_handle(conn_handle, BT_CONN_TYPE_LE);
		} else {
			/* The cached event was dropped */
		}

		if (conn) {
			if (IS_ENABLED(CONFIG_BT_PRIVACY) &&
			    !atomic_test_bit(adv->flags, BT_ADV_USE_IDENTITY)) {
				/* Set Responder address unless already set */
				conn->le.resp_addr.type = BT_ADDR_LE_RANDOM;
				if (bt_addr_eq(&conn->le.resp_addr.a, BT_ADDR_ANY)) {
					bt_addr_copy(&conn->le.resp_addr.a,
						     &adv->adv_addr.a);
				}
			} else if (adv->options & BT_LE_ADV_OPT_USE_NRPA) {
				bt_addr_le_copy(&conn->le.resp_addr,
						&adv->adv_addr);
			} else {
				bt_addr_le_copy(&conn->le.resp_addr,
					&bt_dev.id_addr[conn->id]);
			}

			if (adv->cb && adv->cb->connected) {
				struct bt_le_ext_adv_connected_info info = {
					.conn = conn,
				};

				adv->cb->connected(adv, &info);
			}

			bt_conn_unref(conn);
		}
	}

	if (atomic_test_and_clear_bit(adv->flags, BT_ADV_LIMITED)) {
		bt_id_adv_limited_stopped(adv);

#if defined(CONFIG_BT_SMP)
		bt_id_pending_keys_update();
#endif

		/* Status success means a connection, not the limit, ended advertising */
		if (evt->status != BT_HCI_ERR_SUCCESS && adv->cb != NULL && adv->cb->sent != NULL) {
			struct bt_le_ext_adv_sent_info info = {
				.num_sent = evt->num_completed_ext_adv_evts,
			};

			adv->cb->sent(adv, &info);
		}
	}

	if (adv == bt_dev.adv) {
		bt_le_adv_delete_legacy();
	}

	if (IS_ENABLED(CONFIG_BT_CONN) && cached_conn != NULL) {
		if (disconnect_reason != BT_HCI_ERR_SUCCESS) {
			/* The controller reported the disconnection ahead of this event */
			bt_hci_conn_disconnected(cached_conn, disconnect_reason);
		} else {
			bt_conn_unref(cached_conn);
		}
	}
}

void bt_hci_le_adv_set_terminated(struct net_buf *buf)
{
	struct bt_hci_evt_le_adv_set_terminated *evt;
	struct bt_le_ext_adv *adv;

	evt = (void *)buf->data;
	adv = bt_hci_adv_lookup_handle(evt->adv_handle);

	LOG_DBG("status 0x%02x %s adv_handle %u conn_handle 0x%02x num %u", evt->status,
		bt_hci_err_to_str(evt->status), evt->adv_handle, sys_le16_to_cpu(evt->conn_handle),
		evt->num_completed_ext_adv_evts);

	if (adv == NULL) {
		LOG_ERR("No valid adv for handle %u", evt->adv_handle);
		cached_conn_complete_drop(evt);
		return;
	}

	if (bt_drv_quirk_no_adv_term_on_dir_timeout() && evt->status == BT_HCI_ERR_ADV_TIMEOUT &&
	    adv_is_high_duty_dir(adv)) {
		/* The connection complete event ends the set too, so the quirk must not be set */
		LOG_WRN("Set terminated despite the no-adv-term-on-dir-timeout quirk");
	}

	adv_set_terminated(adv, evt);
}

void bt_le_adv_high_duty_timeout(void)
{
	struct bt_hci_evt_le_adv_set_terminated evt = {
		.status = BT_HCI_ERR_ADV_TIMEOUT,
		/* No connection was created, so no valid handle */
		.conn_handle = sys_cpu_to_le16(UINT16_MAX),
	};
	struct bt_le_ext_adv *adv;

	adv = adv_high_duty_dir_lookup();
	if (adv == NULL) {
		LOG_DBG("No high duty cycle directed advertising set");
		return;
	}

	LOG_DBG("adv_handle %u", adv->handle);

	evt.adv_handle = adv->handle;

	adv_set_terminated(adv, &evt);
}

void bt_hci_le_scan_req_received(struct net_buf *buf)
{
	struct bt_hci_evt_le_scan_req_received *evt;
	struct bt_le_ext_adv *adv;

	evt = (void *)buf->data;
	adv = bt_hci_adv_lookup_handle(evt->handle);

	LOG_DBG("handle %u peer %s%s", evt->handle, bt_addr_le_str(&evt->addr),
		bt_addr_le_is_resolved(&evt->addr) ? " (resolved)" : "");

	if (!adv) {
		LOG_ERR("No valid adv");
		return;
	}

	if (adv->cb && adv->cb->scanned) {
		struct bt_le_ext_adv_scanned_info info;
		bt_addr_le_t id_addr;

		if (bt_addr_le_is_resolved(&evt->addr)) {
			bt_addr_le_copy_resolved(&id_addr, &evt->addr);
		} else {
			bt_addr_le_copy(&id_addr,
					bt_lookup_id_addr(adv->id, &evt->addr));
		}

		info.addr = &id_addr;
		adv->cb->scanned(adv, &info);
	}
}
#endif /* defined(CONFIG_BT_BROADCASTER) */
#endif /* defined(CONFIG_BT_EXT_ADV) */
