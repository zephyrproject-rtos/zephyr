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

#define ZVFS_O_EXCL     0x0800
#define ZVFS_O_NONBLOCK 0x4000

#define ZVFS_F_DUPFD 0
#define ZVFS_F_GETFL 3
#define ZVFS_F_SETFL 4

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

#define ZVFS_POLLIN   BIT(0)
#define ZVFS_POLLPRI  BIT(1)
#define ZVFS_POLLOUT  BIT(2)
#define ZVFS_POLLERR  BIT(3)
#define ZVFS_POLLHUP  BIT(4)
#define ZVFS_POLLNVAL BIT(5)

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
struct zvfs_fd_ref;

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
 * @brief Get underlying object pointer and vtable pointer, with the descriptor held and locked.
 *
 * On success, takes a reference on the descriptor, so its slot is not freed or
 * reused until zvfs_fd_unlock_put(), and then takes its lock. Fails once
 * close() has closed the object or zvfs_free_fd() has freed the descriptor,
 * including while the caller waited for the lock. Every successful call must
 * be paired with exactly one zvfs_fd_unlock_put(); a failed call must not be.
 * k_thread_abort() on a thread in between gives it no chance to call
 * zvfs_fd_unlock_put(), so the reference is not dropped and the slot is not
 * freed; read() and write() on any descriptor hold one for the length of the
 * call.
 *
 * @param fd File descriptor previously returned by zvfs_reserve_fd()
 * @param obj A pointer to a pointer variable to store the object pointer; written only on success
 * @param vtable A pointer to a pointer variable to store the vtable; written only on success
 *
 * @return Handle of the held descriptor, or NULL with errno set to EBADF and nothing held
 */
struct zvfs_fd_ref *zvfs_fd_get_locked(int fd, void **obj, const struct fd_op_vtable **vtable);

/**
 * @brief Unlock and drop a descriptor taken by zvfs_fd_get_locked().
 *
 * Must be called exactly once for each successful zvfs_fd_get_locked() call,
 * and for no other reason. If the descriptor was closed meanwhile, the last
 * reference frees its slot.
 *
 * @param ref Handle returned by zvfs_fd_get_locked()
 */
void zvfs_fd_unlock_put(struct zvfs_fd_ref *ref);

/**
 * @brief Hold a descriptor without locking it.
 *
 * For a caller that waits with the descriptor unlocked, such as poll(). The
 * slot is not freed or reused until zvfs_fd_put(), but close() can still close
 * the object, so take zvfs_fd_lock() for each call into it. Every
 * successful call must be paired with exactly one zvfs_fd_put().
 *
 * @param fd File descriptor previously returned by zvfs_reserve_fd()
 *
 * @return Handle of the held descriptor, or NULL with errno set to EBADF and nothing held
 */
struct zvfs_fd_ref *zvfs_fd_get(int fd);

/**
 * @brief Lock a descriptor held by zvfs_fd_get().
 *
 * Takes the descriptor's lock and no reference. Fails once close() has closed
 * the object or zvfs_free_fd() has freed the descriptor, including while the
 * caller waited for the lock, or when the descriptor has no object. Every
 * successful call must be paired with exactly one zvfs_fd_unlock(); a failed
 * call must not be.
 *
 * @param ref Handle returned by zvfs_fd_get() and not yet put
 * @param[out] obj Where to store the object pointer; written only on success
 * @param[out] vtable Where to store the vtable pointer; written only on success
 *
 * @retval 0 Locked, with @p obj and @p vtable written
 * @retval -1 Closed, freed or no object; errno is set to EBADF and the lock is not held
 */
int zvfs_fd_lock(struct zvfs_fd_ref *ref, void **obj, const struct fd_op_vtable **vtable);

/**
 * @brief Unlock a descriptor locked by zvfs_fd_lock().
 *
 * The descriptor stays held until zvfs_fd_put().
 *
 * @param ref Handle passed to the matching zvfs_fd_lock()
 */
void zvfs_fd_unlock(struct zvfs_fd_ref *ref);

/**
 * @brief Drop a descriptor held by zvfs_fd_get().
 *
 * @param ref Handle returned by zvfs_fd_get()
 */
void zvfs_fd_put(struct zvfs_fd_ref *ref);

/**
 * @brief Get the handle of a descriptor the caller holds.
 *
 * Returns the handle zvfs_fd_get() returned for @p fd, and takes no
 * reference. Checks nothing but the range of @p fd: on a descriptor the caller
 * does not hold, the handle must be used only with zvfs_fd_poll_closed().
 *
 * @param fd File descriptor held by the caller and not yet put, or one it put
 *	     after zvfs_fd_poll_closed() returned true or zvfs_fd_poll_enter()
 *	     returned false
 *
 * @return Handle of the descriptor, or NULL if @p fd is out of range
 */
struct zvfs_fd_ref *zvfs_fd_held(int fd);

/** A poll() call waiting on held descriptors, woken by their close(). */
struct zvfs_fd_poller {
	/** @cond INTERNAL_HIDDEN */
	struct k_poll_signal sig;
	/** @endcond */
};

/** The link of a poller into one held descriptor it waits on. */
struct zvfs_fd_waiter {
	/** @cond INTERNAL_HIDDEN */
	sys_snode_t node;
	struct zvfs_fd_poller *poller;
	/** @endcond */
};

/**
 * @brief Initialize a poller and the event close() signals for it.
 *
 * Available with CONFIG_ZVFS_POLL.
 *
 * @param poller The poller to initialize
 * @param[out] event The event to initialize, a K_POLL_TYPE_SIGNAL event for k_poll()
 */
void zvfs_fd_poller_init(struct zvfs_fd_poller *poller, struct k_poll_event *event);

/**
 * @brief Reset the signal of a poller.
 *
 * Call it before each round of zvfs_fd_poll_enter() calls, never between them
 * and the k_poll() call they precede. Available with CONFIG_ZVFS_POLL.
 *
 * @param poller A poller initialized with zvfs_fd_poller_init()
 */
void zvfs_fd_poller_reset(struct zvfs_fd_poller *poller);

/**
 * @brief Link a poller into a held descriptor.
 *
 * From then on, close() or zvfs_free_fd() of the descriptor raises the
 * poller's signal. Link it before the first zvfs_fd_poll_enter() on the
 * descriptor. Every call must be paired with exactly one
 * zvfs_fd_poll_wait_remove() before zvfs_fd_put(). Available with
 * CONFIG_ZVFS_POLL.
 *
 * @param ref Handle returned by zvfs_fd_get() and not yet put
 * @param poller A poller initialized with zvfs_fd_poller_init()
 * @param waiter The link to use; must stay valid until zvfs_fd_poll_wait_remove()
 */
void zvfs_fd_poll_wait_add(struct zvfs_fd_ref *ref, struct zvfs_fd_poller *poller,
			   struct zvfs_fd_waiter *waiter);

/**
 * @brief Unlink a poller from a held descriptor.
 *
 * After it returns, no close() or zvfs_free_fd() touches the link or its
 * poller. Available with CONFIG_ZVFS_POLL.
 *
 * @param ref Handle passed to the matching zvfs_fd_poll_wait_add()
 * @param waiter The link passed to that call
 */
void zvfs_fd_poll_wait_remove(struct zvfs_fd_ref *ref, struct zvfs_fd_waiter *waiter);

/**
 * @brief Count the caller in before it waits in k_poll() on a held descriptor.
 *
 * close() and zvfs_free_fd() do not close the object or free the descriptor
 * until every caller counted in has been counted out by zvfs_fd_poll_leave().
 * Call it before each k_poll() call that waits on the descriptor's object, and
 * zvfs_fd_poll_leave() right after that call returns. Available with
 * CONFIG_ZVFS_POLL.
 *
 * @param ref Handle returned by zvfs_fd_get() and not yet put
 *
 * @retval true Counted in
 * @retval false close() or zvfs_free_fd() has started on the descriptor; the
 *	   caller is not counted in and must not wait on its object
 */
bool zvfs_fd_poll_enter(struct zvfs_fd_ref *ref);

/**
 * @brief Check whether close() has started on a held descriptor.
 *
 * True once close() or zvfs_free_fd() has started on the descriptor, until its
 * number is reserved again. A caller that sees it after k_poll() returned
 * removes its link and puts its handle before zvfs_fd_poll_leave(), so close()
 * returns with the descriptor free. The caller may then call it again on the
 * same handle, holding no reference, to tell whether the number was reserved
 * again. Available with CONFIG_ZVFS_POLL.
 *
 * @param ref Handle passed to zvfs_fd_poll_enter()
 *
 * @retval true close() or zvfs_free_fd() has started on the descriptor, and its
 *	   number has not been reserved since
 * @retval false Neither has started, or the number has been reserved again
 */
bool zvfs_fd_poll_closed(struct zvfs_fd_ref *ref);

/**
 * @brief Count the caller out after k_poll() returned.
 *
 * Wakes a close() waiting for the last caller to leave. A caller that drops
 * the descriptor calls zvfs_fd_poll_wait_remove() and zvfs_fd_put() first and
 * this last: the descriptor is not freed until it has left. Available with
 * CONFIG_ZVFS_POLL.
 *
 * @param ref Handle passed to a zvfs_fd_poll_enter() that returned true
 */
void zvfs_fd_poll_leave(struct zvfs_fd_ref *ref);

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
 */
struct zvfs_stat {
	off_t size;
	uint32_t mode;
};

struct zvfs_pollfd {
	int fd;
	short events;
	short revents;
};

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
	ZFD_IOCTL_MMAP,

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

/**
 * @brief Open a file with a given name.
 *
 * Available with @kconfig{CONFIG_ZVFS_DEFAULT_FILE_VMETHODS}.
 *
 * @param name Name of the file
 * @param flags File access mode and creation flags (``ZVFS_O_*``), as for open()
 * @param mode File mode for a file created with ``ZVFS_O_CREAT``. Unused, as Zephyr file
 *             systems do not store file permissions.
 *
 * @return Index of newly created file descriptor on success, -1 on error with errno set.
 */
int zvfs_open(const char *name, int flags, int mode);

/**
 * @brief Get information about file.
 *
 * @param fd File descriptor index
 * @param buf Pointer to result structure
 *
 * @return 0 on success, -1 with errno set on error.
 */
int zvfs_fstat(int fd, struct zvfs_stat *buf);

/**
 * @brief Close file.
 *
 * @param fd File descriptor index
 *
 * @return 0 on success, -1 with errno set on error.
 */
int zvfs_close(int fd);

/**
 * @brief Read bytes from file.
 *
 * @param fd File descriptor index
 * @param buf Destination buffer
 * @param sz Number of bytes to read
 * @param from_offset Pointer to variable specifying starting position;
 * current offset will be used if NULL
 *
 * @return Number of bytes read successfully, or -1 with errno set on failure
 */
ssize_t zvfs_read(int fd, void *buf, size_t sz, const size_t *from_offset);

/**
 * @brief Write bytes to file.
 *
 * @param fd File descriptor index
 * @param buf Source buffer
 * @param sz Number of bytes to write
 * @param from_offset Pointer to variable specifying starting position;
 * current offset will be used if NULL
 *
 * @return Number of bytes written successfully, or -1 with errno set on failure
 */
ssize_t zvfs_write(int fd, const void *buf, size_t sz, const size_t *from_offset);

#ifdef CONFIG_ZVFS_DEFAULT_FILE_VMETHODS
int zvfs_ioctl_vmeth(void *obj, unsigned int request, va_list args);
int zvfs_close_vmeth(void *obj);
ssize_t zvfs_write_vmeth(void *obj, const void *buffer, size_t count);
ssize_t zvfs_read_vmeth(void *obj, void *buffer, size_t count);
#endif

/**
 * @brief Delete file or directory.
 *
 * @param path Path or name of file to be removed.
 *
 * @return 0 on success, -1 with errno set on error.
 */
int zvfs_unlink(const char *path);

/**
 * @brief Rename file or directory, moving it if necessary.
 *
 * @param old Current name
 * @param newp Target name
 *
 * @return 0 on success, -1 with errno set on error.
 */
int zvfs_rename(const char *old, const char *newp);

#ifdef __cplusplus
}
#endif

#include <zephyr/syscalls/fdtable.h>

#endif /* ZEPHYR_INCLUDE_SYS_FDTABLE_H_ */
