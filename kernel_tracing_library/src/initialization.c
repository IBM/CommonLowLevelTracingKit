// Copyright (c) 2024, International Business Machines
// SPDX-License-Identifier: BSD-2-Clause-Patent

#include <linux/elf.h>
#include <linux/kallsyms.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/string.h>

// Forward declarations for functions exported by this module
void _clltk_init_tracing_for_this_module(const struct mod_kallsyms *const allsyms);
void _clltk_deinit_tracing_for_this_module(const struct mod_kallsyms *const allsyms);

#include "CommonLowLevelTracingKit/tracing/tracing.h"

#include "abstraction/memory.h"
#include <c-vector/vec.h>

typedef struct {
	const char *name;
	_clltk_tracebuffer_handler_t **tracebuffers;
	char *body;
	uint32_t body_size;
	uint32_t used;
} tmp_elf_section_t;

// Symbols of a traced module (see _kernel_tracing.h), compared as strings:
// comparing the name bytes as one integer only matched on little-endian
// machines.
//   tracebuffer: static "_clltktb_<name>"; defined inside a function, clang
//                names it "<function>._clltktb_<name>"
//   tracepoint:  function-local static "_clltktp"; gcc names it "_clltktp" or
//                "_clltktp.<n>", clang "<function>._clltktp" or
//                "<function>._clltktp.<n>"
static bool is_tracebuffer_symbol(const char *const name)
{
	return strncmp(name, "_clltktb_", 9) == 0 || strstr(name, "._clltktb_") != NULL;
}

static bool is_tracepoint_symbol(const char *const name)
{
	static const char tag[] = "_clltktp";
	const size_t len = sizeof(tag) - 1;
	if (strncmp(name, tag, len) == 0)
		return true;
	const char *const local = strstr(name, "._clltktp");
	return local != NULL && (local[1 + len] == '\0' || local[1 + len] == '.');
}

// exactly vector_match_function_t: a call through a pointer of another
// function type is undefined, and kernels with clang CFI trap on it
static bool section_matcher(void *const element, void *context)
{
	const tmp_elf_section_t *const *const section = element;
	const char *const name = context;
	return name != NULL && 0 == strcmp((*section)->name, name);
}

static tmp_elf_section_t *get_elf_section(tmp_elf_section_t ***sectiontable, const char *const name)
{
	const vector_entry_match_t match = vector_find(*sectiontable, section_matcher, name);
	if (match.found) {
		return *(tmp_elf_section_t **)match.entry;
	} else {
		// memory_heap_allocation: zeroed, and an allocation failure is
		// unrecoverable as everywhere in clltk (it never returns NULL)
		tmp_elf_section_t *const section = memory_heap_allocation(sizeof(tmp_elf_section_t));
		section->name = name;
		section->tracebuffers = vector_create();
		section->body = memory_heap_allocation(10 * 4096);
		section->body_size = 10 * 4096;
		section->used = 0;
		vector_add(sectiontable, section);
		return section;
	}
}

static void free_elf_section(tmp_elf_section_t *section)
{
	vector_free(&section->tracebuffers);
	memory_heap_free(section->body);
	memory_heap_free(section);
}

static void add_tracebuffer_to_elf_section(tmp_elf_section_t *const section,
										   _clltk_tracebuffer_handler_t *const tracebuffer)
{
	vector_add(&section->tracebuffers, tracebuffer);
}

static uint32_t add_to_elf_section(tmp_elf_section_t *const section, const void *const ptr,
								   const uint32_t size)
{
	const uint32_t offset = section->used;
	const uint32_t new_used = (offset + size);
	const bool to_big_for_current = new_used > section->body_size;
	if (to_big_for_current) {
		const uint32_t new_size = max(new_used, section->body_size * 2);
		section->body = memory_heap_realloc(section->body, new_size);
	}
	memcpy(&section->body[offset], ptr, size);
	section->used += size;
	return offset;
}

static void use_elf_section(const tmp_elf_section_t *const section)
{
	for (int tb_index = 0; tb_index < vector_size(section->tracebuffers); tb_index++) {
		_clltk_tracebuffer_handler_t *const tb = section->tracebuffers[tb_index];
		if (tb->runtime.tracebuffer == NULL && tb->meta.start == NULL && tb->meta.stop == NULL) {
			tb->meta.start = section->body;
			tb->meta.stop = &section->body[section->used];
			_clltk_tracebuffer_init(tb);
			if (tb->runtime.tracebuffer != NULL) {
				const uint32_t meta_size =
					(uint32_t)((uint64_t)tb->meta.stop - (uint64_t)tb->meta.start);
				if (tb->meta.start != NULL && meta_size > 0) {
					tb->runtime.file_offset =
						_clltk_tracebuffer_add_to_stack(tb, tb->meta.start, meta_size);
				}
			}
		}
	}
}

void _clltk_init_tracing_for_this_module(const struct mod_kallsyms *const allsyms)
{
	tmp_elf_section_t **sectionstable = vector_create();

	// search through all symbols to get all tracebuffers handlers and tracepoint meta data
	for (unsigned int i = 0; i < allsyms->num_symtab; i++) {
		const Elf_Sym *const ksym = &allsyms->symtab[i];
		const char *const name = &allsyms->strtab[ksym->st_name];
		void *const ptr = (void *)ksym->st_value;

		if (is_tracebuffer_symbol(name)) {
			// store each tracebuffer which uses this elf section
			_clltk_tracebuffer_handler_t *const tb = (_clltk_tracebuffer_handler_t *)ptr;
			if (tb->runtime.file_offset == 0) {
				tmp_elf_section_t *const elf = get_elf_section(&sectionstable, tb->definition.name);
				add_tracebuffer_to_elf_section(elf, tb);
			}

		} else if (is_tracepoint_symbol(name)) {
			// add tracepoint meta data to temp elf section and set in section offset
			_clltk_kernel_meta_proxy_t *const tp = (_clltk_kernel_meta_proxy_t *)ptr;
			if (tp->added_to_elf == false) {
				const _clltk_tracebuffer_handler_t *const tb = tp->tracebuffer;
				tmp_elf_section_t *const elf = get_elf_section(&sectionstable, tb->definition.name);
				tp->in_section_offset = add_to_elf_section(elf, tp->meta.ptr, tp->meta.size);
				tp->added_to_elf = true;
			}
		}
	}

	// not add elf sections to tracebuffer and init tracebuffers
	for (size_t index = 0; index < vector_size(sectionstable); index++) {
		tmp_elf_section_t *const elf = sectionstable[index];
		use_elf_section(elf);
		free_elf_section(elf);
	}
	vector_free(&sectionstable);
}
EXPORT_SYMBOL(_clltk_init_tracing_for_this_module);

void _clltk_deinit_tracing_for_this_module(const struct mod_kallsyms *const allsyms)
{
	// deinit all tracebuffers
	for (unsigned int i = 0; i < allsyms->num_symtab; i++) {
		const Elf_Sym *const ksym = &allsyms->symtab[i];
		const char *const name = &allsyms->strtab[ksym->st_name];
		void *const ptr = (void *)ksym->st_value;
		if (is_tracebuffer_symbol(name)) {
			_clltk_tracebuffer_handler_t *const tb = (_clltk_tracebuffer_handler_t *)ptr;
			_clltk_tracebuffer_deinit(tb);
		}
	}
}
EXPORT_SYMBOL(_clltk_deinit_tracing_for_this_module);
