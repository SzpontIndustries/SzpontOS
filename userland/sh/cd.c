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

#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <limits.h>

/*
 * The cd and pwd commands.
 */

#include "shell.h"
#include "var.h"
#include "nodes.h"	/* for jobs.h */
#include "jobs.h"
#include "options.h"
#include "output.h"
#include "memalloc.h"
#include "error.h"
#include "exec.h"
#include "redir.h"
#include "mystring.h"
#include "show.h"
#include "cd.h"
#include "builtins.h"
#include "user_directories.h"
#include "directory_bookmarks.h"

static int cdlogical(char *);
static int cdphysical(char *, struct bookmark *, int);
static int docd(char *, int, int, struct bookmark *);
static char *getcomponent(char **);
static char *findcwd(char *);
static void updatepwd(char *);
static char *getpwd(void);
static char *getpwd2(void);

static char *curdir = NULL;	/* current working directory */

enum bookmark_action { BM_LIST, BM_GO, BM_SAVE, BM_REBIND, BM_RENAME, BM_REMOVE,
    BM_PREVIEW, BM_APPLY };

static const char *
bookmark_edit(struct bookmark_list *list, enum bookmark_action action,
    const char *name, const char *newname, const char *cwd)
{
	struct bookmark *b = bookmark_find(list, name);
	if (action == BM_SAVE) {
		if (b)
			return "bookmark exists; use cd -B rebind NAME to replace it";
		if (list->count == BOOKMARK_LIMIT)
			return "bookmark limit reached";
		b = &list->entries[list->count++];
	} else if (!b)
		return "unknown bookmark";
	if (action == BM_REMOVE) {
		struct bookmark *last = &list->entries[--list->count];
		memmove(b, b + 1, (last - b) * sizeof(*b));
	} else if (action == BM_RENAME) {
		if (bookmark_find(list, newname))
			return "bookmark name already taken";
		memset(b->name, 0, sizeof(b->name));
		strcpy(b->name, newname);
	} else {
		memset(b, 0, sizeof(*b));
		strcpy(b->name, name);
		strcpy(b->path, cwd);
		if (bookmark_location(b, ".", 0) || bookmark_location(b, cwd, 0))
			return "cannot verify current directory; retry with -P";
	}
	return NULL;
}

static int
bookmark_cmd(char **args, int phys, int getcwderr)
{
	const char *op = *args ? *args++ : "list";
	const char *name = NULL, *newname = NULL;
	const char *config = bltinlookup("XDG_CONFIG_HOME", 1);
	const char *cwd = NULL, *problem = NULL;
	struct bookmark_list *list = stalloc(sizeof(*list));
	file_version_t old = {0};
	struct stat st;
	char root[256], base[256];
	enum bookmark_action action;
	int dir = -1, rc, copies = 0;

	if (!strcmp(op, "list")) action = BM_LIST;
	else if (!strcmp(op, "go")) action = BM_GO;
	else if (!strcmp(op, "save")) action = BM_SAVE;
	else if (!strcmp(op, "rebind")) action = BM_REBIND;
	else if (!strcmp(op, "rename")) action = BM_RENAME;
	else if (!strcmp(op, "remove")) action = BM_REMOVE;
	else if (!strcmp(op, "preview")) action = BM_PREVIEW;
	else if (!strcmp(op, "apply")) action = BM_APPLY;
	else goto usage;
	if (action == BM_APPLY) {
		if (*args && !strcmp(*args, "--accept-copies")) {
			copies = 1;
			args++;
		}
		if (*args && !strcmp(*args, "--"))
			args++;
	} else {
		name = *args ? *args++ : NULL;
		newname = *args ? *args++ : NULL;
		if (action == BM_PREVIEW)
			pending_move.pid = 0;
		if (*args || (name != NULL) != (action != BM_LIST) ||
		    (newname != NULL) != (action == BM_RENAME || action == BM_PREVIEW))
			goto usage;
		if (action == BM_PREVIEW) {
			if (!bookmark_path(name) || !bookmark_path(newname) || !strcmp(name, newname))
				error("expected two distinct, normalized absolute directory paths");
		} else if ((name && !bookmark_text(name, sizeof(list->entries[0].name))) ||
		    (newname && !bookmark_text(newname, sizeof(list->entries[0].name))))
			error("invalid bookmark name (1-127 bytes, no control characters)");
	}
	if (action == BM_SAVE || action == BM_REBIND) {
		cwd = phys ? getpwd2() : getpwd();
		if (!cwd || !bookmark_path(cwd))
			error("invalid or too long working directory");
	}
	if (config && *config == '/')
		rc = snprintf(root, sizeof(root), "%s", config);
	else {
		const char *home = bltinlookup("HOME", 1);
		if (!home || *home != '/')
			error("HOME must be an absolute path");
		rc = snprintf(root, sizeof(root), "%s/.config", home);
	}
	if ((size_t)rc >= sizeof(root) || (size_t)snprintf(base, sizeof(base),
	    "%s/szpont-sh-%u", root, (unsigned)geteuid()) > sizeof(base) - sizeof("/.cd-12345678"))
		error("bookmark configuration path too long");

	/* No shell allocation, output or nonlocal error while holding descriptors. */
	INTOFF;
	if (action == BM_SAVE && ((mkdir(root, 0700) && errno != EEXIST) ||
	    (mkdir(base, 0700) && errno != EEXIST)))
		problem = strerror(errno);
	else if ((dir = open(base, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)) < 0) {
		if (errno != ENOENT || action == BM_SAVE)
			problem = strerror(errno);
		else if (action != BM_LIST)
			problem = "unknown bookmark";
		else
			list->count = 0;
	} else if (fstat(dir, &st) || !S_ISDIR(st.st_mode) || st.st_uid != geteuid() ||
	    (st.st_mode & 077))
		problem = "unsafe bookmark directory";
	else {
		problem = bookmark_read(dir, list, &old);
		if (!problem && action == BM_PREVIEW)
			problem = bookmark_preview(dir, base, list, &old, name, newname);
		else if (!problem && action != BM_LIST && action != BM_GO) {
			if (action == BM_APPLY)
				problem = bookmark_apply(dir, base, list, &old, args, copies);
			else
				problem = bookmark_edit(list, action, name, newname, cwd);
			if (!problem)
				problem = bookmark_write(dir, base, list, &old,
				    action == BM_APPLY ? &pending_move : NULL);
			if (!problem)
				pending_move.pid = 0;
		}
	}
	if (dir >= 0)
		close(dir);
	INTON;
	if (problem)
		error("%s: %s", base, problem);
	if (action == BM_PREVIEW || action == BM_APPLY)
		bookmark_report(action == BM_APPLY);
	else if (action == BM_LIST) {
		for (size_t i = 0; i < list->count; i++) {
			struct bookmark *b = &list->entries[i];
			INTOFF;
			problem = bookmark_location(b, b->path, 0);
			INTON;
			out1fmt("%s\t%s\t%s\n", b->name, problem ? problem : "ready", b->path);
		}
	} else if (action == BM_GO) {
		struct bookmark *b = bookmark_find(list, name);
		if (!b)
			error("%s: unknown bookmark (list with cd -B)", name);
		rc = docd(b->path, 0, phys, b);
		return getcwderr ? rc : 0;
	}
	return 0;
usage:
	error("usage: cd [-LP] -B [list | save NAME | go NAME | rename NAME NEW | remove NAME | rebind NAME | preview OLD NEW | apply [--accept-copies] [--] [NAME ...]]");
}

int
cdcmd(int argc __unused, char **argv __unused)
{
	const char *dest;
	const char *path;
	char *p;
	struct stat statb;
	int ch, phys, print = 0, getcwderr = 0;
	int rc, xdg = 0, bookmarks = 0;
	int errno1 = ENOENT;

	phys = Pflag;
	while ((ch = nextopt("eLPXB")) != '\0') {
		switch (ch) {
		case 'e':
			getcwderr = 1;
			break;
		case 'L':
			phys = 0;
			break;
		case 'P':
			phys = 1;
			break;
		case 'X':
			xdg = 1;
			break;
		case 'B':
			bookmarks = 1;
			break;
		}
	}

	if (bookmarks && xdg)
		error("-B and -X are mutually exclusive");
	if (bookmarks)
		return bookmark_cmd(argptr, phys, getcwderr);
	if (*argptr != NULL && argptr[1] != NULL)
		error("too many arguments");

	dest = *argptr;
	if (xdg) {
		dest = user_directory(dest, phys);
		if (dest == NULL)
			return 0;
	} else if (dest == NULL && (dest = bltinlookup("HOME", 1)) == NULL)
		error("HOME not set");
	if (dest[0] == '-' && dest[1] == '\0') {
		dest = bltinlookup("OLDPWD", 1);
		if (dest == NULL)
			error("OLDPWD not set");
		print = 1;
	}
	if (dest[0] == '/' ||
	    (dest[0] == '.' && (dest[1] == '/' || dest[1] == '\0')) ||
	    (dest[0] == '.' && dest[1] == '.' && (dest[2] == '/' || dest[2] == '\0')) ||
	    (path = bltinlookup("CDPATH", 1)) == NULL)
		path = "";
	while ((p = padvance(&path, NULL, dest)) != NULL) {
		if (stat(p, &statb) < 0) {
			if (errno != ENOENT)
				errno1 = errno;
		} else if (!S_ISDIR(statb.st_mode))
			errno1 = ENOTDIR;
		else {
			if (!print) {
				/*
				 * XXX - rethink
				 */
				if (p[0] == '.' && p[1] == '/' && p[2] != '\0')
					print = strcmp(p + 2, dest);
				else
					print = strcmp(p, dest);
			}
			rc = docd(p, print, phys, NULL);
			if (rc >= 0)
				return getcwderr ? rc : 0;
			if (errno != ENOENT)
				errno1 = errno;
		}
	}
	error("%s: %s", dest, strerror(errno1));
	/*NOTREACHED*/
	return 0;
}


/*
 * Actually change the directory.  In an interactive shell, print the
 * directory name if "print" is nonzero.
 */
static int
docd(char *dest, int print, int phys, struct bookmark *bookmark)
{
	int rc;

	TRACE(("docd(\"%s\", %d, %d) called\n", dest, print, phys));

	/* If logical cd fails, fall back to physical. */
	if ((bookmark || phys || (rc = cdlogical(dest)) < 0) &&
	    (rc = cdphysical(dest, bookmark, phys)) < 0)
		return (-1);

	if (print && iflag && curdir) {
		out1fmt("%s\n", curdir);
		/*
		 * Ignore write errors to preserve the invariant that the
		 * current directory is changed iff the exit status is 0
		 * (or 1 if -e was given and the full pathname could not be
		 * determined).
		 */
		flushout(out1);
		outclearerror(out1);
	}

	return (rc);
}

static int
cdlogical(char *dest)
{
	char *p;
	char *q;
	char *component;
	char *path;
	struct stat statb;
	int first;
	int badstat;

	/*
	 *  Check each component of the path. If we find a symlink or
	 *  something we can't stat, clear curdir to force a getcwd()
	 *  next time we get the value of the current directory.
	 */
	badstat = 0;
	path = stsavestr(dest);
	STARTSTACKSTR(p);
	if (*dest == '/') {
		STPUTC('/', p);
		path++;
	}
	first = 1;
	while ((q = getcomponent(&path)) != NULL) {
		if (q[0] == '\0' || (q[0] == '.' && q[1] == '\0'))
			continue;
		if (! first)
			STPUTC('/', p);
		first = 0;
		component = q;
		STPUTS(q, p);
		if (equal(component, ".."))
			continue;
		STACKSTRNUL(p);
		if (lstat(stackblock(), &statb) < 0) {
			badstat = 1;
			break;
		}
	}

	INTOFF;
	if ((p = findcwd(badstat ? NULL : dest)) == NULL || chdir(p) < 0) {
		INTON;
		return (-1);
	}
	updatepwd(p);
	INTON;
	return (0);
}

static int
cdphysical(char *dest, struct bookmark *bookmark, int phys)
{
	char *p;
	int rc = 0;

	INTOFF;
	if (bookmark) {
		const char *problem = bookmark_location(bookmark, dest, 1);
		if (problem) {
			INTON;
			error("%s: %s: %s; use cd -B rebind NAME in the new directory",
			    bookmark->name, dest, problem);
		}
	} else if (chdir(dest) < 0) {
		INTON;
		return (-1);
	}
	p = bookmark && !phys ? dest : findcwd(NULL);
	if (p == NULL) {
		warning("warning: failed to get name of current directory");
		rc = 1;
	}
	updatepwd(p);
	INTON;
	return (rc);
}

/*
 * Get the next component of the path name pointed to by *path.
 * This routine overwrites *path and the string pointed to by it.
 */
static char *
getcomponent(char **path)
{
	char *p;
	char *start;

	if ((p = *path) == NULL)
		return NULL;
	start = *path;
	while (*p != '/' && *p != '\0')
		p++;
	if (*p == '\0') {
		*path = NULL;
	} else {
		*p++ = '\0';
		*path = p;
	}
	return start;
}


static char *
findcwd(char *dir)
{
	char *new;
	char *p;
	char *path;

	/*
	 * If our argument is NULL, we don't know the current directory
	 * any more because we traversed a symbolic link or something
	 * we couldn't stat().
	 */
	if (dir == NULL || curdir == NULL)
		return getpwd2();
	path = stsavestr(dir);
	STARTSTACKSTR(new);
	if (*dir != '/') {
		STPUTS(curdir, new);
		if (STTOPC(new) == '/')
			STUNPUTC(new);
	}
	while ((p = getcomponent(&path)) != NULL) {
		if (equal(p, "..")) {
			while (new > stackblock() && (STUNPUTC(new), *new) != '/');
		} else if (*p != '\0' && ! equal(p, ".")) {
			STPUTC('/', new);
			STPUTS(p, new);
		}
	}
	if (new == stackblock())
		STPUTC('/', new);
	STACKSTRNUL(new);
	return stackblock();
}

/*
 * Update curdir (the name of the current directory) in response to a
 * cd command.  We also call hashcd to let the routines in exec.c know
 * that the current directory has changed.
 */
static void
updatepwd(char *dir)
{
	char *prevdir;

	hashcd();				/* update command hash table */

	setvar("PWD", dir, VEXPORT);
	setvar("OLDPWD", curdir, VEXPORT);
	prevdir = curdir;
	curdir = dir ? savestr(dir) : NULL;
	ckfree(prevdir);
}

int
pwdcmd(int argc __unused, char **argv __unused)
{
	char *p;
	int ch, phys;

	phys = Pflag;
	while ((ch = nextopt("LP")) != '\0') {
		switch (ch) {
		case 'L':
			phys = 0;
			break;
		case 'P':
			phys = 1;
			break;
		}
	}

	if (*argptr != NULL)
		error("too many arguments");

	if (!phys && getpwd()) {
		out1str(curdir);
		out1c('\n');
	} else {
		if ((p = getpwd2()) == NULL)
			error(".: %s", strerror(errno));
		out1str(p);
		out1c('\n');
	}

	return 0;
}

/*
 * Get the current directory and cache the result in curdir.
 */
static char *
getpwd(void)
{
	char *p;

	if (curdir)
		return curdir;

	p = getpwd2();
	if (p != NULL) {
		INTOFF;
		curdir = savestr(p);
		INTON;
	}

	return curdir;
}

#define MAXPWD 256

/*
 * Return the current directory.
 */
static char *
getpwd2(void)
{
	char *pwd;
	int i;

	for (i = MAXPWD;; i *= 2) {
		pwd = stalloc(i);
		if (getcwd(pwd, i) != NULL)
			return pwd;
		stunalloc(pwd);
		if (errno != ERANGE)
			break;
	}

	return NULL;
}

/*
 * Initialize PWD in a new shell.
 * If the shell is interactive, we need to warn if this fails.
 */
void
pwd_init(int warn)
{
	char *pwd;
	struct stat stdot, stpwd;

	pwd = lookupvar("PWD");
	if (pwd && *pwd == '/' && stat(".", &stdot) != -1 &&
	    stat(pwd, &stpwd) != -1 &&
	    stdot.st_dev == stpwd.st_dev &&
	    stdot.st_ino == stpwd.st_ino) {
		if (curdir)
			ckfree(curdir);
		curdir = savestr(pwd);
	}
	if (getpwd() == NULL && warn)
		out2fmt_flush("sh: cannot determine working directory\n");
	setvar("PWD", curdir, VEXPORT);
}
