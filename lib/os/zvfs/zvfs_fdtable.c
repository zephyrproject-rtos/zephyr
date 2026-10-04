/*
 * Copyright (c) 2018 Linaro Limited
 * Copyright (c) 2024 Tenstorrent AI ULC
 * Copyright (c) 2025 Antmicro
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief File descriptor table
 *
 * This file provides generic file descriptor table implementation, suitable
 * for any I/O object implementing POSIX I/O semantics (i.e. read/write +
 * aux operations).
 */

#include <errno.h>
#include <string.h>
#include <stdio.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/fdtable.h>
#include <zephyr/sys/speculation.h>
#include <zephyr/internal/syscall_handler.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/fs/fs.h>

K_MEM_SLAB_DEFINE_TYPE(file_desc_slab, struct fs_file_t, ZVFS_OPEN_SIZE);

struct zvfs_fd_ref {
	void *obj;
	const struct fd_op_vtable *vtable;
	atomic_t refcount;
	struct k_mutex lock;
	struct k_condvar cond;
	size_t offset;
	uint32_t mode;
	/*
	 * Set once zvfs_close() has closed the object, or zvfs_free_fd() has freed
	 * the fd; the fd is gone from then on. Set before either drops the table's
	 * reference, and read again after z_fd_ref_live() moves refcount, so a
	 * reference taken after it is refused.
	 */
	atomic_t closing;
#if defined(CONFIG_ZVFS_POLL)
	sys_slist_t waiters;
	atomic_t poll_closed;
	atomic_t pollers;
	struct k_sem pollers_left;
#endif
};

#if defined(CONFIG_ZVFS_POLL)
#define FD_POLL_INITIALIZER(_fd)                                                                   \
	.pollers_left = Z_SEM_INITIALIZER(fdtable[_fd].pollers_left, 0, 1),
#else
#define FD_POLL_INITIALIZER(_fd)
#endif

#if defined(CONFIG_POSIX_DEVICE_IO)
static const struct fd_op_vtable stdinout_fd_op_vtable;

BUILD_ASSERT(ZVFS_OPEN_SIZE >= 3, "ZVFS_OPEN_SIZE >= 3 for CONFIG_POSIX_DEVICE_IO");
#endif /* defined(CONFIG_POSIX_DEVICE_IO) */

static struct zvfs_fd_ref fdtable[ZVFS_OPEN_SIZE] = {
#if defined(CONFIG_POSIX_DEVICE_IO)
	/*
	 * Predefine entries for stdin/stdout/stderr.
	 */
	{
		/* STDIN */
		.vtable = &stdinout_fd_op_vtable,
		.refcount = ATOMIC_INIT(1),
		.lock = Z_MUTEX_INITIALIZER(fdtable[0].lock),
		.cond = Z_CONDVAR_INITIALIZER(fdtable[0].cond),
		FD_POLL_INITIALIZER(0)
	},
	{
		/* STDOUT */
		.vtable = &stdinout_fd_op_vtable,
		.refcount = ATOMIC_INIT(1),
		.lock = Z_MUTEX_INITIALIZER(fdtable[1].lock),
		.cond = Z_CONDVAR_INITIALIZER(fdtable[1].cond),
		FD_POLL_INITIALIZER(1)
	},
	{
		/* STDERR */
		.vtable = &stdinout_fd_op_vtable,
		.refcount = ATOMIC_INIT(1),
		.lock = Z_MUTEX_INITIALIZER(fdtable[2].lock),
		.cond = Z_CONDVAR_INITIALIZER(fdtable[2].cond),
		FD_POLL_INITIALIZER(2)
	},
#else
	{0},
#endif
};

int zvfs_open(const char *name, int flags, struct fd_op_vtable *vtable)
{
	int rc, fd;
	struct fs_file_t *ptr = NULL;

	fd = zvfs_reserve_fd();
	if (fd < 0) {
		return -1;
	}

	rc = k_mem_slab_alloc(&file_desc_slab, (void **)&ptr, K_NO_WAIT);
	if (rc < 0) {
		rc = -EMFILE;
		goto out_err;
	}

	fs_file_t_init(ptr);

	rc = fs_open(ptr, name, flags);
	if (rc < 0) {
		goto out_err;
	}

	zvfs_finalize_fd(fd, ptr, vtable);

	goto out;

out_err:
	if (ptr != NULL) {
		k_mem_slab_free(&file_desc_slab, ptr);
	}

	zvfs_free_fd(fd);
	errno = -rc;
	return -1;

out:
	return fd;
}

static K_MUTEX_DEFINE(fdtable_lock);

#if defined(CONFIG_ZVFS_POLL)
static struct k_spinlock fd_waiters_lock;
#endif

static int z_fd_ref(int fd)
{
	return atomic_inc(&fdtable[fd].refcount) + 1;
}

static int z_fd_unref(struct zvfs_fd_ref *entry)
{
	atomic_val_t old_rc;

	/* Reference counter must be checked to avoid decrement refcount below
	 * zero causing file descriptor leak. Loop statement below executes
	 * atomic decrement if refcount value is grater than zero. Otherwise,
	 * refcount is not going to be written.
	 */
	for (;;) {
		old_rc = atomic_get(&entry->refcount);
		if (!old_rc) {
			return 0;
		}

		if (old_rc != 1) {
			if (atomic_cas(&entry->refcount, old_rc, old_rc - 1)) {
				return old_rc - 1;
			}
			continue;
		}

		/* zvfs_reserve_fd() must not take the slot before it is cleared. */
		(void)k_mutex_lock(&fdtable_lock, K_FOREVER);
		if (atomic_cas(&entry->refcount, 1, 0)) {
			entry->obj = NULL;
			entry->vtable = NULL;
			k_mutex_unlock(&fdtable_lock);
			return 0;
		}
		k_mutex_unlock(&fdtable_lock);
	}
}

static int z_fd_ref_live(struct zvfs_fd_ref *entry)
{
	atomic_val_t old_rc;

	do {
		old_rc = atomic_get(&entry->refcount);
		if ((old_rc == 0) || atomic_get(&entry->closing)) {
			errno = EBADF;
			return -1;
		}
	} while (!atomic_cas(&entry->refcount, old_rc, old_rc + 1));

	/* close() may have marked the slot while the reference was being taken. */
	if (atomic_get(&entry->closing)) {
		(void)z_fd_unref(entry);
		errno = EBADF;
		return -1;
	}

	return 0;
}

static int _find_fd_entry(void)
{
	int fd;

	for (fd = 0; fd < ARRAY_SIZE(fdtable); fd++) {
		if (!atomic_get(&fdtable[fd].refcount)) {
			return fd;
		}
	}

	errno = ENFILE;
	return -1;
}

static int _check_fd(int fd)
{
	if ((fd < 0) || (fd >= ARRAY_SIZE(fdtable))) {
		errno = EBADF;
		return -1;
	}

	fd = k_array_index_sanitize(fd, ARRAY_SIZE(fdtable));

	if (!atomic_get(&fdtable[fd].refcount) || atomic_get(&fdtable[fd].closing)) {
		errno = EBADF;
		return -1;
	}

	return 0;
}

static int z_fd_lock_live(struct zvfs_fd_ref *entry)
{
	(void)k_mutex_lock(&entry->lock, K_FOREVER);
	if (atomic_get(&entry->closing) != 0) {
		k_mutex_unlock(&entry->lock);
		errno = EBADF;
		return -1;
	}

	return 0;
}

/*
 * Start a call on fd: hold its slot, so close() cannot free and reuse it until
 * z_fd_call_end(). With lock, also take the entry lock and check again once it
 * is held, since close() may have run while we waited for it.
 */
static struct zvfs_fd_ref *z_fd_call_begin(int fd, bool lock)
{
	struct zvfs_fd_ref *entry;

	if ((fd < 0) || (fd >= ARRAY_SIZE(fdtable))) {
		errno = EBADF;
		return NULL;
	}

	fd = k_array_index_sanitize(fd, ARRAY_SIZE(fdtable));
	entry = &fdtable[fd];

	if (z_fd_ref_live(entry) < 0) {
		return NULL;
	}

	if (lock && (z_fd_lock_live(entry) < 0)) {
		(void)z_fd_unref(entry);
		return NULL;
	}

	return entry;
}

static void z_fd_call_end(struct zvfs_fd_ref *entry, bool lock)
{
	if (lock) {
		k_mutex_unlock(&entry->lock);
	}

	(void)z_fd_unref(entry);
}

void *zvfs_get_fd_obj(int fd, const struct fd_op_vtable *vtable, int err)
{
	struct zvfs_fd_ref *entry;

	if (_check_fd(fd) < 0) {
		return NULL;
	}

	entry = &fdtable[fd];

	if ((vtable != NULL) && (entry->vtable != vtable)) {
		errno = err;
		return NULL;
	}

	return entry->obj;
}

static int z_get_fd_by_obj_and_vtable(void *obj, const struct fd_op_vtable *vtable)
{
	int fd;

	for (fd = 0; fd < ARRAY_SIZE(fdtable); fd++) {
		/* A closed fd kept by a running call may name an object since reused */
		if (fdtable[fd].obj == obj && fdtable[fd].vtable == vtable &&
		    !atomic_get(&fdtable[fd].closing)) {
			return fd;
		}
	}

	errno = ENFILE;
	return -1;
}

bool zvfs_get_obj_lock_and_cond(void *obj, const struct fd_op_vtable *vtable, struct k_mutex **lock,
				struct k_condvar **cond)
{
	int fd;
	struct zvfs_fd_ref *entry;

	fd = z_get_fd_by_obj_and_vtable(obj, vtable);
	if (_check_fd(fd) < 0) {
		return false;
	}

	entry = &fdtable[fd];

	if (lock) {
		*lock = &entry->lock;
	}

	if (cond) {
		*cond = &entry->cond;
	}

	return true;
}

void *zvfs_get_fd_obj_and_vtable(int fd, const struct fd_op_vtable **vtable, struct k_mutex **lock)
{
	struct zvfs_fd_ref *entry;

	if (_check_fd(fd) < 0) {
		return NULL;
	}

	entry = &fdtable[fd];
	*vtable = entry->vtable;

	if (lock != NULL) {
		*lock = &entry->lock;
	}

	return entry->obj;
}

struct zvfs_fd_ref *zvfs_fd_get_locked(int fd, void **obj, const struct fd_op_vtable **vtable)
{
	struct zvfs_fd_ref *entry;

	entry = z_fd_call_begin(fd, true);
	if (entry == NULL) {
		return NULL;
	}

	/* Reserved but not finalized, or an entry with no object (stdin/out/err). */
	if (entry->obj == NULL) {
		z_fd_call_end(entry, true);
		errno = EBADF;
		return NULL;
	}

	*obj = entry->obj;
	*vtable = entry->vtable;

	return entry;
}

void zvfs_fd_unlock_put(struct zvfs_fd_ref *ref)
{
	z_fd_call_end(ref, true);
}

struct zvfs_fd_ref *zvfs_fd_get(int fd)
{
	return z_fd_call_begin(fd, false);
}

int zvfs_fd_lock(struct zvfs_fd_ref *ref, void **obj, const struct fd_op_vtable **vtable)
{
	if (z_fd_lock_live(ref) < 0) {
		return -1;
	}

	if (ref->obj == NULL) {
		k_mutex_unlock(&ref->lock);
		errno = EBADF;
		return -1;
	}

	*obj = ref->obj;
	*vtable = ref->vtable;

	return 0;
}

void zvfs_fd_unlock(struct zvfs_fd_ref *ref)
{
	k_mutex_unlock(&ref->lock);
}

void zvfs_fd_put(struct zvfs_fd_ref *ref)
{
	z_fd_call_end(ref, false);
}

struct zvfs_fd_ref *zvfs_fd_held(int fd)
{
	if ((fd < 0) || (fd >= ARRAY_SIZE(fdtable))) {
		return NULL;
	}

	return &fdtable[k_array_index_sanitize(fd, ARRAY_SIZE(fdtable))];
}

static void z_fd_poll_close(struct zvfs_fd_ref *entry)
{
#if defined(CONFIG_ZVFS_POLL)
	struct zvfs_fd_waiter *waiter;
	k_spinlock_key_t key;

	if (atomic_set(&entry->poll_closed, 1) != 0) {
		return;
	}

	key = k_spin_lock(&fd_waiters_lock);
	SYS_SLIST_FOR_EACH_CONTAINER(&entry->waiters, waiter, node) {
		(void)k_poll_signal_raise(&waiter->poller->signal, 0);
	}
	k_spin_unlock(&fd_waiters_lock, key);

	while (atomic_get(&entry->pollers) != 0) {
		(void)k_sem_take(&entry->pollers_left, K_FOREVER);
	}
#else
	ARG_UNUSED(entry);
#endif
}

#if defined(CONFIG_ZVFS_POLL)
void zvfs_fd_poller_init(struct zvfs_fd_poller *poller, struct k_poll_event *event)
{
	k_poll_signal_init(&poller->signal);
	k_poll_event_init(event, K_POLL_TYPE_SIGNAL, K_POLL_MODE_NOTIFY_ONLY, &poller->signal);
}

void zvfs_fd_poller_reset(struct zvfs_fd_poller *poller)
{
	k_poll_signal_reset(&poller->signal);
}

void zvfs_fd_poll_wait_add(struct zvfs_fd_ref *ref, struct zvfs_fd_poller *poller,
			   struct zvfs_fd_waiter *waiter)
{
	k_spinlock_key_t key;

	waiter->poller = poller;

	key = k_spin_lock(&fd_waiters_lock);
	sys_slist_append(&ref->waiters, &waiter->node);
	k_spin_unlock(&fd_waiters_lock, key);
}

void zvfs_fd_poll_wait_remove(struct zvfs_fd_ref *ref, struct zvfs_fd_waiter *waiter)
{
	k_spinlock_key_t key;

	key = k_spin_lock(&fd_waiters_lock);
	(void)sys_slist_find_and_remove(&ref->waiters, &waiter->node);
	k_spin_unlock(&fd_waiters_lock, key);
}

void zvfs_fd_poll_leave(struct zvfs_fd_ref *ref)
{
	if ((atomic_dec(&ref->pollers) == 1) && (atomic_get(&ref->poll_closed) != 0)) {
		k_sem_give(&ref->pollers_left);
	}
}

bool zvfs_fd_poll_enter(struct zvfs_fd_ref *ref)
{
	(void)atomic_inc(&ref->pollers);

	if (atomic_get(&ref->poll_closed) != 0) {
		zvfs_fd_poll_leave(ref);
		return false;
	}

	return true;
}
#endif

int zvfs_reserve_fd(void)
{
	int fd;

	(void)k_mutex_lock(&fdtable_lock, K_FOREVER);

	fd = _find_fd_entry();
	if (fd >= 0) {
		fdtable[fd].obj = NULL;
		fdtable[fd].vtable = NULL;
		fdtable[fd].offset = 0;
		k_mutex_init(&fdtable[fd].lock);
		k_condvar_init(&fdtable[fd].cond);
		(void)atomic_clear(&fdtable[fd].closing);
#if defined(CONFIG_ZVFS_POLL)
		sys_slist_init(&fdtable[fd].waiters);
		(void)k_sem_init(&fdtable[fd].pollers_left, 0, 1);
		(void)atomic_clear(&fdtable[fd].poll_closed);
		(void)atomic_clear(&fdtable[fd].pollers);
#endif
		/* Mark entry as used, zvfs_finalize_fd() will fill it in. */
		(void)z_fd_ref(fd);
	}

	k_mutex_unlock(&fdtable_lock);

	return fd;
}

void zvfs_finalize_typed_fd(int fd, void *obj, const struct fd_op_vtable *vtable, uint32_t mode)
{
	/* Assumes fd was already bounds-checked. */
#ifdef CONFIG_USERSPACE
	/* descriptor context objects are inserted into the table when they
	 * are ready for use. Mark the object as initialized and grant the
	 * caller (and only the caller) access.
	 *
	 * This call is a no-op if obj is invalid or points to something
	 * not a kernel object.
	 */
	k_object_recycle(obj);
#endif
	fdtable[fd].obj = obj;
	fdtable[fd].vtable = vtable;
	fdtable[fd].mode = mode;

	/* Let the object know about the lock just in case it needs it
	 * for something. For BSD sockets, the lock is used with condition
	 * variables to avoid keeping the lock for a long period of time.
	 */
	if (vtable && vtable->ioctl) {
		int prev_errno = errno;

		(void)zvfs_fdtable_call_ioctl(vtable, obj, ZFD_IOCTL_SET_LOCK, &fdtable[fd].lock);
		if ((prev_errno != EOPNOTSUPP) && (errno == EOPNOTSUPP)) {
			/* restore backed-up errno value if the backend does not support locking */
			errno = prev_errno;
		}
	}
}

void zvfs_free_fd(int fd)
{
	/* Assumes fd was already bounds-checked. */
	z_fd_poll_close(&fdtable[fd]);
	(void)atomic_set(&fdtable[fd].closing, 1);
	(void)z_fd_unref(&fdtable[fd]);
}

int zvfs_alloc_fd(void *obj, const struct fd_op_vtable *vtable)
{
	int fd;

	fd = zvfs_reserve_fd();
	if (fd >= 0) {
		zvfs_finalize_fd(fd, obj, vtable);
	}

	return fd;
}

static bool supports_pread_pwrite(uint32_t mode)
{
	switch (mode & ZVFS_MODE_IFMT) {
	case ZVFS_MODE_IFSHM:
		return true;
	default:
		return false;
	}
}

static ssize_t zvfs_rw(int fd, void *buf, size_t sz, bool is_write, const size_t *from_offset)
{
	bool prw;
	ssize_t res;
	const size_t *off;
	struct zvfs_fd_ref *entry;

	entry = z_fd_call_begin(fd, true);
	if (entry == NULL) {
		return -1;
	}

	prw = supports_pread_pwrite(entry->mode);
	if (from_offset != NULL && !prw) {
		/*
		 * Seekable file types should support pread() / pwrite() and per-fd offset passing.
		 * Otherwise, it's a bug.
		 */
		errno = ENOTSUP;
		res = -1;
		goto unlock;
	}

	/* If there is no specified from_offset, then use the current offset of the fd */
	off = (from_offset == NULL) ? &entry->offset : from_offset;

	if (is_write) {
		if (entry->vtable->write_offs == NULL) {
			res = -1;
			errno = EIO;
		} else {
			res = entry->vtable->write_offs(entry->obj, buf, sz, *off);
		}
	} else {
		if (entry->vtable->read_offs == NULL) {
			res = -1;
			errno = EIO;
		} else {
			res = entry->vtable->read_offs(entry->obj, buf, sz, *off);
		}
	}
	if (res > 0 && prw && from_offset == NULL) {
		/*
		 * only update the fd offset when from_offset is not specified
		 * See pread() / pwrite()
		 */
		entry->offset += res;
	}

unlock:
	z_fd_call_end(entry, true);

	return res;
}

ssize_t zvfs_read(int fd, void *buf, size_t sz, const size_t *from_offset)
{
	return zvfs_rw(fd, buf, sz, false, from_offset);
}

ssize_t zvfs_write(int fd, const void *buf, size_t sz, const size_t *from_offset)
{
	return zvfs_rw(fd, (void *)buf, sz, true, from_offset);
}

int zvfs_close(int fd)
{
	int res = 0;
	struct zvfs_fd_ref *entry;

	entry = z_fd_call_begin(fd, true);
	if (entry == NULL) {
		return -1;
	}

	z_fd_poll_close(entry);

	if (entry->vtable->close != NULL) {
		/* close() is optional - e.g. stdinout_fd_op_vtable */
		if ((entry->mode & ZVFS_MODE_IFSOCK) != 0U) {
			/* Network socket needs to know socket number so pass
			 * it via close2() call.
			 */
			res = entry->vtable->close2(entry->obj, fd);
			zvfs_socket_close_hook(fd);
		} else {
			res = entry->vtable->close(entry->obj);
		}
	}

	/* Only now, so that the object's own close can still look up its fd. */
	(void)atomic_set(&entry->closing, 1);
	(void)z_fd_unref(entry);
	z_fd_call_end(entry, true);

	return res;
}

FILE *zvfs_fdopen(int fd, const char *mode)
{
	ARG_UNUSED(mode);

	if (_check_fd(fd) < 0) {
		return NULL;
	}

	return (FILE *)&fdtable[fd];
}

int zvfs_fileno(FILE *file)
{
	if (!IS_ARRAY_ELEMENT(fdtable, file)) {
		errno = EBADF;
		return -1;
	}

	return (struct zvfs_fd_ref *)file - fdtable;
}

int zvfs_fstat(int fd, struct zvfs_stat *buf)
{
	int res;
	struct zvfs_fd_ref *entry;

	entry = z_fd_call_begin(fd, false);
	if (entry == NULL) {
		return -1;
	}

	res = zvfs_fdtable_call_ioctl(entry->vtable, entry->obj, ZFD_IOCTL_STAT, buf);
	z_fd_call_end(entry, false);

	return res;
}

int zvfs_fsync(int fd)
{
	int res;
	struct zvfs_fd_ref *entry;

	entry = z_fd_call_begin(fd, false);
	if (entry == NULL) {
		return -1;
	}

	res = zvfs_fdtable_call_ioctl(entry->vtable, entry->obj, ZFD_IOCTL_FSYNC);
	z_fd_call_end(entry, false);

	return res;
}

static inline off_t zvfs_lseek_wrap(struct zvfs_fd_ref *entry, int cmd, ...)
{
	off_t res;
	va_list args;

	__ASSERT_NO_MSG(IS_ARRAY_ELEMENT(fdtable, entry));

	va_start(args, cmd);
	res = entry->vtable->ioctl(entry->obj, cmd, args);
	va_end(args);
	if (res >= 0) {
		switch (entry->mode & ZVFS_MODE_IFMT) {
		case ZVFS_MODE_IFDIR:
		case ZVFS_MODE_IFBLK:
		case ZVFS_MODE_IFSHM:
		case ZVFS_MODE_IFREG:
			entry->offset = res;
			break;
		default:
			break;
		}
	}

	return res;
}

off_t zvfs_lseek(int fd, off_t offset, int whence)
{
	off_t res;
	struct zvfs_fd_ref *entry;

	entry = z_fd_call_begin(fd, true);
	if (entry == NULL) {
		return -1;
	}

	res = zvfs_lseek_wrap(entry, ZFD_IOCTL_LSEEK, offset, whence, entry->offset);
	z_fd_call_end(entry, true);

	return res;
}

int zvfs_fcntl(int fd, int cmd, va_list args)
{
	int res;
	struct zvfs_fd_ref *entry;

	entry = z_fd_call_begin(fd, false);
	if (entry == NULL) {
		return -1;
	}

	/* The rest of commands are per-fd, handled by ioctl vmethod. */
	res = entry->vtable->ioctl(entry->obj, cmd, args);
	z_fd_call_end(entry, false);

	return res;
}

static inline int zvfs_ftruncate_wrap(struct zvfs_fd_ref *entry, int cmd, ...)
{
	int res;
	va_list args;

	__ASSERT_NO_MSG(IS_ARRAY_ELEMENT(fdtable, entry));

	va_start(args, cmd);
	res = entry->vtable->ioctl(entry->obj, cmd, args);
	va_end(args);

	return res;
}

int zvfs_ftruncate(int fd, off_t length)
{
	int res;
	struct zvfs_fd_ref *entry;

	entry = z_fd_call_begin(fd, true);
	if (entry == NULL) {
		return -1;
	}

	res = zvfs_ftruncate_wrap(entry, ZFD_IOCTL_TRUNCATE, length);
	z_fd_call_end(entry, true);

	return res;
}

int zvfs_ioctl(int fd, unsigned long request, va_list args)
{
	int res;
	struct zvfs_fd_ref *entry;

	entry = z_fd_call_begin(fd, false);
	if (entry == NULL) {
		return -1;
	}

	res = entry->vtable->ioctl(entry->obj, request, args);
	z_fd_call_end(entry, false);

	return res;
}

int zvfs_unlink(const char *path)
{
	int res = fs_unlink(path);

	if (res < 0) {
		errno = -res;
		return -1;
	}
	return 0;
}

int zvfs_rename(const char *old, const char *newp)
{
	int res = fs_rename(old, newp);

	if (res < 0) {
		errno = -res;
		return -1;
	}
	return 0;
}

#if defined(CONFIG_POSIX_DEVICE_IO)
/*
 * fd operations for stdio/stdout/stderr
 */

int z_impl_zephyr_write_stdout(const char *buf, int nbytes);

static ssize_t stdinout_read_vmeth(void *obj, void *buffer, size_t count)
{
	return 0;
}

static ssize_t stdinout_write_vmeth(void *obj, const void *buffer, size_t count)
{
#if defined(CONFIG_PICOLIBC) || defined(CONFIG_NEWLIB_LIBC) || defined(CONFIG_ARCMWDT_LIBC)
	return z_impl_zephyr_write_stdout(buffer, count);
#else
	return 0;
#endif
}

static int stdinout_ioctl_vmeth(void *obj, unsigned int request, va_list args)
{
	errno = EINVAL;
	return -1;
}

static const struct fd_op_vtable stdinout_fd_op_vtable = {
	.read = stdinout_read_vmeth,
	.write = stdinout_write_vmeth,
	.ioctl = stdinout_ioctl_vmeth,
};

#endif /* defined(CONFIG_POSIX_DEVICE_IO) */
