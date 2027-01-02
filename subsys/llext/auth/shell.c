/*
 * Copyright (c) 2026 Dhruv Menon <dhruvmenon1104@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>
#include <zephyr/llext/llext.h>
#include <zephyr/shell/shell.h>
#include <zephyr/sys/uuid.h>

#include "auth_priv.h"
#include "../llext_priv.h"

static void print_uuid(const struct shell *sh, const char *label, const uint8_t *u)
{
	struct uuid id;
	char str[UUID_STR_LEN];

	if (uuid_from_buffer(u, &id) != 0 || uuid_to_string(&id, str) != 0) {
		return;
	}
	shell_fprintf(sh, SHELL_NORMAL, "%s%s", label, str);
}

struct status_arg {
	const struct shell *sh;
};

static int status_one(struct llext *ext, void *arg)
{
	const struct status_arg *sa = arg;
	const struct shell *sh = sa->sh;
	struct llext_auth_info info;
	const char *anchor;

	if (llext_auth_info_get(ext, &info) != 0) {
		shell_print(sh, "%-16s UNSIGNED", ext->name);
		return 0;
	}

	anchor = llext_auth_anchor_name(info.anchor);
	shell_fprintf(sh, SHELL_NORMAL, "%-16s %-10s anchor %s counter %u abi %u.%u",
		      ext->name, info.trust == LLEXT_AUTH_VERIFIED ? "VERIFIED" : "UNVERIFIED",
		      anchor != NULL ? anchor : "-", info.counter, info.abi_major, info.abi_minor);
	print_uuid(sh, " vid ", info.id.vid);
	print_uuid(sh, " cid ", info.id.cid);
	shell_fprintf(sh, SHELL_NORMAL, "\n");

	return 0;
}

static int cmd_status(const struct shell *sh, size_t argc, char **argv)
{
	struct status_arg arg = {.sh = sh};

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	shell_print(sh, "Mode: %s", IS_ENABLED(CONFIG_LLEXT_AUTH_PERMISSIVE) ? "PERMISSIVE"
									     : "enforcing");
	for (size_t i = 0; i < llext_auth_anchor_count; i++) {
		shell_print(sh, "Anchor %u: %s, min counter %u%s", (unsigned int)i,
			    llext_auth_anchors[i].name, llext_auth_anchors[i].min_counter,
			    llext_auth_anchors[i].ratchet_commit ? ", ratchet" : "");
	}

	(void)llext_iterate(status_one, &arg);

	return 0;
}

#ifdef CONFIG_LLEXT_AUTH_FLOOR
static int cmd_floors(const struct shell *sh, size_t argc, char **argv)
{
	struct llext_auth_identity id;
	uint32_t counter;
	int ret;

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	for (unsigned int i = 0; i < CONFIG_LLEXT_AUTH_FLOOR_SLOTS; i++) {
		ret = llext_auth_floor_slot_get(i, &id, &counter);
		if (ret == -ENOENT) {
			continue;
		}
		if (ret != 0) {
			shell_error(sh, "Slot %u: error %d", i, ret);
			return ret;
		}
		shell_fprintf(sh, SHELL_NORMAL, "Slot %u: counter %u", i, counter);
		print_uuid(sh, " vid ", id.vid);
		print_uuid(sh, " cid ", id.cid);
		shell_fprintf(sh, SHELL_NORMAL, "\n");
	}

	return 0;
}
#endif

#ifdef CONFIG_LLEXT_AUTH_SHELL_COMMIT
static int cmd_commit(const struct shell *sh, size_t argc, char **argv)
{
	struct llext *ext;
	int ret;

	ARG_UNUSED(argc);

	/* llext_by_name() compares only the first LLEXT_MAX_NAME_LEN characters */
	if (strlen(argv[1]) > LLEXT_MAX_NAME_LEN) {
		shell_error(sh, "No extension %s", argv[1]);
		return -ENOENT;
	}

	/* Keeps ext loaded until it is printed */
	k_mutex_lock(&llext_lock, K_FOREVER);

	ext = llext_by_name(argv[1]);
	if (ext == NULL) {
		shell_error(sh, "No extension %s", argv[1]);
		ret = -ENOENT;
		goto out;
	}

	ret = llext_auth_commit(ext);
	if (ret != 0) {
		shell_error(sh, "Commit failed: %d", ret);
		goto out;
	}

	shell_print(sh, "Committed floor of %s to %u", argv[1], ext->auth.counter);

out:
	k_mutex_unlock(&llext_lock);

	return ret;
}
#endif

SHELL_STATIC_SUBCMD_SET_CREATE(
	llext_auth_cmds, SHELL_CMD(status, NULL, "Anchors and loaded extensions", cmd_status),
	IF_ENABLED(CONFIG_LLEXT_AUTH_FLOOR,
		   (SHELL_CMD(floors, NULL, "Committed Security Floors", cmd_floors),))
	IF_ENABLED(CONFIG_LLEXT_AUTH_SHELL_COMMIT,
		   (SHELL_CMD_ARG(commit, NULL, "Commit the floor of <name>", cmd_commit, 2, 0),))
	SHELL_SUBCMD_SET_END);

SHELL_CMD_REGISTER(llext_auth, &llext_auth_cmds, "LLEXT authentication", NULL);
