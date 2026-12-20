// Copyright (c) 2024, International Business Machines
// SPDX-License-Identifier: BSD-2-Clause-Patent

// kernel log messages carry the module name (errors carry "CommonLowLevelTracingKit:")
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include "abstraction/file.h"
#include "abstraction/error.h"
#include "abstraction/info.h"
#include "abstraction/sync.h"
#include "kernel.h"

#include <linux/fs.h>
#include <linux/kernel.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/namei.h>
#include <linux/pagemap.h>
#include <linux/path.h>
#include <linux/printk.h>
#include <linux/slab.h>
#include <linux/stat.h>
#include <linux/string.h>
#include <linux/types.h>
#include <linux/version.h>
#include <linux/vmalloc.h>

#define EXTENSION "clltk_ktrace"

struct file_t {
	struct list_head list;
	uint64_t used;
	struct file *file;
	struct {
		void *ptr;
		size_t size;
		/// page cache pages behind the mapping, pinned by find_get_page
		struct page **pages;
		size_t page_count;
	} mmapped;
	struct {
		size_t size;
		char *str;
	} name, file_name;
};

struct file_context {
	/// directory for trace files, resolved once at module load
	struct path root;
	bool root_valid;
	/// protects open_files. A mutex: every file function opens, reads or
	/// writes files and therefore runs in task context only.
	struct mutex lock;
	struct file_t open_files;
};

static struct file_context context = {
	.root_valid = false,
	.lock = __MUTEX_INITIALIZER(context.lock),
	.open_files =
		{
			.list = LIST_HEAD_INIT(context.open_files.list),
			.used = 0,
			.file = NULL,
		},
};

int file_root_init(const char *directory)
{
	const int rc = kern_path(directory, LOOKUP_FOLLOW | LOOKUP_DIRECTORY, &context.root);
	if (rc != 0) {
		pr_err("tracing_path \"%s\" is not a usable directory (%d)\n", directory, rc);
		return rc;
	}
	context.root_valid = true;
	return 0;
}

void file_root_release(void)
{
	if (context.root_valid) {
		context.root_valid = false;
		path_put(&context.root);
	}
}

__attribute__((returns_nonnull)) static struct mutex *get_files_lock(void)
{
	mutex_lock(&context.lock);
	return &context.lock;
}

__attribute__((nonnull)) static void cleanup_file_lock(struct mutex **lock)
{
	mutex_unlock(*lock);
}

static struct file_t *find_file(const char *name)
{
	pr_debug("> find_file (%s)\n", name);
	struct file_t *entry, *tmp;

	list_for_each_entry_safe(entry, tmp, &context.open_files.list, list)
	{
		if (entry->name.str)
			if (strncmp(name, entry->name.str, PATH_MAX) == 0) {

				pr_debug("< found (%pSR)\n", entry);
				return entry;
			}
	}
	pr_debug("< not found\n");
	return NULL;
}

static void fill_file(struct file_t *file, size_t size)
{
	pr_debug("> fill_file file(%s) buffer(%s) \n", file->file_name.str, file->name.str);
	void *empty = kzalloc(PAGE_SIZE, GFP_KERNEL);
	if (empty == NULL) {
		ERROR_AND_EXIT("fail to alloc space for file fill");
	}
	while (file->file->f_pos < size) {
		kernel_write(file->file, empty, PAGE_SIZE, &file->file->f_pos);
	}

	file->file->f_pos = 0;
	size_t pagecount = 0;
	loff_t pos = 0;
	while (kernel_read(file->file, empty, PAGE_SIZE, &pos)) {
		pagecount++;
	}
	kfree(empty);
}

static void *mmap_file(struct file_t *file, size_t size)
{
	pr_debug("> mmap_file file(%s) buffer(%s) \n", file->file_name.str, file->name.str);
	// find out needed mapping size

	size_t pagecount = 0;
	loff_t pos = 0;
	void *empty = kzalloc(PAGE_SIZE, GFP_KERNEL);
	if (empty == NULL) {
		ERROR_AND_EXIT("could not allocate memory for file read");
	}
	while (kernel_read(file->file, empty, PAGE_SIZE, &pos)) {
		pagecount++;
	}
	kfree(empty);

	struct address_space *mapping = file->file->f_mapping;
	struct page **pages = kcalloc(pagecount, sizeof(*pages), GFP_KERNEL);
	if (pages == NULL) {
		ERROR_AND_EXIT("could not allocate memory to hold file mapping pages");
	}

	pr_debug("  mmap_file collect pages count(0x%lx)\n", pagecount);

	// collect all pages to map
	for (size_t i = 0; i < pagecount; i++) {
		pages[i] = find_get_page(mapping, i);
		pr_debug("  page(0x%lx)=(%pSR)\n", i, pages[i]);
	}

// create kernel mapping of file
#if LINUX_VERSION_CODE < (KERNEL_VERSION(5, 8, 0))
	void *mmap = vm_map_ram(pages, pagecount, -1, PAGE_KERNEL);
#else
	void *mmap = vm_map_ram(pages, pagecount, -1);
#endif
	if (mmap == NULL) {
		ERROR_AND_EXIT("could not remap file into kernel space");
	}

	pr_debug("< mapped (%pSR) \n", mmap);
	// kept: the pages stay pinned while mapped, file_drop releases them
	file->mmapped.pages = pages;
	file->mmapped.page_count = pagecount;
	return mmap;
}

/// Open a file in the trace directory. Works from any task: the name is
/// resolved relative to the directory resolved at module load, not against
/// the filesystem root of the calling task.
static struct file *open_in_root(const char *file_name, int flags, umode_t mode)
{
	pr_debug("> open_in_root file(%s) flags(0x%x) mode(0x%x)\n", file_name, flags, mode);
	if (!context.root_valid)
		return ERR_PTR(-ENOENT);
	struct file *f = file_open_root(&context.root, file_name, flags, mode);
	pr_debug("< open(%pSR) \n", f);
	return f;
}

struct file_t *file_try_get(const char *name)
{
	pr_debug("> file_try_get name(%s)\n", name);
	struct mutex *lock SYNC_CLEANUP(cleanup_file_lock) = get_files_lock();

	// check file already open
	struct file_t *file = find_file(name);
	if (file != NULL) {
		file->used++;
		pr_debug("< return already open at (0x%pSR)\n", file);
		return file;
	}

	// add filename to file struct
	file = kzalloc(sizeof(struct file_t), GFP_KERNEL);
	if (file == NULL) {
		ERROR_AND_EXIT("fail to calloc for file struct");
	}

	file->name.str = kstrndup(name, PATH_MAX, GFP_KERNEL);
	if (file->name.str == NULL) {
		ERROR_AND_EXIT("fail to calloc for buffer name");
	}
	file->name.size = strnlen(file->name.str, PATH_MAX);

	file->file_name.str = kasprintf(GFP_KERNEL, "%s.%s", file->name.str, EXTENSION);
	if (file->file_name.str == NULL) {
		ERROR_AND_EXIT("failed to calloc for file name");
	}
	file->file_name.size = strnlen(file->file_name.str, PATH_MAX);

	// open file
	file->file = open_in_root(file->file_name.str, O_RDWR | O_SYNC, 0644);
	if (IS_ERR(file->file)) {
		pr_debug("< file does not exist %s", file->name.str);
		kfree(file->name.str);
		kfree(file->file_name.str);
		kfree(file);
		return NULL;
	}

	// file size
	file->mmapped.size = vfs_llseek(file->file, 0, SEEK_END);

	// mmap file
	file->mmapped.ptr = mmap_file(file, file->mmapped.size);
	if (file->mmapped.ptr == NULL) {
		ERROR_AND_EXIT("failed to mmap file");
	}

	file->used++;
	list_add(&file->list, &context.open_files.list);

	pr_debug("< return newly opened at (0x%pSR)\n", file);

	return file;
}

struct file_t *file_create_temp(const char *name, const size_t file_size)
{
	pr_debug("> file_create_temp name(%s) size(0x%lx)\n", name, file_size);
	const size_t file_size_aligned = PAGE_ALIGN(file_size);
	pr_debug(">> file_create_temp name(%s) size(0x%lx)\n", name, file_size_aligned);
	struct mutex *lock SYNC_CLEANUP(cleanup_file_lock) = get_files_lock();

	struct file_t *file = kzalloc(sizeof(*file), GFP_KERNEL);
	if (file == NULL) {
		ERROR_AND_EXIT("fail to alloc for file handler");
	}

	file->name.str = kstrndup(name, PATH_MAX, GFP_KERNEL);
	if (file->name.str == NULL) {
		ERROR_AND_EXIT("fail to calloc for buffer name");
	}
	file->name.size = strnlen(file->name.str, PATH_MAX);

	file->file_name.str = kasprintf(GFP_KERNEL, "%s.%s", file->name.str, EXTENSION);
	if (file->file_name.str == NULL) {
		ERROR_AND_EXIT("failed to calloc for file name");
	}
	file->file_name.size = strnlen(file->file_name.str, PATH_MAX);

	file->file = open_in_root(file->file_name.str, O_RDWR | O_CREAT | O_EXCL | O_SYNC, 0644);
	if (IS_ERR(file->file)) {
		const long err = PTR_ERR(file->file);
		ERROR_AND_EXIT("failed to open file(%ld)", err);
	}

	fill_file(file, file_size_aligned);
	barrier();

	file->mmapped.ptr = mmap_file(file, file_size_aligned);
	if (IS_ERR(file->mmapped.ptr)) {
		ERROR_AND_EXIT("fail to mmap file");
	}
	file->mmapped.size = file_size_aligned;

	file->used++;
	list_add(&file->list, &context.open_files.list);

	pr_debug("< file created and opened at(%pSR)", file);

	return file;
}

struct file_t *file_temp_to_final(struct file_t **const temp_file)
{
	return *temp_file;
}

size_t file_get_size(struct file_t *fh)
{
	return (size_t)fh->mmapped.size;
}

size_t file_pwrite(const struct file_t *destination, const void *source, size_t size, size_t offset)
{
	loff_t pos = offset;

	const ssize_t n = kernel_write(destination->file, source, size, &pos);
	if (n < 0) {
		ERROR_AND_EXIT("pwrite failed for %s", destination->file_name.str);
	}
	return (size_t)n;
}

size_t file_pread(const struct file_t *source, void *destination, size_t size, size_t offset)
{
	loff_t pos = offset;
	const ssize_t n = kernel_read(source->file, destination, size, &pos);
	if (n < 0) {
		ERROR_AND_EXIT("pwrite failed for %s ", source->file_name.str);
	}
	return (size_t)n;
}

void *file_mmap_ptr(const struct file_t *fh)
{
	return fh->mmapped.ptr;
}

size_t file_mmap_size(const struct file_t *fh)
{
	return fh->mmapped.size;
}

/// Unmap, unpin, close and free a file that is no longer in the list.
static void file_release(struct file_t *file)
{
	if (file->mmapped.ptr != NULL)
		vm_unmap_ram(file->mmapped.ptr, file->mmapped.page_count);
	for (size_t i = 0; i < file->mmapped.page_count; i++) {
		if (file->mmapped.pages[i] != NULL)
			put_page(file->mmapped.pages[i]);
	}
	kfree(file->mmapped.pages);
	if (!IS_ERR_OR_NULL(file->file))
		filp_close(file->file, NULL);
	kfree(file->file_name.str);
	kfree(file->name.str);
	kfree(file);
}

/// Same contract as in user space: every file_try_get or file_create_temp
/// counts as one use; the last file_drop closes the file. Tracebuffers drop
/// their file when their last user detaches (module unload).
void file_drop(struct file_t **const fh)
{
	struct mutex *lock SYNC_CLEANUP(cleanup_file_lock) = get_files_lock();
	struct file_t *const file = *fh;
	if (file == NULL)
		return;
	*fh = NULL;
	if (--file->used > 0)
		return;
	list_del(&file->list);
	file_release(file);
}

void file_release_all(void)
{
	struct mutex *lock SYNC_CLEANUP(cleanup_file_lock) = get_files_lock();
	struct file_t *entry, *tmp;
	list_for_each_entry_safe(entry, tmp, &context.open_files.list, list)
	{
		pr_warn("trace file %s still in use at unload, closing it\n", entry->file_name.str);
		list_del(&entry->list);
		file_release(entry);
	}
}
