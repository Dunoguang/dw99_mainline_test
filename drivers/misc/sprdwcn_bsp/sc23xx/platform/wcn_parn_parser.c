/*
 * Copyright (c) 2017 Spreadtrum
 *
 * WCN partition parser for different CPU have different path with EMMC and NAND
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 */

#include <linux/err.h>
#include <linux/fcntl.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/kernel.h>
#include <linux/limits.h>
#include <linux/string.h>

#include "wcn_parn_parser.h"

static const char * const fstab_dirs[] = { "/", "/etc", "/vendor/etc" };

struct wcn_fstab_entry {
	struct dir_context ctx;
	char name[NAME_MAX + 1];
};

static bool wcn_fstab_actor(struct dir_context *ctx, const char *name,
			   int namelen, loff_t offset, u64 ino,
			   unsigned int d_type)
{
	struct wcn_fstab_entry *entry = container_of(ctx, struct wcn_fstab_entry,
						    ctx);
	static const char prefix[] = "fstab.s";

	if (namelen < (int)sizeof(prefix) - 1 || namelen > NAME_MAX ||
	    memcmp(name, prefix, sizeof(prefix) - 1))
		return true;

	memcpy(entry->name, name, namelen);
	entry->name[namelen] = '\0';
	return false;
}

static int wcn_fstab_partition(const char *fstab, const char *partition,
			       char *path, size_t size)
{
	char line[256];
	struct file *file;
	loff_t pos = 0;
	int ret = -ENOENT;

	file = filp_open(fstab, O_RDONLY, 0);
	if (IS_ERR(file))
		return PTR_ERR(file);

	for (;;) {
		loff_t next = pos;
		char *newline, *source, *last;
		ssize_t len;
		int written;

		len = kernel_read(file, line, sizeof(line) - 1, &next);
		if (len <= 0) {
			if (len < 0)
				ret = len;
			break;
		}

		newline = memchr(line, '\n', len);
		if (newline)
			len = newline - line + 1;
		line[len] = '\0';
		pos += len;

		source = skip_spaces(line);
		source = strsep(&source, " \t\r\n");
		if (source[0] != '/')
			continue;
		last = strrchr(source, '/');
		if (strcmp(last + 1, "userdata"))
			continue;

		written = snprintf(path, size, "%.*s/%s", (int)(last - source),
				   source, partition);
		ret = written < size ? 0 : -ENAMETOOLONG;
		break;
	}
	fput(file);
	return ret;
}

int parse_firmware_path(const char *partition, char *path, size_t size)
{
	size_t i;
	int ret;

	for (i = 0; i < ARRAY_SIZE(fstab_dirs); i++) {
		struct wcn_fstab_entry entry = { .ctx.actor = wcn_fstab_actor };
		char fstab[sizeof("/vendor/etc/") + NAME_MAX];
		const char *dir = fstab_dirs[i];
		struct file *file;

		file = filp_open(dir, O_RDONLY | O_DIRECTORY, 0);
		if (IS_ERR(file))
			continue;
		ret = iterate_dir(file, &entry.ctx);
		fput(file);
		if (ret || !entry.name[0])
			continue;

		snprintf(fstab, sizeof(fstab), "%s%s%s", dir,
			 i ? "/" : "", entry.name);
		ret = wcn_fstab_partition(fstab, partition, path, size);
		if (!ret)
			return 0;
	}

	ret = wcn_fstab_partition("/etc/fstab", partition, path, size);
	if (!ret)
		return 0;

	ret = snprintf(path, size, "/dev/block/by-name/%s", partition);
	return ret < size ? 0 : -ENAMETOOLONG;
}
