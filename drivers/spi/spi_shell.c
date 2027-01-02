/*
 * Copyright (c) 2024 Astrolight
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/shell/shell.h>
#include <zephyr/sys/util.h>
#include <zephyr/devicetree.h>

#define TXRX_ARGV_SPI_DEV (1)
#define TXRX_ARGV_BYTES   (2)

#define CONF_ARGV_SPI_DEV   (1)
#define CONF_ARGV_FREQUENCY (2)
#define CONF_ARGV_SETTINGS  (3)

#define CS_ARGV_SPI_DEV    (1)
#define CS_ARGV_GPIO_DEV   (2)
#define CS_ARGV_GPIO_PIN   (3)
#define CS_ARGV_GPIO_FLAGS (4)

/* Maximum bytes we can write and read at once */
#define MAX_SPI_BYTES MIN((CONFIG_SHELL_ARGC_MAX - TXRX_ARGV_BYTES), 32)

/* Frequency of an SPI bus until "spi conf" sets one, in Hz */
#define DEFAULT_SPI_FREQUENCY (1000000U)

/* Runs the given fn only if the node_id is a direct child of the SPI
 * controller (i.e. DT_PARENT(node_id) == DT_BUS(node_id)), the controller
 * is of the "spi" device class, the node has the SPI device properties of
 * spi-device.yaml, and the node itself has status okay. This prevents
 * enumerating sub-nodes of SPI devices (for example GPIO sub-devices) which
 * are on the same SPI bus but are not direct children of the controller,
 * the children of controllers that have an SPI bus but no SPI API, such as
 * memory controllers, and nodes on an SPI bus that SPI_CONFIG_DT() cannot
 * describe. spi-interframe-delay-ns stands for those properties: no other
 * binding declares it, and its default makes it present on every node of
 * spi-device.yaml.
 */
#define RUN_FN_ON_SPI_DEVICE(node_id, fn)                                                         \
	COND_CODE_1(DT_ON_BUS(node_id, spi),                                                      \
	(COND_CODE_1(DT_SAME_NODE(DT_PARENT(node_id), DT_BUS(node_id)),                           \
	(COND_CODE_1(DT_NODE_HAS_CLASS(DT_PARENT(node_id), spi),                                  \
	(COND_CODE_1(DT_NODE_HAS_PROP(node_id, spi_interframe_delay_ns),                          \
	(COND_CODE_1(DT_NODE_HAS_STATUS_OKAY(node_id), (fn), ())), ())), ())), ())), ())

/* Struct representing either a spi bus or a spi device. */
struct spi_shell_device {
	/* Device name. Either a spi bus or a spi device. */
	const char *name;
	/* Device name of the spi bus: the same as name for a spi bus. */
	const char *bus_name;
	/* The bus device pointer is resolved from bus_name on first use in
	 * find_spec_by_label(), since the driver of the bus may not be part of the build.
	 */
	struct spi_dt_spec spec;
	/* spec.config holds the settings that "spi conf" and "spi cs" change. Transfers pass one
	 * of these copies of it to the driver, see transfer_config().
	 */
	struct spi_config copies[3];
	/* Configuration passed in the last transfer */
	const struct spi_config *last;
	/* Configuration passed in the last successful transfer, or in the first transfer while
	 * none has succeeded
	 */
	const struct spi_config *last_ok;
	/* *last holds the current settings of spec.config */
	bool synced;
};

/* Struct used to map a label to a name of the associated spi_shell_device. */
struct map {
	/* Either nodelabel or device name of either spi bus or spi device. */
	const char *label;
	/* Device name. This is the same as the name of the associated spi_shell_device struct. */
	const char *name;
};

/* Instantiate a spi_shell_device struct for a spi device node. */
#define INST_SPI_SHELL_DEVICE_AS_SPI_DEV(node_id)                                                  \
	{                                                                                          \
		.name = DEVICE_DT_NAME(node_id),                                                   \
		.bus_name = DEVICE_DT_NAME(DT_BUS(node_id)),                                       \
		.spec = {                                                                          \
			.bus = NULL,                                                               \
			.config = SPI_CONFIG_DT(node_id, 0),                                       \
		},                                                                                 \
	},

/* Instantiate a spi_shell_device struct for a spi bus node. */
#define INST_SPI_SHELL_DEVICE_AS_SPI_BUS(node_id)                                                  \
	{                                                                                          \
		.name = DEVICE_DT_NAME(node_id),                                                   \
		.bus_name = DEVICE_DT_NAME(node_id),                                               \
		.spec = {                                                                          \
			.bus = NULL,                                                               \
			.config =                                                                  \
				{                                                                  \
					.frequency = DEFAULT_SPI_FREQUENCY,                        \
					.operation = SPI_OP_MODE_CONTROLLER | SPI_WORD_SET(8),     \
				},                                                                 \
		},                                                                                 \
	},

#define INST_MAP(nodelabel, node_id)                                                               \
	{.label = STRINGIFY(nodelabel), .name = DEVICE_DT_NAME(node_id)},

#define INST_MAP_FROM_NODE_ID(node_id)                                                             \
	{.label = DEVICE_DT_NAME(node_id), .name = DEVICE_DT_NAME(node_id)},

/* Instantiate spi_shell_device struct from node_id, if node_id is a spi device. */
#define INST_ALL_SPI_DEVICES_AS_SPI_SHELL_DEVICES(node_id)                                         \
	RUN_FN_ON_SPI_DEVICE(node_id, INST_SPI_SHELL_DEVICE_AS_SPI_DEV(node_id))

/* List of spi shell devices. At compile time we instantiate structs for all spi devices
 * and, through the "spi" device class, for all spi buses. The trailing empty struct keeps
 * the array valid when the devicetree contains neither.
 */
static struct spi_shell_device spi_shell_devices[] = {
	DT_FOREACH_STATUS_OKAY_NODE(INST_ALL_SPI_DEVICES_AS_SPI_SHELL_DEVICES)
	DT_FOREACH_CLASS_STATUS_OKAY(spi, INST_SPI_SHELL_DEVICE_AS_SPI_BUS)
	{0}};
static const size_t num_spi_shell_devices = ARRAY_SIZE(spi_shell_devices) - 1U;

#define INST_MAPS_FROM_SPI_DEVICE_NODELABELS(node_id)                                              \
	RUN_FN_ON_SPI_DEVICE(node_id, DT_FOREACH_NODELABEL_VARGS(node_id, INST_MAP, node_id))

#define INST_MAPS_FROM_SPI_DEVICE_NODE_ID(node_id)                                                 \
	RUN_FN_ON_SPI_DEVICE(node_id, INST_MAP_FROM_NODE_ID(node_id))

/* Instantiate map structs for a spi bus node: one for each of its nodelabels and one for
 * its node name.
 */
#define INST_MAPS_FROM_SPI_BUS(node_id)                                                            \
	DT_FOREACH_NODELABEL_VARGS(node_id, INST_MAP, node_id)                                     \
	INST_MAP_FROM_NODE_ID(node_id)

/* A list of maps. At compile time we create maps for all nodelabels and node names of spi
 * devices and spi buses. The trailing empty struct keeps the array valid when the
 * devicetree contains neither.
 */
static struct map maps[] = {
	DT_FOREACH_STATUS_OKAY_NODE(INST_MAPS_FROM_SPI_DEVICE_NODELABELS)
	DT_FOREACH_STATUS_OKAY_NODE(INST_MAPS_FROM_SPI_DEVICE_NODE_ID)
	DT_FOREACH_CLASS_STATUS_OKAY(spi, INST_MAPS_FROM_SPI_BUS)
	{0}};
static const size_t num_maps = ARRAY_SIZE(maps) - 1U;

static bool device_is_gpio(const struct device *dev)
{
	return DEVICE_API_IS(gpio, dev);
}

/**
 * @brief Find spi_dt_spec by label (either nodelabel or nodename).
 *
 * The label can belong to either a spi bus or a spi device. We first look up the name
 * associated with the given label in the maps array. If the name is found, we then search
 * the spi_shell_devices array for a matching name and return the corresponding spi_dt_spec.
 *
 * @param[in] label
 *
 * @return Pointer to spi_dt_spec if found, NULL otherwise.
 */
static struct spi_dt_spec *find_spec_by_label(const char *label)
{
	const char *name = NULL;

	for (size_t i = 0; i < num_maps; i++) {
		if (strcmp(label, maps[i].label) == 0) {
			name = maps[i].name;
			break;
		}
	}

	if (name == NULL) {
		return NULL;
	}

	for (size_t i = 0; i < num_spi_shell_devices; i++) {
		if (strcmp(name, spi_shell_devices[i].name) == 0) {
			struct spi_dt_spec *spec = &spi_shell_devices[i].spec;

			if (spec->bus == NULL) {
				const struct device *dev =
					device_get_binding(spi_shell_devices[i].bus_name);

				if (dev == NULL || !DEVICE_API_IS(spi, dev)) {
					return NULL;
				}
				spec->bus = dev;
			}

			return spec;
		}
	}

	return NULL;
}

static void get_gpio_device_name(size_t idx, struct shell_static_entry *entry)
{
	const struct device *dev = shell_device_filter(idx, device_is_gpio);

	entry->syntax = (dev != NULL) ? dev->name : NULL;
	entry->handler = NULL;
	entry->help = NULL;
	entry->subcmd = NULL;
}

SHELL_DYNAMIC_CMD_CREATE(dsub_get_gpio_device_name, get_gpio_device_name);

static void get_spi_shell_device_name_and_set_gpio_dsub(size_t idx,
							struct shell_static_entry *entry)
{
	if (idx >= num_maps) {
		entry->syntax = NULL;
		return;
	}

	entry->syntax = maps[idx].label;
	entry->handler = NULL;
	entry->help = NULL;
	entry->subcmd = &dsub_get_gpio_device_name;
}

SHELL_DYNAMIC_CMD_CREATE(dsub_get_spi_shell_device_name_and_set_gpio_dsub,
			 get_spi_shell_device_name_and_set_gpio_dsub);

static void get_spi_shell_device_name(size_t idx, struct shell_static_entry *entry)
{
	if (idx >= num_maps) {
		entry->syntax = NULL;
		return;
	}

	entry->syntax = maps[idx].label;
	entry->handler = NULL;
	entry->help = NULL;
	entry->subcmd = NULL;
}

SHELL_DYNAMIC_CMD_CREATE(dsub_get_spi_shell_device_name, get_spi_shell_device_name);

/**
 * @brief Get the configuration to pass to the driver in a transfer.
 *
 * A driver may detect a configuration change by comparing the pointer only, and may read
 * the configuration it stored, for instance to compare it with the next one. The SPI API
 * defines no way to make a driver drop the pointer it stored. The settings in spec.config
 * are therefore passed in a copy, which is not rewritten while the driver may hold it:
 * after a change, in the copy that is neither last, which the driver may have stored
 * before the transfer failed, nor last_ok, which the driver still holds if every later
 * transfer failed before storing its configuration. Not covered: a transfer that fails
 * after the driver stored its configuration, followed by one that fails before. The
 * driver then holds the third copy.
 *
 * @param[in] sdev SPI shell device of the transfer.
 *
 * @return Configuration with the current settings of sdev.
 */
static const struct spi_config *transfer_config(struct spi_shell_device *sdev)
{
	if (!sdev->synced) {
		/* Read once, so that with two values to skip among three copies the loop ends
		 * at index 2 at the latest.
		 */
		const struct spi_config *const last = sdev->last;
		const struct spi_config *const last_ok = sdev->last_ok;
		size_t i = 0U;

		while ((&sdev->copies[i] == last) || (&sdev->copies[i] == last_ok)) {
			i++;
		}

		sdev->copies[i] = sdev->spec.config;
		sdev->last = &sdev->copies[i];
		sdev->synced = true;
	}

	return sdev->last;
}

static int cmd_spi_transceive(const struct shell *ctx, size_t argc, char **argv)
{
	uint8_t rx_buffer[MAX_SPI_BYTES] = {0};
	uint8_t tx_buffer[MAX_SPI_BYTES] = {0};

	struct spi_dt_spec *spec = find_spec_by_label(argv[TXRX_ARGV_SPI_DEV]);

	if (spec == NULL) {
		shell_error(ctx, "device %s not found.", argv[TXRX_ARGV_SPI_DEV]);
		return -ENODEV;
	}

	struct spi_shell_device *sdev = CONTAINER_OF(spec, struct spi_shell_device, spec);
	int bytes_to_send = argc - TXRX_ARGV_BYTES;

	for (int i = 0; i < bytes_to_send; i++) {
		tx_buffer[i] = strtol(argv[TXRX_ARGV_BYTES + i], NULL, 16);
	}

	const struct spi_buf tx_buffers = {.buf = tx_buffer, .len = bytes_to_send};
	const struct spi_buf rx_buffers = {.buf = rx_buffer, .len = bytes_to_send};

	const struct spi_buf_set tx_buf_set = {.buffers = &tx_buffers, .count = 1};
	const struct spi_buf_set rx_buf_set = {.buffers = &rx_buffers, .count = 1};

	int ret = spi_transceive(spec->bus, transfer_config(sdev), &tx_buf_set, &rx_buf_set);

	if ((ret >= 0) || (sdev->last_ok == NULL)) {
		sdev->last_ok = sdev->last;
	}

	if (ret < 0) {
		shell_error(ctx, "spi_transceive returned %d", ret);
		return ret;
	}

	shell_print(ctx, "TX:");
	shell_hexdump(ctx, tx_buffer, bytes_to_send);

	shell_print(ctx, "RX:");
	shell_hexdump(ctx, rx_buffer, bytes_to_send);

	return ret;
}

static int cmd_spi_conf(const struct shell *ctx, size_t argc, char **argv)
{
	spi_operation_t operation = SPI_WORD_SET(8) | SPI_OP_MODE_CONTROLLER;

	struct spi_dt_spec *spec = find_spec_by_label(argv[CONF_ARGV_SPI_DEV]);

	if (spec == NULL) {
		shell_error(ctx, "device %s not found.", argv[CONF_ARGV_SPI_DEV]);
		return -ENODEV;
	}

	uint32_t frequency = strtol(argv[CONF_ARGV_FREQUENCY], NULL, 10);

	if (!IN_RANGE(frequency, 100 * 1000, 80 * 1000 * 1000)) {
		shell_error(ctx, "frequency must be between 100000  and 80000000");
		return -EINVAL;
	}

	/* no settings */
	if (argc == (CONF_ARGV_FREQUENCY + 1)) {
		goto out;
	}

	char *opts = argv[CONF_ARGV_SETTINGS];
	bool all_opts_is_valid = true;

	while (*opts != '\0') {
		switch (*opts) {
		case 'o':
			operation |= SPI_MODE_CPOL;
			break;
		case 'h':
			operation |= SPI_MODE_CPHA;
			break;
		case 'l':
			operation |= SPI_TRANSFER_LSB;
			break;
		case 'T':
			operation |= SPI_FRAME_FORMAT_TI;
			break;
		default:
			all_opts_is_valid = false;
			shell_error(ctx, "invalid setting %c", *opts);
		}
		opts++;
	}

	if (!all_opts_is_valid) {
		return -EINVAL;
	}

out:
	spec->config.frequency = frequency;
	spec->config.operation = operation;
	CONTAINER_OF(spec, struct spi_shell_device, spec)->synced = false;

	return 0;
}

static int cmd_spi_conf_cs(const struct shell *ctx, size_t argc, char **argv)
{
	struct spi_dt_spec *spec = find_spec_by_label(argv[CS_ARGV_SPI_DEV]);

	if (spec == NULL) {
		shell_error(ctx, "device %s not found.", argv[CS_ARGV_SPI_DEV]);
		return -ENODEV;
	}

	struct device *dev = (struct device *)shell_device_get_binding(argv[CS_ARGV_GPIO_DEV]);
	char *endptr = NULL;

	if (dev == NULL) {
		shell_error(ctx, "device %s not found.", argv[CS_ARGV_GPIO_DEV]);
		return -ENODEV;
	}

	int pin = strtol(argv[CS_ARGV_GPIO_PIN], &endptr, 10);

	if (endptr == argv[CS_ARGV_GPIO_PIN] || (pin < 0)) {
		shell_error(ctx, "invalid pin number: %s", argv[CS_ARGV_GPIO_PIN]);
		return -EINVAL;
	}

	/* Include flags if provided */
	if (argc == (CS_ARGV_GPIO_FLAGS + 1)) {
		uint32_t flags = strtol(argv[CS_ARGV_GPIO_FLAGS], &endptr, 16);

		if (endptr == argv[CS_ARGV_GPIO_FLAGS]) {
			shell_error(ctx, "invalid gpio flags: %s", argv[CS_ARGV_GPIO_FLAGS]);
			return -EINVAL;
		}

		spec->config.cs.gpio.dt_flags = flags;
	}

	spec->config.cs.gpio.port = dev;
	spec->config.cs.gpio.pin = pin;
	spec->config.cs.cs_is_gpio = true;
	CONTAINER_OF(spec, struct spi_shell_device, spec)->synced = false;

	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(
	sub_spi_cmds,
	SHELL_CMD_ARG(conf, &dsub_get_spi_shell_device_name,
		      SHELL_HELP("Configure SPI bus",
				 "<spi-device> <frequency> [<settings>]\n"
				 "<settings> any sequence of letters:\n"
				 "o - SPI_MODE_CPOL\n"
				 "h - SPI_MODE_CPHA\n"
				 "l - SPI_TRANSFER_LSB\n"
				 "T - SPI_FRAME_FORMAT_TI\n"
				 "Example: spi conf spi1 1000000 ol"),
		      cmd_spi_conf, 3, 1),
	SHELL_CMD_ARG(cs, &dsub_get_spi_shell_device_name_and_set_gpio_dsub,
		      SHELL_HELP("Assign CS GPIO to SPI device",
				 "<spi-device> <gpio-device> <pin> [<flags>]\n"
				 "Example: spi cs spi1 gpio1 3 0x01"),
		      cmd_spi_conf_cs, 4, 1),
	SHELL_CMD_ARG(transceive, &dsub_get_spi_shell_device_name,
		      SHELL_HELP("Transceive data to/from SPI device",
				 "<spi-device> <tx-byte1> [<tx-byte2> ...]\n"
				 "Example: spi transceive spi1 0x00 0x01"),
		      cmd_spi_transceive, 3, MAX_SPI_BYTES - 1),
	SHELL_SUBCMD_SET_END);

SHELL_CMD_REGISTER(spi, &sub_spi_cmds, "SPI commands", NULL);
