// Copyright (c) 2024, International Business Machines
// SPDX-License-Identifier: BSD-2-Clause-Patent

#include "CommonLowLevelTracingKit/tracing/tracing.h"

#include "arguments.h"
#include "tracebuffer.h"
#include "tracepoint.h"

#include "abstraction/error.h"
#include "abstraction/info.h"
#include "abstraction/memory.h"
#include "abstraction/optimization.h"

#if defined(__KERNEL__)
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/string.h>
#include <linux/types.h>
#include <linux/version.h>
#if LINUX_VERSION_CODE > (KERNEL_VERSION(5, 14, 0))
#include <linux/stdarg.h>
#else
#include <stdarg.h>
#endif
#define UINT16_MAX ((uint16_t)0xFFFF)
#else
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

static size_t strnlen_s(const char *str, size_t len)
{
	return (str != NULL) ? strnlen(str, len) : 0;
}

#endif

clltk_span_id_t clltk_next_span_id(void)
{
	// 32 bit per-process salt plus 32 bit counter: unique within a process,
	// collision-safe across processes and reboots for practical trace sets,
	// with no cross-process coordination. Never returns 0 (= no parent).
	static uint32_t salt = 0;
	static uint64_t counter = 0;
	if (unlikely(__atomic_load_n(&salt, __ATOMIC_RELAXED) == 0)) {
		uint32_t fresh =
			(uint32_t)(info_get_timestamp_ns() ^ ((uint64_t)info_get_process_id() << 20) ^
					   (info_get_timestamp_ns() >> 32));
		if (fresh == 0)
			fresh = 1;
		uint32_t expected = 0;
		__atomic_compare_exchange_n(&salt, &expected, fresh, false, __ATOMIC_RELAXED,
									__ATOMIC_RELAXED);
	}
	const uint64_t count = __atomic_add_fetch(&counter, 1, __ATOMIC_RELAXED);
	return ((uint64_t)__atomic_load_n(&salt, __ATOMIC_RELAXED) << 32) | (uint32_t)count;
}
#if defined(__KERNEL__)
EXPORT_SYMBOL(clltk_next_span_id);
#endif

// span events reuse the regular entry layout: head plus the ids as ordinary
// uint64 arguments, so decoders read them with the existing argument
// machinery and only render differently based on the meta entry type
static void span_entry(_clltk_tracebuffer_handler_t *handler,
					   const _clltk_file_offset_t in_file_offset, const uint64_t *values,
					   size_t count)
{
	if (unlikely(false == _CLLTK_FILE_OFFSET_IS_STATIC(in_file_offset))) {
		ERROR_LOG("invalid in_file_offset(%llu) for span in %s", (unsigned long long)in_file_offset,
				  handler->definition.name);
		return;
	}

	traceentry_head_t traceentry_head = {
		.in_file_offset = in_file_offset & ((1ull << 48) - 1),
		.pid = info_get_process_id(),
		.tid = info_get_thread_id(),
		.timestamp_ns = info_get_timestamp_ns(),
	};

	uint8_t raw_entry_buffer[sizeof(traceentry_head) + 2 * sizeof(uint64_t)];
	const size_t raw_entry_size = sizeof(traceentry_head) + count * sizeof(uint64_t);
	memcpy(raw_entry_buffer, &traceentry_head, sizeof(traceentry_head));
	for (size_t i = 0; i < count; i++) {
		memcpy(&raw_entry_buffer[sizeof(traceentry_head) + i * sizeof(uint64_t)], &values[i],
			   sizeof(uint64_t));
	}
	add_to_ringbuffer(handler, raw_entry_buffer, raw_entry_size);
}

void _clltk_static_tracepoint_span_begin(_clltk_tracebuffer_handler_t *handler,
										 const _clltk_file_offset_t in_file_offset,
										 clltk_span_id_t id, clltk_span_id_t parent)
{
	const uint64_t values[2] = {id, parent};
	span_entry(handler, in_file_offset, values, 2);
}
#if defined(__KERNEL__)
EXPORT_SYMBOL(_clltk_static_tracepoint_span_begin);
#endif

void _clltk_static_tracepoint_span_end(_clltk_tracebuffer_handler_t *handler,
									   const _clltk_file_offset_t in_file_offset,
									   clltk_span_id_t id)
{
	span_entry(handler, in_file_offset, &id, 1);
}
#if defined(__KERNEL__)
EXPORT_SYMBOL(_clltk_static_tracepoint_span_end);
#endif

_CLLTK_PRAGMA_DIAG(push)
_CLLTK_PRAGMA_DIAG(ignored "-Wstack-protector")
static void static_tracepoint_with_args_v(_clltk_tracebuffer_handler_t *handler,
										  const _clltk_file_offset_t in_file_offset,
										  const char *const file, const uint32_t line,
										  _clltk_argument_types_t *types, const char *const format,
										  va_list args_in)
{
	if (unlikely(false == _CLLTK_FILE_OFFSET_IS_STATIC(in_file_offset))) {
		ERROR_LOG("invalid in_file_offset(%llu) at %s:%d for %s",
				  (unsigned long long)in_file_offset, file, line, handler->definition.name);
		return;
	}

	if (unlikely(types->count > 10)) {
		ERROR_LOG("too many arguments (%d) in clltk tracepoint", types->count);
		return;
	}

	traceentry_head_t traceentry_head = {
		.in_file_offset = in_file_offset & ((1ull << 48) - 1),
		.pid = info_get_process_id(),
		.tid = info_get_thread_id(),
		.timestamp_ns = info_get_timestamp_ns(),
	};

	size_t raw_entry_size = sizeof(traceentry_head);
	va_list args;
	va_copy(args, args_in);

	uint32_t arg_sizes[10] = {0};
	const uint32_t arguments_size = get_argument_sizes(format, arg_sizes, types, args);
	if (unlikely(arguments_size == GET_ARGUMENT_SIZES_FAILED)) {
		va_end(args);
		return; // dropped on purpose
	}
	raw_entry_size += arguments_size;

	// create entry
	if (unlikely(raw_entry_size >= UINT16_MAX)) {
		ERROR_LOG("raw entry size (%ld) bigger than max size in %s:%d", raw_entry_size, file, line);
		va_end(args);
		return;
	}

	uint8_t *raw_entry_buffer;
	// Optimize: Only use heap for really large entries (>1KB instead of page_size/2)
	const bool raw_buffer_is_entry_buffer = (types->flex_size && raw_entry_size > 1024);
	if (unlikely(raw_buffer_is_entry_buffer)) {
		raw_entry_buffer = memory_entry_buffer_get(raw_entry_size);
		if (unlikely(raw_entry_buffer == NULL)) {
			va_end(args);
			return; // no buffer in this context: dropped
		}
	} else {
		stack_alloc(&raw_entry_buffer, raw_entry_size);
	}

	traceentry_head_t *const entry_buffer = (traceentry_head_t *)raw_entry_buffer;
	memcpy((void *)entry_buffer, (void *)&traceentry_head, sizeof(traceentry_head));

	get_arguments((void *)&entry_buffer->body, arg_sizes, types, args);

	// close va_arg
	va_end(args);

	// add to ringbuffer
	add_to_ringbuffer(handler, raw_entry_buffer, raw_entry_size);
	if (unlikely(raw_buffer_is_entry_buffer)) {
		memory_entry_buffer_put(raw_entry_buffer);
	}
}

void _clltk_static_tracepoint_with_args(_clltk_tracebuffer_handler_t *handler,
										const _clltk_file_offset_t in_file_offset,
										const char *const file, const uint32_t line,
										_clltk_argument_types_t *types, const char *const format,
										...)
{
	va_list args;
	va_start(args, format);
	static_tracepoint_with_args_v(handler, in_file_offset, file, line, types, format, args);
	va_end(args);
}
#ifdef __KERNEL__
EXPORT_SYMBOL(_clltk_static_tracepoint_with_args);
#endif

void _clltk_static_tracepoint_with_args_unchecked(_clltk_tracebuffer_handler_t *handler,
												  const _clltk_file_offset_t in_file_offset,
												  const char *const file, const uint32_t line,
												  _clltk_argument_types_t *types,
												  const char *const format, ...)
{
	va_list args;
	va_start(args, format);
	static_tracepoint_with_args_v(handler, in_file_offset, file, line, types, format, args);
	va_end(args);
}
#ifdef __KERNEL__
EXPORT_SYMBOL(_clltk_static_tracepoint_with_args_unchecked);
#endif

void _clltk_static_tracepoint_with_dump(_clltk_tracebuffer_handler_t *handler,
										const _clltk_file_offset_t in_file_offset,
										const char *const file, const uint32_t line,
										const void *address, uint32_t size_in_bytes)
{
	if (unlikely(false == _CLLTK_FILE_OFFSET_IS_STATIC(in_file_offset))) {
		ERROR_LOG("invalid in_file_offset(%llu) at %s:%d for %s",
				  (unsigned long long)in_file_offset, file, line, handler->definition.name);
		return;
	}

	traceentry_head_t traceentry_head = {
		.in_file_offset = in_file_offset & ((1ull << 48) - 1),
		.pid = info_get_process_id(),
		.tid = info_get_thread_id(),
		.timestamp_ns = info_get_timestamp_ns(),
	};

	size_t raw_entry_size = sizeof(traceentry_head);
	raw_entry_size += size_in_bytes + 4;

	// create entry
	if (unlikely(raw_entry_size >= UINT16_MAX)) {
		ERROR_LOG("raw entry size (%ld) bigger than max size in %s:%d", raw_entry_size, file, line);
		return;
	}

	uint8_t *raw_entry_buffer;
	const bool raw_buffer_is_entry_buffer = (raw_entry_size > memory_get_page_size() / 4);
	if (unlikely(raw_buffer_is_entry_buffer)) {
		raw_entry_buffer = memory_entry_buffer_get(raw_entry_size);
		if (unlikely(raw_entry_buffer == NULL))
			return; // no buffer in this context: dropped
	} else {
		stack_alloc(&raw_entry_buffer, raw_entry_size);
	}

	traceentry_head_t *const entry_buffer = (traceentry_head_t *)raw_entry_buffer;
	memcpy((void *)entry_buffer, (void *)&traceentry_head, sizeof(traceentry_head));

	_Static_assert(sizeof(size_in_bytes) == 4, "size of value of dump size must be 4");
	memcpy(&entry_buffer->body[0], &size_in_bytes, sizeof(size_in_bytes));
	memcpy(&entry_buffer->body[4], address, size_in_bytes);

	// add to ringbuffer
	add_to_ringbuffer(handler, raw_entry_buffer, raw_entry_size);

	if (unlikely(raw_buffer_is_entry_buffer)) {
		memory_entry_buffer_put(raw_entry_buffer);
	}
}
#ifdef __KERNEL__
EXPORT_SYMBOL(_clltk_static_tracepoint_with_dump);
#endif

void clltk_dynamic_tracepoint_execution(const char *name, const char *file, const size_t line,
										const uint32_t pid, const uint32_t tid, const char *format,
										...)
{
	// before an entry buffer is taken (kernel: creating the tracebuffer sleeps)
	dynamic_tracebuffer_prepare(name);

	traceentry_head_t traceentry_head = {
		.in_file_offset = _clltk_file_offset_dynamic,
		.pid = (pid != 0 ? pid : info_get_process_id()),
		.tid = (tid != 0 ? tid : info_get_thread_id()),
		.timestamp_ns = info_get_timestamp_ns(),
	};

	// the message is formatted straight into the entry: measure it first, so
	// no separate allocation is needed (tracepoints may run in any context)
	va_list args;
	va_start(args, format);
	va_list measure_args;
	va_copy(measure_args, args);
	const int print_rc = vsnprintf(NULL, 0, format, measure_args);
	va_end(measure_args);
	if (print_rc < 0) {
		va_end(args);
		ERROR_LOG("print failed with (%d) in %s:%ld", print_rc, file, line);
		return;
	}

	// calculate entry size
	const size_t file_len = strnlen_s(file, CLLTK_MAX_FILENAME_SIZE) + 1;
	const size_t message_len = (size_t)print_rc + 1;
	const size_t line_len = sizeof(line);

	size_t raw_entry_size = sizeof(traceentry_head);
	raw_entry_size += file_len;
	raw_entry_size += line_len;
	raw_entry_size += (size_t)message_len;

	// create entry
	if (unlikely(raw_entry_size >= UINT16_MAX)) {
		va_end(args);
		ERROR_LOG("raw entry size (%ld) bigger than max size in %s:%ld", raw_entry_size, file,
				  line);
		return;
	}

	uint8_t *raw_entry_buffer;
	const bool raw_buffer_is_entry_buffer = (raw_entry_size > memory_get_page_size() / 4);
	if (unlikely(raw_buffer_is_entry_buffer)) {
		raw_entry_buffer = memory_entry_buffer_get(raw_entry_size);
		if (unlikely(raw_entry_buffer == NULL)) {
			va_end(args);
			return; // no buffer in this context: dropped
		}
	} else {
		stack_alloc(&raw_entry_buffer, raw_entry_size);
	}

	traceentry_head_t *const entry_buffer = (traceentry_head_t *)raw_entry_buffer;
	memcpy((void *)entry_buffer, (void *)&traceentry_head, sizeof(traceentry_head));
	char *pos = (char *)&entry_buffer->body;
	pos += (memcpy(pos, file, file_len), file_len);
	pos += (memcpy(pos, &line, line_len), line_len);
	vsnprintf(pos, message_len, format, args);
	va_end(args);

	dynamic_add_to_ringbuffer(name, raw_entry_buffer, raw_entry_size);

	if (unlikely(raw_buffer_is_entry_buffer)) {
		memory_entry_buffer_put(raw_entry_buffer);
	}
}
#ifdef __KERNEL__
EXPORT_SYMBOL(clltk_dynamic_tracepoint_execution);
#endif

_CLLTK_PRAGMA_DIAG(pop)
