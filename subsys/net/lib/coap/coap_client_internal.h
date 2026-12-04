/*
 * Copyright (c) 2026 Basalte bv
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SUBSYS_NET_LIB_COAP_CLIENT_INTERNAL_H_
#define ZEPHYR_SUBSYS_NET_LIB_COAP_CLIENT_INTERNAL_H_

#include <errno.h>
#include <string.h>

#include <zephyr/net/coap.h>

static inline int coap_client_prepare_block2(struct coap_packet *request,
					     struct coap_block_context *ctx, uint32_t *offset,
					     uint32_t start, uint16_t size,
					     enum coap_block_size default_size, bool tcp)
{
	struct coap_option options[2];
	enum coap_block_size block_size = default_size;
	uint32_t option_offset = 0;
	int count;

	count = coap_find_options(request, COAP_OPTION_BLOCK2, options, ARRAY_SIZE(options));
	if (count < 0 || count > 1) {
		return -EINVAL;
	}

	if (size != 0U && (size < 16U || size > 1024U || (size & (size - 1U)) != 0U)) {
		return -EINVAL;
	}

	if (count == 1) {
		uint32_t value;
		uint16_t option_size;

		if (options[0].len > 3U) {
			return -EINVAL;
		}
		value = coap_option_value_to_int(&options[0]);
		block_size = GET_BLOCK_SIZE(value);
		if ((!tcp && block_size == COAP_BLOCK_BERT) || GET_MORE(value)) {
			return -EINVAL;
		}
		option_size = coap_block_size_to_bytes(block_size);
		option_offset = GET_BLOCK_NUM(value) * option_size;
		if ((start != 0U && start != option_offset) ||
		    (size != 0U && size != option_size)) {
			return -EINVAL;
		}
		start = option_offset;
	} else if (size != 0U) {
		block_size = coap_bytes_to_block_size(size);
	}

	if (start % coap_block_size_to_bytes(block_size) != 0U ||
	    start / coap_block_size_to_bytes(block_size) > 0xfffffU) {
		return -EINVAL;
	}

	coap_block_transfer_init(ctx, block_size, 0);
	ctx->current = start;
	*offset = start;
	if (count == 0 && (start != 0U || size != 0U)) {
		uint32_t value = (start / coap_block_size_to_bytes(block_size) << 4) |
				 block_size;

		return coap_append_option_int(request, COAP_OPTION_BLOCK2, value);
	}

	return 0;
}

/**
 * @brief Verify ETag consistency across the blocks of a block-wise response
 *
 * @rfc{7959,section-2.4} and @rfc{7959,section-2.6} require a client
 * reassembling a representation from a Block2 transfer to compare the ETag
 * option of each block when the server provides one. A change indicates the
 * blocks belong to different representations and reassembly must not
 * continue.
 *
 * On the first block the ETag (or its absence) is recorded. On subsequent
 * blocks it is compared against the recorded value; a change in value or
 * presence is a mismatch. Failing on a presence change is stricter than the
 * RFC's minimum, which only mandates comparing ETags the server provides: a
 * transfer mixing tagged and untagged blocks cannot be verified.
 *
 * @param response Response packet of the current block.
 * @param first_block True when this is the first block of a transfer.
 * @param etag Buffer of COAP_ETAG_MAX_LEN bytes holding the transfer's ETag.
 * @param etag_len Length of the stored ETag, 0 when the first block had none.
 *
 * @retval 0 ETag options are consistent so far.
 * @retval -EBADMSG ETag changed during the transfer.
 * @retval -EINVAL Response options could not be parsed.
 */
static inline int coap_client_check_etag(const struct coap_packet *response, bool first_block,
					 uint8_t *etag, uint8_t *etag_len)
{
	struct coap_option option = {0};
	int count;

	count = coap_find_options(response, COAP_OPTION_ETAG, &option, 1);
	if (count < 0) {
		return count;
	}

	/* RFC 7252: an option length outside the defined range is treated like
	 * an unrecognized option (section 5.4.3, stated for requests, applied
	 * to responses alike), and unrecognized elective options are silently
	 * ignored upon reception (section 5.4.1, not scoped to a direction).
	 */
	if (count > 0 && (option.len == 0U || option.len > COAP_ETAG_MAX_LEN)) {
		count = 0;
	}

	if (first_block) {
		*etag_len = (count > 0) ? option.len : 0U;
		memcpy(etag, option.value, *etag_len);
		return 0;
	}

	if (count == 0) {
		return (*etag_len == 0U) ? 0 : -EBADMSG;
	}

	if (option.len != *etag_len || memcmp(option.value, etag, option.len) != 0) {
		return -EBADMSG;
	}

	return 0;
}

#endif /* ZEPHYR_SUBSYS_NET_LIB_COAP_CLIENT_INTERNAL_H_ */
