// Copyright (c) 2024, International Business Machines
// SPDX-License-Identifier: BSD-2-Clause-Patent

#pragma once
#ifdef __cplusplus
extern "C" {
#endif

#include "abstraction/file.h"
#include "abstraction/sync.h"

#if defined(__KERNEL__)
#include <linux/types.h>
#else
#include <stdbool.h>
#include <stdint.h>
#endif

struct unique_stack_header_t;
typedef struct unique_stack_header_t unique_stack_header_t;
struct __attribute__((packed, aligned(8))) unique_stack_header_t {
	uint64_t version;
	sync_mutex_t mutex;
	uint8_t _reserved_for_future_use[40];
	uint64_t body_size;
	// body is not mmapped, therefore not defined here
};

// in-memory lookup index over the append-only stack: hash of entry body ->
// file offset. Persisted periodically as tagged index entries inside the
// stack (see unique_stack.c); always reconstructible by a scan.
struct unique_stack_index_t;
typedef struct unique_stack_index_t unique_stack_index_t;

struct unique_stack_handler_t;
typedef struct unique_stack_handler_t unique_stack_handler_t;
struct unique_stack_handler_t {
	bool valid;
	file_t *file;
	uint64_t file_offset;
	unique_stack_index_t *index; // lazily created, owned by the handler
};

// placed in file at the begin of each stack entry. The 8 reserved bytes tag
// the entry kind: all zero = meta blob (the only kind before 1.7.0),
// "CLLTKIDX" = persisted lookup index slab. Index slab bodies are 7-bit
// encoded (every payload byte has the high bit set), so decoders older than
// 1.7.0 that scan entry bodies for the meta magic '{' can never match inside
// a slab and skip it safely.
#define UNIQUE_STACK_INDEX_TAG "CLLTKIDX"
struct entry_head_t;
typedef struct entry_head_t entry_head_t;
struct __attribute__((packed, aligned(1))) entry_head_t {
	__uint128_t md5_hash;
	uint8_t kind_tag[8];
	uint32_t body_size;
	uint8_t crc;
	uint8_t body[];
};

/**
 * init stack in file at given offset
 */
unique_stack_handler_t unique_stack_init(file_t *fh, uint64_t file_offset);

/**
 * open an previously initialized stack from file at given offset
 */
unique_stack_handler_t unique_stack_open(file_t *fh, uint64_t file_offset);

/**
 * close stack handler and drop all allocated resources
 */
void unique_stack_close(unique_stack_handler_t *handler);

/**
 * drop the in-memory lookup index (frees heap state; the handler stays
 * usable, lookups rebuild the index lazily)
 */
void unique_stack_drop_index(unique_stack_handler_t *handler);

/**
 * check if stack is valid and therefore usable
 */
bool unique_stack_valid(const unique_stack_handler_t *handler);

// add data to stack and return offset in file for data
uint64_t unique_stack_add(unique_stack_handler_t *handler, const void *body, uint32_t size);

// one batch item; out_offset receives the file offset of the entry body
// (0 if the batch failed)
struct unique_stack_batch_item_t;
typedef struct unique_stack_batch_item_t unique_stack_batch_item_t;
struct unique_stack_batch_item_t {
	const void *body;
	uint32_t size;
	uint64_t out_offset;
};

/**
 * add many entries at once. Reads the existing stack body once, matches items
 * against it (and against each other) with a fast hash plus byte comparison,
 * and appends only entries that are really new. The md5 entry head is only
 * computed for appended entries. Equivalent to calling unique_stack_add per
 * item, but O(existing + items) instead of O(existing * items).
 */
void unique_stack_add_batch(unique_stack_handler_t *handler, unique_stack_batch_item_t *items,
							size_t count);

#ifdef __cplusplus
}
#endif
