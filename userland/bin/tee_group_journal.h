/* (C) Copyright by Szpont Industries. All rights reserved. */
#ifndef TEE_GROUP_JOURNAL_H
#define TEE_GROUP_JOURNAL_H

#include <dirent.h>
#include <pwd.h>

typedef enum { GROUP_NONE, GROUP_LIST, GROUP_INSPECT, GROUP_RESUME, GROUP_DISCARD, GROUP_COPY } GroupAction;
enum { WAITING, PUBLISHED, SAVED, DISCARDED };

/* The immutable inventory precedes the write-once outcome slots. Reserve
 * both before consuming input. Slot zero records a group discard decision.
 * A receipt stays beside each draft until its outcome has reached disk. */
typedef struct {
    file_version_t parent, target, draft;
    unsigned long nonce;
    char path[PATH_MAX];
} GroupMember;

typedef struct {
    char magic[8], id[17];
    unsigned count, encoding;
    file_version_t parent, file;
    unsigned long inventory, checksum;
} GroupHeader;

typedef struct { unsigned long state, check; } GroupSlot;
typedef struct {
    Output log;
    char path[PATH_MAX];
    GroupHeader header;
    GroupMember *members;
    GroupSlot *slots;
    bool sealed, synced;
} Group;

static bool group_id(const char *s) {
    return strlen(s) == 16 && strspn(s, "0123456789abcdef") == 16;
}

static int group_directory(char *path, bool create) {
    const char *base = getenv("XDG_STATE_HOME");
    if (!base || *base != '/') {
        struct passwd *pw = getpwuid(geteuid());
        if (!pw || !pw->pw_dir || *pw->pw_dir != '/') return EACCES;
        base = pw->pw_dir;
    }
    if (snprintf(path, PATH_MAX, "%s/.szpont-tee", base) >= PATH_MAX - 34) return ENAMETOOLONG;
    if (create) {
        mode_t old = umask(0077);
        int error = mkdir(path, 0700) ? errno : 0;
        umask(old);
        if (error && error != EEXIST) return error;
        int fd = RETRY(open(base, O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
        if (fd < 0) return errno;
        error = RETRY(fsync(fd)) ? errno : 0;
        if (close(fd) && !error) error = errno;
        if (error) return error;
    }
    struct stat st;
    if (RETRY(lstat(path, &st))) return errno;
    return S_ISDIR(st.st_mode) && st.st_uid == geteuid() && (st.st_mode & 07777) == 0700 ? 0 : EACCES;
}

static int group_path(Group *g, const char *id, bool create) {
    g->log = (Output){.path = g->path, .fd = -1, .dir = -1};
    int error = group_directory(g->path, create);
    if (error) return error;
    strcat(g->path, "/");
    strcat(g->path, id);
    error = open_parent(&g->log);
    if (error) return error;
    struct stat *st = &g->log.parent;
    if (st->st_uid != geteuid() || (st->st_mode & 07777) != 0700) return EACCES;
    return 0;
}

static int group_allocate(Group *g) {
    unsigned n = g->header.count;
    if (n < 2 || n > 65536) return EINVAL;
    g->members = calloc(n, sizeof(GroupMember));
    g->slots = calloc(n + 1, sizeof(GroupSlot));
    return g->members && g->slots ? 0 : ENOMEM;
}

static off_t slot_offset(Group *g, unsigned index) {
    return sizeof(GroupHeader) + g->header.count * sizeof(GroupMember) + index * sizeof(GroupSlot);
}

static int group_begin(Group *g, Output *files, int count, Encoding encoding) {
    unsigned long random;
    g->log = (Output){.path = "group", .dir = -1, .fd = -1};
    if (RETRY(getentropy(&random, sizeof(random)))) return errno;
    GroupHeader *h = &g->header;
    snprintf(h->id, sizeof(h->id), "%016lx", random);
    int error = group_path(g, h->id, true);
    if (error) return error;
    memcpy(h->magic, "SZTGR01", 8);
    h->count = count;
    h->encoding = encoding;
    h->parent = g->log.directory;
    error = group_allocate(g);
    for (int i = 0; !error && i < count; ++i) {
        GroupMember *m = &g->members[i];
        error = absolute_choice(files[i].path, m->path);
        m->parent = files[i].directory;
        m->target = files[i].target;
        m->nonce = files[i].nonce;
    }
    if (!error) error = stage(&g->log, &g->log, 1);
    if (error) return error;
    int fd = g->log.fd;
    if (RETRY(fchmod(fd, 0600)) || RETRY(flock(fd, LOCK_EX | LOCK_NB)) || RETRY(fversion(fd, &h->file))) return errno;
    error = transfer_receipt(fd, h, sizeof(*h), true);
    if (!error) error = transfer_receipt(fd, g->members, count * sizeof(GroupMember), true);
    if (!error) error = transfer_receipt(fd, g->slots, (count + 1) * sizeof(GroupSlot), true);
    if (!error && RETRY(fsync(fd))) error = errno;
    return error;
}

/* Freeze the post-conversion versions before any per-file receipt can
 * become visible. A failed directory sync is not proof the rename failed. */
static void group_seal(Group *g, Output *files) {
    GroupHeader *h = &g->header;
    Output *log = &g->log;
    for (unsigned i = 0; i < h->count; ++i) {
        Output *out = &files[i];
        if (out->failed || out->fd < 0) continue;
        out->preserve = true;
        if (RETRY(fchmod(out->fd, out->file.st_mode & 0777)) || RETRY(fversion(out->fd, &out->draft))) {
            fail(out, "cannot snapshot prepared draft", errno);
            continue;
        }
        g->members[i].draft = out->draft;
        if (RETRY(fsync(out->fd)) || RETRY(fsync(out->dir))) fail(out, "draft sync pending", errno);
    }
    h->inventory = fingerprint(g->members, h->count * sizeof(GroupMember));
    h->checksum = fingerprint(h, offsetof(GroupHeader, checksum));
    int error = RETRY(lseek(log->fd, 0, SEEK_SET)) < 0 ? errno : 0;
    if (!error) error = transfer_receipt(log->fd, h, sizeof(*h), true);
    if (!error) error = transfer_receipt(log->fd, g->members, h->count * sizeof(GroupMember), true);
    if (!error && (RETRY(fsync(log->fd)) || RETRY(fversion(log->fd, &log->draft)))) error = errno;
    if (!error) error = guarded(log, log->temp, log->path, &log->draft);
    if (!error) {
        g->sealed = true;
        for (unsigned i = 0; i < h->count; ++i) files[i].grouped = g->members[i].draft.filesystem != 0;
        if (RETRY(fsync(log->dir))) error = errno;
        else g->synced = true;
    }
    if (error) fail(log, g->sealed ? "group sync pending" : "group unavailable; inspect individual files", error);
}

static unsigned long slot_check(Group *g, unsigned index, unsigned long state) {
    unsigned long data[] = {g->header.checksum, index, state};
    return fingerprint(data, sizeof(data));
}

static int group_mark(Group *g, unsigned index, unsigned state) {
    GroupSlot slot = {state, slot_check(g, index, state)};
    if (lseek(g->log.fd, slot_offset(g, index), SEEK_SET) < 0) return errno;
    int error = transfer_receipt(g->log.fd, &slot, sizeof(slot), true);
    if (!error && RETRY(fsync(g->log.fd))) error = errno;
    if (!error) g->slots[index] = slot;
    return error;
}

static int group_load(Group *g, const char *id, GroupAction action) {
    bool edit = action != GROUP_INSPECT;
    if (!group_id(id)) return EINVAL;
    int error = group_path(g, id, false);
    if (error) return error;
    Output *log = &g->log;
    int fd = log->fd = RETRY(openat(log->dir, id, (edit ? O_RDWR : O_RDONLY) | O_NOFOLLOW | O_NONBLOCK));
    if (fd < 0) return errno;
    struct stat st;
    file_version_t before, after;
    if (RETRY(flock(fd, (edit ? LOCK_EX : LOCK_SH) | LOCK_NB)) || RETRY(fstat(fd, &st)) ||
        RETRY(fversion(fd, &before))) return errno;
    if (!S_ISREG(st.st_mode) || st.st_nlink != 1 || st.st_uid != geteuid() || (st.st_mode & 07777) != 0600) return EACCES;
    GroupHeader *h = &g->header;
    error = transfer_receipt(fd, h, sizeof(*h), false);
    if (error) return error;
    if (memcmp(h->magic, "SZTGR01", 8) || memcmp(h->id, id, 17) || !identity(h->file, before) ||
        !identity(h->parent, log->directory) || h->encoding < RAW || h->encoding > ISO88592 ||
        h->checksum != fingerprint(h, offsetof(GroupHeader, checksum)) ||
        st.st_size != slot_offset(g, h->count + 1)) return EINVAL;
    error = group_allocate(g);
    if (!error) error = transfer_receipt(fd, g->members, h->count * sizeof(GroupMember), false);
    if (!error) error = transfer_receipt(fd, g->slots, (h->count + 1) * sizeof(GroupSlot), false);
    if (error) return error;
    if (RETRY(fversion(fd, &after))) return errno;
    if (!exact(before, after) || h->inventory != fingerprint(g->members, h->count * sizeof(GroupMember))) return EAGAIN;
    for (unsigned i = 0; i <= h->count; ++i) {
        GroupSlot *s = &g->slots[i];
        if (s->state || s->check) {
            if (!s->state || s->state > DISCARDED || (!i && s->state != DISCARDED) ||
                s->check != slot_check(g, i, s->state)) {
                /* A torn member checkpoint still has its matching receipt. */
                if (!i && action != GROUP_DISCARD) return EIO;
                *s = (GroupSlot){0};
            }
        }
        if (!i) continue;
        GroupMember *m = &g->members[i - 1];
        if (m->path[0] != '/' || m->path[PATH_MAX - 1] || (m->draft.filesystem &&
            (m->draft.filesystem != m->parent.filesystem || identity(m->draft, m->target) ||
             check_leaf(strrchr(m->path, '/') + 1)))) return EINVAL;
    }
    if (edit && (RETRY(fsync(fd)) || RETRY(fsync(log->dir)))) return errno;
    g->sealed = g->synced = true;
    return 0;
}

static void group_close(Group *g) {
    Output *log = &g->log;
    if (log->fd >= 0) {
        file_version_t v;
        if (!g->sealed && log->temp && !RETRY(fversion(log->fd, &v)) && log->temp[log->leaf - log->path])
            discard(log, log->temp, &v);
        if (close(log->fd)) fail(log, "close journal", errno);
    }
    release(log);
    free(g->members);
    free(g->slots);
}

/* The group may have reached disk just before register_stage. Only the
 * original private inode, at its exact prepared version, can fill that gap. */
static int group_register(Output *out, bool edit) {
    const char *name = out->temp + (out->leaf - out->path);
    int fd = RETRY(openat(out->dir, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK));
    if (fd < 0 && errno == EACCES) fd = RETRY(openat(out->dir, name, O_WRONLY | O_NOFOLLOW | O_NONBLOCK));
    if (fd < 0) return errno;
    struct stat st;
    file_version_t v;
    int error = RETRY(fstat(fd, &st)) || RETRY(fversion(fd, &v)) ? errno : 0;
    if (!error && (!S_ISREG(st.st_mode) || st.st_nlink != 1 || st.st_uid != geteuid() || !exact(v, out->draft)))
        error = EAGAIN;
    if (!error && edit && RETRY(fsync(fd))) error = errno;
    if (close(fd) && !error) error = errno;
    if (!error && edit) register_stage(out);
    return error;
}

static int group_receipt(Output *out, GroupMember *m, Relocation *move, bool finished, bool edit) {
    int error = recovery_path(out);
    if (error) return error;
    if (!identity(out->directory, m->parent)) return EAGAIN;
    size_t prefix = out->leaf - out->path;
    int fd = RETRY(openat(out->dir, out->record + prefix, O_RDONLY | O_NOFOLLOW | O_NONBLOCK));
    if (fd < 0) {
        if (errno != ENOENT) return errno;
        if (finished) return edit && RETRY(fsync(out->dir)) ? errno : 0;
        out->target = m->target;
        out->draft = m->draft;
        out->nonce = m->nonce;
        snprintf(out->temp + prefix, 32, ".tee-%016lx", m->nonce);
        if (!strcmp(out->path, out->temp)) return EINVAL;
        return group_register(out, edit);
    }
    error = load_receipt(out, fd, move);
    if (close(fd) && !error) error = errno;
    if (!error && (out->nonce != m->nonce || !exact(out->draft, m->draft) ||
                   memcmp(&out->target, &m->target, sizeof(m->target)))) error = EAGAIN;
    if (finished && (error == EBUSY || error == EAGAIN)) {
        /* A later invocation owns this name. Never retire its receipt. */
        out->journal = (file_version_t){0};
        return 0;
    }
    if (!error && edit && RETRY(fsync(out->dir))) error = errno;
    return error;
}

static int group_replay(Output *out, Relocation *move, bool edit, const char *choice, bool report,
                        unsigned *outcome) {
    file_version_t draft;
    int error = lookup_version(out->temp, &draft);
    if (error) return error;
    if (draft.filesystem && !exact(draft, out->draft)) return EAGAIN;
    /* Never redirect a completed rename, even when its slot is still empty. */
    if (edit && choice && draft.filesystem && (*choice || !move->phase)) {
        error = select_action(out, choice, move);
        if (error) return error;
        if (RETRY(fsync(out->dir))) return errno;
    }
    if (move->phase) {
        Output dest = {.path = move->path, .fd = -1, .dir = -1};
        error = open_parent(&dest);
        bool published = false;
        if (!error && edit && choice && !*choice && draft.filesystem) {
            /* A durable group discard also covers an interrupted save-as.
             * Only remove its private work inode, never the public copy. */
            file_version_t work, target;
            snprintf(dest.temp + (dest.leaf - dest.path), 32, ".tee-%016lx", move->nonce);
            if (!identity(dest.directory, move->directory)) error = EAGAIN;
            if (!error) error = lookup_version(dest.temp, &work);
            if (!error) error = lookup_version(dest.path, &target);
            if (!error && work.filesystem) {
                if (!identity(work, move->work) || move->phase == SYNC_PENDING ||
                    (move->phase == PUBLISHING && !exact(work, move->work))) error = EAGAIN;
                else error = guarded(&dest, dest.temp, NULL, &work);
            } else if (!error && (move->phase == SYNC_PENDING || exact(target, move->work))) published = true;
            if (!error && !published) {
                if (RETRY(fsync(dest.dir))) error = errno;
                if (!error) error = decide(out, "", NULL);
                if (!error && RETRY(fsync(out->dir))) error = errno;
                if (!error) {
                    reconcile(out, true, report);
                    if (!out->failed) *outcome = DISCARDED;
                }
                release(&dest);
                return error;
            }
        }
        if (!error && !edit) {
            MoveView v;
            snprintf(dest.temp + (dest.leaf - dest.path), 32, ".tee-%016lx", move->nonce);
            error = move_view(out, &dest, move, &v);
            if (!error) {
                published = v.published;
                printf("%s: save as %s; %s\n", out->path, dest.path,
                       move_state(published ? SYNC_PENDING : move->phase));
            }
        } else if (!error) error = recover_move(out, &dest, move, true);
        release(&dest);
        if (error) return error;
        if (edit || published) *outcome = SAVED;
    } else if (!edit && !out->journal.filesystem) {
        file_version_t target;
        error = lookup_version(out->path, &target);
        if (error) return error;
        if (out->target.filesystem ? !exact(target, out->target) : target.filesystem != 0) return EAGAIN;
        printf("%s: prepared; registration pending\n", out->path);
    } else {
        reconcile(out, edit, report);
        if (!out->failed && (edit || !draft.filesystem))
            *outcome = out->abandoning ? DISCARDED : out->copy ? SAVED : PUBLISHED;
    }
    return 0;
}

static bool group_member(Group *g, unsigned number, GroupAction action, const char *copy, unsigned *published) {
    GroupMember *m = &g->members[number - 1];
    unsigned state = g->slots[number].state;
    bool edit = action != GROUP_INSPECT;
    bool dropping = g->slots[0].state == DISCARDED;
    bool report = action != GROUP_NONE;
    if (!edit) printf("%u. ", number);
    if (!m->draft.filesystem) {
        if (!edit) printf("%s: not prepared\n", m->path);
        if (!dropping) status = 1;
        return dropping;
    }
    Output out = {.path = m->path, .dir = -1, .fd = -1, .grouped = true};
    Relocation move = {0};
    unsigned outcome = state;
    int error = 0;
    if (state && report) printf("%s: %s\n", m->path, state == PUBLISHED ? "already published" :
                                state == SAVED ? "saved as copy" : "discarded");
    if (!state || edit) error = group_receipt(&out, m, &move, state != WAITING, edit);
    if (!error && !state && !out.failed) {
        error = group_replay(&out, &move, edit, dropping ? "" : copy, report, &outcome);
        if (!error && edit && !out.failed) error = outcome ? group_mark(g, number, outcome) : EIO;
    }
    if (outcome == PUBLISHED || outcome == SAVED) ++*published;
    if (!error && edit && !out.failed && out.journal.filesystem) {
        error = guarded_now(&out, out.record, NULL, &out.journal);
        if (!error && RETRY(fsync(out.dir))) error = errno;
    }
    if (error) fail(&out, "group member pending or in conflict", error);
    if (!edit && out.failed) printf("%s: conflict or unavailable\n", m->path);
    if (out.failed && !state && !dropping)
        fprintf(stderr, "tee: to save a copy: tee --atomic --save-as-group %s %u NEW_PATH\n", g->header.id, number);
    release(&out);
    return !out.failed && g->slots[number].state != WAITING;
}

static void group_run(Group *g, GroupAction action, unsigned selected, const char *copy) {
    GroupHeader *h = &g->header;
    bool edit = action != GROUP_INSPECT;
    bool done = true;
    unsigned published = 0;
    if (action == GROUP_COPY && (!selected || selected > h->count || g->slots[0].state ||
                                 g->slots[selected].state || !g->members[selected - 1].draft.filesystem)) {
        fail(&g->log, "no pending draft at that number", EINVAL);
        return;
    }
    if (action == GROUP_DISCARD && !g->slots[0].state) {
        int error = group_mark(g, 0, DISCARDED);
        if (error) { fail(&g->log, "cannot record discard", error); return; }
    }
    for (unsigned i = 1; i <= h->count && !interrupted; ++i) {
        if (selected && selected != i && !g->slots[i].state) {
            done = false;
            continue;
        }
        if (!group_member(g, i, action, selected == i ? copy : NULL, &published)) done = false;
    }
    if (!edit) {
        static const char *const names[] = {"auto", "raw", "UTF-8", "UTF-16LE", "UTF-16BE", "Windows-1250", "ISO-8859-2"};
        printf("%s: %s (%u/%u published), %s%s\n", h->id, !published ? "none published" :
               published == h->count ? "fully published" : "partially published", published, h->count,
               names[h->encoding], g->slots[0].state ? "; discard pending" : "");
    } else if (done && !interrupted) {
        file_version_t v;
        int error = RETRY(fversion(g->log.fd, &v)) ? errno : 0;
        if (!error) error = guarded(&g->log, g->path, NULL, &v);
        if (!error && RETRY(fsync(g->log.dir))) error = errno;
        if (error) fail(&g->log, "group cleanup unconfirmed", error);
    } else fprintf(stderr, "tee: group %s pending; use tee --atomic --inspect-group %s\n", h->id, h->id);
}

static void group_finish(Group *g, bool complete) {
    if (complete && g->synced && !status && !interrupted) group_run(g, GROUP_NONE, 0, NULL);
    else if (g->sealed) fprintf(stderr, "tee: publication pending; use tee --atomic --inspect-group %s\n", g->header.id);
    group_close(g);
}

static int group_list(void) {
    char path[PATH_MAX];
    int error = group_directory(path, false);
    if (error) return error == ENOENT ? 0 : error;
    DIR *dir = opendir(path);
    if (!dir) return errno;
    while (!interrupted) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) { error = errno; break; }
        if (group_id(entry->d_name)) printf("%s\n", entry->d_name);
    }
    if (closedir(dir) && !error) error = errno;
    return error;
}

static int group_command(GroupAction action, char **args) {
    int error = 0;
    if (action == GROUP_LIST) error = group_list();
    else {
        Group g = {.log = {.fd = -1, .dir = -1}};
        unsigned long selected = 0;
        if (action == GROUP_COPY) {
            char *end;
            selected = strtoul(args[1], &end, 10);
            if (!selected || *end || selected > 65536) error = EINVAL;
        }
        if (!error) error = group_load(&g, args[0], action);
        if (!error) group_run(&g, action, selected, selected ? args[2] : NULL);
        group_close(&g);
    }
    if (error) {
        fprintf(stderr, "tee: group %s: %s\n", action == GROUP_LIST ? "list" : args[0], strerror(error));
        status = 1;
    }
    return interrupted ? 128 + interrupted : status;
}

#endif
