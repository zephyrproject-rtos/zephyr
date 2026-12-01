/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_VIDEO_VIDEO_SW_M2M_H_
#define ZEPHYR_DRIVERS_VIDEO_VIDEO_SW_M2M_H_

/**
 * @file
 * @brief Helper for software memory-to-memory video codecs
 *
 * Implements the parts of the video driver API that don't depend on the codec: buffer queues,
 * formats, frame interval and streaming state. The codec runs synchronously in the thread
 * calling video_enqueue(), whenever both an input and an output buffer are queued.
 *
 * A driver using it places a @ref video_sw_m2m as the first member of its device data, calls
 * video_sw_m2m_init() from its init function, and uses the video_sw_m2m_* functions in its
 * driver API. Codec specifics go through @ref video_sw_m2m_ops.
 */

#include <stdbool.h>

#include <zephyr/device.h>
#include <zephyr/drivers/video.h>
#include <zephyr/kernel.h>

/**
 * Value returned by @ref video_sw_m2m_ops.process when the input buffer produced no output,
 * for instance when it only carried a stream header: the input buffer is returned and the
 * output buffer stays queued for the next input buffer.
 */
#define VIDEO_SW_M2M_KEEP_OUTPUT 1

/** Codec callbacks, all called with @ref video_sw_m2m.lock held */
struct video_sw_m2m_ops {
	/**
	 * @brief Process one input buffer into one output buffer.
	 *
	 * Fills the output buffer and sets its bytesused and timestamp fields.
	 *
	 * @retval 0 Both buffers are done and returned to the application.
	 * @retval VIDEO_SW_M2M_KEEP_OUTPUT Only the input buffer is done.
	 * @retval <0 Error: both buffers are returned, the output buffer with bytesused set to 0,
	 *         and video_enqueue() returns the error.
	 */
	int (*process)(const struct device *dev, struct video_buffer *in, struct video_buffer *out);
	/**
	 * @brief Validate a format and fill its pitch and size.
	 *
	 * Called once the format matched the capabilities. Optional.
	 *
	 * @retval 0 The format is accepted and stored.
	 * @retval <0 The format is rejected, for instance -EBUSY while the codec is running.
	 */
	int (*set_fmt)(const struct device *dev, struct video_format *fmt);
	/**
	 * @brief Release the codec state when streaming stops.
	 *
	 * The next buffers queued start a new stream. Optional.
	 */
	void (*stop)(const struct device *dev);
};

/** State of a software memory-to-memory codec, first member of its device data */
struct video_sw_m2m {
	/** Serializes the API calls and the codec callbacks */
	struct k_mutex lock;
	/** Input buffers queued by the application */
	struct k_fifo in_queued;
	/** Input buffers ready to be dequeued */
	struct k_fifo in_done;
	/** Output buffers queued by the application */
	struct k_fifo out_queued;
	/** Output buffers ready to be dequeued */
	struct k_fifo out_done;
	/** Input format */
	struct video_format in_fmt;
	/** Output format */
	struct video_format out_fmt;
	/** Frame interval */
	struct video_frmival frmival;
	/** Input format capabilities, terminated by an empty entry */
	const struct video_format_cap *in_caps;
	/** Output format capabilities, terminated by an empty entry */
	const struct video_format_cap *out_caps;
	/** Codec callbacks */
	const struct video_sw_m2m_ops *ops;
	/** Whether streaming is on */
	bool streaming;
};

/**
 * @brief Initialize the helper state of a device.
 *
 * The formats are left empty and the frame interval zero; the driver sets them afterwards.
 *
 * @param dev Device whose data starts with a @ref video_sw_m2m.
 * @param ops Codec callbacks.
 * @param in_caps Input format capabilities.
 * @param out_caps Output format capabilities.
 */
void video_sw_m2m_init(const struct device *dev, const struct video_sw_m2m_ops *ops,
		       const struct video_format_cap *in_caps,
		       const struct video_format_cap *out_caps);

/** @brief Implementation of @ref video_set_format(). */
int video_sw_m2m_set_fmt(const struct device *dev, struct video_format *fmt);

/** @brief Implementation of @ref video_get_format(). */
int video_sw_m2m_get_fmt(const struct device *dev, struct video_format *fmt);

/** @brief Implementation of @ref video_get_caps(). */
int video_sw_m2m_get_caps(const struct device *dev, struct video_caps *caps);

/** Highest frame rate a software codec accepts, in frames per second */
#define VIDEO_SW_M2M_MAX_FPS 120

/**
 * @brief Implementation of @ref video_set_frmival().
 *
 * Intervals shorter than 1/@ref VIDEO_SW_M2M_MAX_FPS s or longer than 1 s are clamped.
 */
int video_sw_m2m_set_frmival(const struct device *dev, struct video_frmival *frmival);

/** @brief Implementation of @ref video_get_frmival(). */
int video_sw_m2m_get_frmival(const struct device *dev, struct video_frmival *frmival);

/** @brief Implementation of @ref video_enum_frmival(). */
int video_sw_m2m_enum_frmival(const struct device *dev, struct video_frmival_enum *fie);

/**
 * @brief Implementation of @ref video_set_stream().
 *
 * Stopping calls @ref video_sw_m2m_ops.stop. Buffers are processed whether streaming is on or
 * not; the state is only kept for the driver, for instance to reject controls while streaming.
 */
int video_sw_m2m_set_stream(const struct device *dev, bool enable, enum video_buf_type type);

/**
 * @brief Implementation of @ref video_enqueue().
 *
 * Runs @ref video_sw_m2m_ops.process as long as both an input and an output buffer are queued.
 */
int video_sw_m2m_enqueue(const struct device *dev, struct video_buffer *vbuf);

/**
 * @brief Implementation of @ref video_flush().
 *
 * Buffers are processed as soon as both an input and an output buffer are queued, so nothing is
 * ever in progress. Without @p cancel, this returns at once. With @p cancel, the buffers still
 * queued are returned to the application, output buffers with bytesused set to 0.
 */
int video_sw_m2m_flush(const struct device *dev, bool cancel);

/** @brief Implementation of @ref video_dequeue(). */
int video_sw_m2m_dequeue(const struct device *dev, struct video_buffer **vbuf, k_timeout_t timeout);

#endif /* ZEPHYR_DRIVERS_VIDEO_VIDEO_SW_M2M_H_ */
