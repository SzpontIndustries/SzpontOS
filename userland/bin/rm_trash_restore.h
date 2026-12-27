/* Completed Trash pairs. Format 2 uses the same path orientation as a move:
 * src is the live name (restore target), dst is the payload in files/. */
#ifndef RM_TRASH_RESTORE_H
#define RM_TRASH_RESTORE_H

static int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int decode_original(const char *p, const char *volume, char *path) {
    size_t n = 0;
    if (*p != '/') {
        if (!*volume || !*p) return EINVAL;
        strcpy(path, volume);
        n = strlen(path);
        if (n > 1) path[n++] = '/';
    }
    while (*p) {
        unsigned char c = *p++;
        if (c == '%') {
            int hi = hex_digit(*p++);
            if (hi < 0) return EINVAL;
            int lo = hex_digit(*p++);
            if (lo < 0) return EINVAL;
            c = hi * 16 + lo;
            if (!c || c == '/') return EINVAL;
        } else if (c <= ' ' || c == 127 || c == '?' || c == '#') return EINVAL;
        if (n >= PATH_CAP - 1) return ENAMETOOLONG;
        path[n++] = c;
    }
    path[n] = 0;
    if (!canonical(path) || !path[1] || reserved(path)) return EINVAL;
    if (*volume && volume[1] && (!inside(path, volume) || !strcmp(path, volume))) return EXDEV;
    return 0;
}

static int read_original(entry_t *record, const char *volume, char *path) {
    char data[4096];
    struct stat st;
    if (lstat(record->path, &st)) return errno;
    if (!S_ISREG(st.st_mode)) return EINVAL;
    int fd = open(record->path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return errno;
    file_version_t opened;
    int error = fversion(fd, &opened) || fstat(fd, &st) ? errno : 0;
    if (!error && (!same(&opened, &record->version) || !S_ISREG(st.st_mode) ||
        st.st_uid != geteuid() || st.st_nlink != 1 || (st.st_mode & 0022))) error = EACCES;
    if (!error && (st.st_size <= 0 || st.st_size >= (off_t)sizeof(data))) error = EINVAL;
    if (!error) error = transfer_bytes(fd, data, st.st_size, false);
    if (close(fd) && !error) error = errno;
    if (!error) error = verify(record);
    if (error) return error;
    if (memchr(data, 0, st.st_size)) return EINVAL;
    data[st.st_size] = 0;
    bool dated = false;
    for (char *line = data; line;) {
        char *next = strchr(line, '\n');
        if (next) *next++ = 0;
        size_t len = strlen(line);
        if (len && line[len - 1] == '\r') line[len - 1] = 0;
        if (line == data) {
            if (strcmp(line, "[Trash Info]")) return EINVAL;
        } else if (*line == '[') break;
        else if (!strncmp(line, "Path=", 5)) {
            if (*path) return EINVAL;
            error = decode_original(line + 5, volume, path);
            if (error) return error;
        } else if (!strncmp(line, "DeletionDate=", 13)) {
            const char *date = line + 13, *pattern = "0000-00-00T00:00:00";
            if (dated || strlen(date) != 19) return EINVAL;
            for (int i = 0; i < 19; ++i)
                if (pattern[i] == '0' ? date[i] < '0' || date[i] > '9' : date[i] != pattern[i]) return EINVAL;
            dated = true;
        }
        line = next;
    }
    return dated && *path ? 0 : EINVAL;
}

typedef struct {
    const char *wanted;
    unsigned matches;
    intent_t selected;
    intent_t *requests;
    unsigned *hits;
    size_t count;
    bool ids0;
    char home[PATH_CAP];
} restore_search_t;

/* Looking up an already issued ID must never create a new session token. */
static int existing_session(intent_t *in) {
    if (in->source.filesystem >> 63) return 0;
    char path[64];
    snprintf(path, sizeof(path), "/tmp/.szponter-boot-%u", (unsigned)geteuid());
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return errno;
    int error = private_file(fd, sizeof(in->cookie));
    if (!error) error = transfer_bytes(fd, &in->cookie, sizeof(in->cookie), false);
    if (close(fd) && !error) error = errno;
    return error ? error : check_boot(in, NULL);
}

/* Bind the printed ID to the pair and its containers, not to unrelated
 * insertions in those directories. Also bind the original parent if present. */
static int identify_pair(trash_t *t, const char *name, restore_search_t *search) {
    /* The checksum includes the on-disk padding. */
    intent_t in;
    memset(&in, 0, sizeof(in));
    in.format = 2;
    in.shared = !!*t->shared;
    size_t len = strlen(name);
    if (len <= 10 || strcmp(name + len - 10, ".trashinfo")) return 0;
    if (len >= NAME_CAP || strchr(name, '/')) return EINVAL;
    memcpy(in.leaf, name, len - 10);
    if (dot(in.leaf)) return EINVAL;
    entry_t record = {0}, payload = {.parent = &t->files};
    int error = join_path(record.path, t->info.path, name);
    if (!error) error = join_path(payload.path, t->files.path, in.leaf);
    if (!error) error = inspect(&payload, 0);
    if (error == ENOENT) return 0; /* reservation or pending restore */
    if (error) return error;
    struct stat st;
    if (lstat(payload.path, &st)) return errno;
    if (st.st_uid != geteuid()) return EACCES;
    if (szpont_lversion(record.path, &record.version)) return errno;
    if (record.version.filesystem != payload.version.filesystem) return EXDEV;
    error = read_original(&record, t->volume, in.path);
    if (error) return error;
    if (inside(in.path, search->home) || inside(search->home, in.path)) return EINVAL;
    strcpy(in.volume, t->volume);
    in.directory = payload.directory;
    in.source = payload.version;
    in.metadata = record.version;
    in.root = t->root.version;
    in.files = t->files.version;
    in.info = t->info.version;
    char parent[PATH_CAP];
    strcpy(parent, in.path);
    parent_path(parent);
    if (!check_prefixes(parent) && szpont_lversion(parent, &in.parent))
        memset(&in.parent, 0, sizeof(in.parent));
    entry_t unrelated = {0};
    error = search->requests ? existing_session(&in) : check_boot(&in, &unrelated);
    if (error) return error;
    intent_t key;
    memcpy(&key, &in, sizeof(key));
    key.root.changes = key.files.changes = key.info.changes = key.parent.changes = 0;
    snprintf(in.id, sizeof(in.id), "%016lx", intent_checksum(&key));
    if (search->requests) {
        for (size_t i = 0; i < search->count; ++i) {
            if (strcmp(in.id, search->requests[i].id)) continue;
            memcpy(&search->requests[i], &in, sizeof(in));
            ++search->hits[i];
        }
    } else if (search->ids0) {
        if (fwrite(in.id, 1, sizeof(in.id), stdout) != sizeof(in.id)) return EIO;
    } else if (search->wanted) {
        if (!strcmp(in.id, search->wanted)) {
            search->selected = in;
            ++search->matches;
        }
    } else {
        if (printf("%s  %s  ", in.id, in.directory ? "dir " : "file") < 0) return EIO;
        for (const unsigned char *p = (unsigned char *)in.path; *p; ++p) {
            if (*p < 32 || *p == 127 || *p == '%') printf("%%%02X", (unsigned)*p);
            else putchar(*p);
        }
        if (putchar('\n') == EOF) return EIO;
    }
    return 0;
}

static int scan_trash(restore_search_t *search, const char *volume, bool shared, unsigned long fs) {
    trash_t t = {0};
    int error = 0;
    if (!volume) strcpy(t.root.path, search->home);
    else {
        strcpy(t.volume, volume);
        char name[32];
        snprintf(name, sizeof(name), shared ? "%u" : ".Trash-%u", (unsigned)geteuid());
        if (shared) error = join_path(t.shared, volume, ".Trash");
        if (!error) error = join_path(t.root.path, shared ? t.shared : volume, name);
    }
    if (!error) error = check_prefixes(t.root.path);
    if (error == ENOENT) return 0;
    if (!error && szpont_lversion(t.root.path, &t.root.version)) error = errno;
    if (!error && fs && t.root.version.filesystem != fs) error = EXDEV;
    if (!error) error = check_shared(&t, fs);
    if (!error) error = join_path(t.info.path, t.root.path, "info");
    if (!error) error = join_path(t.files.path, t.root.path, "files");
    entry_t *dirs[] = {&t.root, &t.info, &t.files};
    for (int i = 0; !error && i < 3; ++i) {
        if (i && szpont_lversion(dirs[i]->path, &dirs[i]->version)) error = errno;
        if (!error && dirs[i]->version.filesystem != t.root.version.filesystem) error = EXDEV;
        if (!error) error = walk_directory(dirs[i], t.root.path, NULL);
    }
    int fd = -1;
    if (!error) error = pin_directory(&t.info, &fd);
    DIR *dir = error ? NULL : fdopendir(fd);
    if (!dir) {
        if (!error) error = errno;
        if (fd >= 0) close(fd);
        return error;
    }
    while (!error) {
        errno = 0;
        struct dirent *d = readdir(dir);
        if (!d) {
            if (errno == EINTR) continue;
            error = errno;
            break;
        }
        int problem = identify_pair(&t, d->d_name, search);
        if (problem && !search->wanted) report("inspect Trash entry", d->d_name, problem);
        if (problem == EIO || problem == ENOMEM) error = problem;
    }
    if (closedir(dir) && !error) error = errno;
    return error;
}

static int find_pairs(restore_search_t *search) {
    char data[PATH_CAP];
    int error = xdg_path(data, "XDG_DATA_HOME", ".local/share");
    if (!error) error = join_path(search->home, data, "Trash");
    if (error) return error;
    error = scan_trash(search, NULL, false, 0);
    if (error && !search->wanted) report("inspect Trash", search->home, error);
    FILE *mounts = fopen("/proc/mounts", "r");
    if (mounts) {
        /* procfs leaves spaces in mount names unescaped. */
        char line[1024];
        while (fgets(line, sizeof(line), mounts)) {
            char *volume = strstr(line, " /");
            if (!volume) continue;
            ++volume;
            char *end = NULL;
            for (int i = 0; i < 4; ++i) {
                end = strrchr(volume, ' ');
                if (!end) break;
                *end = 0;
            }
            file_version_t v;
            if (!end || !canonical(volume) || check_prefixes(volume) || szpont_lversion(volume, &v)) continue;
            for (int shared = 0; shared <= 1; ++shared) {
                int problem = scan_trash(search, volume, shared, v.filesystem);
                if (problem && !search->wanted) report("inspect volume Trash", volume, problem);
                if (problem == EIO || problem == ENOMEM) error = problem;
            }
        }
        if (ferror(mounts)) error = EIO;
        if (fclose(mounts) && !error) error = errno;
    }
    if (!search->wanted) return error;
    return search->matches == 1 ? 0 : search->matches ? EEXIST : ENOENT;
}

static int restore_folder(const char *arg, entry_t *dir) {
    char *folder = dir->path;
    if (!*arg || strlen(arg) >= PATH_CAP) return EINVAL;
    if (*arg == '/') strcpy(folder, arg);
    else {
        char cwd[PATH_CAP];
        if (!getcwd(cwd, sizeof(cwd))) return errno;
        int error = join_path(folder, cwd, arg);
        if (error) return error;
    }
    if (!fits(folder)) return ENAMETOOLONG;
    int error = check_prefixes(folder);
    if (error) return error;
    normalize(folder);
    return szpont_lversion(folder, &dir->version) ? errno : 0;
}

static int plan_restore(journal_t *j, trash_move_t *m, const char *home, const entry_t *folder) {
    intent_t *in = &m->intent;
    if (folder) {
        char original[PATH_CAP];
        strcpy(original, in->path);
        int error = join_path(in->path, folder->path, strrchr(original, '/') + 1);
        if (error) return error;
        if (strcmp(original, in->path)) in->parent = folder->version;
    }
    if (!in->parent.filesystem) return ENOENT;
    if (in->parent.filesystem != in->source.filesystem) return EXDEV;
    if (reserved(in->path) || inside(in->path, home) || inside(home, in->path) ||
        inside(in->path, j->dir.path) || inside(j->dir.path, in->path)) return EINVAL;
    return reopen_move(m);
}

/* One no-replace rename for the entire tree, followed by a distinct guarded
 * unlink. On replay only the exact moved inode can authorize cleanup. */
enum restore_action { PROBE_NEW, PROBE_CURRENT, SAVE_RESTORE, MOVE_PAYLOAD, CLEAN_RECORD };
enum restore_state { PAYLOAD_PENDING, NAME_OCCUPIED, CLEANUP_PENDING, RECORD_REMOVED };

static int restore_step(journal_t *j, trash_move_t *m, enum restore_action action,
                        enum restore_state *state) {
    trash_t *t = &m->trash;
    file_version_t moved = m->intent.source;
    if (m->intent.directory && (moved.filesystem >> 63)) ++moved.changes;
    for (int attempt = 0; attempt < 8; ++attempt) {
        unsigned long epoch = szpont_tree_epoch();
        if (!epoch) return EOPNOTSUPP;
        int error = verify_chain(&m->parent);
        if (!error) error = check_shared(t, moved.filesystem);
        if (!error) error = verify(&t->root);
        if (!error) error = walk_directory(&t->files, t->root.path, NULL);
        if (!error) error = walk_directory(&t->info, t->root.path, NULL);
        if (!error && action >= MOVE_PAYLOAD) error = verify(&m->log);
        if (!error && j->fd >= 0) {
            file_version_t journal;
            error = check_prefixes(j->dir.path);
            if (!error && szpont_lversion(j->dir.path, &journal)) error = errno;
            if (!error && !identity(journal, j->dir.version)) error = EAGAIN;
        }
        bool payload, record, target;
        if (!error) error = slot(m->dst, &m->intent.source, &payload);
        if (!error) error = slot(m->record.path, &m->record.version, &record);
        if (!error) {
            error = slot(m->src.path, &moved, &target);
            /* A foreign target is a name conflict only while the verified
             * payload and sidecar are still in Trash. Never adopt it on replay. */
            if (payload && target && error == EAGAIN) error = 0;
        }
        if (!error && (payload || target)) {
            struct stat st;
            if (lstat(payload ? m->dst : m->src.path, &st)) error = errno;
            else if (st.st_uid != geteuid() || (bool)S_ISDIR(st.st_mode) != m->intent.directory) error = EACCES;
        }
        if (!error && record) {
            char original[PATH_CAP] = {0};
            error = read_original(&m->record, t->volume, original);
            if (!error && strcmp(strrchr(original, '/') + 1, strrchr(m->src.path, '/') + 1)) error = EAGAIN;
        }
        if (error) return error;
        if (epoch != szpont_tree_epoch()) continue;
        if (payload && record && target) {
            if (state) *state = NAME_OCCUPIED;
            return EEXIST;
        }
        if (payload == target || (payload && !record)) return EAGAIN;
        if (state) *state = payload ? PAYLOAD_PENDING : record ? CLEANUP_PENDING : RECORD_REMOVED;
        if (action == CLEAN_RECORD) {
            if (!target) return EAGAIN;
            if (!record) return 0;
            if (!szpont_publish_sibling(m->record.path, NULL, &m->record.version, NULL,
                                        &t->info.version, epoch)) return 0;
        } else {
            if (target) return action == SAVE_RESTORE || action == PROBE_NEW ? EEXIST : 0;
            if (access(m->parent.path, W_OK | X_OK) || access(t->files.path, W_OK | X_OK) ||
                access(t->info.path, W_OK | X_OK)) return errno;
            if (action == PROBE_NEW || action == PROBE_CURRENT) return 0;
            if (action == SAVE_RESTORE) return save_intent(j, m);
            if (!szpont_publish_tree(m->dst, m->src.path, &m->intent.source,
                                     &m->parent.version, epoch)) return 0;
        }
        error = errno;
        if (error != EAGAIN || epoch == szpont_tree_epoch()) return error;
    }
    return EAGAIN;
}

static int finish_restore(journal_t *j, trash_move_t *m, bool fresh, bool batch) {
    int files = -1, parent = -1, info = -1;
    int error = pin_directory(&m->trash.files, &files);
    if (!error) error = pin_directory(&m->parent, &parent);
    if (!error) error = pin_directory(&m->trash.info, &info);
    if (!error && fresh) error = restore_step(j, m, SAVE_RESTORE, NULL);
    if (!error && fsync(j->fd)) error = errno;
    if (!error) error = restore_step(j, m, MOVE_PAYLOAD, NULL);
    if (parent >= 0 && fsync(parent) && !error) error = errno;
    if (files >= 0 && fsync(files) && !error) error = errno;
    if (!error) error = reopen_move(m);
    if (!error) error = restore_step(j, m, CLEAN_RECORD, NULL);
    if (info >= 0 && fsync(info) && !error) error = errno;
    if (info >= 0 && close(info) && !error) error = errno;
    if (parent >= 0 && close(parent) && !error) error = errno;
    if (files >= 0 && close(files) && !error) error = errno;
    return error || batch ? error : update_log(j, m, NULL);
}

static int trash_restore(const char *id, const char *destination) {
    journal_t j = {.fd = -1};
    trash_move_t m = {0};
    entry_t folder = {0};
    int error = destination ? restore_folder(destination, &folder) : 0;
    if (!error) error = open_journal(&j, NULL, true);
    if (!error) {
        error = load_intent(&j, &m, id, 2);
        bool fresh = error == ENOENT;
        if (fresh) {
            restore_search_t search = {.wanted = id};
            error = find_pairs(&search);
            if (!error) {
                m.intent = search.selected;
                error = plan_restore(&j, &m, search.home, destination ? &folder : NULL);
            }
        }
        else if (!error) error = reopen_move(&m);
        if (!error && destination && (strcmp(folder.path, m.parent.path) ||
            !identity(folder.version, m.parent.version))) error = EAGAIN;
        if (!error) error = finish_restore(&j, &m, fresh, false);
    }
    if (j.fd >= 0 && close(j.fd) && !error) error = errno;
    if (error) {
        if (m.log.version.filesystem) fprintf(stderr, "rm: retry with rm --trash-restore %s\n", id);
        report("restore Trash entry", id, error);
    }
    return error != 0;
}

static int trash_contents(bool ids0) {
    journal_t j = {.fd = -1};
    int error = open_journal(&j, NULL, true);
    if (!error) {
        restore_search_t search = {.ids0 = ids0};
        error = find_pairs(&search);
    }
    if (!error && !ids0) {
        DIR *dir = fdopendir(j.fd);
        if (!dir) error = errno;
        else {
            for (;;) {
                errno = 0;
                struct dirent *d = readdir(dir);
                if (!d) {
                    if (errno == EINTR) continue;
                    if (errno) error = errno;
                    break;
                }
                const char *name = d->d_name;
                if (strlen(name) != 31 || strncmp(name, "restore-", 8) || strcmp(name + 24, ".intent")) continue;
                char id[17] = {0};
                memcpy(id, name + 8, 16);
                if (valid_id(id)) printf("%s  pending restore; retry --trash-restore %s\n", id, id);
            }
            if (closedir(dir) && !error) error = errno;
            j.fd = -1;
        }
    }
    if (j.fd >= 0 && close(j.fd) && !error) error = errno;
    if (error) report("list Trash", j.dir.path, error);
    return error || fflush(stdout) || ferror(stdout);
}

#endif
