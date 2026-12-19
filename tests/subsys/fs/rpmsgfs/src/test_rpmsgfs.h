/*
 * Copyright (c) 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

extern struct fs_mount_t testfs_mnt;

int delete_dir_recursive(const char *path);

/* Endpoint of the mounted rpmsgfs client */
struct rpmsg_endpoint *rpmsgfs_test_ept(void);
