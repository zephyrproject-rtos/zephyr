/*
 * Copyright (c) 2026 Intel Corporation.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Tests for the Intel ADSP DSP paging DMA: transfer shapes and alignments,
 * multi block transfers longer than one block can carry, IMR transfers in
 * both directions, concurrent channels, polled completion and runtime PM.
 */

#include <zephyr/cache.h>
#include <zephyr/drivers/dma.h>
#include <zephyr/kernel.h>
#include <zephyr/pm/device.h>
#include <zephyr/pm/device_runtime.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/ztest.h>

#include <adsp_memory.h>

#define DPDMA_NODE	DT_NODELABEL(dpdma0)
#define DPDMA_CHANNELS	DT_PROP(DPDMA_NODE, dma_channels)
#define DPDMA_COPY_ALIGN DT_PROP(DPDMA_NODE, dma_copy_alignment)

/* The smallest copy is a burst of two transfers of the widest supported size */
#define DATA_SIZE	(DPDMA_COPY_ALIGN / 2)

/* Largest block, BLOCK_TS is 17 bits in bytes */
#define MAX_BLOCK	ROUND_DOWN(BIT_MASK(17), 64)

#define GUARD		64
#define GUARD_BYTE	0xa5
#define BUF_SIZE	(160 * 1024)
#define MAX_BLOCKS	CONFIG_DMA_DW_LLI_POOL_SIZE

#define IMR_SCRATCH_OFFSET	0x400000
#define IMR_SCRATCH_SIZE	(4 * BUF_SIZE)

#define XFER_TIMEOUT	K_MSEC(100)

static const struct device *const dma = DEVICE_DT_GET(DPDMA_NODE);

static uint8_t src_buf[BUF_SIZE] __aligned(64);
static uint8_t dst_buf[DPDMA_CHANNELS][GUARD + BUF_SIZE + GUARD] __aligned(64);

struct xfer {
	struct dma_config cfg;
	struct dma_block_config blocks[MAX_BLOCKS];
	struct k_sem done;
	int status;
};

static struct xfer xfers[DPDMA_CHANNELS];

static uint32_t burst_override;

static uint8_t *imr_va;
static uintptr_t imr_pa;

static void xfer_callback(const struct device *dev, void *user_data, uint32_t channel,
			  int status)
{
	struct xfer *x = user_data;

	ARG_UNUSED(dev);
	ARG_UNUSED(channel);

	x->status = status;
	k_sem_give(&x->done);
}

static void fill(uint8_t *buf, size_t len, uint32_t seed)
{
	for (size_t i = 0; i < len; i++) {
		buf[i] = (uint8_t)(i * 7U + seed);
	}
}

/* Configure and start a copy split into blocks the controller can carry */
static int xfer_start(uint32_t channel, uintptr_t dst, uintptr_t src, size_t len,
		      uint32_t data_size, bool poll)
{
	struct xfer *x = &xfers[channel];
	uint32_t count = 0;
	int ret;

	memset(x, 0, sizeof(*x));
	k_sem_init(&x->done, 0, 1);
	x->status = -EINPROGRESS;

	while (len > 0U) {
		size_t size = MIN(len, MAX_BLOCK);

		if (count == MAX_BLOCKS) {
			return -ENOMEM;
		}

		x->blocks[count] = (struct dma_block_config) {
			.source_address = src,
			.dest_address = dst,
			.block_size = size,
		};
		if (count > 0U) {
			x->blocks[count - 1U].next_block = &x->blocks[count];
		}

		src += size;
		dst += size;
		len -= size;
		count++;
	}

	x->cfg = (struct dma_config) {
		.channel_direction = MEMORY_TO_MEMORY,
		.source_data_size = data_size,
		.dest_data_size = data_size,
		.source_burst_length = burst_override,
		.dest_burst_length = burst_override,
		.block_count = count,
		.head_block = &x->blocks[0],
		.dma_callback = poll ? NULL : xfer_callback,
		.user_data = x,
	};

	ret = dma_config(dma, channel, &x->cfg);
	if (ret != 0) {
		return ret;
	}

	return dma_start(dma, channel);
}

static int xfer_wait(uint32_t channel, bool poll)
{
	struct xfer *x = &xfers[channel];
	struct dma_status stat;
	int ret;

	if (poll) {
		int64_t end = k_uptime_get() + k_ticks_to_ms_ceil64(XFER_TIMEOUT.ticks);

		do {
			ret = dma_get_status(dma, channel, &stat);
			zassert_ok(ret, "get_status failed %d", ret);
		} while (stat.busy && k_uptime_get() < end);

		x->status = stat.busy ? -ETIMEDOUT : 0;
	} else if (k_sem_take(&x->done, XFER_TIMEOUT) != 0) {
		x->status = -ETIMEDOUT;
	}

	ret = dma_stop(dma, channel);

	return x->status != 0 ? x->status : ret;
}

static int copy(uint32_t channel, void *dst, const void *src, size_t len, uint32_t data_size)
{
	int ret = xfer_start(channel, (uintptr_t)dst, (uintptr_t)src, len, data_size, false);

	return ret != 0 ? ret : xfer_wait(channel, false);
}

/* Check a copied range and the guard bytes around it */
static bool check(const uint8_t *dst, const uint8_t *src, size_t len, size_t guard)
{
	for (size_t i = 0; i < guard; i++) {
		if (dst[-1 - (ptrdiff_t)i] != GUARD_BYTE || dst[len + i] != GUARD_BYTE) {
			TC_PRINT("guard overwritten at -%zu or +%zu\n", i + 1, i);
			return false;
		}
	}

	for (size_t i = 0; i < len; i++) {
		if (dst[i] != src[i]) {
			TC_PRINT("mismatch at %zu of %zu: %02x != %02x\n", i, len, dst[i],
				 src[i]);
			return false;
		}
	}

	return true;
}

static void *suite_setup(void)
{
	zassert_true(device_is_ready(dma), "DPDMA not ready");

	if (!ace_imr_used() || ace_imr_get_mem_size() < IMR_SCRATCH_OFFSET + IMR_SCRATCH_SIZE) {
		TC_PRINT("IMR not available, IMR tests are skipped\n");
		return NULL;
	}

	imr_pa = L3_MEM_BASE_ADDR + IMR_SCRATCH_OFFSET;
#ifdef CONFIG_MMU
	device_map((mm_reg_t *)&imr_va, imr_pa, IMR_SCRATCH_SIZE, K_MEM_CACHE_NONE);
#else
	imr_va = sys_cache_uncached_ptr_get((void __sparse_cache *)imr_pa);
#endif
	TC_PRINT("IMR scratch at %#lx mapped at %p\n", imr_pa, imr_va);

	return NULL;
}

static void before(void *fixture)
{
	ARG_UNUSED(fixture);

	burst_override = 0;
	memset(dst_buf, GUARD_BYTE, sizeof(dst_buf));
}

static void after(void *fixture)
{
	ARG_UNUSED(fixture);

#ifdef CONFIG_PM_DEVICE_RUNTIME
	enum pm_device_state state;

	/* Every test must leave the controller unused */
	zassert_equal(pm_device_runtime_usage(dma), 0, "usage %d",
		      pm_device_runtime_usage(dma));
	zassert_ok(pm_device_state_get(dma, &state));
	zassert_equal(state, PM_DEVICE_STATE_SUSPENDED, "state %d", state);
#endif
}

static void copy_checked(uint8_t *dst, const uint8_t *src, uint32_t len)
{
	memset(dst_buf[0], GUARD_BYTE, sizeof(dst_buf[0]));
	zassert_ok(copy(0, dst, src, len, DATA_SIZE), "burst %u dst %p src %p len %u",
		   burst_override * DATA_SIZE, dst, src, len);
	zassert_true(check(dst, src, len, GUARD), "burst %u dst %p src %p len %u",
		     burst_override * DATA_SIZE, dst, src, len);
}

/* Copies with every burst length at every address alignment of that burst */
ZTEST(dpdma, test_alignment)
{
	static const uint32_t offs[] = {0, 4, 8, 16, 32, 48, 56, 60};
	static const uint32_t lens[] = {64, 128, 448, KB(4), KB(4) + 64};
	uint8_t *dst = &dst_buf[0][GUARD];

	fill(src_buf, BUF_SIZE, 1);

	for (uint32_t burst = 2; burst * DATA_SIZE <= 64; burst *= 2) {
		const uint32_t bytes = burst * DATA_SIZE;
		uint32_t n = 0;

		burst_override = burst;

		ARRAY_FOR_EACH(offs, s) {
			ARRAY_FOR_EACH(offs, d) {
				if ((offs[s] | offs[d]) % bytes != 0U) {
					continue;
				}

				ARRAY_FOR_EACH(lens, l) {
					copy_checked(dst + offs[d], src_buf + offs[s], lens[l]);
					n++;
				}
			}
		}

		TC_PRINT("%u byte bursts: %u copies\n", bytes, n);
	}

	/* The driver picks the longest burst every block is aligned to */
	burst_override = 0;
	ARRAY_FOR_EACH(offs, s) {
		ARRAY_FOR_EACH(offs, d) {
			const uint32_t len = KB(1) + 2 * DATA_SIZE;

			if ((offs[s] | offs[d]) % (2 * DATA_SIZE) != 0U) {
				/* Not aligned to any burst of more than one transfer */
				zassert_equal(copy(0, dst + offs[d], src_buf + offs[s], len,
						   DATA_SIZE),
					      -EINVAL, "auto burst src +%u dst +%u", offs[s],
					      offs[d]);
				continue;
			}

			copy_checked(dst + offs[d], src_buf + offs[s], len);
		}
	}
}

/* The smallest copy, a single burst of two transfers */
ZTEST(dpdma, test_smallest)
{
	uint8_t *dst = &dst_buf[0][GUARD];

	fill(src_buf, BUF_SIZE, 2);

	for (uint32_t off = 0; off < 256; off += 2 * DATA_SIZE) {
		memset(dst_buf[0], GUARD_BYTE, sizeof(dst_buf[0]));
		zassert_ok(copy(0, dst + off, src_buf + off, 2 * DATA_SIZE, DATA_SIZE),
			   "offset %u", off);
		zassert_true(check(dst + off, src_buf + off, 2 * DATA_SIZE, GUARD), "offset %u",
			     off);
	}

	/* Single transfers are not supported */
	zassert_equal(copy(0, dst, src_buf, DATA_SIZE, DATA_SIZE), -EINVAL);
}

/* A copy longer than one block, split into a linked list */
ZTEST(dpdma, test_multi_block)
{
	uint8_t *dst = &dst_buf[0][GUARD];

	fill(src_buf, BUF_SIZE, 2);

	zassert_ok(copy(0, dst, src_buf, BUF_SIZE, DATA_SIZE));
	zassert_true(check(dst, src_buf, BUF_SIZE, GUARD));
}

/* Copies through the cached alias of SRAM with cache maintenance */
ZTEST(dpdma, test_cached_alias)
{
	uint8_t __sparse_cache *src = sys_cache_cached_ptr_get(src_buf);
	uint8_t __sparse_cache *dst = sys_cache_cached_ptr_get(&dst_buf[0][GUARD]);

	void __sparse_cache *dst_line = sys_cache_cached_ptr_get(dst_buf[0]);

	fill((uint8_t *)src, BUF_SIZE, 3);
	sys_cache_data_flush_range((void *)src, BUF_SIZE);

	/*
	 * Leave a different pattern in the cached destination: the copy is only
	 * seen if the cache is invalidated after it.
	 */
	sys_cache_data_flush_and_invd_range((void *)dst_line, sizeof(dst_buf[0]));
	memset((uint8_t *)dst, 0, BUF_SIZE);
	sys_cache_data_flush_range((void *)dst, BUF_SIZE);

	zassert_ok(copy(0, (void *)dst, (void *)src, BUF_SIZE, DATA_SIZE));

	sys_cache_data_invd_range((void *)dst_line, sizeof(dst_buf[0]));
	zassert_true(check((uint8_t *)dst, (uint8_t *)src, BUF_SIZE, GUARD));
}

/* SRAM to IMR and back on every channel */
ZTEST(dpdma, test_imr_round_trip)
{
	if (imr_va == NULL) {
		ztest_test_skip();
	}

	for (uint32_t ch = 0; ch < DPDMA_CHANNELS; ch++) {
		uint8_t *dst = &dst_buf[ch][GUARD];

		fill(src_buf, BUF_SIZE, 4 + ch);
		memset(imr_va, 0, BUF_SIZE);

		zassert_ok(copy(ch, (void *)imr_pa, src_buf, BUF_SIZE, DATA_SIZE));
		zassert_mem_equal(imr_va, src_buf, BUF_SIZE, "IMR write on channel %u", ch);

		zassert_ok(copy(ch, dst, (void *)imr_pa, BUF_SIZE, DATA_SIZE));
		zassert_true(check(dst, src_buf, BUF_SIZE, GUARD), "IMR read on channel %u", ch);
	}
}

/* Two channels at the same time with every combination of SRAM and IMR */
ZTEST(dpdma, test_concurrent)
{
	uint8_t *const sram_dst[2] = {&dst_buf[0][GUARD], &dst_buf[1][GUARD]};
	uint8_t *dst[2];
	uintptr_t src[2];

	if (imr_va == NULL || DPDMA_CHANNELS < 2) {
		ztest_test_skip();
	}

	fill(src_buf, BUF_SIZE, 6);
	memcpy(imr_va, src_buf, BUF_SIZE);
	memcpy(imr_va + BUF_SIZE, src_buf, BUF_SIZE);

	/* Bit 2 * ch of the pattern selects an IMR source, bit 2 * ch + 1 an IMR destination */
	for (uint32_t pattern = 0; pattern < 16; pattern++) {
		int64_t start = k_uptime_get();

		for (int i = 0; i < 10; i++) {
			for (uint32_t ch = 0; ch < 2; ch++) {
				src[ch] = (pattern & BIT(2 * ch)) != 0U ? imr_pa + ch * BUF_SIZE
									  : (uintptr_t)src_buf;
				dst[ch] = (pattern & BIT(2 * ch + 1)) != 0U
						  ? imr_va + (2 + ch) * BUF_SIZE
						  : sram_dst[ch];
				memset(dst[ch], 0, BUF_SIZE);
			}

			for (uint32_t ch = 0; ch < 2; ch++) {
				uintptr_t to = dst[ch] == sram_dst[ch]
						       ? (uintptr_t)dst[ch]
						       : imr_pa + (2 + ch) * BUF_SIZE;

				zassert_ok(xfer_start(ch, to, src[ch], BUF_SIZE, DATA_SIZE, false));
			}

			for (uint32_t ch = 0; ch < 2; ch++) {
				zassert_ok(xfer_wait(ch, false),
					   "pattern %#x iteration %d channel %u", pattern, i, ch);
				zassert_mem_equal(dst[ch], src_buf, BUF_SIZE,
						  "pattern %#x iteration %d channel %u", pattern, i,
						  ch);
			}
		}

		TC_PRINT("pattern %#x: %lld ms\n", pattern, k_uptime_get() - start);
	}
}

/* Completion found by polling, and the channel configured again afterwards */
ZTEST(dpdma, test_polled)
{
	uint8_t *dst = &dst_buf[0][GUARD];

	for (int i = 0; i < 4; i++) {
		fill(src_buf, BUF_SIZE, 7 + i);

		zassert_ok(xfer_start(0, (uintptr_t)dst, (uintptr_t)src_buf, BUF_SIZE, DATA_SIZE,
				      true));
		zassert_ok(xfer_wait(0, true));
		zassert_true(check(dst, src_buf, BUF_SIZE, GUARD));
	}
}

/* A new transfer configured and started after a completion, without a stop in between */
ZTEST(dpdma, test_restart_without_stop)
{
	uint8_t *dst = &dst_buf[0][GUARD];

	fill(src_buf, BUF_SIZE, 8);

	for (int i = 0; i < 8; i++) {
		struct xfer *x = &xfers[0];

		zassert_ok(xfer_start(0, (uintptr_t)dst, (uintptr_t)src_buf, KB(4) * (i + 1),
				      DATA_SIZE, false));
		zassert_ok(k_sem_take(&x->done, XFER_TIMEOUT));
		zassert_ok(x->status);
	}

	zassert_ok(dma_stop(dma, 0));
	zassert_true(check(dst, src_buf, KB(4) * 8, 0));
}

/* Configurations the controller cannot perform are rejected */
ZTEST(dpdma, test_invalid_config)
{
	struct dma_block_config block = {
		.source_address = (uintptr_t)src_buf,
		.dest_address = (uintptr_t)&dst_buf[0][GUARD],
		.block_size = 0,
	};
	struct dma_config cfg = {
		.channel_direction = MEMORY_TO_MEMORY,
		.source_data_size = DATA_SIZE,
		.dest_data_size = DATA_SIZE,
		.block_count = 1,
		.head_block = &block,
	};

	zassert_equal(dma_config(dma, 0, &cfg), -EINVAL, "zero sized block");

	block.block_size = MAX_BLOCK + 64;
	zassert_equal(dma_config(dma, 0, &cfg), -EINVAL, "oversized block");

	block.block_size = KB(4);
	zassert_equal(dma_config(dma, DPDMA_CHANNELS, &cfg), -EINVAL, "channel out of range");

	cfg.source_data_size = 64;
	cfg.dest_data_size = 64;
	zassert_equal(dma_config(dma, 0, &cfg), -EINVAL, "data size too large");

	cfg.source_data_size = DATA_SIZE;
	cfg.dest_data_size = DATA_SIZE;
	cfg.source_burst_length = 64;
	cfg.dest_burst_length = 64;
	zassert_equal(dma_config(dma, 0, &cfg), -EINVAL, "burst too long");

	cfg.source_burst_length = 0;
	cfg.dest_burst_length = 0;
	block.block_size = DPDMA_COPY_ALIGN + DATA_SIZE;
	zassert_equal(dma_config(dma, 0, &cfg), -EINVAL, "partial burst");

	block.block_size = 2 * DATA_SIZE;
	cfg.source_burst_length = 1;
	cfg.dest_burst_length = 1;
	zassert_equal(dma_config(dma, 0, &cfg), -EINVAL, "several single transfers");

	cfg.source_burst_length = 0;
	cfg.dest_burst_length = 0;
	block.block_size = KB(4);
	block.dest_address += DATA_SIZE / 2;
	zassert_equal(dma_config(dma, 0, &cfg), -EINVAL, "unaligned address");

	block.dest_address -= DATA_SIZE / 2;
	cfg.channel_direction = PERIPHERAL_TO_MEMORY;
	zassert_equal(dma_config(dma, 0, &cfg), -ENOTSUP, "peripheral transfer");

	zassert_equal(dma_start(dma, DPDMA_CHANNELS), -EINVAL, "start out of range");
	zassert_equal(dma_stop(dma, DPDMA_CHANNELS), -EINVAL, "stop out of range");
}

/* Channels handed out by dma_request_channel() exist on the controller */
ZTEST(dpdma, test_request_channel)
{
	int channels[DPDMA_CHANNELS];

	for (int i = 0; i < DPDMA_CHANNELS; i++) {
		channels[i] = dma_request_channel(dma, NULL);
		zassert_true(channels[i] >= 0 && channels[i] < DPDMA_CHANNELS, "channel %d",
			     channels[i]);
	}

	zassert_true(dma_request_channel(dma, NULL) < 0, "more channels than present");

	for (int i = 0; i < DPDMA_CHANNELS; i++) {
		dma_release_channel(dma, channels[i]);
	}
}

ZTEST_SUITE(dpdma, NULL, suite_setup, before, after, NULL);
