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

#include "rootcheck.h"

#include <errno.h>
#include <grp.h>
#include <limits.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static rootcheck_error_cb s_error_callback;


void rootcheck_set_error_callback(rootcheck_error_cb callback)
{
    s_error_callback = callback;
}


/* Use the account's supplementary groups when gid is its primary group.
 * NSS lookup/initgroups failures fall back to gid alone; setgroups failure
 * remains fatal so no groups inherited from the root process survive. */
int rootcheck_set_account_groups(uid_t uid, gid_t gid)
{
    struct passwd pwd, *pw = NULL;
    char buf[4096];
    int lookup_rc;

    lookup_rc = getpwuid_r(uid, &pwd, buf, sizeof(buf), &pw);
    if (lookup_rc)
        fprintf(stderr, "lscgid: getpwuid_r(%u): %s, using gid %u alone\n",
                (unsigned)uid, strerror(lookup_rc), (unsigned)gid);
    else if (pw && pw->pw_gid == gid)
    {
        if (initgroups(pw->pw_name, gid) == 0)
            return 0;
        fprintf(stderr, "lscgid: initgroups(%s, %u): %s, using gid %u "
                "alone\n", pw->pw_name, (unsigned)gid, strerror(errno),
                (unsigned)gid);
    }
    return setgroups(1, &gid);
}


int rootcheck_env_is_dangerous(const char *env)
{
    static const char *const exact_names[] = {
        "BASH_ENV=", "BASHOPTS=", "ENV=", "GCONV_PATH=",
        "GLIBC_TUNABLES=", "HOSTALIASES=", "IFS=", "JAVA_TOOL_OPTIONS=",
        "JDK_JAVA_OPTIONS=", "LOCPATH=", "MALLOC_TRACE=", "NLSPATH=",
        "NODE_OPTIONS=", "NODE_PATH=", "PERL5DB=", "PERL5LIB=",
        "PERL5OPT=", "PERLLIB=", "PHP_INI_SCAN_DIR=", "PHPRC=", "PS4=",
        "PYTHONHOME=", "PYTHONINSPECT=", "PYTHONPATH=", "PYTHONSTARTUP=",
        "PYTHONUSERBASE=", "PYTHONWARNINGS=", "RESOLV_HOST_CONF=",
        "RUBYLIB=", "RUBYOPT=", "SHELLOPTS=", "_JAVA_OPTIONS="
    };
    size_t i;

    /* The dynamic linker recognizes several LD_* controls, so keep the
     * prefix rule rather than maintaining an incomplete exact-name list. */
    if (strncmp(env, "LD_", 3) == 0)
        return 1;
    for (i = 0; i < sizeof(exact_names) / sizeof(exact_names[0]); ++i)
    {
        size_t len = strlen(exact_names[i]);
        if (strncmp(env, exact_names[i], len) == 0)
            return 1;
    }
    return 0;
}


static int root_path_error(char *operation, char *path)
{
    int error = errno;
    if (s_error_callback)
        s_error_callback(operation, path);
    else
        fprintf(stderr, "%s: %s: %s\n", operation, path, strerror(error));
    if (error == ENOENT)
        return 404;
    if (error == EACCES)
        return 403;
    return 500;
}


static int root_path_denied(char *reason, char *path)
{
    errno = EACCES;
    if (s_error_callback)
        s_error_callback(reason, path);
    else
        fprintf(stderr, "%s: %s: %s\n", reason, path, strerror(errno));
    return 403;
}


static int check_root_parent(char *path, char *stat_operation,
                             char *denied_reason)
{
    struct stat st;
    char *parent = ".";
    char *restore = NULL;
    char saved = 0;
    char *slash = strrchr(path, '/');

    if (slash)
    {
        parent = path;
        restore = (slash == path) ? slash + 1 : slash;
        saved = *restore;
        *restore = 0;
    }

    int rc = 0;
    if (stat(parent, &st) == -1)
        rc = root_path_error(stat_operation, parent);
    else if (!S_ISDIR(st.st_mode) || st.st_uid != 0 ||
             (st.st_mode & (S_IWGRP | S_IWOTH)))
        rc = root_path_denied(denied_reason, parent);

    if (restore)
        *restore = saved;
    return rc;
}


static int check_root_path(char *path, int protected_file, int require_root_owner)
{
    struct stat st;
    int rc;
    char *target;

    if (lstat(path, &st) == -1)
        return root_path_error(
            protected_file ? "lscgid: lstat() root-protected file"
                           : "lscgid: lstat() executable",
            path);

    if (st.st_uid != 0 && (require_root_owner || S_ISLNK(st.st_mode)))
        return root_path_denied(
            protected_file
                ? (S_ISLNK(st.st_mode)
                    ? "lscgid: protected file link is not owned by root"
                    : "lscgid: protected file is not owned by root")
                : (S_ISLNK(st.st_mode)
                    ? "lscgid: root executable link is not owned by root"
                    : "lscgid: root executable is not owned by root"),
            path);
    if (!S_ISLNK(st.st_mode) && (st.st_mode & (S_IWGRP | S_IWOTH)))
        return root_path_denied(
            protected_file
                ? "lscgid: protected file is writable by non-root"
                : "lscgid: root executable is writable by non-root",
            path);
    if (protected_file && !S_ISLNK(st.st_mode) && !S_ISREG(st.st_mode))
        return root_path_denied(
            "lscgid: protected file is not a regular file", path);

    rc = check_root_parent(
        path,
        protected_file ? "lscgid: stat() protected file directory"
                       : "lscgid: stat() executable directory",
        protected_file ? "lscgid: protected file directory is not protected"
                       : "lscgid: root executable directory is not protected");
    if (rc || !S_ISLNK(st.st_mode))
        return rc;

    target = realpath(path, NULL);
    if (!target)
        return root_path_error(
            protected_file ? "lscgid: realpath() protected file link"
                           : "lscgid: realpath() executable link",
            path);

    if (stat(target, &st) == -1)
        rc = root_path_error(
            protected_file ? "lscgid: stat() protected file link target"
                           : "lscgid: stat() executable link target",
            target);
    else if (require_root_owner && st.st_uid != 0)
        rc = root_path_denied(
            protected_file
                ? "lscgid: protected file link target is not owned by root"
                : "lscgid: root executable link target is not owned by root",
            target);
    else if (st.st_mode & (S_IWGRP | S_IWOTH))
        rc = root_path_denied(
            protected_file
                ? "lscgid: protected file link target is writable by non-root"
                : "lscgid: root executable link target is writable by non-root",
            target);
    else if (protected_file && !S_ISREG(st.st_mode))
        rc = root_path_denied(
            "lscgid: protected file link target is not a regular file",
            target);
    else
        rc = check_root_parent(
            target,
            protected_file ? "lscgid: stat() protected target directory"
                           : "lscgid: stat() executable directory",
            protected_file
                ? "lscgid: protected target directory is not protected"
                : "lscgid: root executable directory is not protected");
    free(target);
    return rc;
}


int check_root_exec_path(lscgid_t *cgi)
{
    if (geteuid() != 0 || cgi->m_data.m_uid != 0)
        return 0;
    return check_root_executable(cgi->m_pCGIDir);
}


int check_root_executable(char *path)
{
    return check_root_path(path, 0, 1);
}


int check_root_protected_file(char *path)
{
    return check_root_path(path, 1, 1);
}


static int copy_dir_is_root_protected(const struct stat *st)
{
    return S_ISDIR(st->st_mode) && st->st_uid == 0 &&
           !(st->st_mode & (S_IWGRP | S_IWOTH));
}


#define COPY_WALK_MAX_LINKS 40

/* Resolve an absolute copy source one component at a time.  Every directory
 * traversed must be root-protected and every symlink followed root-owned.
 * The final regular file may be service-owned, but not group/other-writable.
 * Once those conditions hold, an unprivileged user cannot redirect the path;
 * callers additionally compare the result with the fd they actually read. */
static int walk_copy_source(const char *path, struct stat *final)
{
    char cur[PATH_MAX];
    char rest[PATH_MAX];
    char next[PATH_MAX];
    char link[PATH_MAX];
    struct stat st;
    int links = 0;
    char *p;

    if (!path || *path != '/')
    {
        errno = EINVAL;
        return root_path_error("lscgid: copy source is not absolute",
                               (char *)(path ? path : "(null)"));
    }
    if (snprintf(rest, sizeof(rest), "%s", path) >= (int)sizeof(rest))
    {
        errno = ENAMETOOLONG;
        return root_path_error("lscgid: copy source", (char *)path);
    }
    if (lstat("/", &st) == -1)
        return root_path_error("lscgid: lstat() copy source directory", "/");
    if (!copy_dir_is_root_protected(&st))
        return root_path_denied(
            "lscgid: copy source directory is not protected", "/");
    strcpy(cur, "/");

    p = rest;
    while (1)
    {
        char *comp;
        int last = 1;

        while (*p == '/')
            ++p;
        if (!*p)
            break;
        comp = p;
        while (*p && *p != '/')
            ++p;
        if (*p)
        {
            const char *q;
            *p++ = 0;
            q = p;
            while (*q == '/')
                ++q;
            last = !*q;
        }
        if (!strcmp(comp, "."))
            continue;
        if (!strcmp(comp, ".."))
        {
            char *slash = strrchr(cur, '/');
            if (slash && slash != cur)
                *slash = 0;
            else
                strcpy(cur, "/");
            if (last)
            {
                errno = EISDIR;
                return root_path_denied(
                    "lscgid: copy source is not a regular file", cur);
            }
            continue;
        }
        if (snprintf(next, sizeof(next), "%s%s%s", cur,
                     strcmp(cur, "/") ? "/" : "", comp) >=
            (int)sizeof(next))
        {
            errno = ENAMETOOLONG;
            return root_path_error("lscgid: copy source", (char *)path);
        }
        if (lstat(next, &st) == -1)
            return root_path_error("lscgid: lstat() copy source", next);

        if (S_ISLNK(st.st_mode))
        {
            ssize_t len;
            if (st.st_uid != 0)
                return root_path_denied(
                    "lscgid: copy source link is not owned by root", next);
            if (++links > COPY_WALK_MAX_LINKS)
            {
                errno = ELOOP;
                return root_path_error("lscgid: copy source", next);
            }
            len = readlink(next, link, sizeof(link) - 1);
            if (len <= 0)
                return root_path_error("lscgid: readlink() copy source", next);
            link[len] = 0;
            if (snprintf(next, sizeof(next), "%s%s%s", link, *p ? "/" : "",
                         p) >= (int)sizeof(next))
            {
                errno = ENAMETOOLONG;
                return root_path_error("lscgid: copy source", (char *)path);
            }
            strcpy(rest, next);
            p = rest;
            if (*link == '/')
                strcpy(cur, "/");
            continue;
        }
        if (!last)
        {
            if (!S_ISDIR(st.st_mode))
            {
                errno = ENOTDIR;
                return root_path_error("lscgid: copy source", next);
            }
            if (!copy_dir_is_root_protected(&st))
                return root_path_denied(
                    "lscgid: copy source directory is not protected", next);
            strcpy(cur, next);
            continue;
        }
        if (!S_ISREG(st.st_mode))
            return root_path_denied(
                "lscgid: copy source is not a regular file", next);
        if (st.st_mode & (S_IWGRP | S_IWOTH))
            return root_path_denied(
                "lscgid: copy source is writable by non-root", next);
        if (final)
            *final = st;
        return 0;
    }
    errno = EISDIR;
    return root_path_denied("lscgid: copy source is not a regular file", cur);
}


/* Copy failures skip only that source, so keep them out of the request's
 * client-error callback while retaining the stderr diagnostic. */
int check_root_copy_source(char *path)
{
    rootcheck_error_cb saved = s_error_callback;
    int rc;

    s_error_callback = NULL;
    rc = walk_copy_source(path, NULL);
    s_error_callback = saved;
    return rc;
}


int check_root_copy_source_fd(char *path, int fd)
{
    rootcheck_error_cb saved = s_error_callback;
    struct stat walked, opened;
    int rc;

    s_error_callback = NULL;
    rc = walk_copy_source(path, &walked);
    if (!rc)
    {
        if (fstat(fd, &opened) == -1)
            rc = root_path_error("lscgid: fstat() open copy source", path);
        else if (opened.st_dev != walked.st_dev ||
                 opened.st_ino != walked.st_ino)
            rc = root_path_denied(
                "lscgid: copy source changed while it was checked", path);
    }
    s_error_callback = saved;
    return rc;
}


int check_root_protected_directory(char *path)
{
    struct stat st;

    if (lstat(path, &st) == -1)
        return root_path_error(
            "lscgid: lstat() root-protected directory", path);
    if (!S_ISDIR(st.st_mode) || st.st_uid != 0 ||
        (st.st_mode & (S_IWGRP | S_IWOTH)))
        return root_path_denied(
            "lscgid: root-protected directory is not protected", path);
    return check_root_parent(
        path, "lscgid: stat() protected directory parent",
        "lscgid: protected directory parent is not protected");
}
