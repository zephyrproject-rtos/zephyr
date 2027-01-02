/*
 * Copyright 2022 NXP
 * Copyright 2022 Nordic Semiconductor ASA
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/shell/shell.h>
#include <zephyr/drivers/regulator.h>
#include <zephyr/toolchain.h>

#if defined(CONFIG_REGULATOR_CONSUMER)

#include <zephyr/drivers/regulator/regulator_consumer.h>
#include <zephyr/sys/slist.h>

struct regulator_shell_config {
	sys_slist_t reg_shell_list;
};

struct regulator_shell_consumer {
	const struct device *rdev;
	struct regulator reg;
	sys_snode_t node;
};

static K_MUTEX_DEFINE(reg_consumer_lock);

static struct regulator_shell_config reg_shell_config = {
	.reg_shell_list = SYS_SLIST_STATIC_INIT(&reg_shell_config.reg_shell_list),
};

static struct regulator_shell_consumer *alloc_regulator_consumer(const struct device *dev,
								 struct shell_static_entry *entry)
{
	struct regulator_shell_consumer *consumer = NULL;
	int ret;

	if (dev == NULL || entry == NULL) {
		return NULL;
	}

	consumer = calloc(1, sizeof(*consumer));

	if (consumer == NULL) {
		entry->syntax = NULL;
		return NULL;
	}

	consumer->rdev = dev;
	consumer->reg.rdev = dev;

	ret = regulator_get(&consumer->reg);

	/*
	 * For single consumer devices, dont fail rather mark this regulator
	 * inaccessible from regulator-shell.
	 */
	if (ret == -EPERM) {
		consumer->reg.rdev = NULL;
	}

	if (ret < 0 && ret != -EPERM) {
		free(consumer);
		return NULL;
	}

	sys_slist_append(&reg_shell_config.reg_shell_list, &consumer->node);

	return consumer;
}

static struct regulator_shell_consumer *find_registered_consumer(const struct device *dev)
{
	struct regulator_shell_consumer *consumer = NULL, *safe_node = NULL;

	if (dev == NULL) {
		return NULL;
	}

	k_mutex_lock(&reg_consumer_lock, K_NO_WAIT);

	/* list may be empty if no subcmd used */
	if (sys_slist_is_empty(&reg_shell_config.reg_shell_list)) {
		goto exit;
	}

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&reg_shell_config.reg_shell_list, consumer, safe_node,
					  node) {
		if (consumer->rdev == dev) {
			goto exit;
		}
	}

	consumer = NULL;
exit:
	k_mutex_unlock(&reg_consumer_lock);

	return consumer;
}

static void get_regulator_handle(const struct device *dev, struct shell_static_entry *entry)
{
	struct regulator_shell_consumer *consumer = NULL;

	k_mutex_lock(&reg_consumer_lock, K_NO_WAIT);

	if (sys_slist_is_empty(&reg_shell_config.reg_shell_list)) {
		consumer = alloc_regulator_consumer(dev, entry);

		if (consumer == NULL) {
			entry->syntax = NULL;
			goto uninit_exit;
		}

		goto exit;
	}

	consumer = find_registered_consumer(dev);

	if (consumer == NULL) {
		consumer = alloc_regulator_consumer(dev, entry);
		if (consumer == NULL) {
			entry->syntax = NULL;
			goto uninit_exit;
		}
	}
exit:
	entry->syntax = dev->name;
uninit_exit:
	entry->handler = NULL;
	entry->help = NULL;
	entry->subcmd = NULL;

	k_mutex_unlock(&reg_consumer_lock);
}
#else
static void get_regulator_handle(const struct device *dev, struct shell_static_entry *entry)
{
	entry->syntax = (dev != NULL) ? dev->name : NULL;
	entry->handler = NULL;
	entry->help = NULL;
	entry->subcmd = NULL;
}
#endif

static int strtomicro(char *inp, char units, int32_t *val)
{
	size_t len, start, end;
	int32_t mult, decdiv = 1;

	len = strlen(inp);
	if (len < 2) {
		return -EINVAL;
	}

	/* suffix */
	if (tolower(inp[len - 1]) != units) {
		return -EINVAL;
	}

	if ((len > 2) && (inp[len - 2] == 'u')) {
		mult = 1;
		end = len - 3;
	} else if ((len > 2) && (inp[len - 2] == 'm')) {
		mult = 1000;
		end = len - 3;
	} else if (isdigit((unsigned char)inp[len - 2]) > 0) {
		mult = 1000000;
		end = len - 2;
	} else {
		return -EINVAL;
	}

	/* optional prefix (sign) */
	if (inp[0] == '-') {
		mult *= -1;
		start = 1;
	} else if (inp[0] == '+') {
		start = 1;
	} else {
		start = 0;
	}

	/* numeric part */
	*val = 0;
	for (size_t i = start; (i <= end) && (decdiv <= mult); i++) {
		if (isdigit((unsigned char)inp[i]) > 0) {
			*val = *val * 10 / decdiv +
			       (int32_t)(inp[i] - '0') * mult / decdiv;
			if (decdiv > 1) {
				mult /= 10;
			}
		} else if (inp[i] == '.') {
			decdiv = 10;
		} else {
			return -EINVAL;
		}
	}

	return 0;
}

static void microtoshell(const struct shell *sh, char unit, int32_t val)
{
	if (val > 100000) {
		shell_print(sh, "%d.%06d %c", val / 1000000, val % 1000000, unit);
	} else if (val > 1000) {
		shell_print(sh, "%d.%03d m%c", val / 1000, val % 1000, unit);
	} else {
		shell_print(sh, "%d u%c", val, unit);
	}
}

static int cmd_enable(const struct shell *sh, size_t argc, char **argv)
{
	const struct device *dev;
	int ret;

	ARG_UNUSED(argc);

	dev = shell_device_get_binding(argv[1]);
	if (dev == NULL) {
		shell_error(sh, "Regulator device %s not available", argv[1]);
		return -ENODEV;
	}

#if defined(CONFIG_REGULATOR_CONSUMER)
	struct regulator_shell_consumer *reg = NULL;

	reg = find_registered_consumer(dev);
	if (reg == NULL || reg->reg.rdev == NULL) {
		shell_error(sh, "Regulator device %s not available", argv[1]);
		return -ENODEV;
	}

	ret = regulator_enable(&reg->reg);
#else
	ret = regulator_enable(dev);
#endif
	if (ret < 0) {
		shell_error(sh, "Could not enable regulator (%d)", ret);
		return ret;
	}

	return 0;
}

static int cmd_disable(const struct shell *sh, size_t argc, char **argv)
{
	const struct device *dev;
	int ret;

	ARG_UNUSED(argc);

	dev = shell_device_get_binding(argv[1]);
	if (dev == NULL) {
		shell_error(sh, "Regulator device %s not available", argv[1]);
		return -ENODEV;
	}

#if defined(CONFIG_REGULATOR_CONSUMER)
	struct regulator_shell_consumer *reg = NULL;

	reg = find_registered_consumer(dev);
	if (reg == NULL || reg->reg.rdev == NULL) {
		shell_error(sh, "Regulator device %s not available", argv[1]);
		return -ENODEV;
	}

	ret = regulator_disable(&reg->reg);
#else
	ret = regulator_disable(dev);
#endif
	if (ret < 0) {
		shell_error(sh, "Could not disable regulator (%d)", ret);
		return ret;
	}

	return 0;
}

static int cmd_is_enabled(const struct shell *sh, size_t argc, char **argv)
{
	const struct device *dev;
	bool ret;

	ARG_UNUSED(argc);

	dev = shell_device_get_binding(argv[1]);
	if (dev == NULL) {
		shell_error(sh, "Regulator device %s not available", argv[1]);
		return -ENODEV;
	}

#if defined(CONFIG_REGULATOR_CONSUMER)
	struct regulator_shell_consumer *reg = NULL;

	reg = find_registered_consumer(dev);
	if (reg == NULL || reg->reg.rdev == NULL) {
		shell_error(sh, "Regulator device %s not available", argv[1]);
		return -ENODEV;
	}

	ret = regulator_is_enabled(&reg->reg);
#else
	ret = regulator_is_enabled(dev);
#endif
	if (ret == true) {
		shell_print(sh, "Regulator is enabled");
	} else {
		shell_print(sh, "Regulator is disabled");
	}

	return 0;
}

static int cmd_vlist(const struct shell *sh, size_t argc, char **argv)
{
	const struct device *dev;
	unsigned int volt_cnt;
	int32_t last_volt_uv = 0;

	ARG_UNUSED(argc);

	dev = shell_device_get_binding(argv[1]);
	if (dev == NULL) {
		shell_error(sh, "Regulator device %s not available", argv[1]);
		return -ENODEV;
	}

#if defined(CONFIG_REGULATOR_CONSUMER)
	struct regulator_shell_consumer *reg = NULL;

	reg = find_registered_consumer(dev);
	if (reg == NULL || reg->reg.rdev == NULL) {
		shell_error(sh, "Regulator device %s not available", argv[1]);
		return -ENODEV;
	}

	volt_cnt = regulator_count_voltages(&reg->reg);
#else
	volt_cnt = regulator_count_voltages(dev);
#endif

	for (unsigned int i = 0U; i < volt_cnt; i++) {
		int32_t volt_uv = 0;

#if defined(CONFIG_REGULATOR_CONSUMER)
		(void)regulator_list_voltage(&reg->reg, i, &volt_uv);
#else
		(void)regulator_list_voltage(dev, i, &volt_uv);
#endif
		/* do not print repeated voltages */
		if ((i == 0U) || (last_volt_uv != volt_uv)) {
			microtoshell(sh, 'V', volt_uv);
		}

		last_volt_uv = volt_uv;
	}

	return 0;
}

static int cmd_vset(const struct shell *sh, size_t argc, char **argv)
{
	const struct device *dev;
	int32_t min_uv, max_uv;
	int ret;

	dev = shell_device_get_binding(argv[1]);
	if (dev == NULL) {
		shell_error(sh, "Regulator device %s not available", argv[1]);
		return -ENODEV;
	}

	ret = strtomicro(argv[2], 'v', &min_uv);
	if (ret < 0) {
		shell_error(sh, "Invalid min. voltage: %s", argv[2]);
		return ret;
	}

	if (argc == 4) {
		ret = strtomicro(argv[3], 'v', &max_uv);
		if (ret < 0) {
			shell_error(sh, "Invalid max. voltage: %s", argv[3]);
			return ret;
		}
	} else {
		max_uv = min_uv;
	}

#if defined(CONFIG_REGULATOR_CONSUMER)
	struct regulator_shell_consumer *reg = NULL;

	reg = find_registered_consumer(dev);
	if (reg == NULL || reg->reg.rdev == NULL) {
		shell_error(sh, "Regulator device %s not available", argv[1]);
		return -ENODEV;
	}

	ret = regulator_set_voltage(&reg->reg, min_uv, max_uv);
#else
	ret = regulator_set_voltage(dev, min_uv, max_uv);
#endif
	if (ret < 0) {
		shell_error(sh, "Could not set voltage (%d)", ret);
		return ret;
	}

	return 0;
}

static int cmd_vget(const struct shell *sh, size_t argc, char **argv)
{
	const struct device *dev;
	int32_t volt_uv;
	int ret;

	ARG_UNUSED(argc);

	dev = shell_device_get_binding(argv[1]);
	if (dev == NULL) {
		shell_error(sh, "Regulator device %s not available", argv[1]);
		return -ENODEV;
	}

#if defined(CONFIG_REGULATOR_CONSUMER)
	struct regulator_shell_consumer *reg = NULL;

	reg = find_registered_consumer(dev);
	if (reg == NULL || reg->reg.rdev == NULL) {
		shell_error(sh, "Regulator device %s not available", argv[1]);
		return -ENODEV;
	}

	ret = regulator_get_voltage(&reg->reg, &volt_uv);
#else
	ret = regulator_get_voltage(dev, &volt_uv);
#endif
	if (ret < 0) {
		shell_error(sh, "Could not get voltage (%d)", ret);
		return ret;
	}

	microtoshell(sh, 'V', volt_uv);

	return 0;
}

static int cmd_clist(const struct shell *sh, size_t argc, char **argv)
{
	const struct device *dev;
	unsigned int current_cnt;
	int32_t last_current_ua = 0;

	ARG_UNUSED(argc);

	dev = shell_device_get_binding(argv[1]);
	if (dev == NULL) {
		shell_error(sh, "Regulator device %s not available", argv[1]);
		return -ENODEV;
	}

#if defined(CONFIG_REGULATOR_CONSUMER)
	struct regulator_shell_consumer *reg = NULL;

	reg = find_registered_consumer(dev);
	if (reg == NULL || reg->reg.rdev == NULL) {
		shell_error(sh, "Regulator device %s not available", argv[1]);
		return -ENODEV;
	}

	current_cnt = regulator_count_current_limits(&reg->reg);
#else
	current_cnt = regulator_count_current_limits(dev);
#endif
	for (unsigned int i = 0U; i < current_cnt; i++) {
		int32_t current_ua = 0;

#if defined(CONFIG_REGULATOR_CONSUMER)
		(void)regulator_list_current_limit(&reg->reg, i, &current_ua);
#else
		(void)regulator_list_current_limit(dev, i, &current_ua);
#endif

		/* do not print repeated current limits */
		if ((i == 0U) || (last_current_ua != current_ua)) {
			microtoshell(sh, 'A', current_ua);
		}

		last_current_ua = current_ua;
	}

	return 0;
}

static int cmd_iset(const struct shell *sh, size_t argc, char **argv)
{
	const struct device *dev;
	int32_t min_ua, max_ua;
	int ret;

	dev = shell_device_get_binding(argv[1]);
	if (dev == NULL) {
		shell_error(sh, "Regulator device %s not available", argv[1]);
		return -ENODEV;
	}

	ret = strtomicro(argv[2], 'a', &min_ua);
	if (ret < 0) {
		shell_error(sh, "Invalid min. current: %s", argv[2]);
		return ret;
	}
	if (argc == 4) {
		ret = strtomicro(argv[3], 'a', &max_ua);
		if (ret < 0) {
			shell_error(sh, "Invalid max. current: %s", argv[3]);
			return ret;
		}
	} else {
		max_ua = min_ua;
	}

#if defined(CONFIG_REGULATOR_CONSUMER)
	struct regulator_shell_consumer *reg = NULL;

	reg = find_registered_consumer(dev);
	if (reg == NULL || reg->reg.rdev == NULL) {
		shell_error(sh, "Regulator device %s not available", argv[1]);
		return -ENODEV;
	}

	ret = regulator_set_current_limit(&reg->reg, min_ua, max_ua);
#else
	ret = regulator_set_current_limit(dev, min_ua, max_ua);
#endif
	if (ret < 0) {
		shell_error(sh, "Could not set current limit (%d)", ret);
		return ret;
	}

	return 0;
}

static int cmd_iget(const struct shell *sh, size_t argc, char **argv)
{
	const struct device *dev;
	int32_t curr_ua;
	int ret;

	ARG_UNUSED(argc);

	dev = shell_device_get_binding(argv[1]);
	if (dev == NULL) {
		shell_error(sh, "Regulator device %s not available", argv[1]);
		return -ENODEV;
	}

#if defined(CONFIG_REGULATOR_CONSUMER)
	struct regulator_shell_consumer *reg = NULL;

	reg = find_registered_consumer(dev);
	if (reg == NULL || reg->reg.rdev == NULL) {
		shell_error(sh, "Regulator device %s not available", argv[1]);
		return -ENODEV;
	}

	ret = regulator_get_current_limit(&reg->reg, &curr_ua);
#else
	ret = regulator_get_current_limit(dev, &curr_ua);
#endif
	if (ret < 0) {
		shell_error(sh, "Could not get current limit (%d)", ret);
		return ret;
	}

	microtoshell(sh, 'A', curr_ua);

	return 0;
}

static int cmd_modeset(const struct shell *sh, size_t argc, char **argv)
{
	const struct device *dev;
	regulator_mode_t mode;
	int ret;

	ARG_UNUSED(argc);

	dev = shell_device_get_binding(argv[1]);
	if (dev == NULL) {
		shell_error(sh, "Regulator device %s not available", argv[1]);
		return -ENODEV;
	}

	mode = (regulator_mode_t)strtoul(argv[2], NULL, 10);

#if defined(CONFIG_REGULATOR_CONSUMER)
	struct regulator_shell_consumer *reg = NULL;

	reg = find_registered_consumer(dev);
	if (reg == NULL || reg->reg.rdev == NULL) {
		shell_error(sh, "Regulator device %s not available", argv[1]);
		return -ENODEV;
	}

	ret = regulator_set_mode(&reg->reg, mode);
#else
	ret = regulator_set_mode(dev, mode);
#endif
	if (ret < 0) {
		shell_error(sh, "Could not set mode (%d)", ret);
		return ret;
	}

	return 0;
}

static int cmd_modeget(const struct shell *sh, size_t argc, char **argv)
{
	const struct device *dev;
	regulator_mode_t mode;
	int ret;

	ARG_UNUSED(argc);

	dev = shell_device_get_binding(argv[1]);
	if (dev == NULL) {
		shell_error(sh, "Regulator device %s not available", argv[1]);
		return -ENODEV;
	}

#if defined(CONFIG_REGULATOR_CONSUMER)
	struct regulator_shell_consumer *reg = NULL;

	reg = find_registered_consumer(dev);
	if (reg == NULL || reg->reg.rdev == NULL) {
		shell_error(sh, "Regulator device %s not available", argv[1]);
		return -ENODEV;
	}

	ret = regulator_get_mode(&reg->reg, &mode);
#else
	ret = regulator_get_mode(dev, &mode);
#endif
	if (ret < 0) {
		shell_error(sh, "Could not get mode (%d)", ret);
		return ret;
	}

	shell_print(sh, "Mode: %u", (unsigned int)mode);

	return 0;
}

static int cmd_adset(const struct shell *sh, size_t argc, char **argv)
{
	const struct device *dev;
	bool ad;
	int ret;

	ARG_UNUSED(argc);

	dev = shell_device_get_binding(argv[1]);
	if (dev == NULL) {
		shell_error(sh, "Regulator device %s not available", argv[1]);
		return -ENODEV;
	}

	if (strcmp(argv[2], "enable") == 0) {
		ad = true;
	} else if (strcmp(argv[2], "disable") == 0) {
		ad = false;
	} else {
		shell_error(sh, "Invalid parameter");
		return -EINVAL;
	}

#if defined(CONFIG_REGULATOR_CONSUMER)
	struct regulator_shell_consumer *reg = NULL;

	reg = find_registered_consumer(dev);
	if (reg == NULL || reg->reg.rdev == NULL) {
		shell_error(sh, "Regulator device %s not available", argv[1]);
		return -ENODEV;
	}

	ret = regulator_set_active_discharge(&reg->reg, ad);
#else
	ret = regulator_set_active_discharge(dev, ad);
#endif
	if (ret < 0) {
		shell_error(sh, "Could not set active discharge (%d)", ret);
		return ret;
	}

	return 0;
}

static int cmd_adget(const struct shell *sh, size_t argc, char **argv)
{
	const struct device *dev;
	bool ad;
	int ret;

	ARG_UNUSED(argc);

	dev = shell_device_get_binding(argv[1]);
	if (dev == NULL) {
		shell_error(sh, "Regulator device %s not available", argv[1]);
		return -ENODEV;
	}

#if defined(CONFIG_REGULATOR_CONSUMER)
	struct regulator_shell_consumer *reg = NULL;

	reg = find_registered_consumer(dev);
	if (reg == NULL || reg->reg.rdev == NULL) {
		shell_error(sh, "Regulator device %s not available", argv[1]);
		return -ENODEV;
	}

	ret = regulator_get_active_discharge(&reg->reg, &ad);
#else
	ret = regulator_get_active_discharge(dev, &ad);
#endif
	if (ret < 0) {
		shell_error(sh, "Could not get active discharge (%d)", ret);
		return ret;
	}

	shell_print(sh, "Active Discharge: %s", ad ? "enabled" : "disabled");

	return 0;
}

static int cmd_errors(const struct shell *sh, size_t argc, char **argv)
{
	const struct device *dev;
	regulator_error_flags_t errors;
	int ret;

	ARG_UNUSED(argc);

	dev = shell_device_get_binding(argv[1]);
	if (dev == NULL) {
		shell_error(sh, "Regulator device %s not available", argv[1]);
		return -ENODEV;
	}

#if defined(CONFIG_REGULATOR_CONSUMER)
	struct regulator_shell_consumer *reg = NULL;

	reg = find_registered_consumer(dev);
	if (reg == NULL || reg->reg.rdev == NULL) {
		shell_error(sh, "Regulator device %s not available", argv[1]);
		return -ENODEV;
	}

	ret = regulator_get_error_flags(&reg->reg, &errors);
#else
	ret = regulator_get_error_flags(dev, &errors);
#endif
	if (ret < 0) {
		shell_error(sh, "Could not get error flags (%d)", ret);
		return ret;
	}

	shell_print(sh, "Overvoltage:\t[%s]",
		    ((errors & REGULATOR_ERROR_OVER_VOLTAGE) != 0U) ? "X"
								    : " ");
	shell_print(sh, "Overcurrent:\t[%s]",
		    ((errors & REGULATOR_ERROR_OVER_CURRENT) != 0U) ? "X"
								    : " ");
	shell_print(sh, "Overtemp.:\t[%s]",
		    ((errors & REGULATOR_ERROR_OVER_TEMP) != 0U) ? "X" : " ");

	return 0;
}

static int cmd_dvsset(const struct shell *sh, size_t argc, char **argv)
{
	const struct device *dev;
	int ret = 0;
	regulator_dvs_state_t state;

	dev = shell_device_get_binding(argv[1]);
	if (dev == NULL) {
		shell_error(sh, "Regulator device %s not available", argv[1]);
		return -ENODEV;
	}

	state = shell_strtoul(argv[2], 10, &ret);
	if (ret < 0) {
		shell_error(sh, "Could not parse state (%d)", ret);
		return ret;
	}

	ret = regulator_parent_dvs_state_set(dev, state);
	if (ret < 0) {
		shell_error(sh, "Could not set DVS state (%d)", ret);
		return ret;
	}

	return 0;
}

static int cmd_shipmode(const struct shell *sh, size_t argc, char **argv)
{
	const struct device *dev;
	int ret;

	ARG_UNUSED(argc);

	dev = shell_device_get_binding(argv[1]);
	if (dev == NULL) {
		shell_error(sh, "Regulator device %s not available", argv[1]);
		return -ENODEV;
	}

	ret = regulator_parent_ship_mode(dev);
	if (ret < 0) {
		shell_error(sh, "Could not enable ship mode (%d)", ret);
		return ret;
	}

	return 0;
}

static bool device_is_regulator(const struct device *dev)
{
	return DEVICE_API_IS(regulator, dev);
}

static bool device_is_regulator_parent(const struct device *dev)
{
	return DEVICE_API_IS(regulator_parent, dev);
}

static void device_name_get_regulator(size_t idx, struct shell_static_entry *entry)
{
	const struct device *dev = shell_device_filter(idx, device_is_regulator);

	get_regulator_handle(dev, entry);
}

static void device_name_get_regulator_parent(size_t idx, struct shell_static_entry *entry)
{
	const struct device *dev = shell_device_filter(idx, device_is_regulator_parent);

	entry->syntax = (dev != NULL) ? dev->name : NULL;
	entry->handler = NULL;
	entry->help = NULL;
	entry->subcmd = NULL;
}

SHELL_DYNAMIC_CMD_CREATE(dsub_device_name, device_name_get_regulator);
SHELL_DYNAMIC_CMD_CREATE(dsub_device_name_parent, device_name_get_regulator_parent);

SHELL_STATIC_SUBCMD_SET_CREATE(
	sub_regulator_cmds,
	SHELL_CMD_ARG(enable, &dsub_device_name, SHELL_HELP("Enable the regulator", "<device>"),
		      cmd_enable, 2, 0),
	SHELL_CMD_ARG(disable, &dsub_device_name, SHELL_HELP("Disable the regulator", "<device>"),
		      cmd_disable, 2, 0),
	SHELL_CMD_ARG(is_enabled, &dsub_device_name, SHELL_HELP("Get regulator status", "<device>"),
		      cmd_is_enabled, 2, 0),
	SHELL_CMD_ARG(vlist, &dsub_device_name, SHELL_HELP("List supported voltages", "<device>"),
		      cmd_vlist, 2, 0),
	SHELL_CMD_ARG(vset, &dsub_device_name,
		      SHELL_HELP("Set voltage\n"
				 "The input requires units, e.g. 200mv, 20.5mv, 10uv, 1v...",
				 "<device> <minimum> [<maximum>]\n"
				 "If maximum is not set, exact voltage will be requested"),
		      cmd_vset, 3, 1),
	SHELL_CMD_ARG(vget, &dsub_device_name, SHELL_HELP("Get voltage", "<device>"), cmd_vget, 2,
		      0),
	SHELL_CMD_ARG(clist, &dsub_device_name,
		      SHELL_HELP("List supported current limits", "<device>"), cmd_clist, 2, 0),
	SHELL_CMD_ARG(iset, &dsub_device_name,
		      SHELL_HELP("Set current limit\n"
				 "The input requires units, e.g. 200ma, 20.5ma, 10ua, 1a...",
				 "<device> <minimum> [<maximum>]\n"
				 "If maximum is not set, exact current will be requested"),
		      cmd_iset, 3, 1),
	SHELL_CMD_ARG(iget, &dsub_device_name, SHELL_HELP("Get current limit", "<device>"),
		      cmd_iget, 2, 0),
	SHELL_CMD_ARG(modeset, &dsub_device_name,
		      SHELL_HELP("Set the mode of the regulator", "<device> <mode identifier>"),
		      cmd_modeset, 3, 0),
	SHELL_CMD_ARG(modeget, &dsub_device_name,
		      SHELL_HELP("Get the mode of the regulator", "<device>"), cmd_modeget, 2, 0),
	SHELL_CMD_ARG(adset, &dsub_device_name,
		      SHELL_HELP("Set active discharge status", "<device> <enable|disable>"),
		      cmd_adset, 3, 0),
	SHELL_CMD_ARG(adget, &dsub_device_name,
		      SHELL_HELP("Get active discharge status", "<device>"), cmd_adget, 2, 0),
	SHELL_CMD_ARG(errors, &dsub_device_name, SHELL_HELP("Get active errors", "<device>"),
		      cmd_errors, 2, 0),
	SHELL_CMD_ARG(dvsset, &dsub_device_name_parent,
		      SHELL_HELP("Set dynamic voltage scaling state",
				 "<device> <state identifier>"),
		      cmd_dvsset, 3, 0),
	SHELL_CMD_ARG(shipmode, &dsub_device_name_parent,
		      SHELL_HELP("Enable ship mode", "<device>"), cmd_shipmode, 2, 0),
	SHELL_SUBCMD_SET_END);

SHELL_CMD_REGISTER(regulator, &sub_regulator_cmds, "Regulator playground",
		   NULL);
