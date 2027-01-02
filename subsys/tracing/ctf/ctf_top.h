/*
 * Copyright (c) 2018 Oticon A/S
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef SUBSYS_DEBUG_TRACING_CTF_TOP_H
#define SUBSYS_DEBUG_TRACING_CTF_TOP_H

#include <stddef.h>
#include <string.h>
#include <tracing_core.h>
#include <ctf_map.h>
#include <zephyr/tracing/tracing_format.h>
#include <zephyr/net/net_ip.h>

/* Limit strings to 20 bytes to optimize bandwidth */
#define CTF_MAX_STRING_LEN 20

/* Increase the string length to be able to store IPv4/6 address */
#if defined(CONFIG_NET_IPV6)
#define CTF_NET_MAX_STRING_LEN NET_INET6_ADDRSTRLEN
#else
#define CTF_NET_MAX_STRING_LEN CTF_MAX_STRING_LEN
#endif

/*
 * Obtain a field's size at compile-time.
 */
#define CTF_INTERNAL_FIELD_SIZE(x) + sizeof(x)

/*
 * Append a field to current event-packet.
 */
#define CTF_INTERNAL_FIELD_APPEND(x)                                                               \
	{                                                                                          \
		memcpy(epacket_cursor, &(x), sizeof(x));                                           \
		epacket_cursor += sizeof(x);                                                       \
	}

/*
 * Gather fields to a contiguous event-packet, then atomically emit.
 */
#define CTF_GATHER_FIELDS(...)                                                                     \
	{                                                                                          \
		uint8_t epacket[0 MAP(CTF_INTERNAL_FIELD_SIZE, ##__VA_ARGS__)];                    \
		uint8_t *epacket_cursor = &epacket[0];                                             \
                                                                                                   \
		MAP(CTF_INTERNAL_FIELD_APPEND, ##__VA_ARGS__)                                      \
		tracing_format_raw_data(epacket, sizeof(epacket));                                 \
	}

#ifdef CONFIG_TRACING_CTF_TIMESTAMP
#include <zephyr/timing/timing.h>

#ifdef CONFIG_TRACING_CTF_CONFIGURABLE_TIMESTAMP
uint64_t ctf_top_timestamp_get(void);
#else  /* CONFIG_TRACING_CTF_CONFIGURABLE_TIMESTAMP */
static inline uint64_t ctf_top_timestamp_get(void)
{
	return timing_ns_get();
}
#endif /* CONFIG_TRACING_CTF_CONFIGURABLE_TIMESTAMP */

#ifdef CONFIG_TRACING_SYSCALL
/* Reading the timestamp can issue a syscall (e.g. the run-time timer frequency
 * read with CONFIG_TIMER_READS_ITS_FREQUENCY_AT_RUNTIME). With syscall tracing
 * enabled that syscall's enter/exit hooks re-enter CTF_EVENT, which takes
 * another timestamp and recurses until the stack overflows. These guards mark
 * the CPU as emitting an event so the nested event is dropped; CTF events run
 * with interrupts locked, so a per-CPU flag needs no further synchronization.
 */
bool ctf_top_event_begin(void);
void ctf_top_event_end(void);
#else
#define ctf_top_event_begin() (false)
#define ctf_top_event_end()
#endif /* CONFIG_TRACING_SYSCALL */

#define CTF_EVENT(...)                                                                             \
	{                                                                                          \
		if (!is_tracing_enabled()) {                                                       \
			return;                                                                    \
		}                                                                                  \
		int key = irq_lock();                                                              \
		if (ctf_top_event_begin()) {                                                       \
			irq_unlock(key);                                                           \
			return;                                                                    \
		}                                                                                  \
		const uint16_t stream_id = 0;                                                      \
		uint16_t packet_size = 0;                                                          \
		const uint64_t tstamp = ctf_top_timestamp_get();                                   \
                                                                                                   \
		packet_size = 8 * (0 MAP(CTF_INTERNAL_FIELD_SIZE, stream_id, packet_size, tstamp,  \
					 ##__VA_ARGS__));                                          \
                                                                                                   \
		CTF_GATHER_FIELDS(stream_id, packet_size, tstamp, __VA_ARGS__)                     \
		ctf_top_event_end();                                                               \
		irq_unlock(key);                                                                   \
	}
#else
#define CTF_EVENT(...) {CTF_GATHER_FIELDS(__VA_ARGS__)}
#endif

/* Anonymous compound literal with 1 member. Legal since C99.
 * This permits us to take the address of literals, like so:
 *  &CTF_LITERAL(int, 1234)
 *
 * This may be required if a ctf_bottom layer uses memcpy.
 *
 * NOTE string literals already support address-of and sizeof,
 * so string literals should not be wrapped with CTF_LITERAL.
 */
#define CTF_LITERAL(type, value) ((type) { (type)(value) })

typedef enum {
	CTF_EVENT_THREAD_SWITCHED_OUT = 0x10,
	CTF_EVENT_THREAD_SWITCHED_IN = 0x11,
	CTF_EVENT_THREAD_PRIORITY_SET = 0x12,
	CTF_EVENT_THREAD_CREATE = 0x13,
	CTF_EVENT_THREAD_ABORT = 0x14,
	CTF_EVENT_THREAD_SUSPEND = 0x15,
	CTF_EVENT_THREAD_RESUME = 0x16,
	CTF_EVENT_THREAD_READY = 0x17,
	CTF_EVENT_THREAD_PENDING = 0x18,
	CTF_EVENT_THREAD_INFO = 0x19,
	CTF_EVENT_THREAD_NAME_SET = 0x1A,
	CTF_EVENT_ISR_ENTER = 0x1B,
	CTF_EVENT_ISR_EXIT = 0x1C,
	CTF_EVENT_ISR_EXIT_TO_SCHEDULER = 0x1D,
	CTF_EVENT_IDLE = 0x1E,
	CTF_EVENT_ID_START_CALL = 0x1F,
	CTF_EVENT_ID_END_CALL = 0x20,
	CTF_EVENT_SEMAPHORE_INIT = 0x21,
	CTF_EVENT_SEMAPHORE_GIVE_ENTER = 0x22,
	CTF_EVENT_SEMAPHORE_GIVE_EXIT = 0x23,
	CTF_EVENT_SEMAPHORE_TAKE_ENTER = 0x24,
	CTF_EVENT_SEMAPHORE_TAKE_BLOCKING = 0x25,
	CTF_EVENT_SEMAPHORE_TAKE_EXIT = 0x26,
	CTF_EVENT_SEMAPHORE_RESET = 0x27,
	CTF_EVENT_MUTEX_INIT = 0x28,
	CTF_EVENT_MUTEX_LOCK_ENTER = 0x29,
	CTF_EVENT_MUTEX_LOCK_BLOCKING = 0x2A,
	CTF_EVENT_MUTEX_LOCK_EXIT = 0x2B,
	CTF_EVENT_MUTEX_UNLOCK_ENTER = 0x2C,
	CTF_EVENT_MUTEX_UNLOCK_EXIT = 0x2D,
	CTF_EVENT_TIMER_INIT = 0x2E,
	CTF_EVENT_TIMER_START = 0x2F,
	CTF_EVENT_TIMER_STOP = 0x30,
	CTF_EVENT_TIMER_STATUS_SYNC_ENTER = 0x31,
	CTF_EVENT_TIMER_STATUS_SYNC_BLOCKING = 0x32,
	CTF_EVENT_TIMER_STATUS_SYNC_EXIT = 0x33,
	CTF_EVENT_THREAD_USER_MODE_ENTER = 0x34,
	CTF_EVENT_THREAD_WAKEUP = 0x35,
	CTF_EVENT_SOCKET_INIT = 0x36,
	CTF_EVENT_SOCKET_CLOSE_ENTER = 0x37,
	CTF_EVENT_SOCKET_CLOSE_EXIT = 0x38,
	CTF_EVENT_SOCKET_SHUTDOWN_ENTER = 0x39,
	CTF_EVENT_SOCKET_SHUTDOWN_EXIT = 0x3A,
	CTF_EVENT_SOCKET_BIND_ENTER = 0x3B,
	CTF_EVENT_SOCKET_BIND_EXIT = 0x3C,
	CTF_EVENT_SOCKET_CONNECT_ENTER = 0x3D,
	CTF_EVENT_SOCKET_CONNECT_EXIT = 0x3E,
	CTF_EVENT_SOCKET_LISTEN_ENTER = 0x3F,
	CTF_EVENT_SOCKET_LISTEN_EXIT = 0x40,
	CTF_EVENT_SOCKET_ACCEPT_ENTER = 0x41,
	CTF_EVENT_SOCKET_ACCEPT_EXIT = 0x42,
	CTF_EVENT_SOCKET_SENDTO_ENTER = 0x43,
	CTF_EVENT_SOCKET_SENDTO_EXIT = 0x44,
	CTF_EVENT_SOCKET_SENDMSG_ENTER = 0x45,
	CTF_EVENT_SOCKET_SENDMSG_EXIT = 0x46,
	CTF_EVENT_SOCKET_RECVFROM_ENTER = 0x47,
	CTF_EVENT_SOCKET_RECVFROM_EXIT = 0x48,
	CTF_EVENT_SOCKET_RECVMSG_ENTER = 0x49,
	CTF_EVENT_SOCKET_RECVMSG_EXIT = 0x4A,
	CTF_EVENT_SOCKET_FCNTL_ENTER = 0x4B,
	CTF_EVENT_SOCKET_FCNTL_EXIT = 0x4C,
	CTF_EVENT_SOCKET_IOCTL_ENTER = 0x4D,
	CTF_EVENT_SOCKET_IOCTL_EXIT = 0x4E,
	CTF_EVENT_SOCKET_POLL_ENTER = 0x4F,
	CTF_EVENT_SOCKET_POLL_VALUE = 0x50,
	CTF_EVENT_SOCKET_POLL_EXIT = 0x51,
	CTF_EVENT_SOCKET_GETSOCKOPT_ENTER = 0x52,
	CTF_EVENT_SOCKET_GETSOCKOPT_EXIT = 0x53,
	CTF_EVENT_SOCKET_SETSOCKOPT_ENTER = 0x54,
	CTF_EVENT_SOCKET_SETSOCKOPT_EXIT = 0x55,
	CTF_EVENT_SOCKET_GETPEERNAME_ENTER = 0x56,
	CTF_EVENT_SOCKET_GETPEERNAME_EXIT = 0x57,
	CTF_EVENT_SOCKET_GETSOCKNAME_ENTER = 0x58,
	CTF_EVENT_SOCKET_GETSOCKNAME_EXIT = 0x59,
	CTF_EVENT_SOCKET_SOCKETPAIR_ENTER = 0x5A,
	CTF_EVENT_SOCKET_SOCKETPAIR_EXIT = 0x5B,
	CTF_EVENT_NET_RECV_DATA_ENTER = 0x5C,
	CTF_EVENT_NET_RECV_DATA_EXIT = 0x5D,
	CTF_EVENT_NET_SEND_DATA_ENTER = 0x5E,
	CTF_EVENT_NET_SEND_DATA_EXIT = 0x5F,
	CTF_EVENT_NET_RX_TIME = 0x60,
	CTF_EVENT_NET_TX_TIME = 0x61,
	CTF_EVENT_NAMED_EVENT = 0x62,
	CTF_EVENT_GPIO_PIN_CONFIGURE_INTERRUPT_ENTER = 0x63,
	CTF_EVENT_GPIO_PIN_CONFIGURE_INTERRUPT_EXIT = 0x64,
	CTF_EVENT_GPIO_PIN_CONFIGURE_ENTER = 0x65,
	CTF_EVENT_GPIO_PIN_CONFIGURE_EXIT = 0x66,
	CTF_EVENT_GPIO_PORT_GET_DIRECTION_ENTER = 0x67,
	CTF_EVENT_GPIO_PORT_GET_DIRECTION_EXIT = 0x68,
	CTF_EVENT_GPIO_PIN_GET_CONFIG_ENTER = 0x69,
	CTF_EVENT_GPIO_PIN_GET_CONFIG_EXIT = 0x6A,
	CTF_EVENT_GPIO_PORT_GET_RAW_ENTER = 0x6B,
	CTF_EVENT_GPIO_PORT_GET_RAW_EXIT = 0x6C,
	CTF_EVENT_GPIO_PORT_SET_MASKED_RAW_ENTER = 0x6D,
	CTF_EVENT_GPIO_PORT_SET_MASKED_RAW_EXIT = 0x6E,
	CTF_EVENT_GPIO_PORT_SET_BITS_RAW_ENTER = 0x6F,
	CTF_EVENT_GPIO_PORT_SET_BITS_RAW_EXIT = 0x70,
	CTF_EVENT_GPIO_PORT_CLEAR_BITS_RAW_ENTER = 0x71,
	CTF_EVENT_GPIO_PORT_CLEAR_BITS_RAW_EXIT = 0x72,
	CTF_EVENT_GPIO_PORT_TOGGLE_BITS_ENTER = 0x73,
	CTF_EVENT_GPIO_PORT_TOGGLE_BITS_EXIT = 0x74,
	CTF_EVENT_GPIO_INIT_CALLBACK_ENTER = 0x75,
	CTF_EVENT_GPIO_INIT_CALLBACK_EXIT = 0x76,
	CTF_EVENT_GPIO_ADD_CALLBACK_ENTER = 0x77,
	CTF_EVENT_GPIO_ADD_CALLBACK_EXIT = 0x78,
	CTF_EVENT_GPIO_REMOVE_CALLBACK_ENTER = 0x79,
	CTF_EVENT_GPIO_REMOVE_CALLBACK_EXIT = 0x7A,
	CTF_EVENT_GPIO_GET_PENDING_INT_ENTER = 0x7B,
	CTF_EVENT_GPIO_GET_PENDING_INT_EXIT = 0x7C,
	CTF_EVENT_GPIO_FIRE_CALLBACKS_ENTER = 0x7D,
	CTF_EVENT_GPIO_FIRE_CALLBACK = 0x7E,
	/* memory slabs */
	CTF_EVENT_MEM_SLAB_INIT = 0x81,
	CTF_EVENT_MEM_SLAB_ALLOC_ENTER = 0x82,
	CTF_EVENT_MEM_SLAB_ALLOC_BLOCKING = 0x83,
	CTF_EVENT_MEM_SLAB_ALLOC_EXIT = 0x84,
	CTF_EVENT_MEM_SLAB_FREE_ENTER = 0x85,
	CTF_EVENT_MEM_SLAB_FREE_EXIT = 0x86,

	/* Message Queues */
	CTF_EVENT_MSGQ_INIT = 0x87,
	CTF_EVENT_MSGQ_ALLOC_INIT_ENTER = 0x88,
	CTF_EVENT_MSGQ_ALLOC_INIT_EXIT = 0x89,
	CTF_EVENT_MSGQ_PUT_ENTER = 0x8A,
	CTF_EVENT_MSGQ_PUT_BLOCKING = 0x8B,
	CTF_EVENT_MSGQ_PUT_EXIT = 0x8C,
	CTF_EVENT_MSGQ_GET_ENTER = 0x8D,
	CTF_EVENT_MSGQ_GET_BLOCKING = 0x8E,
	CTF_EVENT_MSGQ_GET_EXIT = 0x8F,
	CTF_EVENT_MSGQ_PEEK = 0x90,
	CTF_EVENT_MSGQ_PURGE = 0x91,
	CTF_EVENT_MSGQ_PUT_FRONT_ENTER = 0x92,
	CTF_EVENT_MSGQ_PUT_FRONT_EXIT = 0x93,
	CTF_EVENT_MSGQ_PUT_FRONT_BLOCKING = 0x94,
	CTF_EVENT_MSGQ_CLEANUP_ENTER = 0x95,
	CTF_EVENT_MSGQ_CLEANUP_EXIT = 0x96,

	/* Condition Variables */
	CTF_EVENT_CONDVAR_INIT = 0x97,
	CTF_EVENT_CONDVAR_SIGNAL_ENTER = 0x98,
	CTF_EVENT_CONDVAR_SIGNAL_BLOCKING = 0x99,
	CTF_EVENT_CONDVAR_SIGNAL_EXIT = 0x9A,
	CTF_EVENT_CONDVAR_BROADCAST_ENTER = 0x9B,
	CTF_EVENT_CONDVAR_BROADCAST_EXIT = 0x9C,
	CTF_EVENT_CONDVAR_WAIT_ENTER = 0x9D,
	CTF_EVENT_CONDVAR_WAIT_EXIT = 0x9E,

	/* Work Queue */
	CTF_EVENT_WORK_INIT = 0x9F,
	CTF_EVENT_WORK_SUBMIT_TO_QUEUE_ENTER = 0xA0,
	CTF_EVENT_WORK_SUBMIT_TO_QUEUE_EXIT = 0xA1,
	CTF_EVENT_WORK_SUBMIT_ENTER = 0xA2,
	CTF_EVENT_WORK_SUBMIT_EXIT = 0xA3,
	CTF_EVENT_WORK_FLUSH_ENTER = 0xA4,
	CTF_EVENT_WORK_FLUSH_BLOCKING = 0xA5,
	CTF_EVENT_WORK_FLUSH_EXIT = 0xA6,
	CTF_EVENT_WORK_CANCEL_ENTER = 0xA7,
	CTF_EVENT_WORK_CANCEL_EXIT = 0xA8,
	CTF_EVENT_WORK_CANCEL_SYNC_ENTER = 0xA9,
	CTF_EVENT_WORK_CANCEL_SYNC_BLOCKING = 0xAA,
	CTF_EVENT_WORK_CANCEL_SYNC_EXIT = 0xAB,

	/* Work Queue Management */
	CTF_EVENT_WORK_QUEUE_INIT = 0xAC,
	CTF_EVENT_WORK_QUEUE_START_ENTER = 0xAD,
	CTF_EVENT_WORK_QUEUE_START_EXIT = 0xAE,
	CTF_EVENT_WORK_QUEUE_STOP_ENTER = 0xAF,
	CTF_EVENT_WORK_QUEUE_STOP_BLOCKING = 0xB0,
	CTF_EVENT_WORK_QUEUE_STOP_EXIT = 0xB1,
	CTF_EVENT_WORK_QUEUE_DRAIN_ENTER = 0xB2,
	CTF_EVENT_WORK_QUEUE_DRAIN_EXIT = 0xB3,
	CTF_EVENT_WORK_QUEUE_UNPLUG_ENTER = 0xB4,
	CTF_EVENT_WORK_QUEUE_UNPLUG_EXIT = 0xB5,

	/* Delayable Work */
	CTF_EVENT_WORK_DELAYABLE_INIT = 0xB6,
	CTF_EVENT_WORK_SCHEDULE_FOR_QUEUE_ENTER = 0xB7,
	CTF_EVENT_WORK_SCHEDULE_FOR_QUEUE_EXIT = 0xB8,
	CTF_EVENT_WORK_SCHEDULE_ENTER = 0xB9,
	CTF_EVENT_WORK_SCHEDULE_EXIT = 0xBA,
	CTF_EVENT_WORK_RESCHEDULE_FOR_QUEUE_ENTER = 0xBB,
	CTF_EVENT_WORK_RESCHEDULE_FOR_QUEUE_EXIT = 0xBC,
	CTF_EVENT_WORK_RESCHEDULE_ENTER = 0xBD,
	CTF_EVENT_WORK_RESCHEDULE_EXIT = 0xBE,
	CTF_EVENT_WORK_FLUSH_DELAYABLE_ENTER = 0xBF,
	CTF_EVENT_WORK_FLUSH_DELAYABLE_EXIT = 0xC0,
	CTF_EVENT_WORK_CANCEL_DELAYABLE_ENTER = 0xC1,
	CTF_EVENT_WORK_CANCEL_DELAYABLE_EXIT = 0xC2,
	CTF_EVENT_WORK_CANCEL_DELAYABLE_SYNC_ENTER = 0xC3,
	CTF_EVENT_WORK_CANCEL_DELAYABLE_SYNC_EXIT = 0xC4,

	/* Poll Work */
	CTF_EVENT_WORK_POLL_INIT_ENTER = 0xC5,
	CTF_EVENT_WORK_POLL_INIT_EXIT = 0xC6,
	CTF_EVENT_WORK_POLL_SUBMIT_TO_QUEUE_ENTER = 0xC7,
	CTF_EVENT_WORK_POLL_SUBMIT_TO_QUEUE_BLOCKING = 0xC8,
	CTF_EVENT_WORK_POLL_SUBMIT_TO_QUEUE_EXIT = 0xC9,
	CTF_EVENT_WORK_POLL_SUBMIT_ENTER = 0xCA,
	CTF_EVENT_WORK_POLL_SUBMIT_EXIT = 0xCB,
	CTF_EVENT_WORK_POLL_CANCEL_ENTER = 0xCC,
	CTF_EVENT_WORK_POLL_CANCEL_EXIT = 0xCD,

	/* Poll API */
	CTF_EVENT_POLL_EVENT_INIT = 0xCE,
	CTF_EVENT_POLL_ENTER = 0xCF,
	CTF_EVENT_POLL_EXIT = 0xD0,
	CTF_EVENT_POLL_SIGNAL_INIT = 0xD1,
	CTF_EVENT_POLL_SIGNAL_RESET = 0xD2,
	CTF_EVENT_POLL_SIGNAL_CHECK = 0xD3,
	CTF_EVENT_POLL_SIGNAL_RAISE = 0xD4,

	/* Thread Extended */
	CTF_EVENT_THREAD_FOREACH_ENTER = 0xD5,
	CTF_EVENT_THREAD_FOREACH_EXIT = 0xD6,
	CTF_EVENT_THREAD_FOREACH_UNLOCKED_ENTER = 0xD7,
	CTF_EVENT_THREAD_FOREACH_UNLOCKED_EXIT = 0xD8,
	CTF_EVENT_THREAD_HEAP_ASSIGN = 0xD9,
	CTF_EVENT_THREAD_JOIN_ENTER = 0xDA,
	CTF_EVENT_THREAD_JOIN_BLOCKING = 0xDB,
	CTF_EVENT_THREAD_JOIN_EXIT = 0xDC,
	CTF_EVENT_THREAD_BUSY_WAIT_ENTER = 0xE1,
	CTF_EVENT_THREAD_BUSY_WAIT_EXIT = 0xE2,
	CTF_EVENT_THREAD_YIELD = 0xE3,
	CTF_EVENT_THREAD_SUSPEND_EXIT = 0xE4,
	CTF_EVENT_THREAD_SCHED_LOCK = 0xE5,
	CTF_EVENT_THREAD_SCHED_UNLOCK = 0xE6,
	CTF_EVENT_THREAD_SCHED_WAKEUP = 0xE7,
	CTF_EVENT_THREAD_SCHED_ABORT = 0xE8,
	CTF_EVENT_THREAD_SCHED_PRIORITY_SET = 0xE9,
	CTF_EVENT_THREAD_SCHED_READY = 0xEA,
	CTF_EVENT_THREAD_SCHED_PEND = 0xEB,
	CTF_EVENT_THREAD_SCHED_RESUME = 0xEC,
	CTF_EVENT_THREAD_SCHED_SUSPEND = 0xED,

	/* Mailbox */
	CTF_EVENT_MBOX_INIT = 0xEE,
	CTF_EVENT_MBOX_MESSAGE_PUT_ENTER = 0xEF,
	CTF_EVENT_MBOX_MESSAGE_PUT_BLOCKING = 0xF0,
	CTF_EVENT_MBOX_MESSAGE_PUT_EXIT = 0xF1,
	CTF_EVENT_MBOX_PUT_ENTER = 0xF2,
	CTF_EVENT_MBOX_PUT_EXIT = 0xF3,
	CTF_EVENT_MBOX_ASYNC_PUT_ENTER = 0xF4,
	CTF_EVENT_MBOX_ASYNC_PUT_EXIT = 0xF5,
	CTF_EVENT_MBOX_GET_ENTER = 0xF6,
	CTF_EVENT_MBOX_GET_BLOCKING = 0xF7,
	CTF_EVENT_MBOX_GET_EXIT = 0xF8,
	CTF_EVENT_MBOX_DATA_GET = 0xF9,

	/* Event */
	CTF_EVENT_EVENT_INIT = 0xFA,
	CTF_EVENT_EVENT_POST_ENTER = 0xFB,
	CTF_EVENT_EVENT_POST_EXIT = 0xFC,
	CTF_EVENT_EVENT_WAIT_ENTER = 0xFD,
	CTF_EVENT_EVENT_WAIT_BLOCKING = 0xFE,
	CTF_EVENT_EVENT_WAIT_EXIT = 0xFF,

	CTF_EVENT_TIMER_EXPIRY_ENTER = 0x100,
	CTF_EVENT_TIMER_EXPIRY_EXIT = 0x101,
	CTF_EVENT_TIMER_STOP_FN_EXPIRY_ENTER = 0x102,
	CTF_EVENT_TIMER_STOP_FN_EXPIRY_EXIT = 0x103,
	CTF_EVENT_SYS_INIT_ENTER = 0x104,
	CTF_EVENT_SYS_INIT_EXIT = 0x105,

	/* Queue */
	CTF_EVENT_QUEUE_INIT = 0x106,
	CTF_EVENT_QUEUE_CANCEL_WAIT = 0x107,
	CTF_EVENT_QUEUE_QUEUE_INSERT_ENTER = 0x108,
	CTF_EVENT_QUEUE_QUEUE_INSERT_BLOCKING = 0x109,
	CTF_EVENT_QUEUE_QUEUE_INSERT_EXIT = 0x10A,
	CTF_EVENT_QUEUE_APPEND_ENTER = 0x10B,
	CTF_EVENT_QUEUE_APPEND_EXIT = 0x10C,
	CTF_EVENT_QUEUE_ALLOC_APPEND_ENTER = 0x10D,
	CTF_EVENT_QUEUE_ALLOC_APPEND_EXIT = 0x10E,
	CTF_EVENT_QUEUE_PREPEND_ENTER = 0x10F,
	CTF_EVENT_QUEUE_PREPEND_EXIT = 0x110,
	CTF_EVENT_QUEUE_ALLOC_PREPEND_ENTER = 0x111,
	CTF_EVENT_QUEUE_ALLOC_PREPEND_EXIT = 0x112,
	CTF_EVENT_QUEUE_INSERT_ENTER = 0x113,
	CTF_EVENT_QUEUE_INSERT_EXIT = 0x114,
	CTF_EVENT_QUEUE_APPEND_LIST_ENTER = 0x115,
	CTF_EVENT_QUEUE_APPEND_LIST_EXIT = 0x116,
	CTF_EVENT_QUEUE_MERGE_SLIST_ENTER = 0x117,
	CTF_EVENT_QUEUE_MERGE_SLIST_EXIT = 0x118,
	CTF_EVENT_QUEUE_GET_ENTER = 0x119,
	CTF_EVENT_QUEUE_GET_BLOCKING = 0x11A,
	CTF_EVENT_QUEUE_GET_EXIT = 0x11B,
	CTF_EVENT_QUEUE_REMOVE_ENTER = 0x11C,
	CTF_EVENT_QUEUE_REMOVE_EXIT = 0x11D,
	CTF_EVENT_QUEUE_UNIQUE_APPEND_ENTER = 0x11E,
	CTF_EVENT_QUEUE_UNIQUE_APPEND_EXIT = 0x11F,
	CTF_EVENT_QUEUE_PEEK_HEAD = 0x120,
	CTF_EVENT_QUEUE_PEEK_TAIL = 0x121,

	/* FIFO */
	CTF_EVENT_FIFO_INIT_ENTER = 0x122,
	CTF_EVENT_FIFO_INIT_EXIT = 0x123,
	CTF_EVENT_FIFO_CANCEL_WAIT_ENTER = 0x124,
	CTF_EVENT_FIFO_CANCEL_WAIT_EXIT = 0x125,
	CTF_EVENT_FIFO_PUT_ENTER = 0x126,
	CTF_EVENT_FIFO_PUT_EXIT = 0x127,
	CTF_EVENT_FIFO_ALLOC_PUT_ENTER = 0x128,
	CTF_EVENT_FIFO_ALLOC_PUT_EXIT = 0x129,
	CTF_EVENT_FIFO_PUT_LIST_ENTER = 0x12A,
	CTF_EVENT_FIFO_PUT_LIST_EXIT = 0x12B,
	CTF_EVENT_FIFO_PUT_SLIST_ENTER = 0x12C,
	CTF_EVENT_FIFO_PUT_SLIST_EXIT = 0x12D,
	CTF_EVENT_FIFO_GET_ENTER = 0x12E,
	CTF_EVENT_FIFO_GET_EXIT = 0x12F,
	CTF_EVENT_FIFO_PEEK_HEAD_ENTER = 0x130,
	CTF_EVENT_FIFO_PEEK_HEAD_EXIT = 0x131,
	CTF_EVENT_FIFO_PEEK_TAIL_ENTER = 0x132,
	CTF_EVENT_FIFO_PEEK_TAIL_EXIT = 0x133,

	/* LIFO */
	CTF_EVENT_LIFO_INIT_ENTER = 0x134,
	CTF_EVENT_LIFO_INIT_EXIT = 0x135,
	CTF_EVENT_LIFO_PUT_ENTER = 0x136,
	CTF_EVENT_LIFO_PUT_EXIT = 0x137,
	CTF_EVENT_LIFO_ALLOC_PUT_ENTER = 0x138,
	CTF_EVENT_LIFO_ALLOC_PUT_EXIT = 0x139,
	CTF_EVENT_LIFO_GET_ENTER = 0x13A,
	CTF_EVENT_LIFO_GET_EXIT = 0x13B,

	/* Stack */
	CTF_EVENT_STACK_INIT = 0x13C,
	CTF_EVENT_STACK_ALLOC_INIT_ENTER = 0x13D,
	CTF_EVENT_STACK_ALLOC_INIT_EXIT = 0x13E,
	CTF_EVENT_STACK_CLEANUP_ENTER = 0x13F,
	CTF_EVENT_STACK_CLEANUP_EXIT = 0x140,
	CTF_EVENT_STACK_PUSH_ENTER = 0x141,
	CTF_EVENT_STACK_PUSH_EXIT = 0x142,
	CTF_EVENT_STACK_POP_ENTER = 0x143,
	CTF_EVENT_STACK_POP_BLOCKING = 0x144,
	CTF_EVENT_STACK_POP_EXIT = 0x145,

	/* Heap */
	CTF_EVENT_HEAP_INIT = 0x146,
	CTF_EVENT_HEAP_ALIGNED_ALLOC_ENTER = 0x147,
	CTF_EVENT_HEAP_ALLOC_HELPER_BLOCKING = 0x148,
	CTF_EVENT_HEAP_ALIGNED_ALLOC_EXIT = 0x149,
	CTF_EVENT_HEAP_ALLOC_ENTER = 0x14A,
	CTF_EVENT_HEAP_ALLOC_EXIT = 0x14B,
	CTF_EVENT_HEAP_CALLOC_ENTER = 0x14C,
	CTF_EVENT_HEAP_CALLOC_EXIT = 0x14D,
	CTF_EVENT_HEAP_FREE = 0x14E,
	CTF_EVENT_HEAP_REALLOC_ENTER = 0x14F,
	CTF_EVENT_HEAP_REALLOC_EXIT = 0x150,

	/* System heap */
	CTF_EVENT_HEAP_SYS_K_ALIGNED_ALLOC_ENTER = 0x151,
	CTF_EVENT_HEAP_SYS_K_ALIGNED_ALLOC_EXIT = 0x152,
	CTF_EVENT_HEAP_SYS_K_MALLOC_ENTER = 0x153,
	CTF_EVENT_HEAP_SYS_K_MALLOC_EXIT = 0x154,
	CTF_EVENT_HEAP_SYS_K_CALLOC_ENTER = 0x155,
	CTF_EVENT_HEAP_SYS_K_CALLOC_EXIT = 0x156,
	CTF_EVENT_HEAP_SYS_K_FREE_ENTER = 0x157,
	CTF_EVENT_HEAP_SYS_K_FREE_EXIT = 0x158,
	CTF_EVENT_HEAP_SYS_K_REALLOC_ENTER = 0x159,
	CTF_EVENT_HEAP_SYS_K_REALLOC_EXIT = 0x15A,

	/* Pipe */
	CTF_EVENT_PIPE_INIT = 0x15B,
	CTF_EVENT_PIPE_RESET_ENTER = 0x15C,
	CTF_EVENT_PIPE_RESET_EXIT = 0x15D,
	CTF_EVENT_PIPE_CLOSE_ENTER = 0x15E,
	CTF_EVENT_PIPE_CLOSE_EXIT = 0x15F,
	CTF_EVENT_PIPE_WRITE_ENTER = 0x160,
	CTF_EVENT_PIPE_WRITE_BLOCKING = 0x161,
	CTF_EVENT_PIPE_WRITE_EXIT = 0x162,
	CTF_EVENT_PIPE_READ_ENTER = 0x163,
	CTF_EVENT_PIPE_READ_BLOCKING = 0x164,
	CTF_EVENT_PIPE_READ_EXIT = 0x165,

	/* RTIO */
	CTF_EVENT_RTIO_SUBMIT_ENTER = 0x166,
	CTF_EVENT_RTIO_SUBMIT_EXIT = 0x167,
	CTF_EVENT_RTIO_SQE_ACQUIRE_ENTER = 0x168,
	CTF_EVENT_RTIO_SQE_ACQUIRE_EXIT = 0x169,
	CTF_EVENT_RTIO_SQE_CANCEL = 0x16A,
	CTF_EVENT_RTIO_CQE_SUBMIT_ENTER = 0x16B,
	CTF_EVENT_RTIO_CQE_SUBMIT_EXIT = 0x16C,
	CTF_EVENT_RTIO_CQE_ACQUIRE_ENTER = 0x16D,
	CTF_EVENT_RTIO_CQE_ACQUIRE_EXIT = 0x16E,
	CTF_EVENT_RTIO_CQE_RELEASE = 0x16F,
	CTF_EVENT_RTIO_CQE_CONSUME_ENTER = 0x170,
	CTF_EVENT_RTIO_CQE_CONSUME_EXIT = 0x171,
	CTF_EVENT_RTIO_TXN_NEXT_ENTER = 0x172,
	CTF_EVENT_RTIO_TXN_NEXT_EXIT = 0x173,
	CTF_EVENT_RTIO_CHAIN_NEXT_ENTER = 0x174,
	CTF_EVENT_RTIO_CHAIN_NEXT_EXIT = 0x175,

	/* PM device runtime */
	CTF_EVENT_PM_DEVICE_RUNTIME_GET_ENTER = 0x176,
	CTF_EVENT_PM_DEVICE_RUNTIME_GET_EXIT = 0x177,
	CTF_EVENT_PM_DEVICE_RUNTIME_PUT_ENTER = 0x178,
	CTF_EVENT_PM_DEVICE_RUNTIME_PUT_EXIT = 0x179,
	CTF_EVENT_PM_DEVICE_RUNTIME_PUT_ASYNC_ENTER = 0x17A,
	CTF_EVENT_PM_DEVICE_RUNTIME_PUT_ASYNC_EXIT = 0x17B,
	CTF_EVENT_PM_DEVICE_RUNTIME_ENABLE_ENTER = 0x17C,
	CTF_EVENT_PM_DEVICE_RUNTIME_ENABLE_EXIT = 0x17D,
	CTF_EVENT_PM_DEVICE_RUNTIME_DISABLE_ENTER = 0x17E,
	CTF_EVENT_PM_DEVICE_RUNTIME_DISABLE_EXIT = 0x17F,

	/* PM system */
	CTF_EVENT_PM_SYSTEM_SUSPEND_ENTER = 0x180,
	CTF_EVENT_PM_SYSTEM_SUSPEND_EXIT = 0x181,
	/* Syscall */
	CTF_EVENT_SYSCALL_ENTER = 0x182,
	CTF_EVENT_SYSCALL_EXIT = 0x183,
	CTF_EVENT_THREAD_SLEEP_TICKS_ENTER = 0x184,
	CTF_EVENT_THREAD_SLEEP_TICKS_EXIT = 0x185,
	/* zbus */
	CTF_EVENT_ZBUS_CHAN_PUB_ENTER = 0x186,
	CTF_EVENT_ZBUS_CHAN_PUB_EXIT = 0x187,
	CTF_EVENT_ZBUS_CHAN_READ_ENTER = 0x188,
	CTF_EVENT_ZBUS_CHAN_READ_EXIT = 0x189,
	CTF_EVENT_ZBUS_CHAN_NOTIFY_ENTER = 0x18A,
	CTF_EVENT_ZBUS_CHAN_NOTIFY_EXIT = 0x18B,
	CTF_EVENT_ZBUS_CHAN_CLAIM_ENTER = 0x18C,
	CTF_EVENT_ZBUS_CHAN_CLAIM_EXIT = 0x18D,
	CTF_EVENT_ZBUS_CHAN_FINISH_ENTER = 0x18E,
	CTF_EVENT_ZBUS_CHAN_FINISH_EXIT = 0x18F,
	CTF_EVENT_ZBUS_SUB_WAIT_ENTER = 0x190,
	CTF_EVENT_ZBUS_SUB_WAIT_EXIT = 0x191,
	CTF_EVENT_ZBUS_SUB_WAIT_MSG_ENTER = 0x192,
	CTF_EVENT_ZBUS_SUB_WAIT_MSG_EXIT = 0x193,
	CTF_EVENT_ZBUS_OBS_NOTIFY_ENTER = 0x194,
	CTF_EVENT_ZBUS_OBS_NOTIFY_EXIT = 0x195,
	CTF_EVENT_ZBUS_ASYNC_LISTENER_ENTER = 0x196,
	CTF_EVENT_ZBUS_ASYNC_LISTENER_EXIT = 0x197,
	/* Message Queue put with overwrite */
	CTF_EVENT_MSGQ_PUT_OVERWRITE_ENTER = 0x198,
	CTF_EVENT_MSGQ_PUT_OVERWRITE_EXIT = 0x199,

} ctf_event_t;

typedef struct {
	char buf[CTF_MAX_STRING_LEN];
} ctf_bounded_string_t;

static inline void ctf_top_thread_switched_out(uint32_t thread_id, ctf_bounded_string_t name)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_THREAD_SWITCHED_OUT), thread_id, name);
}

static inline void ctf_top_thread_switched_in(uint32_t thread_id, ctf_bounded_string_t name)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_THREAD_SWITCHED_IN), thread_id, name);
}

static inline void ctf_top_thread_priority_set(uint32_t thread_id, int8_t prio,
					       ctf_bounded_string_t name)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_THREAD_PRIORITY_SET), thread_id, name, prio);
}

static inline void ctf_top_thread_sleep_ticks_enter(uint32_t timeout)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_THREAD_SLEEP_TICKS_ENTER), timeout);
}

static inline void ctf_top_thread_sleep_ticks_exit(uint32_t timeout, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_THREAD_SLEEP_TICKS_EXIT), timeout, ret);
}

static inline void ctf_top_thread_create(uint32_t thread_id, int8_t prio, ctf_bounded_string_t name)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_THREAD_CREATE), thread_id, name);
}

static inline void ctf_top_thread_abort(uint32_t thread_id, ctf_bounded_string_t name)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_THREAD_ABORT), thread_id, name);
}

static inline void ctf_top_thread_suspend(uint32_t thread_id, ctf_bounded_string_t name)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_THREAD_SUSPEND), thread_id, name);
}

static inline void ctf_top_thread_resume(uint32_t thread_id, ctf_bounded_string_t name)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_THREAD_RESUME), thread_id, name);
}

static inline void ctf_top_thread_ready(uint32_t thread_id, ctf_bounded_string_t name)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_THREAD_READY), thread_id, name);
}

static inline void ctf_top_thread_pend(uint32_t thread_id, ctf_bounded_string_t name)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_THREAD_PENDING), thread_id, name);
}

static inline void ctf_top_thread_info(uint32_t thread_id, ctf_bounded_string_t name,
				       uint32_t stack_base, uint32_t stack_size)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_THREAD_INFO), thread_id, name, stack_base,
		  stack_size);
}

static inline void ctf_top_thread_name_set(uint32_t thread_id, ctf_bounded_string_t name)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_THREAD_NAME_SET), thread_id, name);
}

static inline void ctf_top_thread_user_mode_enter(uint32_t thread_id, ctf_bounded_string_t name)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_THREAD_USER_MODE_ENTER), thread_id, name);
}

static inline void ctf_top_thread_wakeup(uint32_t thread_id, ctf_bounded_string_t name)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_THREAD_WAKEUP), thread_id, name);
}

/* Thread Extended Functions */
static inline void ctf_top_thread_foreach_enter(void)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_THREAD_FOREACH_ENTER));
}

static inline void ctf_top_thread_foreach_exit(void)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_THREAD_FOREACH_EXIT));
}

static inline void ctf_top_thread_foreach_unlocked_enter(void)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_THREAD_FOREACH_UNLOCKED_ENTER));
}

static inline void ctf_top_thread_foreach_unlocked_exit(void)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_THREAD_FOREACH_UNLOCKED_EXIT));
}

static inline void ctf_top_thread_heap_assign(uint32_t thread_id, uint32_t heap_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_THREAD_HEAP_ASSIGN), thread_id, heap_id);
}

static inline void ctf_top_thread_join_enter(uint32_t thread_id, uint32_t timeout)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_THREAD_JOIN_ENTER), thread_id, timeout);
}

static inline void ctf_top_thread_join_blocking(uint32_t thread_id, uint32_t timeout)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_THREAD_JOIN_BLOCKING), thread_id, timeout);
}

static inline void ctf_top_thread_join_exit(uint32_t thread_id, uint32_t timeout, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_THREAD_JOIN_EXIT), thread_id, timeout, ret);
}

static inline void ctf_top_thread_busy_wait_enter(uint32_t usec_to_wait)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_THREAD_BUSY_WAIT_ENTER), usec_to_wait);
}

static inline void ctf_top_thread_busy_wait_exit(uint32_t usec_to_wait)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_THREAD_BUSY_WAIT_EXIT), usec_to_wait);
}

static inline void ctf_top_thread_yield(void)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_THREAD_YIELD));
}

static inline void ctf_top_thread_suspend_exit(uint32_t thread_id, ctf_bounded_string_t name)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_THREAD_SUSPEND_EXIT), thread_id, name);
}

static inline void ctf_top_thread_sched_lock(void)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_THREAD_SCHED_LOCK));
}

static inline void ctf_top_thread_sched_unlock(void)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_THREAD_SCHED_UNLOCK));
}

static inline void ctf_top_thread_sched_wakeup(uint32_t thread_id, ctf_bounded_string_t name)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_THREAD_SCHED_WAKEUP), thread_id, name);
}

static inline void ctf_top_thread_sched_abort(uint32_t thread_id, ctf_bounded_string_t name)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_THREAD_SCHED_ABORT), thread_id, name);
}

static inline void ctf_top_thread_sched_priority_set(uint32_t thread_id, int8_t prio,
						     ctf_bounded_string_t name)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_THREAD_SCHED_PRIORITY_SET), thread_id, prio,
		  name);
}

static inline void ctf_top_thread_sched_ready(uint32_t thread_id, ctf_bounded_string_t name)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_THREAD_SCHED_READY), thread_id, name);
}

static inline void ctf_top_thread_sched_pend(uint32_t thread_id, ctf_bounded_string_t name)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_THREAD_SCHED_PEND), thread_id, name);
}

static inline void ctf_top_thread_sched_resume(uint32_t thread_id, ctf_bounded_string_t name)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_THREAD_SCHED_RESUME), thread_id, name);
}

static inline void ctf_top_thread_sched_suspend(uint32_t thread_id, ctf_bounded_string_t name)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_THREAD_SCHED_SUSPEND), thread_id, name);
}

static inline void ctf_top_isr_enter(void)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_ISR_ENTER));
}

static inline void ctf_top_isr_exit(void)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_ISR_EXIT));
}

static inline void ctf_top_isr_exit_to_scheduler(void)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_ISR_EXIT_TO_SCHEDULER));
}

static inline void ctf_top_idle(void)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_IDLE));
}

static inline void ctf_top_void(uint32_t id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_ID_START_CALL), id);
}

static inline void ctf_top_end_call(uint32_t id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_ID_END_CALL), id);
}
/* Memory Slabs */
static inline void ctf_top_mem_slab_init(uint32_t slab_id, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_MEM_SLAB_INIT), slab_id, ret);
}

static inline void ctf_top_mem_slab_alloc_enter(uint32_t slab_id, uint32_t timeout)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_MEM_SLAB_ALLOC_ENTER), slab_id, timeout);
}

static inline void ctf_top_mem_slab_alloc_blocking(uint32_t slab_id, uint32_t timeout)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_MEM_SLAB_ALLOC_BLOCKING), slab_id, timeout);
}

static inline void ctf_top_mem_slab_alloc_exit(uint32_t slab_id, uint32_t timeout, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_MEM_SLAB_ALLOC_EXIT), slab_id, timeout, ret);
}

static inline void ctf_top_mem_slab_free_enter(uint32_t slab_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_MEM_SLAB_FREE_ENTER), slab_id);
}

static inline void ctf_top_mem_slab_free_exit(uint32_t slab_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_MEM_SLAB_FREE_EXIT), slab_id);
}

/* Message Queues*/
static inline void ctf_top_msgq_init(uint32_t msgq_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_MSGQ_INIT), msgq_id);
}

static inline void ctf_top_msgq_alloc_init_enter(uint32_t msgq_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_MSGQ_ALLOC_INIT_ENTER), msgq_id);
}
static inline void ctf_top_msgq_alloc_init_exit(uint32_t msgq_id, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_MSGQ_ALLOC_INIT_EXIT), msgq_id, ret);
}

static inline void ctf_top_msgq_put_enter(uint32_t msgq_id, uint32_t timeout)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_MSGQ_PUT_ENTER), msgq_id, timeout);
}

static inline void ctf_top_msgq_put_blocking(uint32_t msgq_id, uint32_t timeout)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_MSGQ_PUT_BLOCKING), msgq_id, timeout);
}

static inline void ctf_top_msgq_put_exit(uint32_t msgq_id, uint32_t timeout, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_MSGQ_PUT_EXIT), msgq_id, timeout, ret);
}

static inline void ctf_top_msgq_get_enter(uint32_t msgq_id, uint32_t timeout)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_MSGQ_GET_ENTER), msgq_id, timeout);
}

static inline void ctf_top_msgq_get_blocking(uint32_t msgq_id, uint32_t timeout)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_MSGQ_GET_BLOCKING), msgq_id, timeout);
}

static inline void ctf_top_msgq_get_exit(uint32_t msgq_id, uint32_t timeout, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_MSGQ_GET_EXIT), msgq_id, timeout, ret);
}

static inline void ctf_top_msgq_peek(uint32_t msgq_id, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_MSGQ_PEEK), msgq_id, ret);
}

static inline void ctf_top_msgq_purge(uint32_t msgq_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_MSGQ_PURGE), msgq_id);
}

static inline void ctf_top_msgq_put_front_enter(uint32_t msgq_id, uint32_t timeout)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_MSGQ_PUT_FRONT_ENTER), msgq_id, timeout);
}

static inline void ctf_top_msgq_put_front_exit(uint32_t msgq_id, uint32_t timeout, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_MSGQ_PUT_FRONT_EXIT), msgq_id, timeout, ret);
}

static inline void ctf_top_msgq_put_front_blocking(uint32_t msgq_id, uint32_t timeout)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_MSGQ_PUT_FRONT_BLOCKING), msgq_id, timeout);
}

static inline void ctf_top_msgq_put_overwrite_enter(uint32_t msgq_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_MSGQ_PUT_OVERWRITE_ENTER), msgq_id);
}

static inline void ctf_top_msgq_put_overwrite_exit(uint32_t msgq_id, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_MSGQ_PUT_OVERWRITE_EXIT), msgq_id, ret);
}

static inline void ctf_top_msgq_cleanup_enter(uint32_t msgq_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_MSGQ_CLEANUP_ENTER), msgq_id);
}

static inline void ctf_top_msgq_cleanup_exit(uint32_t msgq_id, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_MSGQ_CLEANUP_EXIT), msgq_id, ret);
}

/* Condition Variables */
static inline void ctf_top_condvar_init(uint32_t condvar_id, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_CONDVAR_INIT), condvar_id, ret);
}
static inline void ctf_top_condvar_signal_enter(uint32_t condvar_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_CONDVAR_SIGNAL_ENTER), condvar_id);
}
static inline void ctf_top_condvar_signal_blocking(uint32_t condvar_id, uint32_t timeout)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_CONDVAR_SIGNAL_BLOCKING), condvar_id, timeout);
}
static inline void ctf_top_condvar_signal_exit(uint32_t condvar_id, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_CONDVAR_SIGNAL_EXIT), condvar_id, ret);
}
static inline void ctf_top_condvar_broadcast_enter(uint32_t condvar_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_CONDVAR_BROADCAST_ENTER), condvar_id);
}
static inline void ctf_top_condvar_broadcast_exit(uint32_t condvar_id, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_CONDVAR_BROADCAST_EXIT), condvar_id, ret);
}
static inline void ctf_top_condvar_wait_enter(uint32_t condvar_id, uint32_t timeout)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_CONDVAR_WAIT_ENTER), condvar_id, timeout);
}
static inline void ctf_top_condvar_wait_exit(uint32_t condvar_id, uint32_t timeout, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_CONDVAR_WAIT_EXIT), condvar_id, timeout, ret);
}

/* Work Queue */
static inline void ctf_top_work_init(uint32_t work_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_WORK_INIT), work_id);
}

static inline void ctf_top_work_submit_to_queue_enter(uint32_t queue_id, uint32_t work_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_WORK_SUBMIT_TO_QUEUE_ENTER), queue_id, work_id);
}

static inline void ctf_top_work_submit_to_queue_exit(uint32_t queue_id, uint32_t work_id,
						     int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_WORK_SUBMIT_TO_QUEUE_EXIT), queue_id, work_id,
		  ret);
}

static inline void ctf_top_work_submit_enter(uint32_t work_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_WORK_SUBMIT_ENTER), work_id);
}

static inline void ctf_top_work_submit_exit(uint32_t work_id, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_WORK_SUBMIT_EXIT), work_id, ret);
}

static inline void ctf_top_work_flush_enter(uint32_t work_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_WORK_FLUSH_ENTER), work_id);
}

static inline void ctf_top_work_flush_blocking(uint32_t work_id, uint32_t timeout)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_WORK_FLUSH_BLOCKING), work_id, timeout);
}

static inline void ctf_top_work_flush_exit(uint32_t work_id, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_WORK_FLUSH_EXIT), work_id, ret);
}

static inline void ctf_top_work_cancel_enter(uint32_t work_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_WORK_CANCEL_ENTER), work_id);
}

static inline void ctf_top_work_cancel_exit(uint32_t work_id, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_WORK_CANCEL_EXIT), work_id, ret);
}

static inline void ctf_top_work_cancel_sync_enter(uint32_t work_id, uint32_t sync_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_WORK_CANCEL_SYNC_ENTER), work_id, sync_id);
}

static inline void ctf_top_work_cancel_sync_blocking(uint32_t work_id, uint32_t sync_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_WORK_CANCEL_SYNC_BLOCKING), work_id, sync_id);
}

static inline void ctf_top_work_cancel_sync_exit(uint32_t work_id, uint32_t sync_id, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_WORK_CANCEL_SYNC_EXIT), work_id, sync_id, ret);
}

/* Work Queue Management */
static inline void ctf_top_work_queue_init(uint32_t queue_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_WORK_QUEUE_INIT), queue_id);
}

static inline void ctf_top_work_queue_start_enter(uint32_t queue_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_WORK_QUEUE_START_ENTER), queue_id);
}

static inline void ctf_top_work_queue_start_exit(uint32_t queue_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_WORK_QUEUE_START_EXIT), queue_id);
}

static inline void ctf_top_work_queue_stop_enter(uint32_t queue_id, uint32_t timeout)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_WORK_QUEUE_STOP_ENTER), queue_id, timeout);
}

static inline void ctf_top_work_queue_stop_blocking(uint32_t queue_id, uint32_t timeout)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_WORK_QUEUE_STOP_BLOCKING), queue_id, timeout);
}

static inline void ctf_top_work_queue_stop_exit(uint32_t queue_id, uint32_t timeout, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_WORK_QUEUE_STOP_EXIT), queue_id, timeout, ret);
}

static inline void ctf_top_work_queue_drain_enter(uint32_t queue_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_WORK_QUEUE_DRAIN_ENTER), queue_id);
}

static inline void ctf_top_work_queue_drain_exit(uint32_t queue_id, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_WORK_QUEUE_DRAIN_EXIT), queue_id, ret);
}

static inline void ctf_top_work_queue_unplug_enter(uint32_t queue_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_WORK_QUEUE_UNPLUG_ENTER), queue_id);
}

static inline void ctf_top_work_queue_unplug_exit(uint32_t queue_id, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_WORK_QUEUE_UNPLUG_EXIT), queue_id, ret);
}

/* Delayable Work */
static inline void ctf_top_work_delayable_init(uint32_t dwork_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_WORK_DELAYABLE_INIT), dwork_id);
}

static inline void ctf_top_work_schedule_for_queue_enter(uint32_t queue_id, uint32_t dwork_id,
							 uint32_t delay)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_WORK_SCHEDULE_FOR_QUEUE_ENTER), queue_id,
		  dwork_id, delay);
}

static inline void ctf_top_work_schedule_for_queue_exit(uint32_t queue_id, uint32_t dwork_id,
							uint32_t delay, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_WORK_SCHEDULE_FOR_QUEUE_EXIT), queue_id, dwork_id,
		  delay, ret);
}

static inline void ctf_top_work_schedule_enter(uint32_t dwork_id, uint32_t delay)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_WORK_SCHEDULE_ENTER), dwork_id, delay);
}

static inline void ctf_top_work_schedule_exit(uint32_t dwork_id, uint32_t delay, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_WORK_SCHEDULE_EXIT), dwork_id, delay, ret);
}

static inline void ctf_top_work_reschedule_for_queue_enter(uint32_t queue_id, uint32_t dwork_id,
							   uint32_t delay)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_WORK_RESCHEDULE_FOR_QUEUE_ENTER), queue_id,
		  dwork_id, delay);
}

static inline void ctf_top_work_reschedule_for_queue_exit(uint32_t queue_id, uint32_t dwork_id,
							  uint32_t delay, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_WORK_RESCHEDULE_FOR_QUEUE_EXIT), queue_id,
		  dwork_id, delay, ret);
}

static inline void ctf_top_work_reschedule_enter(uint32_t dwork_id, uint32_t delay)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_WORK_RESCHEDULE_ENTER), dwork_id, delay);
}

static inline void ctf_top_work_reschedule_exit(uint32_t dwork_id, uint32_t delay, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_WORK_RESCHEDULE_EXIT), dwork_id, delay, ret);
}

static inline void ctf_top_work_flush_delayable_enter(uint32_t dwork_id, uint32_t sync_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_WORK_FLUSH_DELAYABLE_ENTER), dwork_id, sync_id);
}

static inline void ctf_top_work_flush_delayable_exit(uint32_t dwork_id, uint32_t sync_id,
						     int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_WORK_FLUSH_DELAYABLE_EXIT), dwork_id, sync_id,
		  ret);
}

static inline void ctf_top_work_cancel_delayable_enter(uint32_t dwork_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_WORK_CANCEL_DELAYABLE_ENTER), dwork_id);
}

static inline void ctf_top_work_cancel_delayable_exit(uint32_t dwork_id, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_WORK_CANCEL_DELAYABLE_EXIT), dwork_id, ret);
}

static inline void ctf_top_work_cancel_delayable_sync_enter(uint32_t dwork_id, uint32_t sync_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_WORK_CANCEL_DELAYABLE_SYNC_ENTER), dwork_id,
		  sync_id);
}

static inline void ctf_top_work_cancel_delayable_sync_exit(uint32_t dwork_id, uint32_t sync_id,
							   int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_WORK_CANCEL_DELAYABLE_SYNC_EXIT), dwork_id,
		  sync_id, ret);
}

/* Poll Work */
static inline void ctf_top_work_poll_init_enter(uint32_t work_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_WORK_POLL_INIT_ENTER), work_id);
}

static inline void ctf_top_work_poll_init_exit(uint32_t work_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_WORK_POLL_INIT_EXIT), work_id);
}

static inline void ctf_top_work_poll_submit_to_queue_enter(uint32_t work_q_id, uint32_t work_id,
							   uint32_t timeout)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_WORK_POLL_SUBMIT_TO_QUEUE_ENTER), work_q_id,
		  work_id, timeout);
}

static inline void ctf_top_work_poll_submit_to_queue_blocking(uint32_t work_q_id, uint32_t work_id,
							      uint32_t timeout)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_WORK_POLL_SUBMIT_TO_QUEUE_BLOCKING), work_q_id,
		  work_id, timeout);
}

static inline void ctf_top_work_poll_submit_to_queue_exit(uint32_t work_q_id, uint32_t work_id,
							  uint32_t timeout, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_WORK_POLL_SUBMIT_TO_QUEUE_EXIT), work_q_id,
		  work_id, timeout, ret);
}

static inline void ctf_top_work_poll_submit_enter(uint32_t work_id, uint32_t timeout)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_WORK_POLL_SUBMIT_ENTER), work_id, timeout);
}

static inline void ctf_top_work_poll_submit_exit(uint32_t work_id, uint32_t timeout, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_WORK_POLL_SUBMIT_EXIT), work_id, timeout, ret);
}

static inline void ctf_top_work_poll_cancel_enter(uint32_t work_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_WORK_POLL_CANCEL_ENTER), work_id);
}

static inline void ctf_top_work_poll_cancel_exit(uint32_t work_id, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_WORK_POLL_CANCEL_EXIT), work_id, ret);
}

/* Poll API */
static inline void ctf_top_poll_event_init(uint32_t event_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_POLL_EVENT_INIT), event_id);
}

static inline void ctf_top_poll_enter(uint32_t events_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_POLL_ENTER), events_id);
}

static inline void ctf_top_poll_exit(uint32_t events_id, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_POLL_EXIT), events_id, ret);
}

static inline void ctf_top_poll_signal_init(uint32_t signal_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_POLL_SIGNAL_INIT), signal_id);
}

static inline void ctf_top_poll_signal_reset(uint32_t signal_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_POLL_SIGNAL_RESET), signal_id);
}

static inline void ctf_top_poll_signal_check(uint32_t signal_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_POLL_SIGNAL_CHECK), signal_id);
}

static inline void ctf_top_poll_signal_raise(uint32_t signal_id, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_POLL_SIGNAL_RAISE), signal_id, ret);
}

/* Semaphore */
static inline void ctf_top_semaphore_init(uint32_t sem_id, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_SEMAPHORE_INIT), sem_id, ret);
}

static inline void ctf_top_semaphore_reset(uint32_t sem_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_SEMAPHORE_RESET), sem_id);
}

static inline void ctf_top_semaphore_take_enter(uint32_t sem_id, uint32_t timeout)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_SEMAPHORE_TAKE_ENTER), sem_id, timeout);
}

static inline void ctf_top_semaphore_take_blocking(uint32_t sem_id, uint32_t timeout)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_SEMAPHORE_TAKE_BLOCKING), sem_id, timeout);
}

static inline void ctf_top_semaphore_take_exit(uint32_t sem_id, uint32_t timeout, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_SEMAPHORE_TAKE_EXIT), sem_id, timeout, ret);
}

static inline void ctf_top_semaphore_give_enter(uint32_t sem_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_SEMAPHORE_GIVE_ENTER), sem_id);
}

static inline void ctf_top_semaphore_give_exit(uint32_t sem_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_SEMAPHORE_GIVE_EXIT), sem_id);
}

/* Mutex */
static inline void ctf_top_mutex_init(uint32_t mutex_id, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_MUTEX_INIT), mutex_id, ret);
}

static inline void ctf_top_mutex_lock_enter(uint32_t mutex_id, uint32_t timeout)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_MUTEX_LOCK_ENTER), mutex_id, timeout);
}

static inline void ctf_top_mutex_lock_blocking(uint32_t mutex_id, uint32_t timeout)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_MUTEX_LOCK_BLOCKING), mutex_id, timeout);
}

static inline void ctf_top_mutex_lock_exit(uint32_t mutex_id, uint32_t timeout, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_MUTEX_LOCK_EXIT), mutex_id, timeout, ret);
}

static inline void ctf_top_mutex_unlock_enter(uint32_t mutex_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_MUTEX_UNLOCK_ENTER), mutex_id);
}

static inline void ctf_top_mutex_unlock_exit(uint32_t mutex_id, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_MUTEX_UNLOCK_EXIT), mutex_id, ret);
}

/* Timer */
static inline void ctf_top_timer_init(uint32_t timer)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_TIMER_INIT), timer);
}

static inline void ctf_top_timer_start(uint32_t timer, uint32_t duration, uint32_t period)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_TIMER_START), timer, duration, period);
}

static inline void ctf_top_timer_stop(uint32_t timer)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_TIMER_STOP), timer);
}

static inline void ctf_top_timer_status_sync_enter(uint32_t timer)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_TIMER_STATUS_SYNC_ENTER), timer);
}

static inline void ctf_top_timer_status_sync_blocking(uint32_t timer, uint32_t timeout)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_TIMER_STATUS_SYNC_BLOCKING), timer, timeout);
}

static inline void ctf_top_timer_status_sync_exit(uint32_t timer, uint32_t result)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_TIMER_STATUS_SYNC_EXIT), timer, result);
}

static inline void ctf_top_timer_expiry_enter(uint32_t timer)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_TIMER_EXPIRY_ENTER), timer);
}

static inline void ctf_top_timer_expiry_exit(uint32_t timer)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_TIMER_EXPIRY_EXIT), timer);
}

static inline void ctf_top_timer_stop_fn_expiry_enter(uint32_t timer)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_TIMER_STOP_FN_EXPIRY_ENTER), timer);
}

static inline void ctf_top_timer_stop_fn_expiry_exit(uint32_t timer)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_TIMER_STOP_FN_EXPIRY_EXIT), timer);
}

/* Network socket */
typedef struct {
	char buf[CTF_NET_MAX_STRING_LEN];
} ctf_net_bounded_string_t;

static inline void ctf_top_socket_init(int32_t sock, uint32_t family, uint32_t type, uint32_t proto)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_SOCKET_INIT), sock, family, type, proto);
}

static inline void ctf_top_socket_close_enter(int32_t sock)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_SOCKET_CLOSE_ENTER), sock);
}

static inline void ctf_top_socket_close_exit(int32_t sock, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_SOCKET_CLOSE_EXIT), sock, ret);
}

static inline void ctf_top_socket_shutdown_enter(int32_t sock, int32_t how)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_SOCKET_SHUTDOWN_ENTER), sock, how);
}

static inline void ctf_top_socket_shutdown_exit(int32_t sock, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_SOCKET_SHUTDOWN_EXIT), sock, ret);
}

static inline void ctf_top_socket_bind_enter(int32_t sock, ctf_net_bounded_string_t addr,
					     uint32_t addrlen, uint16_t port)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_SOCKET_BIND_ENTER), sock, addr, addrlen, port);
}

static inline void ctf_top_socket_bind_exit(int32_t sock, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_SOCKET_BIND_EXIT), sock, ret);
}

static inline void ctf_top_socket_connect_enter(int32_t sock, ctf_net_bounded_string_t addr,
						uint32_t addrlen)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_SOCKET_CONNECT_ENTER), sock, addr, addrlen);
}

static inline void ctf_top_socket_connect_exit(int32_t sock, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_SOCKET_CONNECT_EXIT), sock, ret);
}

static inline void ctf_top_socket_listen_enter(int32_t sock, uint32_t backlog)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_SOCKET_LISTEN_ENTER), sock, backlog);
}

static inline void ctf_top_socket_listen_exit(int32_t sock, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_SOCKET_LISTEN_EXIT), sock, ret);
}

static inline void ctf_top_socket_accept_enter(int32_t sock)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_SOCKET_ACCEPT_ENTER), sock);
}

static inline void ctf_top_socket_accept_exit(int32_t sock, ctf_net_bounded_string_t addr,
					      uint32_t addrlen, uint16_t port, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_SOCKET_ACCEPT_EXIT), sock, addr, addrlen, port,
		  ret);
}

static inline void ctf_top_socket_sendto_enter(int32_t sock, uint32_t len, uint32_t flags,
					       ctf_net_bounded_string_t addr, uint32_t addrlen)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_SOCKET_SENDTO_ENTER), sock, len, flags, addr,
		  addrlen);
}

static inline void ctf_top_socket_sendto_exit(int32_t sock, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_SOCKET_SENDTO_EXIT), sock, ret);
}

static inline void ctf_top_socket_sendmsg_enter(int32_t sock, uint32_t flags, uint32_t msg,
						ctf_net_bounded_string_t addr, uint32_t len)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_SOCKET_SENDMSG_ENTER), sock, flags, msg, addr,
		  len);
}

static inline void ctf_top_socket_sendmsg_exit(int32_t sock, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_SOCKET_SENDMSG_EXIT), sock, ret);
}

static inline void ctf_top_socket_recvfrom_enter(int32_t sock, uint32_t max_len, uint32_t flags,
						 uint32_t addr, uint32_t addrlen)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_SOCKET_RECVFROM_ENTER), sock, max_len, flags,
		  addr, addrlen);
}

static inline void ctf_top_socket_recvfrom_exit(int32_t sock, ctf_net_bounded_string_t addr,
						uint32_t addrlen, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_SOCKET_RECVFROM_EXIT), sock, addr, addrlen, ret);
}

static inline void ctf_top_socket_recvmsg_enter(int32_t sock, uint32_t msg, uint32_t max_len,
						uint32_t flags)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_SOCKET_RECVMSG_ENTER), sock, msg, max_len, flags);
}

static inline void ctf_top_socket_recvmsg_exit(int32_t sock, uint32_t len,
					       ctf_net_bounded_string_t addr, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_SOCKET_RECVMSG_EXIT), sock, len, addr, ret);
}

static inline void ctf_top_socket_fcntl_enter(int32_t sock, uint32_t cmd, uint32_t flags)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_SOCKET_FCNTL_ENTER), sock, cmd, flags);
}

static inline void ctf_top_socket_fcntl_exit(int32_t sock, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_SOCKET_FCNTL_EXIT), sock, ret);
}

static inline void ctf_top_socket_ioctl_enter(int32_t sock, uint32_t req)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_SOCKET_IOCTL_ENTER), sock, req);
}

static inline void ctf_top_socket_ioctl_exit(int32_t sock, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_SOCKET_IOCTL_EXIT), sock, ret);
}

static inline void ctf_top_socket_poll_enter(uint32_t fds, uint32_t nfds, int32_t timeout)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_SOCKET_POLL_ENTER), fds, nfds, timeout);
}

static inline void ctf_top_socket_poll_value(int32_t fd, uint16_t flag)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_SOCKET_POLL_VALUE), fd, flag);
}

static inline void ctf_top_socket_poll_exit(uint32_t fds, int nfds, int ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_SOCKET_POLL_EXIT), fds, nfds, ret);
}

static inline void ctf_top_socket_getsockopt_enter(int32_t sock, uint32_t level, uint32_t optname)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_SOCKET_GETSOCKOPT_ENTER), sock, level, optname);
}

static inline void ctf_top_socket_getsockopt_exit(int32_t sock, uint32_t level, uint32_t optname,
						  uint32_t optval, uint32_t optlen, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_SOCKET_GETSOCKOPT_EXIT), sock, level, optname,
		  optval, optlen, ret);
}

static inline void ctf_top_socket_setsockopt_enter(int32_t sock, uint32_t level, uint32_t optname,
						   uint32_t optval, uint32_t optlen)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_SOCKET_SETSOCKOPT_ENTER), sock, level, optname,
		  optval, optlen);
}

static inline void ctf_top_socket_setsockopt_exit(int32_t sock, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_SOCKET_SETSOCKOPT_EXIT), sock, ret);
}

static inline void ctf_top_socket_getpeername_enter(int32_t sock)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_SOCKET_GETPEERNAME_ENTER), sock);
}

static inline void ctf_top_socket_getpeername_exit(int32_t sock, ctf_net_bounded_string_t addr,
						   uint32_t addrlen, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_SOCKET_GETPEERNAME_EXIT), sock, addr, addrlen,
		  ret);
}

static inline void ctf_top_socket_getsockname_enter(int32_t sock)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_SOCKET_GETSOCKNAME_ENTER), sock);
}

static inline void ctf_top_socket_getsockname_exit(int32_t sock, ctf_net_bounded_string_t addr,
						   uint32_t addrlen, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_SOCKET_GETSOCKNAME_EXIT), sock, addr, addrlen,
		  ret);
}

static inline void ctf_top_socket_socketpair_enter(uint32_t family, uint32_t type, uint32_t proto,
						   uint32_t sv)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_SOCKET_SOCKETPAIR_ENTER), family, type, proto,
		  sv);
}

static inline void ctf_top_socket_socketpair_exit(int32_t sock_A, int32_t sock_B, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_SOCKET_SOCKETPAIR_EXIT), sock_A, sock_B, ret);
}

static inline void ctf_top_net_recv_data_enter(int32_t if_index, uint32_t iface, uint32_t pkt,
					       uint32_t len)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_NET_RECV_DATA_ENTER), if_index, iface, pkt, len);
}

static inline void ctf_top_net_recv_data_exit(int32_t if_index, uint32_t iface, uint32_t pkt,
					      int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_NET_RECV_DATA_EXIT), if_index, iface, pkt, ret);
}

static inline void ctf_top_net_send_data_enter(int32_t if_index, uint32_t iface, uint32_t pkt,
					       uint32_t len)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_NET_SEND_DATA_ENTER), if_index, iface, pkt, len);
}

static inline void ctf_top_net_send_data_exit(int32_t if_index, uint32_t iface, uint32_t pkt,
					      int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_NET_SEND_DATA_EXIT), if_index, iface, pkt, ret);
}

static inline void ctf_top_net_rx_time(int32_t if_index, uint32_t iface, uint32_t pkt,
				       uint32_t priority, uint32_t tc, uint32_t duration)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_NET_RX_TIME), if_index, iface, pkt, priority, tc,
		  duration);
}

static inline void ctf_top_net_tx_time(int32_t if_index, uint32_t iface, uint32_t pkt,
				       uint32_t priority, uint32_t tc, uint32_t duration)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_NET_TX_TIME), if_index, iface, pkt, priority, tc,
		  duration);
}

static inline void ctf_named_event(ctf_bounded_string_t name, uint32_t arg0, uint32_t arg1)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_NAMED_EVENT), name, arg0, arg1);
}

static inline void ctf_sys_init_enter(ctf_bounded_string_t name, uint32_t fn, uint8_t level)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_SYS_INIT_ENTER), name, fn, level);
}

static inline void ctf_sys_init_exit(ctf_bounded_string_t name, uint32_t fn, uint8_t level,
				     int32_t result)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_SYS_INIT_EXIT), name, fn, level, result);
}

/* GPIO */
static inline void ctf_top_gpio_pin_interrupt_configure_enter(uint32_t port, uint32_t pin,
							      uint32_t flags)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_GPIO_PIN_CONFIGURE_INTERRUPT_ENTER), port, pin,
		  flags);
}

static inline void ctf_top_gpio_pin_interrupt_configure_exit(uint32_t port, uint32_t pin,
							     int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_GPIO_PIN_CONFIGURE_INTERRUPT_EXIT), port, pin,
		  ret);
}

static inline void ctf_top_gpio_pin_configure_enter(uint32_t port, uint32_t pin, uint32_t flags)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_GPIO_PIN_CONFIGURE_ENTER), port, pin, flags);
}

static inline void ctf_top_gpio_pin_configure_exit(uint32_t port, uint32_t pin, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_GPIO_PIN_CONFIGURE_EXIT), port, pin, ret);
}

static inline void ctf_top_gpio_port_get_direction_enter(uint32_t port, uint32_t map,
							 uint32_t inputs, uint32_t outputs)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_GPIO_PORT_GET_DIRECTION_ENTER), port, map, inputs,
		  outputs);
}

static inline void ctf_top_gpio_port_get_direction_exit(uint32_t port, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_GPIO_PORT_GET_DIRECTION_EXIT), port, ret);
}

static inline void ctf_top_gpio_pin_get_config_enter(uint32_t port, uint32_t pin, uint32_t flags)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_GPIO_PIN_GET_CONFIG_ENTER), port, pin, flags);
}

static inline void ctf_top_gpio_pin_get_config_exit(uint32_t port, uint32_t pin, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_GPIO_PIN_GET_CONFIG_EXIT), port, pin, ret);
}

static inline void ctf_top_gpio_port_get_raw_enter(uint32_t port, uint32_t value)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_GPIO_PORT_GET_RAW_ENTER), port, value);
}

static inline void ctf_top_gpio_port_get_raw_exit(uint32_t port, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_GPIO_PORT_GET_RAW_EXIT), port, ret);
}

static inline void ctf_top_gpio_port_set_masked_raw_enter(uint32_t port, uint32_t mask,
							  uint32_t value)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_GPIO_PORT_SET_MASKED_RAW_ENTER), port, mask,
		  value);
}

static inline void ctf_top_gpio_port_set_masked_raw_exit(uint32_t port, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_GPIO_PORT_SET_MASKED_RAW_EXIT), port, ret);
}

static inline void ctf_top_gpio_port_set_bits_raw_enter(uint32_t port, uint32_t pins)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_GPIO_PORT_SET_BITS_RAW_ENTER), port, pins);
}

static inline void ctf_top_gpio_port_set_bits_raw_exit(uint32_t port, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_GPIO_PORT_SET_BITS_RAW_EXIT), port, ret);
}

static inline void ctf_top_gpio_port_clear_bits_raw_enter(uint32_t port, uint32_t pins)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_GPIO_PORT_CLEAR_BITS_RAW_ENTER), port, pins);
}

static inline void ctf_top_gpio_port_clear_bits_raw_exit(uint32_t port, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_GPIO_PORT_CLEAR_BITS_RAW_EXIT), port, ret);
}

static inline void ctf_top_gpio_port_toggle_bits_enter(uint32_t port, uint32_t pins)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_GPIO_PORT_TOGGLE_BITS_ENTER), port, pins);
}

static inline void ctf_top_gpio_port_toggle_bits_exit(uint32_t port, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_GPIO_PORT_TOGGLE_BITS_EXIT), port, ret);
}

static inline void ctf_top_gpio_init_callback_enter(uint32_t callback, uint32_t handler,
						    uint32_t pin_mask)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_GPIO_INIT_CALLBACK_ENTER), callback, handler,
		  pin_mask);
}

static inline void ctf_top_gpio_init_callback_exit(uint32_t callback)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_GPIO_INIT_CALLBACK_EXIT), callback);
}

static inline void ctf_top_gpio_add_callback_enter(uint32_t port, uint32_t callback)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_GPIO_ADD_CALLBACK_ENTER), port, callback);
}

static inline void ctf_top_gpio_add_callback_exit(uint32_t port, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_GPIO_ADD_CALLBACK_EXIT), port, ret);
}

static inline void ctf_top_gpio_remove_callback_enter(uint32_t port, uint32_t callback)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_GPIO_REMOVE_CALLBACK_ENTER), port, callback);
}

static inline void ctf_top_gpio_remove_callback_exit(uint32_t port, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_GPIO_REMOVE_CALLBACK_EXIT), port, ret);
}

static inline void ctf_top_gpio_get_pending_int_enter(uint32_t dev)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_GPIO_GET_PENDING_INT_ENTER), dev);
}

static inline void ctf_top_gpio_get_pending_int_exit(uint32_t dev, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_GPIO_GET_PENDING_INT_EXIT), dev, ret);
}

static inline void ctf_top_gpio_fire_callbacks_enter(uint32_t list, uint32_t port, uint32_t pins)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_GPIO_FIRE_CALLBACKS_ENTER), list, port, pins);
}

static inline void ctf_top_gpio_fire_callback(uint32_t port, uint32_t cb)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_GPIO_FIRE_CALLBACK), port, cb);
}

/* Mailbox */
static inline void ctf_top_mbox_init(uint32_t mbox_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_MBOX_INIT), mbox_id);
}

static inline void ctf_top_mbox_message_put_enter(uint32_t mbox_id, uint32_t timeout)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_MBOX_MESSAGE_PUT_ENTER), mbox_id, timeout);
}

static inline void ctf_top_mbox_message_put_blocking(uint32_t mbox_id, uint32_t timeout)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_MBOX_MESSAGE_PUT_BLOCKING), mbox_id, timeout);
}

static inline void ctf_top_mbox_message_put_exit(uint32_t mbox_id, uint32_t timeout, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_MBOX_MESSAGE_PUT_EXIT), mbox_id, timeout, ret);
}

static inline void ctf_top_mbox_put_enter(uint32_t mbox_id, uint32_t timeout)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_MBOX_PUT_ENTER), mbox_id, timeout);
}

static inline void ctf_top_mbox_put_exit(uint32_t mbox_id, uint32_t timeout, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_MBOX_PUT_EXIT), mbox_id, timeout, ret);
}

static inline void ctf_top_mbox_async_put_enter(uint32_t mbox_id, uint32_t sem_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_MBOX_ASYNC_PUT_ENTER), mbox_id, sem_id);
}

static inline void ctf_top_mbox_async_put_exit(uint32_t mbox_id, uint32_t sem_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_MBOX_ASYNC_PUT_EXIT), mbox_id, sem_id);
}

static inline void ctf_top_mbox_get_enter(uint32_t mbox_id, uint32_t timeout)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_MBOX_GET_ENTER), mbox_id, timeout);
}

static inline void ctf_top_mbox_get_blocking(uint32_t mbox_id, uint32_t timeout)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_MBOX_GET_BLOCKING), mbox_id, timeout);
}

static inline void ctf_top_mbox_get_exit(uint32_t mbox_id, uint32_t timeout, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_MBOX_GET_EXIT), mbox_id, timeout, ret);
}

static inline void ctf_top_mbox_data_get(uint32_t msg_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_MBOX_DATA_GET), msg_id);
}

/* Event */
static inline void ctf_top_event_init(uint32_t event_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_EVENT_INIT), event_id);
}

static inline void ctf_top_event_post_enter(uint32_t event_id, uint32_t events,
					    uint32_t events_mask)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_EVENT_POST_ENTER), event_id, events, events_mask);
}

static inline void ctf_top_event_post_exit(uint32_t event_id, uint32_t events, uint32_t events_mask)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_EVENT_POST_EXIT), event_id, events, events_mask);
}

static inline void ctf_top_event_wait_enter(uint32_t event_id, uint32_t events, uint32_t options,
					    uint32_t timeout)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_EVENT_WAIT_ENTER), event_id, events, options,
		  timeout);
}

static inline void ctf_top_event_wait_blocking(uint32_t event_id, uint32_t events, uint32_t options,
					       uint32_t timeout)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_EVENT_WAIT_BLOCKING), event_id, events, options,
		  timeout);
}

static inline void ctf_top_event_wait_exit(uint32_t event_id, uint32_t events, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_EVENT_WAIT_EXIT), event_id, events, ret);
}

/* Queue */

static inline void ctf_top_queue_init(uint32_t queue_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_QUEUE_INIT), queue_id);
}

static inline void ctf_top_queue_cancel_wait(uint32_t queue_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_QUEUE_CANCEL_WAIT), queue_id);
}

static inline void ctf_top_queue_queue_insert_enter(uint32_t queue_id, uint8_t alloc)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_QUEUE_QUEUE_INSERT_ENTER), queue_id, alloc);
}

static inline void ctf_top_queue_queue_insert_blocking(uint32_t queue_id, uint8_t alloc,
						       uint32_t timeout)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_QUEUE_QUEUE_INSERT_BLOCKING), queue_id, alloc,
		  timeout);
}

static inline void ctf_top_queue_queue_insert_exit(uint32_t queue_id, uint8_t alloc, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_QUEUE_QUEUE_INSERT_EXIT), queue_id, alloc, ret);
}

static inline void ctf_top_queue_append_enter(uint32_t queue_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_QUEUE_APPEND_ENTER), queue_id);
}

static inline void ctf_top_queue_append_exit(uint32_t queue_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_QUEUE_APPEND_EXIT), queue_id);
}

static inline void ctf_top_queue_alloc_append_enter(uint32_t queue_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_QUEUE_ALLOC_APPEND_ENTER), queue_id);
}

static inline void ctf_top_queue_alloc_append_exit(uint32_t queue_id, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_QUEUE_ALLOC_APPEND_EXIT), queue_id, ret);
}

static inline void ctf_top_queue_prepend_enter(uint32_t queue_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_QUEUE_PREPEND_ENTER), queue_id);
}

static inline void ctf_top_queue_prepend_exit(uint32_t queue_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_QUEUE_PREPEND_EXIT), queue_id);
}

static inline void ctf_top_queue_alloc_prepend_enter(uint32_t queue_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_QUEUE_ALLOC_PREPEND_ENTER), queue_id);
}

static inline void ctf_top_queue_alloc_prepend_exit(uint32_t queue_id, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_QUEUE_ALLOC_PREPEND_EXIT), queue_id, ret);
}

static inline void ctf_top_queue_insert_enter(uint32_t queue_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_QUEUE_INSERT_ENTER), queue_id);
}

static inline void ctf_top_queue_insert_exit(uint32_t queue_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_QUEUE_INSERT_EXIT), queue_id);
}

static inline void ctf_top_queue_append_list_enter(uint32_t queue_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_QUEUE_APPEND_LIST_ENTER), queue_id);
}

static inline void ctf_top_queue_append_list_exit(uint32_t queue_id, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_QUEUE_APPEND_LIST_EXIT), queue_id, ret);
}

static inline void ctf_top_queue_merge_slist_enter(uint32_t queue_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_QUEUE_MERGE_SLIST_ENTER), queue_id);
}

static inline void ctf_top_queue_merge_slist_exit(uint32_t queue_id, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_QUEUE_MERGE_SLIST_EXIT), queue_id, ret);
}

static inline void ctf_top_queue_get_enter(uint32_t queue_id, uint32_t timeout)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_QUEUE_GET_ENTER), queue_id, timeout);
}

static inline void ctf_top_queue_get_blocking(uint32_t queue_id, uint32_t timeout)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_QUEUE_GET_BLOCKING), queue_id, timeout);
}

static inline void ctf_top_queue_get_exit(uint32_t queue_id, uint32_t timeout, uint32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_QUEUE_GET_EXIT), queue_id, timeout, ret);
}

static inline void ctf_top_queue_remove_enter(uint32_t queue_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_QUEUE_REMOVE_ENTER), queue_id);
}

static inline void ctf_top_queue_remove_exit(uint32_t queue_id, uint8_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_QUEUE_REMOVE_EXIT), queue_id, ret);
}

static inline void ctf_top_queue_unique_append_enter(uint32_t queue_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_QUEUE_UNIQUE_APPEND_ENTER), queue_id);
}

static inline void ctf_top_queue_unique_append_exit(uint32_t queue_id, uint8_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_QUEUE_UNIQUE_APPEND_EXIT), queue_id, ret);
}

static inline void ctf_top_queue_peek_head(uint32_t queue_id, uint32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_QUEUE_PEEK_HEAD), queue_id, ret);
}

static inline void ctf_top_queue_peek_tail(uint32_t queue_id, uint32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_QUEUE_PEEK_TAIL), queue_id, ret);
}

/* FIFO */

static inline void ctf_top_fifo_init_enter(uint32_t fifo_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_FIFO_INIT_ENTER), fifo_id);
}

static inline void ctf_top_fifo_init_exit(uint32_t fifo_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_FIFO_INIT_EXIT), fifo_id);
}

static inline void ctf_top_fifo_cancel_wait_enter(uint32_t fifo_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_FIFO_CANCEL_WAIT_ENTER), fifo_id);
}

static inline void ctf_top_fifo_cancel_wait_exit(uint32_t fifo_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_FIFO_CANCEL_WAIT_EXIT), fifo_id);
}

static inline void ctf_top_fifo_put_enter(uint32_t fifo_id, uint32_t data)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_FIFO_PUT_ENTER), fifo_id, data);
}

static inline void ctf_top_fifo_put_exit(uint32_t fifo_id, uint32_t data)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_FIFO_PUT_EXIT), fifo_id, data);
}

static inline void ctf_top_fifo_alloc_put_enter(uint32_t fifo_id, uint32_t data)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_FIFO_ALLOC_PUT_ENTER), fifo_id, data);
}

static inline void ctf_top_fifo_alloc_put_exit(uint32_t fifo_id, uint32_t data, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_FIFO_ALLOC_PUT_EXIT), fifo_id, data, ret);
}

static inline void ctf_top_fifo_put_list_enter(uint32_t fifo_id, uint32_t head, uint32_t tail)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_FIFO_PUT_LIST_ENTER), fifo_id, head, tail);
}

static inline void ctf_top_fifo_put_list_exit(uint32_t fifo_id, uint32_t head, uint32_t tail)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_FIFO_PUT_LIST_EXIT), fifo_id, head, tail);
}

static inline void ctf_top_fifo_put_slist_enter(uint32_t fifo_id, uint32_t list)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_FIFO_PUT_SLIST_ENTER), fifo_id, list);
}

static inline void ctf_top_fifo_put_slist_exit(uint32_t fifo_id, uint32_t list)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_FIFO_PUT_SLIST_EXIT), fifo_id, list);
}

static inline void ctf_top_fifo_get_enter(uint32_t fifo_id, uint32_t timeout)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_FIFO_GET_ENTER), fifo_id, timeout);
}

static inline void ctf_top_fifo_get_exit(uint32_t fifo_id, uint32_t timeout, uint32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_FIFO_GET_EXIT), fifo_id, timeout, ret);
}

static inline void ctf_top_fifo_peek_head_enter(uint32_t fifo_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_FIFO_PEEK_HEAD_ENTER), fifo_id);
}

static inline void ctf_top_fifo_peek_head_exit(uint32_t fifo_id, uint32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_FIFO_PEEK_HEAD_EXIT), fifo_id, ret);
}

static inline void ctf_top_fifo_peek_tail_enter(uint32_t fifo_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_FIFO_PEEK_TAIL_ENTER), fifo_id);
}

static inline void ctf_top_fifo_peek_tail_exit(uint32_t fifo_id, uint32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_FIFO_PEEK_TAIL_EXIT), fifo_id, ret);
}

/* LIFO */

static inline void ctf_top_lifo_init_enter(uint32_t lifo_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_LIFO_INIT_ENTER), lifo_id);
}

static inline void ctf_top_lifo_init_exit(uint32_t lifo_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_LIFO_INIT_EXIT), lifo_id);
}

static inline void ctf_top_lifo_put_enter(uint32_t lifo_id, uint32_t data)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_LIFO_PUT_ENTER), lifo_id, data);
}

static inline void ctf_top_lifo_put_exit(uint32_t lifo_id, uint32_t data)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_LIFO_PUT_EXIT), lifo_id, data);
}

static inline void ctf_top_lifo_alloc_put_enter(uint32_t lifo_id, uint32_t data)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_LIFO_ALLOC_PUT_ENTER), lifo_id, data);
}

static inline void ctf_top_lifo_alloc_put_exit(uint32_t lifo_id, uint32_t data, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_LIFO_ALLOC_PUT_EXIT), lifo_id, data, ret);
}

static inline void ctf_top_lifo_get_enter(uint32_t lifo_id, uint32_t timeout)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_LIFO_GET_ENTER), lifo_id, timeout);
}

static inline void ctf_top_lifo_get_exit(uint32_t lifo_id, uint32_t timeout, uint32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_LIFO_GET_EXIT), lifo_id, timeout, ret);
}

/* Stack */

static inline void ctf_top_stack_init(uint32_t stack_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_STACK_INIT), stack_id);
}

static inline void ctf_top_stack_alloc_init_enter(uint32_t stack_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_STACK_ALLOC_INIT_ENTER), stack_id);
}

static inline void ctf_top_stack_alloc_init_exit(uint32_t stack_id, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_STACK_ALLOC_INIT_EXIT), stack_id, ret);
}

static inline void ctf_top_stack_cleanup_enter(uint32_t stack_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_STACK_CLEANUP_ENTER), stack_id);
}

static inline void ctf_top_stack_cleanup_exit(uint32_t stack_id, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_STACK_CLEANUP_EXIT), stack_id, ret);
}

static inline void ctf_top_stack_push_enter(uint32_t stack_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_STACK_PUSH_ENTER), stack_id);
}

static inline void ctf_top_stack_push_exit(uint32_t stack_id, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_STACK_PUSH_EXIT), stack_id, ret);
}

static inline void ctf_top_stack_pop_enter(uint32_t stack_id, uint32_t timeout)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_STACK_POP_ENTER), stack_id, timeout);
}

static inline void ctf_top_stack_pop_blocking(uint32_t stack_id, uint32_t timeout)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_STACK_POP_BLOCKING), stack_id, timeout);
}

static inline void ctf_top_stack_pop_exit(uint32_t stack_id, uint32_t timeout, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_STACK_POP_EXIT), stack_id, timeout, ret);
}

/* Heap */

static inline void ctf_top_heap_init(uint32_t heap_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_HEAP_INIT), heap_id);
}

static inline void ctf_top_heap_aligned_alloc_enter(uint32_t heap_id, uint32_t timeout)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_HEAP_ALIGNED_ALLOC_ENTER), heap_id, timeout);
}

static inline void ctf_top_heap_alloc_helper_blocking(uint32_t heap_id, uint32_t timeout)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_HEAP_ALLOC_HELPER_BLOCKING), heap_id, timeout);
}

static inline void ctf_top_heap_aligned_alloc_exit(uint32_t heap_id, uint32_t timeout, uint32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_HEAP_ALIGNED_ALLOC_EXIT), heap_id, timeout, ret);
}

static inline void ctf_top_heap_alloc_enter(uint32_t heap_id, uint32_t timeout)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_HEAP_ALLOC_ENTER), heap_id, timeout);
}

static inline void ctf_top_heap_alloc_exit(uint32_t heap_id, uint32_t timeout, uint32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_HEAP_ALLOC_EXIT), heap_id, timeout, ret);
}

static inline void ctf_top_heap_calloc_enter(uint32_t heap_id, uint32_t timeout)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_HEAP_CALLOC_ENTER), heap_id, timeout);
}

static inline void ctf_top_heap_calloc_exit(uint32_t heap_id, uint32_t timeout, uint32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_HEAP_CALLOC_EXIT), heap_id, timeout, ret);
}

static inline void ctf_top_heap_free(uint32_t heap_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_HEAP_FREE), heap_id);
}

static inline void ctf_top_heap_realloc_enter(uint32_t heap_id, uint32_t ptr, uint32_t bytes,
					      uint32_t timeout)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_HEAP_REALLOC_ENTER), heap_id, ptr, bytes,
		  timeout);
}

static inline void ctf_top_heap_realloc_exit(uint32_t heap_id, uint32_t ptr, uint32_t bytes,
					     uint32_t timeout, uint32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_HEAP_REALLOC_EXIT), heap_id, ptr, bytes, timeout,
		  ret);
}

/* System heap */

static inline void ctf_top_heap_sys_k_aligned_alloc_enter(uint32_t heap_sys_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_HEAP_SYS_K_ALIGNED_ALLOC_ENTER), heap_sys_id);
}

static inline void ctf_top_heap_sys_k_aligned_alloc_exit(uint32_t heap_sys_id, uint32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_HEAP_SYS_K_ALIGNED_ALLOC_EXIT), heap_sys_id, ret);
}

static inline void ctf_top_heap_sys_k_malloc_enter(uint32_t heap_sys_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_HEAP_SYS_K_MALLOC_ENTER), heap_sys_id);
}

static inline void ctf_top_heap_sys_k_malloc_exit(uint32_t heap_sys_id, uint32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_HEAP_SYS_K_MALLOC_EXIT), heap_sys_id, ret);
}

static inline void ctf_top_heap_sys_k_calloc_enter(uint32_t heap_sys_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_HEAP_SYS_K_CALLOC_ENTER), heap_sys_id);
}

static inline void ctf_top_heap_sys_k_calloc_exit(uint32_t heap_sys_id, uint32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_HEAP_SYS_K_CALLOC_EXIT), heap_sys_id, ret);
}

static inline void ctf_top_heap_sys_k_free_enter(uint32_t heap_sys_id, uint32_t heap_ref)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_HEAP_SYS_K_FREE_ENTER), heap_sys_id, heap_ref);
}

static inline void ctf_top_heap_sys_k_free_exit(uint32_t heap_sys_id, uint32_t heap_ref)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_HEAP_SYS_K_FREE_EXIT), heap_sys_id, heap_ref);
}

static inline void ctf_top_heap_sys_k_realloc_enter(uint32_t heap_sys_id, uint32_t ptr)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_HEAP_SYS_K_REALLOC_ENTER), heap_sys_id, ptr);
}

static inline void ctf_top_heap_sys_k_realloc_exit(uint32_t heap_sys_id, uint32_t ptr, uint32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_HEAP_SYS_K_REALLOC_EXIT), heap_sys_id, ptr, ret);
}

/* Pipe */

static inline void ctf_top_pipe_init(uint32_t pipe_id, uint32_t buffer, uint32_t size)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_PIPE_INIT), pipe_id, buffer, size);
}

static inline void ctf_top_pipe_reset_enter(uint32_t pipe_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_PIPE_RESET_ENTER), pipe_id);
}

static inline void ctf_top_pipe_reset_exit(uint32_t pipe_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_PIPE_RESET_EXIT), pipe_id);
}

static inline void ctf_top_pipe_close_enter(uint32_t pipe_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_PIPE_CLOSE_ENTER), pipe_id);
}

static inline void ctf_top_pipe_close_exit(uint32_t pipe_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_PIPE_CLOSE_EXIT), pipe_id);
}

static inline void ctf_top_pipe_write_enter(uint32_t pipe_id, uint32_t data, uint32_t len,
					    uint32_t timeout)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_PIPE_WRITE_ENTER), pipe_id, data, len, timeout);
}

static inline void ctf_top_pipe_write_blocking(uint32_t pipe_id, uint32_t timeout)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_PIPE_WRITE_BLOCKING), pipe_id, timeout);
}

static inline void ctf_top_pipe_write_exit(uint32_t pipe_id, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_PIPE_WRITE_EXIT), pipe_id, ret);
}

static inline void ctf_top_pipe_read_enter(uint32_t pipe_id, uint32_t data, uint32_t len,
					   uint32_t timeout)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_PIPE_READ_ENTER), pipe_id, data, len, timeout);
}

static inline void ctf_top_pipe_read_blocking(uint32_t pipe_id, uint32_t timeout)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_PIPE_READ_BLOCKING), pipe_id, timeout);
}

static inline void ctf_top_pipe_read_exit(uint32_t pipe_id, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_PIPE_READ_EXIT), pipe_id, ret);
}

/* RTIO */

static inline void ctf_top_rtio_submit_enter(uint32_t rtio_id, uint32_t wait_count)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_RTIO_SUBMIT_ENTER), rtio_id, wait_count);
}

static inline void ctf_top_rtio_submit_exit(uint32_t rtio_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_RTIO_SUBMIT_EXIT), rtio_id);
}

static inline void ctf_top_rtio_sqe_acquire_enter(uint32_t rtio_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_RTIO_SQE_ACQUIRE_ENTER), rtio_id);
}

static inline void ctf_top_rtio_sqe_acquire_exit(uint32_t rtio_id, uint32_t sqe)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_RTIO_SQE_ACQUIRE_EXIT), rtio_id, sqe);
}

static inline void ctf_top_rtio_sqe_cancel(uint16_t index, uint16_t generation)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_RTIO_SQE_CANCEL), index, generation);
}

static inline void ctf_top_rtio_cqe_submit_enter(uint32_t rtio_id, int32_t result, uint32_t flags)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_RTIO_CQE_SUBMIT_ENTER), rtio_id, result, flags);
}

static inline void ctf_top_rtio_cqe_submit_exit(uint32_t rtio_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_RTIO_CQE_SUBMIT_EXIT), rtio_id);
}

static inline void ctf_top_rtio_cqe_acquire_enter(uint32_t rtio_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_RTIO_CQE_ACQUIRE_ENTER), rtio_id);
}

static inline void ctf_top_rtio_cqe_acquire_exit(uint32_t rtio_id, uint32_t cqe)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_RTIO_CQE_ACQUIRE_EXIT), rtio_id, cqe);
}

static inline void ctf_top_rtio_cqe_release(uint32_t rtio_id, uint32_t cqe)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_RTIO_CQE_RELEASE), rtio_id, cqe);
}

static inline void ctf_top_rtio_cqe_consume_enter(uint32_t rtio_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_RTIO_CQE_CONSUME_ENTER), rtio_id);
}

static inline void ctf_top_rtio_cqe_consume_exit(uint32_t rtio_id, uint32_t cqe)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_RTIO_CQE_CONSUME_EXIT), rtio_id, cqe);
}

static inline void ctf_top_rtio_txn_next_enter(uint32_t rtio_id, uint32_t iodev_sqe)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_RTIO_TXN_NEXT_ENTER), rtio_id, iodev_sqe);
}

static inline void ctf_top_rtio_txn_next_exit(uint32_t rtio_id, uint32_t iodev_sqe)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_RTIO_TXN_NEXT_EXIT), rtio_id, iodev_sqe);
}

static inline void ctf_top_rtio_chain_next_enter(uint32_t rtio_id, uint32_t iodev_sqe)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_RTIO_CHAIN_NEXT_ENTER), rtio_id, iodev_sqe);
}

static inline void ctf_top_rtio_chain_next_exit(uint32_t rtio_id, uint32_t iodev_sqe)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_RTIO_CHAIN_NEXT_EXIT), rtio_id, iodev_sqe);
}

/* PM device runtime */

static inline void ctf_top_pm_device_runtime_get_enter(uint32_t pm_device_runtime_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_PM_DEVICE_RUNTIME_GET_ENTER),
		  pm_device_runtime_id);
}

static inline void ctf_top_pm_device_runtime_get_exit(uint32_t pm_device_runtime_id, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_PM_DEVICE_RUNTIME_GET_EXIT), pm_device_runtime_id,
		  ret);
}

static inline void ctf_top_pm_device_runtime_put_enter(uint32_t pm_device_runtime_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_PM_DEVICE_RUNTIME_PUT_ENTER),
		  pm_device_runtime_id);
}

static inline void ctf_top_pm_device_runtime_put_exit(uint32_t pm_device_runtime_id, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_PM_DEVICE_RUNTIME_PUT_EXIT), pm_device_runtime_id,
		  ret);
}

static inline void ctf_top_pm_device_runtime_put_async_enter(uint32_t pm_device_runtime_id,
							     uint32_t delay)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_PM_DEVICE_RUNTIME_PUT_ASYNC_ENTER),
		  pm_device_runtime_id, delay);
}

static inline void ctf_top_pm_device_runtime_put_async_exit(uint32_t pm_device_runtime_id,
							    uint32_t delay, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_PM_DEVICE_RUNTIME_PUT_ASYNC_EXIT),
		  pm_device_runtime_id, delay, ret);
}

static inline void ctf_top_pm_device_runtime_enable_enter(uint32_t pm_device_runtime_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_PM_DEVICE_RUNTIME_ENABLE_ENTER),
		  pm_device_runtime_id);
}

static inline void ctf_top_pm_device_runtime_enable_exit(uint32_t pm_device_runtime_id, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_PM_DEVICE_RUNTIME_ENABLE_EXIT),
		  pm_device_runtime_id, ret);
}

static inline void ctf_top_pm_device_runtime_disable_enter(uint32_t pm_device_runtime_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_PM_DEVICE_RUNTIME_DISABLE_ENTER),
		  pm_device_runtime_id);
}

static inline void ctf_top_pm_device_runtime_disable_exit(uint32_t pm_device_runtime_id,
							  int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_PM_DEVICE_RUNTIME_DISABLE_EXIT),
		  pm_device_runtime_id, ret);
}

/* PM system */

static inline void ctf_top_pm_system_suspend_enter(int32_t ticks)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_PM_SYSTEM_SUSPEND_ENTER), ticks);
}

static inline void ctf_top_pm_system_suspend_exit(int32_t ticks, uint8_t state)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_PM_SYSTEM_SUSPEND_EXIT), ticks, state);
}
/* Syscall */

static inline void ctf_top_syscall_enter(uint32_t id, ctf_bounded_string_t name)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_SYSCALL_ENTER), id, name);
}

static inline void ctf_top_syscall_exit(uint32_t id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_SYSCALL_EXIT), id);
}

/* zbus */

static inline void ctf_top_zbus_chan_pub_enter(uint32_t chan_id, uint32_t timeout)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_ZBUS_CHAN_PUB_ENTER), chan_id, timeout);
}

static inline void ctf_top_zbus_chan_pub_exit(uint32_t chan_id, uint32_t timeout, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_ZBUS_CHAN_PUB_EXIT), chan_id, timeout, ret);
}

static inline void ctf_top_zbus_chan_read_enter(uint32_t chan_id, uint32_t timeout)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_ZBUS_CHAN_READ_ENTER), chan_id, timeout);
}

static inline void ctf_top_zbus_chan_read_exit(uint32_t chan_id, uint32_t timeout, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_ZBUS_CHAN_READ_EXIT), chan_id, timeout, ret);
}

static inline void ctf_top_zbus_chan_notify_enter(uint32_t chan_id, uint32_t timeout)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_ZBUS_CHAN_NOTIFY_ENTER), chan_id, timeout);
}

static inline void ctf_top_zbus_chan_notify_exit(uint32_t chan_id, uint32_t timeout, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_ZBUS_CHAN_NOTIFY_EXIT), chan_id, timeout, ret);
}

static inline void ctf_top_zbus_chan_claim_enter(uint32_t chan_id, uint32_t timeout)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_ZBUS_CHAN_CLAIM_ENTER), chan_id, timeout);
}

static inline void ctf_top_zbus_chan_claim_exit(uint32_t chan_id, uint32_t timeout, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_ZBUS_CHAN_CLAIM_EXIT), chan_id, timeout, ret);
}

static inline void ctf_top_zbus_chan_finish_enter(uint32_t chan_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_ZBUS_CHAN_FINISH_ENTER), chan_id);
}

static inline void ctf_top_zbus_chan_finish_exit(uint32_t chan_id, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_ZBUS_CHAN_FINISH_EXIT), chan_id, ret);
}

static inline void ctf_top_zbus_sub_wait_enter(uint32_t sub_id, uint32_t timeout)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_ZBUS_SUB_WAIT_ENTER), sub_id, timeout);
}

static inline void ctf_top_zbus_sub_wait_exit(uint32_t sub_id, uint32_t timeout, uint32_t chan_id,
					      int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_ZBUS_SUB_WAIT_EXIT), sub_id, timeout, chan_id,
		  ret);
}

static inline void ctf_top_zbus_sub_wait_msg_enter(uint32_t sub_id, uint32_t timeout)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_ZBUS_SUB_WAIT_MSG_ENTER), sub_id, timeout);
}

static inline void ctf_top_zbus_sub_wait_msg_exit(uint32_t sub_id, uint32_t timeout,
						  uint32_t chan_id, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_ZBUS_SUB_WAIT_MSG_EXIT), sub_id, timeout, chan_id,
		  ret);
}

static inline void ctf_top_zbus_obs_notify_enter(uint32_t obs_id, uint32_t chan_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_ZBUS_OBS_NOTIFY_ENTER), obs_id, chan_id);
}

static inline void ctf_top_zbus_obs_notify_exit(uint32_t obs_id, uint32_t chan_id, int32_t ret)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_ZBUS_OBS_NOTIFY_EXIT), obs_id, chan_id, ret);
}

static inline void ctf_top_zbus_async_listener_enter(uint32_t listener_id, uint32_t chan_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_ZBUS_ASYNC_LISTENER_ENTER), listener_id, chan_id);
}

static inline void ctf_top_zbus_async_listener_exit(uint32_t listener_id, uint32_t chan_id)
{
	CTF_EVENT(CTF_LITERAL(uint16_t, CTF_EVENT_ZBUS_ASYNC_LISTENER_EXIT), listener_id, chan_id);
}

#endif /* SUBSYS_DEBUG_TRACING_CTF_TOP_H */
