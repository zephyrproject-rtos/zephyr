/*
 * Copyright (c) 2017 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/** @file
 *  @brief Interactive shell test suite
 *
 */

#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

#include <zephyr/shell/shell.h>
#include <zephyr/shell/shell_dummy.h>
#include "../../../../../subsys/shell/shell_ops.h"
#if defined(CONFIG_SHELL_LOG_BACKEND)
#include <zephyr/logging/log.h>
#include <zephyr/logging/log_ctrl.h>
#include <zephyr/shell/shell_log_backend.h>

LOG_MODULE_REGISTER(test_shell_log, LOG_LEVEL_INF);
#endif

#define MAX_CMD_SYNTAX_LEN	(11)
static char dynamic_cmd_buffer[][MAX_CMD_SYNTAX_LEN] = {
		"dynamic",
		"command"
};

static void test_shell_execute_cmd(const char *cmd, int result)
{
	const struct shell *sh = shell_backend_dummy_get_ptr();
	int ret;

	ret = shell_execute_cmd(sh, cmd);

	TC_PRINT("shell_execute_cmd(%s): %d\n", cmd, ret);

	zassert_true(ret == result, "cmd: %s, got:%d, expected:%d",
							cmd, ret, result);
}

static void test_shell_reset_state(const struct shell *sh)
{
	shell_backend_dummy_clear_input(sh);
	shell_backend_dummy_clear_output(sh);
	sh->ctx->cmd_buff[0] = '\0';
	sh->ctx->cmd_buff_len = 0U;
	sh->ctx->cmd_buff_pos = 0U;
}

static void test_shell_push_input(const struct shell *sh, const char *input)
{
	struct shell_dummy *sh_dummy = (struct shell_dummy *)sh->iface->ctx;
	int ret = shell_backend_dummy_push_input(sh, input, strlen(input));

	zassert_equal(ret, 0, "Failed to push input '%s': %d", input, ret);

	while (sh_dummy->input_pos < sh_dummy->input_len) {
		shell_process(sh);
		k_msleep(1);
	}
}

static void test_shell_wait_for_cmd(const struct shell *sh, const char *expected)
{
	size_t expected_len = strlen(expected);

	WAIT_FOR((sh->ctx->cmd_buff_len == expected_len) &&
		 (sh->ctx->cmd_buff_pos == expected_len) &&
		 (strcmp(sh->ctx->cmd_buff, expected) == 0),
		 20000, k_msleep(1));
	zassert_equal(sh->ctx->cmd_buff_len, expected_len,
		      "Unexpected command length: %u, buffer '%s'",
		      sh->ctx->cmd_buff_len, sh->ctx->cmd_buff);
	zassert_equal(sh->ctx->cmd_buff_pos, expected_len,
		      "Unexpected cursor position: %u, buffer '%s'",
		      sh->ctx->cmd_buff_pos, sh->ctx->cmd_buff);
	zassert_str_equal(sh->ctx->cmd_buff, expected,
			  "Unexpected command buffer");
}

static bool test_shell_output_contains(const struct shell *sh, const char *expected)
{
	struct shell_dummy *sh_dummy = (struct shell_dummy *)sh->iface->ctx;

	sh_dummy->buf[sh_dummy->len] = '\0';

	return strstr(sh_dummy->buf, expected) != NULL;
}

static void test_shell_wait_for_output(const struct shell *sh, const char *expected)
{
	struct shell_dummy *sh_dummy = (struct shell_dummy *)sh->iface->ctx;

	WAIT_FOR(test_shell_output_contains(sh, expected), 20000, k_msleep(1));
	sh_dummy->buf[sh_dummy->len] = '\0';
	zassert_not_null(strstr(sh_dummy->buf, expected),
			 "Expected output to contain '%s', got '%s'",
			 expected, sh_dummy->buf);
}

SHELL_STATIC_SUBCMD_SET_CREATE(tab_options,
	SHELL_CMD(long_completion_option_alpha, NULL, NULL, NULL),
	SHELL_CMD(long_completion_option_beta, NULL, NULL, NULL),
	SHELL_CMD(short, NULL, NULL, NULL),
	SHELL_CMD(small, NULL, NULL, NULL),
	SHELL_SUBCMD_SET_END
);
SHELL_CMD_REGISTER(tab_test, &tab_options, NULL, NULL);

static struct {
	uint16_t width;
	char prompt[SIZEOF_FIELD(struct shell_ctx, prompt)];
	int colors;
	bool active;
} tab_state;

static void test_tab_options(uint16_t width, const char *input, const char *expected)
{
	const struct shell *sh = shell_backend_dummy_get_ptr();

	if (!IS_ENABLED(CONFIG_SHELL_PROMPT_CHANGE)) {
		ztest_test_skip();
	}
	if (!tab_state.active) {
		tab_state.width = sh->ctx->vt100_ctx.cons.terminal_wid;
		strcpy(tab_state.prompt, sh->ctx->prompt);
		tab_state.active = true;
		tab_state.colors = shell_use_colors_set(sh, false);
		zassert_true(tab_state.colors >= 0);
		zassert_ok(shell_prompt_change(sh, ""));
	}
	test_shell_reset_state(sh);
	sh->ctx->vt100_ctx.cons.terminal_wid = width;
	test_shell_push_input(sh, input);
	test_shell_push_input(sh, "\t");
	test_shell_wait_for_cmd(sh, input);
	test_shell_wait_for_output(sh, expected);
	shell_backend_dummy_clear_output(sh);
	test_shell_push_input(sh, "x\x1b[D\t");
	zassert_equal(sh->ctx->cmd_buff_pos, strlen(input));
	zassert_mem_equal(sh->ctx->cmd_buff, input, strlen(input));
	zassert_str_equal(&sh->ctx->cmd_buff[strlen(input)], "x");
}

ZTEST(sh, test_tab_long_options)
{
	static const uint16_t widths[] = {1, 2, 20, 31};

	ARRAY_FOR_EACH(widths, i) {
		test_tab_options(widths[i], "tab_test ",
				 "\r\n  long_completion_option_alpha"
				 "\r\n  long_completion_option_beta"
				 "\r\n  short\r\n  small\r\n");
	}
}

ZTEST(sh, test_tab_options_fit_one_column)
{
	test_tab_options(32, "tab_test ",
			 "\r\n  long_completion_option_alpha\x1b[2C"
			 "\r\n  long_completion_option_beta\x1b[3C");
}

ZTEST(sh, test_tab_options_multiple_columns)
{
	test_tab_options(
		80, "tab_test ",
		"\r\n  long_completion_option_alpha\x1b[2Clong_completion_option_beta\x1b[3C\r\n");
	test_tab_options(20, "tab_test s", "\r\n  short\x1b[2Csmall\x1b[2C");
}

ZTEST(shell_1cpu, test_cmd_help)
{
	test_shell_execute_cmd("help", 0);
	test_shell_execute_cmd("help -h", 1);
	test_shell_execute_cmd("help --help", 1);
	test_shell_execute_cmd("help dummy", -EINVAL);
	test_shell_execute_cmd("help dummy dummy", -EINVAL);
}

SHELL_STATIC_SUBCMD_SET_CREATE(percent_subcmds,
			       SHELL_CMD(plain, NULL, "Two percent signs: %%", NULL),
			       SHELL_CMD(structured, NULL,
					 SHELL_HELP("Two percent signs: %%", "<arg> %%"), NULL),
			       SHELL_SUBCMD_SET_END);
SHELL_CMD_REGISTER(percent, &percent_subcmds, "Two percent signs: %%", NULL);

ZTEST(sh, test_help_literal_percent)
{
	const struct shell *sh = shell_backend_dummy_get_ptr();
	const char *const commands[] = {
		"percent --help",
		"percent plain --help",
		"percent structured --help",
	};
	const uint16_t widths[] = {80U, 32U};
	const size_t expected_counts[] = {4U, 1U, 2U};
	uint16_t saved_width = sh->ctx->vt100_ctx.cons.terminal_wid;

	for (size_t i = 0U; i < ARRAY_SIZE(widths); i++) {
		for (size_t j = 0U; j < ARRAY_SIZE(commands); j++) {
			size_t len;
			int ret;
			const char *output;

			shell_backend_dummy_clear_output(sh);
			sh->ctx->vt100_ctx.cons.terminal_wid = widths[i];
			ret = shell_execute_cmd(sh, commands[j]);
			sh->ctx->vt100_ctx.cons.terminal_wid = saved_width;
			zassert_equal(ret, 1);
			output = shell_backend_dummy_get_output(sh, &len);
			size_t count = 0U;

			while ((output = strstr(output, "%%")) != NULL) {
				count++;
				output += 2;
			}
			zassert_equal(count, expected_counts[j], "Percent signs changed in %s",
				      commands[j]);
		}
	}
}

SHELL_CMD_REGISTER(foo, NULL, "abcdefghij", NULL);

ZTEST(sh, test_help_narrow_terminal)
{
	const struct shell *sh = shell_backend_dummy_get_ptr();
	const struct {
		uint16_t width;
		const char *expected;
	} cases[] = {
		{6U, "abcdef\r\nghij"},
		{5U, "abcde\r\nfghij"},
		{1U, "a\r\nb\r\nc\r\nd\r\ne\r\nf\r\ng\r\nh\r\ni\r\nj"},
	};
	uint16_t saved_width = sh->ctx->vt100_ctx.cons.terminal_wid;

	for (size_t i = 0U; i < ARRAY_SIZE(cases); i++) {
		size_t len;
		int ret;
		const char *output;

		shell_backend_dummy_clear_output(sh);
		sh->ctx->vt100_ctx.cons.terminal_wid = cases[i].width;
		ret = shell_execute_cmd(sh, "foo --help");
		sh->ctx->vt100_ctx.cons.terminal_wid = saved_width;
		zassert_equal(ret, 1);
		output = shell_backend_dummy_get_output(sh, &len);
		zassert_not_null(strstr(output, cases[i].expected),
				 "Unexpected help at width %u: %s", cases[i].width, output);
	}
}

static void received_help_get(size_t idx, struct shell_static_entry *entry)
{
	*entry = (struct shell_static_entry){
		.syntax = idx == 0U ? "rate%s" : NULL,
		.help = "Description %% %n\nUsage: rate%s <arg>",
	};
}

SHELL_DYNAMIC_CMD_CREATE(received_help_commands, received_help_get);
SHELL_CMD_REGISTER(received_help, &received_help_commands, NULL, NULL);

ZTEST(sh, test_received_help_literal)
{
	const struct shell *sh = shell_backend_dummy_get_ptr();
	size_t len;
	const char *output;

	shell_backend_dummy_clear_output(sh);
	test_shell_execute_cmd("received_help rate%s --help", 1);
	output = shell_backend_dummy_get_output(sh, &len);
	zassert_not_null(strstr(output, "Description %% %n"));
	zassert_not_null(strstr(output, "Usage: rate%s <arg>"));
}

ZTEST(sh, test_cmd_clear)
{
	test_shell_execute_cmd("clear", 0);
	test_shell_execute_cmd("clear -h", 1);
	test_shell_execute_cmd("clear --help", 1);
	test_shell_execute_cmd("clear dummy", -EINVAL);
	test_shell_execute_cmd("clear dummy dummy", -EINVAL);
}

ZTEST(sh, test_cmd_shell)
{
	test_shell_execute_cmd("shell -h", 1);
	test_shell_execute_cmd("shell --help", 1);
	test_shell_execute_cmd("shell dummy", -ENOEXEC);
	test_shell_execute_cmd("shell dummy dummy", -ENOEXEC);

	/* subcommand: backspace_mode */
	test_shell_execute_cmd("shell backspace_mode -h", 1);
	test_shell_execute_cmd("shell backspace_mode --help", 1);
	test_shell_execute_cmd("shell backspace_mode dummy", -ENOEXEC);

	test_shell_execute_cmd("shell backspace_mode backspace", 0);
	test_shell_execute_cmd("shell backspace_mode backspace -h", 1);
	test_shell_execute_cmd("shell backspace_mode backspace --help", 1);
	test_shell_execute_cmd("shell backspace_mode backspace dummy", -EINVAL);
	test_shell_execute_cmd("shell backspace_mode backspace dummy dummy",
				-EINVAL);

	test_shell_execute_cmd("shell backspace_mode delete", 0);
	test_shell_execute_cmd("shell backspace_mode delete -h", 1);
	test_shell_execute_cmd("shell backspace_mode delete --help", 1);
	test_shell_execute_cmd("shell backspace_mode delete dummy", -EINVAL);
	test_shell_execute_cmd("shell backspace_mode delete dummy dummy",
				-EINVAL);

	/* subcommand: colors */
	test_shell_execute_cmd("shell colors -h", 1);
	test_shell_execute_cmd("shell colors --help", 1);
	test_shell_execute_cmd("shell colors dummy", -ENOEXEC);
	test_shell_execute_cmd("shell colors dummy dummy", -ENOEXEC);

	test_shell_execute_cmd("shell colors off", 0);
	test_shell_execute_cmd("shell colors off -h", 1);
	test_shell_execute_cmd("shell colors off --help", 1);
	test_shell_execute_cmd("shell colors off dummy", -EINVAL);
	test_shell_execute_cmd("shell colors off dummy dummy", -EINVAL);

	test_shell_execute_cmd("shell colors on", 0);
	test_shell_execute_cmd("shell colors on -h", 1);
	test_shell_execute_cmd("shell colors on --help", 1);
	test_shell_execute_cmd("shell colors on dummy", -EINVAL);
	test_shell_execute_cmd("shell colors on dummy dummy", -EINVAL);

	/* subcommand: echo */
	test_shell_execute_cmd("shell echo", 0);
	test_shell_execute_cmd("shell echo -h", 1);
	test_shell_execute_cmd("shell echo --help", 1);
	test_shell_execute_cmd("shell echo dummy", -EINVAL);
	test_shell_execute_cmd("shell echo dummy dummy", -EINVAL);

	test_shell_execute_cmd("shell echo off", 0);
	test_shell_execute_cmd("shell echo off -h", 1);
	test_shell_execute_cmd("shell echo off --help", 1);
	test_shell_execute_cmd("shell echo off dummy", -EINVAL);
	test_shell_execute_cmd("shell echo off dummy dummy", -EINVAL);

	test_shell_execute_cmd("shell echo on", 0);
	test_shell_execute_cmd("shell echo on -h", 1);
	test_shell_execute_cmd("shell echo on --help", 1);
	test_shell_execute_cmd("shell echo on dummy", -EINVAL);
	test_shell_execute_cmd("shell echo on dummy dummy", -EINVAL);

	/* subcommand: stats */
	test_shell_execute_cmd("shell stats", 1);
	test_shell_execute_cmd("shell stats -h", 1);
	test_shell_execute_cmd("shell stats --help", 1);
	test_shell_execute_cmd("shell stats dummy", -ENOEXEC);
	test_shell_execute_cmd("shell stats dummy dummy", -ENOEXEC);

	test_shell_execute_cmd("shell stats reset", 0);
	test_shell_execute_cmd("shell stats reset -h", 1);
	test_shell_execute_cmd("shell stats reset --help", 1);
	test_shell_execute_cmd("shell stats reset dummy", -EINVAL);
	test_shell_execute_cmd("shell stats reset dummy dummy", -EINVAL);

	test_shell_execute_cmd("shell stats show", 0);
	test_shell_execute_cmd("shell stats show -h", 1);
	test_shell_execute_cmd("shell stats show --help", 1);
	test_shell_execute_cmd("shell stats show dummy", -EINVAL);
	test_shell_execute_cmd("shell stats show dummy dummy", -EINVAL);
}

ZTEST(sh, test_cmd_history)
{
	test_shell_execute_cmd("history", 0);
	test_shell_execute_cmd("history -h", 1);
	test_shell_execute_cmd("history --help", 1);
	test_shell_execute_cmd("history dummy", -EINVAL);
	test_shell_execute_cmd("history dummy dummy", -EINVAL);
}

#if defined(CONFIG_SHELL_ALIASES)
#if CONFIG_SHELL_ALIASES_HAS_FILE
#define SHELL_ALIASES_FILE 1
#else
#define SHELL_ALIASES_FILE 0
#endif
#else
#define SHELL_ALIASES_FILE 0
#endif

ZTEST(sh, test_alias_root_tab_completion)
{
	const struct shell *sh = shell_backend_dummy_get_ptr();

	if (!IS_ENABLED(CONFIG_SHELL_ALIASES) || !SHELL_ALIASES_FILE) {
		ztest_test_skip();
	}

	test_shell_reset_state(sh);
	test_shell_push_input(sh, "zz\t");
	test_shell_wait_for_cmd(sh, "zzcmd ");
}

ZTEST(sh, test_builtin_alias_tab_completion)
{
	const struct shell *sh = shell_backend_dummy_get_ptr();

	if (!IS_ENABLED(CONFIG_SHELL_ALIASES) || !SHELL_ALIASES_FILE) {
		ztest_test_skip();
	}

	test_shell_reset_state(sh);
	test_shell_push_input(sh, "?\t");
	test_shell_wait_for_cmd(sh, "? ");
}

ZTEST(sh, test_alias_subcommand_tab_completion)
{
	const struct shell *sh = shell_backend_dummy_get_ptr();

	if (!IS_ENABLED(CONFIG_SHELL_ALIASES) || !SHELL_ALIASES_FILE) {
		ztest_test_skip();
	}

	test_shell_reset_state(sh);
	test_shell_push_input(sh, "colorset \t");
	test_shell_wait_for_cmd(sh, "colorset o");
	test_shell_wait_for_output(sh, "off");
	test_shell_wait_for_output(sh, "on");
}

ZTEST(sh, test_alias_partial_subcommand_tab_completion)
{
	const struct shell *sh = shell_backend_dummy_get_ptr();

	if (!IS_ENABLED(CONFIG_SHELL_ALIASES) || !SHELL_ALIASES_FILE) {
		ztest_test_skip();
	}

	test_shell_reset_state(sh);
	test_shell_push_input(sh, "statscmd sh\t");
	test_shell_wait_for_cmd(sh, "statscmd show ");
}

ZTEST(sh, test_alias_collision_prefers_command)
{
	const struct shell *sh = shell_backend_dummy_get_ptr();

	if (!IS_ENABLED(CONFIG_SHELL_ALIASES) || !SHELL_ALIASES_FILE) {
		ztest_test_skip();
	}

	shell_backend_dummy_clear_output(sh);
	test_shell_execute_cmd("shell", 1);
	test_shell_wait_for_output(sh,
				   "Alias 'shell' ignored because command exists "
				   "in current context");
}

ZTEST(sh, test_alias_collision_prefers_selected_command)
{
	const struct shell *sh = shell_backend_dummy_get_ptr();
	int ret;

	if (!IS_ENABLED(CONFIG_SHELL_ALIASES) || !SHELL_ALIASES_FILE) {
		ztest_test_skip();
	}

	test_shell_execute_cmd("select section_cmd", 0);

	shell_backend_dummy_clear_output(sh);
	test_shell_execute_cmd("cmd1", 10);
	test_shell_wait_for_output(sh,
				   "Alias 'cmd1' ignored because command "
				   "exists in current context");

	ret = shell_set_root_cmd(NULL);
	zassert_equal(ret, 0, "Unexpected error %d", ret);
}

ZTEST(sh, test_cmd_resize)
{
	test_shell_execute_cmd("resize -h", 1);
	test_shell_execute_cmd("resize --help", 1);
	test_shell_execute_cmd("resize dummy", -EINVAL);
	test_shell_execute_cmd("resize dummy dummy", -EINVAL);

	/* subcommand: default */
	test_shell_execute_cmd("resize default", 0);
	test_shell_execute_cmd("resize default -h", 1);
	test_shell_execute_cmd("resize default --help", 1);
	test_shell_execute_cmd("resize default dummy", -EINVAL);
	test_shell_execute_cmd("resize default dummy dummy", -EINVAL);
}

ZTEST(sh, test_shell_module)
{
	test_shell_execute_cmd("test_shell_cmd", 0);
	test_shell_execute_cmd("test_shell_cmd -h", 1);
	test_shell_execute_cmd("test_shell_cmd --help", 1);
	test_shell_execute_cmd("test_shell_cmd dummy", -EINVAL);
	test_shell_execute_cmd("test_shell_cmd dummy dummy", -EINVAL);

	test_shell_execute_cmd("", -ENOEXEC); /* empty command */
	test_shell_execute_cmd("not existing command", -ENOEXEC);
}

/* test wildcard and static subcommands */
ZTEST(sh, test_shell_wildcards_static)
{
	test_shell_execute_cmd("test_wildcard", 0);
	test_shell_execute_cmd("test_wildcard argument_1", 1);
	test_shell_execute_cmd("test_wildcard argument?1", 1);
	test_shell_execute_cmd("test_wildcard argu?ent?1", 1);
	test_shell_execute_cmd("test_wildcard a*1", 1);
	test_shell_execute_cmd("test_wildcard ar?u*1", 1);

	test_shell_execute_cmd("test_wildcard *", 3);
	test_shell_execute_cmd("test_wildcard a*", 2);
}

/* test wildcard and dynamic subcommands */
ZTEST(sh, test_shell_wildcards_dynamic)
{
	test_shell_execute_cmd("test_dynamic", 0);
	test_shell_execute_cmd("test_dynamic d*", 1);
	test_shell_execute_cmd("test_dynamic c*", 1);
	test_shell_execute_cmd("test_dynamic d* c*", 2);
}

/* test that a pattern matching no command is passed to the handler as typed */
ZTEST(sh, test_shell_wildcards_no_match)
{
	test_shell_execute_cmd("test_wildcard_literal x?y*", 1);
	test_shell_execute_cmd("test_wildcard_literal \"x?y*\"", 1);
	test_shell_execute_cmd("test_wildcard_literal xy", 0);
}


static int cmd_test_module(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argv);
	ARG_UNUSED(argc);

	return 0;
}
SHELL_CMD_ARG_REGISTER(test_shell_cmd, NULL, "help", cmd_test_module, 1, 0);


static int cmd_wildcard(const struct shell *sh, size_t argc, char **argv)
{
	int valid_arguments = 0;
	for (size_t i = 1; i < argc; i++) {
		if (!strcmp("argument_1", argv[i])) {
			valid_arguments++;
			continue;
		}
		if (!strcmp("argument_2", argv[i])) {
			valid_arguments++;
			continue;
		}
		if (!strcmp("dummy", argv[i])) {
			valid_arguments++;
		}
	}

	return valid_arguments;
}

SHELL_STATIC_SUBCMD_SET_CREATE(m_sub_test_shell_cmdl,
	SHELL_CMD(argument_1, NULL, NULL, NULL),
	SHELL_CMD(argument_2, NULL, NULL, NULL),
	SHELL_CMD(dummy, NULL, NULL, NULL),
	SHELL_SUBCMD_SET_END
);
SHELL_CMD_REGISTER(test_wildcard, &m_sub_test_shell_cmdl, NULL, cmd_wildcard);

static int cmd_wildcard_literal(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(sh);

	return ((argc == 2U) && (strcmp(argv[1], "x?y*") == 0)) ? 1 : 0;
}

SHELL_CMD_ARG_REGISTER(test_wildcard_literal, NULL, NULL, cmd_wildcard_literal, 2, 0);


static int cmd_dynamic(const struct shell *sh, size_t argc, char **argv)
{
	int valid_arguments = 0;

	for (size_t i = 1; i < argc; i++) {
		if (!strcmp(dynamic_cmd_buffer[0], argv[i])) {
			valid_arguments++;
			continue;
		}
		if (!strcmp(dynamic_cmd_buffer[1], argv[i])) {
			valid_arguments++;
		}
	}


	return valid_arguments;
}
/* dynamic command creation */
static void dynamic_cmd_get(size_t idx, struct shell_static_entry *entry)
{
	if (idx < ARRAY_SIZE(dynamic_cmd_buffer)) {
		/* m_dynamic_cmd_buffer must be sorted alphabetically to ensure
		 * correct CLI completion
		 */
		entry->syntax = dynamic_cmd_buffer[idx];
		entry->handler  = NULL;
		entry->subcmd = NULL;
		entry->help = NULL;
	} else {
		/* if there are no more dynamic commands available syntax
		 * must be set to NULL.
		 */
		entry->syntax = NULL;
	}
}

SHELL_DYNAMIC_CMD_CREATE(m_sub_test_dynamic, dynamic_cmd_get);
SHELL_CMD_REGISTER(test_dynamic, &m_sub_test_dynamic, NULL, cmd_dynamic);

static void unselect_cmd(void)
{
	/* Unselecting command <shell color> */
	const struct shell *sh = shell_backend_dummy_get_ptr();

	sh->ctx->selected_cmd = NULL;
}

ZTEST(sh, test_cmd_select)
{
	unselect_cmd();
	test_shell_execute_cmd("select -h", 1);
	test_shell_execute_cmd("select clear", -EINVAL);
	test_shell_execute_cmd("off", -ENOEXEC);
	test_shell_execute_cmd("on", -ENOEXEC);
	test_shell_execute_cmd("select shell colors", 0);
	test_shell_execute_cmd("off", 0);
	test_shell_execute_cmd("on", 0);
	unselect_cmd();
	test_shell_execute_cmd("off", -ENOEXEC);
	test_shell_execute_cmd("on", -ENOEXEC);
}

ZTEST(sh, test_set_root_cmd)
{
	int err;

	test_shell_execute_cmd("shell colors on", 0);
	err = shell_set_root_cmd("__shell__");
	zassert_equal(err, -EINVAL, "Unexpected error %d", err);

	err = shell_set_root_cmd("shell");
	zassert_equal(err, 0, "Unexpected error %d", err);

	test_shell_execute_cmd("shell colors", -ENOEXEC);
	test_shell_execute_cmd("colors on", 0);

	err = shell_set_root_cmd(NULL);
	zassert_equal(err, 0, "Unexpected error %d", err);

	test_shell_execute_cmd("colors", -ENOEXEC);
	test_shell_execute_cmd("shell colors on", 0);
}

ZTEST(sh, test_shell_fprintf)
{
	static const char expect[] = "testing 1 2 3";
	const struct shell *sh;
	const char *buf;
	size_t size;

	sh = shell_backend_dummy_get_ptr();
	zassert_not_null(sh, "Failed to get shell");

	/* Clear the output buffer */
	shell_backend_dummy_clear_output(sh);

	shell_fprintf(sh, SHELL_VT100_COLOR_DEFAULT, "testing %d %s %c",
		      1, "2", '3');
	buf = shell_backend_dummy_get_output(sh, &size);
	zassert_true(size >= sizeof(expect), "Expected size > %zu, got %zu",
		     sizeof(expect), size);

	/*
	 * There are prompts and various ANSI characters in the output, so just
	 * check that the string is in there somewhere.
	 */
	zassert_true(strstr(buf, expect),
		     "Expected string to contain '%s', got '%s'", expect, buf);
}

static void test_bypass_cb(const struct shell *sh, uint8_t *data, size_t len,
			   void *user_data)
{
	ARG_UNUSED(sh);
	ARG_UNUSED(data);
	ARG_UNUSED(len);
	ARG_UNUSED(user_data);
}

ZTEST(sh, test_shell_set_bypass)
{
	const struct shell *sh = shell_backend_dummy_get_ptr();
	uint8_t user_data;

	zassert_not_null(sh, "Failed to get shell backend");

	shell_set_bypass(sh, test_bypass_cb, &user_data);

	zassert_equal_ptr(sh->ctx->bypass, test_bypass_cb, "Bypass callback not stored");
	zassert_equal_ptr(sh->ctx->bypass_user_data, &user_data, "User data pointer not stored");

	shell_set_bypass(sh, NULL, NULL);

	zassert_is_null(sh->ctx->bypass, "Bypass callback not cleared");
	zassert_is_null(sh->ctx->bypass_user_data, "User data pointer not cleared");
}

#define RAW_ARG "aaa \"\" bbb"
#define CMD_MAND_1_OPT_RAW_NAME cmd_mand_1_opt_raw

static int cmd_mand_1_opt_raw_handler(const struct shell *sh, size_t argc, char **argv)
{
	if (argc == 2) {
		if (strcmp(argv[0], STRINGIFY(CMD_MAND_1_OPT_RAW_NAME))) {
			return -1;
		}
		if (strcmp(argv[1], RAW_ARG)) {
			return -1;
		}
	} else if (argc > 2) {
		return -1;
	}

	return 0;
}

SHELL_CMD_ARG_REGISTER(CMD_MAND_1_OPT_RAW_NAME, NULL, NULL, cmd_mand_1_opt_raw_handler, 1,
		       SHELL_OPT_ARG_RAW);

ZTEST(sh, test_cmd_mand_1_opt_raw)
{
	test_shell_execute_cmd("cmd_mand_1_opt_raw aaa \"\" bbb", 0);
	test_shell_execute_cmd("cmd_mand_1_opt_raw", 0);
	test_shell_execute_cmd("select cmd_mand_1_opt_raw", 0);
	test_shell_execute_cmd("aaa \"\" bbb", 0);
	shell_set_root_cmd(NULL);
}

#define CMD_MAND_2_OPT_RAW_NAME cmd_mand_2_opt_raw

static int cmd_mand_2_opt_raw_handler(const struct shell *sh, size_t argc, char **argv)
{
	if (argc < 2 || argc > 3) {
		return -1;
	}

	if (strcmp(argv[0], STRINGIFY(CMD_MAND_2_OPT_RAW_NAME))) {
		return -1;
	}

	if (argc >= 2 && strcmp(argv[1], "mandatory")) {
		return -1;
	}

	if (argc == 3 && strcmp(argv[2], RAW_ARG)) {
		return -1;
	}

	return 0;
}

SHELL_CMD_ARG_REGISTER(CMD_MAND_2_OPT_RAW_NAME, NULL, NULL, cmd_mand_2_opt_raw_handler, 2,
		       SHELL_OPT_ARG_RAW);

ZTEST(sh, test_mand_2_opt_raw)
{
	test_shell_execute_cmd("cmd_mand_2_opt_raw", -EINVAL);
	test_shell_execute_cmd("cmd_mand_2_opt_raw mandatory", 0);
	test_shell_execute_cmd("cmd_mand_2_opt_raw mandatory aaa \"\" bbb", 0);
	test_shell_execute_cmd("select cmd_mand_2_opt_raw", 0);
	test_shell_execute_cmd("", -ENOEXEC);
	test_shell_execute_cmd("mandatory", 0);
	test_shell_execute_cmd("mandatory aaa \"\" bbb", 0);
	shell_set_root_cmd(NULL);
}

static int cmd_dummy(const struct shell *sh, size_t argc, char **argv)
{
	return 0;
}

SHELL_CMD_REGISTER(dummy, NULL, NULL, cmd_dummy);

ZTEST(sh, test_max_argc)
{
	BUILD_ASSERT(CONFIG_SHELL_ARGC_MAX == 20,
		     "Unexpected test configuration.");

	test_shell_execute_cmd("dummy 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19", 0);
	test_shell_execute_cmd("dummy 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15"
			       " 16 17 18 19 20",
			       -ENOEXEC);
}

static int cmd_handler_dict_1(const struct shell *sh, size_t argc, char **argv, void *data)
{
	int n = (intptr_t)data;

	return n;
}

static int cmd_handler_dict_2(const struct shell *sh, size_t argc, char **argv, void *data)
{
	int n = (intptr_t)data;

	return n + n;
}

SHELL_SUBCMD_DICT_SET_CREATE(dict1, cmd_handler_dict_1, (one, 1, "one"), (two, 2, "two"));
SHELL_SUBCMD_DICT_SET_CREATE(dict2, cmd_handler_dict_2, (one, 1, "one"), (two, 2, "two"));

SHELL_CMD_REGISTER(dict1, &dict1, NULL, NULL);
SHELL_CMD_REGISTER(dict2, &dict2, NULL, NULL);

ZTEST(sh, test_cmd_dict)
{
	test_shell_execute_cmd("dict1 one", 1);
	test_shell_execute_cmd("dict1 two", 2);

	test_shell_execute_cmd("dict2 one", 2);
	test_shell_execute_cmd("dict2 two", 4);
}

ZTEST(sh, test_root_without_help_unknown)
{
	zassert_ok(shell_set_root_cmd("dict1"));
	test_shell_execute_cmd("unknown", -ENOEXEC);
	zassert_ok(shell_set_root_cmd(NULL));
}

ZTEST(sh, test_root_without_help_request)
{
	zassert_ok(shell_set_root_cmd("dict1"));
	test_shell_execute_cmd("-h", -ENOEXEC);
	zassert_ok(shell_set_root_cmd(NULL));
}

SHELL_SUBCMD_SET_CREATE(sub_section_cmd, (section_cmd));

static int cmd1_handler(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(sh);
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	return 10;
}

/* Create a set of subcommands for "section_cmd cm1". */
SHELL_SUBCMD_SET_CREATE(sub_section_cmd1, (section_cmd, cmd1));

/* Add command to the set. Subcommand set is identify by parent shell command. */
SHELL_SUBCMD_ADD((section_cmd), cmd1, &sub_section_cmd1, "help for cmd1", cmd1_handler, 1, 0);

SHELL_CMD_REGISTER(section_cmd, &sub_section_cmd,
		   "Demo command using section for subcommand registration", NULL);

ZTEST(sh, test_section_cmd)
{
	test_shell_execute_cmd("section_cmd", SHELL_CMD_HELP_PRINTED);
	test_shell_execute_cmd("section_cmd cmd1", 10);
	test_shell_execute_cmd("section_cmd cmd2", 20);
	test_shell_execute_cmd("section_cmd cmd1 sub_cmd1", 11);
	test_shell_execute_cmd("section_cmd cmd1 sub_cmd2", -EINVAL);
}

static int cmd_readline_null_buf(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	return shell_readline(sh, NULL, 0, K_NO_WAIT);
}

static int cmd_readline_error(const struct shell *sh, size_t argc, char **argv)
{
	uint8_t buf[10];

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	return shell_readline(sh, buf, sizeof(buf), K_NO_WAIT);
}

static int cmd_readline_with_bypass(const struct shell *sh, size_t argc, char **argv)
{
	uint8_t buf[10];
	uint8_t user_data;
	int ret;

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	/* Set bypass - shell_readline should fail when bypass is active */
	shell_set_bypass(sh, test_bypass_cb, &user_data);
	ret = shell_readline(sh, buf, sizeof(buf), K_NO_WAIT);
	shell_set_bypass(sh, NULL, NULL);

	return ret;
}


static uint8_t readline_buf[64];
static int readline_len;

static int cmd_readline_success(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	/* Input was pushed before this command was executed */
	readline_len = shell_readline(sh, readline_buf, sizeof(readline_buf), K_SECONDS(1));

	return readline_len >= 0 ? 0 : readline_len;
}

SHELL_CMD_REGISTER(test_readline_null_buf, NULL, NULL, cmd_readline_null_buf);
SHELL_CMD_REGISTER(test_readline_error, NULL, NULL, cmd_readline_error);
SHELL_CMD_REGISTER(test_readline_with_bypass, NULL, NULL, cmd_readline_with_bypass);
SHELL_CMD_REGISTER(test_readline_success, NULL, NULL, cmd_readline_success);

ZTEST(sh, test_shell_readline_errors)
{
	static const char short_line[] = "short\n";
	static const char long_line[] = "a line longer than the input buffer\n";

	const struct shell *sh = shell_backend_dummy_get_ptr();

	shell_backend_dummy_push_input(sh, short_line, sizeof(short_line));
	test_shell_execute_cmd("test_readline_null_buf", -ENOBUFS);
	shell_backend_dummy_clear_input(sh);

	test_shell_execute_cmd("test_readline_with_bypass", -EACCES);
	test_shell_execute_cmd("test_readline_error", -ETIMEDOUT);

	shell_backend_dummy_push_input(sh, long_line, sizeof(long_line));
	test_shell_execute_cmd("test_readline_error", -ENOBUFS);
	shell_backend_dummy_clear_input(sh);
}

ZTEST(sh, test_shell_readline_canceled)
{
	const struct shell *sh = shell_backend_dummy_get_ptr();
	const char ctrl_c = 0x03;

	if (!IS_ENABLED(CONFIG_SHELL_METAKEYS)) {
		ztest_test_skip();
	}

	shell_backend_dummy_push_input(sh, &ctrl_c, 1);
	test_shell_execute_cmd("test_readline_error", -ECANCELED);
	shell_backend_dummy_clear_input(sh);
}

ZTEST(sh, test_shell_readline_outside_cmd_ctx)
{
	const struct shell *sh = shell_backend_dummy_get_ptr();
	uint8_t buf[10];
	int ret;

	/* Calling shell_readline outside of a command context should fail */
	ret = shell_readline(sh, buf, sizeof(buf), K_NO_WAIT);
	zassert_equal(ret, -EACCES, "Expected -EACCES outside command context, got %d", ret);
}

ZTEST(sh, test_shell_readline_success)
{
	const struct shell *sh = shell_backend_dummy_get_ptr();
	const char *test_input = "hello\n";
	int ret;

	/* Clear any previous input and push test data */
	shell_backend_dummy_clear_input(sh);
	ret = shell_backend_dummy_push_input(sh, test_input, strlen(test_input));
	zassert_equal(ret, 0, "Failed to push input: %d", ret);

	/* Execute the command - it will call shell_readline which reads the pushed input */
	test_shell_execute_cmd("test_readline_success", 0);

	/* Verify the result */
	zassert_equal(readline_len, 5, "Expected 5 bytes read, got %d", readline_len);
	zassert_str_equal((char *)readline_buf, "hello", "Input mismatch: got '%s'", readline_buf);

	/* Clean up */
	shell_backend_dummy_clear_input(sh);
}

ZTEST(sh, test_cmd_concurrent_fprintf)
{
	const struct shell *sh = shell_backend_dummy_get_ptr();
	const char *cmd = "resize\n";
	/* VT100 Cursor Position Report: ESC [ <row> ; <col> R (24 rows, 80 cols) */
	const char *resp = "\033[24;80R";
	const char *buf;
	const char *restore_pos;
	const char *conc_pos;
	size_t size;
	int ret;

	test_shell_reset_state(sh);

	ret = shell_backend_dummy_push_input(sh, cmd, strlen(cmd));
	zassert_equal(ret, 0, "Failed to push input: %d", ret);

	/*
	 * Wait until the lower-priority shell_thread runs "resize" and sends
	 * the cursor position query in cursor_position_get().
	 */
	zassert_true(WAIT_FOR(test_shell_output_contains(sh, "\033[6n"), 20000, k_msleep(1)),
		     "Timed out waiting for cursor position query");

	/* Queue the terminal cursor position response for cursor_position_get() */
	ret = shell_backend_dummy_push_input(sh, resp, strlen(resp));
	zassert_equal(ret, 0, "Failed to push response: %d", ret);

	/*
	 * Call shell_fprintf() from the higher-priority test thread while
	 * shell_thread is mid-command. Because terminal_size_get() holds
	 * z_shell_lock(), this call must block on lock_mtx, allowing
	 * shell_thread to read the response, restore the cursor (\0338), and
	 * unlock before "[CONCURRENT_FPRINTF]" is written.
	 */
	shell_fprintf(sh, SHELL_NORMAL, "[CONCURRENT_FPRINTF]\n");

	/*
	 * Wait for shell_thread to finish post-command prompt handling and
	 * drain the RXRDY event from resp.
	 */
	zassert_true(WAIT_FOR((k_event_test(&sh->ctx->signal_event, SHELL_SIGNAL_RXRDY) == 0U) &&
				      (sh->ctx->ctx.flags.processing == 0U),
			      20000, k_msleep(1)),
		     "Timed out waiting for shell_thread to finish command");

	buf = shell_backend_dummy_get_output(sh, &size);
	restore_pos = strstr(buf, "\0338");
	conc_pos = strstr(buf, "[CONCURRENT_FPRINTF]");
	zassert_not_null(restore_pos, "Expected cursor restore sequence in output");
	zassert_not_null(conc_pos, "Expected concurrent fprintf output");
	zassert_true(restore_pos < conc_pos,
		     "Concurrent shell_fprintf interleaved before cursor restore in resize");

	shell_backend_dummy_clear_output(sh);
}

ZTEST(sh, test_shell_log_backend_drop_notification)
{
#if defined(CONFIG_SHELL_LOG_BACKEND) && defined(CONFIG_LOG_MODE_DEFERRED)
	const struct shell *sh = shell_backend_dummy_get_ptr();
	const struct shell_log_backend *backend = sh->log_backend;
	uint32_t dropped_cnt;
	uint32_t log_lost_cnt = 0U;

	/* Drain pending logs first so the shell thread cannot clear
	 * dropped_cnt while the test is checking it.
	 */
	log_flush();
	zassert_true(WAIT_FOR(!mpsc_pbuf_is_pending(backend->mpsc_buffer),
			      20000, k_msleep(1)),
		     "Timed out waiting for pending log messages to drain");

	/* Keep the shell thread from draining the shell log backend buffer so
	 * that emitting enough messages overwrites entries in the MPSC buffer.
	 */
	z_shell_lock(sh);
	shell_backend_dummy_clear_output(sh);

	dropped_cnt = atomic_get(&backend->control_block->dropped_cnt);
	if (IS_ENABLED(CONFIG_SHELL_STATS)) {
		log_lost_cnt = atomic_get(&sh->stats->log_lost_cnt);
	}

	for (int i = 0; i < 32; i++) {
		LOG_INF("log message %d", i);

		/* Flush small batches so the logger core buffer does not
		 * overflow before the messages reach the shell log backend.
		 */
		if ((i % 4) == 3) {
			log_flush();
		}
	}
	log_flush();

	zassert_true(atomic_get(&backend->control_block->dropped_cnt) > dropped_cnt,
		     "Overwritten log messages were not counted");
	if (IS_ENABLED(CONFIG_SHELL_STATS)) {
		zassert_true(atomic_get(&sh->stats->log_lost_cnt) > log_lost_cnt,
			     "Overwritten log messages were not included in shell stats");
	}

	z_shell_unlock(sh);

	test_shell_wait_for_output(sh, "messages dropped");
	zassert_true(WAIT_FOR(!mpsc_pbuf_is_pending(backend->mpsc_buffer),
			      20000, k_msleep(1)),
		     "Timed out waiting for log messages to drain");
	z_shell_lock(sh);
	shell_backend_dummy_clear_output(sh);
	z_shell_unlock(sh);
#else
	ztest_test_skip();
#endif
}

ZTEST(sh, test_shell_log_panic_while_locked)
{
#if defined(CONFIG_SHELL_LOG_BACKEND)
	const struct shell *sh = shell_backend_dummy_get_ptr();
	size_t len;
	const char *out;

	/* Clear previous dummy output */
	shell_backend_dummy_clear_output(sh);

	/* Acquire shell lock */
	z_shell_lock(sh);

	/* Emit a log message */
	LOG_INF("panic_test_log_msg");

	/* Trigger log panic processing while lock is held */
	LOG_PANIC();

	/* Release shell lock */
	z_shell_unlock(sh);

	/* Verify no deadlock and log flushed to dummy backend */
	out = shell_backend_dummy_get_output(sh, &len);

	/* Restore log and shell state before asserting */
	log_core_init();
	z_shell_log_backend_enable(sh->log_backend, (void *)sh, sh->ctx->log_level);
	z_flag_sync_mode_set(sh, false);

	zassert_not_null(out, "Expected dummy output to be non-null");
	zassert_not_null(strstr(out, "panic_test_log_msg"),
			 "Expected log message in dummy output, got: %s", out);

	shell_backend_dummy_clear_output(sh);
#else
	ztest_test_skip();
#endif
}

ZTEST(sh, test_shell_wall_print)
{
	const struct shell *sh = shell_backend_dummy_get_ptr();
	const char *buf;
	size_t size;

	shell_backend_dummy_clear_output(sh);
	shell_wall_print("wall print %d", 1);

	buf = shell_backend_dummy_get_output(sh, &size);
	zassert_not_null(strstr(buf, "wall print 1"), "Expected wall output, got '%s'", buf);
}

ZTEST(sh, test_shell_wall_print_colors)
{
	const struct shell *sh = shell_backend_dummy_get_ptr();
	const char *buf;
	size_t size;

	shell_backend_dummy_clear_output(sh);
	shell_wall_info("wall info %d", 1);
	shell_wall_warn("wall warn %d", 2);
	shell_wall_error("wall error %d", 3);

	buf = shell_backend_dummy_get_output(sh, &size);
	zassert_not_null(strstr(buf, "wall info 1"), "Expected info output, got '%s'", buf);
	zassert_not_null(strstr(buf, "wall warn 2"), "Expected warning output, got '%s'", buf);
	zassert_not_null(strstr(buf, "wall error 3"), "Expected error output, got '%s'", buf);
}

ZTEST(sh, test_shell_wall_print_skips_bypass)
{
	const struct shell *sh = shell_backend_dummy_get_ptr();
	size_t size;

	shell_set_bypass(sh, test_bypass_cb, NULL);
	shell_backend_dummy_clear_output(sh);
	shell_wall_print("wall print in bypass mode");
	(void)shell_backend_dummy_get_output(sh, &size);
	shell_set_bypass(sh, NULL, NULL);

	zassert_equal(size, 0, "Expected no output in bypass mode, got %zu bytes", size);
}

ZTEST(sh, test_shell_wall_print_skips_inactive)
{
	const struct shell *sh = shell_backend_dummy_get_ptr();
	bool noinit;
	size_t size;

	zassert_ok(shell_stop(sh), "Failed to stop the shell");
	z_flag_print_noinit_set(sh, false);
	shell_backend_dummy_clear_output(sh);

	shell_wall_print("wall print while stopped");

	(void)shell_backend_dummy_get_output(sh, &size);
	noinit = z_flag_print_noinit_get(sh);
	zassert_ok(shell_start(sh), "Failed to start the shell");

	zassert_equal(size, 0, "Expected no output while stopped, got %zu bytes", size);
	zassert_false(noinit, "Wall print set the print_noinit flag");
}

ZTEST(sh, test_shell_wall_hexdump)
{
	const struct shell *sh = shell_backend_dummy_get_ptr();
	const char *buf;
	char expected[80];
	size_t size;

	shell_backend_dummy_clear_output(sh);
	shell_wall_hexdump((const uint8_t *)"0123456789abcdef", 16);
	buf = shell_backend_dummy_get_output(sh, &size);
	zassert_not_null(strstr(buf, "00000000: 30 31 32 33 34 35 36 37  "
				     "38 39 61 62 63 64 65 66 |01234567 89abcdef|"),
			 "Unexpected hexdump output '%s'", buf);

	/* A short line is padded as by shell_hexdump(). */
	shell_wall_hexdump((const uint8_t *)"XYZ", 3);
	buf = shell_backend_dummy_get_output(sh, &size);
	snprintf(expected, sizeof(expected), "00000000: 58 59 5a%41s|XYZ%14s|", "", "");
	zassert_not_null(strstr(buf, expected), "Expected '%s', got '%s'", expected, buf);

	/* Bytes that are not printable characters are shown as '.'. */
	shell_wall_hexdump((const uint8_t *)"\x00\x7f\x80\xff", 4);
	buf = shell_backend_dummy_get_output(sh, &size);
	snprintf(expected, sizeof(expected), "00000000: 00 7f 80 ff%38s|....%13s|", "", "");
	zassert_not_null(strstr(buf, expected), "Expected '%s', got '%s'", expected, buf);
}

static K_THREAD_STACK_DEFINE(wall_thread_stack, 1024 + CONFIG_TEST_EXTRA_STACK_SIZE);
static struct k_thread wall_thread;

static void wall_during_readline(void *p1, void *p2, void *p3)
{
	const struct shell *sh = p1;
	const char *input = "1234\n";

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	(void)WAIT_FOR(sh->ctx->readline_state == SHELL_READLINE_ACTIVE, 1000000, k_msleep(1));
	shell_wall_print("wall print during readline");
	(void)shell_backend_dummy_push_input(sh, input, strlen(input));
}

static int cmd_readline_prompt(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	shell_readline_prompt_set(sh, "PIN: ");
	readline_len = shell_readline(sh, readline_buf, sizeof(readline_buf), K_SECONDS(5));

	return readline_len >= 0 ? 0 : readline_len;
}

SHELL_CMD_REGISTER(test_readline_prompt, NULL, NULL, cmd_readline_prompt);

ZTEST(sh, test_shell_wall_print_during_readline)
{
	const struct shell *sh = shell_backend_dummy_get_ptr();
	const char *buf;
	const char *wall;
	size_t size;

	test_shell_reset_state(sh);

	k_thread_create(&wall_thread, wall_thread_stack, K_THREAD_STACK_SIZEOF(wall_thread_stack),
			wall_during_readline, (void *)sh, NULL, NULL,
			k_thread_priority_get(k_current_get()), 0, K_NO_WAIT);
	test_shell_execute_cmd("test_readline_prompt", 0);
	zassert_ok(k_thread_join(&wall_thread, K_SECONDS(5)), "Wall print thread did not end");

	zassert_str_equal((char *)readline_buf, "1234", "Input mismatch: got '%s'", readline_buf);

	/* The cursor goes back to the readline prompt and clears it before the
	 * text, and the prompt is printed again after it.
	 */
	buf = shell_backend_dummy_get_output(sh, &size);
	wall = strstr(buf, "\0338\033[Jwall print during readline");
	zassert_not_null(wall, "Expected the line cleared before the wall print, got '%s'", buf);
	zassert_not_null(strstr(wall, "\0337PIN: "),
			 "Expected the readline prompt after the wall print, got '%s'", buf);
}

static void *shell_setup(void)
{
	const struct shell *sh = shell_backend_dummy_get_ptr();

	/* Wait for the initialization of the shell dummy backend. */
	WAIT_FOR(shell_ready(sh), 100000, k_msleep(1));
	zassert_true(shell_ready(sh), "timed out waiting for dummy shell backend");

	return NULL;
}

static void shell_after(void *data)
{
	const struct shell *sh = shell_backend_dummy_get_ptr();
	int prompt_ret = 0;
	int colors_ret = 0;

	if (tab_state.active) {
		sh->ctx->vt100_ctx.cons.terminal_wid = tab_state.width;
		prompt_ret = shell_prompt_change(sh, tab_state.prompt);
		colors_ret = shell_use_colors_set(sh, tab_state.colors != 0);
		test_shell_reset_state(sh);
		tab_state.active = false;
	}

	ztest_simple_1cpu_after(data);
	zassert_ok(prompt_ret);
	zassert_true(colors_ret >= 0);
}

ZTEST_SUITE(shell_1cpu, NULL, shell_setup, ztest_simple_1cpu_before,
			ztest_simple_1cpu_after, NULL);

ZTEST_SUITE(sh, NULL, shell_setup, ztest_simple_1cpu_before,
		shell_after, NULL);
