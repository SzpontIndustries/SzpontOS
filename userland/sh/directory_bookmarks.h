/* Private to cd.c. SZCDB001: little-endian u64 count followed by that
 * many fixed records. Strings are literal, NUL terminated and zero padded. */
#ifndef SH_DIRECTORY_BOOKMARKS_H
#define SH_DIRECTORY_BOOKMARKS_H

#define BOOKMARK_LIMIT 64
#define BOOKMARK_PATH_SIZE 256
#define BOOKMARK_FILE "bookmarks"
struct bookmark {
	char name[128], path[BOOKMARK_PATH_SIZE];
	unsigned long filesystem, inode, generation;
};
struct bookmark_list {
	char magic[8];
	unsigned long count;
	struct bookmark entries[BOOKMARK_LIMIT];
};
_Static_assert(sizeof(struct bookmark) == 408, "bookmark record layout");

static size_t
bookmark_bytes(const struct bookmark_list *list)
{
	return 16 + list->count * sizeof(struct bookmark);
}

static int
bookmark_text(const char *s, size_t capacity)
{
	if (!*s)
		return 0;
	for (size_t i = 0; i < capacity; i++) {
		unsigned char c = s[i];
		if (!c)
			return 1;
		if (c < 32 || c == 127)
			return 0;
	}
	return 0;
}

static int
bookmark_path(const char *path)
{
	if (*path != '/' || !bookmark_text(path, BOOKMARK_PATH_SIZE))
		return 0;
	if (!path[1])
		return 1;
	const char *leaf = strrchr(path, '/') + 1;
	return *leaf && strcmp(leaf, ".") && strcmp(leaf, "..") &&
	    !strstr(path, "//") && !strstr(path, "/./") && !strstr(path, "/../");
}

static struct bookmark *
bookmark_find(struct bookmark_list *list, const char *name)
{
	for (size_t i = 0; i < list->count; i++)
		if (!strcmp(list->entries[i].name, name))
			return &list->entries[i];
	return NULL;
}

static int
bookmark_valid(struct bookmark_list *list, size_t size)
{
	if (size < 16 || memcmp(list->magic, "SZCDB001", 8) ||
	    list->count > BOOKMARK_LIMIT || bookmark_bytes(list) != size)
		return 0;
	for (size_t i = 0; i < list->count; i++) {
		struct bookmark *b = &list->entries[i];
		if (!bookmark_text(b->name, sizeof(b->name)) || !bookmark_path(b->path) ||
		    !b->filesystem || !b->generation || bookmark_find(list, b->name) != b)
			return 0;
	}
	return 1;
}

/* Changes to directory contents do not invalidate its identity. When
 * entering, use the very descriptor whose generation we just checked. */
static const char *
bookmark_location(struct bookmark *b, const char *path, int enter)
{
	file_version_t v;
	struct stat st;
	const char *problem = NULL;
	int fd = open(path, O_RDONLY | O_DIRECTORY | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0)
		return errno == ENOTDIR ? "replaced" : "unavailable";
	if (fstat(fd, &st))
		problem = "unavailable";
	else if (!S_ISDIR(st.st_mode))
		problem = "replaced";
	else if (fversion(fd, &v) || !v.filesystem || !v.generation)
		problem = "unavailable";
	else if (b->filesystem && (b->filesystem != v.filesystem ||
	    b->inode != v.inode || b->generation != v.generation))
		problem = "replaced";
	else if (enter ? fchdir(fd) : access(path, X_OK))
		problem = "unavailable";
	else {
		b->filesystem = v.filesystem;
		b->inode = v.inode;
		b->generation = v.generation;
	}
	close(fd);
	return problem;
}

static int
bookmark_private(int fd, struct stat *st)
{
	return !fstat(fd, st) && S_ISREG(st->st_mode) && st->st_nlink == 1 &&
	    st->st_uid == geteuid() && !(st->st_mode & 077);
}

static const char *
bookmark_read(int dir, struct bookmark_list *list, file_version_t *version)
{
	struct stat st;
	file_version_t after;
	size_t used = 0;
	int fd = openat(dir, BOOKMARK_FILE, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0) {
		if (errno != ENOENT)
			return strerror(errno);
		memcpy(list->magic, "SZCDB001", 8);
		list->count = 0;
		return NULL;
	}
	int ok = !fversion(fd, version) && version->filesystem && version->generation &&
	    bookmark_private(fd, &st) && st.st_size >= 16 && (size_t)st.st_size <= sizeof(*list);
	while (ok && used < (size_t)st.st_size) {
		ssize_t n = read(fd, (char *)list + used, st.st_size - used);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			break;
		used += n;
	}
	ok = ok && used == (size_t)st.st_size && !fversion(fd, &after) &&
	    !memcmp(version, &after, sizeof(after));
	if (close(fd) || !ok || !bookmark_valid(list, used))
		return "unsafe, invalid or concurrently modified bookmark file";
	return NULL;
}

#include "bookmark_relocation.h"

static const char *
bookmark_write(int dir, const char *base, struct bookmark_list *list,
    const file_version_t *old, const struct bookmark_plan *plan)
{
	char tmp[256], target[256];
	file_version_t staged, parent;
	struct stat st;
	unsigned nonce;
	size_t used = 0, size = bookmark_bytes(list);
	if (getentropy(&nonce, sizeof(nonce)))
		return strerror(errno);
	snprintf(tmp, sizeof(tmp), "%s/.cd-%08x", base, nonce);
	snprintf(target, sizeof(target), "%s/" BOOKMARK_FILE, base);
	int fd = openat(dir, strrchr(tmp, '/') + 1,
	    O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (fd < 0)
		return strerror(errno);
	while (used < size) {
		ssize_t n = write(fd, (char *)list + used, size - used);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			break;
		used += n;
	}
	int ok = used == size && !fsync(fd) && bookmark_private(fd, &st) &&
	    (size_t)st.st_size == size;
	int known = !fversion(fd, &staged);
	if (close(fd))
		ok = 0;
	/* Compare and publish atomically. A NULL expected version requires
	 * absence, including when two shells create their first bookmark. */
	unsigned long epoch = szpont_tree_epoch();
	/* Staging changes the parent version. Bind publication to the new
	 * version and cover the final directory checks with the tree epoch. */
	int stale = plan && !bookmark_recheck(plan);
	if (!stale && ok && known && epoch && !fversion(dir, &parent) &&
	    !szpont_publish_sibling(tmp, target, &staged,
	    old->filesystem ? old : NULL, &parent, epoch))
		return fsync(dir) ? "saved, but directory sync failed" : NULL;
	if (known)
		szpont_publish_file(tmp, NULL, 0, &staged, NULL);
	if (stale)
		return "unresolved: directory changed; preview again";
	return ok ? "publish failed or bookmarks changed; check cd -B list and retry" :
	    "could not write bookmark file";
}

#endif
