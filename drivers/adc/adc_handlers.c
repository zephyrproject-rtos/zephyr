/*
 * Copyright (c) 2019 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/drivers/adc.h>
#include <zephyr/internal/syscall_handler.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/math_extras.h>
#include <zephyr/sys/util.h>

static inline int z_vrfy_adc_channel_setup(const struct device *dev,
					   const struct adc_channel_cfg *user_channel_cfg)
{
	struct adc_channel_cfg channel_cfg;

	K_OOPS(K_SYSCALL_DRIVER_ADC(dev, channel_setup));
	K_OOPS(k_usermode_from_copy(&channel_cfg,
				(struct adc_channel_cfg *)user_channel_cfg,
				sizeof(struct adc_channel_cfg)));

	return z_impl_adc_channel_setup(dev,
					&channel_cfg);
}
#include <zephyr/syscalls/adc_channel_setup_mrsh.c>

static bool copy_sequence(struct adc_sequence *dst,
			  struct adc_sequence_options *options,
			  struct adc_sequence *src)
{
	if (k_usermode_from_copy(dst, src, sizeof(struct adc_sequence)) != 0) {
		printk("couldn't copy adc_sequence struct\n");
		return false;
	}

	if (dst->options) {
		if (k_usermode_from_copy(options, dst->options,
				sizeof(struct adc_sequence_options)) != 0) {
			printk("couldn't copy adc_options struct\n");
			return false;
		}
		dst->options = options;
	}

	if (K_SYSCALL_MEMORY_WRITE(dst->buffer, dst->buffer_size) != 0) {
		printk("no access to buffer memory\n");
		return false;
	}
	return true;
}

/*
 * Drivers write one sample per selected channel for each of the
 * 1 + extra_samplings samplings, and no driver uses samples smaller than
 * 16 bits. Check the buffer size here instead of relying on each driver,
 * so that the buffer region validated in copy_sequence() covers what the
 * driver writes. Some drivers write a sample even when no channel is
 * selected, so an empty channel mask is rejected as well.
 */
static int check_sequence_buffer(const struct adc_sequence *sequence)
{
	size_t samplings = 1U;
	size_t needed;

	if (sequence->channels == 0U) {
		return -EINVAL;
	}

	if (sequence->options != NULL) {
		samplings += sequence->options->extra_samplings;
	}

	if (size_mul_overflow((size_t)POPCOUNT(sequence->channels), sizeof(uint16_t), &needed) ||
	    size_mul_overflow(needed, samplings, &needed)) {
		return -ENOMEM;
	}

	if (sequence->buffer_size < needed) {
		return -ENOMEM;
	}

	return 0;
}

static inline int z_vrfy_adc_read(const struct device *dev,
				  const struct adc_sequence *user_sequence)

{
	struct adc_sequence sequence;
	struct adc_sequence_options options;
	int ret;

	K_OOPS(K_SYSCALL_DRIVER_ADC(dev, read));
	K_OOPS(K_SYSCALL_VERIFY_MSG(copy_sequence(&sequence, &options,
					(struct adc_sequence *)user_sequence),
				    "invalid ADC sequence"));
	if (sequence.options != NULL) {
		K_OOPS(K_SYSCALL_VERIFY_MSG(sequence.options->callback == NULL,
			    "ADC sequence callbacks forbidden from user mode"));
	}
	ret = check_sequence_buffer(&sequence);
	if (ret != 0) {
		return ret;
	}

	return z_impl_adc_read(dev, &sequence);
}
#include <zephyr/syscalls/adc_read_mrsh.c>

#ifdef CONFIG_ADC_ASYNC
static inline int z_vrfy_adc_read_async(const struct device *dev,
					const struct adc_sequence *user_sequence,
					struct k_poll_signal *async)
{
	struct adc_sequence sequence;
	struct adc_sequence_options options;
	int ret;

	K_OOPS(K_SYSCALL_DRIVER_ADC(dev, read_async));
	K_OOPS(K_SYSCALL_VERIFY_MSG(copy_sequence(&sequence, &options,
					(struct adc_sequence *)user_sequence),
				    "invalid ADC sequence"));
	if (sequence.options != NULL) {
		K_OOPS(K_SYSCALL_VERIFY_MSG(sequence.options->callback == NULL,
			    "ADC sequence callbacks forbidden from user mode"));
	}
	K_OOPS(K_SYSCALL_OBJ(async, K_OBJ_POLL_SIGNAL));
	ret = check_sequence_buffer(&sequence);
	if (ret != 0) {
		return ret;
	}

	return z_impl_adc_read_async(dev, &sequence,
				     async);
}
#include <zephyr/syscalls/adc_read_async_mrsh.c>
#endif /* CONFIG_ADC_ASYNC */

#ifdef CONFIG_ADC_STREAM
static inline int z_vrfy_adc_get_decoder(const struct device *dev,
					 const struct adc_decoder_api **api)
{
	K_OOPS(K_SYSCALL_OBJ(dev, K_OBJ_DRIVER_ADC));
	K_OOPS(K_SYSCALL_MEMORY_WRITE(api, sizeof(struct adc_decoder_api *)));

	return z_impl_adc_get_decoder(dev, api);
}
#include <zephyr/syscalls/adc_get_decoder_mrsh.c>
#endif /* CONFIG_ADC_STREAM */
