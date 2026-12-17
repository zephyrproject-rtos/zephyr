/*
 * Copyright (c) 2018 Linaro Limited
 * Copyright (c) 2025 Antmicro
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef ZEPHYR_INCLUDE_SYS_FDTABLE_H_
#define ZEPHYR_INCLUDE_SYS_FDTABLE_H_

#include <stdarg.h>
#include <time.h>

/* FIXME: For native_posix ssize_t, off_t. */
#include <sys/types.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>

#ifdef CONFIG_PICOLIBC
#define ZVFS_O_APPEND 0x0400
#define ZVFS_O_CREAT  0x0040
#define ZVFS_O_TRUNC  0x0200
#else
#define ZVFS_O_APPEND 0x0008
#define ZVFS_O_CREAT  0x0200
#define ZVFS_O_TRUNC  0x0400
#endif

#define ZVFS_O_RDONLY 00
#define ZVFS_O_WRONLY 01
#define ZVFS_O_RDWR   02
/** Mask of the access mode bits of the open flags */
#define ZVFS_O_ACCMODE (ZVFS_O_RDONLY | ZVFS_O_WRONLY | ZVFS_O_RDWR)

#define ZVFS_O_EXCL     0x0800
#define ZVFS_O_NONBLOCK 0x4000

/** Open flag: open the path as a directory */
#define ZVFS_O_DIRECTORY 0x80000

#define ZVFS_F_DUPFD 0
/** zvfs_fcntl() command: get the descriptor flags */
#define ZVFS_F_GETFD 1
/** zvfs_fcntl() command: set the descriptor flags */
#define ZVFS_F_SETFD 2
#define ZVFS_F_GETFL 3
#define ZVFS_F_SETFL 4
/** zvfs_fcntl() command: get the record lock that conflicts with the one described */
#define ZVFS_F_GETLK 5
/** zvfs_fcntl() command: set or clear a record lock without waiting */
#define ZVFS_F_SETLK 6
/** zvfs_fcntl() command: set or clear a record lock, waiting while another conflicts */
#define ZVFS_F_SETLKW 7
/** zvfs_fcntl() command: as ZVFS_F_DUPFD, with ZVFS_FD_CLOEXEC set on the new descriptor */
#define ZVFS_F_DUPFD_CLOEXEC 10

/** Descriptor flag: close the descriptor when its process enters a new image */
#define ZVFS_FD_CLOEXEC 1

/** Record lock type: shared (read) lock */
#define ZVFS_F_RDLCK 1
/** Record lock type: exclusive (write) lock */
#define ZVFS_F_WRLCK 2
/** Record lock type: unlock */
#define ZVFS_F_UNLCK 3

/** Offset origin: the start of the file */
#define ZVFS_SEEK_SET 0
/** Offset origin: the current offset */
#define ZVFS_SEEK_CUR 1
/** Offset origin: the end of the file */
#define ZVFS_SEEK_END 2

/** POSIX record-lock description; layout matches @c struct flock. */
struct zvfs_flock {
	/** Lock type: ZVFS_F_RDLCK, ZVFS_F_WRLCK or ZVFS_F_UNLCK */
	short l_type;
	/** Origin of @c l_start: ZVFS_SEEK_SET, ZVFS_SEEK_CUR or ZVFS_SEEK_END */
	short l_whence;
	/** Offset of the first byte of the range, from @c l_whence */
	uint64_t l_start;
	/** Length of the range in bytes; 0 extends it to the end of the file */
	uint64_t l_len;
	/** Numeric ID of the process that holds the lock ZVFS_F_GETLK reports */
	int l_pid;
};

/* File mode bits */
#define ZVFS_MODE_IFMT   0170000
#define ZVFS_MODE_UNSPEC 0000000
#define ZVFS_MODE_IFIFO  0010000
#define ZVFS_MODE_IFCHR  0020000
#define ZVFS_MODE_IMSGQ  0030000
#define ZVFS_MODE_IFDIR  0040000
#define ZVFS_MODE_IFSEM  0050000
#define ZVFS_MODE_IFBLK  0060000
#define ZVFS_MODE_IFSHM  0070000
#define ZVFS_MODE_IFREG  0100000
#define ZVFS_MODE_IFLNK  0120000
#define ZVFS_MODE_IFSOCK 0140000

/** Mode bits: read, write and execute by the owner */
#define ZVFS_S_IRWXU 00700
/** Mode bit: read by the owner */
#define ZVFS_S_IRUSR 00400
/** Mode bit: write by the owner */
#define ZVFS_S_IWUSR 00200
/** Mode bit: execute or search by the owner */
#define ZVFS_S_IXUSR 00100
/** Mode bits: read, write and execute by the group */
#define ZVFS_S_IRWXG 00070
/** Mode bit: read by the group */
#define ZVFS_S_IRGRP 00040
/** Mode bit: write by the group */
#define ZVFS_S_IWGRP 00020
/** Mode bit: execute or search by the group */
#define ZVFS_S_IXGRP 00010
/** Mode bits: read, write and execute by others */
#define ZVFS_S_IRWXO 00007
/** Mode bit: read by others */
#define ZVFS_S_IROTH 00004
/** Mode bit: write by others */
#define ZVFS_S_IWOTH 00002
/** Mode bit: execute or search by others */
#define ZVFS_S_IXOTH 00001
/** Mode bit: set-user-ID on execution */
#define ZVFS_S_ISUID 04000
/** Mode bit: set-group-ID on execution */
#define ZVFS_S_ISGID 02000
/** Mode bit: restricted deletion (sticky) */
#define ZVFS_S_ISVTX 01000

#define ZVFS_POLLIN   BIT(0)
#define ZVFS_POLLPRI  BIT(1)
#define ZVFS_POLLOUT  BIT(2)
#define ZVFS_POLLERR  BIT(3)
#define ZVFS_POLLHUP  BIT(4)
#define ZVFS_POLLNVAL BIT(5)
/** Poll event: normal data may be read */
#define ZVFS_POLLRDNORM BIT(6)
/** Poll event: normal data may be written; same as ZVFS_POLLOUT */
#define ZVFS_POLLWRNORM ZVFS_POLLOUT
/** Poll event: priority band data may be read */
#define ZVFS_POLLRDBAND BIT(7)
/** Poll event: priority band data may be written */
#define ZVFS_POLLWRBAND BIT(8)

/* FIXME: use k_off_t and k_ssize_t to avoid the POSIX->Zephyr->POSIX dependency cycle */
#ifdef CONFIG_NEWLIB_LIBC
#ifndef _OFF_T_DECLARED
typedef __off_t off_t;
#define _OFF_T_DECLARED
#endif
#ifndef _SSIZE_T_DECLARED
typedef _ssize_t ssize_t;
#define _SSIZE_T_DECLARED
#endif
#endif

#include <zephyr/fs/fs.h>

#ifdef __cplusplus
extern "C" {
#endif

struct zvfs_pollfd;

/**
 * File descriptor virtual method table.
 * Operations without dedicated methods go through the ioctl method.
 */
struct fd_op_vtable {
	union {
		ssize_t (*read)(void *obj, void *buf, size_t sz);
		ssize_t (*read_offs)(void *obj, void *buf, size_t sz, size_t offset);
	};
	union {
		ssize_t (*write)(void *obj, const void *buf, size_t sz);
		ssize_t (*write_offs)(void *obj, const void *buf, size_t sz, size_t offset);
	};
	union {
		int (*close)(void *obj);
		int (*close2)(void *obj, int fd);
	};
	int (*ioctl)(void *obj, unsigned int request, va_list args);
	/** Prepare poll events for an object. */
	int (*poll_prepare)(void *obj, struct zvfs_pollfd *pfd, struct k_poll_event **pev,
			    struct k_poll_event *pev_end);
	/** Update poll results for an object. */
	int (*poll_update)(void *obj, struct zvfs_pollfd *pfd, struct k_poll_event **pev);
	/** Poll using an offloaded implementation. */
	int (*poll_offload)(void *obj, struct zvfs_pollfd *fds, int nfds, int timeout);
};

/** @cond INTERNAL_HIDDEN */

/* Called by zvfs_close() for every ZVFS_MODE_IFSOCK descriptor, implemented by the socket layer. */
#if defined(CONFIG_NET_SOCKETS)
void zvfs_socket_close_hook(int fd);
#else
static inline void zvfs_socket_close_hook(int fd)
{
	ARG_UNUSED(fd);
}
#endif /* CONFIG_NET_SOCKETS */

/** @endcond */

/**
 * @brief Reserve file descriptor.
 *
 * This function allows to reserve a space for file descriptor entry in
 * the underlying table, and thus allows caller to fail fast if no free
 * descriptor is available. If this function succeeds, zvfs_finalize_fd()
 * or zvfs_free_fd() must be called mandatorily.
 *
 * @return Allocated file descriptor, or -1 in case of error (errno is set)
 */
int zvfs_reserve_fd(void);

/**
 * @brief Finalize creation of file descriptor, with type.
 *
 * This function should be called exactly once after zvfs_reserve_fd(), and
 * should not be called in any other case.
 *
 * The difference between this function and @ref zvfs_finalize_fd is that the
 * latter does not relay type information of the created file descriptor.
 *
 * Values permitted for @a mode are one of `ZVFS_MODE_..`.
 *
 * @param fd File descriptor previously returned by zvfs_reserve_fd()
 * @param obj pointer to I/O object structure
 * @param vtable pointer to I/O operation implementations for the object
 * @param mode File type as specified above.
 */
void zvfs_finalize_typed_fd(int fd, void *obj, const struct fd_op_vtable *vtable, uint32_t mode);

/**
 * @brief Finalize creation of file descriptor.
 *
 * This function should be called exactly once after zvfs_reserve_fd(), and
 * should not be called in any other case.
 *
 * @param fd File descriptor previously returned by zvfs_reserve_fd()
 * @param obj pointer to I/O object structure
 * @param vtable pointer to I/O operation implementations for the object
 */
static inline void zvfs_finalize_fd(int fd, void *obj, const struct fd_op_vtable *vtable)
{
	zvfs_finalize_typed_fd(fd, obj, vtable, ZVFS_MODE_UNSPEC);
}

/**
 * @brief Allocate file descriptor for underlying I/O object.
 *
 * This function combines operations of zvfs_reserve_fd() and zvfs_finalize_fd()
 * in one step, and provided for convenience.
 *
 * @param obj pointer to I/O object structure
 * @param vtable pointer to I/O operation implementations for the object
 *
 * @return Allocated file descriptor, or -1 in case of error (errno is set)
 */
int zvfs_alloc_fd(void *obj, const struct fd_op_vtable *vtable);

/**
 * @brief Release reserved file descriptor.
 *
 * This function may be called once after zvfs_reserve_fd(), and should
 * not be called in any other case.
 *
 * @param fd File descriptor previously returned by zvfs_reserve_fd()
 */
void zvfs_free_fd(int fd);

/**
 * @brief Get underlying object pointer from file descriptor.
 *
 * This function is useful for functions other than read/write/ioctl
 * to look up underlying I/O object by fd, optionally checking its
 * type (using vtable reference). If fd refers to invalid entry,
 * NULL will be returned with errno set to EBADF. If fd is valid,
 * but vtable param is not NULL and doesn't match object's vtable,
 * NULL is returned and errno set to err param.
 *
 * @param fd File descriptor previously returned by zvfs_reserve_fd()
 * @param vtable Expected object vtable or NULL
 * @param err errno value to set if object vtable doesn't match
 *
 * @return Object pointer or NULL, with errno set
 */
void *zvfs_get_fd_obj(int fd, const struct fd_op_vtable *vtable, int err);

/**
 * @brief Get underlying object pointer and vtable pointer from file descriptor.
 *
 * @param fd File descriptor previously returned by zvfs_reserve_fd()
 * @param vtable A pointer to a pointer variable to store the vtable
 * @param lock An optional pointer to a pointer variable to store the mutex
 *        preventing concurrent descriptor access. The lock is not taken,
 *        it is just returned for the caller to use if necessary. Pass NULL
 *        if the lock is not needed by the caller.
 *
 * @return Object pointer or NULL, with errno set
 */
void *zvfs_get_fd_obj_and_vtable(int fd, const struct fd_op_vtable **vtable,
			      struct k_mutex **lock);

/**
 * @brief Get the mutex and condition variable associated with the given object and vtable.
 *
 * @param obj Object previously returned by a call to e.g. @ref zvfs_get_fd_obj.
 * @param vtable A pointer the vtable associated with @p obj.
 * @param lock An optional pointer to a pointer variable to store the mutex
 *        preventing concurrent descriptor access. The lock is not taken,
 *        it is just returned for the caller to use if necessary. Pass NULL
 *        if the lock is not needed by the caller.
 * @param cond An optional pointer to a pointer variable to store the condition variable
 *        to notify waiting threads in the case of concurrent descriptor access. Pass NULL
 *        if the condition variable is not needed by the caller.
 *
 * @return `true` on success, `false` otherwise.
 */
bool zvfs_get_obj_lock_and_cond(void *obj, const struct fd_op_vtable *vtable, struct k_mutex **lock,
			     struct k_condvar **cond);

/**
 * @brief Call ioctl vmethod on an object using varargs.
 *
 * We need this helper function because ioctl vmethod is declared to
 * take va_list and the only portable way to construct va_list is from
 * function's ... parameters.
 *
 * @param vtable vtable containing ioctl function pointer
 * @param obj Object to call ioctl on
 * @param request ioctl request number
 * @param ... Variadic arguments to ioctl
 */
static inline int zvfs_fdtable_call_ioctl(const struct fd_op_vtable *vtable, void *obj,
				       unsigned long request, ...)
{
	va_list args;
	int res;

	va_start(args, request);
	res = vtable->ioctl(obj, request, args);
	va_end(args);

	return res;
}

/**
 * Structure for result of the ZFD_IOCTL_STAT ioctl call.
 * Contains fields for all currently supported details. Defined to avoid POSIX dependency.
 *
 * Declared in @ref zvfs.h (see struct zvfs_stat).
 */

struct zvfs_pollfd {
	int fd;
	short events;
	short revents;
};

/**
 * @brief Wait for events on file descriptors
 *
 * @param fds The descriptors and the events to wait for; the events that occurred are written
 *            to each entry's @c revents
 * @param nfds Number of entries in @a fds
 * @param poll_timeout Timeout in milliseconds, or a negative value to wait without one
 *
 * @retval >0 Number of entries with events
 * @retval 0 The timeout expired
 * @retval -1 On error, with errno set: EINTR when a caught signal interrupted the wait. After
 *            a handler installed with @c K_SIG_SA_RESTART the wait goes on to its original
 *            timeout instead, unless @kconfig{CONFIG_ZVFS_POLL_RESTART} is disabled.
 */
__syscall int zvfs_poll(struct zvfs_pollfd *fds, int nfds, int poll_timeout);

struct zvfs_fd_set {
#ifdef ZVFS_OPEN_SIZE
	uint32_t bitset[DIV_ROUND_UP(ZVFS_OPEN_SIZE, 32)];
#else
	uint32_t bitset[1];
#endif
};

/** @brief Number of file descriptors which can be added @ref zvfs_fd_set */
#define ZVFS_FD_SETSIZE (sizeof(((struct zvfs_fd_set *)0)->bitset) * 8)

void ZVFS_FD_CLR(int fd, struct zvfs_fd_set *fdset);
int ZVFS_FD_ISSET(int fd, struct zvfs_fd_set *fdset);
void ZVFS_FD_SET(int fd, struct zvfs_fd_set *fdset);
void ZVFS_FD_ZERO(struct zvfs_fd_set *fdset);

/**
 * @brief Wait for file descriptors to become ready
 *
 * @param nfds One more than the highest descriptor in the sets
 * @param readfds Descriptors to wait for input on, or NULL; the ready ones on return
 * @param writefds Descriptors to wait for output on, or NULL; the ready ones on return
 * @param errorfds Descriptors to wait for exceptional conditions on, or NULL; the ready ones on
 *                 return
 * @param timeout Timeout, or NULL to wait without one
 * @param sigmask Signal mask (a struct k_sig_set) in force during the wait, or NULL to keep
 *                the caller's. The caller's mask is back on return; when a signal the wait let
 *                through ends it, once that signal's handler has run.
 *
 * @retval >0 Number of ready descriptors
 * @retval 0 The timeout expired
 * @retval -1 On error, with errno set: EINTR when a caught signal interrupted the wait. After
 *            a handler installed with @c K_SIG_SA_RESTART the wait goes on to its original
 *            timeout instead, unless @kconfig{CONFIG_ZVFS_SELECT_RESTART} is disabled.
 */
__syscall int zvfs_select(int nfds, struct zvfs_fd_set *ZRESTRICT readfds,
			  struct zvfs_fd_set *ZRESTRICT writefds,
			  struct zvfs_fd_set *ZRESTRICT errorfds,
			  const struct timespec *ZRESTRICT timeout, const void *ZRESTRICT sigmask);

/**
 * Request codes for fd_op_vtable.ioctl().
 *
 * Note that these codes are internal Zephyr numbers, for internal
 * Zephyr operations (and subject to change without notice, not part
 * of "stable ABI"). These are however expected to co-exist with
 * "well-known" POSIX/Linux ioctl numbers, and not clash with them.
 */
enum {
	/* Codes below 0x100 are reserved for fcntl() codes. */
	ZFD_IOCTL_FSYNC = 0x100,
	ZFD_IOCTL_LSEEK,
	ZFD_IOCTL_POLL_PREPARE __deprecated,
	ZFD_IOCTL_POLL_UPDATE __deprecated,
	ZFD_IOCTL_POLL_OFFLOAD __deprecated,
	ZFD_IOCTL_SET_LOCK,
	ZFD_IOCTL_STAT,
	ZFD_IOCTL_TRUNCATE,
	/**
	 * Address of the object's own pages for zvfs_mmap(): (size_t off, size_t len,
	 * void **addr). An object without pages of its own leaves it unimplemented.
	 */
	/** Set the access and modification times: (const struct timespec times[2]) */
	ZFD_IOCTL_UTIME,
	ZFD_IOCTL_MMAP,
	/**
	 * The file system's page that holds a byte of the file:
	 * (off_t off, int create, void **page)
	 */
	ZFD_IOCTL_PAGE,
	/** Statistics of the file system that holds the object: (struct zvfs_statvfs *buf) */
	ZFD_IOCTL_STATVFS,
	/** Read the next directory entry: (struct zvfs_dirent *ent); 1 at the end */
	ZFD_IOCTL_READDIR,
	/** Return a directory to its first entry; no argument */
	ZFD_IOCTL_REWINDDIR,

	/* Codes above 0x5400 and below 0x5500 are reserved for termios, FIO, etc */
	/** Get the number of bytes available to read */
	ZFD_IOCTL_FIONREAD = 0x541B,
	/** Set non-blocking mode */
	ZFD_IOCTL_FIONBIO = 0x5421,
	/** Get the number of bytes queued for TCP TX which have not yet been acknowledged */
	ZFD_IOCTL_FIONWRITE = 0x5411,
};

/**
 * @brief Call the poll prepare vmethod on an object.
 *
 * Falls back to ZFD_IOCTL_POLL_PREPARE if the vmethod is not implemented.
 * Return errors directly as negative errno values, not as -1 with errno set.
 *
 * @param vtable vtable containing poll operation implementations
 * @param obj Object to prepare for polling
 * @param pfd Poll file descriptor
 * @param pev Pointer to the next poll event
 * @param pev_end End of the poll event array
 *
 * @retval 0 Success
 * @retval -EALREADY Object is already ready; poll should proceed without waiting
 * @retval -EXDEV Polling is offloaded; poll_offload should be used
 * @return Other negative errno values on failure
 */
static inline int zvfs_fdtable_call_poll_prepare(const struct fd_op_vtable *vtable, void *obj,
						 struct zvfs_pollfd *pfd, struct k_poll_event **pev,
						 struct k_poll_event *pev_end)
{
	int ret;

	if (vtable->poll_prepare != NULL) {
		return vtable->poll_prepare(obj, pfd, pev, pev_end);
	}

	TOOLCHAIN_DISABLE_WARNING(TOOLCHAIN_WARNING_DEPRECATED_DECLARATIONS)
	ret = zvfs_fdtable_call_ioctl(vtable, obj, ZFD_IOCTL_POLL_PREPARE, pfd, pev, pev_end);
	TOOLCHAIN_ENABLE_WARNING(TOOLCHAIN_WARNING_DEPRECATED_DECLARATIONS)

	return ret;
}

/**
 * @brief Call the poll update vmethod on an object.
 *
 * Falls back to ZFD_IOCTL_POLL_UPDATE if the vmethod is not implemented.
 * Return errors directly as negative errno values, not as -1 with errno set.
 *
 * @param vtable vtable containing poll operation implementations
 * @param obj Object to update after polling
 * @param pfd Poll file descriptor
 * @param pev Pointer to the next poll event
 *
 * @retval 0 Success
 * @retval -EAGAIN Poll should be retried
 * @return Other negative errno values on failure
 */
static inline int zvfs_fdtable_call_poll_update(const struct fd_op_vtable *vtable, void *obj,
						struct zvfs_pollfd *pfd, struct k_poll_event **pev)
{
	int ret;

	if (vtable->poll_update != NULL) {
		return vtable->poll_update(obj, pfd, pev);
	}

	TOOLCHAIN_DISABLE_WARNING(TOOLCHAIN_WARNING_DEPRECATED_DECLARATIONS)
	ret = zvfs_fdtable_call_ioctl(vtable, obj, ZFD_IOCTL_POLL_UPDATE, pfd, pev);
	TOOLCHAIN_ENABLE_WARNING(TOOLCHAIN_WARNING_DEPRECATED_DECLARATIONS)

	return ret;
}

/**
 * @brief Call the poll offload vmethod on an object.
 *
 * Falls back to ZFD_IOCTL_POLL_OFFLOAD if the vmethod is not implemented.
 *
 * @param vtable vtable containing poll operation implementations
 * @param obj Object to perform offloaded polling on
 * @param fds Poll file descriptors
 * @param nfds Number of poll file descriptors
 * @param timeout Poll timeout in milliseconds
 *
 * @return Number of ready descriptors, 0 on timeout, -1 with errno set on failure
 */
static inline int zvfs_fdtable_call_poll_offload(const struct fd_op_vtable *vtable, void *obj,
						struct zvfs_pollfd *fds, int nfds, int timeout)
{
	int ret;

	if (vtable->poll_offload != NULL) {
		return vtable->poll_offload(obj, fds, nfds, timeout);
	}

	TOOLCHAIN_DISABLE_WARNING(TOOLCHAIN_WARNING_DEPRECATED_DECLARATIONS)
	ret = zvfs_fdtable_call_ioctl(vtable, obj, ZFD_IOCTL_POLL_OFFLOAD, fds, nfds, timeout);
	TOOLCHAIN_ENABLE_WARNING(TOOLCHAIN_WARNING_DEPRECATED_DECLARATIONS)

	return ret;
}

#ifdef CONFIG_ZVFS_DEFAULT_FILE_VMETHODS
__deprecated int zvfs_ioctl_vmeth(void *obj, unsigned int request, va_list args);
__deprecated int zvfs_close_vmeth(void *obj);
__deprecated ssize_t zvfs_write_vmeth(void *obj, const void *buffer, size_t count);
__deprecated ssize_t zvfs_read_vmeth(void *obj, void *buffer, size_t count);
#endif

#if defined(CONFIG_ZTEST) && defined(CONFIG_USERSPACE)
/**
 * @brief Return the kernel object backing a file descriptor slot (tests only).
 *
 * Each static @c fd_entry in the fd table is registered as @c K_OBJ_FILE for
 * userspace permission checks. Tests use this to validate object metadata
 * without reaching into @c fdtable.c.
 *
 * @param fd File descriptor index.
 * @return Pointer to the slot's @c fd_entry, or NULL if @p fd is out of range.
 */
void *zvfs_test_fd_entry_kobj(int fd);
#endif

#ifdef __cplusplus
}
#endif

#include <zephyr/sys/zvfs.h>
#include <zephyr/sys/internal/fdtable_priv.h>

#include <zephyr/syscalls/fdtable.h>

#endif /* ZEPHYR_INCLUDE_SYS_FDTABLE_H_ */
