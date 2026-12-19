// Copyright (c) 2024, International Business Machines
// SPDX-License-Identifier: BSD-2-Clause-Patent

#ifndef _CLLTK__TRACING_H_
#define _CLLTK__TRACING_H_
// IWYU pragma: private, include "CommonLowLevelTracingKit/tracing/tracing.h"

#ifndef _CLLTK_TRACING_H_
#error "CommonLowLevelTracingKit: always use "CommonLowLevelTracingKit/tracing/tracing.h" and not this file"
#endif

#ifndef __KERNEL__
#error "use this header only in kernel"
#endif

#include "CommonLowLevelTracingKit/tracing/_arguments.h"
#include "CommonLowLevelTracingKit/tracing/_internal.h"
#include "CommonLowLevelTracingKit/tracing/_macros.h"
#include "CommonLowLevelTracingKit/tracing/_meta.h"

#include <linux/kallsyms.h>
#include <linux/module.h>
#include <linux/rcupdate.h>
#include <linux/types.h>

typedef struct {
	_clltk_tracebuffer_handler_t *const tracebuffer;
	bool added_to_elf;
	uint64_t in_section_offset;
	const struct {
		const void *const ptr;
		const size_t size;
	} meta;
} _clltk_kernel_meta_proxy_t;

#ifndef _CLLTK_INTERNAL

void _clltk_init_tracing_for_this_module(const struct mod_kallsyms *const);
__attribute__((constructor(101), used)) static void _clltk_constructor(void)
{
	// module constructors run while the module is loaded, before its
	// symbol table is switched: the RCU pointer is stable here
	_clltk_init_tracing_for_this_module(rcu_dereference_protected(THIS_MODULE->kallsyms, true));
}

void _clltk_deinit_tracing_for_this_module(const struct mod_kallsyms *const);
__attribute__((destructor(101), used)) static void _clltk_destructor(void)
{
	_clltk_deinit_tracing_for_this_module(rcu_dereference_protected(THIS_MODULE->kallsyms, true));
}

#endif

#define _CLLTK_TRACEBUFFER_MACRO_VALUE(_NAME_) _NAME_

#define _CLLTK_STATIC_TRACEBUFFER(_NAME_, _SIZE_)                                   \
	static _clltk_tracebuffer_handler_t _clltktb_##_NAME_ __attribute__((used)) = { \
		{#_NAME_, _SIZE_}, {NULL, NULL}, {NULL, _clltk_file_offset_unset}};

#define _CLLTK_STATIC_TRACEPOINT(_BUFFER_, _FORMAT_, ...)                                     \
	do {                                                                                      \
		/* ------- compile time stuff ------- */                                              \
                                                                                              \
		_CLLTK_STATIC_ASSERT(_CLLTK_NARGS(__VA_ARGS__) <= 10,                                 \
							 "only supporting up to 10 arguments");                           \
		_CLLTK_CHECK_FOR_ARGUMENTS(__VA_ARGS__);                                              \
                                                                                              \
		/* create meta data for this tracepoint */                                            \
		/* and add them to section */                                                         \
		_CLLTK_CREATE_META_ENTRY_ARGS(_meta, __attribute__((used)), _FORMAT_, __VA_ARGS__);   \
                                                                                              \
		/* create type information for va_list access at runtime. */                          \
		/* it is not possible to use meta data because there is no */                         \
		/* common meta data struct usable for all tracepoints. */                             \
		static _clltk_argument_types_t _clltk_types = _CLLTK_CREATE_TYPES(__VA_ARGS__);       \
                                                                                              \
		static _clltk_tracebuffer_handler_t *const tb = &_clltktb_##_BUFFER_;                 \
		static _clltk_kernel_meta_proxy_t _clltktp                                            \
			__attribute__((used)) = {.tracebuffer = tb,                                       \
									 .in_section_offset = _clltk_file_offset_unset,           \
									 .meta = {&_meta, sizeof(_meta)}};                        \
		/* ------- runtime time stuff ------- */                                              \
		static _clltk_file_offset_t _clltk_offset = _clltk_file_offset_unset;                 \
		if (_clltk_offset == _clltk_file_offset_unset) {                                      \
			_clltk_offset = tb->runtime.file_offset + _clltktp.in_section_offset;             \
		}                                                                                     \
                                                                                              \
		/* at runtime execute trace point */                                                  \
		_clltk_static_tracepoint_with_args(tb, _clltk_offset, _meta.file, _meta.line,         \
										   &_clltk_types, _FORMAT_ _CLLTK_CAST(__VA_ARGS__)); \
	} while (0)

/* fmt-style tracepoints are C++20 userspace only */
#define _CLLTK_STATIC_TRACEPOINT_FMT(_BUFFER_, _FORMAT_, ...)                       \
	do {                                                                            \
		_CLLTK_STATIC_ASSERT(0, "CLLTK_TRACEPOINT_FMT is not available in kernel"); \
	} while (0)

/* shared compile-time core for span events in kernel modules; mirrors the
 * userspace variant with the kernel meta proxy registration */
#define _CLLTK_STATIC_SPAN_EVENT(_TYPE_, _BUFFER_, _NAME_, _CALL_, ...)                            \
	do {                                                                                           \
		_CLLTK_CREATE_META_ENTRY_TYPED(_meta, __attribute__((used)), _TYPE_, _NAME_, __VA_ARGS__); \
		static _clltk_tracebuffer_handler_t *const tb = &_clltktb_##_BUFFER_;                      \
		static _clltk_kernel_meta_proxy_t _clltktp                                                 \
			__attribute__((used)) = {.tracebuffer = tb,                                            \
									 .in_section_offset = _clltk_file_offset_unset,                \
									 .meta = {&_meta, sizeof(_meta)}};                             \
		static _clltk_file_offset_t _clltk_offset = _clltk_file_offset_unset;                      \
		if (_clltk_offset == _clltk_file_offset_unset) {                                           \
			_clltk_offset = tb->runtime.file_offset + _clltktp.in_section_offset;                  \
		}                                                                                          \
		_CALL_;                                                                                    \
	} while (0)

#define _CLLTK_STATIC_SPAN_BEGIN(_BUFFER_, _PARENT_, _NAME_)                                 \
	({                                                                                       \
		const clltk_span_id_t _clltk_span_id = clltk_next_span_id();                         \
		const clltk_span_id_t _clltk_span_parent = (_PARENT_);                               \
		_CLLTK_STATIC_SPAN_EVENT(_clltk_meta_enty_type_span_begin, _BUFFER_, _NAME_,         \
								 _clltk_static_tracepoint_span_begin(                        \
									 tb, _clltk_offset, _clltk_span_id, _clltk_span_parent), \
								 (clltk_span_id_t)0, (clltk_span_id_t)0);                    \
		_clltk_span_id;                                                                      \
	})

#define _CLLTK_STATIC_SPAN_END(_BUFFER_, _ID_)                                    \
	do {                                                                          \
		const clltk_span_id_t _clltk_span_id = (_ID_);                            \
		_CLLTK_STATIC_SPAN_EVENT(                                                 \
			_clltk_meta_enty_type_span_end, _BUFFER_, "",                         \
			_clltk_static_tracepoint_span_end(tb, _clltk_offset, _clltk_span_id), \
			(clltk_span_id_t)0);                                                  \
	} while (0)

#define _CLLTK_STATIC_TRACEPOINT_DUMP(_BUFFER_, _MESSAGE_, _ADDRESS_, _SIZE_)                    \
	do {                                                                                         \
		/* ------- compile time stuff ------- */                                                 \
                                                                                                 \
		/* create meta data for this tracepoint */                                               \
		/* and add them to section */                                                            \
		_CLLTK_CREATE_META_ENTRY_DUMP(_meta, _CLLTK_PLACE_IN(_BUFFER_), _MESSAGE_);              \
                                                                                                 \
		static _clltk_tracebuffer_handler_t *const tb = &_clltktb_##_BUFFER_;                    \
		static _clltk_kernel_meta_proxy_t _clltktp                                               \
			__attribute__((used)) = {.tracebuffer = tb,                                          \
									 .in_section_offset = _clltk_file_offset_unset,              \
									 .meta = {&_meta, sizeof(_meta)}};                           \
		/* ------- runtime time stuff ------- */                                                 \
		static _clltk_file_offset_t _clltk_offset = _clltk_file_offset_unset;                    \
		if (_clltk_offset == _clltk_file_offset_unset) {                                         \
			_clltk_offset = tb->runtime.file_offset + _clltktp.in_section_offset;                \
		}                                                                                        \
                                                                                                 \
		/* at runtime execute trace point */                                                     \
		_clltk_static_tracepoint_with_dump(tb, _clltk_offset, _meta.file, _meta.line, _ADDRESS_, \
										   _SIZE_);                                              \
	} while (0)

#endif
