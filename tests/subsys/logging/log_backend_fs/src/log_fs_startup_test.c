/*
 * Copyright (c) 2026 The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Test how the file system log backend continues a log file
 *        left behind by an earlier boot
 *
 * Before the backend writes anything, the newest log file already holds
 * CONFIG_TEST_LOG_BACKEND_FS_STARTUP_FILE_SIZE bytes. The first write must
 * go to that file only if it still fits, so that no log file ever grows
 * past CONFIG_LOG_BACKEND_FS_FILE_SIZE.
 */

#include <stdio.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/ztest.h>
#include <zephyr/fs/fs.h>
#include <zephyr/fff.h>
#include <zephyr/logging/log_backend.h>

#define MAX_PATH_LEN (256 + 7)
#define OLD_SIZE     CONFIG_TEST_LOG_BACKEND_FS_STARTUP_FILE_SIZE

BUILD_ASSERT(OLD_SIZE <= CONFIG_LOG_BACKEND_FS_FILE_SIZE,
	     "The file left behind must not exceed the size limit");

DEFINE_FFF_GLOBALS;
FAKE_VOID_FUNC(log_output_dropped_process, const struct log_output *, uint32_t);
FAKE_VALUE_FUNC(log_format_func_t, log_format_func_t_get, uint32_t);

int write_log_to_file(uint8_t *data, size_t length, void *ctx);

static const struct log_backend *backend;

static void log_path(char *buf, size_t len, int num)
{
	snprintf(buf, len, "%s/%s%04d", CONFIG_LOG_BACKEND_FS_DIR,
		 CONFIG_LOG_BACKEND_FS_FILE_PREFIX, num);
}

static void remove_log_files(void)
{
	const size_t prefix_len = strlen(CONFIG_LOG_BACKEND_FS_FILE_PREFIX);
	char fname[MAX_PATH_LEN];
	struct fs_dirent ent;
	struct fs_dir_t dir;
	int rc;

	fs_dir_t_init(&dir);
	rc = fs_opendir(&dir, CONFIG_LOG_BACKEND_FS_DIR);
	zassert_equal(rc, 0, "Can not open %s (%d)", CONFIG_LOG_BACKEND_FS_DIR, rc);

	while (true) {
		rc = fs_readdir(&dir, &ent);
		zassert_equal(rc, 0, "Can not read directory (%d)", rc);
		if (ent.name[0] == '\0') {
			break;
		}
		if ((ent.type == FS_DIR_ENTRY_FILE) &&
		    (strncmp(ent.name, CONFIG_LOG_BACKEND_FS_FILE_PREFIX, prefix_len) == 0)) {
			snprintf(fname, sizeof(fname), "%s/%s", CONFIG_LOG_BACKEND_FS_DIR,
				 ent.name);
			rc = fs_unlink(fname);
			zassert_equal(rc, 0, "Can not remove %s (%d)", fname, rc);
		}
	}

	(void)fs_closedir(&dir);
}

/* Leave behind a log file of OLD_SIZE bytes, as an earlier boot would. */
static void create_old_log_file(void)
{
	static uint8_t old_data[OLD_SIZE];
	char fname[MAX_PATH_LEN];
	struct fs_file_t file;
	ssize_t written;

	memset(old_data, 'o', sizeof(old_data));
	log_path(fname, sizeof(fname), 0);

	fs_file_t_init(&file);
	zassert_equal(fs_open(&file, fname, FS_O_CREATE | FS_O_WRITE), 0, "Can not create %s",
		      fname);
	written = fs_write(&file, old_data, sizeof(old_data));
	zassert_equal(written, sizeof(old_data), "Can not fill %s (%d)", fname, (int)written);
	zassert_equal(fs_close(&file), 0, "Can not close %s", fname);
}

static void check_file(int num, size_t exp_size, size_t line_offset, const uint8_t *line,
		       size_t line_len)
{
	uint8_t read_buf[CONFIG_LOG_BACKEND_FS_FILE_SIZE * 2];
	char fname[MAX_PATH_LEN];
	struct fs_dirent ent;
	struct fs_file_t file;
	ssize_t rd;

	log_path(fname, sizeof(fname), num);
	zassert_equal(fs_stat(fname, &ent), 0, "%s does not exist", fname);
	zassert_true(ent.size <= CONFIG_LOG_BACKEND_FS_FILE_SIZE,
		     "%s has %zu B, more than the %d B limit", fname, ent.size,
		     CONFIG_LOG_BACKEND_FS_FILE_SIZE);
	zassert_equal(ent.size, exp_size, "%s has %zu B, expected %zu B", fname, ent.size,
		      exp_size);

	fs_file_t_init(&file);
	zassert_equal(fs_open(&file, fname, FS_O_READ), 0, "Can not open %s", fname);
	rd = fs_read(&file, read_buf, sizeof(read_buf));
	zassert_equal(rd, exp_size, "Can not read %s (%d)", fname, (int)rd);
	zassert_equal(fs_close(&file), 0, "Can not close %s", fname);

	for (size_t i = 0; i < line_offset; i++) {
		zassert_equal(read_buf[i], 'o', "Old data in %s changed at %zu", fname, i);
	}
	zassert_mem_equal(&read_buf[line_offset], line, line_len,
			  "New log line not found at offset %zu of %s", line_offset, fname);
}

ZTEST(test_log_backend_fs_startup, test_first_write_respects_file_size)
{
	uint8_t line[] = "Log after reboot";
	const size_t line_len = sizeof(line) - 1;
	char fname[MAX_PATH_LEN];
	struct fs_dirent ent;
	int rc;

	rc = write_log_to_file(line, line_len, NULL);
	zassert_equal(rc, line_len, "Log line not written (%d)", rc);
	backend->api->notify(backend, LOG_BACKEND_EVT_PROCESS_THREAD_DONE, NULL);

	log_path(fname, sizeof(fname), 1);

	if ((OLD_SIZE + line_len) <= CONFIG_LOG_BACKEND_FS_FILE_SIZE) {
		/* The line still fits: it is appended to the old file. */
		check_file(0, OLD_SIZE + line_len, OLD_SIZE, line, line_len);
		zassert_equal(fs_stat(fname, &ent), -ENOENT, "Unexpected file %s", fname);
	} else {
		/* The line does not fit: the old file is kept as it is and the
		 * line starts a new file.
		 */
		check_file(0, OLD_SIZE, OLD_SIZE, line, 0);
		check_file(1, line_len, 0, line, line_len);
	}
}

static void *suite_setup(void)
{
	STRUCT_SECTION_FOREACH(log_backend, b) {
		if (strcmp(b->name, "log_backend_fs") == 0) {
			backend = b;
		}
	}
	zassert_not_null(backend, "File system log backend not found");

	remove_log_files();
	create_old_log_file();

	return NULL;
}

ZTEST_SUITE(test_log_backend_fs_startup, NULL, suite_setup, NULL, NULL, NULL);
