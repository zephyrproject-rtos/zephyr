/*
 * Copyright © 2021, Keith Packard <keithp@keithp.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "picolibc-hooks.h"

static LIBC_DATA int (*_stdout_hook)(int);

int z_impl_zephyr_fputc(int a, FILE *out)
{
	(*_stdout_hook)(a);
	ARG_UNUSED(out);
	return 0;
}

int z_impl_zephyr_write_stdout(const void *buffer, int nbytes)
{
	const char *buf = buffer;

	for (int i = 0; i < nbytes; i++) {
		(*_stdout_hook)(*(buf + i));
	}
	return nbytes;
}

#ifdef CONFIG_USERSPACE
static inline int z_vrfy_zephyr_write_stdout(const void *buf, int nbytes)
{
	K_OOPS(K_SYSCALL_MEMORY_READ(buf, nbytes));
	return z_impl_zephyr_write_stdout(buf, nbytes);
}
#include <zephyr/syscalls/zephyr_write_stdout_mrsh.c>
#endif

#ifdef CONFIG_USERSPACE
static inline int z_vrfy_zephyr_fputc(int c, FILE *stream)
{
	return z_impl_zephyr_fputc(c, stream);
}
#include <zephyr/syscalls/zephyr_fputc_mrsh.c>
#endif

#ifdef CONFIG_ZVFS_RESERVE_STDIO_FDS
/*
 * The standard streams operate on the reserved descriptors 0..2 so that
 * dup2()'ed redirections (pipes, files) apply to stdio output as well; the
 * default descriptors refer to the console.
 *
 * The FILE objects are the image's, shared by every process. A process that
 * sets the buffering of a standard stream with setvbuf() gets a buffered
 * stream of its own over the descriptor, kept in its process state; the
 * shared stream forwards to it. Without one, the streams are unbuffered.
 */
#include <stdio-bufio.h>
#include <zephyr/sys/mutex.h>
#include <zephyr/sys/process_state.h>
#include <zephyr/sys/zvfs.h>

#if PROCESS_STATE_SUPPORTED
static ssize_t stdio_read(int fd, void *buf, size_t sz)
{
	return zvfs_read(fd, buf, sz);
}

static ssize_t stdio_write(int fd, const void *buf, size_t sz)
{
	return zvfs_write(fd, buf, sz);
}

static __off_t stdio_lseek(int fd, __off_t offset, int whence)
{
	return zvfs_lseek(fd, offset, whence);
}

struct process_stdio {
	FILE *stream[3];
	/*
	 * one lock per stream, in user memory and without an owner: no system call when
	 * uncontended. No stream operation reenters its own stream.
	 */
	struct sys_mutex lock[3];
};

/* the calling process's own stream over descriptor fd, made on request */
static FILE *stdio_process_stream(int fd, bool create)
{
	struct process_state *lp = process_state_get();
	struct process_stdio *ps;
	struct __file_bufio *bf;

	if (lp == NULL) {
		return NULL;
	}
	ps = lp->slot[PROCESS_STATE_SLOT_STDIO];
	if ((ps != NULL) && (ps->stream[fd] != NULL)) {
		return ps->stream[fd];
	}
	if (!create) {
		return NULL;
	}
	process_state_lock(lp);
	ps = lp->slot[PROCESS_STATE_SLOT_STDIO];
	if (ps == NULL) {
		ps = calloc(1, sizeof(*ps));
		for (int i = 0; (ps != NULL) && (i < ARRAY_SIZE(ps->lock)); i++) {
			(void)sys_mutex_init_ext(&ps->lock[i], K_MUTEX_NORMAL);
		}
		lp->slot[PROCESS_STATE_SLOT_STDIO] = ps;
	}
	if ((ps != NULL) && (ps->stream[fd] == NULL)) {
		bf = malloc(sizeof(*bf));
		if (bf != NULL) {
			/* members FDEV_SETUP_BUFIO does not name start at zero */
			*bf = (struct __file_bufio)FDEV_SETUP_BUFIO(fd, NULL, 0, stdio_read,
								    stdio_write, stdio_lseek, NULL,
								    (fd == 0) ? __SRD : __SWR, 0);
#ifdef __STDIO_BUFIO_LOCKING
			/*
			 * ps->lock[fd] serializes the stream. picolibc's own lock would be a kernel
			 * object, which a forked child would share with this process.
			 */
			bf->lock = &z_picolibc_lock_none;
#endif
			ps->stream[fd] = (FILE *)bf;
		}
	}
	process_state_unlock(lp);

	return (ps != NULL) ? ps->stream[fd] : NULL;
}

/* the lock of the calling process's own stream over fd, which exists when it is called */
static struct sys_mutex *stdio_process_lock(int fd)
{
	struct process_state *lp = process_state_get();
	struct process_stdio *ps = lp->slot[PROCESS_STATE_SLOT_STDIO];

	return &ps->lock[fd];
}
#else
static FILE *stdio_process_stream(int fd, bool create)
{
	ARG_UNUSED(fd);
	ARG_UNUSED(create);

	return NULL;
}

static struct sys_mutex *stdio_process_lock(int fd)
{
	ARG_UNUSED(fd);

	return NULL;
}
#endif /* PROCESS_STATE_SUPPORTED */

/*
 * __bufio_put() under the process's lock: picolibc's own lock of the stream is a kernel
 * mutex, two system calls per character in user mode.
 */
static int stdio_bufio_put(char c, FILE *f)
{
	struct __file_bufio *bf = (struct __file_bufio *)f;

	if (__bufio_setdir_locked(f, __SWR) < 0) {
		return _FDEV_ERR;
	}
	bf->buf[bf->len++] = c;
	/* flush if full, or on a newline when line buffered */
	if ((bf->len >= bf->size) || ((c == '\n') && ((bf->bflags & __BLBF) != 0))) {
		if (__bufio_flush_locked(f) < 0) {
			return _FDEV_ERR;
		}
	}

	return (unsigned char)c;
}

static int stdio_put(int fd, char a)
{
	FILE *f = stdio_process_stream(fd, false);

	if (f != NULL) {
		struct sys_mutex *lock = stdio_process_lock(fd);
		int ret;

		(void)sys_mutex_lock(lock, K_FOREVER);
		ret = stdio_bufio_put(a, f);
		(void)sys_mutex_unlock(lock);

		return ret;
	}

	return (zvfs_write(fd, &a, 1) == 1) ? 0 : _FDEV_ERR;
}

static int stdio_get(int fd)
{
	FILE *f = stdio_process_stream(fd, false);
	char a;
	ssize_t ret;

	if (f != NULL) {
		struct sys_mutex *lock = stdio_process_lock(fd);
		int c;

		(void)sys_mutex_lock(lock, K_FOREVER);
		c = __bufio_get(f);
		(void)sys_mutex_unlock(lock);

		return c;
	}
	ret = zvfs_read(fd, &a, 1);

	return (ret == 1) ? (int)(unsigned char)a : ((ret == 0) ? _FDEV_EOF : _FDEV_ERR);
}

static int stdio_flush(int fd)
{
	FILE *f = stdio_process_stream(fd, false);

	struct sys_mutex *lock;
	int ret;

	if (f == NULL) {
		return 0;
	}
	lock = stdio_process_lock(fd);
	(void)sys_mutex_lock(lock, K_FOREVER);
	ret = __bufio_flush(f);
	(void)sys_mutex_unlock(lock);

	return ret;
}

static int stdio_setvbuf(int fd, char *buf, int mode, size_t size)
{
	FILE *f = stdio_process_stream(fd, true);
	int ret;

	if (f == NULL) {
		/* no stream of its own to buffer: the shared stream is unbuffered */
		return (mode == _IONBF) ? 0 : -1;
	}
	if ((buf == NULL) && (size == 0) && (mode != _IONBF)) {
		size = BUFSIZ;
	}

	(void)sys_mutex_lock(stdio_process_lock(fd), K_FOREVER);
	ret = __bufio_setvbuf(f, buf, mode, size);
	(void)sys_mutex_unlock(stdio_process_lock(fd));

	return ret;
}

#define STDIO_STREAM(name, fd, rw)                                                                 \
	static int name##_put(char a, FILE *f)                                                     \
	{                                                                                          \
		ARG_UNUSED(f);                                                                     \
		return stdio_put(fd, a);                                                           \
	}                                                                                          \
	static int name##_get(FILE *f)                                                             \
	{                                                                                          \
		ARG_UNUSED(f);                                                                     \
		return stdio_get(fd);                                                              \
	}                                                                                          \
	static int name##_flush(FILE *f)                                                           \
	{                                                                                          \
		ARG_UNUSED(f);                                                                     \
		return stdio_flush(fd);                                                            \
	}                                                                                          \
	static int name##_setvbuf(FILE *f, char *buf, int mode, size_t size)                       \
	{                                                                                          \
		ARG_UNUSED(f);                                                                     \
		return stdio_setvbuf(fd, buf, mode, size);                                         \
	}                                                                                          \
	static LIBC_DATA struct __file_ext name = FDEV_SETUP_EXT(                                  \
		name##_put, name##_get, name##_flush, NULL, NULL, name##_setvbuf, rw)

STDIO_STREAM(__stdin, 0, _FDEV_SETUP_READ);
STDIO_STREAM(__stdout, 1, _FDEV_SETUP_WRITE);
STDIO_STREAM(__stderr, 2, _FDEV_SETUP_WRITE);

FILE *const stdin = &__stdin.cfile.file;
FILE *const stdout = &__stdout.cfile.file;
FILE *const stderr = &__stderr.cfile.file;
#else /* CONFIG_ZVFS_RESERVE_STDIO_FDS */
static int picolibc_put(char a, FILE *f)
{
	zephyr_fputc(a, f);
	return 0;
}

static LIBC_DATA FILE __stdout = FDEV_SETUP_STREAM(picolibc_put, NULL, NULL, 0);
static LIBC_DATA FILE __stdin = FDEV_SETUP_STREAM(NULL, NULL, NULL, 0);

#ifdef __strong_reference
#define STDIO_ALIAS(x) __strong_reference(stdout, x);
#else
#define STDIO_ALIAS(x) FILE *const x = &__stdout;
#endif

FILE *const stdin = &__stdin;
FILE *const stdout = &__stdout;
STDIO_ALIAS(stderr);
#endif /* CONFIG_ZVFS_RESERVE_STDIO_FDS */

#ifndef CONFIG_PICOLIBC_USE_MODULE
/*
 * The toolchain's tinystdio dereferences a null stream. It keeps no list of
 * open streams, so flushing them all is flushing the standard output streams,
 * which is what the module build's tinystdio-fflush-null.patch does.
 */
int fflush(FILE *stream)
{
	if (stream == NULL) {
		return ((fflush(stdout) != 0) || (fflush(stderr) != 0)) ? EOF : 0;
	}

	return (stream->flush != NULL) ? stream->flush(stream) : 0;
}
#endif /* CONFIG_PICOLIBC_USE_MODULE */

void __stdout_hook_install(int (*hook)(int c))
{
	_stdout_hook = hook;
#ifndef CONFIG_ZVFS_RESERVE_STDIO_FDS
	__stdout.flags |= _FDEV_SETUP_WRITE;
#endif
}

void __stdin_hook_install(unsigned char (*hook)(void))
{
#ifndef CONFIG_ZVFS_RESERVE_STDIO_FDS
	__stdin.get = (int (*)(FILE *)) hook;
	__stdin.flags |= _FDEV_SETUP_READ;
#endif
	ARG_UNUSED(hook);
}
