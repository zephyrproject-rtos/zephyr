/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Emit a deterministic sequence of tracepoints so an out-of-target pytest
 * harness can decode the resulting CTF stream (written to a file by the POSIX
 * backend) and assert that the expected events - across several object types -
 * are present with sane fields. See pytest/test_ctf_trace.py.
 */

#include <zephyr/kernel.h>
#include <zephyr/zbus/zbus.h>

static K_SEM_DEFINE(sem, 0, 1);
static K_MUTEX_DEFINE(mutex);
static struct k_queue queue;
static struct k_fifo fifo;
static struct k_lifo lifo;
static struct k_stack stack;
static stack_data_t stack_buf[2];
K_HEAP_DEFINE(heap, 256);

static struct item {
	void *reserved;
	uint32_t v;
} item;

static K_THREAD_STACK_DEFINE(worker_stack, 512);
static struct k_thread worker;

static void worker_fn(void *a, void *b, void *c)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);
}

struct zmsg {
	uint32_t v;
};

static bool zreject(const void *msg, size_t msg_size)
{
	ARG_UNUSED(msg);
	ARG_UNUSED(msg_size);

	return false;
}

ZBUS_CHAN_DEFINE(zchan, struct zmsg, NULL, NULL, ZBUS_OBSERVERS(zlis, zsub, zmsub, zalis),
		 ZBUS_MSG_INIT(.v = 0));
ZBUS_CHAN_DEFINE(zvchan, struct zmsg, zreject, NULL, ZBUS_OBSERVERS_EMPTY, ZBUS_MSG_INIT(.v = 0));

static K_SEM_DEFINE(zalis_done, 0, 1);

static void zlis_cb(const struct zbus_channel *chan)
{
	ARG_UNUSED(chan);
}

static void zalis_cb(const struct zbus_channel *chan, const void *msg)
{
	ARG_UNUSED(chan);
	ARG_UNUSED(msg);
	k_sem_give(&zalis_done);
}

ZBUS_LISTENER_DEFINE(zlis, zlis_cb);
ZBUS_SUBSCRIBER_DEFINE(zsub, 1);
ZBUS_MSG_SUBSCRIBER_DEFINE(zmsub);
ZBUS_ASYNC_LISTENER_DEFINE(zalis, zalis_cb);
ZBUS_LISTENER_DEFINE(zrt, zlis_cb);

/*
 * Call every traced zbus function, with a failing call for each event that
 * carries a return value. Print the addresses the events identify channels and
 * observers by and the values the failing calls returned, for the harness to
 * check the decoded fields against.
 */
static void trace_zbus(void)
{
	const struct zbus_channel *chan;
	struct zmsg msg = {.v = 1};
	int sub_empty, msub_empty, pub_full, pub_invalid;
	int read_busy, pub_busy, notify_busy, claim_busy;

	/* Nothing is pending: the waits fail and report no channel. */
	sub_empty = zbus_sub_wait(&zsub, &chan, K_NO_WAIT);
	msub_empty = zbus_sub_wait_msg(&zmsub, &chan, &msg, K_NO_WAIT);

	/* Runtime observers are notified after the ZBUS_OBSERVERS() ones. */
	(void)zbus_chan_add_obs(&zchan, &zrt, K_NO_WAIT);

	(void)zbus_chan_pub(&zchan, &msg, K_MSEC(10));
	(void)k_sem_take(&zalis_done, K_FOREVER);
	(void)zbus_sub_wait(&zsub, &chan, K_NO_WAIT);
	(void)zbus_sub_wait_msg(&zmsub, &chan, &msg, K_NO_WAIT);

	/* The notification fills the queue of zsub, which the publication then cannot notify. */
	(void)zbus_chan_notify(&zchan, K_NO_WAIT);
	(void)k_sem_take(&zalis_done, K_FOREVER);
	pub_full = zbus_chan_pub(&zchan, &msg, K_NO_WAIT);
	(void)k_sem_take(&zalis_done, K_FOREVER);

	/* Every operation on a claimed channel fails. */
	(void)zbus_chan_claim(&zchan, K_NO_WAIT);
	read_busy = zbus_chan_read(&zchan, &msg, K_NO_WAIT);
	pub_busy = zbus_chan_pub(&zchan, &msg, K_NO_WAIT);
	notify_busy = zbus_chan_notify(&zchan, K_NO_WAIT);
	claim_busy = zbus_chan_claim(&zchan, K_NO_WAIT);
	(void)zbus_chan_finish(&zchan);

	pub_invalid = zbus_chan_pub(&zvchan, &msg, K_NO_WAIT);

	printk("ZBUS ids chan=%08x vchan=%08x lis=%08x sub=%08x msub=%08x alis=%08x rt=%08x\n",
	       (uint32_t)(uintptr_t)&zchan, (uint32_t)(uintptr_t)&zvchan,
	       (uint32_t)(uintptr_t)&zlis, (uint32_t)(uintptr_t)&zsub, (uint32_t)(uintptr_t)&zmsub,
	       (uint32_t)(uintptr_t)&zalis, (uint32_t)(uintptr_t)&zrt);
	printk("ZBUS rets sub_empty=%d msub_empty=%d pub_full=%d read_busy=%d pub_busy=%d "
	       "notify_busy=%d claim_busy=%d pub_invalid=%d\n",
	       sub_empty, msub_empty, pub_full, read_busy, pub_busy, notify_busy, claim_busy,
	       pub_invalid);
}

int main(void)
{
	k_tid_t tid;
	stack_data_t popped;
	void *mem;

	tid = k_thread_create(&worker, worker_stack, K_THREAD_STACK_SIZEOF(worker_stack),
			      worker_fn, NULL, NULL, NULL, K_PRIO_PREEMPT(1), 0, K_NO_WAIT);
	k_thread_name_set(tid, "worker");
	k_thread_join(tid, K_FOREVER);

	k_sem_give(&sem);
	(void)k_sem_take(&sem, K_NO_WAIT);

	(void)k_mutex_lock(&mutex, K_FOREVER);
	k_mutex_unlock(&mutex);

	k_queue_init(&queue);
	k_queue_append(&queue, &item);
	(void)k_queue_get(&queue, K_NO_WAIT);
	/* Exercise the empty no-wait path without emitting a blocking event. */
	(void)k_queue_get(&queue, K_NO_WAIT);

	k_fifo_init(&fifo);
	k_fifo_put(&fifo, &item);
	(void)k_fifo_get(&fifo, K_NO_WAIT);

	k_lifo_init(&lifo);
	k_lifo_put(&lifo, &item);
	(void)k_lifo_get(&lifo, K_NO_WAIT);

	k_stack_init(&stack, stack_buf, ARRAY_SIZE(stack_buf));
	k_stack_push(&stack, 0xa5);
	(void)k_stack_pop(&stack, &popped, K_NO_WAIT);

	mem = k_heap_alloc(&heap, 32, K_NO_WAIT);
	k_heap_free(&heap, mem);

	trace_zbus();

	printk("CTF TRACE DONE\n");

	k_sleep(K_FOREVER);
	return 0;
}
