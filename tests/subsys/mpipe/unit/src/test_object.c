/*
 * Copyright 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include <zephyr/mpipe/mpipe_object.h>

/*
 * A property whose value is an integer takes it by value, wrapped in
 * MPIPE_PROP_INT(). The object below keeps what its setter read back.
 */

enum {
	TEST_PROP_SIGNED,
	TEST_PROP_UNSIGNED,
	TEST_PROP_POINTER,
};

struct test_object {
	struct mpipe_object object;
	int32_t as_signed;
	uint32_t as_unsigned;
	const char *as_pointer;
	uint8_t calls;
};

static int test_object_set_property(struct mpipe_object *obj, uint32_t key, const void *val)
{
	struct test_object *self = CONTAINER_OF(obj, struct test_object, object);

	self->calls++;

	switch (key) {
	case TEST_PROP_SIGNED:
		self->as_signed = (int32_t)POINTER_TO_INT(val);
		return 0;
	case TEST_PROP_UNSIGNED:
		self->as_unsigned = (uint32_t)POINTER_TO_UINT(val);
		return 0;
	case TEST_PROP_POINTER:
		self->as_pointer = val;
		return 0;
	default:
		return -ENOTSUP;
	}
}

static struct test_object test_obj;

static void object_before(void *f)
{
	ARG_UNUSED(f);

	mpipe_object_init(&test_obj.object);
	test_obj.object.set_property = test_object_set_property;
	test_obj.calls = 0;
}

ZTEST_SUITE(mpipe_object_api, NULL, NULL, object_before, NULL, NULL);

/* A negative value keeps its sign, and the largest 32-bit value is not cut */
ZTEST(mpipe_object_api, test_an_integer_property_is_passed_by_value)
{
	int8_t small = -128;
	bool flag = true;

	zassert_ok(mpipe_object_set_properties(&test_obj.object, TEST_PROP_SIGNED,
					       MPIPE_PROP_INT(-1), TEST_PROP_UNSIGNED,
					       MPIPE_PROP_INT(UINT32_MAX), MPIPE_PROP_LIST_END));
	zassert_equal(test_obj.as_signed, -1);
	zassert_equal(test_obj.as_unsigned, UINT32_MAX);

	zassert_ok(mpipe_object_set_properties(&test_obj.object, TEST_PROP_SIGNED,
					       MPIPE_PROP_INT(small), TEST_PROP_UNSIGNED,
					       MPIPE_PROP_INT(flag), MPIPE_PROP_LIST_END));
	zassert_equal(test_obj.as_signed, -128, "a narrow negative value lost its sign");
	zassert_equal(test_obj.as_unsigned, 1);
}

/* Zero is a value like another: the setter is called with it */
ZTEST(mpipe_object_api, test_zero_is_a_value)
{
	test_obj.as_unsigned = 7;

	zassert_ok(mpipe_object_set_properties(&test_obj.object, TEST_PROP_UNSIGNED,
					       MPIPE_PROP_INT(0), MPIPE_PROP_LIST_END));
	zassert_equal(test_obj.calls, 1);
	zassert_equal(test_obj.as_unsigned, 0);
}

/* A property that is not an integer still takes a pointer, next to one that is */
ZTEST(mpipe_object_api, test_pointers_and_integers_mix_in_one_call)
{
	static const char path[] = "/SD:/in.bin";

	zassert_ok(mpipe_object_set_properties(&test_obj.object, TEST_PROP_POINTER, path,
					       TEST_PROP_SIGNED, MPIPE_PROP_INT(-5),
					       MPIPE_PROP_LIST_END));
	zassert_equal_ptr(test_obj.as_pointer, path);
	zassert_equal(test_obj.as_signed, -5);
}
