/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/util.h>

#include "display_api_check.h"

#ifdef CONFIG_ZTEST_ASSERT_HOOK
#include <zephyr/ztest_error_hook.h>
#endif

/* Return codes documented in display.h, besides -ENOSYS for a missing operation */
static const int doc_write[] = {-EINVAL, -ENOTSUP, -EAGAIN, -EIO, -ENOMEM};
static const int doc_read[] = {-ENOTSUP, -EINVAL, -EAGAIN, -EIO};
static const int doc_clear[] = {-ENOTSUP};
static const int doc_blanking[] = {-ENOTSUP, -ENODEV};
static const int doc_brightness[] = {-ENOTSUP, -ENODEV};
static const int doc_contrast[] = {-ENOTSUP};
static const int doc_pixel_format[] = {-ENOTSUP, -ENOMEM, -EWOULDBLOCK, -EIO};
static const int doc_orientation[] = {-ENOTSUP, -ENODEV};
static const int doc_register_cb[] = {-EBUSY, -ENOTSUP, -EINVAL};
static const int doc_unregister_cb[] = {-EINVAL, -EPERM};

#define DOC(arr) arr, ARRAY_SIZE(arr)

static const struct display_driver_api *api_of(const struct device *dev)
{
	return DEVICE_API_GET(display, dev);
}

int display_api_check_report(const struct device *dev, const char *op, const char *msg, int rc)
{
	printk("%s: %s: violation: %s (rc %d)\n", dev->name, op, msg, rc);

	return 1;
}

static int finding(const struct device *dev, const char *op, const char *msg, int rc)
{
	return display_api_check_report(dev, op, msg, rc);
}

static bool in_set(int rc, const int *set, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		if (rc == set[i]) {
			return true;
		}
	}

	return false;
}

/* Check the return code of an implemented operation called with a valid request */
static int check_valid(const struct device *dev, const char *op, int rc, const int *doc, size_t n)
{
	if (rc == 0) {
		return 0;
	}
	if (rc > 0) {
		return finding(dev, op, "positive return code", rc);
	}
	if (rc == -ENOSYS) {
		/* The operation is implemented, so it must not claim otherwise */
		return finding(dev, op, "undocumented return code", rc);
	}
	if (!in_set(rc, doc, n)) {
		return finding(dev, op, "undocumented return code", rc);
	}

	printk("%s: %s: note: valid request refused (rc %d)\n", dev->name, op, rc);
	return 0;
}

/* Check the return code of an implemented operation called with an invalid request */
static int check_invalid(const struct device *dev, const char *op, int rc, const int *doc,
			 size_t n)
{
	if (rc == 0) {
		return finding(dev, op, "invalid request accepted", rc);
	}
	if (rc > 0) {
		return finding(dev, op, "positive return code", rc);
	}
	if (!in_set(rc, doc, n)) {
		return finding(dev, op, "undocumented return code", rc);
	}

	return 0;
}

/*
 * Invalid requests are made from a thread of their own, expecting a failed
 * assertion: some drivers assert on invalid arguments instead of returning an
 * error, which would otherwise halt the test. CONFIG_ZTEST_ASSERT_HOOK aborts
 * the asserting thread, which is then reported as such.
 */
struct guarded_call {
	int (*fn)(const struct device *dev, void *arg);
	const struct device *dev;
	void *arg;
	int rc;
	bool returned;
};

static void guard_entry(void *p1, void *p2, void *p3)
{
	struct guarded_call *call = p1;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

#ifdef CONFIG_ZTEST_ASSERT_HOOK
	ztest_set_assert_valid(true);
#endif
	call->rc = call->fn(call->dev, call->arg);
#ifdef CONFIG_ZTEST_ASSERT_HOOK
	ztest_set_assert_valid(false);
#endif
	call->returned = true;
}

/* Returns whether the call returned, rather than asserted */
static bool guarded(struct guarded_call *call)
{
	static K_THREAD_STACK_DEFINE(guard_stack, 4096);
	static struct k_thread guard_thread;

	call->returned = false;
	k_thread_create(&guard_thread, guard_stack, K_THREAD_STACK_SIZEOF(guard_stack),
			guard_entry, call, NULL, NULL, k_thread_priority_get(k_current_get()), 0,
			K_NO_WAIT);
	(void)k_thread_join(&guard_thread, K_FOREVER);

	return call->returned;
}

/* Make an invalid request from a guarded thread, and check its outcome */
static int check_invalid_guarded(struct guarded_call *call, const char *op, const int *doc,
				 size_t n)
{
	if (!guarded(call)) {
		return finding(call->dev, op, "asserts instead of returning an error", 0);
	}

	return check_invalid(call->dev, op, call->rc, doc, n);
}

struct write_args {
	uint16_t x;
	uint16_t y;
	const struct display_buffer_descriptor *desc;
	const void *buf;
};

static int write_fn(const struct device *dev, void *arg)
{
	struct write_args *a = arg;

	return display_write(dev, a->x, a->y, a->desc, a->buf);
}

static int set_pixel_format_fn(const struct device *dev, void *arg)
{
	return display_set_pixel_format(dev, *(pixel_format_t *)arg);
}

/* Check that an operation the driver does not implement reports -ENOSYS */
static int check_missing(const struct device *dev, const char *op, int rc)
{
	if (rc != -ENOSYS) {
		return finding(dev, op, "missing operation must return -ENOSYS", rc);
	}

	return 0;
}

size_t display_api_check_frame_size(const struct display_capabilities *caps)
{
	uint32_t bpp = DISPLAY_BITS_PER_PIXEL(caps->current_pixel_format);
	size_t rows = DIV_ROUND_UP((size_t)caps->x_resolution * bpp, 8U) * caps->y_resolution;
	size_t columns = (size_t)caps->x_resolution * DIV_ROUND_UP(caps->y_resolution * bpp, 8U);

	/* Enough for horizontally and vertically tiled layouts alike */
	return MAX(rows, columns);
}

int display_api_check_write_frame(const struct device *dev, void *buf, size_t size)
{
	struct display_capabilities caps;
	struct display_buffer_descriptor desc = {0};

	display_get_capabilities(dev, &caps);
	desc.width = caps.x_resolution;
	desc.height = caps.y_resolution;
	desc.pitch = caps.x_resolution;
	desc.buf_size = size;

	return display_write(dev, 0, 0, &desc, buf);
}

/* Allocate a full frame for the current capabilities, and write it */
static int write_full_frame(const struct device *dev, const char *op)
{
	struct display_capabilities caps;
	size_t size;
	void *buf;
	int rc;

	display_get_capabilities(dev, &caps);
	size = display_api_check_frame_size(&caps);
	buf = k_malloc(size);
	if (buf == NULL) {
		printk("%s: %s: cannot allocate a %zu bytes frame\n", dev->name, op, size);
		return 1;
	}
	memset(buf, 0x55, size);

	rc = display_api_check_write_frame(dev, buf, size);
	k_free(buf);

	if (rc != 0) {
		/* A full frame write is the one request every driver must accept */
		return finding(dev, op, "full frame write failed", rc);
	}

	return 0;
}

int display_api_check_capabilities(const struct device *dev)
{
	struct display_capabilities caps;
	int errors = 0;

	memset(&caps, 0xa5, sizeof(caps));
	/* Not left as a garbage pointer, which could not be safely checked */
	caps.supported_pixel_formats = NULL;
	display_get_capabilities(dev, &caps);

	if ((caps.x_resolution == 0U) || (caps.y_resolution == 0U)) {
		errors += finding(dev, "get_capabilities", "zero resolution", 0);
	}
	if ((caps.supported_pixel_formats == NULL) || (caps.supported_pixel_formats[0] == 0U)) {
		errors += finding(dev, "get_capabilities", "no supported pixel format", 0);
	} else if (!display_is_pixel_format_supported(&caps, caps.current_pixel_format)) {
		errors += finding(dev, "get_capabilities",
				  "current pixel format is not a supported one",
				  caps.current_pixel_format);
	}
	if (caps.current_orientation > DISPLAY_ORIENTATION_ROTATED_270) {
		errors += finding(dev, "get_capabilities", "invalid current orientation",
				  caps.current_orientation);
	}

	return errors;
}

int display_api_check_write(const struct device *dev)
{
	struct display_capabilities caps;
	struct display_buffer_descriptor desc = {0};
	uint8_t *buf;
	uint32_t bpp;
	int errors = 0;

	errors += write_full_frame(dev, "write");

	display_get_capabilities(dev, &caps);
	bpp = DISPLAY_BITS_PER_PIXEL(caps.current_pixel_format);
	buf = k_calloc(16U * 16U * DIV_ROUND_UP(bpp, 8U), 1);
	if (buf == NULL) {
		return errors + 1;
	}

	struct write_args args = {.desc = &desc, .buf = buf};
	struct guarded_call call = {.fn = write_fn, .dev = dev, .arg = &args};

	/* Area crossing the right edge of the display */
	desc.width = 16U;
	desc.height = 8U;
	desc.pitch = 16U;
	desc.buf_size = 16U * 16U * DIV_ROUND_UP(bpp, 8U);
	args.x = caps.x_resolution - 8U;
	args.y = 0U;
	errors += check_invalid_guarded(&call, "write(past right edge)", DOC(doc_write));

	/* Area crossing the bottom edge of the display */
	args.x = 0U;
	args.y = caps.y_resolution - 4U;
	errors += check_invalid_guarded(&call, "write(past bottom edge)", DOC(doc_write));

	/* Buffer smaller than the area to write */
	desc.buf_size = 1U;
	args.y = 0U;
	errors += check_invalid_guarded(&call, "write(buffer too small)", DOC(doc_write));

	k_free(buf);

	return errors;
}

int display_api_check_read(const struct device *dev)
{
	struct display_capabilities caps;
	struct display_buffer_descriptor desc = {0};
	size_t size;
	void *buf;
	int rc;

	if (api_of(dev)->read == NULL) {
		return check_missing(dev, "read", display_read(dev, 0, 0, &desc, NULL));
	}

	display_get_capabilities(dev, &caps);
	size = display_api_check_frame_size(&caps);
	buf = k_calloc(size, 1);
	if (buf == NULL) {
		return 1;
	}

	desc.width = caps.x_resolution;
	desc.height = caps.y_resolution;
	desc.pitch = caps.x_resolution;
	desc.buf_size = size;
	rc = display_read(dev, 0, 0, &desc, buf);
	k_free(buf);

	return check_valid(dev, "read", rc, DOC(doc_read));
}

int display_api_check_clear(const struct device *dev)
{
	int rc = display_clear(dev);

	if (api_of(dev)->clear == NULL) {
		return check_missing(dev, "clear", rc);
	}

	return check_valid(dev, "clear", rc, DOC(doc_clear));
}

int display_api_check_blanking(const struct device *dev)
{
	const struct display_driver_api *api = api_of(dev);
	int errors = 0;
	int rc;

	rc = display_blanking_on(dev);
	errors += (api->blanking_on == NULL)
			  ? check_missing(dev, "blanking_on", rc)
			  : check_valid(dev, "blanking_on", rc, DOC(doc_blanking));

	rc = display_blanking_off(dev);
	errors += (api->blanking_off == NULL)
			  ? check_missing(dev, "blanking_off", rc)
			  : check_valid(dev, "blanking_off", rc, DOC(doc_blanking));

	return errors;
}

int display_api_check_brightness_contrast(const struct device *dev)
{
	const struct display_driver_api *api = api_of(dev);
	int errors = 0;
	int rc;

	rc = display_set_brightness(dev, 128U);
	errors += (api->set_brightness == NULL)
			  ? check_missing(dev, "set_brightness", rc)
			  : check_valid(dev, "set_brightness", rc, DOC(doc_brightness));

	rc = display_set_contrast(dev, 128U);
	errors += (api->set_contrast == NULL)
			  ? check_missing(dev, "set_contrast", rc)
			  : check_valid(dev, "set_contrast", rc, DOC(doc_contrast));

	return errors;
}

/* Candidates for an unsupported pixel format request */
static const pixel_format_t known_formats[] = {
	PIXEL_FORMAT_RGB_888,   PIXEL_FORMAT_MONO01,    PIXEL_FORMAT_MONO10,
	PIXEL_FORMAT_ARGB_8888, PIXEL_FORMAT_RGB_565,   PIXEL_FORMAT_RGB_565X,
	PIXEL_FORMAT_L_8,       PIXEL_FORMAT_AL_88,     PIXEL_FORMAT_XRGB_8888,
	PIXEL_FORMAT_BGR_888,   PIXEL_FORMAT_ABGR_8888, PIXEL_FORMAT_RGBA_8888,
	PIXEL_FORMAT_BGRA_8888, PIXEL_FORMAT_I_4,       PIXEL_FORMAT_L_4,
	PIXEL_FORMAT_YUYV,      PIXEL_FORMAT_NV12,
};

int display_api_check_pixel_format(const struct device *dev)
{
	struct display_capabilities caps;
	pixel_format_t initial;
	const pixel_format_t *supported;
	int errors = 0;
	int rc;

	if (api_of(dev)->set_pixel_format == NULL) {
		return check_missing(dev, "set_pixel_format",
				     display_set_pixel_format(dev, PIXEL_FORMAT_RGB_565));
	}

	display_get_capabilities(dev, &caps);
	initial = caps.current_pixel_format;
	supported = caps.supported_pixel_formats;
	if (supported == NULL) {
		return finding(dev, "set_pixel_format", "no supported pixel format table", 0);
	}

	/* Every supported format can be selected, is then reported, and can be written */
	for (size_t i = 0; supported[i] != 0U; i++) {
		pixel_format_t fmt = supported[i];

		rc = display_set_pixel_format(dev, fmt);
		errors += check_valid(dev, "set_pixel_format(supported)", rc,
				      DOC(doc_pixel_format));
		if (rc != 0) {
			continue;
		}

		display_get_capabilities(dev, &caps);
		if (caps.current_pixel_format != fmt) {
			errors += finding(dev, "set_pixel_format",
					  "selected format not reported as current", fmt);
		}
		errors += write_full_frame(dev, "write(after set_pixel_format)");
	}

	/* An unsupported format is refused */
	for (size_t i = 0; i < ARRAY_SIZE(known_formats); i++) {
		if (!display_is_pixel_format_supported(&caps, known_formats[i])) {
			pixel_format_t fmt = known_formats[i];
			struct guarded_call call = {
				.fn = set_pixel_format_fn, .dev = dev, .arg = &fmt};

			errors += check_invalid_guarded(&call, "set_pixel_format(unsupported)",
							DOC(doc_pixel_format));
			break;
		}
	}

	rc = display_set_pixel_format(dev, initial);
	errors += check_valid(dev, "set_pixel_format(restore)", rc, DOC(doc_pixel_format));

	return errors;
}

int display_api_check_orientation(const struct device *dev)
{
	struct display_capabilities caps;
	enum display_orientation initial;
	int errors = 0;
	int rc;

	if (api_of(dev)->set_orientation == NULL) {
		return check_missing(dev, "set_orientation",
				     display_set_orientation(dev, DISPLAY_ORIENTATION_NORMAL));
	}

	display_get_capabilities(dev, &caps);
	initial = caps.current_orientation;

	for (int o = DISPLAY_ORIENTATION_NORMAL; o <= DISPLAY_ORIENTATION_ROTATED_270; o++) {
		rc = display_set_orientation(dev, (enum display_orientation)o);
		errors += check_valid(dev, "set_orientation", rc, DOC(doc_orientation));
		if (rc != 0) {
			continue;
		}

		display_get_capabilities(dev, &caps);
		if (caps.current_orientation != (enum display_orientation)o) {
			errors += finding(dev, "set_orientation",
					  "selected orientation not reported as current", o);
		}
		errors += write_full_frame(dev, "write(after set_orientation)");
	}

	rc = display_set_orientation(dev, initial);
	errors += check_valid(dev, "set_orientation(restore)", rc, DOC(doc_orientation));

	return errors;
}

static enum display_event_result event_cb(const struct device *dev, uint32_t evt,
					  const struct display_event_data *data, void *user_data)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(evt);
	ARG_UNUSED(data);
	ARG_UNUSED(user_data);

	return DISPLAY_EVENT_RESULT_CONTINUE;
}

int display_api_check_event_cb(const struct device *dev)
{
	const struct display_driver_api *api = api_of(dev);
	struct display_capabilities caps;
	uint32_t handle = 0U;
	int errors = 0;
	int rc;

	display_get_capabilities(dev, &caps);

	if (api->register_event_cb == NULL) {
		rc = display_register_event_cb(dev, event_cb, NULL, DISPLAY_EVENT_VSYNC, false,
					       &handle);
		errors += check_missing(dev, "register_event_cb", rc);
		errors += check_missing(dev, "unregister_event_cb",
					display_unregister_event_cb(dev, 1U));
		return errors;
	}

	rc = display_register_event_cb(dev, event_cb, NULL, 0U, false, &handle);
	errors += check_invalid(dev, "register_event_cb(no event)", rc, DOC(doc_register_cb));

	if (caps.supported_events == 0U) {
		return errors;
	}

	rc = display_register_event_cb(dev, event_cb, NULL, caps.supported_events, false,
				       &handle);
	errors += check_valid(dev, "register_event_cb", rc, DOC(doc_register_cb));
	if (rc != 0) {
		return errors;
	}

	if (handle == 0U) {
		errors += finding(dev, "register_event_cb", "zero registration handle", 0);
	}

	rc = display_unregister_event_cb(dev, 0U);
	errors += check_invalid(dev, "unregister_event_cb(zero handle)", rc,
				DOC(doc_unregister_cb));

	rc = display_unregister_event_cb(dev, handle);
	errors += check_valid(dev, "unregister_event_cb", rc, DOC(doc_unregister_cb));

	rc = display_unregister_event_cb(dev, handle);
	errors += check_invalid(dev, "unregister_event_cb(twice)", rc, DOC(doc_unregister_cb));

	return errors;
}

int display_api_check_all(const struct device *dev)
{
	int errors = 0;

	errors += display_api_check_capabilities(dev);
	errors += display_api_check_blanking(dev);
	errors += display_api_check_write(dev);
	errors += display_api_check_read(dev);
	errors += display_api_check_clear(dev);
	errors += display_api_check_brightness_contrast(dev);
	errors += display_api_check_pixel_format(dev);
	errors += display_api_check_orientation(dev);
	errors += display_api_check_event_cb(dev);

	return errors;
}
