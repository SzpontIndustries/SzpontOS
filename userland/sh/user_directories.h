/* Private to cd.c. Keep the file format in sync with Szponter/UserDirectories.hpp. */
#ifndef SH_USER_DIRECTORIES_H
#define SH_USER_DIRECTORIES_H

#define USER_DIR_SIZE 256
#define USER_DIR_FILE_MAX 65536

static const struct {
	const char *key, *fallback;
} user_dirs[] = {
	{ "DESKTOP", "Desktop" }, { "DOCUMENTS", "Documents" },
	{ "DOWNLOAD", "Downloads" }, { "MUSIC", "Music" },
	{ "PICTURES", "Pictures" }, { "VIDEOS", "Videos" },
	{ "TEMPLATES", "Templates" }, { "PUBLICSHARE", "Public" }
};
#define USER_DIR_COUNT (sizeof(user_dirs) / sizeof(user_dirs[0]))

static char *
user_dir_trim(char *s)
{
	char *end;

	s += strspn(s, " \t\r");
	end = s + strlen(s);
	while (end > s && strchr(" \t\r", end[-1]))
		*--end = '\0';
	return s;
}

/* Decode data directly: no shell tokenization, substitution or evaluation. */
static int
user_dir_decode(char *path, char *s, const char *home, int defaults)
{
	int quoted = *s == '"';
	size_t n = 0;
	char *part, *rest;

	if (quoted)
		s++;
	else if (!defaults || !*s)
		return 0;
	if (!strncmp(s, "$HOME", 5) || !strncmp(s, "${HOME}", 7)) {
		s += s[1] == '{' ? 7 : 5;
		if (*s && *s != '/' && *s != '"')
			return 0;
		n = strlcpy(path, home, USER_DIR_SIZE);
	} else if (defaults && *s != '/') {
		n = strlcpy(path, home, USER_DIR_SIZE);
		if (n >= USER_DIR_SIZE - 1)
			return 0;
		path[n++] = '/';
	}
	while (*s && *s != '"') {
		unsigned char c = *s++;
		if (c < 32 || c == '$' || c == '`' || n >= USER_DIR_SIZE - 1)
			return 0;
		if (c == '\\' && *s && strchr("\\\"$`", *s))
			c = *s++;
		path[n++] = c;
	}
	if (quoted) {
		if (*s != '"')
			return 0;
		s = user_dir_trim(s + 1);
		if (*s && *s != '#')
			return 0;
	} else if (*s)
		return 0;
	if (!n || n >= USER_DIR_SIZE || path[0] != '/')
		return 0;
	path[n] = '\0';

	/* Collapse redundant separators and dots without following symlinks. */
	rest = path + 1;
	n = 0;
	while ((part = strsep(&rest, "/")) != NULL) {
		if (!strcmp(part, ".."))
			return 0;
		if (!*part || !strcmp(part, "."))
			continue;
		path[n++] = '/';
		size_t len = strlen(part);
		memmove(path + n, part, len);
		n += len;
	}
	path[n ? n : 1] = '\0';
	return 1;
}

/* Only a missing file permits fallback. Defer interrupts while holding fd. */
static int
user_dir_read(const char *file, char *text, int defaults)
{
	struct stat st;
	size_t used = 0;
	int fd, err = 0;

	INTOFF;
	fd = open(file, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
	if (fd < 0) {
		err = errno;
		INTON;
		if (err == ENOENT)
			return 0;
		error("%s: %s", file, strerror(err));
	}
	if (fstat(fd, &st) < 0)
		err = errno;
	else if (!S_ISREG(st.st_mode) || st.st_size < 0 || st.st_size > USER_DIR_FILE_MAX)
		err = EINVAL;
	else if (!defaults && st.st_uid != geteuid())
		err = EACCES;
	while (!err) {
		ssize_t nr = read(fd, text + used, USER_DIR_FILE_MAX + 1 - used);
		if (nr < 0 && errno == EINTR)
			continue;
		if (nr < 0)
			err = errno;
		else if (!nr)
			break;
		else if ((used += nr) > USER_DIR_FILE_MAX)
			err = EFBIG;
	}
	if (close(fd) && !err)
		err = errno;
	INTON;
	if (err)
		error("%s: %s", file, strerror(err));
	if (used != (size_t)st.st_size || memchr(text, 0, used))
		error("%s: invalid user directories file", file);
	text[used] = '\0';
	return 1;
}

static void
user_dir_load(char paths[][USER_DIR_SIZE], const char *home)
{
	const char *config = bltinlookup("XDG_CONFIG_HOME", 1);
	char file[USER_DIR_SIZE], *line, *key, *value;
	char *text = stalloc(USER_DIR_FILE_MAX + 1);
	int defaults = 0, found = 0, lineno = 0;
	size_t i;

	if (!config || *config != '/')
		config = NULL;
	if ((size_t)snprintf(file, sizeof(file), "%s%s/user-dirs.dirs",
	    config ? config : home, config ? "" : "/.config") >= sizeof(file))
		error("user directories configuration path too long");
	if (!user_dir_read(file, text, 0)) {
		defaults = 1;
		strcpy(file, "/etc/xdg/user-dirs.defaults");
		if (!user_dir_read(file, text, 1)) {
			for (i = 0; i < USER_DIR_COUNT; i++)
				if ((size_t)snprintf(paths[i], USER_DIR_SIZE, "%s/%s",
				    home, user_dirs[i].fallback) >= USER_DIR_SIZE)
					error("default user directory path too long");
			return;
		}
	}
	while ((line = strsep(&text, "\n")) != NULL) {
		lineno++;
		key = user_dir_trim(line);
		if (!*key || *key == '#')
			continue;
		value = strchr(key, '=');
		if (!value)
			error("%s:%d: expected assignment", file, lineno);
		*value++ = '\0';
		key = user_dir_trim(key);
		if (!defaults) {
			size_t len = strlen(key);
			if (len < 9 || strncmp(key, "XDG_", 4) || strcmp(key + len - 4, "_DIR"))
				continue;
			key[len - 4] = '\0';
			key += 4;
		}
		for (i = 0; i < USER_DIR_COUNT; i++) {
			if (strcmp(key, user_dirs[i].key))
				continue;
			if (!user_dir_decode(paths[i], user_dir_trim(value), home, defaults))
				error("%s:%d: invalid %s directory", file, lineno, key);
			found = 1;
			break;
		}
	}
	if (!found)
		error("%s: no user directories defined", file);
}

/* cd -X lists usable places; cd -X KEY returns an absolute cd operand. */
static const char *
user_directory(const char *key, int phys)
{
	const char *home = bltinlookup("HOME", 1);
	char (*paths)[USER_DIR_SIZE] = stalloc(USER_DIR_COUNT * USER_DIR_SIZE);
	char *base = stalloc(PATH_MAX), *target = stalloc(PATH_MAX);
	struct stat st;
	size_t i;

	if (!home || *home != '/')
		error("HOME must be an absolute path");
	if (!realpath(home, base))
		error("%s: %s", home, strerror(errno));
	memset(paths, 0, USER_DIR_COUNT * USER_DIR_SIZE);
	user_dir_load(paths, home);
	for (i = 0; i < USER_DIR_COUNT; i++) {
		char *path = paths[i];
		int err = 0;

		if (key && strcmp(key, user_dirs[i].key))
			continue;
		if (!*path) {
			if (key)
				error("%s: directory not configured", key);
			continue;
		}
		if (!realpath(path, target))
			err = errno;
		else if (!strcmp(target, "/") || !strcmp(target, base)) {
			if (key)
				error("%s: directory disabled", key);
			continue;
		} else if (strlen(target) >= USER_DIR_SIZE)
			err = ENAMETOOLONG;
		else if (stat(target, &st) < 0 || access(target, R_OK | X_OK) < 0)
			err = errno;
		else if (!S_ISDIR(st.st_mode))
			err = ENOTDIR;
		if (err) {
			if (key)
				error("%s: %s: %s", key, path, strerror(err));
			continue;
		}
		if (key)
			return phys ? target : path;
		out1fmt("%s\t%s\n", user_dirs[i].key, phys ? target : path);
	}
	if (key)
		error("%s: unknown user directory (list with cd -X)", key);
	return NULL;
}

#endif
