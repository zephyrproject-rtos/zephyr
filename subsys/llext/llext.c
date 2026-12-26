/*
 * Copyright (c) 2023 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 */

#include <zephyr/sys/util.h>
#include <zephyr/llext/elf.h>
#include <zephyr/llext/loader.h>
#include <zephyr/llext/llext.h>
#include <zephyr/kernel.h>
#include <zephyr/cache.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(llext, CONFIG_LLEXT_LOG_LEVEL);

#include <string.h>

#include "llext_priv.h"

STRUCT_SECTION_START_EXTERN(llext_const_symbol);

sys_slist_t llext_list = SYS_SLIST_STATIC_INIT(&llext_list);

K_MUTEX_DEFINE(llext_lock);

int llext_section_shndx(const struct llext_loader *ldr, const struct llext *ext,
			const char *sect_name)
{
	unsigned int i;

	for (i = 1; i < ext->sect_cnt; i++) {
		const char *name = llext_section_name(ldr, ext, ext->sect_hdrs + i);

		if (name == NULL) {
			LOG_ERR("Out of bounds string table index %u "
				"for section name of section %d",
				ext->sect_hdrs[i].sh_name, i);
			return -ENOEXEC;
		} else if (strcmp(name, sect_name) == 0) {
			return i;
		}
	}

	return -ENOENT;
}

int llext_get_section_header(const struct llext_loader *ldr, const struct llext *ext,
			     const char *search_name, elf_shdr_t *shdr)
{
	int ret;

	ret = llext_section_shndx(ldr, ext, search_name);
	if (ret < 0) {
		return ret;
	}

	*shdr = ext->sect_hdrs[ret];
	return 0;
}

ssize_t llext_find_section(struct llext_loader *ldr, const char *search_name)
{
	elf_shdr_t *shdr;
	unsigned int i;
	size_t pos;

	if (IS_ENABLED(CONFIG_LLEXT_AUTH)) {
		const uint8_t *magic = llext_peek(ldr, 0);

		/* Offsets into a signed image address storage outside the verified copy */
		if (magic != NULL && memcmp(magic, llext_elf_magic, sizeof(llext_elf_magic)) != 0) {
			return -ENOTSUP;
		}
	}

	for (i = 0, pos = ldr->hdr.e_shoff;
	     i < ldr->hdr.e_shnum;
	     i++, pos += ldr->hdr.e_shentsize) {
		shdr = llext_peek(ldr, pos);
		if (shdr == NULL) {
			/* The peek() method isn't supported, or - less likely - shdr is
			 * out of bounds
			 */
			return -ENOTSUP;
		}

		const char *name = llext_peek(ldr,
					      ldr->sects[LLEXT_MEM_SHSTRTAB].sh_offset +
					      shdr->sh_name);

		if (name == NULL) {
			return -ENOEXEC;
		}

		if (!strcmp(name, search_name)) {
			return shdr->sh_offset;
		}
	}

	return -ENOENT;
}

/*
 * Note, that while we protect the global llext list while searching, we release
 * the lock before returning the found extension to the caller. Therefore it's
 * a responsibility of the caller to protect against races with a freeing
 * context when calling this function.
 */
struct llext *llext_by_name(const char *name)
{
	k_mutex_lock(&llext_lock, K_FOREVER);

	for (sys_snode_t *node = sys_slist_peek_head(&llext_list);
	     node != NULL;
	     node = sys_slist_peek_next(node)) {
		struct llext *ext = CONTAINER_OF(node, struct llext, llext_list);

		if (strncmp(ext->name, name, LLEXT_MAX_NAME_LEN) == 0) {
			k_mutex_unlock(&llext_lock);
			return ext;
		}
	}

	k_mutex_unlock(&llext_lock);
	return NULL;
}

int llext_iterate(int (*fn)(struct llext *ext, void *arg), void *arg)
{
	sys_snode_t *node;
	int ret = 0;

	k_mutex_lock(&llext_lock, K_FOREVER);

	for (node = sys_slist_peek_head(&llext_list);
	     node;
	     node = sys_slist_peek_next(node)) {
		struct llext *ext = CONTAINER_OF(node, struct llext, llext_list);

		ret = fn(ext, arg);
		if (ret) {
			break;
		}
	}

	k_mutex_unlock(&llext_lock);
	return ret;
}

static const void *llext_bsearch_sym(const struct llext_symtable *sym_table, const char *sym_name)
{
	const struct llext_const_symbol *const_syms = NULL;
	const struct llext_symbol *ext_syms = NULL;
	size_t sym_cnt = 0U;
	size_t left = 0U;
	size_t right;
	size_t mid;
	int cmp;

	if (sym_table == NULL) {
		const_syms = STRUCT_SECTION_START(llext_const_symbol);
		STRUCT_SECTION_COUNT(llext_const_symbol, &sym_cnt);
		right = sym_cnt;
	} else {
		ext_syms = sym_table->syms;
		right = sym_table->sym_cnt;
	}

	while (left < right) {
		mid = left + (right - left) / 2U;

		if (sym_table == NULL) {
#ifdef CONFIG_LLEXT_EXPORT_BUILTINS_BY_SLID
			cmp = (const_syms[mid].slid < (uintptr_t)sym_name)   ? -1
			      : (const_syms[mid].slid > (uintptr_t)sym_name) ? 1
									     : 0;
#else
			cmp = strcmp(const_syms[mid].name, sym_name);
#endif
			if (cmp == 0) {
				return const_syms[mid].addr;
			}
		} else {
			cmp = strcmp(ext_syms[mid].name, sym_name);

			if (cmp == 0) {
				return ext_syms[mid].addr;
			}
		}

		if (cmp < 0) {
			left = mid + 1U;
		} else {
			right = mid;
		}
	}

	return NULL;
}

const void *llext_find_sym(const struct llext_symtable *sym_table, const char *sym_name)
{
	if (sym_table == NULL) {
		/* Built-in symbol table */
#ifdef CONFIG_LLEXT_EXPORT_BUILTINS_BY_SLID
		/*
		 * The SLID export table is sorted at build time
		 * by `scripts/build/llext_prepare_exptab.py`.
		 */
		return llext_bsearch_sym(NULL, sym_name);
#else
		static int ordering_state;
		const struct llext_const_symbol *const_syms;
		size_t sym_cnt;

		if (ordering_state == 0) {
			const_syms = STRUCT_SECTION_START(llext_const_symbol);
			STRUCT_SECTION_COUNT(llext_const_symbol, &sym_cnt);
			/* Assume the table is sorted; downgrade to a linear scan as
			 * soon as an out-of-order pair is found. The assignment must
			 * not happen after the loop, or it would clobber the result.
			 */
			ordering_state = 1;
			for (size_t i = 1; i < sym_cnt; i++) {
				if (strcmp(const_syms[i - 1].name, const_syms[i].name) > 0) {
					ordering_state = -1;
					break;
				}
			}
		}

		if (ordering_state == 1) {
			return llext_bsearch_sym(NULL, sym_name);
		}

		STRUCT_SECTION_FOREACH(llext_const_symbol, sym) {
			if (strcmp(sym->name, sym_name) == 0) {
				return sym->addr;
			}
		}
#endif
	} else {
		return llext_bsearch_sym(sym_table, sym_name);
	}

	return NULL;
}

void llext_publish(struct llext *ext, const char *name)
{
	/* The ext->name array is LLEXT_MAX_NAME_LEN + 1 bytes long */
	strncpy(ext->name, name, LLEXT_MAX_NAME_LEN);
	ext->name[LLEXT_MAX_NAME_LEN] = '\0';
	ext->use_count++;

	sys_slist_append(&llext_list, &ext->llext_list);
	LOG_INF("Loaded extension %s", ext->name);
}

int llext_load(struct llext_loader *ldr, const char *name, struct llext **ext,
	       const struct llext_load_param *ldr_parm)
{
	int ret;

	if (IS_ENABLED(CONFIG_LLEXT_AUTH)) {
		k_mutex_lock(&llext_lock, K_FOREVER);
		ret = llext_auth_load(ldr, name, ext, ldr_parm);
		k_mutex_unlock(&llext_lock);
		return ret;
	}

	*ext = llext_by_name(name);

	k_mutex_lock(&llext_lock, K_FOREVER);

	if (*ext) {
		/* The use count is at least 1 */
		ret = (*ext)->use_count++;
		goto out;
	}

	*ext = llext_alloc_metadata(sizeof(struct llext));
	if (*ext == NULL) {
		LOG_ERR("Not enough memory for extension metadata");
		ret = -ENOMEM;
		goto out;
	}

	ret = do_llext_load(ldr, *ext, ldr_parm);
	if (ret < 0) {
		llext_free_metadata(*ext);
		*ext = NULL;
		goto out;
	}

	llext_publish(*ext, name);

out:
	k_mutex_unlock(&llext_lock);
	return ret;
}

#include <zephyr/logging/log_ctrl.h>

/* Called with llext_lock held once the use count of ext has dropped to zero */
void llext_destroy(struct llext *ext)
{
	sys_slist_find_and_remove(&llext_list, &ext->llext_list);

	llext_dependency_remove_all(ext);

	if (ext->sect_hdrs_on_heap) {
		llext_free_metadata(ext->sect_hdrs);
	}

	llext_free_regions(ext);
	llext_free_metadata(ext->sym_tab.syms);
	llext_free_metadata(ext->exp_tab.syms);
	llext_free_metadata(ext);
}

int llext_unload(struct llext **ext)
{
	__ASSERT(*ext, "Expected non-null extension");
	struct llext *tmp = *ext;

	/* Flush pending log messages, as the deferred formatting may be referencing
	 * strings/args in the extension we are about to unload
	 */
	log_flush();

	k_mutex_lock(&llext_lock, K_FOREVER);

	__ASSERT(tmp->use_count, "A valid LLEXT cannot have a zero use-count!");

	if (tmp->use_count-- != 1) {
		unsigned int ret = tmp->use_count;

		k_mutex_unlock(&llext_lock);
		return ret;
	}

	llext_destroy(tmp);

	*ext = NULL;
	k_mutex_unlock(&llext_lock);

	return 0;
}

int llext_call_fn(struct llext *ext, const char *sym_name)
{
	void (*fn)(void);

	fn = llext_find_sym(&ext->exp_tab, sym_name);
	if (fn == NULL) {
		return -ENOENT;
	}
	fn();

	return 0;
}

static int call_fn_table(struct llext *ext, bool is_init)
{
	ssize_t ret;

	ret = llext_get_fn_table_entry(ext, is_init, NULL, 0);
	if (ret < 0) {
		LOG_ERR("Failed to get table size: %d", (int)ret);
		return ret;
	}

	typedef void (*elf_void_fn_t)(void);

	int fn_count = ret;

	for (int i = 0; i < fn_count; i++) {
		elf_void_fn_t fn;

		ret = llext_get_fn_table_entry(ext, is_init, (void **)&fn, i);
		if (ret < 0) {
			LOG_ERR("Failed to get %s function %d: %d",
				is_init ? "bringup" : "teardown", i, (int)ret);
			return ret;
		}

		LOG_DBG("calling %s function %p()",
			is_init ? "bringup" : "teardown", (void *)fn);
		fn();
	}

	return 0;
}

inline int llext_bringup(struct llext *ext)
{
	return call_fn_table(ext, true);
}

inline int llext_teardown(struct llext *ext)
{
	return call_fn_table(ext, false);
}

void llext_bootstrap(struct llext *ext, llext_entry_fn_t entry_fn, void *user_data)
{
	int ret;

	/* Call initialization functions */
	ret = llext_bringup(ext);
	if (ret < 0) {
		LOG_ERR("Failed to call init functions: %d", ret);
		return;
	}

	/* Start extension main function */
	LOG_DBG("calling entry function %p(%p)", (void *)entry_fn, user_data);
	entry_fn(user_data);

	/* Call de-initialization functions */
	ret = llext_teardown(ext);
	if (ret < 0) {
		LOG_ERR("Failed to call de-init functions: %d", ret);
		return;
	}
}
