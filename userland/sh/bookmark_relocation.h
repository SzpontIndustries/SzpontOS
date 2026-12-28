/* Private to directory_bookmarks.h. A preview is local to this shell and
 * never becomes part of the persistent bookmark format. */
#ifndef SH_BOOKMARK_RELOCATION_H
#define SH_BOOKMARK_RELOCATION_H

enum move_state {
	MOVE_SKIP, MOVE_SAME, MOVE_COPY, MOVE_MISSING, MOVE_UNAVAILABLE,
	MOVE_CONFLICT, MOVE_TOO_LONG
};

struct bookmark_move {
	struct bookmark target;
	enum move_state state;
	int absent, selected;
};

struct bookmark_plan {
	pid_t pid;
	uid_t uid;
	char base[256];
	file_version_t parent, file;
	struct bookmark_list original;
	struct bookmark_move moves[BOOKMARK_LIMIT];
};

static struct bookmark_plan pending_move;

/* A missing source is normal after a move. Do not treat a dangling link
 * as absence, or allow a link in the mapped suffix to escape the tree. */
static enum move_state
bookmark_probe(struct bookmark *b)
{
	char path[BOOKMARK_PATH_SIZE];
	struct stat st;
	strcpy(path, b->path);
	for (char *p = path + 1; ; p++) {
		if (*p && *p != '/')
			continue;
		int last = !*p;
		*p = '\0';
		if (lstat(path, &st))
			return errno == ENOENT ? MOVE_MISSING : MOVE_UNAVAILABLE;
		if (!S_ISDIR(st.st_mode))
			return MOVE_CONFLICT;
		if (last)
			break;
		*p = '/';
	}
	struct bookmark actual = {0};
	if (bookmark_location(&actual, path, 0))
		return MOVE_UNAVAILABLE;
	if (b->filesystem && (actual.filesystem != b->filesystem ||
	    actual.inode != b->inode || actual.generation != b->generation))
		return MOVE_CONFLICT;
	b->filesystem = actual.filesystem;
	b->inode = actual.inode;
	b->generation = actual.generation;
	return MOVE_SAME;
}

static enum move_state
bookmark_classify(struct bookmark *src, struct bookmark_move *move)
{
	struct bookmark *dst = &move->target;
	enum move_state state = bookmark_probe(src);
	move->absent = state == MOVE_MISSING;
	if (!move->absent && state != MOVE_SAME)
		return state;
	state = bookmark_probe(dst);
	if (state != MOVE_SAME)
		return state;
	if (src->filesystem != dst->filesystem)
		return MOVE_COPY;
	return src->inode == dst->inode && src->generation == dst->generation ?
	    MOVE_SAME : MOVE_CONFLICT;
}

static const char *
bookmark_preview(int dir, const char *base, struct bookmark_list *list,
    const file_version_t *file, const char *from, const char *to)
{
	struct bookmark_plan *plan = &pending_move;
	size_t len = strlen(from);
	int matches = 0;
	memset(plan, 0, sizeof(*plan));
	if (fversion(dir, &plan->parent) || !plan->parent.filesystem ||
	    !plan->parent.generation)
		return "cannot verify bookmark directory";
	for (size_t i = 0; i < list->count; i++) {
		struct bookmark *src = &list->entries[i];
		struct bookmark_move *move = &plan->moves[i];
		if (strncmp(src->path, from, len) ||
		    (len > 1 && src->path[len] && src->path[len] != '/'))
			continue;
		matches++;
		const char *suffix = src->path + len;
		if (*suffix == '/')
			suffix++;
		struct bookmark *dst = &move->target;
		strcpy(dst->name, src->name);
		if ((size_t)snprintf(dst->path, sizeof(dst->path), "%s%s%s", to,
		    *suffix && to[1] ? "/" : "", suffix) >= sizeof(dst->path)) {
			move->state = MOVE_TOO_LONG;
			dst->path[0] = '\0';
		} else
			move->state = bookmark_classify(src, move);
	}
	if (!matches)
		return "no bookmarks under the old root";
	plan->file = *file;
	memcpy(&plan->original, list, bookmark_bytes(list));
	strcpy(plan->base, base);
	plan->uid = geteuid();
	plan->pid = getpid();
	return NULL;
}

static int
bookmark_recheck(const struct bookmark_plan *plan)
{
	for (size_t i = 0; i < plan->original.count; i++) {
		const struct bookmark_move *move = &plan->moves[i];
		if (!move->selected)
			continue;
		struct bookmark src = plan->original.entries[i], dst = move->target;
		if (bookmark_probe(&src) != (move->absent ? MOVE_MISSING : MOVE_SAME) ||
		    bookmark_probe(&dst) != MOVE_SAME)
			return 0;
	}
	return 1;
}

static const char *
bookmark_apply(int dir, const char *base, struct bookmark_list *list,
    const file_version_t *file, char **names, int copies)
{
	struct bookmark_plan *plan = &pending_move;
	file_version_t parent;
	int selected = 0;
	if (plan->pid != getpid() || plan->uid != geteuid() || strcmp(plan->base, base))
		return "run cd -B preview OLD NEW in this shell and profile first";
	if (memcmp(file, &plan->file, sizeof(*file)) ||
	    memcmp(list, &plan->original, bookmark_bytes(list)))
		return "bookmarks changed; preview again";
	for (size_t i = 0; i < list->count; i++) {
		struct bookmark_move *move = &plan->moves[i];
		move->selected = !*names && (move->state == MOVE_SAME ||
		    (copies && move->state == MOVE_COPY));
	}
	for (; *names; names++) {
		struct bookmark *b = bookmark_find(list, *names);
		if (!b)
			return "unknown bookmark in selection";
		struct bookmark_move *move = &plan->moves[b - list->entries];
		if (move->state == MOVE_COPY && !copies)
			return "copy requires --accept-copies";
		if (move->state != MOVE_SAME && move->state != MOVE_COPY)
			return "selection contains unresolved or unreviewed bookmarks";
		move->selected = 1;
	}
	for (size_t i = 0; i < list->count; i++) {
		if (plan->moves[i].selected) {
			list->entries[i] = plan->moves[i].target;
			selected++;
		}
	}
	if (!selected)
		return "nothing eligible; copies require --accept-copies";
	if (!bookmark_recheck(plan))
		return "unresolved: directory changed; preview again";
	if (fversion(dir, &parent) || memcmp(&parent, &plan->parent, sizeof(parent)))
		return "bookmark directory changed; preview again";
	return NULL;
}

static void
bookmark_report(int applied)
{
	static const char *const labels[] = {
		"", "same identity", "copy (requires --accept-copies)",
		"unresolved: missing target", "unresolved: unavailable",
		"unresolved: conflict", "unresolved: path too long"
	};
	for (size_t i = 0; i < pending_move.original.count; i++) {
		const struct bookmark_move *move = &pending_move.moves[i];
		if (move->state != MOVE_SKIP)
			out1fmt("%s\t%s\t%s -> %s\n", move->target.name,
			    applied && move->selected ? "updated" : labels[move->state],
			    pending_move.original.entries[i].path, move->target.path);
	}
	if (!applied)
		out1fmt("cd -B apply [--accept-copies] [--] [NAME ...] (default: all same-identity moves)\n");
}

#endif
