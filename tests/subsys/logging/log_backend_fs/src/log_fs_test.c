/*
 * Copyright (c) 2020 Nordic Semiconductor
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Test logging to file system
 *
 */

#include <stdbool.h>
#include <stdlib.h>
#include <zephyr/kernel.h>
#include <zephyr/ztest.h>
#include <zephyr/fs/fs.h>
#include <zephyr/fff.h>
#include <zephyr/logging/log_backend.h>

#define DT_DRV_COMPAT zephyr_fstab_littlefs
#define TEST_AUTOMOUNT DT_PROP(DT_DRV_INST(0), automount)
#if !TEST_AUTOMOUNT
#include <zephyr/fs/littlefs.h>
#define PARTITION_NODE DT_NODELABEL(lfs1)
FS_FSTAB_DECLARE_ENTRY(PARTITION_NODE);
#endif

#define MAX_PATH_LEN (256 + 7)

static const char *log_prefix = CONFIG_LOG_BACKEND_FS_FILE_PREFIX;
static const struct log_backend *backend;

DEFINE_FFF_GLOBALS;
FAKE_VOID_FUNC(log_output_dropped_process, const struct log_output *, uint32_t);
FAKE_VALUE_FUNC(log_format_func_t, log_format_func_t_get, uint32_t);

int write_log_to_file(uint8_t *data, size_t length, void *ctx);


ZTEST(test_log_backend_fs, test_fs_nonexist)
{
	#if TEST_AUTOMOUNT
	ztest_test_skip();
	#else
	uint8_t to_log[] = "Log to left behind";
	int rc;

	rc = write_log_to_file(to_log, sizeof(to_log), NULL);
	zassert_equal(rc, sizeof(to_log), "Unexpected rteval.");
	struct fs_mount_t *mp = &FS_FSTAB_ENTRY(PARTITION_NODE);

	rc = fs_mount(mp);
	zassert_equal(rc, 0, "Can not mount FS.");
	#endif
}

ZTEST(test_log_backend_fs, test_wipe_fs_logs)
{
	int rc;
	struct fs_dir_t dir;
	struct fs_file_t file;
	char fname[MAX_PATH_LEN];

	fs_dir_t_init(&dir);
	fs_file_t_init(&file);

	rc = fs_opendir(&dir, CONFIG_LOG_BACKEND_FS_DIR);
	if (rc) {
		/* log directory might not exist jet */
		return;
	}

	/* Iterate over logging directory. */
	while (1) {
		struct fs_dirent ent = { 0 };

		rc = fs_readdir(&dir, &ent);
		zassert_equal(rc, 0, "Can not read directory.");
		if ((rc < 0) || (ent.name[0] == 0)) {
			break;
		}
		if (ent.type == FS_DIR_ENTRY_FILE &&
		    strncmp(ent.name, log_prefix, strlen(log_prefix)) == 0) {
			sprintf(fname, "%s/%s", CONFIG_LOG_BACKEND_FS_DIR,
				ent.name);
			rc = fs_unlink(fname);
			zassert_equal(rc, 0, "Can not remove file %s.", fname);
			TC_PRINT("removed: %s\n", fname);
		}
	}

	(void)fs_closedir(&dir);
}

ZTEST(test_log_backend_fs, test_log_fs_file_content)
{
	int rc;
	struct fs_file_t file;
	char log_read[MAX_PATH_LEN];
	uint8_t to_log[] = "Correct Log 1";
	static char fname[MAX_PATH_LEN];

	fs_file_t_init(&file);

	rc = write_log_to_file(to_log, sizeof(to_log), NULL);
	backend->api->notify(backend, LOG_BACKEND_EVT_PROCESS_THREAD_DONE, NULL);

	sprintf(fname, "%s/%s0000", CONFIG_LOG_BACKEND_FS_DIR, log_prefix);

	zassert_equal(fs_open(&file, fname, FS_O_READ), 0,
		      "Can not open log file.");

	zassert_true(fs_read(&file, log_read, MAX_PATH_LEN) >= 0,
		     "Can not read log file.");

	rc = strncmp(log_read, to_log, sizeof(log_read));
	zassert_equal(rc, 0, "Text inside log file is not correct.");

	zassert_equal(fs_close(&file), 0, "Can not close log file.");

	to_log[sizeof(to_log)-2] = '2';

	rc = write_log_to_file(to_log, sizeof(to_log), NULL);
	backend->api->notify(backend, LOG_BACKEND_EVT_PROCESS_THREAD_DONE, NULL);

	zassert_equal(fs_open(&file, fname, FS_O_READ), 0,
		      "Can not open log file.");

	zassert_equal(fs_seek(&file, sizeof(to_log), FS_SEEK_SET), 0,
		      "Bad file size");

	zassert_true(fs_read(&file, log_read, MAX_PATH_LEN) >= 0,
		     "Can not read log file.");

	rc = strncmp(log_read, to_log, sizeof(log_read));
	zassert_equal(rc, 0, "Text inside log file is not correct.");

	zassert_equal(fs_close(&file), 0, "Can not close log file.");
}

ZTEST(test_log_backend_fs, test_log_fs_file_size)
{
	int rc;
	int i;
	struct fs_dir_t dir;
	int file_ctr = 0;
	static char fname[MAX_PATH_LEN];
	uint8_t to_log[] = "Text Log";
	struct fs_dirent entry;

	fs_dir_t_init(&dir);

	sprintf(fname, "%s/%s0000", CONFIG_LOG_BACKEND_FS_DIR, log_prefix);
	zassert_equal(fs_stat(fname, &entry), 0, "Can not get file info.");

	/* Fill in log file over size limit. */
	for (i = 0;
	     i <= (CONFIG_LOG_BACKEND_FS_FILE_SIZE - entry.size) /
		  sizeof(to_log);
	     i++) {
		rc = write_log_to_file(to_log, sizeof(to_log), NULL);
		/* Written length not tracked here. */
		ARG_UNUSED(rc);
	}

	backend->api->notify(backend, LOG_BACKEND_EVT_PROCESS_THREAD_DONE, NULL);

	zassert_equal(fs_stat(fname, &entry), 0, "Can not get file info.");
	size_t exp_size = CONFIG_LOG_BACKEND_FS_FILE_SIZE -
			  (CONFIG_LOG_BACKEND_FS_FILE_SIZE - entry.size) %
			  sizeof(to_log);
	zassert_equal(entry.size, exp_size, "Unexpected %s file size (%d B)",
		      fname, entry.size);

	sprintf(fname, "%s/%s0001", CONFIG_LOG_BACKEND_FS_DIR, log_prefix);
	zassert_equal(fs_stat(fname, &entry), 0, "Can not get file info.");

	zassert_equal(entry.size, sizeof(to_log),
		      "Unexpected %s file size (%d B)",
		      fname, entry.size);

	rc = fs_opendir(&dir, CONFIG_LOG_BACKEND_FS_DIR);
	zassert_equal(rc, 0, "Can not open directory.");
	/* Count number of log files. */
	while (rc >= 0) {
		struct fs_dirent ent = { 0 };

		rc = fs_readdir(&dir, &ent);
		if ((rc < 0) || (ent.name[0] == 0)) {
			break;
		}
		if (strstr(ent.name, log_prefix) != NULL) {
			++file_ctr;
		}
	}
	(void)fs_closedir(&dir);
	zassert_equal(file_ctr, 2, "File changing failed");
}

ZTEST(test_log_backend_fs, test_log_fs_files_max)
{
	int rc;
	int i;
	struct fs_dir_t dir;
	int file_ctr = 0;
	uint8_t to_log[] = "Text Log";
	struct fs_dirent ent;
	uint32_t test_mask = 0;

	fs_dir_t_init(&dir);

	/* Fill in log files over files count limit. */
	for (i = 0;
	     i <= CONFIG_LOG_BACKEND_FS_FILE_SIZE /
		  sizeof(to_log) * (CONFIG_LOG_BACKEND_FS_FILES_LIMIT - 1);
	     i++) {
		rc = write_log_to_file(to_log, sizeof(to_log), NULL);
		/* Written length not tracked here. */
		ARG_UNUSED(rc);
	}

	backend->api->notify(backend, LOG_BACKEND_EVT_PROCESS_THREAD_DONE, NULL);

	rc = fs_opendir(&dir, CONFIG_LOG_BACKEND_FS_DIR);
	zassert_equal(rc, 0, "Can not open directory.");
	/* Count log files. */
	while (rc >= 0) {

		rc = fs_readdir(&dir, &ent);
		if ((rc < 0) || (ent.name[0] == 0)) {
			break;
		}
		if (strstr(ent.name, log_prefix) != NULL) {
			++file_ctr;
			test_mask |= 1 << atoi(&ent.name[strlen(log_prefix)]);
		}
	}
	(void)fs_closedir(&dir);
	zassert_equal(file_ctr, CONFIG_LOG_BACKEND_FS_FILES_LIMIT,
		      "Bad files count: expected %d, got %d ",
		      CONFIG_LOG_BACKEND_FS_FILES_LIMIT, file_ctr);
	/*expected files: log.0001, log.0002, log.0003, log.0004 */
	zassert_equal(test_mask, 0b11110, "Unexpected file numeration");
}

/* Let another user of the volume take all space that is left. */
static void fill_volume(const char *fname)
{
	static uint8_t chunk[256];
	static struct fs_file_t file;
	int rc;

	fs_file_t_init(&file);
	rc = fs_open(&file, fname, FS_O_CREATE | FS_O_WRITE | FS_O_APPEND);
	zassert_equal(rc, 0, "Can not open filler file (%d).", rc);

	do {
		rc = fs_write(&file, chunk, sizeof(chunk));
		if (rc == sizeof(chunk)) {
			rc = fs_sync(&file);
		}
	} while (rc == 0);

	(void)fs_close(&file);
	zassert_equal(rc, -ENOSPC, "Volume was not filled (%d).", rc);
}

/* Find the log file with the highest number, and remove the others if asked to. */
static int newest_log_file(bool remove_others)
{
	static char fname[MAX_PATH_LEN];
	struct fs_dirent ent;
	struct fs_dir_t dir;
	int newest = -1;

	for (int pass = 0; pass < (remove_others ? 2 : 1); pass++) {
		fs_dir_t_init(&dir);
		zassert_equal(fs_opendir(&dir, CONFIG_LOG_BACKEND_FS_DIR), 0,
			      "Can not open directory.");
		while ((fs_readdir(&dir, &ent) == 0) && (ent.name[0] != 0)) {
			if (strncmp(ent.name, log_prefix, strlen(log_prefix)) != 0) {
				continue;
			}

			int num = strtol(&ent.name[strlen(log_prefix)], NULL, 10);

			if (pass == 0) {
				newest = MAX(newest, num);
			} else if (num != newest) {
				sprintf(fname, "%s/%s", CONFIG_LOG_BACKEND_FS_DIR, ent.name);
				zassert_equal(fs_unlink(fname), 0, "Can not remove %s.", fname);
			}
		}
		(void)fs_closedir(&dir);
	}

	return newest;
}

/* The backend must not delete the file it writes to, not even if it still
 * counts older files that somebody else removed.
 */
ZTEST(test_log_backend_fs, test_log_fs_full_keep_newest)
{
	const char *filler = CONFIG_LOG_BACKEND_FS_DIR "/filler";
	static uint8_t to_log[128];
	const int records = CONFIG_LOG_BACKEND_FS_FILE_SIZE / sizeof(to_log);
	int newest;
	int rc;

	if (records < 2) {
		/* each record gets a new file */
		ztest_test_skip();
	}

	memset(to_log, 'x', sizeof(to_log));

	/* start a new file, so that the records below fit into it */
	do {
		newest = newest_log_file(false);
		(void)write_log_to_file(to_log, sizeof(to_log), NULL);
	} while (newest_log_file(false) == newest);

	newest = newest_log_file(true);

	for (int i = 0; i < records - 1; i++) {
		fill_volume(filler);
		rc = write_log_to_file(to_log, sizeof(to_log), NULL);
		zassert_equal(rc, sizeof(to_log), "Record %d is not processed.", i);
		zassert_equal(newest_log_file(false), newest, "Open log file was deleted.");
	}

	zassert_equal(fs_unlink(filler), 0, "Can not remove filler file.");
}

/* Runs after the tests above, they expect that all their records are stored. */
ZTEST(test_log_backend_fs, test_log_fs_full_volume)
{
	const char *filler = CONFIG_LOG_BACKEND_FS_DIR "/filler";
	static uint8_t to_log[128];
	/* enough to fill two log files */
	const int records = 2 * CONFIG_LOG_BACKEND_FS_FILE_SIZE / sizeof(to_log);
	int rc;

	memset(to_log, 'x', sizeof(to_log));

	/* The log output repeats the call until the record is processed. The
	 * backend may ask for that only after it deleted an old log file.
	 */
	for (int i = 0; i < records; i++) {
		int calls = 0;

		fill_volume(filler);

		do {
			rc = write_log_to_file(to_log, sizeof(to_log), NULL);
			calls++;
		} while ((rc == 0) && (calls <= CONFIG_LOG_BACKEND_FS_FILES_LIMIT));

		zassert_equal(rc, sizeof(to_log), "Record %d is not processed.", i);
	}

	rc = fs_unlink(filler);
	zassert_equal(rc, 0, "Can not remove filler file.");
}

static const struct log_backend *backend_find(char const *name)
{
	size_t slen = strlen(name);

	STRUCT_SECTION_FOREACH(log_backend, backend) {
		if (strncmp(name, backend->name, slen) == 0) {
			return backend;
		}
	}

	return NULL;
}


void *suite_setup(void)
{
	backend = backend_find("log_backend_fs");
	zassert_not_null(backend);

	return NULL;
}

ZTEST_SUITE(test_log_backend_fs, NULL, suite_setup, NULL, NULL, NULL);
