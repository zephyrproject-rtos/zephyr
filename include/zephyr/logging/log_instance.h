/*
 * Copyright (c) 2018 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Header file for log instance registration.
 * @ingroup log_api
 */

#ifndef ZEPHYR_INCLUDE_LOGGING_LOG_INSTANCE_H_
#define ZEPHYR_INCLUDE_LOGGING_LOG_INSTANCE_H_

#include <zephyr/types.h>
#include <zephyr/sys/iterable_sections.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @cond INTERNAL_HIDDEN */

/** @brief Constant data associated with the source of log messages. */
struct log_source_const_data {
	const char *name;
	uint8_t level;
};

/** @brief Dynamic data associated with the source of log messages. */
struct log_source_dynamic_data {
	uint32_t filters;
#if defined(CONFIG_64BIT)
	/* Workaround: Ensure that structure size is a multiple of 8 bytes. */
	uint32_t dummy_64;
#endif
};

/**
 * @brief Anchor for data associated with a log source.
 *
 * log_const and log_dynamic entries are accessed by index (source ID), so
 * the linker sees no direct reference from module code to individual entries
 * and cannot garbage-collect them selectively. Each anchor is a plain variable
 * that lives in the same translation unit as the module code and holds
 * pointers to its const and dynamic entries. Logging call sites reference the
 * anchor by address, creating the reference chain the linker needs to keep
 * entries for live modules and collect entries for unused ones.
 */
struct log_source_anchor {
	const struct log_source_const_data *const_data;
#if defined(CONFIG_LOG_RUNTIME_FILTERING)
	struct log_source_dynamic_data *dynamic_data;
#endif
};

/** @endcond */

/**
 * @addtogroup log_api
 * @{
 */

/**
 * @name Instance registration
 * @{
 */

/** @internal
 *
 * Creates name of variable and section for constant log data.
 *
 *  @param _name Name.
 */
#define Z_LOG_ITEM_CONST_DATA(_name) UTIL_CAT(log_const_, _name)

/** @internal
 *
 * Creates name of variable for a log source anchor.
 *
 * @param _name Name.
 */
#define Z_LOG_ITEM_ANCHOR(_name) UTIL_CAT(log_anchor_, _name)

/** @internal
 *
 * Create static logging instance in read only memory.
 *
 * @param _name name of the module. With added prefix forms name of variable and
 * memory section.
 *
 * @param _str_name Name of the module that will be used when message is formatted.
 *
 * @param _level Messages up to this level are compiled in.
 */
#define Z_LOG_CONST_ITEM_REGISTER(_name, _str_name, _level)		       \
	const STRUCT_SECTION_ITERABLE_ALTERNATE(log_const,		       \
		log_source_const_data,					       \
		Z_LOG_ITEM_CONST_DATA(_name)) =				       \
	{								       \
		.name = _str_name,					       \
		.level  = (_level),					       \
	}

/** @brief Initialize pointer to logger instance with explicitly provided object.
 *
 * Macro can be used to initialized a pointer with object that is not unique to
 * the given instance, thus not created with @ref LOG_INSTANCE_REGISTER.
 *
 * @param _name Name of the structure element for holding logging object.
 * @param _object Pointer to a logging instance object.
 */
#define LOG_OBJECT_PTR_INIT(_name, _object) \
	IF_ENABLED(CONFIG_LOG, (._name = _object,))

/** @internal
 *
 * Create a name for which contains module and instance names.
 */
#define Z_LOG_INSTANCE_FULL_NAME(_module_name, _inst_name) \
	UTIL_CAT(_module_name, UTIL_CAT(_, _inst_name))

/** @internal
 *
 * Returns an anchor associated with a given logging instance.
 *
 * @param _name Name of the instance.
 *
 * @return Pointer to the instance anchor.
 */
#if defined(CONFIG_LOG_RUNTIME_FILTERING)
#define Z_LOG_OBJECT_PTR(_name) (&Z_LOG_ITEM_ANCHOR(_name))
#else
#define Z_LOG_OBJECT_PTR(_name) (&Z_LOG_ITEM_CONST_DATA(_name))
#endif

/** @brief Get pointer to a logging instance.
 *
 * Instance is identified by @p _module_name and @p _inst_name.
 *
 * @param _module_name Module name.
 * @param _inst_name Instance name.
 *
 * @return Pointer to a logging instance.
 */
#define LOG_INSTANCE_PTR(_module_name, _inst_name) \
	Z_LOG_OBJECT_PTR(Z_LOG_INSTANCE_FULL_NAME(_module_name, _inst_name))

/** @brief Macro for initializing a pointer to the logger instance.
 *
 * @p _module_name and @p _inst_name are concatenated to form a name of the object.
 *
 * Macro is intended to be used in user structure initializer to initialize a field
 * in the structure that holds pointer to the logging instance. Structure field
 * should be declared using @p LOG_INSTANCE_PTR_DECLARE.
 *
 * @param _name Name of a structure element that have a pointer to logging instance object.
 * @param _module_name Module name.
 * @param _inst_name Instance name.
 */
#define LOG_INSTANCE_PTR_INIT(_name, _module_name, _inst_name)	   \
	LOG_OBJECT_PTR_INIT(_name, LOG_INSTANCE_PTR(_module_name, _inst_name))

#if defined(CONFIG_LOG_RUNTIME_FILTERING)
#define Z_LOG_INSTANCE_STRUCT const volatile struct log_source_anchor
#else
#define Z_LOG_INSTANCE_STRUCT const struct log_source_const_data
#endif

/**
 * @brief Declare a logger instance pointer in the module structure.
 *
 * If logging is disabled then element in the structure is still declared to avoid
 * compilation issues. If compiler supports zero length arrays then it is utilized
 * to not use any space, else a byte array is created.
 *
 * @param _name Name of a structure element that will have a pointer to logging
 * instance object.
 */
#define LOG_INSTANCE_PTR_DECLARE(_name)	\
	COND_CODE_1(CONFIG_LOG, (Z_LOG_INSTANCE_STRUCT * _name), \
				(int _name[TOOLCHAIN_HAS_ZLA ? 0 : 1]))

#define Z_LOG_RUNTIME_INSTANCE_REGISTER(_module_name, _inst_name) \
	STRUCT_SECTION_ITERABLE_ALTERNATE(log_dynamic, log_source_dynamic_data, \
			LOG_INSTANCE_DYNAMIC_DATA(_module_name, _inst_name))

#define Z_LOG_SOURCE_ANCHOR_REGISTER(_name)                                                       \
	const volatile struct log_source_anchor Z_LOG_ITEM_ANCHOR(_name) __used = {                \
		.const_data = &Z_LOG_ITEM_CONST_DATA(_name),                                    \
		IF_ENABLED(CONFIG_LOG_RUNTIME_FILTERING,                                         \
			   (.dynamic_data = &LOG_ITEM_DYNAMIC_DATA(_name),))                     \
	}

#define Z_LOG_INSTANCE_REGISTER(_module_name, _inst_name, _level) \
	Z_LOG_CONST_ITEM_REGISTER( \
		Z_LOG_INSTANCE_FULL_NAME(_module_name, _inst_name), \
		STRINGIFY(_module_name._inst_name), \
		_level); \
	IF_ENABLED(CONFIG_LOG_RUNTIME_FILTERING, \
		   (Z_LOG_RUNTIME_INSTANCE_REGISTER(_module_name, _inst_name);)) \
	IF_ENABLED(CONFIG_LOG_RUNTIME_FILTERING, \
		   (Z_LOG_SOURCE_ANCHOR_REGISTER( \
			Z_LOG_INSTANCE_FULL_NAME(_module_name, _inst_name));))

/**
 * @brief Macro for registering instance for logging with independent filtering.
 *
 * Module instance provides filtering of logs on instance level instead of
 * module level. Instance create using this macro can later on be used with
 * @ref LOG_INSTANCE_PTR_INIT or referenced by @ref LOG_INSTANCE_PTR.
 *
 * @param _module_name Module name.
 * @param _inst_name Instance name.
 * @param _level Initial static filtering.
 */
#define LOG_INSTANCE_REGISTER(_module_name, _inst_name, _level) \
	IF_ENABLED(CONFIG_LOG, (Z_LOG_INSTANCE_REGISTER(_module_name, _inst_name, _level)))

/** @} */

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_LOGGING_LOG_INSTANCE_H_ */
