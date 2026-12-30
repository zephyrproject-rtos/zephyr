/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Memory mappings of file descriptors and anonymous memory.
 *
 * A mapping owns page-granular storage: anonymously mapped pages when there
 * is an MMU, a block of the kernel heap otherwise. A file-backed mapping is
 * filled from the file when it is created and, when shared and writable,
 * written back on zvfs_msync(), when it is unmapped, and when its owner
 * exits. The mapping holds a reference on the open file object, counted by
 * zvfs_fd_obj_refcount(), so the object outlives its descriptors until the
 * mapping goes. An object that owns its pages (ZFD_IOCTL_MMAP answers with
 * their address) is mapped in place instead, so every mapping of it aliases
 * the same memory.
 *
 * User threads reach a mapping through a memory-domain partition on its
 * pages; the kernel view carries the protection of the pages it owns.
 *
 * A mapping belongs to the thread that created it, or to that thread's
 * process with CONFIG_PROCESS, and is released when the owner exits: in the
 * owner's own context when a process exits, otherwise by the next mapping
 * operation. A process cloned with its address space (CONFIG_PROCESS_VM)
 * gets a copy of each of its parent's mappings that leans on the original
 * for its pages; the last copy to go releases an original its owner has
 * already unmapped.
 *
 * With CONFIG_ZVFS_PAGE_CACHE the mappings of a file share its pages: a
 * page is read once into a frame of its own and mapped into every mapping of
 * it through that mapping's domain. A private mapping maps the file's pages
 * read-only and copies one on the first write to it (z_mem_write_fault());
 * a cloned process shares the pages of its private mappings with its parent
 * the same way, until either side writes. Every mapping keeps its own view
 * of its pages; the root of a range (the mapping that reserved it) also keeps
 * the kernel's mapping of the range on the file's pages, and the kernel fills
 * or zeroes a frame through a one-page window. A page lives while a mapping
 * holds it. An anonymous private mapping starts on one page of zeros and
 * takes a frame for each page as it is written.
 *
 * With CONFIG_ZVFS_MMAP_DIRTY_TRACK the pages of a shared, writable file
 * mapping start write-protected. The first write to a page faults into
 * z_mem_write_fault(), which records the page as modified and makes it
 * writable; zvfs_msync() writes back the modified pages only and protects
 * them again.
 *
 * With CONFIG_MEM_BUS_FAULT_HOOK the pages of a file mapping that lie wholly
 * past the end of the file are inaccessible to user threads, from the
 * mapping's creation and after a truncation; touching one is a bus error,
 * reported through z_mem_bus_fault(). A truncation zeroes the bytes of the
 * mapping that cross the old or the new end of the file.
 */

#include <errno.h>
#include <string.h>

#include <zephyr/internal/syscall_handler.h>
#include <zephyr/kernel.h>
#include <zephyr/kernel/internal/mm.h>
#include <zephyr/kernel/mm.h>
#include <zephyr/kernel/mm/demand_paging.h>
#include <zephyr/sys/dlist.h>
#include <zephyr/sys/elastipool.h>
#include <zephyr/sys/fdtable.h>
#include <zephyr/sys/internal/fdtable_priv.h>
#include <zephyr/sys/math_extras.h>
#include <zephyr/sys/util.h>
#include <zephyr/sys/zvfs.h>

#include <kernel_internal.h>
#include <mmu.h>

#include <kernel_arch_interface.h>

#define MMAP_PAGE       CONFIG_ZVFS_MMAP_PAGE_SIZE
#define MMAP_PROT_MASK  (ZVFS_PROT_READ | ZVFS_PROT_WRITE | ZVFS_PROT_EXEC)
#ifdef CONFIG_ZVFS_MMAP_FIXED
#define MMAP_FLAGS_MASK (ZVFS_MAP_SHARED | ZVFS_MAP_PRIVATE | ZVFS_MAP_ANONYMOUS | ZVFS_MAP_FIXED)
#else
#define MMAP_FLAGS_MASK (ZVFS_MAP_SHARED | ZVFS_MAP_PRIVATE | ZVFS_MAP_ANONYMOUS)
#endif
#define MMAP_MS_MASK    (ZVFS_MS_ASYNC | ZVFS_MS_INVALIDATE | ZVFS_MS_SYNC)

#ifdef CONFIG_ZVFS_PAGE_CACHE
struct pc_file;
struct pc_page;
#endif

struct zvfs_mapping {
	sys_dnode_t node;
	/* page-aligned base and page-rounded length of the mapped range */
	uint8_t *addr;
	size_t len;
	/* file offset of the first page */
	size_t off;
	/* storage the mapping owns; NULL when the file object owns the pages */
	void *mem;
	size_t mem_size;
	/* the open file object, referenced until release; NULL for anonymous mappings */
	void *obj;
	const struct fd_op_vtable *vtable;
	/* whose exit releases the mapping; NULL once it is gone */
#ifdef CONFIG_PROCESS
	struct k_process *owner;
#else
	k_tid_t owner;
#endif
	/* the owner exited: released by the next mapping operation */
	bool orphan;
	/*
	 * the mapping whose storage this one leans on: a forked copy's or a split piece's original
	 */
	struct zvfs_mapping *origin;
	/* forked copies and split pieces leaning on this mapping's storage */
	int refs;
	/* the remainder of a partially unmapped mapping: its own range, the original's storage */
	bool piece;
#ifdef CONFIG_USERSPACE
	struct k_mem_domain *domain;
	struct k_mem_partition part;
	bool granted;
#endif
	/* a shared file mapping that has been writable: written back on release */
	bool dirty;
#ifdef CONFIG_ZVFS_MMAP_DIRTY_TRACK
	/* one bit per modified page; NULL when the whole mapping is written back */
	unsigned long *dirty_map;
#endif
	/* the file was opened for writing */
	bool writable;
#ifdef CONFIG_MEM_BUS_FAULT_HOOK
	/* the file's size as last seen; SIZE_MAX when unknown */
	size_t eof;
#endif
#ifdef CONFIG_ZVFS_PAGE_CACHE
	/* the file whose pages the mapping shares */
	struct pc_file *pc;
	/* the page each page of the mapping is on: the file's, or a copy of its own */
	struct pc_page **pages;
	/* a root: the file pages the kernel's mapping of the range points at */
	struct pc_page **kview;
#endif
#ifdef CONFIG_ZVFS_MMAP_PLACED
	/* the range is the caller's reservation: not released with the mapping */
	bool placed;
#endif
	uint8_t prot;
	uint8_t flags;
};

static struct zvfs_mapping mapping_storage[CONFIG_ZVFS_MMAP_MAX];
SYS_ELASTIPOOL_DEFINE_ADVANCED(mapping_pool, sizeof(struct zvfs_mapping),
			       __alignof(struct zvfs_mapping), CONFIG_ZVFS_MMAP_MAX,
			       CONFIG_ZVFS_MMAP_MAX, NULL, mapping_storage, static);

/* serializes mapping operations, including the file I/O they perform */
static K_MUTEX_DEFINE(mmap_lock);
/*
 * Guards the list: the exit paths read it under this lock alone, so only a
 * holder of mmap_lock may add or remove records, and does so under both.
 */
static struct k_spinlock list_lock;
static sys_dlist_t mappings = SYS_DLIST_STATIC_INIT(&mappings);

#ifdef CONFIG_PROCESS
static inline struct k_process *owner_self(void)
{
	return k_current_get()->process;
}
#else
static inline k_tid_t owner_self(void)
{
	return k_current_get();
}
#endif /* CONFIG_PROCESS */

/* an operation reaches the caller's own mappings only; a root parked for its pieces is nobody's */
static inline bool mapping_mine(const struct zvfs_mapping *m)
{
	if (m->owner == NULL) {
		return false;
	}
	return !IS_ENABLED(CONFIG_PROCESS) || (m->owner == owner_self());
}

/* the mapping that holds the pages: a forked copy's original, else itself */
static inline struct zvfs_mapping *mapping_root(struct zvfs_mapping *m)
{
	return (m->origin != NULL) ? m->origin : m;
}

#ifdef CONFIG_ZVFS_PAGE_CACHE
/* a file with mapped pages: by device and serial number, by object when it has none */
struct pc_file {
	sys_dnode_t node;
	uint32_t dev;
	uint64_t ino;
	const void *obj;
	sys_dlist_t pages;
	/* mappings of the file */
	int refs;
	/* unlinked or renamed: no new mapping joins */
	bool stale;
	/* pages kept past their last mapping, and the file as it was when its pages were read */
	size_t retained;
	off_t size;
	struct timespec mtime;
	/* its file system lends its own pages: mapped in place, never read or written back */
	bool lends;
};

/* a page frame: a page of a file, or the copy a mapping took of one */
struct pc_page {
	sys_dnode_t node;
	struct pc_file *file;
	size_t index;
	struct k_mem_page_frame *pf;
	/* mapping pages and kernel views on it */
	int refs;
	/* a file page written through a shared mapping, not yet written back */
	bool dirty;
	/* the file system's own page: the frame is not the cache's */
	bool lent;
};

static sys_dlist_t pc_files = SYS_DLIST_STATIC_INIT(&pc_files);
/* files without a mapping whose pages are kept, the one released longest ago first */
static sys_dlist_t pc_retained = SYS_DLIST_STATIC_INIT(&pc_retained);
/* one page of kernel address space, mapped onto a frame to fill or zero it; mmap_lock held */
static uint8_t *pc_window;
/* a write whose copy ran out of frames: a bus error to z_mem_bus_fault() */
static uintptr_t cow_failed;
/* the page every page of an anonymous private mapping starts on; the kernel's frame, never freed */
static uint8_t pc_zero_mem[MMAP_PAGE] __aligned(MMAP_PAGE);
static struct pc_page pc_zero = {
	.refs = 1,
};

static void pc_kernel_prot(struct zvfs_mapping *m, int prot);
static int pc_page_apply(struct zvfs_mapping *m, size_t idx);
#if defined(CONFIG_USERSPACE) || defined(CONFIG_MEM_BUS_FAULT_HOOK)
static int pc_pages_apply(struct zvfs_mapping *m);
#endif

static inline bool mapping_cached(const struct zvfs_mapping *m)
{
	return m->pages != NULL;
}

static inline bool mapping_private(const struct zvfs_mapping *m)
{
	return (m->flags & ZVFS_MAP_PRIVATE) != 0;
}

static inline uintptr_t pc_page_phys(const struct pc_page *pg)
{
	if (pg == &pc_zero) {
		return k_mem_phys_addr(pc_zero_mem);
	}

	return k_mem_page_frame_to_phys(pg->pf);
}

/* a copy one mapping alone holds: written in place */
static inline bool pc_page_exclusive(const struct pc_page *pg)
{
	return (pg != &pc_zero) && (pg->file == NULL) && (pg->refs == 1);
}

static void pc_frame_free(struct k_mem_page_frame *pf)
{
	sys_sflist_t frames;

	sys_sflist_init(&frames);
	sys_sfnode_init(&pf->node, 0);
	sys_sflist_append(&frames, &pf->node);
	z_mem_frames_free(&frames);
}

/* whether the pages of @a f may outlive its mappings: a file known by serial number, still named */
static inline bool pc_retains(const struct pc_file *f)
{
	return IS_ENABLED(CONFIG_ZVFS_PAGE_CACHE_RETAIN) && (f->ino != 0) && !f->stale && !f->lends;
}

/* the kept pages of @a f, which has no mapping, and the file; list_lock held */
static void pc_file_drop(struct pc_file *f)
{
	struct pc_page *pg;
	struct pc_page *next;

	SYS_DLIST_FOR_EACH_CONTAINER_SAFE(&f->pages, pg, next, node) {
		sys_dlist_remove(&pg->node);
		if (!pg->lent) {
			pc_frame_free(pg->pf);
		}
		k_free(pg);
	}
	sys_dlist_remove(&f->node);
	k_free(f);
}

/* kept pages, the file released longest ago first, until @a frames are free; list_lock held */
static size_t pc_reclaim(size_t frames)
{
	size_t freed = 0;

	while ((freed < frames) && !sys_dlist_is_empty(&pc_retained)) {
		struct pc_file *f = CONTAINER_OF(sys_dlist_peek_head(&pc_retained), struct pc_file,
						 node);

		freed += f->retained;
		pc_file_drop(f);
	}

	return freed;
}

/* kept pages go while free frames are short of the reserve; list_lock held */
static void pc_retain_trim(void)
{
	while (!sys_dlist_is_empty(&pc_retained) &&
	       (k_mem_free_get() < (size_t)CONFIG_ZVFS_PAGE_CACHE_RESERVE_PAGES * MMAP_PAGE)) {
		pc_file_drop(CONTAINER_OF(sys_dlist_peek_head(&pc_retained), struct pc_file, node));
	}
}

/* @a count frames, kept pages given up for them when there are none; list_lock held */
static int pc_frames_alloc(sys_sflist_t *frames, size_t count)
{
	int ret = z_mem_frames_alloc(frames, count);

	if ((ret != 0) && (pc_reclaim(count) > 0)) {
		ret = z_mem_frames_alloc(frames, count);
	}

	return ret;
}

static struct k_mem_page_frame *pc_frame_alloc(void)
{
	sys_sflist_t frames;
	int ret;

	sys_sflist_init(&frames);
	K_SPINLOCK(&list_lock) {
		ret = pc_frames_alloc(&frames, 1);
	}
	if (ret != 0) {
		return NULL;
	}

	return CONTAINER_OF(sys_sflist_get(&frames), struct k_mem_page_frame, node);
}

/*
 * one reference less; the page goes with the last, or is kept for the file's next mapping.
 * list_lock held
 */
static void pc_page_put(struct pc_page *pg)
{
	pg->refs--;
	if ((pg->refs > 0) || (pg == &pc_zero)) {
		return;
	}
	if ((pg->file != NULL) && pc_retains(pg->file) && !pg->dirty) {
		pg->file->retained++;
		pc_retain_trim();
		return;
	}
	if (pg->file != NULL) {
		sys_dlist_remove(&pg->node);
	}
	if (!pg->lent) {
		pc_frame_free(pg->pf);
	}
	k_free(pg);
}

static int pc_window_map(uintptr_t phys)
{
	if (pc_window == NULL) {
		pc_window = z_mem_virt_reserve(MMAP_PAGE);
		if (pc_window == NULL) {
			return -ENOMEM;
		}
	}

	return arch_mem_map(pc_window, phys, MMAP_PAGE, K_MEM_PERM_RW);
}

static void pc_window_unmap(void)
{
	(void)arch_mem_unmap(pc_window, MMAP_PAGE);
}

/* the size of the file behind @a m, SIZE_MAX when it does not say */
static size_t pc_file_size(const struct zvfs_mapping *m)
{
	struct zvfs_stat st;

	if ((zvfs_fdtable_call_ioctl(m->vtable, m->obj, ZFD_IOCTL_STAT, &st) != 0) ||
	    (st.size < 0)) {
		return SIZE_MAX;
	}

	return (size_t)st.size;
}

/*
 * Read the file's page onto @a pg through @a m; bytes past the end of the
 * file, @a size, read as zero, and a page wholly past it is not read at all.
 */
static int pc_page_read(const struct zvfs_mapping *m, struct pc_page *pg, size_t size)
{
	size_t pos = 0;
	int ret = 0;

	if (pc_window_map(pc_page_phys(pg)) != 0) {
		errno = ENOMEM;
		return -1;
	}
	while ((pg->index * MMAP_PAGE < size) && (pos < MMAP_PAGE)) {
		ssize_t n = m->vtable->read_offs(m->obj, pc_window + pos, MMAP_PAGE - pos,
						 pg->index * MMAP_PAGE + pos);

		if (n < 0) {
			ret = -1;
			break;
		}
		if (n == 0) {
			break;
		}
		pos += n;
	}
	if ((ret == 0) && (pos < MMAP_PAGE)) {
		memset(pc_window + pos, 0, MMAP_PAGE - pos);
	}
	pc_window_unmap();

	return ret;
}

#ifdef CONFIG_MEM_BUS_FAULT_HOOK
/* zero [from, to) of the page */
static void pc_page_zero(struct pc_page *pg, size_t from, size_t to)
{
	if (pc_window_map(pc_page_phys(pg)) == 0) {
		memset(pc_window + from, 0, to - from);
		pc_window_unmap();
	}
}
#endif /* CONFIG_MEM_BUS_FAULT_HOOK */

static bool pc_file_is(const struct pc_file *f, const struct zvfs_stat *st, const void *obj)
{
	if (f->stale) {
		return false;
	}
	if ((st != NULL) && (st->ino != 0) && (f->ino != 0)) {
		return (f->dev == st->dev) && (f->ino == st->ino);
	}

	return f->obj == obj;
}

#ifdef CONFIG_FILE_SYSTEM_PAGE_LENDING
/* whether the file system behind @a m lends its own pages */
static bool pc_file_lends(const struct zvfs_mapping *m)
{
	void *page;

	if (zvfs_fdtable_call_ioctl(m->vtable, m->obj, ZFD_IOCTL_PAGE, (off_t)0, 0, &page) == 0) {
		return true;
	}

	/* a hole, or an empty file */
	return (errno == ENOENT) || (errno == ENXIO);
}

/* the file system's own page for @a pg, a hole filled first */
static int pc_page_lend(const struct zvfs_mapping *m, struct pc_page *pg)
{
	void *page;
	uintptr_t phys;

	if ((zvfs_fdtable_call_ioctl(m->vtable, m->obj, ZFD_IOCTL_PAGE,
				     (off_t)(pg->index * MMAP_PAGE), 1, &page) != 0) ||
	    (arch_page_phys_get(page, &phys) != 0)) {
		return -1;
	}
	pg->pf = k_mem_phys_to_page_frame(phys);
	pg->lent = true;

	return 0;
}
#else
static inline bool pc_file_lends(const struct zvfs_mapping *m)
{
	ARG_UNUSED(m);

	return false;
}

static inline int pc_page_lend(const struct zvfs_mapping *m, struct pc_page *pg)
{
	ARG_UNUSED(m);
	ARG_UNUSED(pg);

	return -1;
}
#endif /* CONFIG_FILE_SYSTEM_PAGE_LENDING */

/* the file behind @a m, joined or created; mmap_lock held */
static struct pc_file *pc_file_get(const struct zvfs_mapping *m)
{
	struct zvfs_stat st;
	struct pc_file *f;
	struct pc_file *found = NULL;
	bool known = zvfs_fdtable_call_ioctl(m->vtable, m->obj, ZFD_IOCTL_STAT, &st) == 0;

	K_SPINLOCK(&list_lock) {
		SYS_DLIST_FOR_EACH_CONTAINER(&pc_files, f, node) {
			if (pc_file_is(f, known ? &st : NULL, m->obj)) {
				f->refs++;
				found = f;
				break;
			}
		}
		if ((found == NULL) && known) {
			SYS_DLIST_FOR_EACH_CONTAINER(&pc_retained, f, node) {
				if ((f->dev == st.dev) && (f->ino == st.ino)) {
					/*
					 * kept pages are the file's as long as the file is as it
					 * was
					 */
					if ((f->size == st.size) &&
					    (f->mtime.tv_sec == st.mtime.tv_sec) &&
					    (f->mtime.tv_nsec == st.mtime.tv_nsec)) {
						sys_dlist_remove(&f->node);
						sys_dlist_append(&pc_files, &f->node);
						f->refs = 1;
						found = f;
					} else {
						pc_file_drop(f);
					}
					break;
				}
			}
		}
	}
	if (found != NULL) {
		return found;
	}

	f = k_calloc(1, sizeof(*f));
	if (f == NULL) {
		return NULL;
	}
	f->dev = known ? st.dev : 0;
	f->ino = known ? st.ino : 0;
	f->size = known ? st.size : 0;
	f->mtime = known ? st.mtime : (struct timespec){0};
	f->obj = m->obj;
	/* found again by device and serial number when the file is cut */
	f->lends = known && pc_file_lends(m);
	sys_dlist_init(&f->pages);
	f->refs = 1;
	K_SPINLOCK(&list_lock) {
		sys_dlist_append(&pc_files, &f->node);
	}

	return f;
}

/* one mapping less of the file behind @a m; with the last, the file goes or its pages are kept */
static void pc_file_put(struct zvfs_mapping *m)
{
	struct pc_file *f = m->pc;
	bool last = false;

	m->pc = NULL;
	K_SPINLOCK(&list_lock) {
		f->refs--;
		if (f->refs > 0) {
			K_SPINLOCK_BREAK;
		}
		if (f->retained > 0) {
			/*
			 * found again by device and serial number, as long as the file is as it was
			 * read
			 */
			sys_dlist_remove(&f->node);
			sys_dlist_append(&pc_retained, &f->node);
		} else {
			sys_dlist_remove(&f->node);
			last = true;
		}
	}
	if (last) {
		k_free(f);
	}
}

/* the file's page @a index: present, or read now through @a m; mmap_lock held */
static struct pc_page *pc_page_get(const struct zvfs_mapping *m, struct pc_file *f, size_t index,
				   size_t size)
{
	struct pc_page *pg;
	struct pc_page *found = NULL;

	K_SPINLOCK(&list_lock) {
		SYS_DLIST_FOR_EACH_CONTAINER(&f->pages, pg, node) {
			if (pg->index == index) {
				if (pg->refs == 0) {
					/* kept past the last mapping: a mapping's again */
					f->retained--;
				}
				pg->refs++;
				found = pg;
				break;
			}
		}
	}
	if (found != NULL) {
		return found;
	}

	pg = k_calloc(1, sizeof(*pg));
	if (pg == NULL) {
		errno = ENOMEM;
		return NULL;
	}
	pg->file = f;
	pg->index = index;
	pg->refs = 1;
	/* within the file, the file system's own page where it lends one; else a copy */
	if (f->lends && (index * MMAP_PAGE < size) && (pc_page_lend(m, pg) == 0)) {
		K_SPINLOCK(&list_lock) {
			sys_dlist_append(&f->pages, &pg->node);
		}

		return pg;
	}
	pg->pf = pc_frame_alloc();
	if (pg->pf == NULL) {
		k_free(pg);
		errno = ENOMEM;
		return NULL;
	}
	if (pc_page_read(m, pg, size) < 0) {
		pc_frame_free(pg->pf);
		k_free(pg);
		return NULL;
	}
	K_SPINLOCK(&list_lock) {
		sys_dlist_append(&f->pages, &pg->node);
	}

	return pg;
}

/* release the mapping's own references on its pages */
static void pc_pages_put(struct zvfs_mapping *m)
{
	size_t n = m->len / MMAP_PAGE;

	K_SPINLOCK(&list_lock) {
		for (size_t i = 0; i < n; i++) {
			if (m->pages[i] != NULL) {
				pc_page_put(m->pages[i]);
				m->pages[i] = NULL;
			}
		}
	}
	k_free(m->pages);
	m->pages = NULL;
}

/* pages [from, to) of @a m, referenced once more, in @a pages; list_lock held */
static void pc_pages_dup(struct zvfs_mapping *m, size_t from, size_t to, struct pc_page **pages)
{
	for (size_t i = from; i < to; i++) {
		pages[i - from] = m->pages[i];
		m->pages[i]->refs++;
	}
}

/* the kernel's mapping of [start, end) of a root's range, and its hold on the file's pages */
static void pc_kview_drop(struct zvfs_mapping *root, uint8_t *start, uint8_t *end)
{
	(void)arch_mem_unmap(start, end - start);
	K_SPINLOCK(&list_lock) {
		for (uint8_t *page = start; page < end; page += MMAP_PAGE) {
			size_t i = (page - (uint8_t *)root->mem) / MMAP_PAGE;

			if (root->kview[i] != NULL) {
				pc_page_put(root->kview[i]);
				root->kview[i] = NULL;
			}
		}
	}
}

/* a root's kernel mapping of its range, the file pages it points at, the range and the file */
static void pc_storage_free(struct zvfs_mapping *m)
{
	if (m->pages != NULL) {
		pc_pages_put(m);
	}
	if (m->kview != NULL) {
		if (m->mem != NULL) {
			pc_kview_drop(m, m->mem, (uint8_t *)m->mem + m->mem_size);
		}
		k_free(m->kview);
		m->kview = NULL;
	}
	if (m->mem != NULL) {
#ifdef CONFIG_ZVFS_MMAP_PLACED
		if (!m->placed) {
			z_mem_virt_release(m->mem, m->mem_size);
		}
#else
		z_mem_virt_release(m->mem, m->mem_size);
#endif
		m->mem = NULL;
	}
	if (m->pc != NULL) {
		pc_file_put(m);
	}
}

/* the kernel's view of @a run pages of @a m from page @a idx, on the frames from @a phys */
static int pc_kview_map(struct zvfs_mapping *m, size_t idx, uintptr_t phys, size_t run, bool anon)
{
	/* the page of zeros is never written: copied first */
	if (arch_mem_map(m->addr + idx * MMAP_PAGE, phys, run * MMAP_PAGE,
			 anon ? 0 : K_MEM_PERM_RW) != 0) {
		errno = ENOMEM;
		return -1;
	}

	return 0;
}

/*
 * The range, the kernel's mapping of it on the file's pages (or the page of
 * zeros of an anonymous mapping), and the mapping's own view of them. Returns
 * -1 with errno set.
 */
static int pc_storage_alloc(struct zvfs_mapping *m)
{
	const bool anon = m->obj == NULL;
	uintptr_t run_phys = 0;
	size_t run = 0;
	size_t n = m->len / MMAP_PAGE;
	size_t first = m->off / MMAP_PAGE;
	size_t size = anon ? 0 : pc_file_size(m);

	errno = ENOMEM;
	m->pages = k_calloc(n, sizeof(*m->pages));
	m->kview = k_calloc(n, sizeof(*m->kview));
	if ((m->pages == NULL) || (m->kview == NULL)) {
		goto fail;
	}
	if (!anon) {
		m->pc = pc_file_get(m);
		if (m->pc == NULL) {
			goto fail;
		}
	}
	if (IS_ENABLED(CONFIG_ZVFS_MMAP_PLACED) && (m->addr != NULL)) {
		/* placed: the range is the caller's */
		m->mem = m->addr;
	} else {
		m->mem = z_mem_virt_reserve(m->len);
		if (m->mem == NULL) {
			goto fail;
		}
		m->addr = m->mem;
	}
	m->mem_size = m->len;
	for (size_t i = 0; i < n; i++) {
		struct pc_page *pg = &pc_zero;

		if (!anon) {
			pg = pc_page_get(m, m->pc, first + i, size);
			if (pg == NULL) {
				goto fail;
			}
			K_SPINLOCK(&list_lock) {
				pg->refs++;
			}
		} else {
			K_SPINLOCK(&list_lock) {
				pg->refs += 2;
			}
		}
		m->pages[i] = pg;
		m->kview[i] = pg;
		/* a run of contiguous frames is mapped at once */
		if ((run != 0U) && (pc_page_phys(pg) != run_phys + run * MMAP_PAGE)) {
			if (pc_kview_map(m, i - run, run_phys, run, anon) != 0) {
				goto fail;
			}
			run = 0;
		}
		if (run == 0U) {
			run_phys = pc_page_phys(pg);
		}
		run++;
	}
	if ((run != 0U) && (pc_kview_map(m, n - run, run_phys, run, anon) != 0)) {
		goto fail;
	}

	return 0;

fail:
	pc_storage_free(m);
	m->addr = NULL;

	return -1;
}

#ifdef CONFIG_FILE_SYSTEM_PAGE_LENDING
/* a page of zeros of the cache's own for page @a index of @a f, or the kernel's */
static struct pc_page *pc_page_zeroed(struct pc_file *f, size_t index)
{
	struct pc_page *pg = k_calloc(1, sizeof(*pg));

	if (pg != NULL) {
		pg->pf = pc_frame_alloc();
	}
	if ((pg == NULL) || (pg->pf == NULL) || (pc_window_map(pc_page_phys(pg)) != 0)) {
		if ((pg != NULL) && (pg->pf != NULL)) {
			pc_frame_free(pg->pf);
		}
		k_free(pg);
		return &pc_zero;
	}
	memset(pc_window, 0, MMAP_PAGE);
	pc_window_unmap();
	pg->file = f;
	pg->index = index;
	K_SPINLOCK(&list_lock) {
		sys_dlist_append(&f->pages, &pg->node);
	}

	return pg;
}

/* every view of the lent page @a old, in every mapping of its file, onto @a new; list_lock held */
static void pc_page_replace(struct pc_page *old, struct pc_page *new)
{
	struct zvfs_mapping *r;

	SYS_DLIST_FOR_EACH_CONTAINER(&mappings, r, node) {
		size_t first = r->off / MMAP_PAGE;

		if (!mapping_cached(r) || (r->pc != old->file)) {
			continue;
		}
		if ((r->kview != NULL) && (r->mem != NULL)) {
			for (size_t j = 0; j < r->mem_size / MMAP_PAGE; j++) {
				uint8_t *page = (uint8_t *)r->mem + j * MMAP_PAGE;

				if (r->kview[j] != old) {
					continue;
				}
				(void)arch_mem_unmap(page, MMAP_PAGE);
				(void)arch_mem_map(page, pc_page_phys(new), MMAP_PAGE,
						   (new == &pc_zero) ? 0 : K_MEM_PERM_RW);
				r->kview[j] = new;
				new->refs++;
				pc_page_put(old);
			}
		}
		if ((old->index >= first) && (old->index < first + r->len / MMAP_PAGE) &&
		    (r->pages[old->index - first] == old)) {
			r->pages[old->index - first] = new;
			new->refs++;
			(void)pc_page_apply(r, old->index - first);
			pc_page_put(old);
		}
	}
}

void z_zvfs_mmap_truncate_begin(uint32_t dev, uint64_t ino, size_t size)
{
	/* pages wholly past the new end */
	size_t first = DIV_ROUND_UP(size, MMAP_PAGE);
	struct pc_file *f = NULL;
	struct pc_file *it;
	struct pc_page *pg;
	struct pc_page *next;

	(void)k_mutex_lock(&mmap_lock, K_FOREVER);
	if (ino == 0) {
		return;
	}
	K_SPINLOCK(&list_lock) {
		SYS_DLIST_FOR_EACH_CONTAINER(&pc_files, it, node) {
			if (it->lends && (it->dev == dev) && (it->ino == ino)) {
				f = it;
				break;
			}
		}
	}
	if (f == NULL) {
		return;
	}
	SYS_DLIST_FOR_EACH_CONTAINER_SAFE(&f->pages, pg, next, node) {
		struct pc_page *zero;

		if (!pg->lent || (pg->index < first)) {
			continue;
		}
		/* the mappings keep a page there, past the end of the file */
		zero = pc_page_zeroed(f, pg->index);
		K_SPINLOCK(&list_lock) {
			pc_page_replace(pg, zero);
		}
	}
}

void z_zvfs_mmap_truncate_end(void)
{
	k_mutex_unlock(&mmap_lock);
}
#endif /* CONFIG_FILE_SYSTEM_PAGE_LENDING */

void z_zvfs_mmap_unlinked(uint32_t dev, uint64_t ino)
{
	struct pc_file *f;

	if (ino == 0) {
		return;
	}
	K_SPINLOCK(&list_lock) {
		SYS_DLIST_FOR_EACH_CONTAINER(&pc_files, f, node) {
			if ((f->dev == dev) && (f->ino == ino)) {
				f->stale = true;
			}
		}
		SYS_DLIST_FOR_EACH_CONTAINER(&pc_retained, f, node) {
			if ((f->dev == dev) && (f->ino == ino)) {
				/* kept for a name that is gone */
				pc_file_drop(f);
				break;
			}
		}
	}
}

#ifdef CONFIG_ZVFS_PAGE_CACHE_RETAIN
void z_zvfs_mmap_written(uint32_t dev, uint64_t ino)
{
	struct pc_file *f;

	if (ino == 0) {
		return;
	}
	K_SPINLOCK(&list_lock) {
		SYS_DLIST_FOR_EACH_CONTAINER(&pc_retained, f, node) {
			if ((f->dev == dev) && (f->ino == ino)) {
				/* kept for a file that is being changed */
				pc_file_drop(f);
				break;
			}
		}
	}
}
#endif /* CONFIG_ZVFS_PAGE_CACHE_RETAIN */
#else
static inline bool mapping_cached(const struct zvfs_mapping *m)
{
	ARG_UNUSED(m);

	return false;
}
#endif /* CONFIG_ZVFS_PAGE_CACHE */

#ifdef CONFIG_MEM_BUS_FAULT_HOOK
/* the page lies wholly past the end of the mapped file */
static bool page_past_eof(struct zvfs_mapping *m, size_t idx)
{
	const struct zvfs_mapping *r = mapping_root(m);

	if ((r->obj == NULL) || (r->mem == NULL) || (r->eof > SIZE_MAX - MMAP_PAGE)) {
		return false;
	}

	return m->off + idx * MMAP_PAGE >= ROUND_UP(r->eof, MMAP_PAGE);
}
#endif /* CONFIG_MEM_BUS_FAULT_HOOK */

static inline bool page_aligned(uintptr_t v)
{
	return (v & (MMAP_PAGE - 1)) == 0;
}

static bool range_end(uintptr_t start, size_t len, uintptr_t *end)
{
	size_t rounded;

	if (size_add_overflow(len, MMAP_PAGE - 1, &rounded)) {
		return false;
	}
	rounded &= ~(size_t)(MMAP_PAGE - 1);

	if (rounded > UINTPTR_MAX - start) {
		return false;
	}
	*end = start + rounded;

	return true;
}

static bool valid_prot(int prot)
{
	return (prot & ~MMAP_PROT_MASK) == 0;
}

static bool supported_prot(int prot)
{
	/* writable and executable pages are never granted */
	return (prot & (ZVFS_PROT_WRITE | ZVFS_PROT_EXEC)) != (ZVFS_PROT_WRITE | ZVFS_PROT_EXEC);
}

#ifdef CONFIG_MMU
static uint32_t prot_to_kernel_flags(int prot)
{
	uint32_t flags = 0;

	if ((prot & ZVFS_PROT_WRITE) != 0) {
		flags |= K_MEM_PERM_RW;
	}
	if ((prot & ZVFS_PROT_EXEC) != 0) {
		flags |= K_MEM_PERM_EXEC;
	}

	return flags;
}
#endif /* CONFIG_MMU */

/* protection of the pages the mapping owns, in the kernel's view */
static void mapping_kernel_prot(struct zvfs_mapping *m, int prot)
{
#ifdef CONFIG_MMU
#ifdef CONFIG_ZVFS_PAGE_CACHE
	if (mapping_cached(m)) {
		pc_kernel_prot(m, prot);
		return;
	}
#endif
	if (mapping_root(m)->mem != NULL) {
		(void)k_mem_update_flags(m->addr, m->len, prot_to_kernel_flags(prot));
	}
#else
	ARG_UNUSED(m);
	ARG_UNUSED(prot);
#endif /* CONFIG_MMU */
}

#ifdef CONFIG_USERSPACE
static k_mem_partition_attr_t prot_to_attr(int prot)
{
	if ((prot & ZVFS_PROT_WRITE) != 0) {
		return K_MEM_PARTITION_P_RW_U_RW;
	}
#ifdef K_MEM_PARTITION_P_RX_U_RX
	if ((prot & ZVFS_PROT_EXEC) != 0) {
		return K_MEM_PARTITION_P_RX_U_RX;
	}
#endif
	return K_MEM_PARTITION_P_RO_U_RO;
}

static struct k_mem_domain *caller_domain(void)
{
	if (!k_is_in_user_syscall()) {
		return NULL;
	}

	return k_current_get()->mem_domain_info.mem_domain;
}

/* a domain programmed at context switch would not cover the caller until it is switched */
static void domain_apply_current(struct k_mem_domain *domain)
{
#ifdef CONFIG_ARCH_MEM_DOMAIN_APPLY_CURRENT
	if (k_current_get()->mem_domain_info.mem_domain == domain) {
		arch_mem_domain_apply_current();
	}
#else
	ARG_UNUSED(domain);
#endif
}

/*
 * Mappings of an object mapped in place share its address, and a domain holds
 * one partition per range: the first such mapping in a domain owns the
 * partition, later ones lean on it, and the owner hands it on when it goes.
 */
static struct zvfs_mapping *alias_in_domain(const struct zvfs_mapping *m, bool granted)
{
	struct zvfs_mapping *other;
	struct zvfs_mapping *found = NULL;

	K_SPINLOCK(&list_lock) {
		SYS_DLIST_FOR_EACH_CONTAINER(&mappings, other, node) {
			if ((other != m) && (other->owner != NULL) &&
			    (other->domain == m->domain) && (other->addr == m->addr) &&
			    (other->len == m->len) && (other->granted == granted)) {
				found = other;
				break;
			}
		}
	}

	return found;
}

static int mapping_user_grant(struct zvfs_mapping *m, int prot)
{
	int ret;

	if ((m->domain == NULL) || (prot == ZVFS_PROT_NONE)) {
		return 0;
	}

#ifdef CONFIG_ZVFS_PAGE_CACHE
	/* the shared pages of a private mapping are written only once copied */
	if (mapping_cached(m) && mapping_private(m)) {
		prot &= ~ZVFS_PROT_WRITE;
	}
#endif
	m->part = (struct k_mem_partition){
		.start = (uintptr_t)m->addr,
		/* a memory-protection region covers the whole (power-of-two) storage */
		.size = ((m->mem != NULL) && !IS_ENABLED(CONFIG_MMU)) ? m->mem_size : m->len,
		.attr = prot_to_attr(prot),
	};
	if ((m->mem == NULL) && (alias_in_domain(m, true) != NULL)) {
		/* an alias already holds the partition on these pages */
		return 0;
	}
	ret = k_mem_domain_add_partition(m->domain, &m->part);
	if (ret != 0) {
		return ret;
	}
	m->granted = true;
#ifdef CONFIG_ZVFS_PAGE_CACHE
	if (mapping_cached(m)) {
		/* the partition took the kernel's view; the mapping's own differs page by page */
		K_SPINLOCK(&list_lock) {
			(void)pc_pages_apply(m);
		}
		domain_apply_current(m->domain);

		return 0;
	}
#endif /* CONFIG_ZVFS_PAGE_CACHE */
#ifdef CONFIG_MEM_BUS_FAULT_HOOK
	for (size_t idx = 0; idx < m->len / MMAP_PAGE; idx++) {
		if (page_past_eof(m, idx)) {
			(void)arch_mem_domain_page_attr_set(m->domain, m->addr + idx * MMAP_PAGE,
							    MMAP_PAGE, K_MEM_PARTITION_P_RW_U_NA);
		}
	}
#endif /* CONFIG_MEM_BUS_FAULT_HOOK */
	domain_apply_current(m->domain);

	return 0;
}

static void mapping_user_revoke(struct zvfs_mapping *m)
{
	struct zvfs_mapping *heir;

	if (!m->granted) {
		return;
	}
	m->granted = false;

	heir = (m->mem == NULL) ? alias_in_domain(m, false) : NULL;
	if (heir != NULL) {
		/* the partition stays for the alias, which now owns it */
		heir->part = m->part;
		heir->granted = true;
		return;
	}

	(void)k_mem_domain_remove_partition(m->domain, &m->part);
	domain_apply_current(m->domain);
}
#else
static inline int mapping_user_grant(struct zvfs_mapping *m, int prot)
{
	ARG_UNUSED(m);
	ARG_UNUSED(prot);

	return 0;
}

static inline void mapping_user_revoke(struct zvfs_mapping *m)
{
	ARG_UNUSED(m);
}
#endif /* CONFIG_USERSPACE */

static inline bool mapping_granted(const struct zvfs_mapping *m)
{
#ifdef CONFIG_USERSPACE
	return m->granted;
#else
	ARG_UNUSED(m);
	return false;
#endif
}

#ifdef CONFIG_ZVFS_MMAP_DIRTY_TRACK
static inline bool mapping_tracked(const struct zvfs_mapping *m)
{
	return m->dirty_map != NULL;
}

/* the protection the pages carry: tracked pages start write-protected */
static inline int mapping_page_prot(const struct zvfs_mapping *m, int prot)
{
	return mapping_tracked(m) ? (prot & ~ZVFS_PROT_WRITE) : prot;
}

static void mapping_track_init(struct zvfs_mapping *m)
{
	if (m->dirty && (m->mem != NULL) && !mapping_cached(m)) {
		/* without a map the whole mapping is written back */
		m->dirty_map = k_calloc(DIV_ROUND_UP(m->len / MMAP_PAGE, BITS_PER_LONG),
					sizeof(unsigned long));
	}
}

static void mapping_track_free(struct zvfs_mapping *m)
{
	k_free(m->dirty_map);
	m->dirty_map = NULL;
}

static inline bool page_dirty(const struct zvfs_mapping *m, size_t idx)
{
	return (m->dirty_map[idx / BITS_PER_LONG] & BIT(idx % BITS_PER_LONG)) != 0;
}

static inline void page_dirty_set(struct zvfs_mapping *m, size_t idx, bool dirty)
{
	if (dirty) {
		m->dirty_map[idx / BITS_PER_LONG] |= BIT(idx % BITS_PER_LONG);
	} else {
		m->dirty_map[idx / BITS_PER_LONG] &= ~BIT(idx % BITS_PER_LONG);
	}
}

#ifdef CONFIG_USERSPACE
/* the user view of a page: none at all past the end of the file */
static k_mem_partition_attr_t page_attr(struct zvfs_mapping *m, size_t idx, int prot)
{
#ifdef CONFIG_MEM_BUS_FAULT_HOOK
	if (page_past_eof(m, idx)) {
		return K_MEM_PARTITION_P_RW_U_NA;
	}
#else
	ARG_UNUSED(m);
	ARG_UNUSED(idx);
#endif /* CONFIG_MEM_BUS_FAULT_HOOK */

	return prot_to_attr(prot);
}
#endif /* CONFIG_USERSPACE */

#ifdef CONFIG_ZVFS_PAGE_CACHE
/* the protection one page of the mapping carries */
static int pc_page_prot(const struct zvfs_mapping *m, size_t idx)
{
	const struct pc_page *pg = m->pages[idx];
	int prot = m->prot;

	if (pg == &pc_zero) {
		/* the kernel's page of zeros */
		prot &= ~ZVFS_PROT_WRITE;
	} else if (mapping_private(m)) {
		/* a page the mapping shares: copied on write */
		if (!pc_page_exclusive(pg)) {
			prot &= ~ZVFS_PROT_WRITE;
		}
	} else if (m->dirty && !pg->dirty && !pg->lent) {
		/* a shared mapping's clean page: the first write marks it */
		prot &= ~ZVFS_PROT_WRITE;
	}

	return prot;
}

/* the mapping's view of one of its pages: the frame it is on, at its protection */
static int pc_page_apply(struct zvfs_mapping *m, size_t idx)
{
	uint8_t *page = m->addr + idx * MMAP_PAGE;
	uintptr_t phys = pc_page_phys(m->pages[idx]);
	int prot = pc_page_prot(m, idx);

#ifdef CONFIG_USERSPACE
	if (m->granted) {
		return arch_mem_domain_page_remap(m->domain, page, phys, page_attr(m, idx, prot));
	}
	if (m->domain != NULL) {
		/* not granted: nothing to see */
		return 0;
	}
#endif /* CONFIG_USERSPACE */
	/* the kernel's mapping is this mapping's view */
	(void)arch_mem_unmap(page, MMAP_PAGE);

	return arch_mem_map(page, phys, MMAP_PAGE, prot_to_kernel_flags(prot));
}

#if defined(CONFIG_USERSPACE) || defined(CONFIG_MEM_BUS_FAULT_HOOK)
/* list_lock held */
static int pc_pages_apply(struct zvfs_mapping *m)
{
	int ret = 0;

	for (size_t idx = 0; (ret == 0) && (idx < m->len / MMAP_PAGE); idx++) {
		ret = pc_page_apply(m, idx);
	}

	return ret;
}
#endif /* CONFIG_USERSPACE || CONFIG_MEM_BUS_FAULT_HOOK */

/* every view of a page of the range @a root reserved, after the kernel's mapping of it changed */
static void pc_views_apply(struct zvfs_mapping *root, uint8_t *start, uint8_t *end)
{
	struct zvfs_mapping *r;

	SYS_DLIST_FOR_EACH_CONTAINER(&mappings, r, node) {
		if (!mapping_cached(r) || (mapping_root(r) != root)) {
			continue;
		}
		for (uint8_t *page = MAX(start, r->addr); page < MIN(end, r->addr + r->len);
		     page += MMAP_PAGE) {
			(void)pc_page_apply(r, (page - r->addr) / MMAP_PAGE);
		}
	}
}

/* every view of a file's page, in every mapping of the file; list_lock held */
static void pc_page_views_apply(struct pc_page *pg)
{
	struct zvfs_mapping *r;

	SYS_DLIST_FOR_EACH_CONTAINER(&mappings, r, node) {
		size_t first = r->off / MMAP_PAGE;

		if (!mapping_cached(r) || (r->pc != pg->file) || (pg->index < first) ||
		    (pg->index >= first + r->len / MMAP_PAGE)) {
			continue;
		}
		if (r->pages[pg->index - first] == pg) {
			(void)pc_page_apply(r, pg->index - first);
		}
	}
}

/* the kernel's mapping of the range at new flags, then every view of it again */
static void pc_kernel_prot(struct zvfs_mapping *m, int prot)
{
	/* writes land on a private mapping's own copies, and a shared one's first write marks */
	if (mapping_private(m) || m->dirty) {
		prot &= ~ZVFS_PROT_WRITE;
	}
	(void)k_mem_update_flags(m->addr, m->len, prot_to_kernel_flags(prot));
	K_SPINLOCK(&list_lock) {
		pc_views_apply(mapping_root(m), m->addr, m->addr + m->len);
	}
}

/* copy the page the mapping is about to write, or make the copy it holds alone writable */
static int pc_cow(struct zvfs_mapping *m, size_t idx)
{
	struct pc_page *pg = m->pages[idx];

	if (!pc_page_exclusive(pg)) {
		struct pc_page *copy = k_calloc(1, sizeof(*copy));
		sys_sflist_t frames;

		if (copy == NULL) {
			return -ENOMEM;
		}
		sys_sflist_init(&frames);
		/* the page as this mapping sees it now */
		if ((pc_frames_alloc(&frames, 1) != 0) ||
		    (z_mem_frames_copy_in(&frames, m->addr + idx * MMAP_PAGE, MMAP_PAGE) != 0)) {
			z_mem_frames_free(&frames);
			k_free(copy);
			return -ENOMEM;
		}
		copy->pf = CONTAINER_OF(sys_sflist_get(&frames), struct k_mem_page_frame, node);
		copy->refs = 1;
		m->pages[idx] = copy;
		pc_page_put(pg);
	}

	return pc_page_apply(m, idx);
}

/* re-read the file's pages of [start, end) of the mapping; the copies it took stay */
static int pc_refill(struct zvfs_mapping *m, size_t start, size_t end)
{
	size_t size = pc_file_size(m);
	int ret = 0;

	for (size_t idx = start / MMAP_PAGE; (ret == 0) && (idx * MMAP_PAGE < end); idx++) {
		if ((m->pages[idx]->file != NULL) && !m->pages[idx]->lent) {
			ret = pc_page_read(m, m->pages[idx], size);
		}
	}

	return ret;
}
#endif /* CONFIG_ZVFS_PAGE_CACHE */

/* change one page's protection in the kernel view and in the granted domain */
static void page_set_prot(struct zvfs_mapping *m, size_t idx, int prot)
{
	uint8_t *page = m->addr + idx * MMAP_PAGE;
#ifdef CONFIG_PROCESS_VM
	struct zvfs_mapping *c;
#endif

#ifdef CONFIG_ZVFS_PAGE_CACHE
	if (mapping_cached(m)) {
		/* a shared mapping's kernel view follows; every view of the page derives its own */
		if (!mapping_private(m)) {
			(void)k_mem_update_flags(page, MMAP_PAGE, prot_to_kernel_flags(prot));
		}
		pc_page_views_apply(m->pages[idx]);
		return;
	}
#endif /* CONFIG_ZVFS_PAGE_CACHE */
	(void)k_mem_update_flags(page, MMAP_PAGE, prot_to_kernel_flags(prot));
#ifdef CONFIG_USERSPACE
	if (m->granted) {
		(void)arch_mem_domain_page_attr_set(m->domain, page, MMAP_PAGE,
						    page_attr(m, idx, prot));
	}
#endif
#ifdef CONFIG_PROCESS_VM
	/* forked copies see the page through their own domains */
	SYS_DLIST_FOR_EACH_CONTAINER(&mappings, c, node) {
		if ((c->origin == m) && c->granted) {
			(void)arch_mem_domain_page_attr_set(c->domain, page, MMAP_PAGE,
							    page_attr(m, idx, prot));
		}
	}
#endif
}

#ifdef CONFIG_USERSPACE
/*
 * the mapping at the faulting address that the faulting thread sees: its domain's, or the kernel's
 */
static bool mapping_faulting(const struct zvfs_mapping *m)
{
	return (m->domain == NULL) || (m->domain == k_current_get()->mem_domain_info.mem_domain);
}
#else
static inline bool mapping_faulting(const struct zvfs_mapping *m)
{
	ARG_UNUSED(m);

	return true;
}
#endif /* CONFIG_USERSPACE */

bool z_mem_write_fault(void *addr)
{
	uintptr_t a = (uintptr_t)addr;
	struct zvfs_mapping *m;
	bool handled = false;

	K_SPINLOCK(&list_lock) {
		SYS_DLIST_FOR_EACH_CONTAINER(&mappings, m, node) {
			if ((m->owner == NULL) || (a < (uintptr_t)m->addr) ||
			    (a >= (uintptr_t)m->addr + m->len) || !mapping_faulting(m)) {
				continue;
			}
			if ((m->prot & ZVFS_PROT_WRITE) == 0) {
				/* a genuine protection violation */
				break;
			}

			size_t idx = (a - (uintptr_t)m->addr) / MMAP_PAGE;

#ifdef CONFIG_MEM_BUS_FAULT_HOOK
			if (page_past_eof(m, idx)) {
				break;
			}
#endif /* CONFIG_MEM_BUS_FAULT_HOOK */
#ifdef CONFIG_ZVFS_PAGE_CACHE
			if (mapping_cached(m)) {
				if (mapping_private(m)) {
					int ret = pc_cow(m, idx);

					if (ret == -ENOMEM) {
						cow_failed = a;
					}
					handled = ret == 0;
				} else if (m->dirty) {
					m->pages[idx]->dirty = true;
					page_set_prot(m, idx, m->prot);
					handled = true;
				}
				break;
			}
#endif /* CONFIG_ZVFS_PAGE_CACHE */
			/*
			 * a forked copy of a mapping with pages of its own is tracked by its
			 * original
			 */
			if ((m->origin != NULL) && !m->piece) {
				m = mapping_root(m);
			}
			if (!mapping_tracked(m)) {
				break;
			}
			page_dirty_set(m, idx, true);
			page_set_prot(m, idx, m->prot);
			handled = true;
			break;
		}
	}

	return handled;
}

#ifdef CONFIG_MEM_BUS_FAULT_HOOK
bool z_mem_bus_fault(void *addr)
{
	uintptr_t a = (uintptr_t)addr;
	struct zvfs_mapping *m;
	bool bus = false;

	K_SPINLOCK(&list_lock) {
#ifdef CONFIG_ZVFS_PAGE_CACHE
		if ((cow_failed != 0) && ((a / MMAP_PAGE) == (cow_failed / MMAP_PAGE))) {
			/* no frame for the copy the write needed */
			cow_failed = 0;
			bus = true;
			K_SPINLOCK_BREAK;
		}
#endif
		SYS_DLIST_FOR_EACH_CONTAINER(&mappings, m, node) {
			if ((a >= (uintptr_t)m->addr) && (a < (uintptr_t)m->addr + m->len) &&
			    page_past_eof(m, (a - (uintptr_t)m->addr) / MMAP_PAGE)) {
				bus = true;
				break;
			}
		}
	}

	return bus;
}

/* zero the mapping's bytes in [from, to) of the file */
static void mapping_zero(struct zvfs_mapping *m, size_t from, size_t to)
{
	size_t lo = MAX(from, m->off);
	size_t hi = MIN(to, m->off + m->len);

	if (lo < hi) {
		memset(m->addr + (lo - m->off), 0, hi - lo);
	}
}

#ifdef CONFIG_ZVFS_PAGE_CACHE
/* the file behind @a obj is @a size bytes long now: its pages and every mapping of it follow */
static void pc_resize(const void *obj, size_t size)
{
	struct zvfs_mapping *m;
	struct pc_file *f = NULL;
	size_t old = SIZE_MAX;

	SYS_DLIST_FOR_EACH_CONTAINER(&mappings, m, node) {
		if (mapping_cached(m) && (m->obj == obj)) {
			f = m->pc;
			old = m->eof;
			break;
		}
	}
	if (f == NULL) {
		return;
	}
	if ((old != SIZE_MAX) && (old != size)) {
		/* the bytes between the old and the new end read as zero */
		size_t lo = MIN(old, size);
		size_t hi = MAX(old, size);
		struct pc_page *pg;

		K_SPINLOCK(&list_lock) {
			SYS_DLIST_FOR_EACH_CONTAINER(&f->pages, pg, node) {
				size_t ps = pg->index * MMAP_PAGE;

				/* a lent page is the file's, which zeroed it itself */
				if (!pg->lent && (ps + MMAP_PAGE > lo) && (ps < hi)) {
					pc_page_zero(pg, MAX(lo, ps) - ps,
						     MIN(hi, ps + MMAP_PAGE) - ps);
				}
			}
		}
	}
	SYS_DLIST_FOR_EACH_CONTAINER(&mappings, m, node) {
		if (!mapping_cached(m) || (m->pc != f) || (m->eof == size)) {
			continue;
		}
		m->eof = size;
		K_SPINLOCK(&list_lock) {
			(void)pc_pages_apply(m);
		}
	}
}
#endif /* CONFIG_ZVFS_PAGE_CACHE */

void z_zvfs_mmap_resize(const void *obj, size_t size)
{
	struct zvfs_mapping *m;

	(void)k_mutex_lock(&mmap_lock, K_FOREVER);
#ifdef CONFIG_ZVFS_PAGE_CACHE
	pc_resize(obj, size);
#endif
	K_SPINLOCK(&list_lock) {
		SYS_DLIST_FOR_EACH_CONTAINER(&mappings, m, node) {
			size_t old = m->eof;

			if ((m->obj != obj) || (m->mem == NULL) || mapping_cached(m) ||
			    (old == size)) {
				continue;
			}
			m->eof = size;
			(void)k_mem_update_flags(m->mem, m->mem_size, K_MEM_PERM_RW);
			if (old != SIZE_MAX) {
				mapping_zero(m, MIN(old, size), MAX(old, size));
			}
			for (size_t idx = 0; idx < m->len / MMAP_PAGE; idx++) {
				bool clean = mapping_tracked(m) && !page_dirty(m, idx);

				page_set_prot(m, idx,
					      clean ? (m->prot & ~ZVFS_PROT_WRITE) : m->prot);
			}
		}
	}
	k_mutex_unlock(&mmap_lock);
}
#endif /* CONFIG_MEM_BUS_FAULT_HOOK */
#else
static inline bool mapping_tracked(const struct zvfs_mapping *m)
{
	ARG_UNUSED(m);

	return false;
}

static inline int mapping_page_prot(const struct zvfs_mapping *m, int prot)
{
	ARG_UNUSED(m);

	return prot;
}

static inline void mapping_track_init(struct zvfs_mapping *m)
{
	ARG_UNUSED(m);
}

static inline void mapping_track_free(struct zvfs_mapping *m)
{
	ARG_UNUSED(m);
}
#endif /* CONFIG_ZVFS_MMAP_DIRTY_TRACK */

static int storage_alloc(struct zvfs_mapping *m)
{
#ifdef CONFIG_ZVFS_PAGE_CACHE
	if ((m->obj != NULL) || ((m->flags & ZVFS_MAP_PRIVATE) != 0)) {
		/* the file's pages, shared; or the page of zeros, until written */
		return pc_storage_alloc(m);
	}
#endif
#ifdef CONFIG_MMU
	/* pinned: a mapping's pages are present in every domain that maps them */
	m->mem_size = m->len;
	m->mem = k_mem_map(m->len, K_MEM_PERM_RW | K_MEM_MAP_LOCK);
#else
	size_t align = MMAP_PAGE;

	m->mem_size = m->len;
	if (IS_ENABLED(CONFIG_USERSPACE)) {
		/* a memory-protection region: a power of two, aligned to its size */
		m->mem_size = BIT(32 - u32_count_leading_zeros(m->len - 1));
		align = m->mem_size;
	}
	m->mem = k_aligned_alloc(align, m->mem_size);
	if (m->mem != NULL) {
		memset(m->mem, 0, m->mem_size);
	}
#endif /* CONFIG_MMU */
	if (m->mem == NULL) {
		return -ENOMEM;
	}
	m->addr = m->mem;

	return 0;
}

/* the whole storage writable again, whatever its pieces were protected as */
static void storage_kernel_prot_rw(struct zvfs_mapping *m)
{
#ifdef CONFIG_MMU
#ifdef CONFIG_ZVFS_PAGE_CACHE
	if (m->kview != NULL) {
		/* the file's pages: never written through the kernel's mapping */
		return;
	}
#endif
	(void)k_mem_update_flags(m->mem, m->mem_size, prot_to_kernel_flags(ZVFS_PROT_WRITE));
#else
	ARG_UNUSED(m);
#endif /* CONFIG_MMU */
}

static void storage_free(struct zvfs_mapping *m)
{
	if (m->mem == NULL) {
		return;
	}
#ifdef CONFIG_ZVFS_PAGE_CACHE
	if (m->kview != NULL) {
		pc_storage_free(m);
		return;
	}
#endif
#ifdef CONFIG_MMU
	k_mem_unmap(m->mem, m->mem_size);
#else
	k_free(m->mem);
#endif /* CONFIG_MMU */
	m->mem = NULL;
}

/* read [start, end) of the mapping from the file; bytes past EOF read as zero */
static int mapping_fill(struct zvfs_mapping *m, size_t start, size_t end)
{
	size_t pos = start;

	while (pos < end) {
		ssize_t n = m->vtable->read_offs(m->obj, m->addr + pos, end - pos, m->off + pos);

		if (n < 0) {
			return -1;
		}
		if (n == 0) {
			memset(m->addr + pos, 0, end - pos);
			break;
		}
		pos += n;
	}

	return 0;
}

/* re-read [start, end) of a mapping whose pages may be write-protected */
static int mapping_refill(struct zvfs_mapping *m, size_t start, size_t end)
{
	int ret;

	if ((m->obj == NULL) || (mapping_root(m)->mem == NULL)) {
		return 0;
	}
#ifdef CONFIG_ZVFS_PAGE_CACHE
	if (mapping_cached(m)) {
		return pc_refill(m, start, end);
	}
#endif

	mapping_user_revoke(m);
	mapping_kernel_prot(m, ZVFS_PROT_WRITE);
	ret = mapping_fill(m, start, end);
	mapping_kernel_prot(m, mapping_page_prot(m, m->prot));
	if (mapping_user_grant(m, mapping_page_prot(m, m->prot)) != 0) {
		errno = ENOMEM;
		ret = -1;
	}

	return ret;
}

static int mapping_write_range(struct zvfs_mapping *m, size_t pos, size_t end)
{
	while (pos < end) {
		ssize_t n = m->vtable->write_offs(m->obj, m->addr + pos, end - pos, m->off + pos);

		if (n < 0) {
			return -1;
		}
		if (n == 0) {
			errno = EIO;
			return -1;
		}
		pos += n;
	}

	return 0;
}

/* write [start, end) of a dirty shared mapping back, within the file's size */
static int mapping_writeback(struct zvfs_mapping *m, size_t start, size_t end)
{
	struct zvfs_stat st;

	if (!m->dirty || (mapping_root(m)->mem == NULL)) {
		return 0;
	}

	if (zvfs_fdtable_call_ioctl(m->vtable, m->obj, ZFD_IOCTL_STAT, &st) < 0) {
		return -1;
	}
	if ((st.size < 0) || (m->off + start >= (size_t)st.size)) {
		return 0;
	}
	end = MIN(end, (size_t)st.size - m->off);

#ifdef CONFIG_ZVFS_PAGE_CACHE
	if (mapping_cached(m)) {
		/* the file's pages written through any mapping; each one protected again */
		for (size_t idx = start / MMAP_PAGE; idx * MMAP_PAGE < end; idx++) {
			struct pc_page *pg = m->pages[idx];
			size_t ps = idx * MMAP_PAGE;

			if (!pg->dirty || pg->lent) {
				continue;
			}
			if (mapping_write_range(m, MAX(ps, start), MIN(ps + MMAP_PAGE, end)) < 0) {
				return -1;
			}
			K_SPINLOCK(&list_lock) {
				pg->dirty = false;
				page_set_prot(m, idx, m->prot & ~ZVFS_PROT_WRITE);
			}
		}

		return 0;
	}
#endif /* CONFIG_ZVFS_PAGE_CACHE */
	if (!mapping_tracked(m)) {
		return mapping_write_range(m, start, end);
	}

#ifdef CONFIG_ZVFS_MMAP_DIRTY_TRACK
	/* modified pages only; each one is protected again so a later write re-marks it */
	for (size_t idx = start / MMAP_PAGE; idx * MMAP_PAGE < end; idx++) {
		size_t ps = idx * MMAP_PAGE;

		if (!page_dirty(m, idx)) {
			continue;
		}
		if (mapping_write_range(m, MAX(ps, start), MIN(ps + MMAP_PAGE, end)) < 0) {
			return -1;
		}
		K_SPINLOCK(&list_lock) {
			page_dirty_set(m, idx, false);
			page_set_prot(m, idx, mapping_page_prot(m, m->prot));
		}
	}
#endif /* CONFIG_ZVFS_MMAP_DIRTY_TRACK */

	return 0;
}

/*
 * A mapping counts as a reference on its file object: zvfs_fd_obj_refcount()
 * adds the mappings of the object to its descriptors, so closing the last
 * descriptor leaves the object open until the last mapping releases it.
 */
int z_zvfs_mmap_obj_refs(const void *obj)
{
	struct zvfs_mapping *m;
	int refs = 0;

	K_SPINLOCK(&list_lock) {
		SYS_DLIST_FOR_EACH_CONTAINER(&mappings, m, node) {
			refs += (m->obj == obj);
		}
	}

	return refs;
}

/* the mapping is off both lists: close the object if no descriptor holds it */
static void mapping_obj_unref(struct zvfs_mapping *m)
{
	if (m->obj == NULL) {
		return;
	}
	if ((zvfs_fd_obj_refcount(m->obj) == 0) && (z_zvfs_mmap_obj_refs(m->obj) == 0) &&
	    (m->vtable->close != NULL)) {
		(void)m->vtable->close(m->obj);
	}
	m->obj = NULL;
}

static void mapping_unlink(struct zvfs_mapping *m)
{
	K_SPINLOCK(&list_lock) {
		sys_dlist_remove(&m->node);
	}
}

static void mapping_link(struct zvfs_mapping *m)
{
	K_SPINLOCK(&list_lock) {
		sys_dlist_append(&mappings, &m->node);
	}
}

/* tear a mapping down: write back, revoke, release storage and the file */
static int mapping_release(struct zvfs_mapping *m)
{
	int ret = 0;

	if (m->origin != NULL) {
		struct zvfs_mapping *origin = m->origin;

		/*
		 * a forked copy or a piece: the last one out releases an original already unmapped
		 */
		if (m->piece) {
			ret = mapping_writeback(m, 0, m->len);
		}
		mapping_user_revoke(m);
#ifdef CONFIG_ZVFS_PAGE_CACHE
		if (mapping_cached(m)) {
#ifdef CONFIG_ZVFS_MMAP_PLACED
			if (m->placed && (m->mem != NULL)) {
				/*
				 * a piece placed in the range: the kernel's view of it is its own
				 */
				storage_free(m);
			} else
#endif
			{
				pc_pages_put(m);
				if (m->pc != NULL) {
					pc_file_put(m);
				}
			}
		}
#endif
		mapping_obj_unref(m);
		(void)sys_elastipool_free(&mapping_pool, m);
		origin->refs--;
		if ((origin->refs == 0) && (origin->owner == NULL)) {
			mapping_unlink(origin);
			if (mapping_release(origin) < 0) {
				ret = -1;
			}
		}

		return ret;
	}

	ret = mapping_writeback(m, 0, m->len);
	mapping_user_revoke(m);
#ifdef CONFIG_ZVFS_PAGE_CACHE
	if (mapping_cached(m)) {
		/* the mapping's own view goes; the kernel's stays with the range */
		pc_pages_put(m);
	}
#endif
	if (m->refs > 0) {
		/* copies or pieces still lean on the storage: parked until the last one goes */
		m->owner = NULL;
		m->orphan = false;
		mapping_link(m);

		return ret;
	}
	if (m->mem != NULL) {
		storage_kernel_prot_rw(m);
		storage_free(m);
	}
	mapping_track_free(m);
	mapping_obj_unref(m);
	(void)sys_elastipool_free(&mapping_pool, m);

	return ret;
}

/* release every mapping @a take selects, off the list first; mmap_lock held */
static void mappings_release(bool (*take)(const struct zvfs_mapping *m, const void *arg),
			     const void *arg)
{
	struct zvfs_mapping *m, *next;
	sys_dlist_t taken;

	sys_dlist_init(&taken);
	K_SPINLOCK(&list_lock) {
		SYS_DLIST_FOR_EACH_CONTAINER_SAFE(&mappings, m, next, node) {
			if (take(m, arg)) {
				sys_dlist_remove(&m->node);
				sys_dlist_append(&taken, &m->node);
			}
		}
	}

	while (!sys_dlist_is_empty(&taken)) {
		m = CONTAINER_OF(sys_dlist_get(&taken), struct zvfs_mapping, node);
		(void)mapping_release(m);
	}
}

static bool take_orphan(const struct zvfs_mapping *m, const void *arg)
{
	ARG_UNUSED(arg);

	return m->orphan;
}

/* mappings whose owner exited are released by the next mapping operation */
static void orphans_release(void)
{
	mappings_release(take_orphan, NULL);
}

static bool take_owned(const struct zvfs_mapping *m, const void *arg)
{
	return (m->owner != NULL) && ((const void *)m->owner == arg);
}

/* the exit paths only mark: they run under locks the release cannot take */
static void mappings_orphan(const void *owner, const struct k_mem_domain *dying)
{
	struct zvfs_mapping *m;

#ifndef CONFIG_USERSPACE
	ARG_UNUSED(dying);
#endif
	K_SPINLOCK(&list_lock) {
		SYS_DLIST_FOR_EACH_CONTAINER(&mappings, m, node) {
			if (!take_owned(m, owner)) {
				continue;
			}
#ifdef CONFIG_USERSPACE
			if ((dying != NULL) && (m->domain == dying)) {
				/* the domain goes with its process: nothing left to revoke */
				m->granted = false;
			}
#endif
			m->owner = NULL;
			m->orphan = true;
		}
	}
}

#ifdef CONFIG_PROCESS
void z_process_mmap_exit(void)
{
	(void)k_mutex_lock(&mmap_lock, K_FOREVER);
	mappings_release(take_owned, owner_self());
	k_mutex_unlock(&mmap_lock);
}

void z_process_mmap_drop(struct k_process *proc)
{
	const struct k_mem_domain *dying = NULL;

#ifdef CONFIG_USERSPACE
	/* a domain of the process's own goes with it: nothing in it is left to revoke */
	dying = proc->domain;
#endif /* CONFIG_USERSPACE */
#ifdef CONFIG_PROCESS_VM
	if (proc->vm != NULL) {
		dying = z_process_vm_domain(proc->vm);
	}
#endif /* CONFIG_PROCESS_VM */
	mappings_orphan(proc, dying);
}
#else
void z_zvfs_mmap_thread_exit(struct k_thread *thread)
{
	mappings_orphan(thread, NULL);
}
#endif /* CONFIG_PROCESS */

#ifdef CONFIG_PROCESS_VM
bool z_zvfs_mmap_frames_shared(uintptr_t start)
{
	struct zvfs_mapping *m;
	bool shared = false;

	K_SPINLOCK(&list_lock) {
		SYS_DLIST_FOR_EACH_CONTAINER(&mappings, m, node) {
			if (mapping_mine(m) && ((uintptr_t)m->addr == start) &&
			    (((m->flags & ZVFS_MAP_SHARED) != 0) || mapping_cached(m))) {
				shared = true;
				break;
			}
		}
	}

	return shared;
}

static bool take_owned_copy(const struct zvfs_mapping *m, const void *arg)
{
	return take_owned(m, arg) && (m->origin != NULL);
}

int z_zvfs_mmap_clone(struct k_process *child, struct k_mem_domain *domain)
{
	struct k_mem_domain *parent_domain = k_current_get()->mem_domain_info.mem_domain;
	struct zvfs_mapping *m;
	sys_dlist_t copies;
	int ret = 0;

	sys_dlist_init(&copies);
	(void)k_mutex_lock(&mmap_lock, K_FOREVER);
	orphans_release();

	SYS_DLIST_FOR_EACH_CONTAINER(&mappings, m, node) {
		struct zvfs_mapping *c;
		void *obj;

		if (!mapping_mine(m)) {
			continue;
		}
		if (sys_elastipool_alloc(&mapping_pool, &obj) != 0) {
			ret = -ENOMEM;
			break;
		}
		c = obj;
		/* the same range in the child's domain, whose partitions mirror the parent's */
		*c = *m;
		sys_dnode_init(&c->node);
		c->owner = child;
		c->mem = NULL;
		c->mem_size = 0;
		c->refs = 0;
		c->piece = false;
		c->origin = mapping_root(m);
		c->origin->refs++;
#ifdef CONFIG_ZVFS_MMAP_DIRTY_TRACK
		c->dirty_map = NULL;
#endif
		c->granted = m->granted && (m->domain == parent_domain);
		c->domain = c->granted ? domain : NULL;
#ifdef CONFIG_ZVFS_PAGE_CACHE
		if (mapping_cached(m)) {
			size_t n = m->len / MMAP_PAGE;

			/*
			 * its own view of the same pages; what the parent held alone is shared now
			 */
			c->pages = k_calloc(n, sizeof(*c->pages));
			c->kview = NULL;
			if (c->pages == NULL) {
				c->origin->refs--;
				(void)sys_elastipool_free(&mapping_pool, c);
				ret = -ENOMEM;
				break;
			}
			K_SPINLOCK(&list_lock) {
				pc_pages_dup(m, 0, n, c->pages);
				if (m->pc != NULL) {
					m->pc->refs++;
				}
				for (size_t idx = 0; idx < n; idx++) {
					if (mapping_private(m) && (m->pages[idx]->file == NULL)) {
						(void)pc_page_apply(m, idx);
					}
					if (c->granted) {
						(void)pc_page_apply(c, idx);
					}
				}
			}
		}
#endif /* CONFIG_ZVFS_PAGE_CACHE */
		sys_dlist_append(&copies, &c->node);
	}

	K_SPINLOCK(&list_lock) {
		while (!sys_dlist_is_empty(&copies)) {
			sys_dlist_append(&mappings, sys_dlist_get(&copies));
		}
	}
	if (ret != 0) {
		mappings_release(take_owned_copy, child);
	}
	k_mutex_unlock(&mmap_lock);

	return ret;
}
#endif /* CONFIG_PROCESS_VM */

static bool mapping_overlap(const struct zvfs_mapping *m, uintptr_t start, uintptr_t end,
			    size_t *lo, size_t *hi)
{
	uintptr_t mstart = (uintptr_t)m->addr;
	uintptr_t mend = mstart + m->len;

	if ((end <= mstart) || (start >= mend)) {
		return false;
	}
	*lo = MAX(start, mstart) - mstart;
	*hi = MIN(end, mend) - mstart;

	return true;
}

static int file_access_mode(int fd)
{
	int flags = zvfs_fcntl(fd, ZVFS_F_GETFL, 0);

	/* an object that does not report its flags is treated as read/write */
	return (flags < 0) ? ZVFS_O_RDWR : (flags & ZVFS_O_ACCMODE);
}

#ifdef CONFIG_ZVFS_MMAP_PLACED
struct placed_range {
	const struct k_process *owner;
	uintptr_t start;
	uintptr_t end;
};

/* a placed mapping of the owner, wholly inside the range */
static bool take_placed(const struct zvfs_mapping *m, const void *arg)
{
	const struct placed_range *r = arg;

	return m->placed && (m->owner == r->owner) && ((uintptr_t)m->addr >= r->start) &&
	       ((uintptr_t)m->addr + m->len <= r->end);
}

/* the placed mapping of the owner that covers [start, end) */
static struct zvfs_mapping *placed_covering(const struct k_process *owner, uintptr_t start,
					    uintptr_t end)
{
	struct zvfs_mapping *m;

	SYS_DLIST_FOR_EACH_CONTAINER(&mappings, m, node) {
		if (m->placed && (m->owner == owner) && ((uintptr_t)m->addr <= start) &&
		    ((uintptr_t)m->addr + m->len >= end)) {
			return m;
		}
	}

	return NULL;
}

int z_zvfs_mmap_placed(struct k_process *owner, struct k_mem_domain *domain, int fd, size_t off,
		       size_t len, int prot, void *addr)
{
	struct zvfs_mapping *m;
	struct fd_entry *entry = NULL;
	void *obj;
	uintptr_t end;
	int ret;

	if ((owner == NULL) || (len == 0) || !page_aligned((uintptr_t)addr) || !page_aligned(len) ||
	    !page_aligned(off) || !valid_prot(prot) || !range_end((uintptr_t)addr, len, &end)) {
		return -EINVAL;
	}
	if (!supported_prot(prot)) {
		return -ENOTSUP;
	}
	if (fd >= 0) {
		entry = zvfs_fd_entry_get(fd);
		if (entry == NULL) {
			return -EBADF;
		}
		if (!supports_pread_pwrite(entry->mode)) {
			return -ENODEV;
		}
		if (file_access_mode(fd) == ZVFS_O_WRONLY) {
			return -EACCES;
		}
		if (off > SIZE_MAX - len) {
			return -EOVERFLOW;
		}
	}

	(void)k_mutex_lock(&mmap_lock, K_FOREVER);
	orphans_release();

	if (sys_elastipool_alloc(&mapping_pool, &obj) != 0) {
		ret = -ENOMEM;
		goto unlock;
	}
	m = obj;
	*m = (struct zvfs_mapping){
		.addr = addr,
		.len = len,
		.off = off,
		.owner = owner,
		.prot = prot,
		.flags = ZVFS_MAP_PRIVATE | ((entry == NULL) ? ZVFS_MAP_ANONYMOUS : 0),
		.placed = true,
	};
#ifdef CONFIG_USERSPACE
	m->domain = domain;
#else
	ARG_UNUSED(domain);
#endif
	if (entry != NULL) {
		m->obj = entry->obj;
		m->vtable = entry->vtable;
	}
	if (pc_storage_alloc(m) != 0) {
		ret = -errno;
		(void)sys_elastipool_free(&mapping_pool, m);
		goto unlock;
	}
	mapping_kernel_prot(m, prot);
#ifdef CONFIG_MEM_BUS_FAULT_HOOK
	m->eof = SIZE_MAX;
#endif
	ret = mapping_user_grant(m, prot);
	if (ret != 0) {
		storage_free(m);
		(void)sys_elastipool_free(&mapping_pool, m);
		ret = -ENOMEM;
		goto unlock;
	}
	mapping_link(m);
	ret = 0;

unlock:
	k_mutex_unlock(&mmap_lock);

	return ret;
}

int z_zvfs_mmap_write(struct k_process *owner, void *addr, const void *src, size_t len)
{
	uintptr_t start = (uintptr_t)addr;
	struct zvfs_mapping *m;
	size_t end;
	int ret = 0;

	if (size_add_overflow(start, len, &end)) {
		return -EINVAL;
	}

	(void)k_mutex_lock(&mmap_lock, K_FOREVER);
	m = placed_covering(owner, start, end);
	if (m == NULL) {
		ret = -EFAULT;
		goto unlock;
	}
	for (uintptr_t pos = start; (ret == 0) && (pos < end);) {
		size_t idx = (pos - (uintptr_t)m->addr) / MMAP_PAGE;
		size_t in_page = pos % MMAP_PAGE;
		size_t n = MIN(MMAP_PAGE - in_page, end - pos);

		K_SPINLOCK(&list_lock) {
			/* the page is this mapping's alone before it is written */
			if (!pc_page_exclusive(m->pages[idx])) {
				ret = pc_cow(m, idx);
			}
		}
		if (ret != 0) {
			break;
		}
		ret = pc_window_map(pc_page_phys(m->pages[idx]));
		if (ret != 0) {
			break;
		}
		if (src != NULL) {
			memcpy(pc_window + in_page, src, n);
			src = (const uint8_t *)src + n;
		} else {
			memset(pc_window + in_page, 0, n);
		}
		pc_window_unmap();
		pos += n;
	}

unlock:
	k_mutex_unlock(&mmap_lock);

	return ret;
}

/* pages z_zvfs_mmap_write_words() keeps mapped at a time: they are unmapped together */
#define PC_WORDS_PAGES 16

static uint8_t *pc_words_window;

int z_zvfs_mmap_write_words(struct k_process *owner, const struct z_zvfs_mmap_word *words,
			    size_t n)
{
	struct zvfs_mapping *m = NULL;
	size_t mapped = SIZE_MAX;
	uint8_t *page = NULL;
	size_t used = 0;
	int ret = 0;

	(void)k_mutex_lock(&mmap_lock, K_FOREVER);
	if (pc_words_window == NULL) {
		pc_words_window = z_mem_virt_reserve(PC_WORDS_PAGES * MMAP_PAGE);
		if (pc_words_window == NULL) {
			k_mutex_unlock(&mmap_lock);
			return -ENOMEM;
		}
	}
	for (size_t i = 0; (ret == 0) && (i < n); i++) {
		uintptr_t addr = words[i].addr;
		size_t in_page = addr % MMAP_PAGE;
		size_t idx;

		if (in_page + sizeof(words[i].value) > MMAP_PAGE) {
			ret = -EINVAL;
			break;
		}
		if ((m == NULL) || (addr < (uintptr_t)m->addr) ||
		    (addr + sizeof(words[i].value) > (uintptr_t)m->addr + m->len)) {
			mapped = SIZE_MAX;
			m = placed_covering(owner, addr, addr + sizeof(words[i].value));
			if (m == NULL) {
				ret = -EFAULT;
				break;
			}
		}
		idx = (addr - (uintptr_t)m->addr) / MMAP_PAGE;
		if (idx != mapped) {
			mapped = SIZE_MAX;
			K_SPINLOCK(&list_lock) {
				/* the page is this mapping's alone before it is written */
				if (!pc_page_exclusive(m->pages[idx])) {
					ret = pc_cow(m, idx);
				}
			}
			if (ret != 0) {
				break;
			}
			if (used == PC_WORDS_PAGES) {
				(void)arch_mem_unmap(pc_words_window, MMAP_PAGE * used);
				used = 0;
			}
			page = pc_words_window + MMAP_PAGE * used;
			ret = arch_mem_map(page, pc_page_phys(m->pages[idx]), MMAP_PAGE,
					   K_MEM_PERM_RW);
			if (ret != 0) {
				break;
			}
			used++;
			mapped = idx;
		}
		memcpy(page + in_page, &words[i].value, sizeof(words[i].value));
	}
	if (used != 0U) {
		(void)arch_mem_unmap(pc_words_window, MMAP_PAGE * used);
	}
	k_mutex_unlock(&mmap_lock);

	return ret;
}

int z_zvfs_mprotect_placed(struct k_process *owner, void *addr, size_t len, int prot)
{
	struct placed_range r = {
		.owner = owner,
		.start = (uintptr_t)addr,
	};
	struct zvfs_mapping *m;
	bool found = false;
	int ret = 0;

	if (!page_aligned(r.start) || !valid_prot(prot) || !range_end(r.start, len, &r.end)) {
		return -EINVAL;
	}
	if (!supported_prot(prot)) {
		return -ENOTSUP;
	}

	(void)k_mutex_lock(&mmap_lock, K_FOREVER);
	SYS_DLIST_FOR_EACH_CONTAINER(&mappings, m, node) {
		if (!take_placed(m, &r)) {
			continue;
		}
		found = true;
		mapping_user_revoke(m);
		m->prot = prot;
		mapping_kernel_prot(m, prot);
		if (mapping_user_grant(m, prot) != 0) {
			ret = -ENOMEM;
		}
	}
	k_mutex_unlock(&mmap_lock);

	return (!found && (len != 0)) ? -EFAULT : ret;
}

void z_zvfs_munmap_placed(struct k_process *owner, void *addr, size_t len)
{
	struct placed_range r = {
		.owner = owner,
		.start = (uintptr_t)addr,
	};

	if (!range_end(r.start, len, &r.end)) {
		return;
	}
	(void)k_mutex_lock(&mmap_lock, K_FOREVER);
	mappings_release(take_placed, &r);
	k_mutex_unlock(&mmap_lock);
}

void z_zvfs_mmap_orphans_release(void)
{
	(void)k_mutex_lock(&mmap_lock, K_FOREVER);
	orphans_release();
	k_mutex_unlock(&mmap_lock);
}
#endif /* CONFIG_ZVFS_MMAP_PLACED */

#ifdef CONFIG_ZVFS_MLOCK
#define MLOCK_FLAGS_MASK (ZVFS_MLOCK_CURRENT | ZVFS_MLOCK_FUTURE)

static inline bool mlock_future(void)
{
	return *z_zvfs_proc_mlock_future();
}

#ifdef CONFIG_DEMAND_PAGING
/* a mapping's pages are locked for its lifetime: an unlock passes over them */
static bool mapped_page(uintptr_t page)
{
	struct zvfs_mapping *m;

	SYS_DLIST_FOR_EACH_CONTAINER(&mappings, m, node) {
		if (IN_RANGE(page, (uintptr_t)m->addr, (uintptr_t)m->addr + m->len - 1)) {
			return true;
		}
	}

	return false;
}

/* every page of [start, end) is one the pager manages: k_mem_pin() panics on any other */
static bool pages_paged(uintptr_t start, uintptr_t end)
{
	for (uintptr_t page = start; page < end; page += MMAP_PAGE) {
		uintptr_t phys;

		if ((arch_page_info_get((void *)page, &phys, false) & ARCH_DATA_PAGE_NOT_MAPPED) !=
		    0) {
			return false;
		}
	}

	return true;
}

static void pages_lock(uintptr_t start, uintptr_t end, bool lock)
{
	uintptr_t run = start;

	if (lock) {
		k_mem_pin((void *)start, end - start);
		return;
	}
	for (uintptr_t page = start; page < end; page += MMAP_PAGE) {
		if (!mapped_page(page)) {
			continue;
		}
		if (run < page) {
			k_mem_unpin((void *)run, page - run);
		}
		run = page + MMAP_PAGE;
	}
	if (run < end) {
		k_mem_unpin((void *)run, end - run);
	}
}

/* pages of memory: the pager cannot pin what lies outside */
static bool pages_in_memory(uintptr_t start, uintptr_t end)
{
	const uintptr_t lo = (uintptr_t)K_MEM_VIRT_RAM_START;
	const uintptr_t hi = (uintptr_t)K_MEM_VIRT_RAM_END - 1;

	return IN_RANGE(start, lo, hi) && IN_RANGE(end - 1, lo, hi);
}

static int range_lock(const void *addr, size_t len, bool lock)
{
	uintptr_t start = ROUND_DOWN((uintptr_t)addr, MMAP_PAGE);
	uintptr_t end;

	if (len == 0) {
		return 0;
	}
	if (!range_end(start, (uintptr_t)addr + len - start, &end) ||
	    !pages_in_memory(start, end) || !pages_paged(start, end)) {
		errno = ENOMEM;
		return -1;
	}
	pages_lock(start, end, lock);

	return 0;
}

/* the caller's mappings and, from user mode, the partitions of its domain */
static void current_lock(bool lock)
{
	struct zvfs_mapping *m;
#ifdef CONFIG_USERSPACE
	struct k_mem_domain *domain = caller_domain();

	if (domain != NULL) {
		for (int i = 0; i < CONFIG_MAX_DOMAIN_PARTITIONS; i++) {
			const struct k_mem_partition *part = &domain->partitions[i];
			uintptr_t start = ROUND_DOWN(part->start, MMAP_PAGE);
			uintptr_t end;

			if ((part->size == 0) ||
			    !range_end(start, part->start + part->size - start, &end) ||
			    !pages_in_memory(start, end) || !pages_paged(start, end)) {
				continue;
			}
			pages_lock(start, end, lock);
		}
	}
#endif /* CONFIG_USERSPACE */
	if (!lock) {
		return;
	}
	SYS_DLIST_FOR_EACH_CONTAINER(&mappings, m, node) {
		if (mapping_mine(m)) {
			pages_lock((uintptr_t)m->addr, (uintptr_t)m->addr + m->len, true);
		}
	}
}
#else
static void pages_lock(uintptr_t start, uintptr_t end, bool lock)
{
	ARG_UNUSED(start);
	ARG_UNUSED(end);
	ARG_UNUSED(lock);
}

static int range_lock(const void *addr, size_t len, bool lock)
{
	ARG_UNUSED(addr);
	ARG_UNUSED(len);
	ARG_UNUSED(lock);

	return 0;
}

static void current_lock(bool lock)
{
	ARG_UNUSED(lock);
}
#endif /* CONFIG_DEMAND_PAGING */

static int mlock_op(const void *addr, size_t len, int flags, bool lock)
{
	int ret = 0;

	if (((flags & ~MLOCK_FLAGS_MASK) != 0) ||
	    ((flags != 0) && ((addr != NULL) || (len != 0))) ||
	    ((flags == 0) && Z_DETECT_POINTER_OVERFLOW(addr, len))) {
		errno = EINVAL;
		return -1;
	}

	(void)k_mutex_lock(&mmap_lock, K_FOREVER);
	orphans_release();

	if (flags == 0) {
		ret = range_lock(addr, len, lock);
	} else {
		if ((flags & ZVFS_MLOCK_CURRENT) != 0) {
			current_lock(lock);
		}
		if ((flags & ZVFS_MLOCK_FUTURE) != 0) {
			*z_zvfs_proc_mlock_future() = lock;
		}
	}

	k_mutex_unlock(&mmap_lock);

	return ret;
}

int z_impl_zvfs_mlock(const void *addr, size_t len, int flags)
{
	return mlock_op(addr, len, flags, true);
}

int z_impl_zvfs_munlock(const void *addr, size_t len, int flags)
{
	return mlock_op(addr, len, flags, false);
}
#else
static inline bool mlock_future(void)
{
	return false;
}

static void pages_lock(uintptr_t start, uintptr_t end, bool lock)
{
	ARG_UNUSED(start);
	ARG_UNUSED(end);
	ARG_UNUSED(lock);
}
#endif /* CONFIG_ZVFS_MLOCK */

#ifdef CONFIG_ZVFS_RLIMIT_AS
/* the bytes the caller's mappings cover; mmap_lock held */
static size_t as_used(void)
{
	struct k_process *self = owner_self();
	struct zvfs_mapping *m;
	size_t used = 0;

	SYS_DLIST_FOR_EACH_CONTAINER(&mappings, m, node) {
		if (m->owner == self) {
			used += m->len;
		}
	}
	return used;
}

/* @a len more bytes stay within the caller's soft limit; mmap_lock held */
static bool as_room(size_t len)
{
	size_t cur = z_zvfs_proc_rlimit_as()->cur;
	size_t used;

	if (cur == ZVFS_RLIM_INFINITY) {
		return true;
	}
	used = as_used();
	return (used <= cur) && (len <= cur - used);
}

int z_impl_zvfs_getrlimit(int resource, struct zvfs_rlimit *rlim)
{
	if ((resource != ZVFS_RLIMIT_AS) || (rlim == NULL)) {
		errno = EINVAL;
		return -1;
	}
	(void)k_mutex_lock(&mmap_lock, K_FOREVER);
	*rlim = *z_zvfs_proc_rlimit_as();
	k_mutex_unlock(&mmap_lock);
	return 0;
}

#ifdef CONFIG_USERSPACE
static int z_vrfy_zvfs_getrlimit(int resource, struct zvfs_rlimit *rlim)
{
	K_OOPS(K_SYSCALL_MEMORY_WRITE(rlim, sizeof(*rlim)));
	return z_impl_zvfs_getrlimit(resource, rlim);
}
#include <zephyr/syscalls/zvfs_getrlimit_mrsh.c>
#endif /* CONFIG_USERSPACE */

int z_impl_zvfs_setrlimit(int resource, const struct zvfs_rlimit *rlim)
{
	struct zvfs_rlimit *as;
	int ret = 0;

	if ((resource != ZVFS_RLIMIT_AS) || (rlim == NULL) || (rlim->cur > rlim->max)) {
		errno = EINVAL;
		return -1;
	}
	(void)k_mutex_lock(&mmap_lock, K_FOREVER);
	as = z_zvfs_proc_rlimit_as();
	/* no privilege raises a hard limit */
	if (rlim->max > as->max) {
		errno = EPERM;
		ret = -1;
	} else {
		*as = *rlim;
	}
	k_mutex_unlock(&mmap_lock);
	return ret;
}

#ifdef CONFIG_USERSPACE
static int z_vrfy_zvfs_setrlimit(int resource, const struct zvfs_rlimit *rlim)
{
	struct zvfs_rlimit copy;

	K_OOPS(k_usermode_from_copy(&copy, rlim, sizeof(copy)));
	return z_impl_zvfs_setrlimit(resource, &copy);
}
#include <zephyr/syscalls/zvfs_setrlimit_mrsh.c>
#endif /* CONFIG_USERSPACE */
#else
static inline bool as_room(size_t len)
{
	ARG_UNUSED(len);
	return true;
}
#endif /* CONFIG_ZVFS_RLIMIT_AS */

#ifdef CONFIG_ZVFS_MMAP_FIXED
static int mapping_unmap_part(struct zvfs_mapping *m, size_t lo, size_t hi);

/*
 * the caller's private mapping holding [start, end), which a fixed mapping replaces there:
 * a reservation (anonymous, no access) or any other of its own, but not a forked copy
 */
static struct zvfs_mapping *reservation_covering(uintptr_t start, uintptr_t end)
{
	struct zvfs_mapping *m;

	SYS_DLIST_FOR_EACH_CONTAINER(&mappings, m, node) {
		if (mapping_mine(m) && ((m->flags & ZVFS_MAP_PRIVATE) != 0) &&
		    ((m->origin == NULL) || m->piece) && (start >= (uintptr_t)m->addr) &&
		    (end <= (uintptr_t)m->addr + m->len)) {
			return m;
		}
	}

	return NULL;
}

/* make room for a mapping at [start, end) in the reservation @a res; mmap_lock held */
static int reservation_carve(struct zvfs_mapping *res, uintptr_t start, uintptr_t end)
{
	size_t lo = start - (uintptr_t)res->addr;
	size_t hi = end - (uintptr_t)res->addr;

	if ((lo == 0) && (hi == res->len)) {
		/*
		 * the record goes whole; the root's kernel view of its range, kept for the pieces,
		 * too
		 */
		pc_kview_drop(mapping_root(res), res->addr, res->addr + res->len);
		mapping_unlink(res);
		return mapping_release(res);
	}

	return mapping_unmap_part(res, lo, hi);
}
#endif /* CONFIG_ZVFS_MMAP_FIXED */

int z_impl_zvfs_mmap(size_t len, int prot, int flags, int fd, size_t off, void **addr)
{
	struct zvfs_mapping *m;
	struct fd_entry *entry = NULL;
	void *obj = NULL;
	bool shared = (flags & ZVFS_MAP_SHARED) != 0;
	bool anon = (flags & ZVFS_MAP_ANONYMOUS) != 0;
	bool fixed = IS_ENABLED(CONFIG_ZVFS_MMAP_FIXED) && ((flags & ZVFS_MAP_FIXED) != 0);
#ifdef CONFIG_ZVFS_MMAP_FIXED
	struct zvfs_mapping *root = NULL;
	uintptr_t want = fixed ? (uintptr_t)*addr : 0;
	uintptr_t want_end;
#endif
	int acc = ZVFS_O_RDWR;
	uintptr_t end;
	int ret;

	if ((len == 0) || (addr == NULL) || ((flags & ~MMAP_FLAGS_MASK) != 0) ||
	    (shared == ((flags & ZVFS_MAP_PRIVATE) != 0)) || !valid_prot(prot) ||
	    !page_aligned(off) || !range_end(0, len, &end)) {
		errno = EINVAL;
		return -1;
	}
#ifdef CONFIG_ZVFS_MMAP_FIXED
	if (fixed && (shared || !page_aligned(want) || !range_end(want, len, &want_end))) {
		errno = EINVAL;
		return -1;
	}
#endif
	if (!supported_prot(prot)) {
		errno = ENOTSUP;
		return -1;
	}
	if (!anon) {
		entry = zvfs_fd_entry_get(fd);
		if (entry == NULL) {
			return -1;
		}
		if (!supports_pread_pwrite(entry->mode)) {
			errno = ENODEV;
			return -1;
		}
		acc = file_access_mode(fd);
		if ((acc == ZVFS_O_WRONLY) ||
		    ((acc == ZVFS_O_RDONLY) && shared && ((prot & ZVFS_PROT_WRITE) != 0))) {
			errno = EACCES;
			return -1;
		}
		if (size_add_overflow(off, (size_t)end, &off)) {
			errno = EOVERFLOW;
			return -1;
		}
		off -= (size_t)end;
	}

	(void)k_mutex_lock(&mmap_lock, K_FOREVER);
	orphans_release();
	/* a fixed mapping replaces as much of a reservation as it covers */
	if (!fixed && !as_room((size_t)end)) {
		errno = ENOMEM;
		ret = -1;
		goto unlock;
	}

#ifdef CONFIG_ZVFS_MMAP_FIXED
	if (fixed) {
		struct zvfs_mapping *res = reservation_covering(want, want_end);

		if (res == NULL) {
			errno = ENOMEM;
			ret = -1;
			goto unlock;
		}
		/*
		 * the new mapping is a piece of the reservation: the range is held until the last
		 * goes
		 */
		root = mapping_root(res);
		root->refs++;
		if (reservation_carve(res, want, want_end) < 0) {
			root->refs--;
			errno = ENOMEM;
			ret = -1;
			goto unlock;
		}
	}
#endif /* CONFIG_ZVFS_MMAP_FIXED */
	if (sys_elastipool_alloc(&mapping_pool, &obj) != 0) {
		errno = ENOMEM;
		ret = -1;
		goto unlock;
	}
	m = obj;
	*m = (struct zvfs_mapping){
		.len = (size_t)end,
		.off = off,
		.owner = owner_self(),
		.prot = prot,
		.flags = flags,
		.writable = acc != ZVFS_O_RDONLY,
	};
#ifdef CONFIG_ZVFS_MMAP_FIXED
	if (fixed) {
		m->addr = (uint8_t *)want;
		m->origin = root;
		m->piece = true;
		m->placed = true;
	}
#endif
#ifdef CONFIG_USERSPACE
	m->domain = caller_domain();
#endif

	if (!anon) {
		void *base = NULL;

		/* the object stays open until the mapping is released */
		m->obj = entry->obj;
		m->vtable = entry->vtable;

		/* an object that owns its pages is mapped in place */
		if (IS_ENABLED(CONFIG_ZVFS_MMAP_FIXED) && (m->addr != NULL)) {
			/* a fixed mapping has its place: the object's pages are read into it */
		} else if (zvfs_fdtable_call_ioctl(m->vtable, m->obj, ZFD_IOCTL_MMAP, off, m->len,
						   &base) == 0) {
			m->addr = base;
		} else if ((errno != EOPNOTSUPP) && (errno != ENOTSUP)) {
			ret = -1;
			goto free;
		}
	}

	m->dirty = !anon && shared && ((prot & ZVFS_PROT_WRITE) != 0);

	if ((m->addr == NULL) || (IS_ENABLED(CONFIG_ZVFS_MMAP_FIXED) && (m->origin != NULL))) {
		ret = storage_alloc(m);
		if (ret != 0) {
			if (ret == -ENOMEM) {
				errno = ENOMEM;
			}
			goto free;
		}
		if (!anon && !mapping_cached(m) && (mapping_fill(m, 0, m->len) < 0)) {
			ret = -1;
			goto free;
		}
		mapping_track_init(m);
		mapping_kernel_prot(m, mapping_page_prot(m, prot));
	}
#ifdef CONFIG_MEM_BUS_FAULT_HOOK
	m->eof = SIZE_MAX;
	if (!anon && (m->mem != NULL)) {
		struct zvfs_stat st;

		if ((zvfs_fdtable_call_ioctl(m->vtable, m->obj, ZFD_IOCTL_STAT, &st) == 0) &&
		    (st.size >= 0)) {
			m->eof = (size_t)st.size;
		}
	}
#endif /* CONFIG_MEM_BUS_FAULT_HOOK */

	ret = mapping_user_grant(m, mapping_page_prot(m, prot));
	if (ret != 0) {
		errno = ENOMEM;
		goto free;
	}

	mapping_link(m);
	if (mlock_future()) {
		pages_lock((uintptr_t)m->addr, (uintptr_t)m->addr + m->len, true);
	}
	*addr = m->addr;
	k_mutex_unlock(&mmap_lock);

	return 0;

free:
	if (m->mem != NULL) {
		storage_kernel_prot_rw(m);
		storage_free(m);
	}
	mapping_track_free(m);
#ifdef CONFIG_ZVFS_MMAP_FIXED
	if (root != NULL) {
		/* the hole stays; the range is held by what is left of the reservation */
		root->refs--;
	}
#endif
	/* the caller's descriptor still holds the object: nothing to unreference */
	(void)sys_elastipool_free(&mapping_pool, m);
	ret = -1;
unlock:
	k_mutex_unlock(&mmap_lock);

	return ret;
}

/* forked copies lean on the shape of their original as much as on its pages */
static bool mapping_has_copies(const struct zvfs_mapping *root)
{
	struct zvfs_mapping *c;
	bool found = false;

	K_SPINLOCK(&list_lock) {
		SYS_DLIST_FOR_EACH_CONTAINER(&mappings, c, node) {
			if ((c->origin == root) && !c->piece) {
				found = true;
				break;
			}
		}
	}

	return found;
}

/*
 * Unmap [lo, hi) of a mapping: trim it, or split it into two pieces around the hole.
 * The storage stays whole and is released with the last piece; the hole loses its
 * kernel-mode protection and its user-mode grant.
 */
/* a granted mapping split in two needs a second partition in its domain */
static bool mapping_piece_room(const struct zvfs_mapping *m)
{
#ifdef CONFIG_USERSPACE
	if (mapping_granted(m)) {
		return m->domain->num_partitions < CONFIG_MAX_DOMAIN_PARTITIONS;
	}
#else
	ARG_UNUSED(m);
#endif /* CONFIG_USERSPACE */
	return true;
}

static int mapping_unmap_part(struct zvfs_mapping *m, size_t lo, size_t hi)
{
	struct zvfs_mapping *root = mapping_root(m);
	struct zvfs_mapping *n = NULL;
	void *obj;
	int ret;

#ifdef CONFIG_ZVFS_PAGE_CACHE
	struct pc_page **keep = NULL;
	struct pc_page **rest = NULL;
#endif

	if (((m->origin != NULL) && !m->piece) || mapping_has_copies(root)) {
		/* a forked copy, or an original with forked copies: the shape is shared */
		return -EINVAL;
	}
#ifdef CONFIG_ZVFS_MMAP_PLACED
	if (m->placed) {
		/* a segment placed where its relocations expect it goes whole */
		return -EINVAL;
	}
#endif
	if (!IS_ENABLED(CONFIG_MMU) && mapping_granted(m)) {
		/* a memory-protection region is granted whole */
		return -EINVAL;
	}
#ifdef CONFIG_ZVFS_PAGE_CACHE
	if (mapping_cached(m)) {
		/* the views of the parts that stay, before anything changes */
		keep = k_calloc(((lo > 0) ? lo : (m->len - hi)) / MMAP_PAGE, sizeof(*keep));
		if (keep == NULL) {
			return -ENOMEM;
		}
		if ((lo > 0) && (hi < m->len)) {
			rest = k_calloc((m->len - hi) / MMAP_PAGE, sizeof(*rest));
			if (rest == NULL) {
				k_free(keep);
				return -ENOMEM;
			}
		}
	}
#endif /* CONFIG_ZVFS_PAGE_CACHE */
	if ((lo > 0) && (hi < m->len)) {
		/* a hole in the middle: the part after it becomes a piece of its own */
		if (!mapping_piece_room(m) || (sys_elastipool_alloc(&mapping_pool, &obj) != 0)) {
#ifdef CONFIG_ZVFS_PAGE_CACHE
			k_free(keep);
			k_free(rest);
#endif
			return -ENOMEM;
		}
		n = obj;
		*n = *m;
		sys_dnode_init(&n->node);
		n->addr = m->addr + hi;
		n->off = m->off + hi;
		n->len = m->len - hi;
		n->mem = NULL;
		n->mem_size = 0;
		n->refs = 0;
		n->origin = root;
		n->piece = true;
#ifdef CONFIG_USERSPACE
		n->granted = false;
#endif
#ifdef CONFIG_ZVFS_MMAP_DIRTY_TRACK
		n->dirty_map = NULL;
#endif
#ifdef CONFIG_ZVFS_PAGE_CACHE
		n->pages = rest;
		n->kview = NULL;
#endif
	}
	/* the hole's modifications reach the file now; the rest is written back whole later */
	ret = (mapping_writeback(m, lo, hi) < 0) ? -EIO : 0;
	mapping_user_revoke(m);
	mapping_track_free(m);
#ifdef CONFIG_ZVFS_PAGE_CACHE
	if (mapping_cached(m)) {
		K_SPINLOCK(&list_lock) {
			if (lo > 0) {
				pc_pages_dup(m, 0, lo / MMAP_PAGE, keep);
			} else {
				pc_pages_dup(m, hi / MMAP_PAGE, m->len / MMAP_PAGE, keep);
			}
			if (n != NULL) {
				pc_pages_dup(m, hi / MMAP_PAGE, m->len / MMAP_PAGE, rest);
				if (m->pc != NULL) {
					m->pc->refs++;
				}
			}
		}
		pc_pages_put(m);
		m->pages = keep;
		/* the hole leaves the kernel's mapping of the range as well */
		pc_kview_drop(root, m->addr + lo, m->addr + hi);
	} else
#endif /* CONFIG_ZVFS_PAGE_CACHE */
#ifdef CONFIG_MMU
	if (root->mem != NULL) {
		(void)k_mem_update_flags(m->addr + lo, hi - lo,
					 prot_to_kernel_flags(ZVFS_PROT_NONE));
	}
#endif /* CONFIG_MMU */
	if (lo == 0) {
		m->addr += hi;
		m->off += hi;
		m->len -= hi;
	} else {
		m->len = lo;
	}
	mapping_kernel_prot(m, m->prot);
	if (mapping_user_grant(m, m->prot) != 0) {
		ret = -ENOMEM;
	}
	if (n != NULL) {
		root->refs++;
		mapping_kernel_prot(n, n->prot);
		if (mapping_user_grant(n, n->prot) != 0) {
			ret = -ENOMEM;
		}
		mapping_link(n);
	}

	return ret;
}

int z_impl_zvfs_munmap(void *addr, size_t len)
{
	struct zvfs_mapping *m;
	uintptr_t start = (uintptr_t)addr;
	uintptr_t end;
	bool again = true;
	int ret = 0;

	if ((len == 0) || !page_aligned(start) || !range_end(start, len, &end)) {
		errno = EINVAL;
		return -1;
	}

	(void)k_mutex_lock(&mmap_lock, K_FOREVER);
	orphans_release();
	/*
	 * one mapping per walk: a release may park a storage root back on the list and free
	 * it with the last piece, and a partial unmap adds a piece, so no walk outlives a change
	 */
	while (again) {
		again = false;
		SYS_DLIST_FOR_EACH_CONTAINER(&mappings, m, node) {
			size_t lo, hi;

			if (!mapping_mine(m) || !mapping_overlap(m, start, end, &lo, &hi)) {
				continue;
			}
			if ((lo != 0) || (hi != m->len)) {
				int rc = mapping_unmap_part(m, lo, hi);

				if (rc < 0) {
					/* left as it is: not visited again */
					errno = -rc;
					ret = -1;
					continue;
				}
			} else {
				mapping_unlink(m);
				if (mapping_release(m) < 0) {
					ret = -1;
				}
			}
			again = true;
			break;
		}
	}

	k_mutex_unlock(&mmap_lock);

	return ret;
}

/* the same file behind two objects: the same device and serial number */
static bool mapping_same_file(const struct zvfs_mapping *a, const struct zvfs_mapping *b)
{
	struct zvfs_stat sa, sb;

	if (a->obj == b->obj) {
		return true;
	}
	if ((a->obj == NULL) || (b->obj == NULL) ||
	    (zvfs_fdtable_call_ioctl(a->vtable, a->obj, ZFD_IOCTL_STAT, &sa) < 0) ||
	    (zvfs_fdtable_call_ioctl(b->vtable, b->obj, ZFD_IOCTL_STAT, &sb) < 0)) {
		return false;
	}
	return (sa.dev == sb.dev) && (sa.ino == sb.ino) && (sa.ino != 0);
}

/* other mappings of the same file, through any open, hold their own copy of [lo, hi) */
static int mapping_refill_others(struct zvfs_mapping *m, size_t lo, size_t hi)
{
	struct zvfs_mapping *o;
	const size_t file_lo = m->off + lo;
	const size_t file_hi = m->off + hi;
	int ret = 0;

	SYS_DLIST_FOR_EACH_CONTAINER(&mappings, o, node) {
		if ((o == m) || (mapping_root(o)->mem == NULL) || (o->off >= file_hi) ||
		    (o->off + o->len <= file_lo) || !mapping_same_file(m, o)) {
			continue;
		}
#ifdef CONFIG_ZVFS_PAGE_CACHE
		if (mapping_cached(m) && mapping_cached(o) && (o->pc == m->pc)) {
			/* the same pages: re-read already */
			continue;
		}
#endif
		if (mapping_refill(o, MAX(file_lo, o->off) - o->off,
				   MIN(file_hi, o->off + o->len) - o->off) < 0) {
			ret = -1;
		}
	}

	return ret;
}

int z_impl_zvfs_msync(void *addr, size_t len, int flags)
{
	struct zvfs_mapping *m;
	struct zvfs_mapping *t;
	uintptr_t start = (uintptr_t)addr;
	uintptr_t end;
	bool found = false;
	int ret = 0;

	if (((flags & ~MMAP_MS_MASK) != 0) ||
	    ((flags & (ZVFS_MS_SYNC | ZVFS_MS_ASYNC)) == (ZVFS_MS_SYNC | ZVFS_MS_ASYNC)) ||
	    !page_aligned(start) || !range_end(start, len, &end)) {
		errno = EINVAL;
		return -1;
	}

	(void)k_mutex_lock(&mmap_lock, K_FOREVER);
	orphans_release();

	SYS_DLIST_FOR_EACH_CONTAINER(&mappings, m, node) {
		size_t lo, hi;

		if (!mapping_mine(m) || !mapping_overlap(m, start, end, &lo, &hi)) {
			continue;
		}
		found = true;
		/*
		 * a piece or a view of shared pages covers its own range; a forked copy its
		 * original
		 */
		t = (m->piece || mapping_cached(m)) ? m : mapping_root(m);
		if (((flags & (ZVFS_MS_SYNC | ZVFS_MS_ASYNC)) != 0) &&
		    (mapping_writeback(t, lo, hi) < 0)) {
			ret = -1;
		}
		/* unsynced stores are the file's newest data, as in a shared page cache */
		if (((flags & ZVFS_MS_INVALIDATE) != 0) &&
		    ((mapping_writeback(t, lo, hi) < 0) || (mapping_refill(t, lo, hi) < 0) ||
		     (mapping_refill_others(t, lo, hi) < 0))) {
			ret = -1;
		}
	}

	k_mutex_unlock(&mmap_lock);

	if (!found && (len != 0)) {
		errno = ENOMEM;
		return -1;
	}

	return ret;
}

/*
 * [at, len) of @a m becomes a piece of its own, at m's protection, and m keeps [0, at):
 * the shape a protection change of part of a mapping needs. mmap_lock held.
 */
static int mapping_split_tail(struct zvfs_mapping *m, size_t at)
{
	struct zvfs_mapping *root = mapping_root(m);
	struct zvfs_mapping *n;
	void *obj;
#ifdef CONFIG_ZVFS_PAGE_CACHE
	struct pc_page **rest = NULL;
#endif
	int ret = 0;

	if (((m->origin != NULL) && !m->piece) || mapping_has_copies(root)) {
		/* a forked copy, or an original with forked copies: the shape is shared */
		return -EINVAL;
	}
#ifdef CONFIG_ZVFS_MMAP_PLACED
	if (m->placed && (m->origin == NULL)) {
		/* a segment a loader placed in the kernel goes whole; a fixed piece of a user-mode
		 * loader's own range may be cut like Linux cuts it
		 */
		return -EINVAL;
	}
#endif
	if (!IS_ENABLED(CONFIG_MMU) && mapping_granted(m)) {
		/* a memory-protection region is granted whole */
		return -EINVAL;
	}
#ifdef CONFIG_ZVFS_PAGE_CACHE
	if (mapping_cached(m)) {
		rest = k_calloc((m->len - at) / MMAP_PAGE, sizeof(*rest));
		if (rest == NULL) {
			return -ENOMEM;
		}
	}
#endif
	if (!mapping_piece_room(m) || (sys_elastipool_alloc(&mapping_pool, &obj) != 0)) {
#ifdef CONFIG_ZVFS_PAGE_CACHE
		k_free(rest);
#endif
		return -ENOMEM;
	}
	n = obj;
	*n = *m;
	sys_dnode_init(&n->node);
	n->addr = m->addr + at;
	n->off = m->off + at;
	n->len = m->len - at;
	n->mem = NULL;
	n->mem_size = 0;
	n->refs = 0;
	n->origin = root;
	n->piece = true;
#ifdef CONFIG_USERSPACE
	n->granted = false;
#endif
#ifdef CONFIG_ZVFS_MMAP_DIRTY_TRACK
	n->dirty_map = NULL;
#endif
#ifdef CONFIG_ZVFS_PAGE_CACHE
	n->pages = rest;
	n->kview = NULL;
	if (mapping_cached(m)) {
		K_SPINLOCK(&list_lock) {
			/* the pages past the split: referenced by the piece, no longer by m */
			pc_pages_dup(m, at / MMAP_PAGE, m->len / MMAP_PAGE, rest);
			for (size_t i = at / MMAP_PAGE; i < m->len / MMAP_PAGE; i++) {
				pc_page_put(m->pages[i]);
				m->pages[i] = NULL;
			}
			if (m->pc != NULL) {
				m->pc->refs++;
			}
		}
	}
#endif /* CONFIG_ZVFS_PAGE_CACHE */
	mapping_user_revoke(m);
	mapping_track_free(m);
	m->len = at;
	mapping_track_init(m);
	if (mapping_user_grant(m, m->prot) != 0) {
		ret = -ENOMEM;
	}
	root->refs++;
	mapping_track_init(n);
	mapping_kernel_prot(n, n->prot);
	if (mapping_user_grant(n, n->prot) != 0) {
		ret = -ENOMEM;
	}
	mapping_link(n);

	return ret;
}

int z_impl_zvfs_mprotect(void *addr, size_t len, int prot)
{
	struct zvfs_mapping *m;
	uintptr_t start = (uintptr_t)addr;
	uintptr_t end;
	bool found = false;
	int ret = 0;

	if (!valid_prot(prot) || !page_aligned(start) || !range_end(start, len, &end)) {
		errno = EINVAL;
		return -1;
	}
	if (!supported_prot(prot)) {
		errno = ENOTSUP;
		return -1;
	}

	(void)k_mutex_lock(&mmap_lock, K_FOREVER);
	orphans_release();

	SYS_DLIST_FOR_EACH_CONTAINER(&mappings, m, node) {
		size_t lo, hi;
		bool shared = (m->flags & ZVFS_MAP_SHARED) != 0;

		if (!mapping_mine(m) || !mapping_overlap(m, start, end, &lo, &hi)) {
			continue;
		}
		found = true;
		if ((lo != 0) || (hi != m->len)) {
			/* part of a mapping: the part becomes a piece of its own, visited later */
			int rc = (hi < m->len) ? mapping_split_tail(m, hi) : 0;

			if ((rc == 0) && (lo > 0)) {
				rc = mapping_split_tail(m, lo);
			}
			if (rc < 0) {
				errno = -rc;
				ret = -1;
			}
			if ((rc < 0) || (lo > 0)) {
				continue;
			}
		}
		if (((prot & ZVFS_PROT_WRITE) != 0) && shared && (m->obj != NULL) && !m->writable) {
			errno = EACCES;
			ret = -1;
			continue;
		}

		mapping_user_revoke(m);
		m->prot = prot;
		if (shared && (m->obj != NULL) && ((prot & ZVFS_PROT_WRITE) != 0)) {
			mapping_root(m)->dirty = true;
			m->dirty = true;
		}
		mapping_kernel_prot(m, mapping_page_prot(m, prot));
#ifdef CONFIG_USERSPACE
		if (m->domain == NULL) {
			m->domain = caller_domain();
		}
#endif
		if (mapping_user_grant(m, mapping_page_prot(m, prot)) != 0) {
			errno = ENOMEM;
			ret = -1;
		}
	}

	k_mutex_unlock(&mmap_lock);

	if (!found && (len != 0)) {
		errno = ENOMEM;
		return -1;
	}

	return ret;
}

#ifdef CONFIG_USERSPACE
static int z_vrfy_zvfs_mmap(size_t len, int prot, int flags, int fd, size_t off, void **addr)
{
	void *base = NULL;
	int ret;

	K_OOPS(K_SYSCALL_MEMORY_WRITE(addr, sizeof(*addr)));
#ifdef CONFIG_ZVFS_MMAP_FIXED
	if ((flags & ZVFS_MAP_FIXED) != 0) {
		K_OOPS(k_usermode_from_copy(&base, addr, sizeof(base)));
	}
#endif
	if (((flags & ZVFS_MAP_ANONYMOUS) == 0) && (zvfs_fd_syscall_verify(fd) == NULL)) {
		return -1;
	}

	ret = z_impl_zvfs_mmap(len, prot, flags, fd, off, &base);
	if (ret == 0) {
		K_OOPS(k_usermode_to_copy(addr, &base, sizeof(base)));
	}

	return ret;
}
#include <zephyr/syscalls/zvfs_mmap_mrsh.c>

static int z_vrfy_zvfs_munmap(void *addr, size_t len)
{
	return z_impl_zvfs_munmap(addr, len);
}
#include <zephyr/syscalls/zvfs_munmap_mrsh.c>

static int z_vrfy_zvfs_msync(void *addr, size_t len, int flags)
{
	return z_impl_zvfs_msync(addr, len, flags);
}
#include <zephyr/syscalls/zvfs_msync_mrsh.c>

static int z_vrfy_zvfs_mprotect(void *addr, size_t len, int prot)
{
	return z_impl_zvfs_mprotect(addr, len, prot);
}
#include <zephyr/syscalls/zvfs_mprotect_mrsh.c>

#ifdef CONFIG_ZVFS_MLOCK
static int z_vrfy_zvfs_mlock(const void *addr, size_t len, int flags)
{
	if ((flags == 0) && (len != 0)) {
		if (Z_DETECT_POINTER_OVERFLOW(addr, len)) {
			errno = EINVAL;
			return -1;
		}
		/* a range the caller cannot read is not memory it has */
		if (arch_buffer_validate((void *)addr, len, false) != 0) {
			errno = ENOMEM;
			return -1;
		}
	}

	return z_impl_zvfs_mlock(addr, len, flags);
}
#include <zephyr/syscalls/zvfs_mlock_mrsh.c>

static int z_vrfy_zvfs_munlock(const void *addr, size_t len, int flags)
{
	if ((flags == 0) && (len != 0)) {
		if (Z_DETECT_POINTER_OVERFLOW(addr, len)) {
			errno = EINVAL;
			return -1;
		}
		/* a range the caller cannot read is not memory it has */
		if (arch_buffer_validate((void *)addr, len, false) != 0) {
			errno = ENOMEM;
			return -1;
		}
	}

	return z_impl_zvfs_munlock(addr, len, flags);
}
#include <zephyr/syscalls/zvfs_munlock_mrsh.c>
#endif /* CONFIG_ZVFS_MLOCK */
#endif /* CONFIG_USERSPACE */
