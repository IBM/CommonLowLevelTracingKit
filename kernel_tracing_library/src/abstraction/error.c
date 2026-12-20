// Copyright (c) 2024, International Business Machines
// SPDX-License-Identifier: BSD-2-Clause-Patent

#include "abstraction/error.h"
#include "CommonLowLevelTracingKit/tracing/tracing.h"

#include <linux/compiler.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/printk.h>

// set by another module through clltk_set_unrecoverable_error_handler()
static clltk_unrecoverable_error_handler_t error_handler;

void clltk_set_unrecoverable_error_handler(clltk_unrecoverable_error_handler_t handler)
{
	WRITE_ONCE(error_handler, handler);
}
EXPORT_SYMBOL(clltk_set_unrecoverable_error_handler);

// no ANSI color codes: they appear as raw escape characters in kernel logs
__attribute__((noreturn)) void unrecoverable_error(const char *file, size_t line, const char *func,
												   const char *format, ...)
{
	char clltk_format[1024];
	char clltk_message[512];
	snprintf(clltk_format, sizeof(clltk_format), "CommonLowLevelTracingKit: %s (%s in %s:%lu)\n",
			 format, func, file, line);

	va_list args;
	va_start(args, format);
	vsnprintf(clltk_message, sizeof(clltk_message), clltk_format, args);
	va_end(args);

	pr_emerg("%s", clltk_message);
	const clltk_unrecoverable_error_handler_t handler = READ_ONCE(error_handler);
	if (handler != NULL)
		handler(clltk_message); // must not return
	panic("%s", clltk_message);
}

void recoverable_error(const char *file, size_t line, const char *func, const char *format, ...)
{
	char clltk_format[1024];
	char clltk_message[512];
	snprintf(clltk_format, sizeof(clltk_format), "CommonLowLevelTracingKit: %s (%s in %s:%lu)\n",
			 format, func, file, line);

	va_list args;
	va_start(args, format);
	vsnprintf(clltk_message, sizeof(clltk_message), clltk_format, args);
	va_end(args);

	pr_emerg("%s", clltk_message);
}
