/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief ZVFS file descriptor table internals
 */

#ifndef ZEPHYR_INCLUDE_SYS_INTERNAL_FDTABLE_PRIV_H_
#define ZEPHYR_INCLUDE_SYS_INTERNAL_FDTABLE_PRIV_H_

#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

struct fd_op_vtable;

/** An open file description; shared by dup'd and inherited descriptors */
struct fd_entry {
	/** I/O object behind the description */
	void *obj;
	/** Operations of the I/O object */
	const struct fd_op_vtable *vtable;
	/** Number of descriptors that refer to the description; 0 when it is free */
	atomic_t refcount;
	/** Serializes operations on the description */
	struct k_mutex lock;
	/** Condition variable for waiters on the description, used with @c lock */
	struct k_condvar cond;
	/** File offset, shared by every descriptor of the description */
	size_t offset;
	/** Object type, as ZVFS_MODE_* bits */
	uint32_t mode;
};

/** A file descriptor: one slot of a descriptor table */
struct fd_slot {
	/** The open file description, or NULL when the slot is free */
	struct fd_entry *entry;
	/** Descriptor flags */
	uint8_t flags; /* ZVFS_FD_CLOEXEC */
};

/**
 * @brief Get the slot of an open descriptor in the caller's descriptor table.
 *
 * @param fd File descriptor.
 *
 * @return The slot, or NULL with errno set to EBADF when @p fd is out of range or not open.
 */
struct fd_slot *zvfs_fd_slot_get(int fd);

/**
 * @brief Get the open file description of a descriptor.
 *
 * @param fd File descriptor.
 *
 * @return The description, or NULL with errno set to EBADF when @p fd is out of range or not
 *         open.
 */
struct fd_entry *zvfs_fd_entry_get(int fd);

/**
 * @brief Get the open file description of a descriptor for a system call handler.
 *
 * As zvfs_fd_entry_get(). In a system call made from user mode, the calling thread must also
 * have access to the description; otherwise the kernel oopses.
 *
 * @param fd File descriptor.
 *
 * @return The description, or NULL with errno set to EBADF when @p fd is out of range or not
 *         open.
 */
struct fd_entry *zvfs_fd_syscall_verify(int fd);

struct k_process;
#if defined(CONFIG_ZVFS_FDTABLE) && defined(CONFIG_ZVFS_FS) && defined(CONFIG_PROCESS)
/* the caller's process working directory buffer; NULL shares the boot directory */
char *z_zvfs_proc_cwd(void);
#else
static inline char *z_zvfs_proc_cwd(void)
{
	return NULL;
}
#endif

#ifdef CONFIG_ZVFS_FS
/* snapshot the caller's working directory into @a buf */
void z_zvfs_cwd_copy(char *buf, size_t size);
#endif /* CONFIG_ZVFS_FS */

#if defined(CONFIG_ZVFS_FDTABLE) && defined(CONFIG_SYS_PROCESS)
/* give @a child its own descriptor table: a copy of the caller's */
int z_zvfs_fds_clone(struct k_process *child, k_tid_t leader);
/* close every descriptor in the caller's table marked FD_CLOEXEC */
void zvfs_fds_cloexec(void);
#else
static inline int z_zvfs_fds_clone(struct k_process *child, k_tid_t leader)
{
	ARG_UNUSED(child);
	ARG_UNUSED(leader);
	return 0;
}

/** @brief Close every descriptor in the caller's table marked ZVFS_FD_CLOEXEC */
static inline void zvfs_fds_cloexec(void)
{
}
#endif

#ifdef CONFIG_ZVFS_MLOCK
/* the caller's "lock every new mapping" flag: per process, one for the kernel's own */
bool *z_zvfs_proc_mlock_future(void);
#endif

#ifdef CONFIG_ZVFS_RLIMIT_AS
struct zvfs_rlimit;
/* the caller's bound on the bytes its mappings cover: per process, one for the kernel's own */
struct zvfs_rlimit *z_zvfs_proc_rlimit_as(void);
#endif

struct k_mem_domain;

#if defined(CONFIG_ZVFS_MMAP) && defined(CONFIG_PROCESS_VM)
/* give @a child, whose address space is a copy of the caller's, the caller's mappings */
int z_zvfs_mmap_clone(struct k_process *child, struct k_mem_domain *domain);
/* the caller's mapping at @a start shares its frames with a clone: they are not to be copied */
bool z_zvfs_mmap_frames_shared(uintptr_t start);
#else
static inline int z_zvfs_mmap_clone(struct k_process *child, struct k_mem_domain *domain)
{
	ARG_UNUSED(child);
	ARG_UNUSED(domain);
	return 0;
}

static inline bool z_zvfs_mmap_frames_shared(uintptr_t start)
{
	ARG_UNUSED(start);
	return false;
}
#endif

#ifdef CONFIG_ZVFS_PAGE_CACHE
/* the file with this identity was unlinked or renamed: no new mapping joins its pages */
void z_zvfs_mmap_unlinked(uint32_t dev, uint64_t ino);
#else
static inline void z_zvfs_mmap_unlinked(uint32_t dev, uint64_t ino)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(ino);
}
#endif /* CONFIG_ZVFS_PAGE_CACHE */

#ifdef CONFIG_ZVFS_TEXT_BUSY
/* a descriptor opens the file for writing; -ETXTBSY while a process has it as its image */
int z_zvfs_text_write_get(uint32_t dev, uint64_t ino);
void z_zvfs_text_write_put(uint32_t dev, uint64_t ino);
/*
 * A process takes the file at @a path as its image, its identity returned;
 * -ETXTBSY while a descriptor has it open for writing. One more process
 * shares a held image through z_zvfs_text_exec_share(); each puts it back.
 */
int z_zvfs_text_exec_get(const char *path, uint32_t *dev, uint64_t *ino);
void z_zvfs_text_exec_share(uint32_t dev, uint64_t ino);
void z_zvfs_text_exec_put(uint32_t dev, uint64_t ino);
#else
static inline int z_zvfs_text_write_get(uint32_t dev, uint64_t ino)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(ino);
	return 0;
}

static inline void z_zvfs_text_write_put(uint32_t dev, uint64_t ino)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(ino);
}

static inline int z_zvfs_text_exec_get(const char *path, uint32_t *dev, uint64_t *ino)
{
	ARG_UNUSED(path);
	*dev = 0;
	*ino = 0;
	return 0;
}

static inline void z_zvfs_text_exec_share(uint32_t dev, uint64_t ino)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(ino);
}

static inline void z_zvfs_text_exec_put(uint32_t dev, uint64_t ino)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(ino);
}
#endif /* CONFIG_ZVFS_TEXT_BUSY */

#ifdef CONFIG_ZVFS_PAGE_CACHE_RETAIN
/* the file with this identity is being written: pages kept past their last mapping go */
void z_zvfs_mmap_written(uint32_t dev, uint64_t ino);
#else
static inline void z_zvfs_mmap_written(uint32_t dev, uint64_t ino)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(ino);
}
#endif /* CONFIG_ZVFS_PAGE_CACHE_RETAIN */

#ifdef CONFIG_ZVFS_MMAP_PLACED
struct k_mem_domain;
/*
 * Map @a len bytes of the caller's descriptor @a fd from @a off (zeros when
 * @a fd is negative), privately, at the page-aligned @a addr inside a range
 * the caller has reserved, into @a domain (NULL: the kernel's view) for
 * @a owner. The range stays the caller's: released after the last mapping in
 * it is gone.
 */
int z_zvfs_mmap_placed(struct k_process *owner, struct k_mem_domain *domain, int fd, size_t off,
		       size_t len, int prot, void *addr);
/* write @a len bytes of @a src (zeros when NULL) at @a addr of a placed mapping of @a owner */
int z_zvfs_mmap_write(struct k_process *owner, void *addr, const void *src, size_t len);
/* a word for z_zvfs_mmap_write_words(): where, and what */
struct z_zvfs_mmap_word {
	uintptr_t addr;
	uintptr_t value;
};
/*
 * Write @a n words into placed mappings of @a owner, each inside one page:
 * a page is copied and brought into the kernel's view once for the words in
 * it that follow one another, which is what a loader's relocations do.
 */
int z_zvfs_mmap_write_words(struct k_process *owner, const struct z_zvfs_mmap_word *words,
			    size_t n);
/* change the protection of the placed mappings of @a owner wholly inside [addr, addr + len) */
int z_zvfs_mprotect_placed(struct k_process *owner, void *addr, size_t len, int prot);
/* release the placed mappings of @a owner wholly inside [addr, addr + len) */
void z_zvfs_munmap_placed(struct k_process *owner, void *addr, size_t len);
/* release the mappings of exited owners now instead of at the next mapping operation */
void z_zvfs_mmap_orphans_release(void);
#endif /* CONFIG_ZVFS_MMAP_PLACED */

/** zvfs_poll_prepare_fd() armed *pev with the fd's wait condition(s) */
#define ZVFS_POLL_PREPARED 0
/** zvfs_poll_prepare_fd() found the fd ready without waiting */
#define ZVFS_POLL_READY    1

struct k_poll_event;
struct zvfs_flock;
struct zvfs_pollfd;

/**
 * @brief Prepare a descriptor for polling.
 *
 * @param pfd Poll descriptor.
 * @param pev Pointer to the next poll event; advanced past the events armed.
 * @param pev_end End of the poll event array.
 *
 * @retval ZVFS_POLL_PREPARED The wait conditions of the descriptor are armed in @p pev.
 * @retval ZVFS_POLL_READY The descriptor is ready without waiting.
 * @retval -EBADF The descriptor is not open.
 * @return Another negative errno value from the object's poll prepare operation.
 */
int zvfs_poll_prepare_fd(struct zvfs_pollfd *pfd, struct k_poll_event **pev,
			 struct k_poll_event *pev_end);

/**
 * @brief Update the returned events of a polled descriptor.
 *
 * Sets ZVFS_POLLNVAL in the returned events of a descriptor that is not open.
 *
 * @param pfd Poll descriptor; its @c revents is updated.
 * @param pev Pointer to the next poll event; advanced past the events consumed.
 *
 * @return 0 on success, or a negative errno value from the object's poll update operation.
 */
int zvfs_poll_update_fd(struct zvfs_pollfd *pfd, struct k_poll_event **pev);

/**
 * @brief Count the references to an I/O object.
 *
 * @param obj I/O object.
 *
 * @return The number of descriptors, and with @kconfig{CONFIG_ZVFS_MMAP} of memory mappings,
 *         that refer to @p obj; 0 when @p obj is NULL.
 */
int zvfs_fd_obj_refcount(void *obj);
/* number of memory mappings referencing an I/O object (CONFIG_ZVFS_MMAP) */
int z_zvfs_mmap_obj_refs(const void *obj);
#ifdef CONFIG_MEM_BUS_FAULT_HOOK
/* the file behind @a obj is now @a size bytes long: its mappings follow */
void z_zvfs_mmap_resize(const void *obj, size_t size);
#else
static inline void z_zvfs_mmap_resize(const void *obj, size_t size)
{
	ARG_UNUSED(obj);
	ARG_UNUSED(size);
}
#endif /* CONFIG_MEM_BUS_FAULT_HOOK */

#ifdef CONFIG_FILE_SYSTEM_PAGE_LENDING
/*
 * The file of @a dev and @a ino is about to be cut to @a size: the pages its file system lent
 * past it come back first. The mappings stay locked until z_zvfs_mmap_truncate_end().
 */
void z_zvfs_mmap_truncate_begin(uint32_t dev, uint64_t ino, size_t size);
void z_zvfs_mmap_truncate_end(void);
#else
static inline void z_zvfs_mmap_truncate_begin(uint32_t dev, uint64_t ino, size_t size)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(ino);
	ARG_UNUSED(size);
}

static inline void z_zvfs_mmap_truncate_end(void)
{
}
#endif /* CONFIG_FILE_SYSTEM_PAGE_LENDING */

/**
 * @brief Set the file offset of an open file description.
 *
 * @param entry Open file description.
 * @param offset New offset.
 */
void zvfs_fd_offset_set(struct fd_entry *entry, size_t offset);

/**
 * @brief Tell whether an object type supports I/O at an explicit offset.
 *
 * @param mode Object type, as ZVFS_MODE_* bits.
 *
 * @return true for regular files and shared memory objects, false otherwise.
 */
bool supports_pread_pwrite(uint32_t mode);

/**
 * @brief Read from or write to a descriptor without taking the lock of its description.
 *
 * @param fd File descriptor.
 * @param buf Buffer to read into or write from.
 * @param sz Number of bytes to transfer.
 * @param is_write true to write, false to read.
 * @param from_offset Explicit offset, or NULL to use and advance the file offset.
 *
 * @return The number of bytes transferred, or -1 on error (errno is set): EBADF for a
 *         descriptor that is not open, ENOTSUP for an explicit offset on an object that does
 *         not support one, EIO for an object without the operation.
 */
int zvfs_rw_unlocked(int fd, void *buf, size_t sz, bool is_write, const size_t *from_offset);

/**
 * @brief Lock the open file description behind a stream.
 *
 * @param file Stream.
 * @param timeout How long to wait for the lock.
 *
 * @return The result of k_mutex_lock() on the description's lock, or -1 when @p file has no
 *         open descriptor.
 */
int zvfs_lock_file(FILE *file, k_timeout_t timeout);

/**
 * @brief Unlock the open file description behind a stream.
 *
 * @param file Stream.
 *
 * @return The result of k_mutex_unlock() on the description's lock, or -1 when @p file has no
 *         open descriptor.
 */
int zvfs_unlock_file(FILE *file);

/**
 * @brief Read a character from a stream without taking the lock of its description.
 *
 * @param stream Stream.
 *
 * @return The character read, or EOF when none could be read.
 */
int zvfs_getc_unlocked(FILE *stream);

/**
 * @brief Write a character to a stream without taking the lock of its description.
 *
 * @param c Character to write.
 * @param stream Stream.
 *
 * @return @p c, or EOF when it could not be written.
 */
int zvfs_putc_unlocked(int c, FILE *stream);

/**
 * @brief Get, set or clear a record lock on a regular file.
 *
 * @param entry Open file description of the file.
 * @param cmd ZVFS_F_GETLK, ZVFS_F_SETLK or ZVFS_F_SETLKW.
 * @param lock Lock description; ZVFS_F_GETLK overwrites it with the conflicting lock, or sets
 *             its type to ZVFS_F_UNLCK when there is none.
 *
 * @return 0 on success, or -1 on error (errno is set): EINVAL for an invalid argument or lock
 *         description, EOPNOTSUPP for an object that is not a regular file, EBADF for a
 *         directory, ENOLCK when no more locks can be recorded, EAGAIN when ZVFS_F_SETLK
 *         meets a conflicting lock, EINTR when a signal interrupts ZVFS_F_SETLKW.
 */
int zvfs_record_lock_fcntl(struct fd_entry *entry, int cmd, struct zvfs_flock *lock);

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_SYS_INTERNAL_FDTABLE_PRIV_H_ */

/**
 * Drop one shared reference to the description behind @p fd.
 *
 * Under the table lock: when other descriptors (or mappings) still refer to
 * the object, the slot is released and the reference dropped. Otherwise
 * nothing is changed and false is returned: the caller holds the last
 * reference and performs the backend close before zvfs_free_fd().
 */
bool zvfs_fd_release_shared(int fd);
