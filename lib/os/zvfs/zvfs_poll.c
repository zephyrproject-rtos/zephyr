/*
 * Copyright (c) 2017-2018 Linaro Limited
 * Copyright (c) 2021 Nordic Semiconductor
 * Copyright (c) 2023 Arm Limited (or its affiliates). All rights reserved.
 * Copyright (c) 2024 Tenstorrent AI ULC
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/internal/syscall_handler.h>
#include <zephyr/sys/fdtable.h>
#include <zephyr/sys/math_extras.h>
#include <zephyr/sys/speculation.h>

#if defined(CONFIG_NET_SOCKETS_SOCKOPT_TLS)
bool net_socket_is_tls(void *obj);
#else
#define net_socket_is_tls(obj) false
#endif

#define ZVFS_POLL_EVENTS_MAX \
	(CONFIG_ZVFS_POLL_MAX + MIN(CONFIG_ZVFS_POLL_MAX, CONFIG_ZVFS_POLL_EXTRA_EVENTS))

#define ZVFS_POLL_FD_WORDS DIV_ROUND_UP(ZVFS_OPEN_SIZE, NUM_BITS(uint32_t))

#define ZVFS_POLL_WAITERS_MAX MIN(ZVFS_POLL_EVENTS_MAX, ZVFS_OPEN_SIZE)

BUILD_ASSERT(ZVFS_OPEN_SIZE <= (UINT16_MAX + 1), "pev_owner holds an fd in a uint16_t");

static void zvfs_poll_put(uint32_t *held, int fd)
{
	sys_bitfield_clear_bit((mem_addr_t)held, fd);
	zvfs_fd_put(zvfs_fd_held(fd));
}

static int zvfs_poll_fd(size_t word, uint32_t bits)
{
	return (int)(word * NUM_BITS(uint32_t)) + u32_count_trailing_zeros(bits);
}

static void zvfs_poll_put_word(uint32_t *held, size_t word, uint32_t bits)
{
	while (bits != 0U) {
		int fd = zvfs_poll_fd(word, bits);

		bits &= bits - 1U;
		zvfs_poll_put(held, fd);
	}
}

static void zvfs_poll_put_all(uint32_t *held)
{
	for (size_t w = 0U; w < ZVFS_POLL_FD_WORDS; w++) {
		zvfs_poll_put_word(held, w, held[w]);
	}
}

static bool zvfs_poll_enter(const uint32_t *armed, uint32_t *held, uint32_t *closed,
			    struct zvfs_fd_waiter *waiter)
{
	bool entered = true;

	for (size_t w = 0U; w < ZVFS_POLL_FD_WORDS; w++) {
		uint32_t bits = armed[w];

		while (bits != 0U) {
			int fd = zvfs_poll_fd(w, bits);
			struct zvfs_fd_ref *ref = zvfs_fd_held(fd);

			bits &= bits - 1U;
			if (sys_bitfield_test_bit((mem_addr_t)held, fd) != 0) {
				if (!zvfs_fd_poll_enter(ref)) {
					zvfs_fd_poll_wait_remove(ref, waiter);
					zvfs_poll_put(held, fd);
					sys_bitfield_set_bit((mem_addr_t)closed, fd);
					entered = false;
				}
			}
			waiter++;
		}
	}

	return entered;
}

static void zvfs_poll_ignore_closed(struct k_poll_event *events, const uint16_t *owner, int count,
				    const uint32_t *closed)
{
	for (int i = 0; i < count; i++) {
		if (sys_bitfield_test_bit((mem_addr_t)closed, owner[i]) != 0) {
			events[i].type = K_POLL_TYPE_IGNORE;
		}
	}
}

static void zvfs_poll_leave_closed(const uint32_t *armed, uint32_t *held, uint32_t *closed,
				   struct zvfs_fd_waiter *waiter)
{
	for (size_t w = 0U; w < ZVFS_POLL_FD_WORDS; w++) {
		uint32_t bits = armed[w];

		while (bits != 0U) {
			int fd = zvfs_poll_fd(w, bits);
			struct zvfs_fd_ref *ref = zvfs_fd_held(fd);

			bits &= bits - 1U;
			if (sys_bitfield_test_bit((mem_addr_t)held, fd) != 0) {
				if (zvfs_fd_poll_closed(ref)) {
					zvfs_fd_poll_wait_remove(ref, waiter);
					zvfs_poll_put(held, fd);
					sys_bitfield_set_bit((mem_addr_t)closed, fd);
				}
				zvfs_fd_poll_leave(ref);
			}
			waiter++;
		}
	}
}

static void zvfs_poll_wait_add(const uint32_t *armed, struct zvfs_fd_poller *poller,
			       struct zvfs_fd_waiter *waiter)
{
	for (size_t w = 0U; w < ZVFS_POLL_FD_WORDS; w++) {
		uint32_t bits = armed[w];

		while (bits != 0U) {
			int fd = zvfs_poll_fd(w, bits);

			bits &= bits - 1U;
			zvfs_fd_poll_wait_add(zvfs_fd_held(fd), poller, waiter);
			waiter++;
		}
	}
}

static void zvfs_poll_wait_remove(const uint32_t *armed, const uint32_t *held,
				  struct zvfs_fd_waiter *waiter)
{
	for (size_t w = 0U; w < ZVFS_POLL_FD_WORDS; w++) {
		uint32_t bits = armed[w];

		while (bits != 0U) {
			int fd = zvfs_poll_fd(w, bits);

			bits &= bits - 1U;
			if (sys_bitfield_test_bit((mem_addr_t)held, fd) != 0) {
				zvfs_fd_poll_wait_remove(zvfs_fd_held(fd), waiter);
			}
			waiter++;
		}
	}
}

int zvfs_poll_internal(struct zvfs_pollfd *fds, int nfds, k_timeout_t timeout)
{
	bool retry;
	int ret = 0;
	int i;
	struct zvfs_pollfd *pfd;
	struct k_poll_event poll_events[ZVFS_POLL_EVENTS_MAX + 1];
	struct k_poll_event *pev;
	struct k_poll_event *pev_end = poll_events + ZVFS_POLL_EVENTS_MAX;
	uint16_t pev_owner[ZVFS_POLL_EVENTS_MAX];
	int pev_count;
	struct zvfs_fd_poller poller;
	struct zvfs_fd_waiter waiters[ZVFS_POLL_WAITERS_MAX];
	uint32_t held[ZVFS_POLL_FD_WORDS] = {0U};
	uint32_t looked_up[ZVFS_POLL_FD_WORDS] = {0U};
	uint32_t armed[ZVFS_POLL_FD_WORDS] = {0U};
	uint32_t lock_failed[ZVFS_POLL_FD_WORDS] = {0U};
	uint32_t ready[ZVFS_POLL_FD_WORDS] = {0U};
	uint32_t released[ZVFS_POLL_FD_WORDS] = {0U};
	uint32_t closed[ZVFS_POLL_FD_WORDS] = {0U};
	const struct fd_op_vtable *vtable;
	k_timepoint_t end;
	bool offload = false;
	const struct fd_op_vtable *offl_vtable = NULL;
	void *offl_ctx = NULL;
	int saved_errno = errno;

	end = sys_timepoint_calc(timeout);

	pev = poll_events;
	for (pfd = fds, i = nfds; i--; pfd++) {
		struct k_poll_event *pev_start = pev;
		struct zvfs_fd_ref *ref = NULL;
		uint32_t idx = 0U;
		void *ctx;
		int result;

		/* Per POSIX, negative fd's are just ignored */
		if (pfd->fd < 0) {
			continue;
		}

		if (pfd->fd < ZVFS_OPEN_SIZE) {
			idx = k_array_index_sanitize(pfd->fd, ZVFS_OPEN_SIZE);

			if (sys_bitfield_test_and_set_bit((mem_addr_t)looked_up, idx) == 0) {
				if (zvfs_fd_get(pfd->fd) != NULL) {
					sys_bitfield_set_bit((mem_addr_t)held, idx);
				}
			}
			if (sys_bitfield_test_bit((mem_addr_t)held, idx) != 0) {
				ref = zvfs_fd_held(idx);
			}
		}

		if (ref == NULL) {
			/* Will set POLLNVAL in return loop */
			timeout = K_NO_WAIT;
			end = sys_timepoint_calc(timeout);
			continue;
		}

		if (zvfs_fd_lock(ref, &ctx, &vtable) < 0) {
			sys_bitfield_set_bit((mem_addr_t)lock_failed, idx);
			timeout = K_NO_WAIT;
			end = sys_timepoint_calc(timeout);
			continue;
		}

		result = zvfs_fdtable_call_poll_prepare(vtable, ctx, pfd, &pev, pev_end);
		if (result == -EALREADY) {
			/* If POLL_PREPARE returned with EALREADY, it means
			 * it already detected that some socket is ready. In
			 * this case, we still perform a k_poll to pick up
			 * as many events as possible, but without any wait.
			 */
			timeout = K_NO_WAIT;
			end = sys_timepoint_calc(timeout);
			sys_bitfield_set_bit((mem_addr_t)ready, idx);
			result = 0;
		} else if (result == -EXDEV) {
			/* If POLL_PREPARE returned EXDEV, it means
			 * it detected an offloaded socket.
			 * If offloaded socket is used with native TLS, the TLS
			 * wrapper for the offloaded poll will be used.
			 * In case the fds array contains a mixup of offloaded
			 * and non-offloaded sockets, the offloaded poll handler
			 * shall return an error.
			 */
			offload = true;
			if (offl_vtable == NULL || net_socket_is_tls(ctx)) {
				offl_vtable = vtable;
				offl_ctx = ctx;
			}

			result = 0;
		}

		zvfs_fd_unlock(ref);

		if (result < 0) {
			errno = -result;
			ret = -1;
			goto out;
		}

		if (pev_start < pev) {
			sys_bitfield_set_bit((mem_addr_t)armed, idx);
		}

		for (; pev_start < pev; pev_start++) {
			pev_owner[pev_start - poll_events] = (uint16_t)idx;
		}
	}

	pev_count = pev - poll_events;

	if (offload) {
		int poll_timeout;

		if (K_TIMEOUT_EQ(timeout, K_FOREVER)) {
			poll_timeout = SYS_FOREVER_MS;
		} else {
			poll_timeout = k_ticks_to_ms_floor32(timeout.ticks);
		}

		zvfs_poll_put_all(held);
		ret = zvfs_fdtable_call_poll_offload(offl_vtable, offl_ctx, fds, nfds,
						     poll_timeout);
		goto out;
	}

	for (size_t w = 0U; w < ZVFS_POLL_FD_WORDS; w++) {
		uint32_t drop = held[w] & ~armed[w] & (lock_failed[w] | ~ready[w]);

		released[w] |= drop & ~lock_failed[w];
		zvfs_poll_put_word(held, w, drop);
	}

	zvfs_fd_poller_init(&poller, &poll_events[pev_count]);
	zvfs_poll_wait_add(armed, &poller, waiters);

	timeout = sys_timepoint_timeout(end);

	do {
		zvfs_fd_poller_reset(&poller);
		if (!zvfs_poll_enter(armed, held, closed, waiters)) {
			zvfs_poll_ignore_closed(poll_events, pev_owner, pev_count, closed);
			timeout = K_NO_WAIT;
		}
		ret = k_poll(poll_events, pev_count + 1, timeout);
		zvfs_poll_leave_closed(armed, held, closed, waiters);

		/* EAGAIN when timeout expired, EINTR when cancelled (i.e. EOF) */
		if (ret != 0 && ret != -EAGAIN && ret != -EINTR) {
			errno = -ret;
			ret = -1;
			goto out_wait;
		}

		retry = false;
		ret = 0;

		pev = poll_events;
		for (pfd = fds, i = nfds; i--; pfd++) {
			struct zvfs_fd_ref *ref = NULL;
			bool lookup = false;
			bool reopened = false;
			bool locked = false;
			void *ctx;
			int result;

			pfd->revents = 0;

			if (pfd->fd < 0) {
				continue;
			}

			if (pfd->fd < ZVFS_OPEN_SIZE) {
				uint32_t idx = k_array_index_sanitize(pfd->fd, ZVFS_OPEN_SIZE);

				reopened = (sys_bitfield_test_bit((mem_addr_t)closed, idx) != 0) &&
					   !zvfs_fd_poll_closed(zvfs_fd_held(idx));
				lookup = (sys_bitfield_test_bit((mem_addr_t)released, idx) != 0);
				if (lookup) {
					ref = zvfs_fd_get(pfd->fd);
				}
				if (sys_bitfield_test_bit((mem_addr_t)held, idx) != 0) {
					ref = zvfs_fd_held(idx);
				}
			}

			if (ref != NULL) {
				locked = (zvfs_fd_lock(ref, &ctx, &vtable) == 0);
			}
			if (!locked) {
				bool invalid = true;

				if (lookup && (ref != NULL)) {
					zvfs_fd_put(ref);
				}

				while ((pev < poll_events + pev_count) &&
				       ((int)pev_owner[pev - poll_events] == pfd->fd)) {
					pev->type = K_POLL_TYPE_IGNORE;
					pev++;
				}

				if (reopened) {
					invalid = (zvfs_get_fd_obj(pfd->fd, NULL, 0) == NULL);
				}
				if (invalid) {
					pfd->revents = ZVFS_POLLNVAL;
					ret++;
				}
				continue;
			}

			result = zvfs_fdtable_call_poll_update(vtable, ctx, pfd, &pev);
			zvfs_fd_unlock(ref);

			if (lookup) {
				zvfs_fd_put(ref);
			}

			if (result == -EAGAIN) {
				retry = true;
				continue;
			} else if (result != 0) {
				errno = -result;
				ret = -1;
				goto out_wait;
			}

			if (pfd->revents != 0) {
				ret++;
			}
		}

		if (retry) {
			if (ret > 0) {
				break;
			}

			timeout = sys_timepoint_timeout(end);

			if (K_TIMEOUT_EQ(timeout, K_NO_WAIT)) {
				break;
			}
		}
	} while (retry);

out_wait:
	zvfs_poll_wait_remove(armed, held, waiters);
out:
	zvfs_poll_put_all(held);

	if (ret >= 0) {
		errno = saved_errno;
	}

	return ret;
}

int z_impl_zvfs_poll(struct zvfs_pollfd *fds, int nfds, int poll_timeout)
{
	k_timeout_t timeout;

	if (poll_timeout < 0) {
		timeout = K_FOREVER;
	} else {
		timeout = K_MSEC(poll_timeout);
	}

	return zvfs_poll_internal(fds, nfds, timeout);
}

#ifdef CONFIG_USERSPACE
static inline int z_vrfy_zvfs_poll(struct zvfs_pollfd *fds, int nfds, int timeout)
{
	struct zvfs_pollfd *fds_copy;
	size_t fds_size;
	int ret;

	/* Copy fds array from user mode */
	if (size_mul_overflow(nfds, sizeof(struct zvfs_pollfd), &fds_size)) {
		errno = EFAULT;
		return -1;
	}
	fds_copy = k_usermode_alloc_from_copy((void *)fds, fds_size);
	if (!fds_copy) {
		errno = ENOMEM;
		return -1;
	}

	ret = z_impl_zvfs_poll(fds_copy, nfds, timeout);

	if (ret >= 0) {
		k_usermode_to_copy((void *)fds, fds_copy, fds_size);
	}
	k_free(fds_copy);

	return ret;
}
#include <zephyr/syscalls/zvfs_poll_mrsh.c>
#endif
