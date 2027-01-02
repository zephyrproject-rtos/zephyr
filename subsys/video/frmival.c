/*
 * SPDX-FileCopyrightText: The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/drivers/video.h>
#include <zephyr/logging/log.h>
#include <zephyr/video/video.h>

LOG_MODULE_REGISTER(video_frmival, CONFIG_VIDEO_LOG_LEVEL);

int video_set_frmival(const struct device *dev, uint32_t *frmival)
{
	if (dev == NULL || frmival == NULL) {
		return -EINVAL;
	}

	/* Drivers divide by the frame interval to get a frame rate */
	if (*frmival == 0U) {
		return -EINVAL;
	}

	return video_driver_set_frmival(dev, frmival);
}

int video_get_frmival(const struct device *dev, uint32_t *frmival)
{
	if (dev == NULL || frmival == NULL) {
		return -EINVAL;
	}

	return video_driver_get_frmival(dev, frmival);
}

int video_enum_frmival(const struct device *dev, struct video_frmival_enum *fie)
{
	if (dev == NULL || fie == NULL) {
		return -EINVAL;
	}

	return video_driver_enum_frmival(dev, fie);
}

int video_closest_frmival_stepwise(const struct video_frmival_stepwise *stepwise, uint32_t desired,
				   uint32_t *match)
{
	uint32_t goal;
	uint32_t diff;
	uint32_t base;
	uint32_t rem;

	if (stepwise == NULL || match == NULL) {
		return -EINVAL;
	}

	if (stepwise->min > stepwise->max) {
		return -EINVAL;
	}

	__ASSERT_NO_MSG(stepwise->step != 0U);
	/* Prevent division by zero */
	if (stepwise->step == 0U) {
		return -ERANGE;
	}

	/* Saturate the desired value to the min/max supported */
	goal = CLAMP(desired, stepwise->min, stepwise->max);

	/* Compute the closest match without overflowing or exceeding max */
	diff = goal - stepwise->min;
	base = stepwise->min + (diff / stepwise->step) * stepwise->step;
	rem = diff % stepwise->step;

	if (rem > (stepwise->step - 1U) / 2U && stepwise->step <= stepwise->max - base) {
		base += stepwise->step;
	}

	*match = base;

	return 0;
}

int video_closest_frmival(const struct device *dev, struct video_frmival_enum *match)
{
	struct video_frmival_enum fie;
	uint32_t best_diff_usec = UINT32_MAX;
	uint32_t goal_usec;

	if (dev == NULL || match == NULL || match->type == VIDEO_FRMIVAL_TYPE_STEPWISE) {
		return -EINVAL;
	}

	goal_usec = match->discrete;
	fie = (struct video_frmival_enum){.format = match->format};

	for (fie.index = 0; video_enum_frmival(dev, &fie) == 0; fie.index++) {
		uint32_t diff_usec = 0;
		uint32_t tmp_usec = 0;
		int ret;

		switch (fie.type) {
		case VIDEO_FRMIVAL_TYPE_DISCRETE:
			tmp_usec = fie.discrete;
			break;
		case VIDEO_FRMIVAL_TYPE_STEPWISE:
			ret = video_closest_frmival_stepwise(&fie.stepwise, goal_usec, &tmp_usec);
			if (ret != 0) {
				continue;
			}
			break;
		default:
			CODE_UNREACHABLE;
		}

		diff_usec = tmp_usec > goal_usec ? tmp_usec - goal_usec : goal_usec - tmp_usec;

		if (diff_usec < best_diff_usec) {
			best_diff_usec = diff_usec;
			match->index = fie.index;
			match->discrete = tmp_usec;
		}

		if (diff_usec == 0) {
			/* Exact match, stop searching a better match */
			break;
		}
	}

	return 0;
}
