/* SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 */
#ifndef WESTON_DESKTOP_COMMAND_H
#define WESTON_DESKTOP_COMMAND_H
#include <stdlib.h>
#include <sys/stat.h>
#include <string.h>
#include <stdbool.h>
#include <unistd.h>
#include <stdio.h>
#define PIE_ARG_MAX 128
struct pie_command { char *storage; char *argv[PIE_ARG_MAX + 1]; size_t argc; };
static inline void pie_command_fini(struct pie_command *c)
{ free(c->storage); memset(c, 0, sizeof *c); }
static inline bool pie_command_parse(struct pie_command *c, const char *line)
{
	char *p, *w;
	memset(c, 0, sizeof *c);
	if (strlen(line) > 65536 || !(c->storage = strdup(line))) return false;
	p = w = c->storage;
	while (*p) {
		char quote = 0;
		while (*p == ' ' || *p == '\t') p++;
		if (!*p) break;
		if (c->argc == PIE_ARG_MAX) goto fail;
		c->argv[c->argc++] = w;
		while (*p && (quote || (*p != ' ' && *p != '\t'))) {
			char ch = *p++;
			if (ch == '\\' && quote != '\'') {
				if (!*p) goto fail;
				*w++ = *p++;
			} else if (ch == quote) quote = 0;
			else if (!quote && (ch == '\'' || ch == '"')) quote = ch;
			else *w++ = ch;
		}
		if (quote) goto fail;
		while (*p == ' ' || *p == '\t') p++;
		*w++ = 0;
	}
	if (c->argc && c->argv[0][0]) return true;
fail:
	pie_command_fini(c); return false;
}
static inline bool pie_command_executable(const char *path)
{
	struct stat st;
	return stat(path, &st) == 0 && S_ISREG(st.st_mode) && access(path, X_OK) == 0;
}
static inline char *pie_command_path(const char *name)
{
	const char *path = getenv("PATH");
	char *copy, *dir, *save, *result;
	if (strchr(name, '/')) return strdup(name);
	copy = strdup(path ? path : "/usr/bin:/bin:/usr/sbin:/sbin");
	if (!copy) return NULL;
	for (dir = strtok_r(copy, ":", &save); dir; dir = strtok_r(NULL, ":", &save)) {
		if (asprintf(&result, "%s/%s", dir, name) < 0) break;
		if (pie_command_executable(result)) { free(copy); return result; }
		free(result);
	}
	free(copy); return NULL;
}
#endif
