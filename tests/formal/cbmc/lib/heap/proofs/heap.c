/*
 * Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief CBMC proofs for the heap allocator, lib/heap/heap.c.
 *
 * The proofs run the allocator on a heap of HEAP_BYTES bytes from its
 * initialization on. They establish that a block lies within the heap memory,
 * is aligned, holds the bytes asked for and overlaps no other block, that the
 * bytes written to a block are still there when it is freed, and that freed
 * memory can be allocated again.
 *
 * sys_heap_init() rounds the address of the memory with integer arithmetic,
 * after which CBMC no longer knows what the heap pointer addresses and every
 * access through it involves all objects. The proofs therefore establish once
 * that the heap starts at the memory, and take the pointer from the memory
 * afterwards.
 */

#include <zephyr/kernel.h>
#include <zephyr/sys/sys_heap.h>
#include <zephyr/sys/util.h>

#include "cbmc_kernel_model.h"

#define HEAP_WORDS 12U
#define HEAP_BYTES (HEAP_WORDS * sizeof(uint64_t))

/* A heap this small has chunk headers of 4 bytes, or of 8 bytes where pointers are that wide. */
#define HEADER_BYTES ((sizeof(void *) > 4U) ? 8U : 4U)

/* Largest block a heap of HEAP_BYTES bytes gives when nothing is allocated: 7 chunk units. */
#define LARGEST_BLOCK (56U - HEADER_BYTES)

/* Blocks the sequence proof holds at a time, their largest size and its operations. */
#define MAX_BLOCKS     2U
#define MAX_BYTES      16U
#define SEQUENCE_STEPS 3

/* Alignment of a block. */
#define BLOCK_ALIGN HEADER_BYTES

/* The heap memory, aligned as the allocator needs it. */
static uint64_t mem[HEAP_WORDS];
static struct sys_heap heap;

/* A block the sequence proof holds, and what it wrote to its ends. */
struct held {
	uint8_t *mem;
	size_t bytes;
	uint8_t first;
	uint8_t last;
};

/* A heap corruption the allocator detects is a proof failure. */
FUNC_NORETURN void z_fatal_error(unsigned int reason, const struct arch_esf *esf)
{
	ARG_UNUSED(reason);
	ARG_UNUSED(esf);

	__CPROVER_assert(false, "the allocator detects no corruption");
	__CPROVER_assume(false);
	CODE_UNREACHABLE;
}

/* The messages of the allocator are not printed. */
void printk(const char *fmt, ...)
{
	ARG_UNUSED(fmt);
}

/* Initialize the heap over arbitrary memory. */
static void heap_setup(void)
{
	cbmc_kernel_model_init(NULL);
	__CPROVER_havoc_object(&mem);

	sys_heap_init(&heap, mem, HEAP_BYTES);

	/* What proof_sys_heap_init() establishes; see the note at the top of the file. */
	__CPROVER_assume(heap.heap == (struct z_heap *)mem);
	heap.heap = (struct z_heap *)mem;
}

/* The block lies within the heap memory and is aligned. */
static bool block_ok(const uint8_t *block, size_t bytes)
{
	return (block >= (const uint8_t *)mem) &&
	       ((block + bytes) <= (const uint8_t *)&mem[HEAP_WORDS]) &&
	       ((((uintptr_t)block) & (BLOCK_ALIGN - 1U)) == 0U);
}

static bool disjoint(const struct held *a, const struct held *b)
{
	return ((a->mem + a->bytes) <= b->mem) || ((b->mem + b->bytes) <= a->mem);
}

/*
 * sys_heap_init() places the heap at the start of memory that is aligned, and
 * leaves it valid.
 */
void proof_sys_heap_init(void)
{
	cbmc_kernel_model_init(NULL);
	__CPROVER_havoc_object(&mem);

	sys_heap_init(&heap, mem, HEAP_BYTES);

	__CPROVER_assert(heap.heap == (struct z_heap *)mem, "the heap starts at the memory");

	heap.heap = (struct z_heap *)mem;
	__CPROVER_assert(sys_heap_validate(&heap), "the heap is valid");
}

/*
 * sys_heap_alloc() on a heap with nothing allocated returns a block for every
 * size up to LARGEST_BLOCK and no block for a size of zero or a larger one,
 * however large.
 */
void proof_sys_heap_alloc(void)
{
	size_t bytes = nondet_size();
	uint8_t *block;

	heap_setup();

	block = sys_heap_alloc(&heap, bytes);

	if ((bytes == 0U) || (bytes > LARGEST_BLOCK)) {
		__CPROVER_assert(block == NULL, "no block is returned");
	} else {
		__CPROVER_assert(block != NULL, "a block is returned");
		__CPROVER_assert(block_ok(block, bytes),
				 "the block lies within the heap memory and is aligned");
		__CPROVER_assert(sys_heap_usable_size(&heap, block) >= bytes,
				 "the block holds the bytes asked for");
	}
}

/*
 * Any sequence of allocations and frees hands out blocks that lie within the
 * heap memory, are aligned and do not overlap, keeps what is written to a
 * block until it is freed, and leaves the heap valid.
 */
void proof_sys_heap_sequence(void)
{
	struct held held[MAX_BLOCKS] = {0};

	heap_setup();

	for (size_t step = 0; step < SEQUENCE_STEPS; step++) {
		size_t which = nondet_bool() ? 1U : 0U;
		struct held *h = &held[which];
		const struct held *other = &held[1U - which];

		if (h->mem == NULL) {
			h->bytes = nondet_size();
			__CPROVER_assume((h->bytes >= 1U) && (h->bytes <= MAX_BYTES));

			h->mem = sys_heap_alloc(&heap, h->bytes);
			if (h->mem == NULL) {
				continue;
			}

			__CPROVER_assert(block_ok(h->mem, h->bytes),
					 "a block lies within the heap memory and is aligned");
			__CPROVER_assert((other->mem == NULL) || disjoint(h, other),
					 "a block does not overlap another one");

			h->first = (uint8_t)nondet_uint();
			h->last = (uint8_t)nondet_uint();
			h->mem[0] = h->first;
			h->mem[h->bytes - 1U] = h->last;
			if (h->bytes == 1U) {
				h->first = h->last;
			}
		} else {
			__CPROVER_assert((h->mem[0] == h->first) &&
					 (h->mem[h->bytes - 1U] == h->last),
					 "a block keeps what was written to it");
			sys_heap_free(&heap, h->mem);
			h->mem = NULL;
		}
	}

	__CPROVER_assert(sys_heap_validate(&heap), "the heap is valid");
}

/*
 * Two blocks freed in either order leave the heap able to give its largest
 * block again.
 */
void proof_sys_heap_free(void)
{
	size_t bytes_a = nondet_size();
	size_t bytes_b = nondet_size();
	uint8_t *a;
	uint8_t *b;

	__CPROVER_assume((bytes_a >= 1U) && (bytes_a <= MAX_BYTES));
	__CPROVER_assume((bytes_b >= 1U) && (bytes_b <= MAX_BYTES));

	heap_setup();

	a = sys_heap_alloc(&heap, bytes_a);
	b = sys_heap_alloc(&heap, bytes_b);
	__CPROVER_assert((a != NULL) && (b != NULL), "two small blocks fit the heap");

	if (nondet_bool()) {
		sys_heap_free(&heap, a);
		sys_heap_free(&heap, b);
	} else {
		sys_heap_free(&heap, b);
		sys_heap_free(&heap, a);
	}

	__CPROVER_assert(sys_heap_alloc(&heap, LARGEST_BLOCK) != NULL,
			 "the freed memory is one block again");
}

/*
 * sys_heap_aligned_alloc() returns a block at an address that is a multiple of
 * the alignment asked for, and gives all memory back when the block is freed.
 */
void proof_sys_heap_aligned_alloc(void)
{
	size_t align = nondet_size();
	size_t bytes = nondet_size();
	uint8_t *block;

	/* API precondition: the alignment is a power of two. */
	__CPROVER_assume((align == 4U) || (align == 8U) || (align == 16U));
	__CPROVER_assume((bytes >= 1U) && (bytes <= MAX_BYTES));

	heap_setup();

	block = sys_heap_aligned_alloc(&heap, align, bytes);

	__CPROVER_assert(block != NULL, "a small block fits the heap at any of these alignments");
	__CPROVER_assert(block_ok(block, bytes), "the block lies within the heap memory");
	__CPROVER_assert((((uintptr_t)block) & (align - 1U)) == 0U,
			 "the block is aligned as asked for");
	__CPROVER_assert(sys_heap_usable_size(&heap, block) >= bytes,
			 "the block holds the bytes asked for");

	sys_heap_free(&heap, block);

	__CPROVER_assert(sys_heap_alloc(&heap, LARGEST_BLOCK) != NULL,
			 "the freed memory is one block again");
}

/*
 * sys_heap_realloc() returns a block that holds the bytes asked for and starts
 * with what the old block held, whether it stays in place or has to move
 * because another block follows it. If it fails, the old block is as it was.
 * No memory is lost either way.
 */
void proof_sys_heap_realloc(void)
{
	struct held old = {.bytes = nondet_size()};
	struct held new = {.bytes = nondet_size()};
	struct held next = {.bytes = 1U};

	__CPROVER_assume((old.bytes >= 1U) && (old.bytes <= MAX_BYTES));
	__CPROVER_assume((new.bytes >= 1U) && (new.bytes <= LARGEST_BLOCK + 1U));

	heap_setup();

	old.mem = sys_heap_alloc(&heap, old.bytes);
	__CPROVER_assert(old.mem != NULL, "a small block fits the heap");
	old.first = (uint8_t)nondet_uint();
	old.last = (uint8_t)nondet_uint();
	old.mem[old.bytes - 1U] = old.last;
	old.mem[0] = old.first;

	if (nondet_bool()) {
		next.mem = sys_heap_alloc(&heap, next.bytes);
		__CPROVER_assert(next.mem != NULL, "a second small block fits the heap");
	}

	new.mem = sys_heap_realloc(&heap, old.mem, new.bytes);

	if (new.mem == NULL) {
		__CPROVER_assert(new.bytes > old.bytes, "a block is not refused when it shrinks");
		__CPROVER_assert(old.mem[0] == old.first, "the old block is kept on failure");
		new.mem = old.mem;
	} else {
		__CPROVER_assert(block_ok(new.mem, new.bytes),
				 "the block lies within the heap memory and is aligned");
		__CPROVER_assert(sys_heap_usable_size(&heap, new.mem) >= new.bytes,
				 "the block holds the bytes asked for");
		__CPROVER_assert((next.mem == NULL) || disjoint(&new, &next),
				 "the block does not overlap the one that followed the old one");
		__CPROVER_assert(new.mem[0] == old.first,
				 "the block starts with what the old one held");
		__CPROVER_assert((new.bytes < old.bytes) || (old.bytes == 1U) ||
				 (new.mem[old.bytes - 1U] == old.last),
				 "a block that does not shrink holds all of the old one");
	}

	sys_heap_free(&heap, new.mem);
	sys_heap_free(&heap, next.mem);

	__CPROVER_assert(sys_heap_alloc(&heap, LARGEST_BLOCK) != NULL,
			 "the freed memory is one block again");
}

/*
 * A block freed while the block after it is in use is given out again only for
 * a size it can hold, the block after it keeps what was written to it, and no
 * memory is lost.
 */
void proof_sys_heap_reuse(void)
{
	struct held first = {.bytes = nondet_size()};
	struct held second = {.bytes = nondet_size()};
	struct held third = {.bytes = nondet_size()};

	__CPROVER_assume((first.bytes >= 1U) && (first.bytes <= MAX_BYTES));
	__CPROVER_assume((second.bytes >= 1U) && (second.bytes <= MAX_BYTES));
	__CPROVER_assume((third.bytes >= 1U) && (third.bytes <= MAX_BYTES));

	heap_setup();

	first.mem = sys_heap_alloc(&heap, first.bytes);
	second.mem = sys_heap_alloc(&heap, second.bytes);
	__CPROVER_assert((first.mem != NULL) && (second.mem != NULL),
			 "two small blocks fit the heap");
	second.first = (uint8_t)nondet_uint();
	second.last = (uint8_t)nondet_uint();
	second.mem[second.bytes - 1U] = second.last;
	second.mem[0] = second.first;

	sys_heap_free(&heap, first.mem);

	third.mem = sys_heap_alloc(&heap, third.bytes);

	/* The free memory is in two pieces, neither of which need be large enough. */
	if (third.mem == NULL) {
		return;
	}

	__CPROVER_assert(block_ok(third.mem, third.bytes),
			 "the block lies within the heap memory and is aligned");
	__CPROVER_assert(disjoint(&third, &second), "the block does not overlap the one in use");
	__CPROVER_assert(sys_heap_usable_size(&heap, third.mem) >= third.bytes,
			 "the block holds the bytes asked for");

	third.mem[0] = (uint8_t)nondet_uint();
	third.mem[third.bytes - 1U] = (uint8_t)nondet_uint();

	__CPROVER_assert(second.mem[0] == second.first, "the block in use keeps its first byte");
	__CPROVER_assert((second.bytes == 1U) || (second.mem[second.bytes - 1U] == second.last),
			 "the block in use keeps its last byte");

	sys_heap_free(&heap, second.mem);
	sys_heap_free(&heap, third.mem);

	__CPROVER_assert(sys_heap_alloc(&heap, LARGEST_BLOCK) != NULL,
			 "the freed memory is one block again");
}
