/*****************************************************************************
*    Open LiteSpeed is an open source HTTP server.                           *
*    Copyright (C) 2013 - 2026  LiteSpeed Technologies, Inc.                 *
*                                                                            *
*    This program is free software: you can redistribute it and/or modify    *
*    it under the terms of the GNU General Public License as published by    *
*    the Free Software Foundation, either version 3 of the License, or       *
*    (at your option) any later version.                                     *
*                                                                            *
*    This program is distributed in the hope that it will be useful,         *
*    but WITHOUT ANY WARRANTY; without even the implied warranty of          *
*    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the            *
*    GNU General Public License for more details.                            *
*                                                                            *
*    You should have received a copy of the GNU General Public License       *
*    along with this program. If not, see http://www.gnu.org/licenses/.      *
*****************************************************************************/
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <lsr/ls_odc.h>
#include <lsr/ls_fcntl.h>

#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#if defined(O_PATH)
#define DIR_MODE O_PATH
#else
/* POSIX O_SEARCH can suppress later search permission checks. */
#define DIR_MODE O_RDONLY
#endif

struct ls_odc_s
{
    size_t cap, count;
    uint64_t idle;
    ls_odc_anchor_t *first, *oldest, *newest;
};

struct ls_odc_anchor_s
{
    ls_odc_t *cache;
    ls_odc_anchor_t *next, **back;
    ls_odc_anchor_t *older, *newer;
    dev_t dev;
    ino_t ino;
    uint64_t used;
    int fd;
    int trust;
    char *physical;
    char path[];
};

ls_odc_t *ls_odc_new(size_t fd_cap, uint64_t idle_seconds)
{
    ls_odc_t *cache = calloc(1, sizeof(*cache));
    if (cache)
    {
        cache->cap = fd_cap;
        cache->idle = idle_seconds;
    }
    return cache;
}

ls_odc_anchor_t *ls_odc_anchor_new(ls_odc_t *cache, const char *path,
                                   int trust)
{
    if (!cache || !path || path[0] != '/'
        || (trust != LS_ODC_TRUST_ANCHOR && trust != LS_ODC_TRUST_TREE))
    {
        errno = EINVAL;
        return NULL;
    }
    size_t len = strlen(path);
    if (len >= SIZE_MAX - sizeof(ls_odc_anchor_t))
    {
        errno = ENOMEM;
        return NULL;
    }
    ls_odc_anchor_t *a = calloc(1, sizeof(*a) + len + 1);
    if (!a)
        return NULL;
    memcpy(a->path, path, len + 1);
    a->cache = cache;
    a->fd = -1;
    a->trust = trust;
    a->next = cache->first;
    a->back = &cache->first;
    if (a->next)
        a->next->back = &a->next;
    cache->first = a;
    return a;
}

const char *ls_odc_anchor_path(const ls_odc_anchor_t *a)
{
    return a ? a->path : NULL;
}

int ls_odc_anchor_trust(const ls_odc_anchor_t *a)
{
    return a ? a->trust : LS_ODC_TRUST_ANCHOR;
}

static void unlink_active(ls_odc_anchor_t *a)
{
    if (a->older)
        a->older->newer = a->newer;
    else
        a->cache->oldest = a->newer;
    if (a->newer)
        a->newer->older = a->older;
    else
        a->cache->newest = a->older;
}

static void append_active(ls_odc_anchor_t *a)
{
    a->older = a->cache->newest;
    a->newer = NULL;
    if (a->older)
        a->older->newer = a;
    else
        a->cache->oldest = a;
    a->cache->newest = a;
}

static void discard(ls_odc_anchor_t *a)
{
    unlink_active(a);
    close(a->fd);
    a->fd = -1;
    free(a->physical);
    a->physical = NULL;
    --a->cache->count;
}

void ls_odc_anchor_delete(ls_odc_anchor_t *a)
{
    if (a)
    {
        if (a->fd >= 0)
            discard(a);
        *a->back = a->next;
        if (a->next)
            a->next->back = a->back;
        free(a);
    }
}

void ls_odc_delete(ls_odc_t *cache)
{
    if (cache)
    {
        while (cache->first)
            ls_odc_anchor_delete(cache->first);
        free(cache);
    }
}

static int acquire(ls_odc_anchor_t *a, uint64_t now)
{
    struct stat st;
    if (a->fd >= 0)
    {
        if (a->used == now || (stat(a->path, &st) == 0 &&
            S_ISDIR(st.st_mode) && st.st_dev == a->dev && st.st_ino == a->ino))
        {
            if (a->cache->newest != a)
            {
                unlink_active(a);
                append_active(a);
            }
            if (a->used != now)
            {
                free(a->physical);
                a->physical = NULL;
            }
            a->used = now;
            return a->fd;
        }
        discard(a);
    }
    int fd = openat(AT_FDCWD, a->path, DIR_MODE | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0 || a->cache->count == a->cache->cap)
        return fd;
    if (fstat(fd, &st) < 0)
    {
        int err = errno;
        close(fd);
        errno = err;
        return -1;
    }
    a->fd = fd;
    a->dev = st.st_dev;
    a->ino = st.st_ino;
    a->used = now;
    append_active(a);
    ++a->cache->count;
    return fd;
}

int ls_odc_with_anchor(ls_odc_anchor_t *a, ls_odc_opener_fn open_file, void *arg)
{
    struct timespec ts;
    if (!a || !open_file)
    {
        errno = EINVAL;
        return -1;
    }
    for (int attempt = 0; ; ++attempt)
    {
        if (clock_gettime(CLOCK_MONOTONIC, &ts) < 0)
            return -1;
        int fd = acquire(a, ts.tv_sec);
        int result = -1;
        if (fd >= 0)
            result = open_file(fd, arg);
        int err = errno;
        if (fd >= 0 && fd != a->fd)
            close(fd);
        if (result >= 0)
            return result;
        if (attempt || (err != EMFILE && err != ENFILE) || !a->cache->oldest)
        {
            errno = err;
            return -1;
        }
        discard(a->cache->oldest);
    }
}

size_t ls_odc_on_timer(ls_odc_t *cache, size_t budget)
{
    struct timespec ts;
    if (!budget || !cache->oldest || clock_gettime(CLOCK_MONOTONIC, &ts) < 0)
        return 0;

    uint64_t now = ts.tv_sec;
    size_t closed = 0;
    while (closed < budget && cache->oldest)
    {
        ls_odc_anchor_t *a = cache->oldest;
        if (now < a->used || now - a->used < cache->idle)
            break;
        discard(a);
        ++closed;
    }
    return closed;
}

void ls_odc_close_fds(ls_odc_t *cache)
{
    if (cache)
        while (cache->oldest)
            discard(cache->oldest);
}

struct walk
{
    const ls_odc_policy_t *policy;
    uint64_t now;
    size_t root;
    int base, current, owns_base;
    unsigned links, steps;
    char relative[PATH_MAX];
    size_t length;
    char targets[PATH_MAX];
    size_t consumed;
    int in_tree, trusted;
};

/* Clears w->trusted unless the directory is owned by root or this process's
 * user and not writable by group or others. Directories in a trusted tree
 * count as trusted. */
static int need_trust_check(const struct walk *w)
{
    return w->policy->check_trust && w->trusted && !w->in_tree;
}

static void note_stat(struct walk *w, const struct stat *st)
{
    if (need_trust_check(w)
        && ((st->st_uid != 0 && st->st_uid != geteuid())
            || (st->st_mode & (S_IWGRP | S_IWOTH))))
        w->trusted = 0;
}

static void note_dir(struct walk *w, int dirfd)
{
    struct stat st;
    if (!need_trust_check(w))
        return;
    if (fstat(dirfd, &st) != 0)
        w->trusted = 0;
    else
        note_stat(w, &st);
}

static int fail(int error)
{
    errno = error;
    return -1;
}

/* Route contains expanded, nonempty component names; an empty route borrows base. */
static int replay(struct walk *w, int base, const char *route)
{
    int dir = base;
    while (*route)
    {
        size_t len = strcspn(route, "/");
        char name[NAME_MAX + 1];
        if (len >= sizeof(name) || ++w->steps > 1024)
        {
            if (dir != base)
                close(dir);
            return fail(ENAMETOOLONG);
        }
        memcpy(name, route, len);
        name[len] = 0;
        int fd = openat(dir, name, DIR_MODE | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        int err = errno;
        if (dir != base)
            close(dir);
        if (fd < 0)
            return fail(err);
        dir = fd;
        note_dir(w, fd);
        route += len;
        if (*route)
            ++route;
    }
    return dir;
}

static void release_walk(struct walk *w)
{
    if (w->current >= 0 && w->current != w->base)
        close(w->current);
    if (w->owns_base)
        close(w->base);
    w->current = w->base = -1;
    w->owns_base = 0;
}

static void set_root(struct walk *w, size_t index, int base, int current)
{
    release_walk(w);
    w->root = index;
    w->owns_base = base != w->policy->roots[index]->fd;
    w->base = base;
    w->current = current;
    w->in_tree = (w->policy->roots[index]->trust == LS_ODC_TRUST_TREE);
    note_dir(w, base);
}

static int select_root(struct walk *w, size_t index)
{
    int fd = acquire(w->policy->roots[index], w->now);
    if (fd < 0)
        return -1;
    set_root(w, index, fd, fd);
    w->relative[0] = 0;
    w->length = 0;
    return 0;
}

/* A route hint only. pop_route binds its endpoint to the live child fd. */
static const char *physical_root(ls_odc_anchor_t *a, char *scratch)
{
    if (a->physical)
        return a->physical;
    if (!realpath(a->path, scratch))
        return NULL;
    if (a->fd >= 0)
        a->physical = strdup(scratch);
    return scratch;
}

static size_t root_length(const char *root)
{
    size_t n = strlen(root);
    while (n > 1 && root[n - 1] == '/')
        --n;
    return n;
}

static size_t prefix(const char *path, const char *root)
{
    size_t n = root_length(root);
    return !strncmp(path, root, n) &&
           (n == 1 || path[n] == '/' || path[n] == 0) ? n : 0;
}

/* Open the parent and verify that its last component is the held child. */
static int pop_route(struct walk *w, int base, int child)
{
    char *slash = strrchr(w->relative, '/');
    const char *name = slash ? slash + 1 : w->relative;
    if (slash)
        *slash = 0;
    int fd = replay(w, base, slash ? w->relative : "");
    if (fd < 0)
        return -1;
    struct stat held, entry;
    int rc = fstat(child, &held);
    if (!rc)
        rc = fstatat(fd, name, &entry, AT_SYMLINK_NOFOLLOW);
    if (!rc && (entry.st_dev != held.st_dev || entry.st_ino != held.st_ino))
        rc = fail(EAGAIN);
    if (rc < 0)
    {
        int err = errno;
        if (fd != base)
            close(fd);
        return fail(err);
    }
    w->length = slash ? (size_t)(slash - w->relative) : 0;
    w->relative[w->length] = 0;
    return fd;
}

static int parent(struct walk *w)
{
    if (w->length)
    {
        int fd = pop_route(w, w->base, w->current);
        if (fd < 0)
            return -1;
        if (w->current != w->base)
            close(w->current);
        w->current = fd;
        return 0;
    }

    ls_odc_anchor_t *start = w->policy->roots[w->root];
    size_t best = 0, index = 0, len = root_length(start->path);
    for (size_t i = 0; i < w->policy->nroots; ++i)
    {
        size_t n = prefix(start->path, w->policy->roots[i]->path);
        if (n > best && n < len)
        {
            best = n;
            index = i;
        }
    }
    if (!best)
        return fail(EACCES);
    ls_odc_anchor_t *outer = w->policy->roots[index];
    int base = acquire(outer, w->now);
    if (base < 0)
        return -1;
    char start_buf[PATH_MAX], outer_buf[PATH_MAX];
    const char *inside = physical_root(start, start_buf);
    const char *outside = inside ? physical_root(outer, outer_buf) : NULL;
    int fd = -1;
    if (outside)
    {
        size_t n = prefix(inside, outside);
        if (!n || !inside[n])
            errno = EACCES;
        else
        {
            const char *route = inside + n;
            while (*route == '/')
                ++route;
            strcpy(w->relative, route);
            int tree = w->in_tree;
            w->in_tree = (outer->trust == LS_ODC_TRUST_TREE);
            fd = pop_route(w, base, w->base);
            w->in_tree = tree;
        }
    }
    if (fd < 0)
    {
        int err = errno;
        if (base != outer->fd)
            close(base);
        return fail(err);
    }
    set_root(w, index, base, fd);
    return 0;
}

int ls_odc_can_check_links(void)
{
#ifdef O_PATH
    return 1;
#else
    return 0;
#endif
}

static int read_link(struct walk *w, const char *name, uid_t expected,
                     char **target, uid_t *owner)
{
    if (w->policy->links == LS_ODC_LINK_NEVER)
        return fail(EACCES);
    if (++w->links > 8)
        return fail(ELOOP);
    int dir = w->current, handle = -1;
    if (w->policy->links == LS_ODC_LINK_OWNER
        || w->policy->links == LS_ODC_LINK_ROOT)
    {
#ifdef O_PATH
        handle = openat(dir, name, O_PATH | O_NOFOLLOW | O_CLOEXEC);
        if (handle < 0)
            return -1;
        struct stat st;
        if (fstat(handle, &st) < 0 || !S_ISLNK(st.st_mode) ||
            (expected && expected != st.st_uid) ||
            (w->policy->links == LS_ODC_LINK_ROOT && st.st_uid != 0))
        {
            close(handle);
            return fail(EACCES);
        }
        *owner = st.st_uid;
        dir = handle;
        name = "";
#else
        (void)expected;
        (void)owner;
        return fail(EACCES);
#endif
    }
    size_t room = sizeof(w->targets) - w->consumed;
    *target = w->targets + w->consumed;
    ssize_t n = room ? readlinkat(dir, name, *target, room) : -1;
    int err = errno;
    if (handle >= 0)
        close(handle);
    if (!room || n == (ssize_t)room)
        return fail(ENAMETOOLONG);
    if (n <= 0)
        return fail(n < 0 ? err : ENOENT);
    (*target)[n] = 0;
    w->consumed += n + 1;
    return 0;
}

/* Longest root whose configured path is a whole-component prefix of the
 * NUL-terminated absolute path, or -1. Lexical; no filesystem access. */
static int longest_root(const ls_odc_policy_t *policy, const char *path,
                        size_t *pBest)
{
    size_t best = 0;
    int index = -1;
    for (size_t i = 0; i < policy->nroots; ++i)
    {
        size_t n = prefix(path, policy->roots[i]->path);
        if (n > best)
        {
            best = n;
            index = (int)i;
        }
    }
    *pBest = best;
    return index;
}

/* Resolve one request or link target. Each recursion consumes one link hop.
 * flags describe the target endpoint before the caller's suffix is resumed. */
static int resolve(struct walk *w, char *path, int flags, uid_t expected)
{
    if (*path == '/')
    {
        size_t best;
        int index = longest_root(w->policy, path, &best);
        if (index < 0)
            return fail(EACCES);
        if (select_root(w, index) < 0)
            return -1;
        path += best;
    }
    for (;;)
    {
        while (*path == '/')
            ++path;
        if (++w->steps > 1024)
            return fail(ENAMETOOLONG);
        char *end = path + strcspn(path, "/");
        int slash = *end != 0;
        if (slash)
            *end++ = 0;
        while (*end == '/')
            ++end;
        int more = *end != 0;
        int mode = more ? DIR_MODE | O_DIRECTORY : flags;
        if (slash)
            mode |= O_DIRECTORY;
        int fd;
        if (!*path || !strcmp(path, ".") || !strcmp(path, ".."))
        {
            if (*path && path[1] == '.' && parent(w) < 0)
                return -1;
            if (more)
            {
                path = end;
                continue;
            }
            fd = openat(w->current, ".", mode | O_CLOEXEC | O_NOFOLLOW);
        }
        else
        {
            fd = openat(w->current, path, mode | O_CLOEXEC | O_NOFOLLOW);
            if (fd < 0 && (errno == ELOOP || errno == ENOTDIR || errno == EMLINK))
            {
                int err = errno;
                struct stat st;
                if (fstatat(w->current, path, &st, AT_SYMLINK_NOFOLLOW) < 0)
                    return -1;
                if (!S_ISLNK(st.st_mode))
                    return fail(err);
                char *target;
                uid_t owner = 0;
                if (read_link(w, path, more ? 0 : expected, &target, &owner) < 0)
                    return -1;
                fd = resolve(w, target, mode, owner);
                if (!more)
                    return fd;
            }
            else if (fd >= 0)
            {
                size_t n = strlen(path);
                size_t sep = w->length != 0;
                if (w->length + sep + n >= sizeof(w->relative))
                {
                    close(fd);
                    return fail(ENAMETOOLONG);
                }
                if (sep)
                    w->relative[w->length++] = '/';
                memcpy(w->relative + w->length, path, n + 1);
                w->length += n;
            }
        }
        if (fd < 0)
            return -1;
        if (!more)
        {
            if (expected)
            {
                struct stat st;
                if (fstat(fd, &st) < 0 || expected != st.st_uid)
                {
                    close(fd);
                    return fail(EACCES);
                }
            }
            return fd;
        }
        note_dir(w, fd);
        if (w->current != w->base)
            close(w->current);
        w->current = fd;
        path = end;
    }
}

static int finish(struct walk *w, int fd, const ls_odc_access_t *a,
                  ls_odc_result_t *result)
{
    struct stat st;
    if (fstat(fd, &st) < 0)
        return -1;
    if (!(a->want_dir ? S_ISDIR(st.st_mode) : S_ISREG(st.st_mode)) ||
        (st.st_mode & a->required) != a->required || (st.st_mode & a->forbidden))
        return fail(EACCES);
    if (a->nuids)
    {
        size_t i = 0;
        while (i < a->nuids && a->uids[i] != st.st_uid)
            ++i;
        if (i == a->nuids)
            return fail(EACCES);
    }
    if (w->policy->denied)
    {
        char full[PATH_MAX];
        const char *root = w->policy->roots[w->root]->path;
        size_t n = root_length(root);
        size_t sep = n > 1 && w->length;
        size_t trail = a->want_dir && (n > 1 || w->length);
        if (n + sep + w->length + trail >= sizeof(full))
            return fail(ENAMETOOLONG);
        memcpy(full, root, n);
        if (sep)
            full[n++] = '/';
        memcpy(full + n, w->relative, w->length);
        n += w->length;
        if (trail)
            full[n++] = '/';
        full[n] = 0;
        if (w->policy->denied(full, n, w->policy->deny_arg))
            return fail(EACCES);
    }
    const char *relative = w->length ? w->relative : ".";
    size_t n = w->length ? w->length : 1;
    if (result->path)
    {
        if (n >= result->path_size)
            return fail(ENAMETOOLONG);
        memcpy(result->path, relative, n + 1);
    }
    if (a->want_dir)
        note_stat(w, &st);
    result->path_len = n;
    result->root = w->root;
    result->st = st;
    result->trusted = w->policy->check_trust && w->trusted;
    return 0;
}

static int has_dotdot(const char *p)
{
    while (*p)
    {
        while (*p == '/')
            ++p;
        size_t len = strcspn(p, "/");
        if (len == 2 && p[0] == '.' && p[1] == '.')
            return 1;
        p += len;
    }
    return 0;
}

/* Everything below a trusted tree is writable only by trusted users, so a
 * lookup without `..` is a single openat() and links there are trusted. Used
 * only without a deny check or a requested result path; result.root is the
 * starting root, which a trusted link may have led out of. */
static int trusted_open(struct walk *w, int index, const char *rest, int flags)
{
    if (select_root(w, index) < 0)
        return -1;
    size_t n = 0, rl = strlen(rest);
    const char *p = rest;
    while (*p)
    {
        while (*p == '/')
            ++p;
        size_t len = strcspn(p, "/");
        if (len && !(len == 1 && *p == '.'))
        {
            if (n + (n != 0) + len >= sizeof(w->relative))
                return fail(ENAMETOOLONG);
            if (n)
                w->relative[n++] = '/';
            memcpy(w->relative + n, p, len);
            n += len;
        }
        p += len;
    }
    w->relative[n] = 0;
    w->length = n;
    if (rl && (rest[rl - 1] == '/'
               || (rest[rl - 1] == '.' && (rl == 1 || rest[rl - 2] == '/'))))
        flags |= O_DIRECTORY;
    return openat(w->base, n ? w->relative : ".", flags | O_CLOEXEC);
}

static int walk_input(const ls_odc_policy_t *policy, const char *path, size_t len,
                      const ls_odc_access_t *access, ls_odc_result_t *result,
                      int request_path)
{
    if (!policy || !policy->roots || !policy->nroots || !policy->roots[0] ||
        !path || !len || !access || !result || (access->nuids && !access->uids) ||
        policy->links < LS_ODC_LINK_NEVER || policy->links > LS_ODC_LINK_ROOT)
        return fail(EINVAL);
    if (len >= PATH_MAX)
        return fail(ENAMETOOLONG);
    if ((request_path && *path == '/') || memchr(path, 0, len))
        return fail(EINVAL);
    ls_odc_t *cache = policy->roots[0]->cache;
    for (size_t i = 1; i < policy->nroots; ++i)
        if (!policy->roots[i] || policy->roots[i]->cache != cache)
            return fail(EINVAL);
    if (request_path)
    {
        for (size_t i = 0; i + 1 < len; ++i)
            if ((!i || path[i - 1] == '/') && path[i] == '.' && path[i + 1] == '.' &&
                (i + 2 == len || path[i + 2] == '/'))
                return fail(EACCES);
    }
    for (int attempt = 0; ; ++attempt)
    {
        struct timespec ts;
        if (clock_gettime(CLOCK_MONOTONIC, &ts) < 0)
            return -1;
        struct walk w = {.policy = policy, .now = ts.tv_sec, .base = -1,
                         .current = -1, .trusted = 1};
        char input[PATH_MAX];
        memcpy(input, path, len);
        input[len] = 0;
        /* Top-level absolute text outside every root is EXDEV, distinct from
         * a policy EACCES, so a caller can tell the two apart. Absolute link
         * targets outside the roots still return EACCES inside resolve(). */
        int index = 0;
        const char *rest = input;
        if (*input == '/')
        {
            size_t best;
            if ((index = longest_root(policy, input, &best)) < 0)
                return fail(EXDEV);
            rest = input + best;
        }
        int flags = access->want_dir ? DIR_MODE | O_DIRECTORY
                                     : O_RDONLY | O_NONBLOCK | O_NOCTTY;
        int fd = -1;
        /* The fast path cannot report a resolved target, so a caller that
         * asks for a deny check or the resolved path always gets the walker. */
        if (policy->links == LS_ODC_LINK_ALWAYS
            && policy->roots[index]->trust == LS_ODC_TRUST_TREE
            && !policy->denied && !result->path && !has_dotdot(rest))
            fd = trusted_open(&w, index, rest, flags);
        /* resolve selects the matching anchor itself for absolute text. */
        else if (*input == '/' || select_root(&w, 0) == 0)
            fd = resolve(&w, input, flags, 0);
        if (fd >= 0 && finish(&w, fd, access, result) < 0)
        {
            int err = errno;
            close(fd);
            errno = err;
            fd = -1;
        }
        int err = errno;
        release_walk(&w);
        if (fd >= 0)
            return fd;
        if (attempt || (err != EMFILE && err != ENFILE) || !cache->oldest)
            return fail(err);
        discard(cache->oldest);
    }
}

int ls_odc_walk(const ls_odc_policy_t *policy, const char *rel, size_t len,
             const ls_odc_access_t *access, ls_odc_result_t *result)
{
    return walk_input(policy, rel, len, access, result, 1);
}

int ls_odc_walk_path(const ls_odc_policy_t *policy, const char *path, size_t len,
                  const ls_odc_access_t *access, ls_odc_result_t *result)
{
    return walk_input(policy, path, len, access, result, 0);
}


int ls_odc_openat(int dirfd, const char *pName, int flags, mode_t mode,
                  uint32_t sec, struct stat *pSt)
{
    struct stat st;
    if (!pSt)
        pSt = &st;
    if (!pName || !*pName || strchr(pName, '/')
        || !strcmp(pName, ".") || !strcmp(pName, ".."))
        return fail(EINVAL);
    int fd = openat(dirfd, pName, (flags & ~O_TRUNC) | O_NOFOLLOW | O_NONBLOCK
                    | O_NOCTTY | O_CLOEXEC, mode);
    if (fd == -1)
        return errno == EMLINK ? fail(ELOOP) : -1;

    int err = 0;
    if (fstat(fd, pSt) != 0)
        err = errno;
    else if (S_ISREG(pSt->st_mode))
    {
        if (pSt->st_nlink != 1)
            err = EMLINK;
        else if ((flags & O_TRUNC) && pSt->st_size != 0)
        {
            if (ftruncate(fd, 0) != 0)
                err = errno;
            else
                pSt->st_size = 0;
        }
    }
    else if (!(sec & LS_ODC_SEC_SPECIAL) || pSt->st_uid != 0)
        err = EACCES;
    if (err)
    {
        close(fd);
        return fail(err);
    }
    if (!(flags & O_NONBLOCK))
    {
        int fl = fcntl(fd, F_GETFL);
        if (fl != -1)
            fcntl(fd, F_SETFL, fl & ~O_NONBLOCK);
    }
    return fd;
}

static int open_path(const char *path, size_t len, uint32_t sec, int want_dir)
{
    int links = sec & LS_ODC_SEC_LINK_MASK;
    if (!path || !len || memchr(path, 0, len))
        return fail(EINVAL);
    if (len >= PATH_MAX)
        return fail(ENAMETOOLONG);
    if (links == LS_ODC_LINK_ALWAYS)
    {
        char name[PATH_MAX];
        memcpy(name, path, len);
        name[len] = 0;
        if (want_dir)
            return open(name, DIR_MODE | O_DIRECTORY | O_CLOEXEC);
        int fd = open(name, O_RDONLY | O_NONBLOCK | O_NOCTTY | O_CLOEXEC);
        struct stat st;
        if (fd >= 0 && (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode)))
        {
            close(fd);
            return fail(EACCES);
        }
        return fd;
    }
    if (*path != '/')
        return fail(EINVAL);

    /* A cache without fd capacity keeps nothing open between calls. */
    struct ls_odc_s cache;
    union
    {
        ls_odc_anchor_t anchor;
        char space[sizeof(ls_odc_anchor_t) + 2];
    } root;
    memset(&cache, 0, sizeof(cache));
    memset(&root, 0, sizeof(root));
    root.anchor.cache = &cache;
    root.anchor.fd = -1;
    root.anchor.trust = LS_ODC_TRUST_ANCHOR;
    root.anchor.path[0] = '/';
    ls_odc_anchor_t *roots[1] = { &root.anchor };

    ls_odc_policy_t policy;
    memset(&policy, 0, sizeof(policy));
    policy.roots = roots;
    policy.nroots = 1;
    policy.links = links;
    ls_odc_access_t access;
    memset(&access, 0, sizeof(access));
    access.want_dir = want_dir;
    ls_odc_result_t result;
    memset(&result, 0, sizeof(result));
    return ls_odc_walk_path(&policy, path, len, &access, &result);
}

int ls_odc_open_dir(const char *path, size_t len, uint32_t sec)
{
    return open_path(path, len, sec, 1);
}

int ls_odc_open_file(const char *path, size_t len, uint32_t sec)
{
    return open_path(path, len, sec, 0);
}
