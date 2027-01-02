/*
 * Copyright (c) 2017 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief JSON encoding and decoding.
 * @ingroup json
 */

#ifndef ZEPHYR_INCLUDE_DATA_JSON_H_
#define ZEPHYR_INCLUDE_DATA_JSON_H_

#include <zephyr/sys/util.h>
#include <stddef.h>
#include <zephyr/toolchain.h>
#include <zephyr/types.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup json JSON
 * @brief Map C structures to JSON documents with static descriptors.
 * @since 1.10
 * @version 1.0.0
 * @ingroup utilities
 * @{
 */

/**
 * @brief JSON token types.
 *
 * Types of the tokens returned by the parser. In descriptors, the type also selects the C type
 * of the struct member and how it maps to a JSON value.
 */
enum json_tokens {
	/* Before changing this enum, ensure that its maximum
	 * value is still within 7 bits. See comment next to the
	 * declaration of `type` in struct json_obj_descr.
	 */

	/** No token. */
	JSON_TOK_NONE = '_',
	/** Start of an object. In descriptors: nested object, see JSON_OBJ_DESCR_OBJECT(). */
	JSON_TOK_OBJECT_START = '{',
	/** End of an object. */
	JSON_TOK_OBJECT_END = '}',
	/** Start of an array. In descriptors: array, see JSON_OBJ_DESCR_ARRAY(). */
	JSON_TOK_ARRAY_START = '[',
	/** End of an array. */
	JSON_TOK_ARRAY_END = ']',
	/**
	 * String. In descriptors: @c char * member. Parsing points it to the string in the input
	 * buffer, NUL-terminated in place, with escape sequences left undecoded.
	 */
	JSON_TOK_STRING = '"',
	/**
	 * String in a @c char array member. Parsing decodes escape sequences except
	 * @c \\uXXXX, which is kept as written, and fails if the string as written in the input
	 * and a NUL terminator do not fit.
	 */
	JSON_TOK_STRING_BUF = 's',
	/** Name separator. */
	JSON_TOK_COLON = ':',
	/** Value separator. */
	JSON_TOK_COMMA = ',',
	/** Number. In descriptors: @c int32_t member. */
	JSON_TOK_NUMBER = '0',
	/** Number kept as text in a struct json_obj_token member, encoded verbatim. */
	JSON_TOK_FLOAT = '1',
	/**
	 * String kept as text in a struct json_obj_token member, excluding the quotes. Encoded
	 * between quotes, without escaping.
	 */
	JSON_TOK_OPAQUE = '2',
	/**
	 * Array of objects kept as text in a struct json_obj_token member, brackets included, to
	 * be parsed later with json_arr_separate_object_parse_init().
	 */
	JSON_TOK_OBJ_ARRAY = '3',
	/**
	 * JSON text in a @c char * member, encoded verbatim. When parsing a mixed array, the
	 * member points into the input buffer: to the text of an object or array value, or to
	 * the contents of a string value without its quotes.
	 */
	JSON_TOK_ENCODED_OBJ = '4',
	/** Number in an @c int64_t member. */
	JSON_TOK_INT64 = '5',
	/** Number in a @c uint64_t member. */
	JSON_TOK_UINT64 = '6',
	/** Number in a @c float member. */
	JSON_TOK_FLOAT_FP = '7',
	/** Number in a @c double member. */
	JSON_TOK_DOUBLE_FP = '8',
	/** Number in a signed integer member of 1, 2, 4 or 8 bytes. */
	JSON_TOK_INT = 'i',
	/** Number in an unsigned integer member of 1, 2, 4 or 8 bytes. */
	JSON_TOK_UINT = 'u',
	/** Literal @c true. In descriptors: @c bool member, same as @ref JSON_TOK_FALSE. */
	JSON_TOK_TRUE = 't',
	/** Literal @c false. In descriptors: @c bool member, same as @ref JSON_TOK_TRUE. */
	JSON_TOK_FALSE = 'f',
	/** Nested mixed array, see JSON_MIXED_ARR_DESCR_MIXED_ARRAY(). */
	JSON_TOK_MIXED_ARRAY = 'm',
	/**
	 * Literal @c null. In descriptors: encoded as @c null, and parsing a mixed array zeroes
	 * the member.
	 */
	JSON_TOK_NULL = 'n',
	/** Malformed input. */
	JSON_TOK_ERROR = '!',
	/** End of input. */
	JSON_TOK_EOF = '\0',
};

/**
 * @brief Token returned by the parser.
 *
 * Points into the input buffer, which must stay valid while the token is used.
 */
struct json_token {
	/** Token type. */
	enum json_tokens type;
	/** First character of the token. For a string, the character after the opening quote. */
	char *start;
	/** One past the last character of the token. For a string, the closing quote. */
	char *end;
};

/** @cond INTERNAL_HIDDEN */
struct json_lexer {
	void *(*state)(struct json_lexer *lex);
	char *start;
	char *pos;
	char *end;
	struct json_token tok;
};
/** @endcond */

/**
 * @brief Parser state.
 *
 * Storage for the parsers that process a document one element at a time, such as
 * json_arr_separate_parse_object() and json_obj_next_key_value(). The members are internal.
 */
struct json_obj {
	/** @cond INTERNAL_HIDDEN */
	struct json_lexer lex;
	/** @endcond */
};

/**
 * @brief A single top-level "key": value member of a JSON object.
 *
 * Returned by @ref json_obj_next_key_value. Both the key and the value are raw
 * spans into the parsed payload; the value is returned verbatim (its type is
 * given by @c value.type) and is not decoded.
 */
struct json_obj_key_value {
	/** Member key text (not NUL-terminated), or NULL at the end of the object. */
	const char *key;
	/** Length of the key text in bytes. */
	size_t key_len;
	/** Member value, returned as a raw token span. */
	struct json_token value;
};

/**
 * @brief Text of a JSON value.
 *
 * Member type for values described with @ref JSON_TOK_FLOAT, @ref JSON_TOK_OPAQUE or
 * @ref JSON_TOK_OBJ_ARRAY.
 */
struct json_obj_token {
	/** Start of the text, not NUL-terminated. Points into the input buffer when parsing. */
	char *start;
	/** Length of the text in bytes. */
	size_t length;
};

/**
 * @brief Descriptor of a struct member mapped to a JSON value.
 *
 * Declare descriptors with the JSON_OBJ_DESCR_* macros. The members are internal.
 */
struct json_obj_descr {
	/** @cond INTERNAL_HIDDEN */
	const char *field_name;

	/* Alignment can be 1, 2, 4, or 8.  The macros to create
	 * a struct json_obj_descr will store the alignment's
	 * power of 2 in order to keep this value in the 0-3 range
	 * and thus use only 2 bits.
	 */
	uint32_t align_shift : 2;

	/* 127 characters is more than enough for a field name. */
	uint32_t field_name_len : 7;

	/* Valid values here (enum json_tokens): JSON_TOK_STRING,
	 * JSON_TOK_NUMBER, JSON_TOK_TRUE, JSON_TOK_FALSE,
	 * JSON_TOK_OBJECT_START, JSON_TOK_ARRAY_START.  (All others
	 * ignored.) Maximum value is '}' (125), so this has to be 7 bits
	 * long.
	 */
	uint32_t type : 7;

	/* 65535 bytes is more than enough for many JSON payloads. */
	uint32_t offset : 16;

	union {
		struct {
			const struct json_obj_descr *sub_descr;
			size_t sub_descr_len;
		} object;
		struct {
			const struct json_obj_descr *element_descr;
			size_t n_elements;
		} array;
		struct {
			size_t size;
		} field;
	};
	/** @endcond */
};

/**
 * @brief Function pointer type to append bytes to a buffer while
 * encoding JSON data.
 *
 * @param bytes Contents to write to the output
 * @param len Number of bytes to append to output
 * @param data User-provided pointer
 *
 * @return This callback function should return a negative number on
 * error (which will be propagated to the return value of
 * json_obj_encode()), or 0 on success.
 */
typedef int (*json_append_bytes_t)(const char *bytes, size_t len,
				   void *data);

#define Z_ALIGN_SHIFT(type)	(__alignof__(type) == 1 ? 0 : \
				 __alignof__(type) == 2 ? 1 : \
				 __alignof__(type) == 4 ? 2 : 3)

/**
 * @brief Helper macro to declare a descriptor for supported primitive
 * values.
 *
 * @param struct_ Struct packing the values
 * @param field_name_ Field name in the struct
 * @param type_ Token type for JSON value corresponding to a primitive
 * type. Must be one of: JSON_TOK_STRING for strings, JSON_TOK_NUMBER
 * for numbers, JSON_TOK_TRUE (or JSON_TOK_FALSE) for booleans.
 *
 * Here's an example of use:
 *
 * @code{.c}
 * struct foo {
 *     int32_t some_int;
 * };
 *
 * struct json_obj_descr foo[] = {
 *     JSON_OBJ_DESCR_PRIM(struct foo, some_int, JSON_TOK_NUMBER),
 * };
 * @endcode
 */
#define JSON_OBJ_DESCR_PRIM(struct_, field_name_, type_) \
	{ \
		.field_name = (#field_name_), \
		.align_shift = Z_ALIGN_SHIFT(struct_), \
		.field_name_len = sizeof(#field_name_) - 1, \
		.type = type_, \
		.offset = offsetof(struct_, field_name_), \
		.field = { \
			.size = SIZEOF_FIELD(struct_, field_name_) \
		}, \
	}

/**
 * @brief Helper macro to declare a descriptor for an object value
 *
 * @param struct_ Struct packing the values
 * @param field_name_ Field name in the struct
 * @param sub_descr_ Array of json_obj_descr describing the subobject
 *
 * Here's an example of use:
 *
 * @code{.c}
 * struct nested {
 *     int32_t foo;
 *     struct {
 *        int32_t baz;
 *     } bar;
 * };
 *
 * struct json_obj_descr nested_bar[] = {
 *     { ... declare bar.baz descriptor ... },
 * };
 * struct json_obj_descr nested[] = {
 *     { ... declare foo descriptor ... },
 *     JSON_OBJ_DESCR_OBJECT(struct nested, bar, nested_bar),
 * };
 * @endcode
 */
#define JSON_OBJ_DESCR_OBJECT(struct_, field_name_, sub_descr_) \
	{ \
		.field_name = (#field_name_), \
		.align_shift = Z_ALIGN_SHIFT(struct_), \
		.field_name_len = (sizeof(#field_name_) - 1), \
		.type = JSON_TOK_OBJECT_START, \
		.offset = offsetof(struct_, field_name_), \
		.object = { \
			.sub_descr = sub_descr_, \
			.sub_descr_len = ARRAY_SIZE(sub_descr_), \
		}, \
	}

/**
 * @internal @brief Helper macro to declare an element descriptor
 *
 * @param struct_ Struct packing the values
 * @param len_field_ Field name in the struct for the number of elements
 * in the array
 * @param elem_type_ Element type, must be a primitive type
 * @param union_ Optional macro argument containing array or object descriptor
 */
#define Z_JSON_ELEMENT_DESCR(struct_, len_field_, elem_type_, union_) \
	(const struct json_obj_descr[]) \
	{ \
		{ \
			.align_shift = Z_ALIGN_SHIFT(struct_), \
			.type = elem_type_, \
			.offset = offsetof(struct_, len_field_), \
			union_ \
		} \
	}

/**
 * @internal @brief Helper macro to declare an array descriptor
 *
 * @param elem_descr_ Element descriptor, pointer to a descriptor array
 * @param elem_descr_len_ Number of elements in elem_descr_
 */
#define Z_JSON_DESCR_ARRAY(elem_descr_, elem_descr_len_) \
	{ \
		.array = { \
			.element_descr = elem_descr_, \
			.n_elements = elem_descr_len_, \
		}, \
	}

/**
 * @internal @brief Helper macro to declare an object descriptor
 *
 * @param elem_descr_ Element descriptor, pointer to a descriptor array
 * @param elem_descr_len_ Number of elements in elem_descr_
 */
#define Z_JSON_DESCR_OBJ(elem_descr_, elem_descr_len_) \
		.object = { \
			.sub_descr = elem_descr_, \
			.sub_descr_len = elem_descr_len_, \
		}, \

/**
 * @internal @brief Helper macro to declare a field descriptor
 *
 * @param struct_ Struct packing the values
 * @param field_name_ Field name in the struct
 */
#define Z_JSON_DESCR_FIELD(struct_, field_name_) \
	{ \
		.field = { \
			.size = SIZEOF_FIELD(struct_, field_name_), \
		}, \
	}

/**
 * @brief Helper macro to declare a descriptor for an array of primitives
 *
 * @param struct_ Struct packing the values
 * @param field_name_ Field name in the struct
 * @param max_len_ Maximum number of elements in array
 * @param len_field_ Field name in the struct for the number of elements
 * in the array
 * @param elem_type_ Element type, must be a primitive type
 *
 * Here's an example of use:
 *
 * @code{.c}
 * struct example {
 *     int32_t foo[10];
 *     size_t foo_len;
 * };
 *
 * struct json_obj_descr array[] = {
 *      JSON_OBJ_DESCR_ARRAY(struct example, foo, 10, foo_len,
 *                           JSON_TOK_NUMBER)
 * };
 * @endcode
 */
#define JSON_OBJ_DESCR_ARRAY(struct_, field_name_, max_len_, \
			     len_field_, elem_type_) \
	{ \
		.field_name = (#field_name_), \
		.align_shift = Z_ALIGN_SHIFT(struct_), \
		.field_name_len = sizeof(#field_name_) - 1, \
		.type = JSON_TOK_ARRAY_START, \
		.offset = offsetof(struct_, field_name_), \
		.array = { \
			.element_descr = Z_JSON_ELEMENT_DESCR(struct_, len_field_, \
				elem_type_, \
				Z_JSON_DESCR_FIELD(struct_, field_name_[0])), \
			.n_elements = (max_len_), \
		}, \
	}

/**
 * @brief Helper macro to declare a descriptor for an array of objects
 *
 * @param struct_ Struct packing the values
 * @param field_name_ Field name in the struct containing the array
 * @param max_len_ Maximum number of elements in the array
 * @param len_field_ Field name in the struct for the number of elements
 * in the array
 * @param elem_descr_ Element descriptor, pointer to a descriptor array
 * @param elem_descr_len_ Number of elements in elem_descr_
 *
 * Here's an example of use:
 *
 * @code{.c}
 * struct person_height {
 *     const char *name;
 *     int32_t height;
 * };
 *
 * struct people_heights {
 *     struct person_height heights[10];
 *     size_t heights_len;
 * };
 *
 * struct json_obj_descr person_height_descr[] = {
 *      JSON_OBJ_DESCR_PRIM(struct person_height, name, JSON_TOK_STRING),
 *      JSON_OBJ_DESCR_PRIM(struct person_height, height, JSON_TOK_NUMBER),
 * };
 *
 * struct json_obj_descr array[] = {
 *      JSON_OBJ_DESCR_OBJ_ARRAY(struct people_heights, heights, 10,
 *                               heights_len, person_height_descr,
 *                               ARRAY_SIZE(person_height_descr)),
 * };
 * @endcode
 */
#define JSON_OBJ_DESCR_OBJ_ARRAY(struct_, field_name_, max_len_, \
				 len_field_, elem_descr_, elem_descr_len_) \
	{ \
		.field_name = (#field_name_), \
		.align_shift = Z_ALIGN_SHIFT(struct_), \
		.field_name_len = sizeof(#field_name_) - 1, \
		.type = JSON_TOK_ARRAY_START, \
		.offset = offsetof(struct_, field_name_), \
		.array = { \
			.element_descr = Z_JSON_ELEMENT_DESCR(struct_, len_field_, \
				JSON_TOK_OBJECT_START, \
				Z_JSON_DESCR_OBJ(elem_descr_, elem_descr_len_)), \
			.n_elements = (max_len_), \
		}, \
	}

/**
 * @brief Helper macro to declare a descriptor for an array of array
 *
 * @param struct_ Struct packing the values
 * @param field_name_ Field name in the struct containing the array
 * @param max_len_ Maximum number of elements in the array
 * @param len_field_ Field name in the struct for the number of elements
 * in the array
 * @param elem_descr_ Element descriptor, pointer to a descriptor array
 * @param elem_descr_len_ Number of elements in elem_descr_
 *
 * Here's an example of use:
 *
 * @code{.c}
 * struct person_height {
 *     const char *name;
 *     int32_t height;
 * };
 *
 * struct person_heights_array {
 *     struct person_height heights;
 * };
 *
 * struct people_heights {
 *     struct person_heights_array heights[10];
 *     size_t heights_len;
 * };
 *
 * struct json_obj_descr person_height_descr[] = {
 *     JSON_OBJ_DESCR_PRIM(struct person_height, name, JSON_TOK_STRING),
 *     JSON_OBJ_DESCR_PRIM(struct person_height, height, JSON_TOK_NUMBER),
 * };
 *
 * struct json_obj_descr person_height_array_descr[] = {
 *     JSON_OBJ_DESCR_OBJECT(struct person_heights_array,
 *                           heights, person_height_descr),
 * };
 *
 * struct json_obj_descr array_array[] = {
 *      JSON_OBJ_DESCR_ARRAY_ARRAY(struct people_heights, heights, 10,
 *                                 heights_len, person_height_array_descr,
 *                                 ARRAY_SIZE(person_height_array_descr)),
 * };
 * @endcode
 */
#define JSON_OBJ_DESCR_ARRAY_ARRAY(struct_, field_name_, max_len_, len_field_, \
				   elem_descr_, elem_descr_len_) \
	{ \
		.field_name = (#field_name_), \
		.align_shift = Z_ALIGN_SHIFT(struct_), \
		.field_name_len = sizeof(#field_name_) - 1, \
		.type = JSON_TOK_ARRAY_START, \
		.offset = offsetof(struct_, field_name_), \
		.array = { \
			.element_descr = Z_JSON_ELEMENT_DESCR( \
				struct_, len_field_, JSON_TOK_ARRAY_START, \
				Z_JSON_DESCR_ARRAY( \
					elem_descr_, \
					1 + ZERO_OR_COMPILE_ERROR(elem_descr_len_ == 1))), \
			.n_elements = (max_len_), \
		}, \
	}

/**
 * @brief Variant of JSON_OBJ_DESCR_ARRAY_ARRAY that can be used when the
 *        structure and JSON field names differ.
 *
 * This is useful when the JSON field is not a valid C identifier.
 *
 * @param struct_ Struct packing the values
 * @param json_field_name_ String, field name in JSON strings
 * @param struct_field_name_ Field name in the struct containing the array
 * @param max_len_ Maximum number of elements in the array
 * @param len_field_ Field name in the struct for the number of elements
 * in the array
 * @param elem_descr_ Element descriptor, pointer to a descriptor array
 * @param elem_descr_len_ Number of elements in elem_descr_
 *
 * @see JSON_OBJ_DESCR_ARRAY_ARRAY
 */
#define JSON_OBJ_DESCR_ARRAY_ARRAY_NAMED(struct_, json_field_name_, struct_field_name_, \
					 max_len_, len_field_, elem_descr_, elem_descr_len_) \
	{ \
		.field_name = (#json_field_name_), \
		.align_shift = Z_ALIGN_SHIFT(struct_), \
		.field_name_len = sizeof(#json_field_name_) - 1, \
		.type = JSON_TOK_ARRAY_START, \
		.offset = offsetof(struct_, struct_field_name_), \
		.array = { \
			.element_descr = Z_JSON_ELEMENT_DESCR( \
				struct_, len_field_, JSON_TOK_ARRAY_START, \
				Z_JSON_DESCR_ARRAY( \
					elem_descr_, \
					1 + ZERO_OR_COMPILE_ERROR(elem_descr_len_ == 1))), \
			.n_elements = (max_len_), \
		}, \
	}

/**
 * @brief Variant of JSON_OBJ_DESCR_PRIM that can be used when the
 *        structure and JSON field names differ.
 *
 * This is useful when the JSON field is not a valid C identifier.
 *
 * @param struct_ Struct packing the values.
 * @param json_field_name_ String, field name in JSON strings
 * @param struct_field_name_ Field name in the struct
 * @param type_ Token type for JSON value corresponding to a primitive
 * type.
 *
 * @see JSON_OBJ_DESCR_PRIM
 */
#define JSON_OBJ_DESCR_PRIM_NAMED(struct_, json_field_name_, \
				  struct_field_name_, type_) \
	{ \
		.field_name = (json_field_name_), \
		.align_shift = Z_ALIGN_SHIFT(struct_), \
		.field_name_len = sizeof(json_field_name_) - 1, \
		.type = type_, \
		.offset = offsetof(struct_, struct_field_name_), \
		.field = { \
			.size = SIZEOF_FIELD(struct_, struct_field_name_) \
		}, \
	}

/**
 * @brief Variant of JSON_OBJ_DESCR_OBJECT that can be used when the
 *        structure and JSON field names differ.
 *
 * This is useful when the JSON field is not a valid C identifier.
 *
 * @param struct_ Struct packing the values
 * @param json_field_name_ String, field name in JSON strings
 * @param struct_field_name_ Field name in the struct
 * @param sub_descr_ Array of json_obj_descr describing the subobject
 *
 * @see JSON_OBJ_DESCR_OBJECT
 */
#define JSON_OBJ_DESCR_OBJECT_NAMED(struct_, json_field_name_, \
				    struct_field_name_, sub_descr_) \
	{ \
		.field_name = (json_field_name_), \
		.align_shift = Z_ALIGN_SHIFT(struct_), \
		.field_name_len = (sizeof(json_field_name_) - 1), \
		.type = JSON_TOK_OBJECT_START, \
		.offset = offsetof(struct_, struct_field_name_), \
		.object = { \
			.sub_descr = sub_descr_, \
			.sub_descr_len = ARRAY_SIZE(sub_descr_), \
		}, \
	}

/**
 * @brief Variant of JSON_OBJ_DESCR_ARRAY that can be used when the
 *        structure and JSON field names differ.
 *
 * This is useful when the JSON field is not a valid C identifier.
 *
 * @param struct_ Struct packing the values
 * @param json_field_name_ String, field name in JSON strings
 * @param struct_field_name_ Field name in the struct
 * @param max_len_ Maximum number of elements in array
 * @param len_field_ Field name in the struct for the number of elements
 * in the array
 * @param elem_type_ Element type, must be a primitive type
 *
 * @see JSON_OBJ_DESCR_ARRAY
 */
#define JSON_OBJ_DESCR_ARRAY_NAMED(struct_, json_field_name_,\
				   struct_field_name_, max_len_, len_field_, \
				   elem_type_) \
	{ \
		.field_name = (json_field_name_), \
		.align_shift = Z_ALIGN_SHIFT(struct_), \
		.field_name_len = sizeof(json_field_name_) - 1, \
		.type = JSON_TOK_ARRAY_START, \
		.offset = offsetof(struct_, struct_field_name_), \
		.array = { \
			.element_descr = Z_JSON_ELEMENT_DESCR(struct_, len_field_, \
				elem_type_, \
				Z_JSON_DESCR_FIELD(struct_, struct_field_name_[0])), \
			.n_elements = (max_len_), \
		}, \
	}

/**
 * @brief Variant of JSON_OBJ_DESCR_OBJ_ARRAY that can be used when
 *        the structure and JSON field names differ.
 *
 * This is useful when the JSON field is not a valid C identifier.
 *
 * @param struct_ Struct packing the values
 * @param json_field_name_ String, field name of the array in JSON strings
 * @param struct_field_name_ Field name in the struct containing the array
 * @param max_len_ Maximum number of elements in the array
 * @param len_field_ Field name in the struct for the number of elements
 * in the array
 * @param elem_descr_ Element descriptor, pointer to a descriptor array
 * @param elem_descr_len_ Number of elements in elem_descr_
 *
 * Here's an example of use:
 *
 * @code{.c}
 * struct person_height {
 *     const char *name;
 *     int32_t height;
 * };
 *
 * struct people_heights {
 *     struct person_height heights[10];
 *     size_t heights_len;
 * };
 *
 * struct json_obj_descr person_height_descr[] = {
 *      JSON_OBJ_DESCR_PRIM(struct person_height, name, JSON_TOK_STRING),
 *      JSON_OBJ_DESCR_PRIM(struct person_height, height, JSON_TOK_NUMBER),
 * };
 *
 * struct json_obj_descr array[] = {
 *      JSON_OBJ_DESCR_OBJ_ARRAY_NAMED(struct people_heights,
 *                                     "people-heights", heights,
 *                                     10, heights_len,
 *                                     person_height_descr,
 *                                     ARRAY_SIZE(person_height_descr)),
 * };
 * @endcode
 */
#define JSON_OBJ_DESCR_OBJ_ARRAY_NAMED(struct_, json_field_name_, \
				       struct_field_name_, max_len_, \
				       len_field_, elem_descr_, \
				       elem_descr_len_) \
	{ \
		.field_name = json_field_name_, \
		.align_shift = Z_ALIGN_SHIFT(struct_), \
		.field_name_len = sizeof(json_field_name_) - 1, \
		.type = JSON_TOK_ARRAY_START, \
		.offset = offsetof(struct_, struct_field_name_), \
		.array = { \
			.element_descr = Z_JSON_ELEMENT_DESCR(struct_, len_field_, \
				JSON_TOK_OBJECT_START, \
				Z_JSON_DESCR_OBJ(elem_descr_, elem_descr_len_)), \
			.n_elements = (max_len_), \
		}, \
	}

/**
 * @brief Parses the JSON-encoded object pointed to by @a json, with
 * size @a len, according to the descriptor pointed to by @a descr.
 * Values are stored in a struct pointed to by @a val.  Set up the
 * descriptor like this:
 *
 * @code{.c}
 * struct s { int32_t foo; char *bar; };
 * struct json_obj_descr descr[] = {
 *    JSON_OBJ_DESCR_PRIM(struct s, foo, JSON_TOK_NUMBER),
 *    JSON_OBJ_DESCR_PRIM(struct s, bar, JSON_TOK_STRING),
 * };
 * @endcode
 *
 * Since this parser is designed for machine-to-machine communications, some
 * liberties were taken to simplify the design:
 * (1) strings are not unescaped (but only valid escape sequences are
 * accepted);
 * (2) no UTF-8 validation is performed; and
 * (3) only integer numbers are supported (no strtod() in the minimal libc).
 *
 * @note Polymorphic decoding: Multiple descriptors may share the same field
 * name to handle fields that can contain different JSON types. This is
 * primarily intended for scalar types, such as JSON-RPC style "id" fields
 * that may be either a string or a number.
 *
 * When decoding fails for a descriptor, the behavior depends on the actual
 * JSON token type:
 *
 * - Scalar tokens (strings, numbers, booleans): The parser continues to try
 *   alternate descriptors, since no parsing occurred and the lexer state
 *   remains valid.
 *
 * - Complex tokens (objects, arrays): The parser returns the error immediately,
 *   since partial parsing may have corrupted the lexer state, making it unsafe
 *   to continue with other descriptors.
 *
 * @warning The input JSON text may be modified in place. It only needs to be
 * stored in writable memory if the parser performs numeric conversion or
 * decodes a JSON_TOK_STRING value, including inside nested objects and arrays.
 * Numeric conversion temporarily replaces the character following the number
 * with NUL and restores it afterwards. Decoding a JSON_TOK_STRING value
 * permanently replaces its closing quote with NUL and returns a string that
 * borrows the input buffer.
 *
 * @warning Only members present in the document are written; an omitted
 * member keeps whatever the target held before the call, so the struct must
 * be initialised beforehand. The returned bitmap covers top-level descriptors
 * only - not sub-object members or array elements past the decoded count -
 * and is indexed by descriptor position, not document order. On a negative
 * return, members decoded before the failure may already be written.
 *
 * @param json Pointer to JSON-encoded value to be parsed
 * @param len Length of JSON-encoded value
 * @param descr Pointer to the descriptor array
 * @param descr_len Number of elements in the descriptor array. Must be less
 * than 63 due to implementation detail reasons (if more fields are
 * necessary, use two descriptors)
 * @param val Pointer to the struct to hold the decoded values
 *
 * @return < 0 if error, bitmap of decoded fields on success (bit 0
 * is set if first field in the descriptor has been properly decoded, etc).
 */
int64_t json_obj_parse(char *json, size_t len,
	const struct json_obj_descr *descr, size_t descr_len,
	void *val);

/**
 * @brief Parses the JSON-encoded array pointed to by @a json, with
 * size @a len, according to the descriptor pointed to by @a descr.
 * Values are stored in a struct pointed to by @a val.  Set up the
 * descriptor like this:
 *
 * @code{.c}
 * struct s { int32_t foo; char *bar; };
 * struct json_obj_descr descr[] = {
 *    JSON_OBJ_DESCR_PRIM(struct s, foo, JSON_TOK_NUMBER),
 *    JSON_OBJ_DESCR_PRIM(struct s, bar, JSON_TOK_STRING),
 * };
 * struct a { struct s baz[10]; size_t count; };
 * struct json_obj_descr array[] = {
 *    JSON_OBJ_DESCR_OBJ_ARRAY(struct a, baz, 10, count,
 *                             descr, ARRAY_SIZE(descr)),
 * };
 * @endcode
 *
 * Since this parser is designed for machine-to-machine communications, some
 * liberties were taken to simplify the design:
 * (1) strings are not unescaped (but only valid escape sequences are
 * accepted);
 * (2) no UTF-8 validation is performed; and
 * (3) only integer numbers are supported (no strtod() in the minimal libc).
 *
 * @warning The input JSON text may be modified in place. It only needs to be
 * stored in writable memory if the parser performs numeric conversion or
 * decodes a JSON_TOK_STRING value, including inside nested objects and arrays.
 * Numeric conversion temporarily replaces the character following the number
 * with NUL and restores it afterwards. Decoding a JSON_TOK_STRING value
 * permanently replaces its closing quote with NUL and returns a string that
 * borrows the input buffer.
 *
 * @param json Pointer to JSON-encoded array to be parsed
 * @param len Length of JSON-encoded array
 * @param descr Pointer to the descriptor array
 * @param val Pointer to the struct to hold the decoded values
 *
 * @return 0 if array has been successfully parsed. A negative value
 * indicates an error (as defined on errno.h).
 */
int json_arr_parse(char *json, size_t len,
	const struct json_obj_descr *descr, void *val);

/**
 * @brief Initialize single-object array parsing
 *
 * JSON-encoded array data is going to be parsed one object at a time. Data is provided by
 * @a payload with the size of @a len bytes.
 *
 * Function validate that Json Array start is detected and initialize @a json object for
 * Json object parsing separately.
 *
 * @note This function does not modify @a payload. The payload needs to remain
 * valid until all calls to json_arr_separate_parse_object() finish. Those
 * calls may modify the payload in place when performing numeric conversion or
 * decoding JSON_TOK_STRING values, so it needs to be writable by then if such
 * values are decoded.
 *
 * @param json Provide storage for parser states. To be used when parsing the array.
 * @param payload Pointer to JSON-encoded array to be parsed
 * @param len Length of JSON-encoded array
 *
 * @return 0 if array start is detected and initialization is successful or negative error
 * code in case of failure.
 */
int json_arr_separate_object_parse_init(struct json_obj *json, char *payload, size_t len);

/**
 * @brief Parse a single object from array.
 *
 * Parses the JSON-encoded object pointed to by @a json object array, with
 * size @a len, according to the descriptor pointed to by @a descr.
 *
 * @warning The payload passed to json_arr_separate_object_parse_init() only
 * needs to be writable if any call to json_arr_separate_parse_object()
 * performs numeric conversion or decodes a JSON_TOK_STRING value, including
 * inside nested objects and arrays. Numeric conversion temporarily replaces
 * the character following the number with NUL and restores it afterwards.
 * Decoding a JSON_TOK_STRING value permanently replaces its closing quote
 * with NUL and returns a string that borrows the input buffer. If neither
 * happens, read-only memory is sufficient.
 *
 * @param json Pointer to JSON-object message state
 * @param descr Pointer to the descriptor array
 * @param descr_len Number of elements in the descriptor array. Must be less than 31.
 * @param val Pointer to the struct to hold the decoded values
 *
 * @return < 0 if error, 0 for end of message, bitmap of decoded fields on success (bit 0
 * is set if first field in the descriptor has been properly decoded, etc).
 */
int json_arr_separate_parse_object(struct json_obj *json, const struct json_obj_descr *descr,
				   size_t descr_len, void *val);

/**
 * @brief Initialize incremental parsing of a JSON object's members.
 *
 * JSON-encoded object data is going to be walked one top-level member at a time.
 * Data is provided by @a payload with the size of @a len bytes.
 *
 * Validates that a JSON object start is detected and initializes @a json for
 * member-by-member parsing with @ref json_obj_next_key_value. Unlike
 * json_obj_parse(), no descriptor is required up front, which suits callers that
 * dispatch each member to a handler chosen at run time.
 *
 * @note This function and json_obj_next_key_value() do not modify @a payload.
 * The payload needs to remain valid only while the parser is in use or while
 * returned key or value spans are referenced; those spans borrow the input
 * buffer. To decode a returned container span in place, pass an object span to
 * json_obj_parse() or an array span to json_arr_parse(); those calls
 * temporarily modify the payload while converting numbers and permanently
 * replace the closing quote of a JSON_TOK_STRING value with NUL, so the payload
 * needs to be writable by then if such values are decoded.
 *
 * @param json Provide storage for parser state. To be used when walking the object.
 * @param payload Pointer to JSON-encoded object to be parsed
 * @param len Length of JSON-encoded object
 *
 * @return 0 if object start is detected and initialization is successful, or a
 * negative error code in case of failure.
 */
int json_obj_separate_parse_init(struct json_obj *json, char *payload, size_t len);

/**
 * @brief Return the next top-level member of a JSON object.
 *
 * Walks one "key": value member of the object initialized by
 * @ref json_obj_separate_parse_init. The value is returned as a raw, undecoded
 * span in @a kv->value, leaving the caller to route it by key. A scalar spans the
 * value text; an object or array spans the whole balanced @c {...} / @c [...]
 * (its @c type is @ref JSON_TOK_OBJECT_START / @ref JSON_TOK_ARRAY_START). The
 * value span can therefore be handed straight to a decoder such as
 * json_obj_parse() or json_arr_parse(), per @a kv->value.type.
 *
 * @note @a kv->key and @a kv->value point into the @a payload buffer passed to
 * @ref json_obj_separate_parse_init; they are borrowed and stay valid only as
 * long as that buffer does. Copy the span out if a stable or mutable copy is
 * needed (e.g. before parsing it in place).
 *
 * @param json Pointer to JSON-object parser state
 * @param kv Pointer to storage for the returned key and value
 *
 * @return 0 on success with @a kv->key pointing at the member key and
 * @a kv->value holding the raw value span; 0 at the end of the object with
 * @a kv->key set to NULL; a negative error code on malformed input or on
 * container nesting deeper than 64 levels.
 */
int json_obj_next_key_value(struct json_obj *json, struct json_obj_key_value *kv);

/**
 * @brief Escapes the string so it can be used to encode JSON objects
 *
 * @param str The string to escape; the escape string is stored the
 * buffer pointed to by this parameter
 * @param len Points to a size_t containing the size before and after
 * the escaping process
 * @param buf_size The size of buffer str points to
 *
 * @return 0 if string has been escaped properly, or -ENOMEM if there
 * was not enough space to escape the buffer
 */
ssize_t json_escape(char *str, size_t *len, size_t buf_size);

/**
 * @brief Calculates the JSON-escaped string length
 *
 * @param str The string to analyze
 * @param len String size
 *
 * @return The length str would have if it were escaped
 */
size_t json_calc_escaped_len(const char *str, size_t len);

/**
 * @brief Calculates the string length to fully encode an object
 *
 * @param descr Pointer to the descriptor array
 * @param descr_len Number of elements in the descriptor array
 * @param val Struct holding the values
 *
 * @return Number of bytes necessary to encode the values if >0,
 * an error code is returned.
 */
ssize_t json_calc_encoded_len(const struct json_obj_descr *descr,
			      size_t descr_len, const void *val);

/**
 * @brief Calculates the string length to fully encode an array
 *
 * @param descr Pointer to the descriptor array
 * @param val Struct holding the values
 *
 * @return Number of bytes necessary to encode the values if >0,
 * an error code is returned.
 */
ssize_t json_calc_encoded_arr_len(const struct json_obj_descr *descr,
				  const void *val);

/**
 * @brief Encodes an object in a contiguous memory location
 *
 * @param descr Pointer to the descriptor array
 * @param descr_len Number of elements in the descriptor array
 * @param val Struct holding the values
 * @param buffer Buffer to store the JSON data
 * @param buf_size Size of buffer, in bytes, with space for the terminating
 * NUL character
 *
 * @return 0 if object has been successfully encoded. A negative value
 * indicates an error (as defined on errno.h).
 */
int json_obj_encode_buf(const struct json_obj_descr *descr, size_t descr_len,
			const void *val, char *buffer, size_t buf_size);

/**
 * @brief Encodes an array in a contiguous memory location
 *
 * @param descr Pointer to the descriptor array
 * @param val Struct holding the values
 * @param buffer Buffer to store the JSON data
 * @param buf_size Size of buffer, in bytes, with space for the terminating
 * NUL character
 *
 * @return 0 if object has been successfully encoded. A negative value
 * indicates an error (as defined on errno.h).
 */
int json_arr_encode_buf(const struct json_obj_descr *descr, const void *val,
			char *buffer, size_t buf_size);

/**
 * @brief Encodes an object using an arbitrary writer function
 *
 * @param descr Pointer to the descriptor array
 * @param descr_len Number of elements in the descriptor array
 * @param val Struct holding the values
 * @param append_bytes Function to append bytes to the output
 * @param data Data pointer to be passed to the append_bytes callback
 * function.
 *
 * @return 0 if object has been successfully encoded. A negative value
 * indicates an error.
 */
int json_obj_encode(const struct json_obj_descr *descr, size_t descr_len,
		    const void *val, json_append_bytes_t append_bytes,
		    void *data);

/**
 * @brief Encodes an array using an arbitrary writer function
 *
 * @param descr Pointer to the descriptor array
 * @param val Struct holding the values
 * @param append_bytes Function to append bytes to the output
 * @param data Data pointer to be passed to the append_bytes callback
 * function.
 *
 * @return 0 if object has been successfully encoded. A negative value
 * indicates an error.
 */
int json_arr_encode(const struct json_obj_descr *descr, const void *val,
		    json_append_bytes_t append_bytes, void *data);

/**
 * @brief Descriptor for a mixed-type JSON array.
 *
 * This structure describes a top-level JSON array whose elements may be
 * of different types (primitives, objects, arrays, or nested mixed arrays).
 * Each element in the array is described by an entry in a descriptor array.
 *
 * Mixed arrays are useful for parsing and encoding JSON arrays that do not
 * have a homogeneous element type, such as:
 *
 * @code{.json}
 * [ "string", 42, { "foo": 1 }, [1,2,3], true ]
 * @endcode
 *
 * @note This structure and its associated macros are intended for use with
 *       the mixed array parsing and encoding APIs (see json_mixed_arr_parse()).
 *
 * Declare descriptors with the JSON_MIXED_ARR_DESCR_* macros. The members are internal.
 */
struct json_mixed_arr_descr {
	/** @cond INTERNAL_HIDDEN */
	uint32_t type : 7;
	size_t count_offset;

	union {
		struct {
			size_t offset;
			size_t size;
		} primitive;

		struct {
			const struct json_obj_descr *sub_descr;
			size_t sub_descr_len;
			size_t offset;
		} object;

		struct {
			const struct json_obj_descr *element_descr;
			size_t n_elements;
			size_t offset;
		} array;

		struct {
			const struct json_mixed_arr_descr *sub_descr;
			size_t sub_descr_len;
			size_t offset;
		} mixed_array;
	};
	/** @endcond */
};

/**
 * @brief Helper macro to declare a mixed array primitive element descriptor.
 *
 * @param struct_		Struct containing the value.
 * @param field_name_	Field name in the struct.
 * @param type_		Token type for the JSON value (see enum json_tokens).
 * @param count_field_	Field name in the struct for the number of elements.
 *
 * Example:
 * @code{.c}
 * struct foo { int x; size_t x_count; };
 * const struct json_mixed_arr_descr foo_descr[] = {
 *     JSON_MIXED_ARR_DESCR_PRIM(struct foo, x, JSON_TOK_NUMBER, x_count),
 * };
 * @endcode
 */
#define JSON_MIXED_ARR_DESCR_PRIM(struct_, field_name_, type_, count_field_) \
{ \
	.type = type_, \
	.count_offset = offsetof(struct_, count_field_), \
	.primitive = { \
	    .offset = offsetof(struct_, field_name_), \
	    .size = SIZEOF_FIELD(struct_, field_name_) \
	} \
}

/**
 * @brief Helper macro to declare a mixed array object element descriptor.
 *
 * @param struct_		Struct containing the object.
 * @param field_name_	Field name in the struct.
 * @param sub_descr_	Array of json_obj_descr describing the object fields.
 * @param count_field_	Field name in the struct for the number of elements.
 *
 * Example:
 * @code{.c}
 * struct bar { int y; };
 * struct foo { struct bar b; size_t b_count; };
 * const struct json_obj_descr bar_descr[] = { ... };
 * const struct json_mixed_arr_descr foo_descr[] = {
 *     JSON_MIXED_ARR_DESCR_OBJECT(struct foo, b, bar_descr, b_count),
 * };
 * @endcode
 */
#define JSON_MIXED_ARR_DESCR_OBJECT(struct_, field_name_, sub_descr_, count_field_) \
{ \
	.type = JSON_TOK_OBJECT_START, \
	.count_offset = offsetof(struct_, count_field_), \
	.object = { \
		.sub_descr = sub_descr_, \
		.sub_descr_len = ARRAY_SIZE(sub_descr_), \
		.offset = offsetof(struct_, field_name_) \
	} \
}

/**
 * @brief Helper macro to declare a mixed array homogeneous array element descriptor.
 *
 * @param struct_		Struct containing the array.
 * @param field_name_	Field name in the struct.
 * @param max_len_		Maximum number of elements in the array.
 * @param elem_descr_	Element descriptor (pointer to json_obj_descr array).
 * @param count_field_	Field name in the struct for the number of elements.
 *
 * Example:
 * @code{.c}
 * struct foo {
 *     int arr[4];
 *     size_t arr_count;
 * };
 * const struct json_obj_descr arr_elem_descr[] = {
 *     JSON_OBJ_DESCR_ARRAY(struct foo, arr, 4, arr_count, JSON_TOK_NUMBER),
 * };
 * const struct json_mixed_arr_descr foo_descr[] = {
 *     JSON_MIXED_ARR_DESCR_ARRAY(struct foo, arr, 4, arr_elem_descr, arr_count),
 * };
 * @endcode
 */
#define JSON_MIXED_ARR_DESCR_ARRAY(struct_, field_name_, max_len_, elem_descr_, count_field_) \
{ \
	.type = JSON_TOK_ARRAY_START, \
	.count_offset = offsetof(struct_, count_field_), \
	.array = { \
		.element_descr = elem_descr_, \
		.n_elements = (max_len_), \
		.offset = offsetof(struct_, field_name_) \
	} \
}

/**
 * @brief Helper macro to declare a nested mixed array element descriptor.
 *
 * @param struct_		Struct containing the nested mixed array.
 * @param field_name_	Field name in the struct.
 * @param sub_descr_	Mixed array descriptor for the nested array.
 * @param count_field_	Field name in the struct for the number of elements.
 *
 * Example:
 * @code{.c}
 * struct foo { ...; size_t nested_count; };
 * const struct json_mixed_arr_descr nested_descr[] = { ... };
 * const struct json_mixed_arr_descr foo_descr[] = {
 *     JSON_MIXED_ARR_DESCR_MIXED_ARRAY(struct foo, nested, nested_descr, nested_count),
 * };
 * @endcode
 */
#define JSON_MIXED_ARR_DESCR_MIXED_ARRAY(struct_, field_name_, sub_descr_, count_field_) \
{ \
	.type = JSON_TOK_MIXED_ARRAY, \
	.count_offset = offsetof(struct_, count_field_), \
	.mixed_array = { \
		.sub_descr = sub_descr_, \
		.sub_descr_len = ARRAY_SIZE(sub_descr_), \
		.offset = offsetof(struct_, field_name_) \
	} \
}

/**
 * @brief Parse a JSON mixed array into a C structure.
 *
 * This function parses a JSON array (which may contain elements of varying types)
 * according to the provided mixed array descriptor and stores the result in the
 * user-supplied structure.
 *
 * @warning The input JSON text may be modified in place. It only needs to be
 * stored in writable memory if the parser performs numeric conversion, decodes
 * a JSON_TOK_STRING value, or decodes a JSON_TOK_ENCODED_OBJ value. Numeric
 * conversion temporarily replaces the character following the number with NUL
 * and restores it afterwards. Decoding a JSON_TOK_STRING value permanently
 * replaces its closing quote with NUL. Decoding a JSON_TOK_ENCODED_OBJ value
 * permanently replaces the closing quote of a string value, or the character
 * following an object or array value, with NUL. String and encoded-object
 * values return pointers that borrow the input buffer.
 *
 * @param json		Pointer to the input JSON string.
 * @param len		Length of the input JSON string.
 * @param descr		Descriptor array describing the structure of the mixed array.
 * @param descr_len	Number of elements in the descriptor array.
 * @param val		Pointer to the structure to populate with parsed data.
 *
 * @return < 0 if error, number of elements parsed on success.
 */
int json_mixed_arr_parse(char *json, size_t len,
			 const struct json_mixed_arr_descr *descr,
			 size_t descr_len, void *val);

/**
 * @brief Encode a C structure as a JSON mixed array.
 *
 * This function encodes a C structure, described by the mixed array descriptor,
 * as a JSON array.
 *
 * @param descr		Descriptor array describing the structure of the mixed array.
 * @param descr_len	Number of elements in the descriptor array.
 * @param val		Pointer to the structure to encode.
 * @param append_bytes Function to append bytes to the output
 * @param data Data pointer to be passed to the append_bytes callback
 * function.
 *
 * @return 0 if mixed array has been successfully encoded. Negative error code on failure.
 */
int json_mixed_arr_encode(const struct json_mixed_arr_descr *descr,
			  size_t descr_len, void *val,
			  json_append_bytes_t append_bytes,
			  void *data);

/**
 * @brief Encode a C structure as a JSON mixed array into a buffer.
 *
 * This function encodes a C structure, described by the mixed array descriptor,
 * as a JSON array and writes the result into the provided buffer.
 *
 * @param descr		Descriptor array describing the structure of the mixed array.
 * @param descr_len	Number of elements in the descriptor array.
 * @param val		Pointer to the structure to encode.
 * @param buffer	Output buffer to write the JSON string.
 * @param buf_size	Size of the output buffer.
 *
 * @return 0 if mixed array has been successfully encoded. Negative error code on failure.
 */
int json_mixed_arr_encode_buf(const struct json_mixed_arr_descr *descr,
			      size_t descr_len, void *val,
			      char *buffer, size_t buf_size);

/**
 * @brief Calculate the length of the encoded JSON mixed array.
 *
 * This function calculates the number of bytes required to encode the given
 * structure as a JSON mixed array, according to the provided descriptor.
 *
 * @param descr		Descriptor array describing the structure of the mixed array.
 * @param descr_len	Number of elements in the descriptor array.
 * @param val		Pointer to the structure to encode.
 *
 * @return		Number of bytes required for encoding, or negative error code.
 */
ssize_t json_calc_mixed_arr_len(const struct json_mixed_arr_descr *descr,
				size_t descr_len, void *val);

#ifdef __cplusplus
}
#endif

/**
 * @}
 */
#endif /* ZEPHYR_INCLUDE_DATA_JSON_H_ */
