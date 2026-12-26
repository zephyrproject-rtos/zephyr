/*
 * Copyright (c) 2024 Arduino SA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SUBSYS_LLEXT_PRIV_H_
#define ZEPHYR_SUBSYS_LLEXT_PRIV_H_

#include <zephyr/kernel.h>
#include <zephyr/llext/llext.h>
#include <zephyr/llext/llext_internal.h>
#include <zephyr/sys/slist.h>

#ifdef CONFIG_LLEXT_HEAP_K_HEAP
#include "llext_kheap.h"
#elif defined(CONFIG_LLEXT_HEAP_MEMBLK)
#include "llext_memblk.h"
#else
#error "No LLEXT heap implementation selected; see CONFIG_LLEXT_HEAP_MANAGEMENT"
#endif

/*
 * Global extension list
 */

extern sys_slist_t llext_list;
extern struct k_mutex llext_lock;

/*
 * Memory management (llext_mem.c)
 */

int llext_copy_strings(struct llext_loader *ldr, struct llext *ext,
		       const struct llext_load_param *ldr_parm);
int llext_copy_regions(struct llext_loader *ldr, struct llext *ext,
		       const struct llext_load_param *ldr_parm);
void llext_free_regions(struct llext *ext);
/* Finalize caches and permissions after all load-time writes, before freeing section data. */
int llext_mem_finalize(struct llext_loader *ldr, struct llext *ext,
		      const struct llext_load_param *ldr_parm);

/*
 * ELF parsing (llext_load.c)
 */

extern const char llext_elf_magic[4];

int do_llext_load(struct llext_loader *ldr, struct llext *ext,
		  const struct llext_load_param *ldr_parm);

/* Name and list a loaded extension (llext.c), called with llext_lock held */
void llext_publish(struct llext *ext, const char *name);

/*
 * Authenticated loading (auth/auth.c), called with llext_lock held
 */

int llext_auth_load(struct llext_loader *ldr, const char *name, struct llext **ext,
		    const struct llext_load_param *ldr_parm);
int llext_auth_check_builtin(const char *name, const void *addr);
bool llext_auth_strict(void);
int llext_auth_check_abs(const char *name);
bool llext_auth_provider_eligible(const struct llext *provider);
void llext_auth_link_fail(enum llext_auth_outcome outcome);

/*
 * Relocation (llext_link.c)
 */

int llext_link(struct llext_loader *ldr, struct llext *ext,
	       const struct llext_load_param *ldr_parm);
ssize_t llext_file_offset(struct llext_loader *ldr, uintptr_t offset);
void llext_dependency_remove_all(struct llext *ext);

/*
 * Extension lifecycle (llext.c)
 */

void llext_destroy(struct llext *ext);

#endif /* ZEPHYR_SUBSYS_LLEXT_PRIV_H_ */
