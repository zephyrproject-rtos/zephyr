/*
 * Copyright (c) 2021 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @brief Generic double buffer state.
 *
 * The structure tracks which element of a double buffer is in use. The user keeps the elements
 * in an array of DOUBLE_BUFFER_SIZE and accesses them by the indexes that the functions return.
 */
struct dbuf_hdr {
	/* The current element that is in use. */
	uint8_t volatile first;
	/* Last enqueued element. It will be used after buffer is swapped. */
	uint8_t last;
};

/**
 * @brief Allocate element in double buffer.
 *
 * The function provides index of new element that may be modified by the user.
 * For consecutive calls it always returns the same index until buffer is swapped
 * by dbuf_latest_get operation.
 *
 * @param hdr Pointer to double buffer header.
 *
 * @return Index of new element.
 */
uint8_t dbuf_alloc(struct dbuf_hdr *hdr);

/**
 * @brief Provides index of last enqueued element.
 *
 * @param hdr Pointer to double buffer header.
 *
 * @return Index of last enqueued element.
 */
static inline uint8_t dbuf_peek(const struct dbuf_hdr *hdr)
{
	return hdr->last;
}

/**
 * @brief  Enqueue new element for buffer swap.
 *
 * @param hdr Pointer to double buffer header.
 * @param idx Index of element to be swapped.
 */
static inline void dbuf_enqueue(struct dbuf_hdr *hdr, uint8_t idx)
{
	hdr->last = idx;
}

/**
 * @brief Get latest element in buffer.
 *
 * Latest enqueued element is pointed by last member of dbuf_hdr.
 * If it points to a different index than member first, then buffer will be
 * swapped and @p is_modified will be set to true.
 *
 * Index of latest element is returned.
 *
 * @param[in] hdr Pointer to double buffer header.
 * @param[out] is_modified Pointer to return information if buffer was swapped.
 *
 * @return Index of latest enqueued buffer element.
 */
uint8_t dbuf_latest_get(struct dbuf_hdr *hdr, uint8_t *is_modified);

/**
 * @brief Returns index of the current element, the one after last swap operation.
 *
 * The function provides index of element that is pointed by member first of dbuf_hdr.
 * Returned value always points to latest one, that was swapped after most recent call to
 * dbuf_latest_get. The index will be the same as the one stored in last if the dbuf_alloc
 * is not called after last dbuf_latest_get call.
 *
 * @param hdr Pointer to double buffer header.

 * @return Index of element after last buffer swap.
 */
static inline uint8_t dbuf_curr_get(const struct dbuf_hdr *hdr)
{
	return hdr->first;
}

/**
 * @brief Return information whether new element was enqueued to a buffer.
 *
 * @param hdr Pointer to double buffer header.
 *
 * @return True if there were new element enqueued, false in other case.
 */
static inline bool dbuf_is_modified(const struct dbuf_hdr *hdr)
{
	return hdr->first != hdr->last;
}
