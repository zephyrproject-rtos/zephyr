/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/cache.h>
#include <zephyr/kernel/mm.h>
#include <zephyr/sys/minmax.h>

#include "zvisor_priv.h"

/* Guest RAM is loaded through a window of this size */
#define LOAD_WINDOW KB(256)

static int embedded_read(size_t offset, void *buf, size_t len, void *user_data)
{
	const uint8_t *base = user_data;

	memcpy(buf, base + offset, len);

	return 0;
}

static int resolve_image(const struct zvisor_vm *vm, struct zvisor_image *img, bool *preloaded)
{
	struct zvisor_vm_data *data = vm->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	if (data->image_set) {
		*img = data->image;
		*preloaded = data->preloaded_pending;
	} else if (vm->payload_start != NULL && vm->payload_end != NULL) {
		*img = (struct zvisor_image){
			.size = (size_t)((uintptr_t)vm->payload_end -
					 (uintptr_t)vm->payload_start),
			.read = embedded_read,
			.user_data = (void *)vm->payload_start,
		};
		*preloaded = false;
	} else {
		k_spin_unlock(&data->lock, key);
		return -ENOENT;
	}

	k_spin_unlock(&data->lock, key);

	if (!*preloaded && img->read == NULL) {
		return -ENOENT;
	}

	return 0;
}

static int load_region(const struct zvisor_region *region, uint64_t boot_gpa,
		       const struct zvisor_image *img, bool preloaded)
{
	for (size_t done = 0; done < region->size; done += LOAD_WINDOW) {
		size_t window = min(region->size - done, LOAD_WINDOW);
		uint64_t gpa = region->gpa + done;
		size_t copy = 0;
		uint8_t *va = k_mem_map_phys_guard(
			region->hpa + done, window,
			K_MEM_PERM_RW | K_MEM_CACHE_WB | K_MEM_MAP_UNINIT, false);
		int err = 0;

		if (va == NULL) {
			return -ENOMEM;
		}

		if (gpa >= boot_gpa && gpa - boot_gpa < img->size) {
			size_t offset = gpa - boot_gpa;

			copy = min(img->size - offset, window);
			if (!preloaded) {
				err = img->read(offset, va, copy, img->user_data);
			}
		}
		if (err == 0) {
			memset(va + copy, 0, window - copy);
			/* The guest starts with its caches disabled */
			err = sys_cache_data_flush_and_invd_range(va, window);
		}
		k_mem_unmap_phys_guard(va, window, false);
		if (err != 0) {
			return err;
		}
	}

	return 0;
}

int zvisor_payload_load(const struct zvisor_vm *vm)
{
	struct zvisor_image img;
	bool preloaded = false;
	int err = resolve_image(vm, &img, &preloaded);

	if (err != 0) {
		return err;
	}

	for (unsigned int i = 0; i < vm->num_regions; i++) {
		const struct zvisor_region *region = &vm->regions[i];

		if (region->type != ZVISOR_REGION_RAM) {
			continue;
		}

		err = load_region(region, vm->boot_gpa, &img, preloaded);
		if (err != 0) {
			return err;
		}
	}

	return 0;
}
