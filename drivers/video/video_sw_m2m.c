/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/drivers/video.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include "video_sw_m2m.h"

LOG_MODULE_REGISTER(video_sw_m2m, CONFIG_VIDEO_LOG_LEVEL);

void video_sw_m2m_init(const struct device *dev, const struct video_sw_m2m_ops *ops,
		       const struct video_format_cap *in_caps,
		       const struct video_format_cap *out_caps)
{
	struct video_sw_m2m *m2m = dev->data;

	k_mutex_init(&m2m->lock);
	k_fifo_init(&m2m->in_queued);
	k_fifo_init(&m2m->in_done);
	k_fifo_init(&m2m->out_queued);
	k_fifo_init(&m2m->out_done);
	m2m->ops = ops;
	m2m->in_caps = in_caps;
	m2m->out_caps = out_caps;
}

int video_sw_m2m_set_fmt(const struct device *dev, struct video_format *fmt)
{
	struct video_sw_m2m *m2m = dev->data;
	bool input = fmt->type == VIDEO_BUF_TYPE_INPUT;
	size_t idx;
	int ret;

	ret = video_format_caps_index(input ? m2m->in_caps : m2m->out_caps, fmt, &idx);
	if (ret < 0) {
		LOG_ERR("Unsupported format %s %ux%u", VIDEO_FOURCC_TO_STR(fmt->pixelformat),
			fmt->width, fmt->height);
		return -EINVAL;
	}

	k_mutex_lock(&m2m->lock, K_FOREVER);

	ret = (m2m->ops->set_fmt != NULL) ? m2m->ops->set_fmt(dev, fmt) : 0;
	if (ret == 0) {
		*(input ? &m2m->in_fmt : &m2m->out_fmt) = *fmt;
	}

	k_mutex_unlock(&m2m->lock);

	return ret;
}

int video_sw_m2m_get_fmt(const struct device *dev, struct video_format *fmt)
{
	struct video_sw_m2m *m2m = dev->data;

	k_mutex_lock(&m2m->lock, K_FOREVER);
	*fmt = (fmt->type == VIDEO_BUF_TYPE_INPUT) ? m2m->in_fmt : m2m->out_fmt;
	k_mutex_unlock(&m2m->lock);

	return 0;
}

int video_sw_m2m_get_caps(const struct device *dev, struct video_caps *caps)
{
	struct video_sw_m2m *m2m = dev->data;

	caps->format_caps = (caps->type == VIDEO_BUF_TYPE_INPUT) ? m2m->in_caps : m2m->out_caps;
	caps->min_vbuf_count = 1;

	return 0;
}

int video_sw_m2m_set_frmival(const struct device *dev, struct video_frmival *frmival)
{
	struct video_sw_m2m *m2m = dev->data;
	uint64_t nsec;

	if (frmival->numerator == 0 || frmival->denominator == 0) {
		return -EINVAL;
	}

	nsec = video_frmival_nsec(frmival);
	if (nsec < NSEC_PER_SEC / VIDEO_SW_M2M_MAX_FPS) {
		*frmival =
			(struct video_frmival){.numerator = 1, .denominator = VIDEO_SW_M2M_MAX_FPS};
	} else if (nsec > NSEC_PER_SEC) {
		*frmival = (struct video_frmival){.numerator = 1, .denominator = 1};
	} else {
		/* Within the supported range */
	}

	k_mutex_lock(&m2m->lock, K_FOREVER);
	m2m->frmival = *frmival;
	k_mutex_unlock(&m2m->lock);

	return 0;
}

int video_sw_m2m_get_frmival(const struct device *dev, struct video_frmival *frmival)
{
	struct video_sw_m2m *m2m = dev->data;

	k_mutex_lock(&m2m->lock, K_FOREVER);
	*frmival = m2m->frmival;
	k_mutex_unlock(&m2m->lock);

	return 0;
}

int video_sw_m2m_enum_frmival(const struct device *dev, struct video_frmival_enum *fie)
{
	struct video_sw_m2m *m2m = dev->data;
	const struct video_format_cap *caps;
	size_t idx;
	int ret;

	if (fie->format == NULL || fie->index >= 1) {
		return -EINVAL;
	}

	caps = (fie->format->type == VIDEO_BUF_TYPE_INPUT) ? m2m->in_caps : m2m->out_caps;
	ret = video_format_caps_index(caps, fie->format, &idx);
	if (ret < 0) {
		return ret;
	}

	fie->type = VIDEO_FRMIVAL_TYPE_STEPWISE;
	fie->stepwise.min =
		(struct video_frmival){.numerator = 1, .denominator = VIDEO_SW_M2M_MAX_FPS};
	fie->stepwise.max = (struct video_frmival){.numerator = 1, .denominator = 1};
	fie->stepwise.step =
		(struct video_frmival){.numerator = 1, .denominator = VIDEO_SW_M2M_MAX_FPS};

	return 0;
}

int video_sw_m2m_set_stream(const struct device *dev, bool enable, enum video_buf_type type)
{
	struct video_sw_m2m *m2m = dev->data;

	ARG_UNUSED(type);

	k_mutex_lock(&m2m->lock, K_FOREVER);
	m2m->streaming = enable;
	if (!enable && m2m->ops->stop != NULL) {
		m2m->ops->stop(dev);
	}
	k_mutex_unlock(&m2m->lock);

	return 0;
}

/* Called with the lock held */
static int video_sw_m2m_process(const struct device *dev)
{
	struct video_sw_m2m *m2m = dev->data;
	struct video_buffer *in;
	struct video_buffer *out;
	int ret;

	while (!k_fifo_is_empty(&m2m->in_queued) && !k_fifo_is_empty(&m2m->out_queued)) {
		in = k_fifo_get(&m2m->in_queued, K_NO_WAIT);
		out = k_fifo_peek_head(&m2m->out_queued);

		ret = m2m->ops->process(dev, in, out);
		if (ret != VIDEO_SW_M2M_KEEP_OUTPUT) {
			(void)k_fifo_get(&m2m->out_queued, K_NO_WAIT);
			if (ret < 0) {
				out->bytesused = 0;
			}
			k_fifo_put(&m2m->out_done, out);
		}
		k_fifo_put(&m2m->in_done, in);

		if (ret < 0) {
			return ret;
		}
	}

	return 0;
}

int video_sw_m2m_enqueue(const struct device *dev, struct video_buffer *vbuf)
{
	struct video_sw_m2m *m2m = dev->data;
	int ret;

	k_mutex_lock(&m2m->lock, K_FOREVER);

	k_fifo_put((vbuf->type == VIDEO_BUF_TYPE_INPUT) ? &m2m->in_queued : &m2m->out_queued, vbuf);
	ret = video_sw_m2m_process(dev);

	k_mutex_unlock(&m2m->lock);

	return ret;
}

int video_sw_m2m_flush(const struct device *dev, bool cancel)
{
	struct video_sw_m2m *m2m = dev->data;
	struct video_buffer *vbuf;

	if (!cancel) {
		return 0;
	}

	k_mutex_lock(&m2m->lock, K_FOREVER);

	while ((vbuf = k_fifo_get(&m2m->in_queued, K_NO_WAIT)) != NULL) {
		k_fifo_put(&m2m->in_done, vbuf);
	}

	while ((vbuf = k_fifo_get(&m2m->out_queued, K_NO_WAIT)) != NULL) {
		vbuf->bytesused = 0;
		k_fifo_put(&m2m->out_done, vbuf);
	}

	k_mutex_unlock(&m2m->lock);

	return 0;
}

int video_sw_m2m_dequeue(const struct device *dev, struct video_buffer **vbuf, k_timeout_t timeout)
{
	struct video_sw_m2m *m2m = dev->data;

	*vbuf = k_fifo_get(((*vbuf)->type == VIDEO_BUF_TYPE_INPUT) ? &m2m->in_done : &m2m->out_done,
			   timeout);

	return (*vbuf == NULL) ? -EAGAIN : 0;
}
