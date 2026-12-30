/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * CONFIG_MEM_PAGE_REMAP: a reserved range of kernel virtual address space is
 * mapped to page frames of the caller's choosing, and one page of a memory
 * domain is pointed at another frame while the domain is live. The test is
 * also the provider of z_mem_write_fault(): a user write through a page
 * remapped read-only is resolved by remapping it writable.
 */

#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/kernel/mm.h>
#include <zephyr/ztest.h>

#include <kernel_arch_interface.h>
#include <kernel_internal.h>
#include <mmu.h>

#define PAGE   CONFIG_MMU_PAGE_SIZE
#define FRAMES 3

static sys_sflist_t frames;
static uintptr_t phys[FRAMES];

/* a kernel window onto one frame at a time */
static uint8_t *window;

static void frames_take(void)
{
	sys_sfnode_t *node;
	size_t n = 0;

	sys_sflist_init(&frames);
	zassert_ok(z_mem_frames_alloc(&frames, FRAMES), "no page frames");
	SYS_SFLIST_FOR_EACH_NODE(&frames, node) {
		phys[n++] = k_mem_page_frame_to_phys(
			CONTAINER_OF(node, struct k_mem_page_frame, node));
	}
	zassert_equal(n, FRAMES);

	window = z_mem_virt_reserve(PAGE);
	zassert_not_null(window, "no address space for the window");
}

static void frames_drop(void)
{
	z_mem_virt_release(window, PAGE);
	z_mem_frames_free(&frames);
}

static void frame_fill(uintptr_t p, uint8_t b)
{
	zassert_ok(arch_mem_map(window, p, PAGE, K_MEM_PERM_RW));
	memset(window, b, PAGE);
	zassert_ok(arch_mem_unmap(window, PAGE));
}

static uint8_t frame_peek(uintptr_t p, size_t off)
{
	uint8_t b;

	zassert_ok(arch_mem_map(window, p, PAGE, 0));
	b = window[off];
	zassert_ok(arch_mem_unmap(window, PAGE));

	return b;
}

/* a reservation is unmapped address space between guard pages, mapped by its holder */
ZTEST(mem_page_remap, test_z_mem_virt_reserve)
{
	uint8_t *region;
	uint8_t *other;

	frames_take();

	zassert_is_null(z_mem_virt_reserve(0));
	zassert_is_null(z_mem_virt_reserve(PAGE + 1));

	region = z_mem_virt_reserve(2 * PAGE);
	zassert_not_null(region);
	zassert_equal((uintptr_t)region % PAGE, 0, "%p is not page aligned", region);
	/* a second reservation lies outside the first and its guard pages */
	other = z_mem_virt_reserve(PAGE);
	zassert_not_null(other);
	zassert_true((other + 2 * PAGE <= region) || (other >= region + 3 * PAGE),
		     "%p overlaps %p", other, region);
	z_mem_virt_release(other, PAGE);

	/* two frames at consecutive pages: each page is its own frame */
	zassert_ok(arch_mem_map(region, phys[0], PAGE, K_MEM_PERM_RW));
	zassert_ok(arch_mem_map(region + PAGE, phys[1], PAGE, K_MEM_PERM_RW));
	memset(region, 0x11, PAGE);
	memset(region + PAGE, 0x22, PAGE);
	zassert_equal(region[PAGE - 1], 0x11);
	zassert_equal(region[PAGE], 0x22);
	zassert_equal(frame_peek(phys[0], PAGE - 1), 0x11);
	zassert_equal(frame_peek(phys[1], 0), 0x22);
	zassert_ok(arch_mem_unmap(region, 2 * PAGE));
	z_mem_virt_release(region, 2 * PAGE);

	/* released address space is reserved again */
	other = z_mem_virt_reserve(2 * PAGE);
	zassert_equal(other, region, "%p, not %p again", other, region);
	z_mem_virt_release(other, 2 * PAGE);

	frames_drop();
}

#ifdef CONFIG_USERSPACE
/* the page the test remaps, and what the hook did about a fault on it */
static ZTEST_BMEM uint8_t *volatile remapped;
static ZTEST_BMEM volatile uintptr_t remap_phys;
static ZTEST_BMEM volatile int resolved;

bool z_mem_write_fault(void *addr)
{
	uint8_t *page = remapped;

	if ((page == NULL) || ((uint8_t *)addr < page) || ((uint8_t *)addr >= page + PAGE)) {
		return false;
	}

	resolved++;
	(void)arch_mem_domain_page_remap(&k_mem_domain_default, page, remap_phys,
					 K_MEM_PARTITION_P_RW_U_RW);

	return true;
}

/* what the user thread read before its write */
static ZTEST_BMEM volatile uint8_t user_seen;

static void user_step(void *p1, void *p2, void *p3)
{
	volatile uint8_t *page = p1;
	size_t off = (size_t)p2;
	uint8_t b = (uint8_t)(uintptr_t)p3;

	user_seen = page[0];
	page[off] = b;
}

static K_THREAD_STACK_DEFINE(user_stack, 2048);
static struct k_thread user_thread;

static void user_write(uint8_t *page, size_t off, uint8_t b)
{
	k_thread_create(&user_thread, user_stack, K_THREAD_STACK_SIZEOF(user_stack), user_step,
			page, (void *)off, (void *)(uintptr_t)b, K_PRIO_PREEMPT(0),
			K_USER | K_INHERIT_PERMS, K_NO_WAIT);
	zassert_ok(k_thread_join(&user_thread, K_SECONDS(5)));
}

static struct k_mem_partition part;
static struct k_mem_domain own_domain;
static struct k_mem_partition own_part;

static void own_write(uint8_t *page, size_t off, uint8_t b)
{
	k_thread_create(&user_thread, user_stack, K_THREAD_STACK_SIZEOF(user_stack), user_step,
			page, (void *)off, (void *)(uintptr_t)b, K_PRIO_PREEMPT(0),
			K_USER | K_INHERIT_PERMS, K_FOREVER);
	zassert_ok(k_mem_domain_add_thread(&own_domain, &user_thread));
	k_thread_start(&user_thread);
	zassert_ok(k_thread_join(&user_thread, K_SECONDS(5)));
}

/* a page a domain points at a frame of its own outlives the kernel's mapping of the address */
static void page_remap_own_domain(void)
{
	uint8_t *page = z_mem_virt_reserve(PAGE);

	zassert_not_null(page);
	frame_fill(phys[0], 'K');
	frame_fill(phys[1], 'O');
	frame_fill(phys[2], 'N');
	zassert_ok(arch_mem_map(page, phys[0], PAGE, 0));
	zassert_ok(k_mem_domain_init(&own_domain, 0, NULL));
	/* the thread's report */
	zassert_ok(k_mem_domain_add_partition(&own_domain, &ztest_mem_partition));
	own_part = (struct k_mem_partition){
		.start = (uintptr_t)page,
		.size = PAGE,
		.attr = K_MEM_PARTITION_P_RW_U_RW,
	};
	zassert_ok(k_mem_domain_add_partition(&own_domain, &own_part));
	zassert_ok(arch_mem_domain_page_remap(&own_domain, page, phys[1],
					      K_MEM_PARTITION_P_RW_U_RW));
	own_write(page, 1, 'o');
	zassert_equal(user_seen, 'O');
	/* the kernel unmaps the address: the domain keeps its own frame */
	zassert_ok(arch_mem_unmap(page, PAGE));
	own_write(page, 2, 'p');
	zassert_equal(user_seen, 'O');
	zassert_equal(frame_peek(phys[1], 2), 'p');
	/* the kernel maps another frame at the address: the domain still keeps its own */
	zassert_ok(arch_mem_map(page, phys[2], PAGE, K_MEM_PERM_RW));
	zassert_equal(page[3], 'N');
	own_write(page, 3, 'q');
	zassert_equal(user_seen, 'O');
	zassert_equal(frame_peek(phys[1], 3), 'q');
	zassert_equal(page[3], 'N');
	zassert_ok(k_mem_domain_remove_partition(&own_domain, &own_part));
	zassert_ok(arch_mem_unmap(page, PAGE));
	z_mem_virt_release(page, PAGE);
}

/* a page of a live domain follows the frame it is pointed at; a read-only remap faults */
ZTEST(mem_page_remap, test_arch_mem_domain_page_remap)
{
	uint8_t *page;

	frames_take();
	frame_fill(phys[0], 'A');
	frame_fill(phys[1], 'B');
	frame_fill(phys[2], 'C');

	page = z_mem_virt_reserve(PAGE);
	zassert_not_null(page);
	zassert_ok(arch_mem_map(page, phys[0], PAGE, 0));
	part = (struct k_mem_partition){
		.start = (uintptr_t)page,
		.size = PAGE,
		.attr = K_MEM_PARTITION_P_RW_U_RW,
	};
	zassert_ok(k_mem_domain_add_partition(&k_mem_domain_default, &part));

	/* the partition's frame */
	user_write(page, 1, 'a');
	zassert_equal(user_seen, 'A');
	zassert_equal(frame_peek(phys[0], 1), 'a');

	/* another frame, writable: writes land there, the first frame keeps its contents */
	zassert_ok(arch_mem_domain_page_remap(&k_mem_domain_default, page, phys[1],
					      K_MEM_PARTITION_P_RW_U_RW));
	user_write(page, 2, 'b');
	zassert_equal(user_seen, 'B');
	zassert_equal(frame_peek(phys[1], 2), 'b');
	zassert_equal(frame_peek(phys[0], 2), 'A');
	zassert_equal(frame_peek(phys[0], 1), 'a');

	/*
	 * a third frame, read-only: the write faults, the hook remaps it writable, the write lands
	 */
	zassert_ok(arch_mem_domain_page_remap(&k_mem_domain_default, page, phys[2],
					      K_MEM_PARTITION_P_RO_U_RO));
	resolved = 0;
	remap_phys = phys[2];
	remapped = page;
	user_write(page, 3, 'c');
	remapped = NULL;
	zassert_equal(user_seen, 'C');
	zassert_equal(resolved, 1, "the hook ran %d times", resolved);
	zassert_equal(frame_peek(phys[2], 3), 'c');
	zassert_equal(frame_peek(phys[1], 3), 'B');

	/* writable now: no further fault */
	user_write(page, 4, 'd');
	zassert_equal(resolved, 1, "the hook ran again");
	zassert_equal(frame_peek(phys[2], 4), 'd');

	zassert_ok(k_mem_domain_remove_partition(&k_mem_domain_default, &part));
	zassert_ok(arch_mem_unmap(page, PAGE));
	z_mem_virt_release(page, PAGE);
	page_remap_own_domain();
	frames_drop();
}
#endif /* CONFIG_USERSPACE */

ZTEST_SUITE(mem_page_remap, NULL, NULL, NULL, NULL, NULL);
