// Copyright (c) 2024, International Business Machines
// SPDX-License-Identifier: BSD-2-Clause-Patent

#include "CommonLowLevelTracingKit/tracing/tracing.h"
#include "CommonLowLevelTracingKit/version.gen.h"

#include "definition/definition.h"
#include "ringbuffer/ringbuffer.h"
#include "tracebuffer.h"

#include "c-vector/vec.h"
#include "crc8/crc8.h"

#include "abstraction/error.h"
#include "abstraction/file.h"
#include "abstraction/memory.h"
#include "abstraction/optimization.h"
#include "abstraction/sync.h"
#include "unique_stack/unique_stack.h"

#if defined(__KERNEL__)
#include <linux/module.h>
#include <linux/string.h>
#include <linux/types.h>

#define PRId64 "d"
#define PRIx64 "llx"
#define PRIu64 "llu"
#else
#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

static size_t strnlen_s(const char *str, size_t len)
{
	return (str != NULL) ? strnlen(str, len) : 0;
}

__attribute__((always_inline)) static inline size_t round_up(size_t value, size_t alignment)
{
	const size_t r = (value % alignment);
	if (r == 0)
		return value;
	return value + (alignment - r);
}
#endif

static _clltk_tracebuffer_t **tracebufferes = NULL;
static _Atomic bool system_closed = false; // if true, tracing system is closed

// has exactly the type vector_find calls it through (vector_match_function_t):
// calling a function through a pointer of another type is undefined, and
// kernels with clang CFI trap on it
static bool tracebuffer_handler_matcher(void *const element, void *context)
{
	const _clltk_tracebuffer_t *const *const vector_entry = element;
	const char *const name = context;
	return name != NULL && 0 == strcmp((*vector_entry)->name, name);
}

__attribute__((returns_nonnull)) static file_t *
create_tracebuffer_file(const char *const name, const size_t name_length, const size_t size)
{
	// create tracebuffer file because it was not found
	file_header_t file_head = {.magic = {FILE_MAGIC}, .version = CLLTK_VERSION};

	const size_t file_header_size = sizeof(file_head);
	file_head.definition_section_offset = file_header_size;
	const size_t definition_section_size = definition_calculate_size(name_length);

	file_head.ringbuffer_section_offset =
		round_up(file_head.definition_section_offset + definition_section_size, 8);
	const size_t ringbuffer_section_size =
		sizeof(sync_mutex_t) + sizeof(ringbuffer_head_t) + size + 1;

	file_head.stack_section_offset =
		round_up(file_head.ringbuffer_section_offset + ringbuffer_section_size, 8);
	const size_t stack_section_size = sizeof(sync_mutex_t) + sizeof(unique_stack_header_t);

	file_head.crc = crc8_continue(0, (const uint8_t *)&file_head, sizeof(file_head) - 1);

	// create file
	const size_t required_file_size = file_head.stack_section_offset + stack_section_size;
	file_t *temp_file = file_create_temp(name, required_file_size);

	// fill file
	memset(file_mmap_ptr(temp_file), 0, required_file_size);

	// write header
	file_pwrite(temp_file, &file_head, sizeof(file_head), 0);

	// write definition section (with CRC protection)
	void *const definition_ptr =
		(void *)((uintptr_t)file_mmap_ptr(temp_file) + file_head.definition_section_offset);
#if defined(__KERNEL__)
	const definition_source_type_t source_type = DEFINITION_SOURCE_KERNEL;
#else
	const definition_source_type_t source_type = DEFINITION_SOURCE_USERSPACE;
#endif
	if (!definition_init(definition_ptr, name, name_length, source_type)) {
		ERROR_AND_EXIT("failed to init definition section");
	}

	void *const ringbuffer_ptr =
		(void *)((uintptr_t)file_mmap_ptr(temp_file) + file_head.ringbuffer_section_offset);
	const size_t ringbuffer_area_size =
		file_head.stack_section_offset - file_head.ringbuffer_section_offset;
	ringbuffer_head_t *const ringbuffer = ringbuffer_init(ringbuffer_ptr, ringbuffer_area_size);
	if (ringbuffer == NULL) {
		ERROR_AND_EXIT("failed to create ringbuffer");
	}
	sync_memory_mutex_init(&ringbuffer->mutex);

	unique_stack_handler_t stack = unique_stack_init(temp_file, file_head.stack_section_offset);
	if (unique_stack_valid(&stack) == false) {
		ERROR_AND_EXIT("failed to init stack");
	}
	sync_mutex_t *const stack_mutex =
		(void *)((uintptr_t)file_mmap_ptr(temp_file) + file_head.stack_section_offset +
				 offsetof(unique_stack_header_t, mutex));
	sync_memory_mutex_init(stack_mutex);

	file_t *const file_file = file_temp_to_final(&temp_file);

	return file_file;
}

static _clltk_tracebuffer_t *tracebuffer_open_internal(const char *const name, size_t size,
													   bool create_if_not_exists)
{
	if ((name == NULL)) {
		return NULL;
	}

	// check if already open
	const vector_entry_match_t match =
		vector_find(tracebufferes, tracebuffer_handler_matcher, name);
	if (match.found)
		return tracebufferes[match.position];

	const size_t name_length = strnlen_s(name, CLLTK_MAX_NAME_SIZE);

	// try to get existing tracebuffer file
	file_t *fh = file_try_get(name);
	if (fh == NULL) {
		if (!create_if_not_exists) {
			return NULL; // Don't create, just return NULL
		}
		fh = create_tracebuffer_file(name, name_length, size);
	}

	// create tracebuffer handler
	_clltk_tracebuffer_t *const tracebuffer_handler =
		memory_heap_allocation(sizeof(*tracebuffer_handler));
	if (tracebuffer_handler == NULL) {
		ERROR_AND_EXIT("failed to allocate space for tracebuffer_handler for %s", name);
	}
	memset(tracebuffer_handler, 0, sizeof(*tracebuffer_handler));
	tracebuffer_handler->name = memory_heap_allocation(name_length + 1);
	if (tracebuffer_handler->name == NULL) {
		ERROR_AND_EXIT("failed to allocate space for name for %s", name);
	}
	memcpy(tracebuffer_handler->name, name, name_length);

	// now tracebuffer file must exist
	tracebuffer_handler->file = fh;
	file_header_t file_head = {0};
	file_pread(fh, &file_head, sizeof(file_head), 0);

	static const uint64_t expected_file_magic[2] = {FILE_MAGIC};
	if (0 != memcmp(file_head.magic, expected_file_magic, sizeof(file_head.magic))) {
		ERROR_AND_EXIT("found invalid file magic (%" PRIu64 " %" PRIu64 ") in %s",
					   file_head.magic[0], file_head.magic[1], name);
	}
	if ((file_head.version & CLLTK_VERSION_MASK) != ((CLLTK_VERSION)&CLLTK_VERSION_MASK)) {
		ERROR_AND_EXIT("found incompatible file version (%" PRIu64 ") in %s", file_head.version,
					   name);
	}
	{
		const uint8_t calculated_crc =
			crc8_continue(0, (const uint8_t *)&file_head, sizeof(file_head) - 1);
		if (file_head.crc != calculated_crc) {
			ERROR_AND_EXIT("file header CRC mismatch in %s (expected 0x%02x, got 0x%02x)", name,
						   calculated_crc, file_head.crc);
		}
	}

	void *const ringbuffer_ptr = (void *)((uintptr_t)file_mmap_ptr(tracebuffer_handler->file) +
										  file_head.ringbuffer_section_offset);
	tracebuffer_handler->ringbuffer = ringbuffer_open(ringbuffer_ptr);
	if (tracebuffer_handler->ringbuffer == NULL) {
		ERROR_AND_EXIT("failed to init ringbuffer");
	}
	tracebuffer_handler->ringbuffer_mutex = &tracebuffer_handler->ringbuffer->mutex;

	tracebuffer_handler->stack =
		unique_stack_open(tracebuffer_handler->file, file_head.stack_section_offset);
	if (unique_stack_valid(&tracebuffer_handler->stack) == false) {
		ERROR_AND_EXIT("failed to init stack");
	}
	unique_stack_header_t *const stack_header =
		(void *)((uintptr_t)file_mmap_ptr(tracebuffer_handler->file) +
				 file_head.stack_section_offset);
	tracebuffer_handler->stack_mutex = &stack_header->mutex;

	vector_add(&tracebufferes, tracebuffer_handler);

	return tracebuffer_handler;
}

static _clltk_tracebuffer_t *tracebuffer_open(const char *const name, size_t size)
{
	return tracebuffer_open_internal(name, size, true);
}

_clltk_file_offset_t _clltk_tracebuffer_get_in_file_offset(_clltk_tracebuffer_handler_t *buffer,
														   const void *const this_meta,
														   const uint32_t this_meta_size)
{
	// meta entries live outside the discovery section (which holds only
	// pointers to them). Every entry is added individually; the unique stack
	// deduplicates by content, so an entry already registered by the
	// constructor walk returns its existing offset.
	return _clltk_tracebuffer_add_to_stack(buffer, this_meta, this_meta_size);
}

void _clltk_tracebuffer_register_metaptrs(_clltk_tracebuffer_handler_t *handler,
										  const void *const *pairs_start,
										  const void *const *pairs_stop)
{
	if (handler->runtime.tracebuffer == NULL)
		return; // caller must have initialized the tracebuffer

	if (pairs_stop <= pairs_start)
		return;
	const size_t pair_count = (size_t)(pairs_stop - pairs_start) / 2;
	if (pair_count == 0)
		return;

	unique_stack_batch_item_t *const items = memory_heap_allocation(pair_count * sizeof(*items));
	_clltk_file_offset_t **const caches = memory_heap_allocation(pair_count * sizeof(*caches));

	size_t todo = 0;
	for (size_t i = 0; i < pair_count; i++) {
		const _clltk_meta_entry_head_t *const head =
			(const _clltk_meta_entry_head_t *)pairs_start[2 * i];
		_clltk_file_offset_t *const offset_cache =
			(_clltk_file_offset_t *)(uintptr_t)pairs_start[2 * i + 1];
		if (__atomic_load_n(offset_cache, __ATOMIC_RELAXED) != _clltk_file_offset_unset) {
			// already resolved, e.g. by another translation unit's
			// constructor walking the same merged section
			continue;
		}
		items[todo].body = head;
		items[todo].size = head->size;
		items[todo].out_offset = 0;
		caches[todo] = offset_cache;
		todo++;
	}

	if (todo > 0) {
		_clltk_tracebuffer_t *const buffer = handler->runtime.tracebuffer;
		SYNC_MEMORY_LOCK_SLEEPABLE(lock, buffer->stack_mutex);
		if (lock.locked == false) {
			ERROR_LOG("could not lock stack update. ERROR was: %s", lock.error_msg);
		} else {
			unique_stack_add_batch(&buffer->stack, items, todo);
			for (size_t i = 0; i < todo; i++) {
				// leave the cache unset on failure so the lazy path retries.
				// relaxed atomic store: the lazy runtime path reads the same
				// cache atomically from concurrent tracepoints
				if (_CLLTK_FILE_OFFSET_IS_STATIC(items[i].out_offset))
					__atomic_store_n(caches[i], items[i].out_offset, __ATOMIC_RELAXED);
			}
		}
	}

	memory_heap_free(caches);
	memory_heap_free(items);
}

bool _clltk_tracebuffer_init(_clltk_tracebuffer_handler_t *buffer)
{
	SYNC_GLOBAL_LOCK(global_lock);
	if (system_closed)
		return false;
	if (tracebufferes == NULL) {
		tracebufferes = vector_create();
		if (tracebufferes == NULL) {
			ERROR_AND_EXIT("could not create vector for tracebuffers");
		}
	}

	if (buffer->runtime.tracebuffer == NULL) {
		buffer->runtime.tracebuffer =
			tracebuffer_open(buffer->definition.name, buffer->definition.size);
		if (buffer->runtime.tracebuffer == NULL) {
			ERROR_LOG("could not open tracebuffer");
			return false;
		}
		// count attachments, not init calls: every translation unit's
		// constructor walks the merged discovery section, so init runs
		// repeatedly per handler, while deinit detaches (and decrements)
		// exactly once per handler
		buffer->runtime.tracebuffer->used++;
	}
	return true;
}

void _clltk_tracebuffer_deinit(_clltk_tracebuffer_handler_t *buffer)
{
	SYNC_GLOBAL_LOCK(global_lock); // global lock while removing tracebuffer
	if (unlikely(buffer->runtime.tracebuffer == NULL))
		return;

	// always detach this handler. Handlers deinitialized while other handlers
	// still hold the tracebuffer must not keep the pointer: it would dangle
	// once the last handler frees the tracebuffer, and a tracepoint firing
	// through it afterwards (late destructors, atexit) would use freed
	// memory instead of hitting the NULL gate.
	_clltk_tracebuffer_t *const tb = buffer->runtime.tracebuffer;
	buffer->runtime.tracebuffer = NULL;
	buffer->runtime.file_offset = 0;

	tb->used--;
	if (tb->used > 0)
		return;

	const vector_entry_match_t match =
		vector_find(tracebufferes, tracebuffer_handler_matcher, buffer->definition.name);

	memory_heap_free(tb->name);
	tb->used = 0;
	tb->ringbuffer = NULL;
	tb->ringbuffer_mutex = NULL;
	unique_stack_drop_index(&tb->stack);
	tb->stack.valid = false;
	tb->stack.file = NULL;
	tb->stack.file_offset = 0;
	tb->stack_mutex = NULL;
	file_drop(&tb->file);
	memory_heap_free(tb);

	if (match.found)
		vector_remove(tracebufferes, match.position);

	if (vector_size(tracebufferes) == 0) {
		vector_free(&tracebufferes);
		tracebufferes = NULL;
	}
}

void _clltk_terminate(void)
{
	SYNC_GLOBAL_LOCK(global_lock);
	system_closed = true;
}

_clltk_file_offset_t _clltk_tracebuffer_add_to_stack(_clltk_tracebuffer_handler_t *handler,
													 const void *new_entry, uint32_t new_entry_size)
{
	if (new_entry == NULL || new_entry_size == 0) {
		ERROR_LOG("tried to add empty entry to stack");
		return _clltk_file_offset_invalid;
	}

	_clltk_tracebuffer_t *const buffer = handler->runtime.tracebuffer;

	if (buffer == NULL) {
		ERROR_LOG("no tracebuffer set");
		return _clltk_file_offset_invalid;
	}

	SYNC_MEMORY_LOCK_SLEEPABLE(lock, buffer->stack_mutex);
	if (lock.locked == false) {
		ERROR_LOG("could not lock stack update. ERROR was: %s", lock.error_msg);
		return _clltk_file_offset_invalid;
	}
	return unique_stack_add(&buffer->stack, new_entry, new_entry_size);
}

void add_to_ringbuffer(_clltk_tracebuffer_handler_t *handler, const void *const entry, size_t size)
{
	_clltk_tracebuffer_t *const buffer = handler->runtime.tracebuffer;
	if (buffer == NULL) {
		ERROR_LOG("no tracebuffer set");
		return;
	}

	SYNC_MEMORY_LOCK(lock, buffer->ringbuffer_mutex);
	if (lock.locked == false) {
		// error_msg NULL: not taken on purpose (busy in NMI context), drop silently
		if (lock.error_msg != NULL)
			ERROR_LOG("could not lock ringbuffer update. ERROR was: %s", lock.error_msg);
	} else if (0 == ringbuffer_in(buffer->ringbuffer, entry, size))
		ERROR_LOG("ringbuffer in failed for add_to_ringbuffer");
}

#if !defined(__KERNEL__)
void dynamic_tracebuffer_prepare(const char *name)
{
	(void)name; // dynamic_add_to_ringbuffer opens the tracebuffer itself
}

void dynamic_add_to_ringbuffer(const char *name, const void *entry, size_t size)
{
	_clltk_tracebuffer_handler_t handler = {{name, (size_t)10 * 1024}, {NULL, NULL}, {NULL, 0}};
	if (_clltk_tracebuffer_init(&handler)) {
		add_to_ringbuffer(&handler, entry, size);
		_clltk_tracebuffer_deinit(&handler);
	}
}

void clltk_dynamic_tracebuffer_creation(const char *buffer_name, size_t size)
{
	_clltk_tracebuffer_handler_t buffer = {{buffer_name, size}, {NULL, NULL}, {NULL, 0}};
	if (!_clltk_tracebuffer_init(&buffer)) {
		return;
	}
	_clltk_tracebuffer_deinit(&buffer);
}
#endif

void clltk_dynamic_tracebuffer_clear(const char *buffer_name)
{
	SYNC_GLOBAL_LOCK(global_lock);
	if (system_closed)
		return;
	if (tracebufferes == NULL) {
		tracebufferes = vector_create();
		if (tracebufferes == NULL) {
			ERROR_AND_EXIT("could not create vector for tracebuffers");
		}
	}

	// Open existing tracebuffer without creating a new one
	_clltk_tracebuffer_t *const tb = tracebuffer_open_internal(buffer_name, 0, false);
	if (tb == NULL) {
		return; // Tracebuffer doesn't exist, nothing to clear
	}
	tb->used++;

	// Clear the ringbuffer
	{
		SYNC_MEMORY_LOCK(lock, tb->ringbuffer_mutex);
		if (lock.locked) {
			ringbuffer_clear(tb->ringbuffer);
		}
	}

	// Decrease usage counter
	tb->used--;
	if (tb->used == 0) {
		// Clean up the tracebuffer handler
		const vector_entry_match_t match =
			vector_find(tracebufferes, tracebuffer_handler_matcher, buffer_name);
		if (match.found) {
			memory_heap_free(tb->name);
			file_drop(&tb->file);
			memory_heap_free(tb);
			vector_remove(tracebufferes, match.position);
		}
		if (vector_size(tracebufferes) == 0) {
			vector_free(&tracebufferes);
			tracebufferes = NULL;
		}
	}
}
#ifdef __KERNEL__
EXPORT_SYMBOL(clltk_dynamic_tracebuffer_clear);
#endif
