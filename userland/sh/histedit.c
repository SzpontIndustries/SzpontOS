/*-
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright (c) 1993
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

#include <sys/param.h>
#include <sys/stat.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <paths.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
/*
 * Editline and history functions (and glue).
 */
#include "alias.h"
#include "exec.h"
#include "shell.h"
#include "parser.h"
#include "var.h"
#include "options.h"
#include "main.h"
#include "output.h"
#include "mystring.h"
#include "builtins.h"
#include "myhistedit.h"
#include "jobs.h"
#include "error.h"
#include "eval.h"
#include "memalloc.h"

#define MAXHISTLOOPS	4	/* max recursions through fc */
#define DEFEDITOR	"ed"	/* default editor *should* be $EDITOR */

static char *fc_replace(const char *, char *, char *);
static int not_fcnumber(const char *);
static int str_to_event(const char *, int);
static int fc_run(char *volatile *);

#ifndef NO_HISTORY
History *hist;	/* history cookie */
EditLine *el;	/* editline cookie */
int displayhist;
static FILE *el_in, *el_out;
static bool in_command_completion;

static int comparator(const void *, const void *, void *);
static char **sh_matches(const char *, int, int);
static const char *append_char_function(const char *);
static unsigned char sh_complete(EditLine *, int);

#endif

/* Run after startup files have selected HISTFILE. Recovery belongs to the
 * interactive shell even when it uses the native editor without libedit. */
static void
hist_update(int refresh)
{
	int saved = errno;
	if (!rootshell || !iflag)
		return;
	INTOFF;
	sh_history_sync(refresh);
#ifndef NO_HISTORY
	/* Mirror the committed snapshot for line editing, never as a delta. */
	if (refresh && hist) {
		HistEvent he;
		history(hist, &he, H_CLEAR);
		for (int i = 0; i < sh_history_count(); i++)
			history(hist, &he, H_ENTER, sh_history_entry(i));
	}
#endif
	INTON;
	errno = saved;
}

void
histload(void)
{
	hist_update(1);
}

void
histsave(void)
{
	hist_update(0);
}

#ifndef NO_HISTORY
/*
 * Set history and editing status.  Called whenever the status may
 * have changed (figures out what to do).
 */
void
histedit(void)
{

#define editing (Eflag || Vflag)

	if (iflag) {
		if (!hist) {
			/*
			 * turn history on
			 */
			INTOFF;
			hist = history_init();
			INTON;

			if (hist != NULL)
				sethistsize(histsizeval());
			else
				out2fmt_flush("sh: can't initialize history\n");
		}
		if (editing && !el && isatty(0)) { /* && isatty(2) ??? */
			/*
			 * turn editing on
			 */
			char *term;

			INTOFF;
			if (el_in == NULL)
				el_in = fdopen(0, "r");
			if (el_out == NULL)
				el_out = fdopen(2, "w");
			if (el_in == NULL || el_out == NULL)
				goto bad;
			term = lookupvar("TERM");
			if (term)
				setenv("TERM", term, 1);
			else
				unsetenv("TERM");
			el = el_init(arg0, el_in, el_out, el_out);
			if (el != NULL) {
				if (hist)
					el_set(el, EL_HIST, history, hist);
				el_set(el, EL_PROMPT_ESC, getprompt, '\001');
				el_set(el, EL_ADDFN, "sh-complete",
				    "Filename completion",
				    sh_complete);
			} else {
bad:
				out2fmt_flush("sh: can't initialize editing\n");
			}
			INTON;
		} else if (!editing && el) {
			INTOFF;
			el_end(el);
			el = NULL;
			INTON;
		}
		if (el) {
			if (Vflag)
				el_set(el, EL_EDITOR, "vi");
			else if (Eflag) {
				el_set(el, EL_EDITOR, "emacs");
			}
			el_set(el, EL_BIND, "^I", "sh-complete", NULL);
			el_source(el, NULL);
		}
	} else {
		INTOFF;
		if (el) {	/* no editing if not interactive */
			el_end(el);
			el = NULL;
		}
		if (hist) {
			history_end(hist);
			hist = NULL;
		}
		INTON;
	}
}


void
sethistsize(const char *hs)
{
	int histsize;
	HistEvent he;

	if (hist != NULL) {
		if (hs == NULL || !is_number(hs))
			histsize = 128;
		else
			histsize = atoi(hs);
		history(hist, &he, H_SETSIZE, histsize);
		history(hist, &he, H_SETUNIQUE, 0);
	}
}

void
setterm(const char *term)
{
	if (rootshell && el != NULL && term != NULL)
		el_set(el, EL_TERMINAL, term);
}
#endif

#define EDIT_TEMPLATE _PATH_TMP "_shXXXXXX"

static FILE *
editor_file(char *path)
{
	int fd = mkstemp(path);
	if (fd < 0)
		return NULL;
	FILE *fp = fdopen(fd, "w");
	if (!fp) {
		close(fd);
		unlink(path);
	}
	return fp;
}

/* Editors can replace the inode on save. Reopen only a regular file and
 * require a complete read, allowing one final newline supplied by the editor. */
static int
editor_read(const char *path, char *text)
{
	struct stat st;
	int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
	if (fd < 0)
		return -1;
	int len = 0;
	if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode) || st.st_uid != geteuid() ||
	    st.st_size < 0 || st.st_size > SH_INPUT_LIMIT + 1)
		goto fail;
	for (;;) {
		ssize_t n = read(fd, text + len, SH_INPUT_LIMIT + 2 - len);
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0 || n > st.st_size - len)
			goto fail;
		if (!n)
			break;
		len += n;
	}
	if (close(fd) < 0 || len != st.st_size || memchr(text, 0, len))
		return -1;
	if (len && text[len - 1] == '\n')
		len--;
	text[len] = 0;
	return len <= SH_INPUT_LIMIT ? len : -1;
fail:
	close(fd);
	return -1;
}

int
sh_edit_command(const char *line, char text[SH_INPUT_LIMIT + 2])
{
	char path[] = EDIT_TEMPLATE;
	const char *editor = lookupvar("VISUAL");
	if (!editor || !*editor)
		editor = lookupvar("EDITOR");
	if (!editor || !*editor)
		editor = lookupvar("FCEDIT");
	if (!editor || !*editor || !strcmp(editor, "-"))
		editor = "/usr/bin/nano";
	FILE *fp = editor_file(path);
	if (!fp)
		return -1;
	int failed = fputs(line, fp) == EOF || fputc('\n', fp) == EOF;
	int len = -1;
	if (!fclose(fp) && !failed && !int_pending() && runeditorjob(editor, path) == 0)
		len = editor_read(path, text);
	if (unlink(path) < 0)
		return -1;
	return len;
}

int
histcmd(int argc __unused, char **argv __unused)
{
	static int active;
	struct jmploc loc, *previous = handler;
	char *volatile editfile = NULL;

	if (sh_history_previous_count() < 1)
		error("no previous history entry");
	if (active >= MAXHISTLOOPS)
		error("called recursively too many times");
	if (setjmp(loc.loc)) {
		if (editfile)
			unlink(editfile);
		active--;
		handler = previous;
		longjmp(handler->loc, 1);
	}
	active++;
	handler = &loc;
	int result = fc_run(&editfile);
	handler = previous;
	active--;
	return result;
}

static int
fc_run(char *volatile *cleanup)
{
	const char *editor = NULL;
	int lflg = 0, nflg = 0, rflg = 0, sflg = 0;
	int i, retval = 0;
	const char *firststr, *laststr;
	int first, last, direction;
	char *pat = NULL, *repl = NULL;
	char *editfile = NULL;
	FILE *efp = NULL;

	while (not_fcnumber(*argptr))
		do {
			switch (nextopt("e:lnrs")) {
			case 'e':
				editor = shoptarg;
				break;
			case 'l':
				lflg = 1;
				break;
			case 'n':
				nflg = 1;
				break;
			case 'r':
				rflg = 1;
				break;
			case 's':
				sflg = 1;
				break;
			case '\0':
				goto operands;
			}
		} while (nextopt_optptr != NULL);
operands:
	/*
	 * If executing...
	 */
	if (lflg == 0 || editor || sflg) {
		lflg = 0;	/* ignore */
		if (sflg)
			editor = NULL;
		/*
		 * Set editor.
		 */
		if (sflg == 0) {
			if (editor == NULL &&
			    (editor = bltinlookup("FCEDIT", 1)) == NULL &&
			    (editor = bltinlookup("EDITOR", 1)) == NULL)
				editor = DEFEDITOR;
			if (editor[0] == '-' && editor[1] == '\0') {
				sflg = 1;	/* no edit */
				editor = NULL;
			}
		}
	}

	/*
	 * If executing, parse [old=new] now
	 */
	if (lflg == 0 && *argptr != NULL &&
	     ((repl = strchr(*argptr, '=')) != NULL)) {
		pat = *argptr;
		*repl++ = '\0';
		argptr++;
	}
	/*
	 * determine [first] and [last]
	 */
	if (*argptr == NULL) {
		firststr = lflg ? "-16" : "-1";
		laststr = "-1";
	} else if (argptr[1] == NULL) {
		firststr = argptr[0];
		laststr = lflg ? "-1" : argptr[0];
	} else if (argptr[2] == NULL) {
		firststr = argptr[0];
		laststr = argptr[1];
	} else
		error("too many arguments");
	/*
	 * Turn into event numbers.
	 */
	first = str_to_event(firststr, 0);
	last = str_to_event(laststr, 1);

	if (rflg) {
		i = last;
		last = first;
		first = i;
	}
	direction = first < last ? 1 : -1;
	/* Snapshot before replay: even a single command can evict entries. */
	int count = abs(last - first) + 1;
	char **selected = stalloc(count * sizeof(*selected));
	for (i = 0; i < count; i++) {
		const char *s = sh_history_entry(first + i * direction);
		selected[i] = pat ? fc_replace(s, pat, repl) : stsavestr(s);
	}

	/*
	 * If editing, grab a temp file.
	 */
	if (editor) {
		INTOFF;		/* easier */
		editfile = stsavestr(EDIT_TEMPLATE);
		if ((efp = editor_file(editfile)) == NULL)
			error("can't create temporary file %s", editfile);
		*cleanup = editfile;
	}

	for (i = 0; i < count; i++) {
		const char *s = selected[i];
		if (lflg) {
			if (!nflg)
				out1fmt("%5d ", first + i * direction + 1);
			out1str(s);
			out1c('\n');
		} else {
			if (sflg) {
				out2fmt_flush("%s\n", s);
				histsave();
				sh_history_add(s);
				evalstring(s, 0);
				retval = exitstatus;
			} else if (fputs(s, efp) == EOF || fputc('\n', efp) == EOF)
				retval = 1;
		}
	}
	if (editor) {
		char *editcmd;

		if (fclose(efp) || retval)
			error("cannot write editor file");
		INTON;
		editcmd = stalloc(strlen(editor) + strlen(editfile) + 2);
		sprintf(editcmd, "%s %s", editor, editfile);
		evalstring(editcmd, 0);	/* XXX - should use no JC command */
		if (exitstatus)
			error("editor failed");
		char *text = stalloc(SH_INPUT_LIMIT + 2);
		INTOFF;
		if (editor_read(editfile, text) < 0)
			error("invalid editor file");
		unlink(editfile);
		*cleanup = NULL;
		INTON;
		histsave();
		sh_history_add(text);
		evalstring(text, 0);
		retval = exitstatus;
	}

	return retval;
}

static char *
fc_replace(const char *s, char *p, char *r)
{
	char *dest;
	int plen = strlen(p);

	STARTSTACKSTR(dest);
	while (*s) {
		if (*s == *p && strncmp(s, p, plen) == 0) {
			STPUTS(r, dest);
			s += plen;
			*p = '\0';	/* so no more matches */
		} else
			STPUTC(*s++, dest);
	}
	STPUTC('\0', dest);
	dest = grabstackstr(dest);

	return (dest);
}

static int
not_fcnumber(const char *s)
{
	if (s == NULL)
		return (0);
	if (*s == '-')
		s++;
	return (!is_number(s));
}

static int
str_to_event(const char *str, int last)
{
	int newest = sh_history_previous_count() - 1;
	const char *s = str + (*str == '-' || *str == '+');
	if (is_number(s)) {
		long number = strtol(s, NULL, 10);
		if (number == 0)
			error("invalid history number: %s", str);
		if (*str == '-')
			return number > newest + 1 ? 0 : newest + 1 - number;
		if (number < 1 || number > newest + 1)
			return last ? newest : 0;
		return number - 1;
	}
	for (int i = newest; i >= 0; i--)
		if (!strncmp(sh_history_entry(i), str, strlen(str)))
			return i;
	error("history pattern not found: %s", str);
}

#ifndef NO_HISTORY
int
bindcmd(int argc, char **argv)
{
	int ret;
	FILE *old;
	FILE *out;

	if (el == NULL)
		error("line editing is disabled");

	INTOFF;

	out = out1fp();
	if (out == NULL)
		error("Out of space");

	el_get(el, EL_GETFP, 1, &old);
	el_set(el, EL_SETFP, 1, out);

	ret = el_parse(el, argc, __DECONST(const char **, argv));

	el_set(el, EL_SETFP, 1, old);

	fclose(out);

	if (argc > 1 && argv[1][0] == '-' &&
	    memchr("ve", argv[1][1], 2) != NULL) {
		Vflag = argv[1][1] == 'v';
		Eflag = !Vflag;
		histedit();
	}

	INTON;

	return ret;
}

/*
 * Comparator function for qsort(). The use of curpos here is to skip
 * characters that we already know to compare equal (common prefix).
 */
static int
comparator(const void *a, const void *b, void *thunk)
{
	size_t curpos = (intptr_t)thunk;

	return (strcmp(*(char *const *)a + curpos,
		*(char *const *)b + curpos));
}

static char
**add_match(char **matches, size_t i, size_t *size, char *match_copy)
{
	if (match_copy == NULL)
		return (NULL);
	matches[i] = match_copy;
	if (i >= *size - 1) {
		*size *= 2;
		matches = reallocarray(matches, *size, sizeof(matches[0]));
	}

	return (matches);
}

/*
 * This function is passed to libedit's fn_complete2(). The library will use
 * it instead of its standard function that finds matching files in current
 * directory. If we're at the start of the line, we want to look for
 * available commands from all paths in $PATH.
 */
static char
**sh_matches(const char *text, int start, int end)
{
	char *free_path = NULL, *path;
	const char *dirname;
	char **matches = NULL, **rmatches;
	size_t i = 0, size = 16, uniq;
	size_t curpos = end - start, lcstring = -1;
	struct cmdentry e;

	in_command_completion = false;
	if (start > 0 || memchr("/.~", text[0], 3) != NULL)
		return (NULL);
	in_command_completion = true;
	if ((free_path = path = strdup(pathval())) == NULL)
		goto out;
	if ((matches = malloc(size * sizeof(matches[0]))) == NULL)
		goto out;
	while ((dirname = strsep(&path, ":")) != NULL) {
		struct dirent *entry;
		DIR *dir;
		int dfd;

		dir = opendir(dirname[0] == '\0' ? "." : dirname);
		if (dir == NULL)
			continue;
		if ((dfd = dirfd(dir)) == -1) {
			closedir(dir);
			continue;
		}
		while ((entry = readdir(dir)) != NULL) {
			struct stat statb;

			if (strncmp(entry->d_name, text, curpos) != 0)
				continue;
			if (entry->d_type == DT_UNKNOWN || entry->d_type == DT_LNK) {
				if (fstatat(dfd, entry->d_name, &statb, 0) == -1)
					continue;
				if (!S_ISREG(statb.st_mode))
					continue;
			} else if (entry->d_type != DT_REG)
				continue;
			rmatches = add_match(matches, ++i, &size,
				strdup(entry->d_name));
			if (rmatches == NULL) {
				closedir(dir);
				goto out;
			}
			matches = rmatches;
		}
		closedir(dir);
	}
	for (const unsigned char *bp = builtincmd; *bp != 0; bp += 2 + bp[0]) {
		if (curpos > bp[0] || memcmp(bp + 2, text, curpos) != 0)
			continue;
		rmatches = add_match(matches, ++i, &size, strndup(bp + 2, bp[0]));
		if (rmatches == NULL)
			goto out;
		matches = rmatches;
	}
	for (const struct alias *ap = NULL; (ap = iteralias(ap)) != NULL;) {
		if (strncmp(ap->name, text, curpos) != 0)
			continue;
		rmatches = add_match(matches, ++i, &size, strdup(ap->name));
		if (rmatches == NULL)
			goto out;
		matches = rmatches;
	}
	for (const void *a = NULL; (a = itercmd(a, &e)) != NULL;) {
		if (e.cmdtype != CMDFUNCTION)
			continue;
		if (strncmp(e.cmdname, text, curpos) != 0)
			continue;
		rmatches = add_match(matches, ++i, &size, strdup(e.cmdname));
		if (rmatches == NULL)
			goto out;
		matches = rmatches;
	}
out:
	free(free_path);
	if (i == 0) {
		free(matches);
		return (NULL);
	}
	uniq = 1;
	if (i > 1) {
		qsort_s(matches + 1, i, sizeof(matches[0]), comparator,
			(void *)(intptr_t)curpos);
		for (size_t k = 2; k <= i; k++) {
			const char *l = matches[uniq] + curpos;
			const char *r = matches[k] + curpos;
			size_t common = 0;

			while (*l != '\0' && *r != '\0' && *l == *r)
				(void)l++, r++, common++;
			if (common < lcstring)
				lcstring = common;
			if (*l == *r)
				free(matches[k]);
			else
				matches[++uniq] = matches[k];
		}
	}
	matches[uniq + 1] = NULL;
	/*
	 * matches[0] is special: it's not a real matching file name but
	 * a common prefix for all matching names. It can't be null, unlike
	 * any other element of the array. When strings matches[0] and
	 * matches[1] compare equal and matches[2] is null that means to
	 * libedit that there is only a single match. It will then replace
	 * user input with possibly escaped string in matches[0] which is the
	 * reason to copy the full name of the only match.
	 */
	if (uniq == 1)
		matches[0] = strdup(matches[1]);
	else if (lcstring != (size_t)-1)
		matches[0] = strndup(matches[1], curpos + lcstring);
	else
		matches[0] = strdup(text);
	if (matches[0] == NULL) {
		for (size_t k = 1; k <= uniq; k++)
			free(matches[k]);
		free(matches);
		return (NULL);
	}
	return (matches);
}

/*
 * If we don't specify this function as app_func in the call to fn_complete2,
 * libedit will use the default one, which adds a " " to plain files and
 * a "/" to directories regardless of whether it's a command name or a plain
 * path (relative or absolute). We never want to add "/" to commands.
 *
 * For example, after I did "mkdir rmdir", "rmdi" would be autocompleted to
 * "rmdir/" instead of "rmdir ".
 */
static const char *
append_char_function(const char *name)
{
	struct stat stbuf;
	char *expname = name[0] == '~' ? fn_tilde_expand(name) : NULL;
	const char *rs;

	if (!in_command_completion &&
	    stat(expname ? expname : name, &stbuf) == 0 &&
	    S_ISDIR(stbuf.st_mode))
		rs = "/";
	else
		rs = " ";
	free(expname);
	return (rs);
}

/*
 * This is passed to el_set(el, EL_ADDFN, ...) so that it's possible to
 * bind a key (tab by default) to execute the function.
 */
unsigned char
sh_complete(EditLine *sel, int ch __unused)
{
	return (unsigned char)fn_complete2(sel, NULL, sh_matches,
		L" \t\n\"\\'`@$><=;|&{(", NULL, append_char_function,
		(size_t)100, NULL, &((int) {0}), NULL, NULL, FN_QUOTE_MATCH);
}

#else
int
bindcmd(int argc, char **argv)
{
	return sh_bind(argc, argv);
}
#endif
