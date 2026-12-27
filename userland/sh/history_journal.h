/* One redo record per HISTFILE, serialized by its stable .lock. The payload
 * is the already merged, bounded history file, not a list to append again.
 * Only the leaf is stored: all lookups are relative to the pinned parent. */
struct history_record {
	unsigned long magic, owner, nonce, limit, count, payload;
	file_version_t parent, expected, staged, self;
	char leaf[128];
	unsigned long checksum;
};

#define HISTORY_TXN_V1 0x535a534854584e01UL

static unsigned long
history_hash(unsigned long hash, const void *data, size_t size)
{
	const unsigned char *p = data;
	while (size--)
		hash = (hash ^ *p++) * 1099511628211UL;
	return hash;
}

static unsigned long
history_payload(const struct history_list *h)
{
	unsigned long hash = HISTORY_TXN_V1 + h->libedit;
	for (int i = 0; i < h->count; i++)
		hash = history_hash(hash, h->items[i], strlen(h->items[i]) + 1);
	return hash;
}

static int
history_temp(const char *path, char *tmp, unsigned long *nonce)
{
	if (getentropy(nonce, sizeof(*nonce)))
		return 0;
	*nonce &= 0xffffff;
	snprintf(tmp, 256, "%s.%06x", path, (unsigned)*nonce);
	return 1;
}

static int
history_prepare(int dir, const char *path, const char *journal,
    struct history_record *r, const struct history_list *h, file_version_t *record)
{
	char tmp[256];
	unsigned long nonce;
	struct stat st;
	if (!history_temp(path, tmp, &nonce))
		return 0;
	int fd = openat(dir, strrchr(tmp, '/') + 1,
	    O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (fd < 0)
		return 0;
	r->magic = HISTORY_TXN_V1;
	strcpy(r->leaf, strrchr(path, '/') + 1);
	r->payload = history_payload(h);
	int ok = private_file(fd, &st) && !fversion(fd, &r->self);
	r->checksum = history_hash(0, r, sizeof(*r) - sizeof(r->checksum));
	if (ok)
		ok = write(fd, r, sizeof(*r)) == (ssize_t)sizeof(*r) && !fsync(fd);
	int versioned = !fversion(fd, record);
	if (!close(fd) && versioned && ok) {
		if (!history_publish(dir, &r->parent, tmp, journal, record, NULL))
			return 1;
		/* Do not roll back the payload on an uncertain rename result. */
		file_version_t named;
		if (!szpont_lversion(journal, &named) && history_same(record, &named)) {
			*record = named;
			return 1;
		}
	}
	if (versioned)
		history_publish(dir, &r->parent, tmp, NULL, record, NULL);
	return 0;
}

/* Persist the intent before renaming, and the rename before retiring the
 * intent. A failed barrier leaves the next lock holder a retryable state. */
static int
history_commit(int dir, const char *path, const char *journal, const char *tmp,
    const struct history_record *r, const file_version_t *record)
{
	if (tmp && (fsync(dir) || history_publish(dir, &r->parent, tmp, path,
	    &r->staged, r->expected.filesystem ? &r->expected : NULL)))
		return 0;
	return !fsync(dir) &&
	    !history_publish(dir, &r->parent, journal, NULL, record, NULL) && !fsync(dir);
}

static int
history_recover(int dir, const char *path, const file_version_t *parent, int retry)
{
	char journal[256], tmp[256];
	struct history_record r;
	struct stat st;
	file_version_t record, now = {0}, staged = {0};
	snprintf(journal, sizeof(journal), "%s.txn", path);
	int fd = openat(dir, strrchr(journal, '/') + 1,
	    O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0) {
		if (errno == ENOENT) {
			if (retry && fsync(dir))
				goto failed;
			return 1;
		}
		goto invalid;
	}
	int ok = private_file(fd, &st) && st.st_size == (off_t)sizeof(r) &&
	    !fversion(fd, &record) && history_read(fd, (char *)&r, sizeof(r));
	if (close(fd) || !ok || r.magic != HISTORY_TXN_V1 ||
	    r.checksum != history_hash(0, &r, sizeof(r) - sizeof(r.checksum)) ||
	    r.owner != geteuid() || !history_same(parent, &r.parent) ||
	    !history_same(&record, &r.self) || r.nonce > 0xffffff ||
	    !r.count || r.count > r.limit || r.limit > SH_HIST_MAX ||
	    !r.staged.filesystem || history_same(&r.staged, &r.expected) ||
	    strncmp(r.leaf, strrchr(path, '/') + 1, sizeof(r.leaf)))
		goto invalid;
	snprintf(tmp, sizeof(tmp), "%s.%06x", path, (unsigned)r.nonce);
	if (szpont_lversion(path, &now) && errno != ENOENT)
		goto invalid;
	if (szpont_lversion(tmp, &staged) && errno != ENOENT)
		goto invalid;
	int published = history_same(&now, &r.staged);
	if (staged.filesystem && (published || memcmp(&staged, &r.staged, sizeof(staged))))
		goto invalid;
	/* Unlinking history supersedes the old transaction. Never recreate
	 * a deleted destination from its previously prepared snapshot. */
	int deleted = !now.filesystem && (r.expected.filesystem || !staged.filesystem);
	if (deleted) {
		if (staged.filesystem && history_publish(dir, parent, tmp, NULL, &staged, NULL))
			goto failed;
	} else {
		if (!published && (!staged.filesystem || memcmp(&now, &r.expected, sizeof(now))))
			goto invalid;
		struct history_list snapshot = {0};
		file_version_t loaded = {0};
		int saved = history_limit;
		history_limit = SH_HIST_MAX;
		ok = history_load(dir, published ? path : tmp, &snapshot, &loaded) &&
		    !memcmp(&loaded, published ? &now : &staged, sizeof(loaded)) &&
		    (unsigned long)snapshot.count == r.count && history_payload(&snapshot) == r.payload;
		history_limit = saved;
		history_clear(&snapshot);
		if (!ok)
			goto invalid;
	}
	if (history_commit(dir, path, journal, published || deleted ? NULL : tmp, &r, &record))
		return 1;
failed:
	out2fmt_flush("sh: %s: cannot finish history publication or sync directory\n", path);
	return 0;
invalid:
	out2fmt_flush("sh: %s: invalid or conflicting history journal; history unchanged\n", journal);
	return 0;
}
