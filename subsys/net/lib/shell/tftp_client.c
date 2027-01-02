/*
 * Copyright (c) 2026 Muhammad Waleed Badar
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>
LOG_MODULE_DECLARE(net_shell);

#include <stdlib.h>
#include <string.h>

#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/tftp.h>
#include <zephyr/shell/shell_string_conv.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include "net_shell_private.h"

#define DEFAULT_TFTP_PORT 69

/*
 * net tftp get_ddr and put_ddr copy a file between a TFTP server and RAM. The RAM
 * range must lie inside the zephyr,staging-ram chosen region, so the get_ddr
 * and put_ddr are not built when a board does not define it.
 */
#define TFTP_SHELL_HAS_RAM_REGION DT_HAS_CHOSEN(zephyr_staging_ram)

#if defined(CONFIG_TFTP_LIB)
static const struct shell *tftp_shell;

struct tftp_client_shell_ctx {
	struct tftpc client;
	uint8_t *file_name;
	uint8_t *data;
	uint8_t *mode;
};

static void tftp_client_event_cb(const struct tftp_evt *evt)
{
	switch (evt->type) {
	case TFTP_EVT_DATA:
		shell_hexdump(tftp_shell, evt->param.data.data_ptr, evt->param.data.len);
		break;
	case TFTP_EVT_ERROR:
		shell_error(tftp_shell, "Error code %d msg: %s", evt->param.error.code,
			    evt->param.error.msg);
		break;
	default:
		break;
	}
}

static int tftp_client_args_to_params(const struct shell *sh, struct tftp_client_shell_ctx *ctx,
				      size_t argc, char *argv[])
{
	struct sys_getopt_state *state;
	uint8_t default_mode[6] = "octet";
	int opt_index = 0;
	int opt;

	static const struct sys_getopt_option long_opts[] = {
		{"server", sys_getopt_required_argument, 0, 's'},
		{"file", sys_getopt_required_argument, 0, 'f'},
		{"mode", sys_getopt_required_argument, 0, 'm'},
		{"data", sys_getopt_required_argument, 0, 'd'},
		{0, 0, 0, 0}};

	/* Defaults */
	ctx->client.callback = tftp_client_event_cb;
	ctx->mode = default_mode;
	ctx->data = NULL;

	while ((opt = sys_getopt_long(argc, argv, "s:f:m:d:", long_opts, &opt_index)) != -1) {
		state = sys_getopt_state_get();
		switch (opt) {
		case 's': {
			memset(&ctx->client.server_addr, 0, sizeof(struct net_sockaddr_storage));
			if (!net_ipaddr_parse(state->optarg, strlen(state->optarg),
					      &ctx->client.server)) {
				PR_ERROR("Invalid server address: %s\n", state->optarg);
				return -EINVAL;
			}
			break;
		}
		case 'f':
			ctx->file_name = (uint8_t *)state->optarg;
			break;
		case 'm':
			ctx->mode = (uint8_t *)state->optarg;
			break;
		case 'd':
			ctx->data = (uint8_t *)state->optarg;
			break;
		case '?':
		default:
			PR_ERROR("Invalid option or option usage: %s\n", argv[opt_index + 1]);
			return -ENOEXEC;
		}
	}

	if (net_sin(&ctx->client.server)->sin_port == 0) {
		net_sin(&ctx->client.server)->sin_port = sys_cpu_to_be16(DEFAULT_TFTP_PORT);
	}

	return 0;
}

#if TFTP_SHELL_HAS_RAM_REGION

struct tftp_shell_ram_region {
	uintptr_t base;
	size_t size;
};

static const struct tftp_shell_ram_region tftp_shell_ram_regions[] = {
#if DT_HAS_CHOSEN(zephyr_staging_ram)
	{
		.base = (uintptr_t)DT_REG_ADDR(DT_CHOSEN(zephyr_staging_ram)),
		.size = (size_t)DT_REG_SIZE(DT_CHOSEN(zephyr_staging_ram)),
	},
#endif
};

#define TFTP_SHELL_REGIONS_OVERLAP(a_base, a_size, b_base, b_size)                                 \
	(((uint64_t)(a_base) < ((uint64_t)(b_base) + (uint64_t)(b_size))) &&                       \
	 ((uint64_t)(b_base) < ((uint64_t)(a_base) + (uint64_t)(a_size))))

#if DT_HAS_CHOSEN(zephyr_staging_ram) && DT_HAS_CHOSEN(zephyr_sram)
BUILD_ASSERT(!TFTP_SHELL_REGIONS_OVERLAP(DT_REG_ADDR(DT_CHOSEN(zephyr_staging_ram)),
					 DT_REG_SIZE(DT_CHOSEN(zephyr_staging_ram)),
					 DT_REG_ADDR(DT_CHOSEN(zephyr_sram)),
					 DT_REG_SIZE(DT_CHOSEN(zephyr_sram))),
	     "zephyr,staging-ram must not overlap zephyr,sram");
#endif

static bool shell_addr_in_region(uintptr_t addr, size_t len, uintptr_t base, size_t region_len)
{
	if (len == 0U || len > region_len || addr < base) {
		return false;
	}

	return (addr - base) <= (region_len - len);
}

static bool tftp_shell_ram_range_ok(uintptr_t addr, size_t len)
{
	for (size_t i = 0; i < ARRAY_SIZE(tftp_shell_ram_regions); i++) {
		if (shell_addr_in_region(addr, len, tftp_shell_ram_regions[i].base,
					 tftp_shell_ram_regions[i].size)) {
			return true;
		}
	}

	return false;
}

/* Bytes between addr and the end of the allowed region holding it, 0 if none does. */
static size_t tftp_shell_ram_room(uintptr_t addr)
{
	for (size_t i = 0; i < ARRAY_SIZE(tftp_shell_ram_regions); i++) {
		const struct tftp_shell_ram_region *region = &tftp_shell_ram_regions[i];

		if (shell_addr_in_region(addr, 1U, region->base, region->size)) {
			return region->size - (addr - region->base);
		}
	}

	return 0U;
}

struct tftp_ram_shell_ctx {
	struct tftpc client;
	const char *file_name;
	const char *mode;
	uint8_t *ram_base;
	size_t ram_max;
	size_t ram_loaded;
	bool ram_overflow;
};

static struct tftp_ram_shell_ctx *tftp_ram_active_ctx;

static void tftp_ram_event_cb(const struct tftp_evt *evt)
{
	struct tftp_ram_shell_ctx *ctx = tftp_ram_active_ctx;

	switch (evt->type) {
	case TFTP_EVT_DATA:
		if (ctx == NULL || ctx->ram_overflow) {
			break;
		}

		if (evt->param.data.len > (ctx->ram_max - ctx->ram_loaded)) {
			shell_error(tftp_shell, "RAM buffer full (%zu + %u > %zu)", ctx->ram_loaded,
				    evt->param.data.len, ctx->ram_max);
			ctx->ram_overflow = true;
			break;
		}

		memcpy(ctx->ram_base + ctx->ram_loaded, evt->param.data.data_ptr,
		       evt->param.data.len);
		ctx->ram_loaded += evt->param.data.len;
		break;
	case TFTP_EVT_ERROR:
		shell_error(tftp_shell, "Error code %d msg: %s", evt->param.error.code,
			    evt->param.error.msg);
		break;
	default:
		break;
	}
}

static int tftp_ram_args_to_params(const struct shell *sh, struct tftp_ram_shell_ctx *ctx,
				   size_t argc, char *argv[], bool size_required)
{
	struct sys_getopt_state *state;
	unsigned long long val;
	bool addr_set = false;
	bool size_set = false;
	uintptr_t addr;
	int opt_index = 0;
	int opt;
	int err;

	static const char default_mode[] = "octet";
	static const struct sys_getopt_option long_opts[] = {
		{"server", sys_getopt_required_argument, 0, 's'},
		{"file", sys_getopt_required_argument, 0, 'f'},
		{"mode", sys_getopt_required_argument, 0, 'm'},
		{"addr", sys_getopt_required_argument, 0, 'a'},
		{"size", sys_getopt_required_argument, 0, 'z'},
		{0, 0, 0, 0}};

	memset(ctx, 0, sizeof(*ctx));
	ctx->client.callback = tftp_ram_event_cb;
	ctx->mode = default_mode;

	while ((opt = sys_getopt_long(argc, argv, "s:f:m:a:z:", long_opts, &opt_index)) != -1) {
		state = sys_getopt_state_get();
		switch (opt) {
		case 's':
			memset(&ctx->client.server_addr, 0, sizeof(struct net_sockaddr_storage));
			if (!net_ipaddr_parse(state->optarg, strlen(state->optarg),
					      &ctx->client.server)) {
				PR_ERROR("Invalid server address: %s\n", state->optarg);
				return -EINVAL;
			}
			break;
		case 'f':
			ctx->file_name = state->optarg;
			break;
		case 'm':
			ctx->mode = state->optarg;
			break;
		case 'a':
			err = 0;
			val = shell_strtoull(state->optarg, 0, &err);
			if (err != 0 || (unsigned long long)(uintptr_t)val != val) {
				PR_ERROR("Invalid RAM address: %s\n", state->optarg);
				return -EINVAL;
			}

			ctx->ram_base = (uint8_t *)(uintptr_t)val;
			addr_set = true;
			break;
		case 'z':
			err = 0;
			val = shell_strtoull(state->optarg, 0, &err);
			/* tftp_put() takes a 32-bit length. */
			if (err != 0 || val == 0ULL || val > UINT32_MAX ||
			    (unsigned long long)(size_t)val != val) {
				PR_ERROR("Invalid size: %s\n", state->optarg);
				return -EINVAL;
			}

			ctx->ram_max = (size_t)val;
			size_set = true;
			break;
		case '?':
		default:
			PR_ERROR("Invalid option or option usage: %s\n", argv[opt_index + 1]);
			return -ENOEXEC;
		}
	}

	if (net_sin(&ctx->client.server)->sin_port == 0) {
		net_sin(&ctx->client.server)->sin_port = sys_cpu_to_be16(DEFAULT_TFTP_PORT);
	}

	if (ctx->file_name == NULL || !addr_set) {
		PR_ERROR("File name (-f) and RAM address (-a) are required\n");
		return -EINVAL;
	}

	if (size_required && !size_set) {
		PR_ERROR("Size (-z) is required\n");
		return -EINVAL;
	}

	addr = (uintptr_t)ctx->ram_base;

	if (!size_set) {
		/* Without -z the download may fill the rest of the region. */
		ctx->ram_max = tftp_shell_ram_room(addr);
		if (ctx->ram_max == 0U) {
			PR_ERROR("RAM address 0x%lx is outside the allowed regions\n",
				 (unsigned long)addr);
			return -EINVAL;
		}
	} else if (!tftp_shell_ram_range_ok(addr, ctx->ram_max)) {
		PR_ERROR("RAM range 0x%lx + 0x%zx is outside the allowed regions\n",
			 (unsigned long)addr, ctx->ram_max);
		return -EINVAL;
	}

	return 0;
}

#endif /* TFTP_SHELL_HAS_RAM_REGION */
#endif

static int cmd_tftp_get(const struct shell *sh, size_t argc, char *argv[])
{
#if defined(CONFIG_TFTP_LIB)
	struct tftp_client_shell_ctx ctx;
	int ret;

	tftp_shell = sh;
	ret = tftp_client_args_to_params(sh, &ctx, argc, argv);
	if (ret < 0) {
		return ret;
	}

	if (ctx.file_name == NULL) {
		PR_ERROR("Invalid argument(s)\n");
		return -EINVAL;
	}

	ret = tftp_get(&ctx.client, ctx.file_name, ctx.mode);
	if (ret < 0) {
		PR_ERROR("Error while getting file (%d)\n", ret);
		return ret;
	}
#else
	PR_INFO("Set %s to enable %s support.\n", "CONFIG_TFTP_LIB", "TFTP client");
#endif
	return 0;
}

static int cmd_tftp_put(const struct shell *sh, size_t argc, char *argv[])
{
#if defined(CONFIG_TFTP_LIB)
	struct tftp_client_shell_ctx ctx;
	int ret;

	tftp_shell = sh;
	ret = tftp_client_args_to_params(sh, &ctx, argc, argv);
	if (ret < 0) {
		return ret;
	}

	if (ctx.file_name == NULL || ctx.data == NULL) {
		PR_ERROR("Invalid argument(s)\n");
		return -EINVAL;
	}

	ret = tftp_put(&ctx.client, ctx.file_name, ctx.mode, ctx.data, strlen(ctx.data));
	if (ret < 0) {
		PR_ERROR("Error while putting file (%d)\n", ret);
		return ret;
	}
#else
	PR_INFO("Set %s to enable %s support.\n", "CONFIG_TFTP_LIB", "TFTP client");
#endif
	return 0;
}

#if TFTP_SHELL_HAS_RAM_REGION
static int cmd_tftp_get_ddr(const struct shell *sh, size_t argc, char *argv[])
{
#if defined(CONFIG_TFTP_LIB)
	struct tftp_ram_shell_ctx ctx;
	int ret;

	tftp_shell = sh;
	ret = tftp_ram_args_to_params(sh, &ctx, argc, argv, false);
	if (ret < 0) {
		return ret;
	}

	tftp_ram_active_ctx = &ctx;
	ret = tftp_get(&ctx.client, ctx.file_name, ctx.mode);
	tftp_ram_active_ctx = NULL;

	if (ret < 0) {
		PR_ERROR("Error while getting file (%d)\n", ret);
		return ret;
	}

	if (ctx.ram_overflow) {
		PR_ERROR("Download truncated: RAM buffer full\n");
		return -ENOMEM;
	}

	PR_INFO("Wrote %zu bytes to RAM 0x%lx (max %zu)\n", ctx.ram_loaded,
		(unsigned long)(uintptr_t)ctx.ram_base, ctx.ram_max);
#else
	PR_INFO("Set %s to enable %s support.\n", "CONFIG_TFTP_LIB", "TFTP client");
#endif
	return 0;
}

static int cmd_tftp_put_ddr(const struct shell *sh, size_t argc, char *argv[])
{
#if defined(CONFIG_TFTP_LIB)
	struct tftp_ram_shell_ctx ctx;
	int ret;

	tftp_shell = sh;
	ret = tftp_ram_args_to_params(sh, &ctx, argc, argv, true);
	if (ret < 0) {
		return ret;
	}

	ret = tftp_put(&ctx.client, ctx.file_name, ctx.mode, ctx.ram_base, (uint32_t)ctx.ram_max);
	if (ret < 0) {
		PR_ERROR("Error while putting file (%d)\n", ret);
		return ret;
	}

	PR_INFO("Sent %d bytes from RAM 0x%lx\n", ret, (unsigned long)(uintptr_t)ctx.ram_base);
#else
	PR_INFO("Set %s to enable %s support.\n", "CONFIG_TFTP_LIB", "TFTP client");
#endif
	return 0;
}
#endif /* TFTP_SHELL_HAS_RAM_REGION */

/* clang-format off */
SHELL_STATIC_SUBCMD_SET_CREATE(tftp_cmds,
	SHELL_CMD_ARG(get, NULL,
		      SHELL_HELP("Read file content.",
			"-s | --server <address>[:<port>]\n"
			"-f | --file <file_name>\n"
			"[-m | --mode <mode>]"),
			cmd_tftp_get, 5, 2),
	SHELL_CMD_ARG(put, NULL,
		      SHELL_HELP("Write to a file.",
			"-s | --server <address>[:<port>]\n"
			"-f | --file <file_name>\n"
			"-d | --data <data>\n"
			"[-m | --mode <mode>]"),
			cmd_tftp_put, 7, 2),
#if TFTP_SHELL_HAS_RAM_REGION
	SHELL_CMD_ARG(get_ddr, NULL,
		      SHELL_HELP("Read file content into RAM.",
				 "-s | --server <address>[:<port>]\n"
				 "-f | --file <file_name>\n"
				 "-a | --addr <ram_address>\n"
				 "[-z | --size <max_bytes>]\n"
				 "[-m | --mode <mode>]\n"
				 "The RAM range must be inside zephyr,staging-ram"),
			cmd_tftp_get_ddr, 7, 4),
	SHELL_CMD_ARG(put_ddr, NULL,
		      SHELL_HELP("Write RAM content to a file.",
				 "-s | --server <address>[:<port>]\n"
				 "-f | --file <file_name>\n"
				 "-a | --addr <ram_address>\n"
				 "-z | --size <bytes>\n"
				 "[-m | --mode <mode>]\n"
				 "The RAM range must be inside zephyr,staging-ram"),
			cmd_tftp_put_ddr, 9, 2),
#endif
	SHELL_SUBCMD_SET_END);
/* clang-format on */

SHELL_SUBCMD_ADD((net), tftp, &tftp_cmds, "TFTP client commands", NULL, 1, 0);
