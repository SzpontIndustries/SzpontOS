/*-
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright (c) 1991, 1993
 *	The Regents of the University of California.  All rights reserved.
 *
 * This code is derived from software contributed to Berkeley by
 * Kenneth Almquist.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 * 3. Neither the name of the University nor the names of its contributors
 *    may be used to endorse or promote products derived from this software
 *    without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE REGENTS AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE REGENTS OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

#include <stdio.h>	/* defines BUFSIZ */
#include <fcntl.h>
#include <fnmatch.h>
#include <errno.h>
#include <ctype.h>
#include <unistd.h>
#include <stdlib.h>
#include <termios.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <poll.h>
#include <limits.h>
#include <locale.h>
#include <wchar.h>

/*
 * This file implements the input routines used by the parser.
 */

#include "shell.h"
#include "redir.h"
#include "syntax.h"
#include "input.h"
#include "output.h"
#include "options.h"
#include "memalloc.h"
#include "error.h"
#include "alias.h"
#include "builtins.h"
#include "parser.h"
#include "myhistedit.h"
#include "main.h"
#include "trap.h"
#include "var.h"

#define EOF_NLEFT -99		/* value of parsenleft when EOF pushed back */

struct strpush {
	struct strpush *prev;	/* preceding string on stack */
	const char *prevstring;
	int prevnleft;
	int prevlleft;
	struct alias *ap;	/* if push was associated with an alias */
};

/*
 * The parsefile structure pointed to by the global variable parsefile
 * contains information about the current file being read.
 */

struct parsefile {
	struct parsefile *prev;	/* preceding file on stack */
	int linno;		/* current line */
	int fd;			/* file descriptor (or -1 if string) */
	int nleft;		/* number of chars left in this line */
	int lleft;		/* number of lines left in this buffer */
	const char *nextc;	/* next char in buffer */
	char *buf;		/* input buffer */
	size_t bufsize;		/* input buffer size */
	struct strpush *strpush; /* for pushing strings at this level */
	struct strpush basestrpush; /* so pushing one is fast */
};


int plinno = 1;			/* input line number */
int parsenleft;			/* copy of parsefile->nleft */
static int parselleft;		/* copy of parsefile->lleft */
const char *parsenextc;		/* copy of parsefile->nextc */
static char basebuf[BUFSIZ + 1];/* buffer for top level input file */
static struct parsefile basepf = {	/* top level input file */
	.nextc = basebuf,
	.buf = basebuf,
	.bufsize = sizeof(basebuf),
};
static struct parsefile *parsefile = &basepf;	/* current input file */
int whichprompt;		/* 1 == PS1, 2 == PS2 */

static void pushfile(void);
static int preadfd(void);
static void popstring(void);

void
resetinput(void)
{
	popallfiles();
	parselleft = parsenleft = 0;	/* clear input buffer */
}



/*
 * Read a character from the script, returning PEOF on end of file.
 * Nul characters in the input are silently discarded.
 */

int
pgetc(void)
{
	return pgetc_macro();
}


#define SH_HIST_MAX 1024
#define SH_HIST_BYTES (4 * 1024 * 1024)

struct editbuf {
	char *data;
	int len, pos, capacity;
	struct edit_log *log;
};

enum history_policy {
	HIST_SPACE = 1, HIST_DUPS = 2, HIST_ERASE = 4
};

struct history_list {
	char *items[SH_HIST_MAX];
	/* Pending operations retain the policy in force at submission. */
	unsigned char policy[SH_HIST_MAX];
	int staged_count;
	int count;
	size_t bytes;
	int libedit;
};

static struct history_list history_list;
#define s_history history_list.items
#define s_history_count history_list.count
static int history_limit, history_current;
/* Failed writes stay bound to their original absolute HISTFILE, even
 * across a temporary change of HOME, cwd or history settings. */
struct history_delta {
	struct history_delta *next;
	uid_t owner;
	char path[256];
	file_version_t parent, staged;
	char tmp[256];
	int sync_dir, limit, warned;
	struct history_list entries;
};
static struct history_delta *pending;
static char history_path[256];
static uid_t history_owner;
static file_version_t history_parent;
static struct editbuf command;
static int command_overflow, command_from_parser;
static int valid_text(const char *, int);

static void
history_clear(struct history_list *h)
{
	while (h->count)
		free(h->items[--h->count]);
	h->bytes = 0;
	h->staged_count = 0;
}

static void
history_remove(struct history_list *h, int index)
{
	h->bytes -= strlen(h->items[index]) + 1;
	free(h->items[index]);
	int tail = --h->count - index;
	memmove(h->items + index, h->items + index + 1, tail * sizeof(*h->items));
	memmove(h->policy + index, h->policy + index + 1, tail);
	if (index < h->staged_count)
		h->staged_count--;
}

/* Compact before applying the size limit. Superseded pending operations
 * no longer belong to the prefix an uncertain publication can acknowledge. */
static void
history_erase(struct history_list *h, const char *cmd)
{
	int keep = 0, staged = 0;
	for (int i = 0; i < h->count; i++) {
		if (!strcmp(h->items[i], cmd)) {
			h->bytes -= strlen(h->items[i]) + 1;
			free(h->items[i]);
			continue;
		}
		if (i < h->staged_count)
			staged++;
		h->items[keep] = h->items[i];
		h->policy[keep++] = h->policy[i];
	}
	h->count = keep;
	h->staged_count = staged;
}

static int
history_duplicate(const struct history_list *h, const char *cmd)
{
	return h->count && !strcmp(h->items[h->count - 1], cmd);
}

static int
history_append(struct history_list *h, const char *cmd, int policy)
{
	char *copy = strdup(cmd);
	if (!copy)
		return -1;
	size_t n = strlen(cmd) + 1;
	if (policy & HIST_ERASE)
		history_erase(h, copy);
	while (h->count >= history_limit || h->bytes + n > SH_HIST_BYTES)
		history_remove(h, 0);
	h->policy[h->count] = policy;
	h->items[h->count++] = copy;
	h->bytes += n;
	return 1;
}

static int
private_file(int fd, struct stat *st)
{
	return !fstat(fd, st) && S_ISREG(st->st_mode) && st->st_nlink == 1 &&
	    st->st_uid == geteuid() && !(st->st_mode & 077);
}

/* Include the terminating NUL in the signature and in each UTF-8 record.
 * Newlines (including trailing ones) are ordinary command bytes. */
static const char history_magic[] = "SzpontSH-1";
static const char edit_magic[] = "_HiStOrY_V2_\n";

/* libedit uses vis(3) escapes, one physical line per event. Decode
 * in place so an escaped newline never splits a multiline submission. */
static int
edit_decode(struct history_list *h, char *p, char *end)
{
	while (p < end) {
		char *start = p, *out = p;
		while (p < end && *p != '\n') {
			if (*p != '\\') {
				*out++ = *p++;
				continue;
			}
			/* In the C locale vis emits UTF-8 bytes as meta characters. */
			if (end - p >= 4 && p[1] == 'M' && (p[2] == '-' || p[2] == '^')) {
				if (p[3] < ' ' || p[3] > '~')
					return 0;
				int low = p[2] == '-' ? p[3] : (p[3] == '?' ? 127 : p[3] & 31);
				*out++ = 128 | low;
				p += 4;
				continue;
			}
			if (end - p >= 3 && p[1] == '^' && p[2] >= '?' && p[2] <= '_') {
				*out++ = p[2] == '?' ? 127 : p[2] & 31;
				p += 3;
				continue;
			}
			if (end - p < 4 || p[1] < '0' || p[1] > '3' ||
			    p[2] < '0' || p[2] > '7' || p[3] < '0' || p[3] > '7')
				return 0;
			*out++ = (p[1] - '0') * 64 + (p[2] - '0') * 8 + p[3] - '0';
			p += 4;
		}
		if (p == end)
			return 0;
		p++;
		/* The native editor supplies the final Enter separately. */
		if (out > start && out[-1] == '\n')
			out--;
		*out = 0;
		if (out - start > SH_INPUT_LIMIT || !valid_text(start, out - start) ||
		    (out != start && history_append(h, start, 0) < 0))
			return 0;
	}
	return 1;
}

static int
edit_encode(FILE *fp, const char *cmd)
{
	char buf[4096];
	size_t used = 0;
	for (const unsigned char *p = (const unsigned char *)cmd; *p; p++) {
		if (used + 4 > sizeof(buf)) {
			if (fwrite(buf, 1, used, fp) != used)
				return 0;
			used = 0;
		}
		if (*p <= ' ' || *p == '\\' || *p >= 127) {
			buf[used++] = '\\';
			buf[used++] = '0' + (*p >> 6);
			buf[used++] = '0' + ((*p >> 3) & 7);
			buf[used++] = '0' + (*p & 7);
		} else
			buf[used++] = *p;
	}
	return fwrite(buf, 1, used, fp) == used && fwrite("\\012\n", 1, 5, fp) == 5;
}

static int
history_read(int fd, char *p, size_t n)
{
	while (n) {
		ssize_t done = read(fd, p, n);
		if (done < 0 && errno == EINTR && !int_pending())
			continue;
		if (done <= 0)
			return 0;
		p += done;
		n -= done;
	}
	return 1;
}

static int
history_load(int dir, const char *path, struct history_list *h, file_version_t *version)
{
	struct stat st;
#ifndef NO_HISTORY
	h->libedit = 1;
#endif
	int fd = openat(dir, strrchr(path, '/') + 1, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
	if (fd < 0)
		return errno == ENOENT;
	int ok = !fversion(fd, version) && private_file(fd, &st) && st.st_size >= 0 &&
	    (size_t)st.st_size <= 4 * SH_HIST_BYTES + SH_HIST_MAX + sizeof(edit_magic);
	if (!ok || !st.st_size) {
		close(fd);
		return ok;
	}
	size_t size = st.st_size;
	char *data = malloc(size);
	ok = data && history_read(fd, data, size);
	if (close(fd))
		ok = 0;
	h->libedit = ok && size >= sizeof(edit_magic) - 1 &&
	    !memcmp(data, edit_magic, sizeof(edit_magic) - 1);
	if (h->libedit) {
		ok = edit_decode(h, data + sizeof(edit_magic) - 1, data + size);
		free(data);
		return ok;
	}
	ok = ok && size >= sizeof(history_magic) && size <= SH_HIST_BYTES + sizeof(history_magic) &&
	    !memcmp(data, history_magic, sizeof(history_magic));
	int records = 0;
	for (size_t i = sizeof(history_magic); ok && i < size;) {
		char *end = memchr(data + i, 0, size - i);
		if (!end || end == data + i || end - (data + i) > SH_INPUT_LIMIT ||
		    ++records > SH_HIST_MAX || !valid_text(data + i, end - (data + i)) ||
		    history_append(h, data + i, 0) < 0) {
			ok = 0;
			break;
		}
		i = end - data + 1;
	}
	free(data);
	return ok;
}

/* Renaming can advance changes, but cannot change the object's identity. */
static int
history_same(const file_version_t *a, const file_version_t *b)
{
	return a->filesystem && a->filesystem == b->filesystem &&
	    a->inode == b->inode && a->generation == b->generation;
}

static int
history_directory(const char *path, file_version_t *parent)
{
	char name[256];
	file_version_t now;
	strcpy(name, path);
	char *slash = strrchr(name, '/');
	if (slash == name)
		slash++;
	*slash = '\0';
	int fd = open(name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0)
		return -1;
	if (fversion(fd, &now) || (parent->filesystem && !history_same(parent, &now))) {
		close(fd);
		return -1;
	}
	*parent = now;
	return fd;
}

static int
history_publish(int dir, struct history_delta *d, const char *dest,
    const file_version_t *source, const file_version_t *old)
{
	file_version_t parent;
	unsigned long epoch = szpont_tree_epoch();
	if (!epoch || fversion(dir, &parent) || !history_same(&parent, &d->parent))
		return -1;
	return szpont_publish_sibling(d->tmp, dest, source, old, &parent, epoch);
}

static void
history_published(struct history_delta *d)
{
	while (d->entries.staged_count > 0)
		history_remove(&d->entries, 0);
	d->staged = (file_version_t){0};
	d->sync_dir = 1;
}

/* Under the side lock, only a matching destination proves publication.
 * Guarded removal of the exact stage proves it never moved. Otherwise
 * keep the uncertain prefix frozen, including across prompt refreshes. */
static int
history_resolve(int dir, struct history_delta *d)
{
	file_version_t now;
	if (!szpont_lversion(d->path, &now) && history_same(&now, &d->staged)) {
		history_published(d);
		return 1;
	}
	/* The parent may have moved since publication, or lookup failed. */
	int fd = openat(dir, strrchr(d->path, '/') + 1,
	    O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
	if (fd >= 0) {
		int found = !fversion(fd, &now) && history_same(&now, &d->staged);
		close(fd);
		if (found) {
			history_published(d);
			return 1;
		}
	}
	if (history_publish(dir, d, NULL, &d->staged, NULL))
		return 0;
	d->staged = (file_version_t){0};
	d->entries.staged_count = 0;
	return 1;
}

static int
history_replace(int dir, struct history_delta *d, const struct history_list *h,
    const file_version_t *old)
{
	struct stat st;
	file_version_t staged;
	unsigned int nonce;
	if (getentropy(&nonce, sizeof(nonce)))
		return 0;
	snprintf(d->tmp, sizeof(d->tmp), "%s.%06x", d->path, nonce & 0xffffff);
	int fd = openat(dir, strrchr(d->tmp, '/') + 1,
	    O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (fd < 0)
		return 0;
	FILE *fp = fdopen(fd, "w");
	const char *magic = h->libedit ? edit_magic : history_magic;
	size_t header = h->libedit ? sizeof(edit_magic) - 1 : sizeof(history_magic);
	int ok = fp && private_file(fd, &st) && fwrite(magic, 1, header, fp) == header;
	for (int i = 0; ok && i < h->count; i++)
		ok = h->libedit ? edit_encode(fp, h->items[i]) :
		    fwrite(h->items[i], strlen(h->items[i]) + 1, 1, fp) == 1;
	if (ok)
		ok = !fflush(fp) && !ferror(fp) && !fsync(fd);
	int versioned = !fversion(fd, &staged);
	ok = ok && private_file(fd, &st);
	if ((fp ? fclose(fp) : close(fd)) || !ok || !versioned) {
		if (versioned)
			history_publish(dir, d, NULL, &staged, NULL);
		return 0;
	}
	d->staged = staged;
	d->entries.staged_count = d->entries.count;
	if (history_publish(dir, d, d->path, &staged, old->filesystem ? old : NULL))
		return history_resolve(dir, d) && !d->entries.count;
	history_published(d);
	return 1;
}

static struct history_delta **
history_pending(void)
{
	struct history_delta **p = &pending;
	while (*p && ((*p)->owner != history_owner || strcmp((*p)->path, history_path)))
		p = &(*p)->next;
	return p;
}

/* Never lock the replaced inode. Readers can take an atomic snapshot without
 * locking; writers merge only the uncommitted tail under a stable side lock. */
static void
history_sync(struct history_delta *delta, int refresh)
{
	struct history_list latest = {0};
	file_version_t version = {0};
	const char *path = delta ? delta->path : history_path;
	file_version_t *parent = delta ? &delta->parent : &history_parent;
	int lock = -1;
	int dir = history_directory(path, parent);
	if (dir < 0)
		return;
	if (delta && delta->entries.count) {
		char name[256];
		struct stat st;
		snprintf(name, sizeof(name), "%s.lock", path);
		const char *leaf = strrchr(name, '/') + 1;
		lock = openat(dir, leaf, O_RDWR | O_CREAT | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0600);
		if (lock < 0 && errno == EEXIST)
			lock = openat(dir, leaf, O_RDWR | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
		if (lock < 0 || !private_file(lock, &st))
			goto out;
		for (int tries = 0; flock(lock, LOCK_EX | LOCK_NB); tries++) {
			if (tries >= 100 || int_pending() ||
			    (errno != EAGAIN && errno != EINTR && errno != EWOULDBLOCK))
				goto out;
			usleep(2000);
		}
		file_version_t held, named;
		if (fversion(lock, &held) || szpont_lversion(name, &named) ||
		    !history_same(&held, &named))
			goto out;
		if (delta->staged.filesystem && !history_resolve(dir, delta))
			goto out;
	}
	if (!refresh && (!delta || !delta->entries.count))
		goto out;
	if (!history_load(dir, path, &latest, &version))
		goto out;
	if (delta && delta->entries.count) {
		for (int i = 0; i < delta->entries.count;) {
			const char *cmd = delta->entries.items[i];
			int policy = delta->entries.policy[i];
			/* Another tab may have appended this command since PS1. */
			if ((policy & HIST_DUPS) && !(policy & HIST_ERASE) &&
			    history_duplicate(&latest, cmd)) {
				/* A later retry must not revive a rejected operation. */
				history_remove(&delta->entries, i);
				continue;
			}
			if (history_append(&latest, cmd, policy) < 0)
				goto out;
			i++;
		}
		if (delta->entries.count && !history_replace(dir, delta, &latest, &version))
			goto out;
	}
	/* Keep fc's view stable until the next top-level prompt. */
	if (refresh) {
		history_clear(&history_list);
		history_list = latest;
		latest.count = 0;
	}
out:
	if (lock >= 0)
		close(lock);
	if (delta && delta->sync_dir && !fsync(dir))
		delta->sync_dir = 0;
	close(dir);
	history_clear(&latest);
}

/* A profile keeps its own retention limit when it becomes inactive. */
static struct history_delta **
history_retry(struct history_delta **slot, int active, int refresh, int report)
{
	struct history_delta *d = *slot;
	int saved_limit = history_limit;
	if (active)
		d->limit = history_limit;
	history_limit = d->limit;
	history_sync(d, active && refresh);
	history_limit = saved_limit;
	if (active)
		history_parent = d->parent;
	if (!d->entries.count && !d->sync_dir) {
		*slot = d->next;
		free(d);
		return slot;
	}
	if (report) {
		int state = (d->sync_dir ? 1 : 0) | (d->entries.count ? 2 : 0) |
		    (d->staged.filesystem ? 4 : 0);
		if (report > 1 || state != d->warned) {
			if (d->sync_dir)
				out2fmt_flush("sh: %s: history published but directory sync failed\n", d->path);
			if (d->entries.count)
				out2fmt_flush("sh: %s: %s\n", d->path, d->staged.filesystem ?
				    "history publication unconfirmed" : "cannot save pending history");
			d->warned = state;
		}
	}
	return &d->next;
}

void
sh_history_sync(int refresh)
{
	const char *size = lookupvar("HISTSIZE"), *file = lookupvar("HISTFILE");
	const char *home = lookupvar("HOME");
	char path[256] = "", *end;
	long limit = size ? strtol(size, &end, 10) : 0;
	if (!size || end == size || *end || limit < 0)
		limit = 64;
	history_limit = limit > SH_HIST_MAX ? SH_HIST_MAX : (int)limit;
	if (history_limit && !privileged && getuid() == geteuid()) {
		int n = 0;
		if (file && *file && strcmp(file, "/dev/null")) {
			char cwd[256];
			if (*file == '/')
				n = snprintf(path, sizeof(path), "%s", file);
			else if (getcwd(cwd, sizeof(cwd)))
				n = snprintf(path, sizeof(path), "%s/%s", cwd, file);
		} else if (!file && home && *home == '/')
			n = snprintf(path, sizeof(path), "%s/.sh_history", home);
		const char *base = strrchr(path, '/');
		if (n < 0 || (size_t)n > sizeof(path) - sizeof(".XXXXXX") ||
		    !base || !base[1] || strlen(base + 1) > 128 - sizeof(".XXXXXX"))
			path[0] = '\0';
	}
	uid_t owner = geteuid();
	if (owner != history_owner || strcmp(path, history_path)) {
		history_clear(&history_list);
		history_current = 0;
		history_parent = (file_version_t){0};
		history_owner = owner;
		strcpy(history_path, path);
	}
	while (s_history_count > history_limit)
		history_remove(&history_list, 0);
	if (privileged || getuid() != owner)
		return;
	int handled = 0;
	for (struct history_delta **slot = &pending; *slot;) {
		struct history_delta *d = *slot;
		if (d->owner != owner) {
			slot = &d->next;
			continue;
		}
		int active = !strcmp(d->path, history_path);
		handled |= active;
		slot = history_retry(slot, active, refresh, refresh ? 1 : 2);
	}
	if (!handled && history_path[0] && refresh)
		history_sync(NULL, refresh);
}

int
sh_history_count(void)
{
	return s_history_count;
}

int
sh_history_previous_count(void)
{
	/* A filtered fc invocation did not occupy the newest slot. */
	return s_history_count - history_current;
}

const char *
sh_history_entry(int index)
{
	return s_history[index];
}

static int
history_control(void)
{
	static const struct {
		const char *name;
		int flags;
	} controls[] = {
		{ "ignorespace", HIST_SPACE },
		{ "ignoredups", HIST_DUPS },
		{ "ignoreboth", HIST_SPACE | HIST_DUPS },
		{ "erasedups", HIST_ERASE }
	};
	int policy = 0;
	const char *p = lookupvar("HISTCONTROL");
	while (p && *p) {
		size_t n = strcspn(p, ":");
		for (size_t i = 0; i < sizeof(controls) / sizeof(*controls); i++)
			if (strlen(controls[i].name) == n && !memcmp(p, controls[i].name, n))
				policy |= controls[i].flags;
		p += n;
		if (*p)
			p++;
	}
	return policy;
}

/* Match the complete, untrimmed submission. Preserve fnmatch escapes and
 * the colons inside POSIX character classes. A bare & means ignoredups. */
static int
history_ignored(const char *cmd, int *policy)
{
	const char *ignore = lookupvar("HISTIGNORE");
	if ((*policy & HIST_SPACE) && cmd[0] == ' ')
		return 1;
	if (ignore && *ignore) {
		char *patterns = strdup(ignore);
		if (!patterns)
			return 1; /* Never record a command we could not check. */
		char *start = patterns, *p = patterns;
		for (;;) {
			if (*p == '\\' && p[1]) {
				p += 2;
				continue;
			}
			if (p[0] == '[' && p[1] == ':') {
				char *end = p + 2 + strspn(p + 2, "abcdefghijklmnopqrstuvwxyz");
				if (end[0] == ':' && end[1] == ']') {
					p = end + 2;
					continue;
				}
			}
			if (*p && *p != ':') {
				p++;
				continue;
			}
			int last = !*p;
			*p = '\0';
			if (!strcmp(start, "&"))
				*policy |= HIST_DUPS;
			else if (*start && !fnmatch(start, cmd, 0)) {
				free(patterns);
				return 1;
			}
			if (last)
				break;
			start = ++p;
		}
		free(patterns);
	}
	return (*policy & HIST_DUPS) && history_duplicate(&history_list, cmd);
}

void
sh_history_add(const char *cmd)
{
	size_t len = strlen(cmd);
	history_current = 0;
	if (!history_limit || !len || len > SH_INPUT_LIMIT || !valid_text(cmd, len))
		return;
	INTOFF;
	int policy = history_control();
	if (history_ignored(cmd, &policy)) {
		INTON;
		return;
	}
	history_current = history_append(&history_list, cmd, policy) > 0;
	if (history_path[0] && rootshell) {
		struct history_delta **slot = history_pending();
		if (!*slot) {
			*slot = calloc(1, sizeof(**slot));
			if (*slot) {
				(*slot)->owner = history_owner;
				(*slot)->parent = history_parent;
				strcpy((*slot)->path, history_path);
			}
		}
		struct history_delta *d = *slot;
		if (d && history_append(&d->entries, cmd, policy) > 0) {
			history_retry(slot, 1, 0, 0);
		} else {
			if (*slot && !(*slot)->entries.count && !(*slot)->sync_dir) {
				free(*slot);
				*slot = NULL;
			}
			out2fmt_flush("sh: cannot queue history entry\n");
		}
	}
	INTON;
}

/* Leave room for the parser's final newline and NUL, even at the limit. */
static int
reserve(struct editbuf *b, int len)
{
	if (len > SH_INPUT_LIMIT)
		return 0;
	if (len + 2 <= b->capacity)
		return 1;
	int cap = b->capacity ? b->capacity : 256;
	while (cap < len + 2)
		cap *= 2;
	if (cap > SH_INPUT_LIMIT + 2)
		cap = SH_INPUT_LIMIT + 2;
	char *data = realloc(b->data, cap);
	if (!data)
		return 0;
	b->data = data;
	b->capacity = cap;
	data[b->len] = '\0';
	return 1;
}

static int
insert_text(struct editbuf *b, const char *text, int n)
{
	if (!reserve(b, b->len + n))
		return 0;
	memmove(b->data + b->pos + n, b->data + b->pos, b->len - b->pos + 1);
	memcpy(b->data + b->pos, text, n);
	b->len += n;
	b->pos += n;
	return 1;
}

/* One accepted paste can supply several parser commands, and one command
 * can require several edits at PS2. Preserve the original submission. */
static void
history_collect(const struct editbuf *line)
{
	if (!history_limit || command_overflow)
		return;
	if ((command.len && !insert_text(&command, "\n", 1)) ||
	    !insert_text(&command, line->data, line->len))
		command_overflow = 1;
}

void
sh_history_finish(int accepted)
{
	int saved_errno = errno;
	INTOFF;
	if (command_from_parser && command.len && command.data[command.len - 1] == '\n')
		command.data[--command.len] = 0;
	command_from_parser = 0;
	history_current = 0;
	if (accepted && command.len && !command_overflow &&
	    command.data[strspn(command.data, " \t\n")])
		sh_history_add(command.data);
	free(command.data);
	command = (struct editbuf){0};
	command_overflow = 0;
	INTON;
	errno = saved_errno;
}

static void
term_write(const void *buf, size_t n)
{
	const char *p = buf;
	while (n) {
		ssize_t written = write(STDERR_FILENO, p, n);
		if (written < 0 && errno == EINTR)
			continue;
		if (written <= 0)
			break;
		p += written;
		n -= written;
	}
}

#define term_literal(s) term_write(s, sizeof(s) - 1)

/* Only the outer command loop arms the editor. PS2, redraws and reads
 * performed by builtins must not open new command ranges. */
static enum { MARK_OFF, MARK_PROMPT, MARK_INPUT, MARK_RUNNING } mark;

static int
marker_tty(void)
{
	return rootshell && getpid() == rootpid && isatty(STDIN_FILENO) &&
	    isatty(STDOUT_FILENO) && isatty(STDERR_FILENO);
}

void
sh_prompt_begin(void)
{
	/* A bracketed paste can supply several top-level parser lists in
	 * one editor submission, with no intervening prompt. */
	if (parselleft > 0)
		return;
	const char *program = lookupvar("TERM_PROGRAM");
	const char *term = lookupvar("TERM");
	mark = program && !strcmp(program, "Szponterm") && sflag && !minusc &&
	    term && !strcmp(term, "xterm-256color") && parsefile->fd == 0 &&
	    marker_tty() ? MARK_PROMPT : MARK_OFF;
}

void
sh_command_begin(void)
{
	if (mark == MARK_INPUT && marker_tty()) {
		mark = MARK_RUNNING;
		term_literal("\033]133;C\a");
	}
}

void
sh_submission_finish(int status)
{
	if (mark == MARK_RUNNING && parselleft <= 0)
		sh_command_end(status);
}

void
sh_command_end(int status)
{
	int previous = mark;
	mark = MARK_OFF;
	if (previous < MARK_INPUT || !marker_tty())
		return;
	flushall();
	char seq[24];
	int len = snprintf(seq, sizeof(seq), "\033]133;D;%d\a", status & 255);
	term_write(seq, len);
}

static int
regional(wchar_t c)
{
	return c >= 0x1f1e6 && c <= 0x1f1ff;
}

static int
pictograph(wchar_t c)
{
	return (c >= 0x1f000 && c <= 0x1faff && !regional(c)) ||
	    (c >= 0x2190 && c <= 0x2bff) || c == 0xa9 || c == 0xae ||
	    c == 0x203c || c == 0x2049 || c == 0x2122 || c == 0x2139 ||
	    c == 0x3030 || c == 0x303d || c == 0x3297 || c == 0x3299;
}

static int
modifier(wchar_t c)
{
	return c >= 0x1f3fb && c <= 0x1f3ff;
}

/* libc's Unicode tables include all mark categories. Keep presentation
 * selectors and join controls explicit: they never begin a new cell. */
static int
extends_cell(wchar_t c)
{
	return c == 0x200d || (c >= 0xfe00 && c <= 0xfe0f) ||
	    (c >= 0xe0100 && c <= 0xe01ef) || (c >= 0xe0020 && c <= 0xe007f) ||
	    wcwidth(c) == 0;
}

/* Match Szponterm's graphic: one base, optional suffixes and at most two
 * cells. Keep offsets in the original string, even for invisible marks.
 * Bound decoding by n as prompts need not be valid UTF-8. */
static int
cell_width(const char *s, int n, int *bytes)
{
	if (n <= 0) {
		*bytes = 0;
		return 0;
	}
	wchar_t base = (unsigned char)*s;
	int used = base < 128 ? 1 : mbtowc(&base, s, n);
	if (used <= 0) {
		*bytes = 1;
		return -1;
	}
	int width = base < 128 ? (base >= ' ' && base != 127 ? 1 : -1) : wcwidth(base);
	int suffix = 0, emoji = pictograph(base), join = 0;
	int key = base == '#' || base == '*' || (base >= '0' && base <= '9');
	while (width >= 0 && used < n && (unsigned char)s[used] >= 128) {
		wchar_t c;
		int size = mbtowc(&c, s + used, n - used);
		if (size <= 0)
			break;
		int attached = (!suffix && regional(base) && regional(c)) ||
		    (join && pictograph(c)) || (emoji && modifier(c));
		if (!attached && !extends_cell(c))
			break;
		/* TerminalSession stops storing suffixes at Cell::max_suffix.
		 * Later joins still belong to this edit but cannot widen it. */
		if (++suffix <= 16 && width == 1 && (attached ||
		    (key && c == 0x20e3) || ((key || emoji) && c == 0xfe0f)))
			width = 2;
		join = emoji && c == 0x200d;
		used += size;
	}
	*bytes = used;
	return width;
}

static int
next_cluster(const char *s, int pos, int len)
{
	if (pos >= len)
		return len;
	int bytes;
	cell_width(s + pos, len - pos, &bytes);
	return pos + bytes;
}

static int
prev_cluster(const char *s, int pos)
{
	/* Find an unambiguous start, then resolve joiners and flag parity
	 * forwards. pos may be a splice point inside the new graphic. */
	int start = pos;
	while (start > 0) {
		int end = start--;
		while (start && end - start < 4 && (s[start] & 0xc0) == 0x80)
			start--;
		wchar_t c;
		/* Invalid bytes are single replacement cells in both directions. */
		if (mbtowc(&c, s + start, end - start) != end - start) {
			start = end - 1;
			break;
		}
		if (!start || c < 128)
			break;
		if (!extends_cell(c) && !modifier(c) && !regional(c) &&
		    !(pictograph(c) && start >= 3 && !memcmp(s + start - 3, "\xe2\x80\x8d", 3)))
			break;
	}
	while (start < pos) {
		int end = next_cluster(s, start, pos);
		if (end >= pos)
			break;
		start = end;
	}
	return start;
}

/* Inserting a base or deleting a newline may join two old units. */
static void
align_cursor(struct editbuf *b)
{
	if (b->pos && b->pos < b->len && (unsigned char)b->data[b->pos] >= 128)
		b->pos = next_cluster(b->data, prev_cluster(b->data, b->pos), b->len);
}

/* Record only inserted or removed bytes. Cursor positions can differ from
 * the splice endpoints after completion or joining combining marks. */
#define EDIT_STEPS 128
#define EDIT_BYTES (2 * (SH_INPUT_LIMIT + 2))
enum edit_kind { EDIT_SPLICE, EDIT_TYPE };
struct edit_step {
	struct editbuf text, removed;
	int start, before, after;
};

struct edit_log {
	struct edit_step steps[EDIT_STEPS + 1]; /* append before eviction */
	int count, applied, bytes, typing;
};

static void
discard_step(struct edit_log *log, struct edit_step *s)
{
	log->bytes -= s->text.capacity + s->removed.capacity;
	free(s->text.data);
	free(s->removed.data);
}

static void
forget_edits(struct editbuf *b)
{
	struct edit_log *log = b->log;
	if (!log)
		return;
	while (log->count)
		discard_step(log, &log->steps[--log->count]);
	free(log);
	b->log = NULL;
}

/* Secure the inverse before changing the line or dropping the redo tail. */
static int
record_edit(struct editbuf *b, int start, const char *old, int removed, const char *text, int n,
    enum edit_kind kind, int after)
{
	if (!b->log && !(b->log = calloc(1, sizeof(*b->log))))
		return 0;
	struct edit_log *log = b->log;
	struct edit_step next = { .start = start, .before = b->pos };
	struct edit_step *s = &next;
	if (!removed && kind == EDIT_TYPE && log->typing && log->applied) {
		struct edit_step *last = &log->steps[log->applied - 1];
		if (last->start + last->text.len == start)
			s = last;
	}
	int capacity = s->text.capacity;
	if (removed && !insert_text(&s->removed, old, removed))
		return 0;
	if (n && !insert_text(&s->text, text, n)) {
		free(next.removed.data);
		return 0;
	}
	s->after = after;
	log->bytes += s->text.capacity - capacity + next.removed.capacity;
	while (log->count > log->applied)
		discard_step(log, &log->steps[--log->count]);
	if (s == &next)
		log->steps[log->count++] = next;
	log->typing = kind == EDIT_TYPE;
	while (log->count > EDIT_STEPS || log->bytes > EDIT_BYTES) {
		discard_step(log, &log->steps[0]);
		memmove(log->steps, log->steps + 1, --log->count * sizeof(*s));
	}
	log->applied = log->count;
	return 1;
}

static void
erase_range(struct editbuf *b, int start, int end)
{
	memmove(b->data + start, b->data + end, b->len - end + 1);
	b->len -= end - start;
	b->pos = start;
}

static int
edit_replace(struct editbuf *b, int start, int removed, const char *text, int n,
    enum edit_kind kind)
{
	if (!reserve(b, b->len - removed + n) ||
	    !record_edit(b, start, b->data + start, removed, text, n, kind, start + n))
		return 0;
	if (removed)
		erase_range(b, start, start + removed);
	insert_text(b, text, n); /* already reserved */
	align_cursor(b);
	return 1;
}

static void
replay_edit(struct editbuf *b, int redo)
{
	struct edit_log *log = b->log;
	if (!log || (redo ? log->applied == log->count : !log->applied))
		return;
	struct edit_step *s = &log->steps[log->applied - !redo];
	const struct editbuf *from = redo ? &s->removed : &s->text;
	const struct editbuf *to = redo ? &s->text : &s->removed;
	/* The buffer never shrinks, so the previous state always fits. */
	erase_range(b, s->start, s->start + from->len);
	if (to->len)
		insert_text(b, to->data, to->len);
	b->pos = redo ? s->after : s->before;
	align_cursor(b);
	log->applied += redo ? 1 : -1;
}

/* Ctrl-W treats a path as one whitespace-delimited argument. Meta word
 * commands can instead stop at punctuation inside a path or option. */
static int
word_boundary(const struct editbuf *b, int forward, int whitespace_only)
{
	/* Remember the last word start for backwards motion. Repeated reverse
	 * scans would recount an entire run of regional indicators per flag. */
	int pos = forward ? b->pos : 0, limit = forward ? b->len : b->pos;
	int start = 0, in_word = 0;
	while (pos < limit) {
		unsigned char c = b->data[pos];
		int word = whitespace_only ? !isspace(c) : (c >= 128 || isalnum(c));
		if (word && !in_word)
			start = pos;
		if (forward && !word && in_word)
			break;
		in_word = word;
		pos = next_cluster(b->data, pos, limit);
	}
	return forward ? pos : start;
}

#define KILL_SLOTS 8
struct kill_ring {
	struct editbuf slots[KILL_SLOTS];
	int head, count;
};

static struct kill_ring line_kills; /* shared across prompts, never with search */

static void
clear_kills(struct kill_ring *ring)
{
	for (int i = 0; i < KILL_SLOTS; i++)
		free(ring->slots[i].data);
	*ring = (struct kill_ring){0};
}

/* Consecutive kills form one yank in source order, but each remains a
 * separate undo step. Reserve both buffers before changing either one. */
static int
delete_range(struct editbuf *b, int start, int end, struct kill_ring *ring,
    int consecutive)
{
	int n = end - start;
	int slot = 0;
	struct editbuf *cut = NULL;
	if (ring) {
		slot = consecutive ? ring->head : (ring->head + KILL_SLOTS - 1) % KILL_SLOTS;
		cut = &ring->slots[slot];
	}
	int keep = cut && consecutive ? cut->len : 0;
	if ((cut && !reserve(cut, keep + n)) ||
	    !record_edit(b, start, b->data + start, n, NULL, 0, EDIT_SPLICE, start))
		return 0;
	if (cut) {
		cut->len = keep;
		cut->data[keep] = '\0';
		cut->pos = start < b->pos ? 0 : keep;
		insert_text(cut, b->data + start, n);
		ring->head = slot;
		if (!consecutive && ring->count < KILL_SLOTS)
			ring->count++;
	}
	erase_range(b, start, end);
	align_cursor(b);
	return 1;
}

/* The displayed cursor can advance past a newly joined suffix. Only the
 * original byte span belongs to the yank, even inside a re-paired flag. */
struct yank_span {
	int start, len, offset;
};

static int
yank(struct editbuf *b, const struct kill_ring *ring, struct yank_span *span,
    int rotate)
{
	if (!ring->count || (rotate && (!span->len || ring->count == 1)))
		return 1;
	int offset = rotate ? (span->offset + 1) % ring->count : 0;
	int start = rotate ? span->start : b->pos;
	const struct editbuf *entry = &ring->slots[(ring->head + offset) % KILL_SLOTS];
	if (!edit_replace(b, start, rotate ? span->len : 0, entry->data, entry->len, EDIT_SPLICE))
		return 0;
	*span = (struct yank_span){start, entry->len, offset};
	return 1;
}

/* A preview borrows history text. Neither the current line nor its history
 * draft changes until the user explicitly accepts a match. */
struct history_search {
	struct editbuf query;
	struct kill_ring kills;
	int step, match; /* step == 0 outside search; match == -1 on failure */
};

/* A byte match may start on the second indicator of a flag or end just
 * before a combining mark. Walk both boundaries monotonically, including
 * when successive matches overlap. */
static int
history_contains(const char *line, const struct editbuf *query)
{
	if (!query->len)
		return 1;
	const char *hit = strstr(line, query->data);
	if (!hit)
		return 0;
	int len = strlen(line), start = 0, end = 0;
	do {
		int pos = hit - line;
		while (start < pos)
			start = next_cluster(line, start, len);
		if (start == pos) {
			if (end < start)
				end = start;
			while (end < pos + query->len)
				end = next_cluster(line, end, len);
			if (end == pos + query->len)
				return 1;
			start = next_cluster(line, start, len);
		}
	} while ((hit = strstr(line + start, query->data)) != NULL);
	return 0;
}

static void
search_history(struct history_search *s, int repeat)
{
	int i = s->step < 0 ? s_history_count - 1 : 0;
	if (repeat && s->match >= 0)
		i = s->match + s->step;
	for (; i >= 0 && i < s_history_count; i += s->step) {
		if (history_contains(s_history[i], &s->query)) {
			s->match = i;
			return;
		}
	}
	/* At an endpoint keep the last match available for reversing. */
	if (repeat && s->match >= 0)
		term_literal("\a");
	else
		s->match = -1;
}

enum completion_kind { ARGUMENT, DIRECTORY, PROGRAM, PATH_PROGRAM, VARIABLE };
enum { KEY_DELETE = 256, KEY_WORD_BACK, KEY_WORD_FORWARD, KEY_KILL_WORD,
    KEY_BACKTAB, KEY_YANK_POP, KEY_PAGE_UP, KEY_PAGE_DOWN, KEY_EDIT_COMMAND };

struct completion {
	char *word;
	char quote, braced, close_brace, common;
	enum completion_kind kind;
	char **names;
	size_t count, capacity, selected, prefix;
	int start, inserted, widest, suffix, replaced;
};

/* Explicit breaks cancel delayed wrap after the entire graphic. */
struct display {
	int cols, rows, cursor_row, cursor_col;
	int save_origin, resized;
	const char *prompt;
	struct history_search search;
	struct completion menu;
};

struct layout {
	int row, col, top, bottom, width;
	char bytes[4096];
	int used;
};

static void
emit(struct layout *l, const char *s, int n)
{
	if (l->row < l->top || l->row >= l->bottom)
		return;
	if (l->used + n > (int)sizeof(l->bytes)) {
		term_write(l->bytes, l->used);
		l->used = 0;
	}
	if (n > (int)sizeof(l->bytes)) {
		term_write(s, n);
		return;
	}
	memcpy(l->bytes + l->used, s, n);
	l->used += n;
}

static void
new_row(struct layout *l)
{
	l->col = 0;
	if (++l->row > l->top)
		emit(l, "\r\n", 2);
}

static void
layout_text(struct layout *l, const char *s, int len, int prompt)
{
	for (int i = 0; i < len && (!l->bottom || l->row < l->bottom);) {
		unsigned char c = s[i];
		if (prompt && c == '\033' && i + 1 < len && s[i + 1] == '[') {
			int start = i;
			i += 2;
			while (i < len && (unsigned char)s[i++] < 0x40) {}
			emit(l, s + start, i - start);
			continue;
		}
		if (prompt && c == '\r') {
			emit(l, "\r", 1);
			l->col = 0;
			i++;
			continue;
		}
		if (c == '\n') {
			i++;
		} else {
			if (c < 32 || c == 127) {
				/* Never replay pasted escape sequences to the terminal. */
				char visible = ' ';
				if (c != '\t') {
					emit(l, "^", 1);
					if (++l->col == l->width)
						new_row(l);
					visible = c ^ 0x40;
				}
				emit(l, &visible, 1);
				i++;
			} else {
				int bytes;
				int width = cell_width(s + i, len - i, &bytes);
				if (width < 0) {
					emit(l, "?", 1);
					width = 1;
				} else if (width) {
					if (l->col + width > l->width)
						new_row(l);
					emit(l, s + i, bytes);
				}
				i += bytes;
				l->col += width - 1;
			}
			if (++l->col < l->width)
				continue;
		}
		new_row(l);
	}
}

static void
move_cursor(int count, char direction)
{
	if (count > 0) {
		char seq[32];
		int n = snprintf(seq, sizeof(seq), "\033[%d%c", count, direction);
		term_write(seq, n);
	}
}

struct menu_grid {
	size_t columns, page;
	int stride, rows, footer;
};

/* Only the selection survives reflow. Navigation and drawing derive the
 * same row-major page from the current window, leaving room for input. */
static struct menu_grid
completion_grid(const struct display *d)
{
	const struct completion *c = &d->menu;
	struct menu_grid g = { .columns = 1, .page = 1 };
	if (!c->count || c->common || d->rows < 2)
		return g;
	g.stride = c->widest + 3; /* marker, space, name, gutter */
	if (g.stride > d->cols)
		g.stride = d->cols;
	g.columns = d->cols / g.stride;
	size_t needed = 1 + (c->count - 1) / g.columns;
	g.rows = d->rows / 2;
	if (needed <= (size_t)g.rows)
		g.rows = needed;
	else if (g.rows > 1 && d->cols >= 8) {
		g.rows--;
		g.footer = 1;
	}
	g.page = g.columns * g.rows;
	return g;
}

static void
list_candidates(struct layout *l, const struct completion *c, struct menu_grid g)
{
	size_t first = c->selected - c->selected % g.page;
	if (l->row >= l->bottom)
		l->row = l->bottom - 1;
	l->bottom += g.rows + g.footer;
	for (size_t i = first; i < c->count && i < first + g.page; i++) {
		int left = (i % g.columns) * g.stride;
		if (!left)
			new_row(l);
		while (l->col < left)
			layout_text(l, " ", 1, 0);
		if (i == c->selected)
			emit(l, "\033[7m", 4);
		layout_text(l, i == c->selected ? "> " : "  ", g.stride > 4 ? 2 : 1, 0);
		const char *name = c->names[i];
		int len = strlen(name), end = 0, room = left + g.stride - l->col - 1;
		/* Leave the wrap column untouched, even for a clipped wide cell. */
		while (end < len) {
			int bytes, width = cell_width(name + end, len - end, &bytes);
			unsigned char ch = name[end];
			if (ch < 32 || ch == 127)
				width = ch == '\t' ? 1 : 2;
			room -= width < 0 ? 1 : width;
			if (room < 0)
				break;
			end += bytes;
		}
		layout_text(l, name, end, 0);
		if (i == c->selected)
			emit(l, "\033[27m", 5);
	}
	if (g.footer) {
		char status[96];
		int n = snprintf(status, sizeof(status), "[%zu/%zu]  PgUp/PgDn  Enter: select  Esc: cancel",
		    first / g.page + 1, (c->count - 1) / g.page + 1);
		new_row(l);
		layout_text(l, status, n < l->width ? n : l->width - 1, 0);
	}
}

static void
redraw(struct display *d, const struct editbuf *b)
{
	struct layout l = { .width = d->cols };
	const struct history_search *s = &d->search;
	const char *prompt = d->prompt;
	if (s->step) {
		prompt = s->step < 0 ? "(reverse-i-search) `" : "(forward-i-search) `";
		b = &s->query;
	}
	int plen = strlen(prompt);
	layout_text(&l, prompt, plen, 1);
	layout_text(&l, b->data, b->pos, 0);
	int bytes;
	if (b->pos < b->len && l.col + cell_width(b->data + b->pos, b->len - b->pos, &bytes) > l.width)
		new_row(&l);
	int row = l.row, col = l.col;
	struct menu_grid grid = completion_grid(d);
	int input_rows = d->rows - grid.rows - grid.footer;
	l.top = row >= input_rows ? row - input_rows + 1 : 0;
	l.bottom = l.top + input_rows;
	l.row = l.col = 0;
	if (d->resized && d->save_origin)
		term_literal("\0338");
	else
		move_cursor(d->cursor_row, 'A');
	d->resized = 0;
	term_literal("\r");
	term_literal("\033[J");
	if (mark == MARK_PROMPT)
		term_literal("\033]133;A\a");
	layout_text(&l, prompt, plen, 1);
	if (mark == MARK_PROMPT) {
		emit(&l, "\033]133;B\a", sizeof("\033]133;B\a") - 1);
		mark = MARK_INPUT;
	}
	layout_text(&l, b->data, b->len, 0);
	if (s->step) {
		const char *preview = s->match < 0 ? "[no match]" : s_history[s->match];
		layout_text(&l, "': ", 3, 0);
		layout_text(&l, preview, strlen(preview), 0);
	}
	if (grid.rows)
		list_candidates(&l, &d->menu, grid);
	term_write(l.bytes, l.used);
	term_literal("\r");
	int last = l.row < l.bottom ? l.row : l.bottom - 1;
	if (d->save_origin) {
		/* Save after any scrolling. Szponterm reflows DECSC along with
		 * the text, unlike the old physical cursor_row offset. */
		move_cursor(last - l.top, 'A');
		term_literal("\0337");
		move_cursor(row - l.top, 'B');
	} else {
		move_cursor(last - row, 'A');
	}
	move_cursor(col, 'C');
	d->cursor_row = row - l.top;
	d->cursor_col = col;
}

static void
notice(struct display *d, const char *message)
{
	term_literal("\r\n");
	term_write(message, strlen(message));
	term_literal("\r\n");
	d->cursor_row = 0;
}

static void
input_full(struct display *d)
{
	notice(d, "sh: input rejected (1 MiB limit or insufficient memory)");
}

/* Decode literal bytes up to the cursor only. Never feed unfinished input
 * to the parser or expander (both may process command substitutions). */
static int
completion_context(struct completion *c, const struct editbuf *b)
{
	const char *s = b->data;
	int start = 0, n = 0, redirect = 0, assignment = 0;
	int varlen = 0, declaration = 0;
	enum completion_kind kind = PROGRAM;
	char q = 0;
	for (int i = 0; i < b->pos; i++) {
		char ch = s[i];
		if (ch == q) {
			q = 0;
			continue;
		}
		if (ch == '\\' && q != '\'') {
			if (++i == b->pos)
				return 0;
			if (s[i] == '\n')
				continue;
			if (q && !strchr("\\\"$`", s[i]))
				c->word[n++] = '\\';
			ch = s[i];
		} else if (!q && (ch == '\'' || ch == '"')) {
			q = ch;
			continue;
		} else if (!q && ch == '#' && i == start) {
			while (i < b->pos && s[i] != '\n') i++;
			if (i == b->pos)
				return 0;
			kind = PROGRAM;
			declaration = 0;
			redirect = 0;
			start = i + 1;
			continue;
		} else if (!q && strchr(" \t\n;|&()<>", ch)) {
			int redir = ch == '<' || ch == '>';
			if (i > start) {
				c->word[n] = '\0';
				if (!redirect && kind == PROGRAM && !assignment &&
				    !(redir && i == start + 1 && is_digit(s[start]))) {
					kind = !varlen && (!strcmp(c->word, "cd") || !strcmp(c->word, "chdir")) ?
					    DIRECTORY : ARGUMENT;
					declaration = !varlen && (!strcmp(c->word, "export") ||
					    !strcmp(c->word, "readonly") || !strcmp(c->word, "local"));
				}
				redirect = 0;
			}
			if (redir) {
				redirect = 1;
				if (i + 1 < b->pos && (s[i+1] == ch || s[i+1] == '&' ||
				    (ch == '>' && s[i+1] == '|') || (ch == '<' && s[i+1] == '>'))) {
					if (s[i+1] == '&' || (ch == '<' && s[i+1] == '<'))
						redirect = 2; /* descriptor or here-document delimiter */
					i++;
				}
			} else if (ch != ' ' && ch != '\t') {
				kind = PROGRAM;
				declaration = 0;
				redirect = 0;
			}
			start = i + 1;
			n = assignment = varlen = 0;
			continue;
		} else if (q != '\'' && ch == '$') {
			/* Recognize syntax before stripping quotes and escapes. Only
			 * a leading simple reference can supply the directory. */
			int braced = i + 1 < b->pos && s[i + 1] == '{';
			int first = i + 1 + braced, end = first;
			if (!braced && end < b->pos && s[end] == '$') {
				/* $$ is one special parameter, never a new name prefix. */
				varlen = -1;
				i++;
				continue;
			}
			if (end < b->pos && is_name(s[end])) {
				while (end < b->pos && is_in_name(s[end])) end++;
			}
			if (end == b->pos) {
				if (first == end && end < b->len && (is_special(s[end]) ||
				    (!braced && (s[end] == '{' || s[end] == '('))))
					return 0;
				/* Keep the right half of a name as a matching constraint.
				 * Save bytes, not a pointer into the resizable edit buffer. */
				int right = end;
				while (right < b->len && is_in_name(s[right])) right++;
				if (right > end && next_cluster(s, right - 1, b->len) != right)
					return 0;
				c->suffix = right - end;
				memcpy(c->word, s + first, right - first);
				c->word[right - first] = '\0';
				c->kind = VARIABLE;
				c->braced = braced;
				c->close_brace = braced && (right == b->len ||
				    !strchr("}:-+=?%#", s[right]));
				c->quote = q;
				return redirect != 2;
			}
			if (!n && end > first && (!braced || s[end] == '}')) {
				varlen = end - first;
				memcpy(c->word, s + first, varlen);
				n = varlen;
				i = end + braced - 1;
				continue;
			}
			varlen = -1;
		} else if (!q && ch == '=' && !assignment && !redirect &&
		    (kind == PROGRAM || declaration) && i > start && is_name(s[start])) {
			int j = start + 1;
			while (j < i && is_in_name(s[j])) j++;
			if (j == i) {
				assignment = 1;
				n = 0;
				continue;
			}
		}
		c->word[n++] = ch;
	}
	c->word[n] = '\0';
	c->quote = q;
	c->kind = redirect || assignment ? ARGUMENT : kind;
	if (c->kind == PROGRAM && !strchr(c->word, '/'))
		c->kind = PATH_PROGRAM;
	if (redirect == 2 || varlen < 0)
		return 0;
	const char *value;
	if (varlen) {
		if (c->word[varlen] != '/')
			return 0;
		c->word[varlen] = '\0';
		value = lookupvar(c->word);
	} else if (start + 1 < b->pos && s[start] == '~' && s[start+1] == '/') {
		value = lookupvar("HOME");
		varlen = 1;
	} else
		return 1;
	if (!value || !*value)
		return 0;
	/* Substitute only in the lookup buffer, never in the editable line. */
	size_t len = strlen(value);
	char *expanded = malloc(len + n - varlen + 1);
	if (!expanded)
		return 0;
	memcpy(expanded, value, len);
	expanded[len] = '/';
	memcpy(expanded + len + 1, c->word + varlen + 1, n - varlen);
	free(c->word);
	c->word = expanded;
	return 1;
}

static int
add_candidate(struct completion *c, const char *name, size_t len, int dir)
{
	if (c->count == c->capacity) {
		size_t cap = c->capacity ? c->capacity * 2 : 32;
		char **names = realloc(c->names, cap * sizeof(*names));
		if (!names)
			return 0;
		c->names = names;
		c->capacity = cap;
	}
	char *copy = malloc(len + 2);
	if (!copy)
		return 0;
	memcpy(copy, name, len);
	if (dir)
		copy[len++] = '/';
	copy[len] = '\0';
	c->names[c->count++] = copy;
	return 1;
}

static int
variable_candidate(const char *name, int len, void *arg)
{
	struct completion *c = arg;
	if (int_pending())
		return 0;
	if ((size_t)len < c->prefix + c->suffix || memcmp(name, c->word, c->prefix) ||
	    memcmp(name + len - c->suffix, c->word + c->prefix, c->suffix))
		return 1;
	return add_candidate(c, name, len, 0);
}

static int
scan_candidates(struct completion *c, const char *dir, const char *prefix)
{
	DIR *dp = opendir(dir);
	if (!dp)
		return 1;
	size_t len = strlen(prefix), base = strlen(dir);
	struct dirent *de;
	int ok = 1;
	while (ok && !int_pending() && (de = readdir(dp)) != NULL) {
		const char *name = de->d_name;
		if (!*name || (*name == '.' && *prefix != '.') || !strcmp(name, ".") ||
		    !strcmp(name, "..") || strncmp(name, prefix, len))
			continue;
		size_t n = strlen(name);
		if (!valid_text(name, n) || strpbrk(name, "\r\n"))
			continue;
		char *path = malloc(base + n + 2);
		if (!path) {
			ok = 0;
			break;
		}
		memcpy(path, dir, base);
		size_t off = base;
		if (dir[base - 1] != '/')
			path[off++] = '/';
		memcpy(path + off, name, n + 1);
		struct stat st;
		int found = stat(path, &st) == 0;
		int directory = found && S_ISDIR(st.st_mode);
		if (c->kind == ARGUMENT || (directory && c->kind != PATH_PROGRAM) ||
		    ((c->kind == PROGRAM || c->kind == PATH_PROGRAM) && found && S_ISREG(st.st_mode) &&
		    (st.st_mode & 0111) && eaccess(path, X_OK) == 0))
			ok = add_candidate(c, name, n, directory);
		free(path);
	}
	closedir(dp);
	return ok && !int_pending();
}

static int
command_candidates(struct completion *c, const char *prefix)
{
	size_t len = strlen(prefix);
	for (const unsigned char *p = builtincmd; *p; p += 2 + *p)
		if (len <= *p && !memcmp(p + 2, prefix, len) &&
		    !add_candidate(c, (const char *)p + 2, *p, 0))
			return 0;
	const char *path = lookupvar("PATH");
	if (!path)
		return 1;
	char *copy = strdup(path), *rest = copy, *dir;
	if (!copy)
		return 0;
	int ok = 1;
	while (ok && (dir = strsep(&rest, ":")) != NULL) {
		/* As in padvance(), % introduces a shell search option. */
		if (!strchr(dir, '%'))
			ok = scan_candidates(c, *dir ? dir : ".", prefix);
	}
	free(copy);
	return ok;
}

static int
compare_names(const void *a, const void *b)
{
	return strcmp(*(char *const *)a, *(char *const *)b);
}

static void
sort_candidates(struct completion *c)
{
	qsort(c->names, c->count, sizeof(*c->names), compare_names);
	size_t distinct = 0;
	for (size_t i = 0; i < c->count; i++) {
		if (distinct && !strcmp(c->names[distinct - 1], c->names[i])) {
			free(c->names[i]);
			continue;
		}
		c->names[distinct++] = c->names[i];
		/* Measure once, using the same control and grapheme rules as redraw. */
		struct layout measure = { .width = INT_MAX };
		layout_text(&measure, c->names[i], strlen(c->names[i]), 0);
		if (measure.col > c->widest)
			c->widest = measure.col;
	}
	c->count = distinct;
}

static int
insert_variable(struct editbuf *b, struct completion *c)
{
	/* Shell identifiers are ASCII. Compare only the missing middle, so
	 * $P|TH can become $PATH without swallowing the original TH. */
	char *middle = c->names[c->selected] + c->prefix;
	size_t n = strlen(middle) - c->suffix;
	if (c->common) {
		for (size_t i = 1; i < c->count && n; i++) {
			const char *other = c->names[i] + c->prefix;
			size_t limit = strlen(other) - c->suffix, j = 0;
			while (j < n && j < limit && middle[j] == other[j]) j++;
			n = j;
		}
	}
	int close = !c->common && c->close_brace;
	if (n + close > (size_t)(SH_INPUT_LIMIT - b->len) || !reserve(b, b->len + n + close))
		return 0;
	if (close) {
		/* The brace goes after the suffix. Preview this as one splice
		 * so cancellation and undo restore the original cursor and name. */
		c->replaced = c->suffix;
		erase_range(b, c->start, c->start + c->replaced);
		n += c->suffix;
	}
	insert_text(b, middle, n);
	if (close)
		insert_text(b, "}", 1);
	c->inserted = n + close;
	if (!c->common && !close) {
		b->pos += c->suffix;
		if (c->braced && b->data[b->pos] == '}') b->pos++;
	}
	align_cursor(b);
	return 1;
}

static int
insert_completion(struct editbuf *b, struct completion *c)
{
	if (c->kind == VARIABLE)
		return insert_variable(b, c);
	const char *candidate = c->names[c->selected];
	const char *name = candidate + c->prefix;
	size_t len = strlen(name);
	char q = c->quote;
	/* Map whole candidate clusters to quoted offsets. Start at the full
	 * name: the prefix may end inside a flag or a joined emoji. Never
	 * split a quoted escape or reuse only part of the candidate cell. */
	size_t capacity = 4 * len + 3;
	char *text = calloc(capacity, 2);
	if (!text)
		return 0;
	char *boundary = text + capacity;
	int n = 0, next = 0, total = c->prefix + len;
	while (next < (int)c->prefix)
		next = next_cluster(candidate, next, total);
	for (size_t i = 0; i < len; i++) {
		if (i + c->prefix == (size_t)next) {
			boundary[n] = 1;
			next = next_cluster(candidate, next, total);
		}
		char ch = name[i];
		if (q == '\'' && ch == '\'') {
			memcpy(text + n, "'\\''", 4);
			n += 4;
		} else {
			if ((!q && strchr(" \t\\'\"`$&;|<>()*?[]{}!#~=", ch)) ||
			    (q == '"' && strchr("\\\"`$", ch)))
				text[n++] = '\\';
			text[n++] = ch;
		}
	}
	/* A suffix of the completion may already be present to the right of
	 * the cursor (e.g. "rap|.txt" or "dir|/file"). Leave it in place. */
	const char *tail = b->data + b->pos;
	int overlap = 0, remaining = b->len - b->pos;
	if (!(q ? *tail == q : strchr(" \t\n;|&()<>\"'", *tail) != NULL)) {
		/* Only consume whole existing cells. Matching just 'a' in 'ą'
		 * would otherwise move the cursor past an unrelated suffix. */
		for (int pos = 0; pos < remaining && pos < n;) {
			pos = next_cluster(tail, pos, remaining);
			if (pos <= n && boundary[n - pos] && !memcmp(text + n - pos, tail, pos))
				overlap = pos;
		}
	}
	if ((!len || name[len - 1] != '/') && b->pos == b->len) {
		if (q)
			text[n++] = q;
		text[n++] = ' ';
	}
	int ok = insert_text(b, text, n - overlap);
	free(text);
	if (ok) {
		c->inserted = n - overlap;
		b->pos += overlap;
		align_cursor(b);
	}
	return ok;
}

/* Restore the original splice without disturbing the redo history. */
static void
remove_preview(struct editbuf *b, struct completion *c)
{
	erase_range(b, c->start, c->start + c->inserted);
	if (c->replaced) {
		insert_text(b, c->word + c->prefix, c->replaced);
		b->pos = c->start;
		c->replaced = 0;
	}
	c->inserted = 0;
}

static void
finish_completion(struct editbuf *b, struct display *d, int accept)
{
	struct completion *c = &d->menu;
	int after = b->pos, failed = 0;
	b->pos = c->start;
	if (accept && (c->inserted || after != c->start))
		failed = !record_edit(b, c->start, c->word + c->prefix, c->replaced, b->data + c->start,
		    c->inserted, EDIT_SPLICE, after);
	if (!accept || failed)
		remove_preview(b, c);
	else
		b->pos = after;
	while (c->count) free(c->names[--c->count]);
	free(c->names);
	free(c->word);
	*c = (struct completion){0};
	if (failed) {
		redraw(d, b);
		input_full(d);
	}
}

static int
collect_candidates(struct completion *c, const struct editbuf *b)
{
	c->start = b->pos;
	c->word = malloc(b->len + 1);
	if (!c->word || !completion_context(c, b))
		return 0;
	char *slash = strrchr(c->word, '/');
	const char *prefix = slash ? slash + 1 : c->word;
	if (slash)
		*slash = '\0';
	const char *dir = !slash ? "." : *c->word ? c->word : "/";
	c->prefix = strlen(prefix) - c->suffix;
	int ok;
	if (c->kind == VARIABLE)
		ok = walkvarnames(variable_candidate, c);
	else if (c->kind == PATH_PROGRAM)
		ok = command_candidates(c, prefix);
	else
		ok = scan_candidates(c, dir, prefix);
	if (!ok || !c->count)
		return 0;
	sort_candidates(c);
	return 1;
}

static void
sh_tab_complete(struct editbuf *b, struct display *d, int key)
{
	struct completion *c = &d->menu;
	if (!c->count) {
		if (!collect_candidates(c, b)) {
			finish_completion(b, d, 0);
			return;
		}
		c->selected = key == KEY_BACKTAB ? c->count - 1 : 0;
		c->common = c->kind == VARIABLE && c->count > 1 && key == '\t';
	} else if (c->common) {
		remove_preview(b, c);
		c->common = 0;
		c->selected = key == KEY_BACKTAB ? c->count - 1 : 0;
	} else {
		struct menu_grid g = completion_grid(d);
		size_t next = c->selected, last = c->count - 1;
		switch (key) {
		case KEY_BACKTAB: case 2:
			next = next ? next - 1 : last;
			break;
		case '\t': case 6:
			next = next == last ? 0 : next + 1;
			break;
		case 16: case KEY_PAGE_UP: {
			size_t step = key == 16 ? g.columns : g.page;
			if (next >= step) next -= step;
			break;
		}
		case 14: case KEY_PAGE_DOWN: {
			size_t step = key == 14 ? g.columns : g.page;
			if (next / step < last / step)
				next = next + step > last ? last : next + step;
			break;
		}
		}
		if (next == c->selected)
			return;
		remove_preview(b, c);
		c->selected = next;
	}
	if (!insert_completion(b, c)) {
		finish_completion(b, d, 0);
		redraw(d, b);
		input_full(d);
	} else if (c->count == 1)
		finish_completion(b, d, 1);
}

static int
utf8_size(unsigned char c)
{
	if (c < 128) return 1;
	if (c < 0xc2 || c > 0xf4) return 0;
	return c < 0xe0 ? 2 : c < 0xf0 ? 3 : 4;
}

static int
valid_text(const char *data, int len)
{
	const unsigned char *s = (const unsigned char *)data;
	while (len) {
		int n = utf8_size(*s);
		if (!*s || !n || n > len)
			return 0;
		for (int j = 1; j < n; j++)
			if ((s[j] & 0xc0) != 0x80)
				return 0;
		if ((*s == 0xe0 && s[1] < 0xa0) || (*s == 0xed && s[1] >= 0xa0) ||
		    (*s == 0xf0 && s[1] < 0x90) || (*s == 0xf4 && s[1] >= 0x90))
			return 0;
		s += n;
		len -= n;
	}
	return 1;
}

static void
recall(struct editbuf *b, struct editbuf *draft, int *index, int step,
    struct display *d)
{
	int target = *index + step;
	if (target < 0 || target > s_history_count)
		return;
	if (target == s_history_count) {
		forget_edits(b);
		free(b->data);
		*b = *draft;
		*draft = (struct editbuf){0};
	} else {
		struct editbuf copy = {0};
		const char *text = s_history[target];
		if (!insert_text(&copy, text, strlen(text))) {
			input_full(d);
			return;
		}
		if (*index == s_history_count)
			*draft = *b;
		else {
			forget_edits(b);
			free(b->data);
		}
		*b = copy;
	}
	*index = target;
	align_cursor(b);
}

/* Consume search controls before the normal editor can submit a line.
 * Text input, cursor movement and deletion use the same editor in both modes. */
static int
search_key(int key, struct display *d, struct editbuf *line,
    struct editbuf *draft, int *hist)
{
	struct history_search *s = &d->search;
	int active = s->step != 0;
	if (!active && key != 18 && key != 19)
		return 0;
	switch (key) {
	case 18: case 19: /* Ctrl-R / Ctrl-S */
	case 16: case 14: /* Up / Down */
		if (!active) {
			if (!reserve(&s->query, 0)) {
				input_full(d);
				break;
			}
			forget_edits(&s->query);
			clear_kills(&s->kills);
			s->query.len = s->query.pos = 0;
			s->query.data[0] = '\0';
		}
		s->step = key == 18 || key == 16 ? -1 : 1;
		search_history(s, active);
		break;
	case '\r': case '\n': case '\t':
		if (s->match >= 0)
			recall(line, draft, hist, s->match - *hist, d);
		/* FALLTHROUGH */
	case 7: case 4: /* Ctrl-G / Ctrl-D */
		s->step = 0;
		break;
	default:
		return 0;
	}
	return 1;
}

static int
update_size(int fd, struct display *d)
{
	struct winsize ws;
	if (ioctl(fd, TIOCGWINSZ, &ws) < 0 || ws.ws_col < 2 || !ws.ws_row ||
	    (d->cols == ws.ws_col && d->rows == ws.ws_row))
		return 0;
	d->cols = ws.ws_col;
	d->rows = ws.ws_row;
	d->resized = 1;
	return 1;
}

/* The parser can consume several physical lines from one accepted edit.
 * Print PS1/PS2 only when it actually needs more terminal input. */
int
editing_input(void)
{
	return parsefile->fd == 0 && iflag && isatty(0);
}

static int
paste_terminal(void)
{
	const char *term = lookupvar("TERM");
	return term && isatty(STDERR_FILENO) &&
	    (!strncmp(term, "xterm", 5) || !strncmp(term, "screen", 6) ||
	    !strncmp(term, "tmux", 4) || !strncmp(term, "rxvt", 4) ||
	    !strcmp(term, "alacritty") || !strcmp(term, "foot"));
}

/* Keep framing across interrupted reads, including a shell SIGINT longjmp.
 * An interrupted frame must be drained, never reinterpreted as keystrokes. */
static struct {
	int pasting, matched;
} decoder;

static const char paste_start[] = "\033[200~";
static const char paste_end[] = "\033[201~";

static void
paste_byte(struct editbuf *paste, int *failed, int room, char c)
{
	if (!*failed && (paste->len >= room || !insert_text(paste, &c, 1)))
		*failed = 1;
}

static int
receive_paste(struct editbuf *b, struct editbuf *paste, struct display *d,
    int *failed, char c)
{
	if (c != paste_end[decoder.matched]) {
		/* A false prefix is literal data. ESC may start a new prefix. */
		for (int i = 0; i < decoder.matched; i++)
			paste_byte(paste, failed, SH_INPUT_LIMIT - b->len, paste_end[i]);
		decoder.matched = 0;
		if (c != paste_end[0]) {
			paste_byte(paste, failed, SH_INPUT_LIMIT - b->len, c);
			return 0;
		}
	}
	if (++decoder.matched != (int)sizeof(paste_end) - 1)
		return 0;
	decoder.pasting = decoder.matched = 0;
	if (*failed == 1) {
		input_full(d);
	} else if (!*failed && paste->len) {
		if (!valid_text(paste->data, paste->len)) {
			notice(d, "sh: paste rejected (invalid UTF-8 or NUL)");
		} else {
			int n = 0;
			for (int i = 0; i < paste->len; i++) {
				char byte = paste->data[i];
				if (byte == '\r') {
					if (paste->data[i + 1] == '\n') i++;
					byte = '\n';
				}
				paste->data[n++] = byte;
			}
			if (!edit_replace(b, b->pos, 0, paste->data, n, EDIT_SPLICE))
				input_full(d);
		}
	}
	paste->len = paste->pos = *failed = 0;
	return 1;
}

/* Action numbers are the editor's internal events, not bytes to feed back
 * through the keymap. Search and completion interpret the same events. */
static const char *const actions[] = {
	[1] = "beginning-of-line", [2] = "backward-char", [4] = "delete-char-or-eof",
	[5] = "end-of-line", [6] = "forward-char", [7] = "abort",
	[8] = "backward-delete-char", [9] = "complete", [11] = "kill-line",
	[12] = "clear-screen", [13] = "accept-line", [14] = "next-history",
	[16] = "previous-history", [18] = "reverse-search-history",
	[19] = "forward-search-history", [21] = "unix-line-discard",
	[23] = "backward-kill-word", [25] = "yank", [30] = "redo", [31] = "undo",
	[KEY_DELETE] = "delete-char", [KEY_WORD_BACK] = "backward-word",
	[KEY_WORD_FORWARD] = "forward-word", [KEY_KILL_WORD] = "kill-word",
	[KEY_BACKTAB] = "complete-backward", [KEY_YANK_POP] = "yank-pop",
	[KEY_PAGE_UP] = "completion-page-up", [KEY_PAGE_DOWN] = "completion-page-down",
	[KEY_EDIT_COMMAND] = "edit-command-line"
};

#define KEY_LIMIT 24
struct binding {
	char seq[KEY_LIMIT + 1];
	int action;
};
static const struct binding defaults[] = {
	{"\001", 1}, {"\002", 2}, {"\004", 4}, {"\005", 5}, {"\006", 6},
	{"\007", 7}, {"\b", 8}, {"\177", 8}, {"\t", 9}, {"\n", 13}, {"\r", 13},
	{"\013", 11}, {"\014", 12}, {"\016", 14}, {"\020", 16}, {"\022", 18},
	{"\023", 19}, {"\025", 21}, {"\027", 23}, {"\031", 25}, {"\036", 30},
	{"\030\005", KEY_EDIT_COMMAND},
	{"\037", 31}, {"\033", 7}, {"\033_", 30}, {"\033\037", 30},
	{"\033b", KEY_WORD_BACK}, {"\033B", KEY_WORD_BACK},
	{"\033f", KEY_WORD_FORWARD}, {"\033F", KEY_WORD_FORWARD},
	{"\033d", KEY_KILL_WORD}, {"\033D", KEY_KILL_WORD},
	{"\033y", KEY_YANK_POP}, {"\033Y", KEY_YANK_POP},
	{"\033[Z", KEY_BACKTAB}, {"\033[1;2Z", KEY_BACKTAB},
	{"\033[A", 16}, {"\033OA", 16}, {"\033[B", 14}, {"\033OB", 14},
	{"\033[C", 6}, {"\033OC", 6}, {"\033[D", 2}, {"\033OD", 2},
	{"\033[H", 1}, {"\033OH", 1}, {"\033[1~", 1}, {"\033[7~", 1},
	{"\033[F", 5}, {"\033OF", 5}, {"\033[4~", 5}, {"\033[8~", 5},
	{"\033[3~", KEY_DELETE}, {"\033[5~", KEY_PAGE_UP}, {"\033[6~", KEY_PAGE_DOWN},
	{"\033[1;3D", KEY_WORD_BACK}, {"\033[1;5D", KEY_WORD_BACK},
	{"\033[1;3C", KEY_WORD_FORWARD}, {"\033[1;5C", KEY_WORD_FORWARD}
};
static struct binding keymap[128];
static int nbindings = -1;

static void
reset_bindings(void)
{
	INTOFF;
	memcpy(keymap, defaults, sizeof(defaults));
	nbindings = sizeof(defaults) / sizeof(defaults[0]);
	INTON;
}

static int
binding_index(const char *seq)
{
	for (int i = 0; i < nbindings; i++)
		if (!strcmp(keymap[i].seq, seq))
			return i;
	return -1;
}

static int
terminal_key(const char *seq)
{
	return seq[0] == '\033' && (seq[1] == '[' || seq[1] == 'O');
}

/* Bind only control-led ASCII sequences. Ctrl-C belongs to the tty and
 * Ctrl-G must always be available to cancel an unfinished chord. */
static int
parse_binding(const char *s, char *seq)
{
	int n = 0;
	while (*s) {
		int c = (unsigned char)*s++;
		if (c == '^' || (c == '\\' && !strncmp(s, "C-", 2))) {
			if (c == '\\') s += 2;
			c = *s++;
			if (c >= 'a' && c <= 'z') c -= 'a' - 'A';
			if (c == '?') c = 127;
			else if (c >= 'A' && c <= '_') c &= 31;
			else return 0;
		} else if (c == '\\') {
			switch (*s++) {
			case 'e': case 'E': c = 27; break;
			case 'n': c = 10; break;
			case 'r': c = 13; break;
			case 't': c = 9; break;
			case 'b': c = 8; break;
			case '\\': case '^': c = s[-1]; break;
			case 'x':
				c = 0;
				for (int i = 0; i < 2; i++) {
					int digit = (unsigned char)*s++;
					if (!isxdigit(digit)) return 0;
					c = c * 16 + (isdigit(digit) ? digit - '0' : tolower(digit) - 'a' + 10);
				}
				break;
			default: return 0;
			}
		}
		if (n == KEY_LIMIT || c <= 0 || c > 127 || c == 3 ||
		    (n && (c == 7 || c == 27)) || (!n && c >= 32 && c < 127))
			return 0;
		seq[n++] = c;
	}
	seq[n] = 0;
	if (!n || (seq[0] == 7 && n > 1)) return 0;
	if (!terminal_key(seq)) return 1;
	/* CSI/SS3 must be a single complete terminal event. */
	for (int i = 2; i < n - 1; i++)
		if (seq[i] < 0x20 || seq[i] >= 0x40) return 0;
	return n >= 3 && seq[n-1] >= 0x40 && seq[n-1] <= 0x7e &&
	    strcmp(seq, paste_start) && strcmp(seq, paste_end);
}

static void
print_binding(const char *seq, int action)
{
	out1str(action ? "bind '" : "bind -r '");
	for (; *seq; seq++) {
		if (*seq == 27) out1str("\\e");
		else if (*seq == 127) out1str("^?");
		else if (*seq < 32) out1fmt("^%c", *seq + '@');
		else if (*seq == '\'' || *seq == '^' || *seq == '\\') out1fmt("\\x%02x", *seq);
		else out1c(*seq);
	}
	if (action) out1fmt("' %s\n", actions[action]);
	else out1str("'\n");
}

int
sh_bind(int argc, char **argv)
{
	struct binding entry = {0};
	if (nbindings < 0) reset_bindings();
	if (argc == 1) {
		/* A sourced listing also reproduces removed defaults. */
		out1str("bind -e\n");
		for (size_t i = 0; i < sizeof(defaults) / sizeof(defaults[0]); i++)
			if (binding_index(defaults[i].seq) < 0)
				print_binding(defaults[i].seq, 0);
		for (int i = 0; i < nbindings; i++)
			print_binding(keymap[i].seq, keymap[i].action);
		return 0;
	}
	if (argc == 2 && (!strcmp(argv[1], "-e") || !strcmp(argv[1], "--reset"))) {
		reset_bindings();
		return 0;
	}
	if (argc == 2 && !strcmp(argv[1], "-l")) {
		for (size_t i = 1; i < sizeof(actions) / sizeof(actions[0]); i++)
			if (actions[i]) out1fmt("%s\n", actions[i]);
		return 0;
	}
	int remove = !strcmp(argv[1], "-r");
	if (argc > 3 || (remove && argc != 3)) {
		warning("usage: bind [-e | -l | -r key | key [action]]");
		return 2;
	}
	if (!parse_binding(argv[1 + remove], entry.seq)) {
		warning("invalid or reserved key sequence (try ^A or \\eb)");
		return 2;
	}
	int index = binding_index(entry.seq);
	if (remove || argc == 2) {
		if (index < 0) {
			warning("key is not bound");
			return 1;
		}
		if (remove) {
			INTOFF;
			keymap[index] = keymap[--nbindings];
			INTON;
		} else print_binding(entry.seq, keymap[index].action);
		return 0;
	}
	for (size_t i = 1; i < sizeof(actions) / sizeof(actions[0]); i++)
		if (actions[i] && !strcmp(actions[i], argv[2])) entry.action = i;
	if (!entry.action) {
		warning("unknown editor action (bind -l lists actions)");
		return 2;
	}
	if (index < 0 && nbindings == (int)(sizeof(keymap) / sizeof(keymap[0]))) {
		warning("keymap full");
		return 1;
	}
	INTOFF;
	if (index < 0) index = nbindings++;
	keymap[index] = entry;
	INTON;
	return 0;
}

struct key_input {
	char bytes[KEY_LIMIT];
	int len;
};

/* Return -1 for a live prefix. On mismatch or timeout consume only the
 * longest complete binding, leaving any lookahead for the next event. */
static int
next_key(struct key_input *in, int expired)
{
	const char *s = in->bytes;
	int n = in->len, take = 1, key = 0, longer = 0;
	if (!n) return -1;
	unsigned char first = s[0];
	if (first >= 32 && first != 127) {
		key = first;
	} else if (n >= 2 && terminal_key(s)) {
		/* Never fall back to a shorter binding inside terminal framing. */
		take = 2;
		while (take < n && s[take] >= 0x20 && s[take] < 0x40) take++;
		if (take == n && !expired && n < KEY_LIMIT) return -1;
		if (take < n && (unsigned char)s[take] >= 0x40 && (unsigned char)s[take] <= 0x7e) {
			char seq[KEY_LIMIT + 1];
			take++;
			memcpy(seq, s, take);
			seq[take] = 0;
			if (!strcmp(seq, paste_start)) decoder.pasting = 1;
			else {
				int index = binding_index(seq);
				if (index >= 0) key = keymap[index].action;
			}
		}
	} else {
		longer = first == 27 && n == 1; /* even when all arrows are unbound */
		for (int i = 0; i < nbindings; i++) {
			const struct binding *b = &keymap[i];
			if (b->seq[0] != first) continue;
			int len = strlen(b->seq);
			if (len > n) {
				if (!memcmp(s, b->seq, n)) longer = 1;
			} else if (len >= take && !memcmp(s, b->seq, len)) {
				take = len;
				key = b->action;
			}
		}
		if (longer && !expired) return -1;
	}
	in->len -= take;
	memmove(in->bytes, s + take, in->len);
	return key;
}

static int
set_modes(int fd, int action, const struct termios *modes)
{
	int rc;
	do {
		rc = tcsetattr(fd, action, modes);
	} while (rc < 0 && errno == EINTR);
	return rc;
}

static int
external_edit(int fd, struct display *d, struct editbuf *line,
    const struct termios *orig, const struct termios *raw)
{
	char *text = malloc(SH_INPUT_LIMIT + 2);
	if (!text || set_modes(fd, TCSANOW, orig) < 0) {
		free(text);
		term_literal("\a");
		return 0;
	}
	if (d->save_origin)
		term_literal("\033[?2004l");
	move_cursor(d->cursor_row, 'A');
	term_literal("\r\033[J");
	int len = sh_edit_command(line->data, text);
	/* Discard editor typeahead, especially an Enter from a save dialog. */
	if (set_modes(fd, TCSAFLUSH, raw) < 0) {
		free(text);
		return -1;
	}
	if (d->save_origin)
		term_literal("\033[?2004h");
	update_size(fd, d);
	d->resized = d->cursor_row = 0; /* The editor owns the old saved cursor. */
	if (len < 0 || !valid_text(text, len) ||
	    (len && strcmp(line->data, text) &&
	    !edit_replace(line, 0, line->len, text, len, EDIT_SPLICE)))
		term_literal("\a");
	free(text);
	return 0;
}

static int
interactive_readline(int fd)
{
	struct termios orig, raw;
	struct editbuf line = {0}, draft = {0}, paste = {0};
	struct yank_span span = {0};
	struct display d = { .cols = 80, .rows = 24, .prompt = getprompt(NULL) };
	struct history_search *search = &d.search;
	int bracketed = paste_terminal();
	int c_locale = MB_CUR_MAX == 1;
	int hist, failed = decoder.pasting ? 2 : 0;
	int result = -1, used = 0, saved_errno;
	int last_kill = 0;
	struct key_input input = {0};
	char pending[4];

	if (nbindings < 0) reset_bindings();
	if (tcgetattr(fd, &orig) < 0)
		return -1;
	raw = orig;
	raw.c_lflag &= ~(ICANON | ECHO | ECHONL | ISIG | IEXTEN);
	raw.c_iflag &= ~(ICRNL | INLCR | IGNCR | IXON | ISTRIP);
	raw.c_cc[VMIN] = 1;
	raw.c_cc[VTIME] = 0;

	/* Defer the shell's nonlocal interrupt until after terminal cleanup. */
	INTOFF;
	hist = s_history_count;
	if (!reserve(&line, 0) || set_modes(fd, TCSANOW, &raw) < 0)
		goto done;
	/* The terminal always speaks UTF-8, even when the parser uses C. */
	if (c_locale)
		setlocale(LC_CTYPE, "C.UTF-8");
	d.save_origin = bracketed;
	if (bracketed)
		term_literal("\033[?2004h");
	update_size(fd, &d);
	d.resized = 0; /* No saved origin before the first draw. */
	if (mark == MARK_PROMPT)
		term_literal("\033]133;L\a"); /* Preserve output without a final LF. */
	redraw(&d, &line);
	while (!int_pending()) {
		/* No SIGWINCH handler override: respect traps and detect resizes
		 * even on consoles that do not deliver window-change signals. */
		int key = next_key(&input, 0);
		if (!decoder.pasting && key < 0) {
			struct pollfd pfd = { .fd = fd, .events = POLLIN };
			int timeout = !input.len ? 200 : input.bytes[0] == 27 ? 100 : 600;
			int ready = poll(&pfd, 1, timeout);
			if (ready < 0 && errno != EINTR)
				break;
			if (update_size(fd, &d))
				redraw(&d, &line);
			if (ready < 0 || int_pending())
				continue;
			if (!ready) {
				if (!input.len) continue;
				key = next_key(&input, 1);
			}
		}
		struct editbuf *b = search->step ? &search->query : &line;
		int oldlen = b->len;
		if (key < 0) {
			/* Never read past a possible terminator: subsequent input may
			 * belong to the program about to take over the tty. */
			unsigned char bytes[sizeof(paste_end) - 1];
			size_t room = decoder.pasting ? sizeof(bytes) - decoder.matched : 1;
			ssize_t n = read(fd, bytes, room);
			if (n < 0 && errno == EINTR)
				continue;
			if (n <= 0) {
				result = n;
				break;
			}
			if (decoder.pasting) {
				last_kill = 0;
				for (int i = 0; i < n; i++) {
					if (receive_paste(b, &paste, &d, &failed, bytes[i])) {
						if (search->step && oldlen != b->len)
							search_history(search, 0);
						update_size(fd, &d);
						redraw(&d, &line);
					}
				}
				continue;
			}
			if (bytes[0] == 3) {
				SET_PENDING_INT;
				break;
			}
			if ((bytes[0] & 0xc0) != 0x80)
				used = 0;
			if (input.len && bytes[0] == 7) {
				input.len = 0;
				continue;
			}
			input.bytes[input.len++] = bytes[0];
			continue;
		}
		unsigned char c = key;
		/* Browsing is provisional: keep typing groups, kills and yank spans
		 * intact until a selection is actually committed. */
		int page_key = key == KEY_PAGE_UP || key == KEY_PAGE_DOWN;
		int browsing = d.menu.count && !d.menu.common;
		if (page_key && !browsing)
			continue;
		if (!search->step && (key == '\t' || key == KEY_BACKTAB ||
		    (browsing && (page_key || key == 16 || key == 14 || key == 2 || key == 6)))) {
			sh_tab_complete(&line, &d, key);
			if (!d.menu.count) {
				last_kill = 0;
				span.len = 0;
			}
			redraw(&d, &line);
			continue;
		}
		if (d.menu.count && (key == 7 || key == KEY_YANK_POP)) {
			finish_completion(&line, &d, 0);
			redraw(&d, &line);
			if (key == 7)
				continue;
		}
		if (key != KEY_YANK_POP)
			span.len = 0;
		if (key == KEY_YANK_POP && !span.len) {
			last_kill = 0;
			continue; /* Don't accept a completion or restart a search. */
		}
		if (search->step && key == KEY_BACKTAB)
			key = '\t';
		/* Clear the menu before any direct echo or draft swap. */
		if (d.menu.count && (decoder.pasting || key)) {
			finish_completion(&line, &d, key != 18 && key != 19);
			last_kill = 0;
			redraw(&d, &line);
			oldlen = line.len;
			if (browsing && (key == '\r' || key == '\n'))
				continue; /* Accept without submitting. */
		}
		if (b->log && (key < 32 || key >= 256 || key == 127))
			b->log->typing = 0;
		if (!key) /* Wait for the full Meta/CSI key before ending a kill. */
			continue;
		int consecutive = last_kill;
		last_kill = 0;
		if (search_key(key, &d, &line, &draft, &hist)) {
			redraw(&d, &line);
			continue;
		}
		struct kill_ring *clipboard = search->step ? &search->kills : &line_kills;
		struct kill_ring *cut = NULL;
		int start = b->pos, end = b->pos;
		switch (key) {
		case KEY_EDIT_COMMAND:
			if (!search->step && external_edit(fd, &d, &line, &orig, &raw) < 0)
				goto restore;
			break;
		case '\r': case '\n':
			if (line.pos != line.len) {
				line.pos = line.len;
				redraw(&d, &line);
			}
			term_literal("\r\n");
			history_collect(&line);
			line.data[line.len++] = '\n';
			line.data[line.len] = '\0';
			if (parsefile->buf != basebuf)
				ckfree(parsefile->buf);
			parsefile->buf = line.data;
			parsefile->bufsize = line.capacity;
			line.data = NULL;
			result = line.len;
			goto restore;
		case 4:
			if (!line.len) {
				result = 0;
				goto restore;
			}
			/* FALLTHROUGH */
		case KEY_DELETE:
			end = next_cluster(b->data, end, b->len);
			break;
		case 1: b->pos = 0; break;
		case 5: b->pos = b->len; break;
		case 2:
			b->pos = prev_cluster(b->data, b->pos);
			break;
		case 6:
			b->pos = next_cluster(b->data, b->pos, b->len);
			break;
		case KEY_WORD_BACK: case KEY_WORD_FORWARD:
			b->pos = word_boundary(b, key == KEY_WORD_FORWARD, 0);
			break;
		case 16: case 14:
			recall(&line, &draft, &hist, key == 16 ? -1 : 1, &d);
			break;
		case 12:
			term_literal("\033[2J\033[H");
			if (mark == MARK_INPUT)
				mark = MARK_PROMPT;
			d.cursor_row = 0;
			break;
		case 31: case 30: /* Ctrl-_ undo, Ctrl-^ redo */
			replay_edit(b, key == 30);
			break;
		case KEY_KILL_WORD: case 11: /* Alt-D, Ctrl-K */
			cut = clipboard;
			end = key == 11 ? b->len : word_boundary(b, 1, 0);
			break;
		case 21: case 23: /* Ctrl-U, Ctrl-W */
			cut = clipboard;
			start = key == 21 ? 0 : word_boundary(b, 0, 1);
			break;
		case 25: case KEY_YANK_POP: /* Ctrl-Y / Meta-Y */
			if (!yank(b, clipboard, &span, key == KEY_YANK_POP))
				input_full(&d);
			break;
		case '\b': case 127:
			start = prev_cluster(b->data, start);
			break;
		default:
			if (key < 32 || (!used && !utf8_size(c)))
				continue;
			pending[used++] = c;
			if (used < utf8_size(pending[0]))
				continue;
			int len = used;
			used = 0;
			if (!valid_text(pending, len))
				continue;
			if (!edit_replace(b, b->pos, 0, pending, len, EDIT_TYPE)) {
				input_full(&d);
				break;
			}
			int size;
			if (!search->step && start == oldlen && d.cursor_col + 1 < d.cols &&
			    cell_width(pending, len, &size) == 1 &&
			    (len == 1 || prev_cluster(line.data, line.len) == start)) {
				/* Only a new, independent cell can bypass layout. */
				term_write(pending, len);
				d.cursor_col++;
				continue;
			}
		}
		if (start < end) {
			if (!delete_range(b, start, end, cut, consecutive)) {
				input_full(&d);
				continue;
			}
			last_kill = cut != NULL;
		}
		/* Rotation and its undo can change the query without resizing it. */
		if (search->step && (oldlen != b->len || key == KEY_YANK_POP ||
		    key == 31 || key == 30))
			search_history(search, 0);
		redraw(&d, &line);
	}
restore:
	saved_errno = errno;
	if (search->step || d.menu.count) {
		if (d.menu.count)
			finish_completion(&line, &d, 0);
		search->step = 0;
		line.pos = line.len;
		update_size(fd, &d);
		redraw(&d, &line);
	}
	if (result == 0)
		memset(&decoder, 0, sizeof(decoder));
	if (int_pending())
		term_literal("^C");
	if (bracketed)
		term_literal("\033[?2004l");
	if (c_locale)
		setlocale(LC_CTYPE, "C");
	if (set_modes(fd, TCSANOW, &orig) < 0) {
		saved_errno = errno;
		result = -1;
	}
	errno = saved_errno;
done:
	saved_errno = errno;
	forget_edits(&line);
	forget_edits(&draft);
	forget_edits(&search->query);
	free(line.data);
	free(draft.data);
	free(paste.data);
	clear_kills(&search->kills);
	free(search->query.data);
	INTON;
	errno = saved_errno;
	return result;
}

static int
preadfd(void)
{
	int nr;

retry:
#ifndef NO_HISTORY
	if (parsefile->fd == 0 && el) {
		const char *line;

		el_resize(el);
		line = el_gets(el, &nr);
		if (nr > 0 && parsefile->bufsize < (size_t)nr + 1) {
			size_t bufsize;

			INTOFF;
			if (parsefile->buf != basebuf) {
				ckfree(parsefile->buf);
				parsefile->buf = NULL;
				parsefile->bufsize = 0;
			}
			bufsize = (size_t)nr + BUFSIZ + 1;
			bufsize -= bufsize % BUFSIZ;
			parsefile->buf = ckmalloc(bufsize);
			parsefile->bufsize = bufsize;
			INTON;
		}
		if (nr > 0 && line != NULL)
			memcpy(parsefile->buf, line, nr);
		else
			nr = nr ? -1 : 0;
	} else
#endif
	if (editing_input()) {
		nr = interactive_readline(0);
	} else {
		nr = read(parsefile->fd, parsefile->buf, parsefile->bufsize - 1);
	}

	if (nr < 0)
		switch (errno) {
			int flags;

		case EINTR:
			goto retry;
		case EWOULDBLOCK:
			if (parsefile->fd != 0)
				break;
			if ((flags = fcntl(0, F_GETFL, 0)) < 0)
				break;
			if (!(flags & O_NONBLOCK))
				break;
			if (fcntl(0, F_SETFL, flags & ~O_NONBLOCK) < 0)
				break;
			out2fmt_flush("sh: turning off NDELAY mode\n");
			goto retry;
                }
	else if (nr > 0)
		parsefile->buf[nr] = '\0';
	else
		nr = -1;

	parsenextc = parsefile->buf;
	return nr;
}

/*
 * Refill the input buffer and return the next input character:
 *
 * 1) If a string was pushed back on the input, pop it;
 * 2) If an EOF was pushed back (parsenleft == EOF_NLEFT) or we are reading
 *    from a string so we can't refill the buffer, return EOF.
 * 3) If there is more in this buffer, use it else call read to fill it.
 * 4) Process input up to the next newline, deleting nul characters.
 */

int
preadbuffer(void)
{
	const char *end;
	char *q, *r;
	char savec;

	while (parsefile->strpush) {
		/*
		 * Add a space to the end of an alias to ensure that the
		 * alias remains in use while parsing its last word.
		 * This avoids alias recursions.
		 */
		if (parsenleft == -1 && parsefile->strpush->ap != NULL)
			return ' ';
		popstring();
		if (--parsenleft >= 0)
			return (*parsenextc++);
	}
	if (parsenleft == EOF_NLEFT || parsefile->buf == NULL)
		return PEOF;

again:
	if (parselleft <= 0 && (parselleft = preadfd()) == -1) {
		parselleft = parsenleft = EOF_NLEFT;
		return (PEOF);
	}
	end = parsenextc + parselleft;
	q = strchrnul(parsenextc, '\n');
	if (*q == '\0' && q != end) {
		/* delete nul characters */
		for (r = q++; q != end; q++)
			if (*q != '\0')
				*r++ = *q;
		*r = '\0';
		parselleft = r - parsenextc;
		goto again;
	}
	if (*q == '\0') {
		parsenleft = parselleft;
		parselleft = 0;
	} else /* *q == '\n' */ {
		q++;
		parsenleft = q - parsenextc;
		parselleft -= parsenleft;
	}
	parsenleft--;

	savec = *q;
	*q = '\0';

	/* The native editor already collected the entire submission, including
	 * pasted lines. Other readers supply one parser fragment at a time. */
	if (parsefile->fd == 0 && iflag && history_limit && !command_overflow &&
#ifndef NO_HISTORY
	    (el || !editing_input())) {
#else
	    !editing_input()) {
#endif
		INTOFF;
		command_from_parser = 1;
		if (!insert_text(&command, parsenextc, parsenleft + 1))
			command_overflow = 1;
		INTON;
	}

	if (vflag) {
		out2str(parsenextc);
		flushout(out2);
	}

	*q = savec;

	return *parsenextc++;
}

/*
 * Returns if we are certain we are at EOF. Does not cause any more input
 * to be read from the outside world.
 */

int
preadateof(void)
{
	if (parsenleft > 0)
		return 0;
	if (parsefile->strpush)
		return 0;
	if (parsenleft == EOF_NLEFT || parsefile->buf == NULL)
		return 1;
	return 0;
}

/*
 * Undo the last call to pgetc.  Only one character may be pushed back.
 * PEOF may be pushed back.
 */

void
pungetc(void)
{
	parsenleft++;
	parsenextc--;
}

/*
 * Push a string back onto the input at this current parsefile level.
 * We handle aliases this way.
 */
void
pushstring(const char *s, int len, struct alias *ap)
{
	struct strpush *sp;

	INTOFF;
/*out2fmt_flush("*** calling pushstring: %s, %d\n", s, len);*/
	if (parsefile->strpush) {
		sp = ckmalloc(sizeof(struct strpush));
		sp->prev = parsefile->strpush;
		parsefile->strpush = sp;
	} else
		sp = parsefile->strpush = &(parsefile->basestrpush);
	sp->prevstring = parsenextc;
	sp->prevnleft = parsenleft;
	sp->prevlleft = parselleft;
	sp->ap = ap;
	if (ap)
		ap->flag |= ALIASINUSE;
	parsenextc = s;
	parsenleft = len;
	INTON;
}

static void
popstring(void)
{
	struct strpush *sp = parsefile->strpush;

	INTOFF;
	if (sp->ap) {
		if (parsenextc != sp->ap->val &&
		    (parsenextc[-1] == ' ' || parsenextc[-1] == '\t'))
			forcealias();
		sp->ap->flag &= ~ALIASINUSE;
	}
	parsenextc = sp->prevstring;
	parsenleft = sp->prevnleft;
	parselleft = sp->prevlleft;
/*out2fmt_flush("*** calling popstring: restoring to '%s'\n", parsenextc);*/
	parsefile->strpush = sp->prev;
	if (sp != &(parsefile->basestrpush))
		ckfree(sp);
	INTON;
}

/*
 * Set the input to take input from a file.  If push is set, push the
 * old input onto the stack first.
 * About verify:
 *   -1: Obey verifyflag
 *    0: Do not verify
 *    1: Do verify
 */

void
setinputfile(const char *fname, int push, int verify)
{
	int e;
	int fd;
	int fd2;
	int oflags = O_RDONLY | O_CLOEXEC;

	if (verify == 1 || (verify == -1 && verifyflag))
		oflags |= O_VERIFY;

	INTOFF;
	if ((fd = open(fname, oflags)) < 0) {
		e = errno;
		errorwithstatus(e == ENOENT || e == ENOTDIR ? 127 : 126,
		    "cannot open %s: %s", fname, strerror(e));
	}
	if (fd < 10) {
		fd2 = fcntl(fd, F_DUPFD_CLOEXEC, 10);
		close(fd);
		if (fd2 < 0)
			error("Out of file descriptors");
		fd = fd2;
	}
	setinputfd(fd, push);
	INTON;
}


/*
 * Like setinputfile, but takes an open file descriptor (which should have
 * its FD_CLOEXEC flag already set).  Call this with interrupts off.
 */

void
setinputfd(int fd, int push)
{
	if (push)
		pushfile();
	if (parsefile->fd > 0)
		close(parsefile->fd);
	parsefile->fd = fd;
	if (parsefile->buf == NULL) {
		parsefile->buf = ckmalloc(BUFSIZ + 1);
		parsefile->bufsize = BUFSIZ + 1;
	}
	parselleft = parsenleft = 0;
	plinno = 1;
}


/*
 * Like setinputfile, but takes input from a string.
 */

void
setinputstring(const char *string)
{
	INTOFF;
	pushfile();
	parsenextc = string;
	parselleft = parsenleft = strlen(string);
	plinno = 1;
	INTON;
}



/*
 * To handle the "." command, a stack of input files is used.  Pushfile
 * adds a new entry to the stack and popfile restores the previous level.
 */

static void
pushfile(void)
{
	struct parsefile *pf;

	pf = (struct parsefile *)ckmalloc(sizeof(struct parsefile));
	*pf = (struct parsefile){ .prev = parsefile, .fd = -1 };
	parsefile->nleft = parsenleft;
	parsefile->lleft = parselleft;
	parsefile->nextc = parsenextc;
	parsefile->linno = plinno;
	parsefile = pf;
}


void
popfile(void)
{
	struct parsefile *pf = parsefile;

	INTOFF;
	if (pf->fd >= 0)
		close(pf->fd);
	if (pf->buf)
		ckfree(pf->buf);
	while (pf->strpush)
		popstring();
	parsefile = pf->prev;
	ckfree(pf);
	parsenleft = parsefile->nleft;
	parselleft = parsefile->lleft;
	parsenextc = parsefile->nextc;
	plinno = parsefile->linno;
	INTON;
}


/*
 * Return current file (to go back to it later using popfilesupto()).
 */

struct parsefile *
getcurrentfile(void)
{
	return parsefile;
}


/*
 * Pop files until the given file is on top again. Useful for regular
 * builtins that read shell commands from files or strings.
 * If the given file is not an active file, an error is raised.
 */

void
popfilesupto(struct parsefile *file)
{
	while (parsefile != file && parsefile != &basepf)
		popfile();
	if (parsefile != file)
		error("popfilesupto() misused");
}

/*
 * Return to top level.
 */

void
popallfiles(void)
{
	while (parsefile != &basepf)
		popfile();
}



/*
 * Close the file(s) that the shell is reading commands from.  Called
 * after a fork is done.
 */

void
closescript(void)
{
	popallfiles();
	if (parsefile->fd > 0) {
		close(parsefile->fd);
		parsefile->fd = 0;
	}
}
