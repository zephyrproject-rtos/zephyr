/*
 * Copyright (c) 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Shell commands for NXP SB container staging (bring-up and recovery).
 *
 * @code
 * nxp_sb status              capacity, session state, format, boot loader, result
 * nxp_sb erase [len]         erase the staging area (whole area when omitted)
 * nxp_sb commit              commit the staged container to the boot loader
 * nxp_sb cancel              withdraw the update request
 * nxp_sb result              show the update result left by the boot loader
 * @endcode
 *
 * Container data itself is delivered by a protocol (for example an MCUmgr
 * group); the shell deliberately cannot write it, to keep one single staging
 * path.
 *
 * Nothing here resets the device: committing stores the request, and the reset
 * that runs it belongs to the operator or to the application. "kernel reboot
 * cold" from the kernel shell applies a request that has already been committed.
 */

#include <zephyr/kernel.h>
#include <zephyr/shell/shell.h>
#include <zephyr/shell/shell_string_conv.h>
#include <zephyr/dfu/nxp_sb.h>

#include <errno.h>

static int cmd_status(const struct shell *sh, size_t argc, char *argv[])
{
	struct nxp_sb_status st;
	enum nxp_sb_result result = NXP_SB_RESULT_NONE;
	int rc = nxp_sb_get_status(&st);

	if (rc != 0) {
		shell_error(sh, "Cannot read status: %d", rc);
		return rc;
	}

	shell_print(sh, "staging: capacity %u bytes, write block %u, erase block %u", st.capacity,
		    st.write_block, st.erase_block);
	shell_print(sh, "session: %s, accepted %u, expected %u, header %s",
		    nxp_sb_state_name(st.state), st.accepted, st.expected,
		    st.header_ok ? "accepted" : "not validated yet");
	shell_print(sh, "format: %s, boot loader: %s", st.fmt, st.boot);

	if (nxp_sb_get_result(&result) == 0) {
		shell_print(sh, "boot loader result: %s", nxp_sb_result_name(result));
	}

	return 0;
}

static int cmd_erase(const struct shell *sh, size_t argc, char *argv[])
{
	size_t len = 0;

	if (argc > 1) {
		int err = 0;

		len = (size_t)shell_strtoul(argv[1], 0, &err);
		if (err != 0) {
			shell_error(sh, "Invalid length: %d", err);
			return -EINVAL;
		}
	}

	int rc = nxp_sb_erase(len);

	if (rc != 0) {
		shell_error(sh, "Erase failed: %d", rc);
	} else {
		shell_print(sh, "Staging area erased");
	}

	return rc;
}

static int cmd_commit(const struct shell *sh, size_t argc, char *argv[])
{
	int rc = nxp_sb_commit();

	if (rc != 0 && rc != -EALREADY) {
		shell_error(sh, "Commit failed: %d", rc);
		return rc;
	}

	shell_print(sh, "Container committed, reset the device to run it "
			"(for example 'kernel reboot cold')");

	return 0;
}

static int cmd_cancel(const struct shell *sh, size_t argc, char *argv[])
{
	int rc = nxp_sb_cancel();

	if (rc != 0) {
		shell_error(sh, "Cancel failed: %d", rc);
	} else {
		shell_print(sh, "Update request withdrawn");
	}

	return rc;
}

static int cmd_result(const struct shell *sh, size_t argc, char *argv[])
{
	enum nxp_sb_result result = NXP_SB_RESULT_NONE;
	int rc = nxp_sb_get_result(&result);

	if (rc != 0) {
		shell_error(sh, "Cannot read result: %d", rc);
		return rc;
	}

	switch (result) {
	case NXP_SB_RESULT_SUCCESS:
		shell_print(sh, "Update succeeded");
		break;
	case NXP_SB_RESULT_FAILURE:
		shell_print(sh, "Update failed");
		break;
	case NXP_SB_RESULT_NONE:
		shell_print(sh, "No update applied during this boot");
		break;
	default:
		shell_print(sh, "Unknown update result");
		break;
	}

	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(
	sub_nxp_sb,
	SHELL_CMD_ARG(status, NULL, "Show staging area and session status", cmd_status, 1, 0),
	SHELL_CMD_ARG(erase, NULL, "Erase the staging area [len]", cmd_erase, 1, 1),
	SHELL_CMD_ARG(commit, NULL, "Commit the staged container to the boot loader", cmd_commit, 1,
		      0),
	SHELL_CMD_ARG(cancel, NULL, "Withdraw the update request", cmd_cancel, 1, 0),
	SHELL_CMD_ARG(result, NULL, "Show the boot loader update result", cmd_result, 1, 0),
	SHELL_SUBCMD_SET_END);

SHELL_CMD_REGISTER(nxp_sb, &sub_nxp_sb, "NXP SB container staging", NULL);
