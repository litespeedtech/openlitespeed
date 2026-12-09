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
#ifndef LS_ODC_H
#define LS_ODC_H

/**
 * @file
 * Open directory cache (ODC): secure, fd-based access to files below
 * trusted directories ("anchors").
 *
 * An anchor is a directory opened by its configured path and kept open per
 * worker, revalidated at most once per CLOCK_MONOTONIC second. Its trust
 * level says what may be assumed below it:
 * - LS_ODC_TRUST_ANCHOR: only the anchor's own path is trusted (every
 *   directory above it is writable only by trusted users). Its contents may
 *   be written by an untrusted user, so every component below it is opened
 *   one at a time without following links implicitly, and links are resolved
 *   under the policy and never leave the policy's roots.
 * - LS_ODC_TRUST_TREE: the anchor and everything below it are writable only
 *   by trusted users. A lookup below it is a single openat() that follows
 *   links, when all of these hold: the ALWAYS link policy, no `..`
 *   component, no deny callback and no requested result path. Otherwise the
 *   walker resolves it exactly as for LS_ODC_TRUST_ANCHOR, so links leaving
 *   the roots are refused. A trusted tree must not contain directories or
 *   links into less trusted areas.
 *
 * The walker returns one opened object per call and checks type, mode and
 * owner on that object's fd. Writes are done by the caller with *at() calls
 * on a directory fd returned by the walker.
 *
 * A cache has a single owner thread, one filesystem namespace and one
 * credential set.
 */

#include <stddef.h>
#include <stdint.h>
#include <sys/stat.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ls_odc_s ls_odc_t;
typedef struct ls_odc_anchor_s ls_odc_anchor_t;

enum LS_ODC_TRUST
{
    LS_ODC_TRUST_ANCHOR = 0,
    LS_ODC_TRUST_TREE   = 1,
};

/* How links met during a walk are handled. OWNER follows a link whose
 * target has the same owner as the link, and any link owned by root. ROOT
 * follows only links owned by root. OWNER and ROOT read the owner and the
 * text from one handle on the link; where ls_odc_can_check_links() returns
 * 0 they refuse every link. */
enum LS_ODC_LINK
{
    LS_ODC_LINK_NEVER = 0,
    LS_ODC_LINK_ALWAYS,
    LS_ODC_LINK_OWNER,
    LS_ODC_LINK_ROOT,
};

/** @brief Returns 1 when LS_ODC_LINK_OWNER and LS_ODC_LINK_ROOT can check
 *  a link (O_PATH is available), otherwise 0. */
int ls_odc_can_check_links(void);

/* Flags for ls_odc_openat() and ls_odc_open_dir(). The low bits hold an
 * enum LS_ODC_LINK value. */
#define LS_ODC_SEC_LINK_MASK    0x3u
#define LS_ODC_SEC_SPECIAL      0x4u

/**
 * @brief Creates a cache. A zero fd_cap opens anchors afresh on each use;
 *  otherwise up to fd_cap anchor fds are retained and closed after
 *  idle_seconds without use.
 */
ls_odc_t *ls_odc_new(size_t fd_cap, uint64_t idle_seconds);

/** @brief Closes every retained fd and frees the cache and its anchors. */
void ls_odc_delete(ls_odc_t *pCache);

/**
 * @brief Registers a trusted absolute directory path with a trust level
 *  (enum LS_ODC_TRUST). The cache copies the path and opens it lazily,
 *  following links in the configured path.
 */
ls_odc_anchor_t *ls_odc_anchor_new(ls_odc_t *pCache, const char *pPath,
                                   int trust);
void ls_odc_anchor_delete(ls_odc_anchor_t *pAnchor);

/** @brief Returns the anchor's configured path. */
const char *ls_odc_anchor_path(const ls_odc_anchor_t *pAnchor);

/** @brief Returns the anchor's trust level (enum LS_ODC_TRUST). */
int ls_odc_anchor_trust(const ls_odc_anchor_t *pAnchor);

/**
 * @brief Invokes a synchronous opener with a borrowed anchor directory fd.
 *  The opener enforces the caller's path policy and returns an independent
 *  caller-owned fd, or -1 with errno. It must not close or retain the
 *  borrowed fd or reenter the cache. Descriptor exhaustion may retry once.
 */
typedef int (*ls_odc_opener_fn)(int dirfd, void *arg);
int ls_odc_with_anchor(ls_odc_anchor_t *pAnchor, ls_odc_opener_fn open_file,
                       void *arg);

typedef struct ls_odc_policy_s
{
    ls_odc_anchor_t *const *roots;  /* [0] = start; others = allowed roots */
    size_t                  nroots; /* all roots from one cache */
    int                     links;  /* enum LS_ODC_LINK */
    /* Called once with the containing root's configured path plus the
     * resolved suffix (trailing '/' for a directory). Nonzero denies.
     * Must not reenter the cache. */
    int                   (*denied)(const char *path, size_t len, void *arg);
    void                   *deny_arg;
    int                     check_trust;    /* fill ls_odc_result_t.trusted */
} ls_odc_policy_t;

typedef struct ls_odc_access_s
{
    int          want_dir;      /* an O_PATH fd where available */
    mode_t       required, forbidden;
    const uid_t *uids;          /* nuids == 0: any owner */
    size_t       nuids;
} ls_odc_access_t;

typedef struct ls_odc_result_s
{
    struct stat st;             /* of the returned fd */
    size_t      root;           /* index of the root containing the result;
                                 * for a trusted-tree fast path, the root the
                                 * lookup started from */
    char       *path;           /* optional buffer for the resolved path below
                                 * root; setting it disables the fast path */
    size_t      path_size, path_len;
    int         trusted;        /* with check_trust: 1 if the anchors used,
                                 * every directory walked below them and a
                                 * returned directory are owned by root or
                                 * this process's user and not writable by
                                 * group or others; LS_ODC_TRUST_TREE roots
                                 * count as trusted. Otherwise 0. */
} ls_odc_result_t;

/**
 * @brief Opens a request path relative to roots[0]. Absolute paths and `..`
 *  components are rejected before any filesystem access. On success returns
 *  a caller-owned fd; outputs are committed only on success.
 *  Errors: EACCES (policy), ELOOP (more than eight links), ENAMETOOLONG,
 *  ENOENT/ENOTDIR (misses), EINVAL (bad arguments).
 */
int ls_odc_walk(const ls_odc_policy_t *pPolicy, const char *pRel, size_t len,
                const ls_odc_access_t *pAccess, ls_odc_result_t *pResult);

/**
 * @brief Opens path text from configuration or a tenant file: absolute under
 *  an allowed root, or relative to roots[0]. `..` is resolved within the
 *  enclosing roots. Absolute text that no root's configured path prefixes
 *  fails with EXDEV before any filesystem access. EXDEV is only a lexical
 *  result: the same directory may be spelled differently or reached through
 *  an alias, so it does not show that the path is outside untrusted control
 *  and must not by itself permit a plain open. Every policy denial,
 *  including a link that escapes the roots, is EACCES.
 */
int ls_odc_walk_path(const ls_odc_policy_t *pPolicy, const char *pPath,
                     size_t len, const ls_odc_access_t *pAccess,
                     ls_odc_result_t *pResult);

/**
 * @brief Opens one name in dirfd without following a link at it, whatever
 *  the link bits of sec say. A regular file must have exactly one link;
 *  another file type is accepted only when sec has LS_ODC_SEC_SPECIAL and
 *  root owns it. O_TRUNC is applied after these
 *  checks. O_NONBLOCK is used for the open and cleared afterwards unless
 *  requested. pSt, if not NULL, receives the opened file's metadata.
 *  Returns a caller-owned fd, or -1 with errno: EINVAL (a name containing
 *  '/', ".", ".."), ELOOP (a link), EMLINK (a regular file with other
 *  links), EACCES (another file type), or the open/fstat/ftruncate error.
 */
int ls_odc_openat(int dirfd, const char *pName, int flags, mode_t mode,
                  uint32_t sec, struct stat *pSt);

/**
 * @brief Opens the directory named by the first len bytes of pPath, with
 *  links on the way handled by the link bits of sec. LS_ODC_LINK_ALWAYS is a
 *  plain open and also accepts a relative path. Any other rule walks an
 *  absolute path one component at a time from "/" and needs no cache.
 *  Only search permission is needed: where O_PATH exists the fd is an O_PATH
 *  handle for *at() calls, so reopen "." with O_RDONLY to list it.
 *  Returns a caller-owned directory fd, or -1 with errno: EACCES (a link the
 *  rule does not allow), EINVAL (a relative path with a stricter rule),
 *  ELOOP, ENAMETOOLONG, ENOENT or ENOTDIR.
 */
int ls_odc_open_dir(const char *pPath, size_t len, uint32_t sec);

/**
 * @brief Opens the regular file named by the first len bytes of pPath for
 *  reading, with links on the way, including at the file name, handled as
 *  in ls_odc_open_dir(). The fd has O_NONBLOCK set. Returns a caller-owned
 *  fd, or -1 with errno; another file type is EACCES.
 */
int ls_odc_open_file(const char *pPath, size_t len, uint32_t sec);

/**
 * @brief Closes idle retained fds, up to budget, using the internal
 *  monotonic clock. Returns the number closed.
 */
size_t ls_odc_on_timer(ls_odc_t *pCache, size_t budget);

/**
 * @brief Closes every retained fd. Anchors stay registered and are opened
 *  again on next use with the caller's current credentials. Call it in a
 *  child after fork() that must not use the parent's fds, and after the
 *  process changes its credentials.
 */
void ls_odc_close_fds(ls_odc_t *pCache);

#ifdef __cplusplus
}
#endif

#endif /* LS_ODC_H */
