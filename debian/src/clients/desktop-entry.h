/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 */
#ifndef WESTON_DESKTOP_ENTRY_H
#define WESTON_DESKTOP_ENTRY_H

#include <ctype.h>
#include <glob.h>
#include <strings.h>
#include "desktop-command.h"

struct desktop_entry {
	char *name;
	char *icon;
	struct pie_command command;
};

static void
desktop_entry_fini(struct desktop_entry *entry)
{
	free(entry->name);
	free(entry->icon);
	pie_command_fini(&entry->command);
}

static char *
desktop_trim(char *s)
{
	while (isspace((unsigned char)*s))
		s++;
	size_t len = strlen(s);
	while (len && isspace((unsigned char)s[len - 1]))
		s[--len] = '\0';
	return s;
}

static bool
desktop_unescape(char *value)
{
	char *out = value;

	for (char *p = value; *p; p++) {
		if (*p != '\\') {
			*out++ = *p;
			continue;
		}
		switch (*++p) {
		case 's': *out++ = ' '; break;
		case 'n': *out++ = '\n'; break;
		case 't': *out++ = '\t'; break;
		case 'r': *out++ = '\r'; break;
		case '\\': *out++ = '\\'; break;
		default: return false;
		}
	}
	*out = '\0';
	return true;
}

static bool
desktop_command(struct pie_command *cmd, char *exec)
{
	char *out = exec;

	for (char *p = exec; *p; p++) {
		if (*p == '%') {
			if (!p[1]) return false;
			if (strchr("fFuUick", p[1])) {
				p++;
				continue;
			}
			if (p[1] != '%') return false;
			p++;
		}
		*out++ = *p;
	}
	*out = '\0';
	return pie_command_parse(cmd, exec);
}

static char *
desktop_icon(const char *share, const char *name)
{
	static const char *const dirs[] = {
		"icons/hicolor/48x48/apps", "icons/hicolor/64x64/apps",
		"icons/hicolor/32x32/apps", "icons/hicolor/128x128/apps",
		"pixmaps", NULL
	};
	size_t len = strlen(name);
	bool png = len >= 4 && !strcasecmp(name + len - 4, ".png");
	char *path;

	if (name[0] == '/' && png && access(name, R_OK) == 0)
		return strdup(name);

	if (!strchr(name, '/')) {
		for (int i = 0; dirs[i]; i++) {
			if (asprintf(&path, "%s/%s/%s%s", share, dirs[i],
				     name, png ? "" : ".png") < 0)
				return NULL;
			if (access(path, R_OK) == 0)
				return path;
			free(path);
		}
	}
	if (asprintf(&path, "%s/weston/icon_window.png", share) < 0)
		return NULL;
	return path;
}

static bool
desktop_entry_read(struct desktop_entry *entry, const char *share, const char *file)
{
	FILE *fp = fopen(file, "r");
	char *line = NULL, *exec = NULL, *name = NULL, *icon = NULL;
	size_t size = 0;
	bool section = false, app = false, hidden = false, ok = false;

	if (!fp)
		return false;
	while (getline(&line, &size, fp) >= 0) {
		char *key = desktop_trim(line);
		char *value;

		if (*key == '[') {
			if (section)
				break;
			section = !strcmp(key, "[Desktop Entry]");
			continue;
		}
		if (!section || *key == '#' || !(value = strchr(key, '=')))
			continue;
		*value++ = '\0';
		key = desktop_trim(key);
		value = desktop_trim(value);

		if (!strcmp(key, "Type"))
			app = !strcmp(value, "Application");
		else if (!strcmp(key, "NoDisplay") || !strcmp(key, "Hidden"))
			hidden |= !strcasecmp(value, "true");
		else if (!strcmp(key, "Name") && !name)
			name = strdup(value);
		else if (!strcmp(key, "Exec") && !exec)
			exec = strdup(value);
		else if (!strcmp(key, "Icon") && !icon)
			icon = strdup(value);
	}
	if (!ferror(fp) && app && !hidden && name && *name &&
	    icon && *icon && exec && desktop_unescape(name) &&
	    desktop_unescape(icon) && desktop_unescape(exec) &&
	    desktop_command(&entry->command, exec)) {
		entry->icon = desktop_icon(share, icon);
		if (entry->icon) {
			entry->name = name;
			name = NULL;
			ok = true;
		} else {
			pie_command_fini(&entry->command);
		}
	}

	free(name);
	free(icon);
	free(exec);
	free(line);
	fclose(fp);
	return ok;
}

static int
desktop_entry_compare(const void *a, const void *b)
{
	const struct desktop_entry *left = a, *right = b;
	return strcmp(left->name, right->name);
}

static size_t
desktop_entries(const char *share, struct desktop_entry **entries)
{
	glob_t files = {0};
	char *pattern;
	size_t count = 0;

	*entries = NULL;
	if (asprintf(&pattern, "%s/applications/*.desktop", share) < 0)
		return 0;
	if (glob(pattern, 0, NULL, &files) == 0) {
		*entries = calloc(files.gl_pathc, sizeof **entries);
		if (*entries) {
			for (size_t i = 0; i < files.gl_pathc; i++)
				if (desktop_entry_read(&(*entries)[count], share,
						       files.gl_pathv[i]))
					count++;
			qsort(*entries, count, sizeof **entries, desktop_entry_compare);
		}
	}
	globfree(&files);
	free(pattern);
	return count;
}

#endif
