/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdint.h>
#include <zephyr/kernel.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/dlist.h>
#include <zephyr/sys/internal/fdtable_priv.h>
#include <zephyr/sys/zvfs.h>

#include "zvfs_fs_priv.h"

/* a file some descriptor has open for writing, or that is a process's image */
struct text {
	sys_dnode_t node;
	uint32_t dev;
	uint64_t ino;
	/* descriptors open for writing when positive, processes running it when negative */
	int count;
};

static sys_dlist_t texts = SYS_DLIST_STATIC_INIT(&texts);
static struct k_spinlock lock;

static struct text *text_find(uint32_t dev, uint64_t ino)
{
	struct text *t;

	SYS_DLIST_FOR_EACH_CONTAINER(&texts, t, node) {
		if ((t->dev == dev) && (t->ino == ino)) {
			return t;
		}
	}

	return NULL;
}

/*
 * one more writer (@a exec false) or one more process (@a exec true), unless the other kind has it
 */
static int text_get(uint32_t dev, uint64_t ino, bool exec)
{
	struct text *fresh = k_calloc(1, sizeof(*fresh));
	struct text *t;
	int ret = 0;

	if (fresh == NULL) {
		return -ENOMEM;
	}
	K_SPINLOCK(&lock) {
		t = text_find(dev, ino);
		if (t == NULL) {
			t = fresh;
			fresh = NULL;
			t->dev = dev;
			t->ino = ino;
			sys_dlist_append(&texts, &t->node);
		} else if (exec ? (t->count > 0) : (t->count < 0)) {
			ret = -ETXTBSY;
			K_SPINLOCK_BREAK;
		}
		t->count += exec ? -1 : 1;
	}
	k_free(fresh);

	return ret;
}

static void text_put(uint32_t dev, uint64_t ino, bool exec)
{
	struct text *t;
	struct text *gone = NULL;

	K_SPINLOCK(&lock) {
		t = text_find(dev, ino);
		__ASSERT(t != NULL, "text %u:%llx not held", dev, (unsigned long long)ino);
		if (t != NULL) {
			t->count -= exec ? -1 : 1;
			if (t->count == 0) {
				sys_dlist_remove(&t->node);
				gone = t;
			}
		}
	}
	k_free(gone);
}

int z_zvfs_text_write_get(uint32_t dev, uint64_t ino)
{
	return text_get(dev, ino, false);
}

void z_zvfs_text_write_put(uint32_t dev, uint64_t ino)
{
	text_put(dev, ino, false);
}

int z_zvfs_text_exec_get(const char *path, uint32_t *dev, uint64_t *ino)
{
	char r[CONFIG_ZVFS_PATH_MAX];
	struct zvfs_stat st;
	int ret;

	ret = zvfs_resolve_path(path, r, sizeof(r));
	if (ret < 0) {
		return ret;
	}
	zvfs_fs_identity(r, &st);
	ret = text_get(st.dev, st.ino, true);
	if (ret == 0) {
		*dev = st.dev;
		*ino = st.ino;
	}

	return ret;
}

void z_zvfs_text_exec_put(uint32_t dev, uint64_t ino)
{
	text_put(dev, ino, true);
}

void z_zvfs_text_exec_share(uint32_t dev, uint64_t ino)
{
	struct text *t;

	K_SPINLOCK(&lock) {
		t = text_find(dev, ino);
		__ASSERT(t != NULL, "text %u:%llx not held", dev, (unsigned long long)ino);
		if (t != NULL) {
			t->count--;
		}
	}
}
