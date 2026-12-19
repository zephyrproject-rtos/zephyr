/*
 * Copyright (c) 2019 Linaro Limited.
 * Copyright 2025 NXP
 * Copyright (c) 2025 STMicroelectronics
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @ingroup video_types
 * @brief Types used by both video drivers and subsystem
 */

#ifndef ZEPHYR_INCLUDE_VIDEO_TYPES_H
#define ZEPHYR_INCLUDE_VIDEO_TYPES_H

/**
 * @brief Video type definitions.
 * @defgroup video_types Video Types
 * @since 4.4
 * @version 0.0.1
 * @ingroup video_api
 * @{
 */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief video_buf_type enum
 *
 * Supported video buffer types of a video device.
 * The direction (input or output) is defined from the device's point of view.
 * Devices like cameras support only output type, encoders support only input
 * types while m2m devices like ISP, PxP support both input and output types.
 */
enum video_buf_type {
	/** input buffer type */
	VIDEO_BUF_TYPE_INPUT = 1,
	/** output buffer type */
	VIDEO_BUF_TYPE_OUTPUT = 2,
};

/**
 * @brief video_buf_memory enum
 *
 * Memory type of a buffer
 */
enum video_buf_memory {
	/** buffer is allocated from the internal video heap */
	VIDEO_MEMORY_INTERNAL = 1,
	/** buffer is allocated from outside */
	VIDEO_MEMORY_EXTERNAL = 2,
};

/**
 * @brief Video buffer structure
 *
 * Represents a video frame.
 */
struct video_buffer {
	/** Pointer to driver specific data. */
	/* It must be kept as first field of the struct if used for @ref k_fifo APIs. */
	void *driver_data;
	/** type of the buffer */
	enum video_buf_type type;
	/** type of the buffer memory, see @ref video_buf_memory */
	uint8_t memory;
	/** pointer to the start of the buffer. */
	uint8_t *buffer;
	/** index of the buffer in the video buffer pool */
	uint16_t index;
	/** size of the buffer in bytes. */
	uint32_t size;
	/** number of bytes occupied by the valid data in the buffer. */
	uint32_t bytesused;
	/** time reference in milliseconds at which the last data byte was
	 * actually received for input endpoints or to be consumed for output
	 * endpoints.
	 */
	uint32_t timestamp;
	/** Line offset within frame this buffer represents, from the
	 * beginning of the frame. This offset is given in pixels,
	 * so `line_offset` * `pitch` provides offset from the start of
	 * the frame in bytes.
	 */
	uint16_t line_offset;
};

/**
 * @brief Colorspace, as Linux @c enum @c v4l2_colorspace
 */
enum video_colorspace {
	/** Default colorspace, i.e. let the driver figure it out. */
	VIDEO_COLORSPACE_DEFAULT = 0,

	/** SMPTE 170M: used for broadcast NTSC/PAL SDTV */
	VIDEO_COLORSPACE_SMPTE170M = 1,

	/** Obsolete pre-1998 SMPTE 240M HDTV standard, superseded by Rec 709 */
	VIDEO_COLORSPACE_SMPTE240M = 2,

	/** Rec.709: used for HDTV */
	VIDEO_COLORSPACE_REC709 = 3,

	/**
	 * NTSC 1953 colorspace. This only makes sense when dealing with
	 * really, really old NTSC recordings. Superseded by SMPTE 170M.
	 */
	VIDEO_COLORSPACE_470_SYSTEM_M = 5,

	/**
	 * EBU Tech 3213 PAL/SECAM colorspace.
	 */
	VIDEO_COLORSPACE_470_SYSTEM_BG = 6,

	/**
	 * Effectively shorthand for VIDEO_COLORSPACE_SRGB, VIDEO_YCBCR_ENC_601
	 * and VIDEO_QUANTIZATION_FULL_RANGE. To be used for (Motion-)JPEG.
	 */
	VIDEO_COLORSPACE_JPEG = 7,

	/** For RGB colorspaces such as produced by most webcams. */
	VIDEO_COLORSPACE_SRGB = 8,

	/** opRGB colorspace */
	VIDEO_COLORSPACE_OPRGB = 9,

	/** BT.2020 colorspace, used for UHDTV. */
	VIDEO_COLORSPACE_BT2020 = 10,

	/** Raw colorspace: for RAW unprocessed images */
	VIDEO_COLORSPACE_RAW = 11,

	/** DCI-P3 colorspace, used by cinema projectors */
	VIDEO_COLORSPACE_DCI_P3 = 12,
};

/**
 * @brief Map VIDEO_COLORSPACE_DEFAULT to a colorspace, as Linux @c V4L2_MAP_COLORSPACE_DEFAULT
 *
 * Determine how COLORSPACE_DEFAULT should map to a proper colorspace.
 * This depends on whether this is a SDTV image (use SMPTE 170M), an
 * HDTV image (use Rec. 709), or something else (use sRGB).
 *
 * @param is_sdtv The image is SDTV.
 * @param is_hdtv The image is HDTV.
 */
#define VIDEO_MAP_COLORSPACE_DEFAULT(is_sdtv, is_hdtv) \
	((is_sdtv) ? VIDEO_COLORSPACE_SMPTE170M : \
	 ((is_hdtv) ? VIDEO_COLORSPACE_REC709 : VIDEO_COLORSPACE_SRGB))

/**
 * @brief Transfer function, as Linux @c enum @c v4l2_xfer_func
 *
 * Mapping of VIDEO_XFER_FUNC_DEFAULT to actual transfer functions
 * for the various colorspaces:
 *
 * VIDEO_COLORSPACE_SMPTE170M, VIDEO_COLORSPACE_470_SYSTEM_M,
 * VIDEO_COLORSPACE_470_SYSTEM_BG, VIDEO_COLORSPACE_REC709 and
 * VIDEO_COLORSPACE_BT2020: VIDEO_XFER_FUNC_709
 *
 * VIDEO_COLORSPACE_SRGB, VIDEO_COLORSPACE_JPEG: VIDEO_XFER_FUNC_SRGB
 *
 * VIDEO_COLORSPACE_OPRGB: VIDEO_XFER_FUNC_OPRGB
 *
 * VIDEO_COLORSPACE_SMPTE240M: VIDEO_XFER_FUNC_SMPTE240M
 *
 * VIDEO_COLORSPACE_RAW: VIDEO_XFER_FUNC_NONE
 *
 * VIDEO_COLORSPACE_DCI_P3: VIDEO_XFER_FUNC_DCI_P3
 */
enum video_xfer_func {
	/** Default */
	VIDEO_XFER_FUNC_DEFAULT = 0,
	/** Rec. 709 */
	VIDEO_XFER_FUNC_709 = 1,
	/** sRGB */
	VIDEO_XFER_FUNC_SRGB = 2,
	/** opRGB */
	VIDEO_XFER_FUNC_OPRGB = 3,
	/** SMPTE 240M */
	VIDEO_XFER_FUNC_SMPTE240M = 4,
	/** None */
	VIDEO_XFER_FUNC_NONE = 5,
	/** DCI-P3 */
	VIDEO_XFER_FUNC_DCI_P3 = 6,
	/** SMPTE 2084 */
	VIDEO_XFER_FUNC_SMPTE2084 = 7,
};

/**
 * @brief Map VIDEO_XFER_FUNC_DEFAULT to a transfer function, as Linux
 * @c V4L2_MAP_XFER_FUNC_DEFAULT
 *
 * @param colsp Colorspace, a @ref video_colorspace value.
 */
#define VIDEO_MAP_XFER_FUNC_DEFAULT(colsp) \
	((colsp) == VIDEO_COLORSPACE_OPRGB ? VIDEO_XFER_FUNC_OPRGB : \
	 ((colsp) == VIDEO_COLORSPACE_SMPTE240M ? VIDEO_XFER_FUNC_SMPTE240M : \
	  ((colsp) == VIDEO_COLORSPACE_DCI_P3 ? VIDEO_XFER_FUNC_DCI_P3 : \
	   ((colsp) == VIDEO_COLORSPACE_RAW ? VIDEO_XFER_FUNC_NONE : \
	    ((colsp) == VIDEO_COLORSPACE_SRGB || (colsp) == VIDEO_COLORSPACE_JPEG ? \
	     VIDEO_XFER_FUNC_SRGB : VIDEO_XFER_FUNC_709)))))

/**
 * @brief Y'CbCr encoding, as Linux @c enum @c v4l2_ycbcr_encoding
 *
 * Mapping of VIDEO_YCBCR_ENC_DEFAULT to actual encodings for the
 * various colorspaces:
 *
 * VIDEO_COLORSPACE_SMPTE170M, VIDEO_COLORSPACE_470_SYSTEM_M,
 * VIDEO_COLORSPACE_470_SYSTEM_BG, VIDEO_COLORSPACE_SRGB,
 * VIDEO_COLORSPACE_OPRGB and VIDEO_COLORSPACE_JPEG: VIDEO_YCBCR_ENC_601
 *
 * VIDEO_COLORSPACE_REC709 and VIDEO_COLORSPACE_DCI_P3: VIDEO_YCBCR_ENC_709
 *
 * VIDEO_COLORSPACE_BT2020: VIDEO_YCBCR_ENC_BT2020
 *
 * VIDEO_COLORSPACE_SMPTE240M: VIDEO_YCBCR_ENC_SMPTE240M
 */
enum video_ycbcr_encoding {
	/** Default */
	VIDEO_YCBCR_ENC_DEFAULT = 0,

	/** ITU-R 601 -- SDTV */
	VIDEO_YCBCR_ENC_601 = 1,

	/** Rec. 709 -- HDTV */
	VIDEO_YCBCR_ENC_709 = 2,

	/** ITU-R 601/EN 61966-2-4 Extended Gamut -- SDTV */
	VIDEO_YCBCR_ENC_XV601 = 3,

	/** Rec. 709/EN 61966-2-4 Extended Gamut -- HDTV */
	VIDEO_YCBCR_ENC_XV709 = 4,

	/**
	 * sYCC (Y'CbCr encoding of sRGB), identical to ENC_601. It was added
	 * originally due to a misunderstanding of the sYCC standard. It should
	 * not be used, instead use VIDEO_YCBCR_ENC_601.
	 */
	VIDEO_YCBCR_ENC_SYCC = 5,

	/** BT.2020 Non-constant Luminance Y'CbCr */
	VIDEO_YCBCR_ENC_BT2020 = 6,

	/** BT.2020 Constant Luminance Y'CbcCrc */
	VIDEO_YCBCR_ENC_BT2020_CONST_LUM = 7,

	/** SMPTE 240M -- Obsolete HDTV */
	VIDEO_YCBCR_ENC_SMPTE240M = 8,
};

/**
 * @brief Map VIDEO_YCBCR_ENC_DEFAULT to a Y'CbCr encoding, as Linux
 * @c V4L2_MAP_YCBCR_ENC_DEFAULT
 *
 * @param colsp Colorspace, a @ref video_colorspace value.
 */
#define VIDEO_MAP_YCBCR_ENC_DEFAULT(colsp) \
	(((colsp) == VIDEO_COLORSPACE_REC709 || \
	  (colsp) == VIDEO_COLORSPACE_DCI_P3) ? VIDEO_YCBCR_ENC_709 : \
	 ((colsp) == VIDEO_COLORSPACE_BT2020 ? VIDEO_YCBCR_ENC_BT2020 : \
	  ((colsp) == VIDEO_COLORSPACE_SMPTE240M ? VIDEO_YCBCR_ENC_SMPTE240M : \
	   VIDEO_YCBCR_ENC_601)))

/**
 * @brief Quantization range, as Linux @c enum @c v4l2_quantization
 *
 * The default for R'G'B' quantization is always full range.
 * For Y'CbCr the quantization is always limited range, except
 * for COLORSPACE_JPEG: this is full range.
 */
enum video_quantization {
	/** Default */
	VIDEO_QUANTIZATION_DEFAULT = 0,
	/** Full range */
	VIDEO_QUANTIZATION_FULL_RANGE = 1,
	/** Limited range */
	VIDEO_QUANTIZATION_LIM_RANGE = 2,
};

/**
 * @brief Map VIDEO_QUANTIZATION_DEFAULT to a quantization range, as Linux
 * @c V4L2_MAP_QUANTIZATION_DEFAULT
 *
 * @param is_rgb_or_hsv The pixel format is R'G'B' (or HSV), not Y'CbCr.
 * @param colsp Colorspace, a @ref video_colorspace value.
 * @param ycbcr_enc Y'CbCr encoding, a @ref video_ycbcr_encoding value (unused, as in Linux).
 */
#define VIDEO_MAP_QUANTIZATION_DEFAULT(is_rgb_or_hsv, colsp, ycbcr_enc) \
	(((is_rgb_or_hsv) || (colsp) == VIDEO_COLORSPACE_JPEG) ? \
	 VIDEO_QUANTIZATION_FULL_RANGE : VIDEO_QUANTIZATION_LIM_RANGE)

/**
 * @brief Video format structure
 *
 * Used to configure frame format.
 *
 * The colorimetry fields (@ref video_format.colorspace, @ref video_format.xfer_func,
 * @ref video_format.ycbcr_enc and @ref video_format.quantization) describe how the pixel values
 * map to colors, as in Linux @c struct @c v4l2_pix_format. The application sets them for
 * @ref VIDEO_BUF_TYPE_INPUT buffers and the driver sets them for @ref VIDEO_BUF_TYPE_OUTPUT
 * buffers. A memory-to-memory device that does not convert colors, such as an encoder, copies
 * them from its input format to its output format, so an encoder can signal them in the
 * bitstream. Their zero value is @c DEFAULT, so a zero-initialized format keeps the colorimetry
 * implied by its pixel format.
 */
struct video_format {
	/** type of the buffer */
	enum video_buf_type type;
	/** FourCC pixel format value (@ref video_formats) */
	uint32_t pixelformat;
	/** frame width in pixels. */
	uint32_t width;
	/** frame height in pixels. */
	uint32_t height;
	/**
	 * @brief line stride.
	 *
	 * This is the number of bytes that needs to be added to the address in the
	 * first pixel of a row in order to go to the address of the first pixel of
	 * the next row (>=width).
	 */
	uint32_t pitch;
	/**
	 * @brief size of the buffer in bytes, need to be set by the drivers
	 *
	 * For uncompressed formats, this is the size of the raw data buffer in bytes,
	 * which could be the whole raw image or a portion of the raw image in cases
	 * the receiver / dma supports it.
	 *
	 * For compressed formats, this is the maximum number of bytes required to
	 * hold a complete compressed frame, estimated for the worst case.
	 */
	uint32_t size;
	/** Colorspace, see @ref video_colorspace */
	enum video_colorspace colorspace;
	/** Transfer function, see @ref video_xfer_func */
	enum video_xfer_func xfer_func;
	/** Y'CbCr encoding, see @ref video_ycbcr_encoding */
	enum video_ycbcr_encoding ycbcr_enc;
	/** Quantization range, see @ref video_quantization */
	enum video_quantization quantization;
};

/**
 * @brief Video format capability
 *
 * Used to describe a video endpoint format capability.
 */
struct video_format_cap {
	/** FourCC pixel format value (@ref video_formats). */
	uint32_t pixelformat;
	/** minimum supported frame width in pixels. */
	uint32_t width_min;
	/** maximum supported frame width in pixels. */
	uint32_t width_max;
	/** minimum supported frame height in pixels. */
	uint32_t height_min;
	/** maximum supported frame height in pixels. */
	uint32_t height_max;
	/** width step size in pixels. */
	uint16_t width_step;
	/** height step size in pixels. */
	uint16_t height_step;
};

/**
 * @brief Video format capabilities
 *
 * Used to describe video endpoint capabilities.
 */
struct video_caps {
	/** type of the buffer */
	enum video_buf_type type;
	/** list of video format capabilities (zero terminated). */
	const struct video_format_cap *format_caps;
	/** minimal count of video buffers to enqueue before being able to start
	 * the stream.
	 */
	uint8_t min_vbuf_count;
	/** requirement on the buffer alignment, in bytes */
	size_t buf_align;
};

/**
 * @brief Video control range structure
 *
 * Describe range of a control including min, max, step and default values
 */
struct video_ctrl_range {
	/** control minimum value, inclusive */
	union {
		int32_t min;
		int64_t min64;
	};
	/** control maximum value, inclusive */
	union {
		int32_t max;
		int64_t max64;
	};
	/** control value step */
	union {
		int32_t step;
		int64_t step64;
	};
	/** control default value for VIDEO_CTRL_TYPE_INTEGER, _BOOLEAN, _MENU or
	 * _INTEGER_MENU, not valid for other types
	 */
	union {
		int32_t def;
		int64_t def64;
	};
};

/**
 * @brief Video control structure
 *
 * Used to get/set a video control.
 * @see video_ctrl for the struct used in the driver implementation
 */
struct video_control {
	/** control id */
	uint32_t id;
	/** control value */
	union {
		int32_t val;
		int64_t val64;
	};
};

/**
 * @brief Video control query structure
 *
 * Used to query information about a control.
 */
struct video_ctrl_query {
	/** device being queried, application needs to set this field */
	const struct device *dev;
	/** control id, application needs to set this field */
	uint32_t id;
	/** control type */
	uint32_t type;
	/** control name */
	const char *name;
	/** control flags */
	uint32_t flags;
	/** control range */
	struct video_ctrl_range range;
	/** menu if control is of menu type */
	union {
		const char *const *menu;
		const int64_t *int_menu;
	};
};

/**
 * @brief Video signal result
 *
 * Identify video event.
 */
enum video_signal_result {
	VIDEO_BUF_DONE,    /**< Buffer is done */
	VIDEO_BUF_ABORTED, /**< Buffer is aborted */
	VIDEO_BUF_ERROR,   /**< Buffer is in error */
};

/**
 * @brief Video selection target
 *
 * Used to indicate which selection to query or set on a video device
 */
enum video_selection_target {
	/** Current crop setting */
	VIDEO_SEL_TGT_CROP,
	/** Crop bound (aka the maximum crop achievable) */
	VIDEO_SEL_TGT_CROP_BOUND,
	/** Native size of the input frame */
	VIDEO_SEL_TGT_NATIVE_SIZE,
	/** Current compose setting */
	VIDEO_SEL_TGT_COMPOSE,
	/** Compose bound (aka the maximum compose achievable) */
	VIDEO_SEL_TGT_COMPOSE_BOUND,
};

/**
 * @brief Description of a rectangle area.
 *
 * Used for crop/compose and possibly within drivers as well
 */
struct video_rect {
	/** left offset of selection rectangle */
	uint32_t left;
	/** top offset of selection rectangle */
	uint32_t top;
	/** width of selection rectangle */
	uint32_t width;
	/** height of selection rectangle */
	uint32_t height;
};

/**
 * @brief Video selection (crop / compose) structure
 *
 * Used to describe the query and set selection target on a video device
 */
struct video_selection {
	/** buffer type, allow to select for device having both input and output */
	enum video_buf_type type;
	/** selection target enum */
	enum video_selection_target target;
	/** selection target rectangle */
	struct video_rect rect;
};

/**
 * @brief Supported frame interval type of a video device.
 */
enum video_frmival_type {
	/** discrete frame interval type */
	VIDEO_FRMIVAL_TYPE_DISCRETE = 1,
	/** stepwise frame interval type */
	VIDEO_FRMIVAL_TYPE_STEPWISE = 2,
};

/**
 * @brief Video frame interval structure
 *
 * Used to describe a video frame interval.
 */
struct video_frmival {
	/** numerator of the frame interval */
	uint32_t numerator;
	/** denominator of the frame interval */
	uint32_t denominator;
};

/**
 * @brief Video frame interval stepwise structure
 *
 * Used to describe the video frame interval stepwise type.
 */
struct video_frmival_stepwise {
	/** minimum frame interval in seconds */
	struct video_frmival min;
	/** maximum frame interval in seconds */
	struct video_frmival max;
	/** frame interval step size in seconds */
	struct video_frmival step;
};

/**
 * @brief Video frame interval enumeration structure
 *
 * Used to describe the supported video frame intervals of a given video format.
 */
struct video_frmival_enum {
	/** frame interval index during enumeration */
	uint32_t index;
	/** video format for which the query is made */
	const struct video_format *format;
	/** frame interval type the device supports */
	enum video_frmival_type type;
	/** the actual frame interval */
	union {
		struct video_frmival discrete;
		struct video_frmival_stepwise stepwise;
	};
};

#ifdef __cplusplus
}
#endif

/**
 * @}
 */

#endif /* ZEPHYR_INCLUDE_VIDEO_TYPES_H */
