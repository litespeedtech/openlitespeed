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
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <pwd.h>
#include <regex.h>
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


int check_root_executable(char *path)
{
    return check_root_path(path, 0, 1);
}


int check_root_protected_file(char *path)
{
    return check_root_path(path, 1, 1);
}


static int dir_is_root_protected(const struct stat *st)
{
    return S_ISDIR(st->st_mode) && st->st_uid == 0 &&
           !(st->st_mode & (S_IWGRP | S_IWOTH));
}


#define ROOT_WALK_MAX_LINKS 40

enum protected_file_use { COPY_SOURCE, ROOT_CONFIG, ROOT_EXEC };


/* Well-known programs that can run code or other commands, or load code,
 * as directed by their arguments or input, matched with an optional version
 * suffix such as python3.12 or php8.3.  Such programs are run as root only
 * through a wrapper script.  The list cannot name every such program; a
 * rule without an argument pattern trusts its program with any arguments. */
static int is_generic_interpreter(const char *name)
{
    static const char *const names[] = {
        "sh", "bash", "rbash", "dash", "ash", "ksh", "mksh", "pdksh", "zsh",
        "csh", "tcsh", "fish", "yash", "posh", "pwsh", "elvish", "xonsh",
        "busybox", "toybox", "python", "pypy", "perl", "php", "php-cli",
        "php-cgi", "php-fpm", "lsphp", "ruby", "irb", "node", "nodejs",
        "bun", "deno", "lua", "luajit", "tclsh", "wish", "expect", "guile",
        "java", "jrunscript", "jshell", "awk", "gawk", "mawk", "nawk",
        "sed", "gsed", "m4", "make", "gmake", "env", "sudo", "su",
        "runuser", "doas", "xargs", "nice", "ionice", "nohup", "timeout",
        "setsid", "stdbuf", "chroot", "chrt", "taskset", "flock", "script",
        "strace", "ltrace", "gdb", "nsenter", "unshare", "setpriv", "capsh",
        "systemd-run", "watch", "time", "screen", "tmux", "pkexec", "sg",
        "newgrp", "cgexec", "firejail", "bwrap", "unbuffer", "valgrind",
        "perf", "find", "gfind", "parallel", "rsync", "ssh", "scp", "sftp",
        "tar", "gtar", "bsdtar", "zip", "git", "vi", "vim", "nvim", "view",
        "ex", "ed", "emacs", "less", "more", "most", "man", "pg", "crontab",
        "at", "batch", "dpkg", "rpm", "apt", "apt-get", "yum", "dnf", "pip",
        "npm", "npx", "gem", "cpan", "openssl", "tcpdump", "socat", "nc",
        "ncat", "netcat"
    };
    static const char *const prefixes[] = { "ld-linux", "ld-musl", "ld.so" };
    size_t i;

    for (i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); ++i)
        if (strncmp(name, prefixes[i], strlen(prefixes[i])) == 0)
            return 1;
    for (i = 0; i < sizeof(names) / sizeof(names[0]); ++i)
    {
        size_t len = strlen(names[i]);
        if (strncmp(name, names[i], len) == 0)
        {
            const char *suffix = name + len;
            if (!*suffix)
                return 1;
            if (*suffix == '-')
                ++suffix;
            if (*suffix >= '0' && *suffix <= '9')
                return 1;
        }
    }
    return 0;
}


/* Resolve an absolute path one component at a time.  Every directory
 * traversed must be root-protected and every symlink followed root-owned.
 * The final regular file must not be group/other-writable.  A copy source
 * may be service-owned; a root config file or root executable must be owned
 * by root, and a root executable must have an execute bit and must not be an
 * interpreter.  Once those conditions hold, an unprivileged user cannot
 * redirect the path; callers additionally compare the result with the file
 * they actually open or run. */
static int walk_protected_file(const char *path, enum protected_file_use use,
                               struct stat *final)
{
    char *operation = use == ROOT_EXEC     ? (char *)"lscgid: root executable"
                    : use == ROOT_CONFIG ? (char *)"lscgid: root config file"
                                         : (char *)"lscgid: copy source";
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
        return root_path_error(operation, (char *)(path ? path : "(null)"));
    }
    if (snprintf(rest, sizeof(rest), "%s", path) >= (int)sizeof(rest))
    {
        errno = ENAMETOOLONG;
        return root_path_error(operation, (char *)path);
    }
    if (lstat("/", &st) == -1)
        return root_path_error(operation, "/");
    if (!dir_is_root_protected(&st))
        return root_path_denied(
            "lscgid: path directory is not protected", "/");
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
                    "lscgid: path is not a regular file", cur);
            }
            continue;
        }
        if (snprintf(next, sizeof(next), "%s%s%s", cur,
                     strcmp(cur, "/") ? "/" : "", comp) >=
            (int)sizeof(next))
        {
            errno = ENAMETOOLONG;
            return root_path_error(operation, (char *)path);
        }
        if (last && use == ROOT_EXEC && is_generic_interpreter(comp))
            return root_path_denied(
                "lscgid: interpreter or command launcher cannot run as "
                "root directly, use a wrapper script", next);
        if (lstat(next, &st) == -1)
            return root_path_error(operation, next);

        if (S_ISLNK(st.st_mode))
        {
            ssize_t len;
            if (st.st_uid != 0)
                return root_path_denied(
                    "lscgid: path link is not owned by root", next);
            if (++links > ROOT_WALK_MAX_LINKS)
            {
                errno = ELOOP;
                return root_path_error(operation, next);
            }
            len = readlink(next, link, sizeof(link));
            if (len <= 0)
                return root_path_error(operation, next);
            if ((size_t)len == sizeof(link))
            {
                errno = ENAMETOOLONG;
                return root_path_error(operation, next);
            }
            link[len] = 0;
            if (snprintf(next, sizeof(next), "%s%s%s", link, *p ? "/" : "",
                         p) >= (int)sizeof(next))
            {
                errno = ENAMETOOLONG;
                return root_path_error(operation, (char *)path);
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
                return root_path_error(operation, next);
            }
            if (!dir_is_root_protected(&st))
                return root_path_denied(
                    "lscgid: path directory is not protected", next);
            strcpy(cur, next);
            continue;
        }
        if (!S_ISREG(st.st_mode))
            return root_path_denied(
                "lscgid: path is not a regular file", next);
        if (st.st_mode & (S_IWGRP | S_IWOTH))
            return root_path_denied(
                "lscgid: file is writable by non-root", next);
        if (use != COPY_SOURCE && st.st_uid != 0)
            return root_path_denied("lscgid: file is not owned by root", next);
        if (use == ROOT_EXEC && !(st.st_mode & (S_IXUSR | S_IXGRP | S_IXOTH)))
            return root_path_denied(
                "lscgid: root executable is not executable", next);
        if (final)
            *final = st;
        return 0;
    }
    errno = EISDIR;
    return root_path_denied("lscgid: path is not a regular file", cur);
}


/* Executables lscgid may run as root, with any arguments, without a
 * configuration entry: the piped loggers installed by hosting control
 * panels. */
static const char *const s_builtin_root_exec[] = {
    "/usr/local/cpanel/bin/splitlogs",              /* cPanel */
    "/usr/local/psa/admin/sbin/pipelog",            /* Plesk, RHEL layout */
    "/opt/psa/admin/sbin/pipelog",                  /* Plesk, Debian layout */
    "/usr/local/ispconfig/server/scripts/vlogger",  /* ISPConfig 3 */
    "/usr/sbin/vlogger",                            /* ISPConfig 3, older */
};

typedef struct
{
    char    *path;
    int      has_args;
    regex_t  args;      /* anchored at both ends when has_args */
} root_exec_rule_t;

static root_exec_rule_t *s_root_exec_rules;
static size_t            s_root_exec_count;


static void free_root_exec_rules(void)
{
    size_t i;

    for (i = 0; i < s_root_exec_count; ++i)
    {
        free(s_root_exec_rules[i].path);
        if (s_root_exec_rules[i].has_args)
            regfree(&s_root_exec_rules[i].args);
    }
    free(s_root_exec_rules);
    s_root_exec_rules = NULL;
    s_root_exec_count = 0;
}


static const char *base_name(const char *path)
{
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}


/* Parse "<absolute path>[<blanks><regex>]" into rule.  Returns 0, -1 after
 * reporting why the line is ignored, or -2 when memory runs out. */
static int parse_root_exec_rule(char *line, const char *file, int lineno,
                                root_exec_rule_t *rule)
{
    char *args = line + strcspn(line, " \t");
    char resolved[PATH_MAX];
    char *anchored;
    int rc;

    if (*line != '/')
    {
        fprintf(stderr, "lscgid: %s:%d: not an absolute executable path, "
                "ignored\n", file, lineno);
        return -1;
    }
    if (*args)
    {
        *args++ = 0;
        args += strspn(args, " \t");
    }
    if (is_generic_interpreter(base_name(line)) ||
        (realpath(line, resolved) &&
         is_generic_interpreter(base_name(resolved))))
    {
        fprintf(stderr, "lscgid: %s:%d: %s is an interpreter or command "
                "launcher, list a wrapper script instead, ignored\n", file,
                lineno, line);
        return -1;
    }
    memset(rule, 0, sizeof(*rule));
    if (*args)
    {
        anchored = (char *)malloc(strlen(args) + 5);
        if (!anchored)
            return -2;
        sprintf(anchored, "^(%s)$", args);
        rc = regcomp(&rule->args, anchored, REG_EXTENDED);
        free(anchored);
        if (rc)
        {
            fprintf(stderr, "lscgid: %s:%d: invalid argument pattern, "
                    "ignored\n", file, lineno);
            return -1;
        }
        rule->has_args = 1;
    }
    rule->path = strdup(line);
    if (!rule->path)
    {
        if (rule->has_args)
            regfree(&rule->args);
        return -2;
    }
    return 0;
}


int rootcheck_load_root_exec_list(char *path)
{
    struct stat walked, opened;
    char line[PATH_MAX + 4096];
    int lineno = 0, rc = 0, parsed;
    FILE *fp;
    int fd;

    free_root_exec_rules();
    if (access(path, F_OK) == -1 && errno == ENOENT)
        return 0;
    rc = walk_protected_file(path, ROOT_CONFIG, &walked);
    if (rc)
        return rc;
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd == -1)
        return root_path_error("lscgid: open() root config file", path);
    if (fstat(fd, &opened) == -1 || opened.st_dev != walked.st_dev ||
        opened.st_ino != walked.st_ino)
    {
        close(fd);
        return root_path_denied(
            "lscgid: root config file changed while it was checked", path);
    }
    fp = fdopen(fd, "r");
    if (!fp)
    {
        close(fd);
        return root_path_error("lscgid: fdopen() root config file", path);
    }

    while (fgets(line, sizeof(line), fp))
    {
        size_t len = strlen(line);
        char *begin = line, *end;
        root_exec_rule_t rule, *rules;

        ++lineno;
        if (len == sizeof(line) - 1 && line[len - 1] != '\n')
        {
            int ch;
            while ((ch = fgetc(fp)) != EOF && ch != '\n')
                ;
            fprintf(stderr, "lscgid: %s:%d: line too long, ignored\n", path,
                    lineno);
            continue;
        }
        begin += strspn(begin, " \t");
        end = begin + strlen(begin);
        while (end > begin && strchr(" \t\r\n", end[-1]))
            --end;
        *end = 0;
        if (*begin == 0 || *begin == '#')
            continue;
        parsed = parse_root_exec_rule(begin, path, lineno, &rule);
        if (parsed == -2)
            goto nomem;
        if (parsed == -1)
            continue;
        rules = (root_exec_rule_t *)realloc(
            s_root_exec_rules, (s_root_exec_count + 1) * sizeof(*rules));
        if (!rules)
        {
            free(rule.path);
            if (rule.has_args)
                regfree(&rule.args);
            goto nomem;
        }
        s_root_exec_rules = rules;
        s_root_exec_rules[s_root_exec_count++] = rule;
    }
    if (ferror(fp))
    {
        rc = root_path_error("lscgid: read root config file", path);
        free_root_exec_rules();
    }
    fclose(fp);
    return rc;

nomem:
    errno = ENOMEM;
    rc = root_path_error("lscgid: root config file", path);
    free_root_exec_rules();
    fclose(fp);
    return rc;
}


/* The arguments after argv[0] joined by single spaces, or NULL when an
 * argument is empty or holds a blank or control character, so that each
 * joined string stands for exactly one argument list. */
static char *join_root_exec_args(char **argv)
{
    size_t len = 0, i;
    char *joined, *p;

    for (i = 1; argv[i]; ++i)
    {
        const unsigned char *c = (const unsigned char *)argv[i];
        if (!*c)
            return NULL;
        for (; *c; ++c)
            if (*c <= ' ' || *c == 0x7f)
                return NULL;
        len += strlen(argv[i]) + 1;
    }
    joined = (char *)malloc(len + 1);
    if (!joined)
        return NULL;
    p = joined;
    for (i = 1; argv[i]; ++i)
    {
        if (i > 1)
            *p++ = ' ';
        strcpy(p, argv[i]);
        p += strlen(p);
    }
    *p = 0;
    return joined;
}


static int root_exec_allowed(lscgid_t *cgi)
{
    const char *path = cgi->m_pCGIDir;
    char *joined = NULL;
    int joined_done = 0, allowed = 0;
    size_t i;

    for (i = 0; i < sizeof(s_builtin_root_exec) / sizeof(s_builtin_root_exec[0]);
         ++i)
        if (strcmp(path, s_builtin_root_exec[i]) == 0)
            return 1;
    for (i = 0; !allowed && i < s_root_exec_count; ++i)
    {
        root_exec_rule_t *rule = &s_root_exec_rules[i];
        regmatch_t match;

        if (strcmp(path, rule->path) != 0)
            continue;
        if (!rule->has_args)
        {
            allowed = 1;
            break;
        }
        if (!joined_done)
        {
            joined = join_root_exec_args(cgi->m_argv);
            joined_done = 1;
        }
        if (joined && regexec(&rule->args, joined, 1, &match, 0) == 0 &&
            match.rm_so == 0 && (size_t)match.rm_eo == strlen(joined))
            allowed = 1;
    }
    free(joined);
    return allowed;
}


int check_root_exec_path(lscgid_t *cgi, int use_allow_list)
{
    struct stat walked, actual;
    char *path = cgi->m_pCGIDir;
    int rc;

    if (geteuid() != 0 || cgi->m_data.m_uid != 0)
        return 0;
    if (!use_allow_list)
        return check_root_executable(path);
    if (*path != '/' || !root_exec_allowed(cgi))
        return root_path_denied(
            "lscgid: command is not allowed to run as root", path);
    rc = walk_protected_file(path, ROOT_EXEC, &walked);
    if (rc)
        return rc;
    if (stat(path, &actual) == -1)
        return root_path_error("lscgid: stat() root executable", path);
    if (actual.st_dev != walked.st_dev || actual.st_ino != walked.st_ino)
        return root_path_denied(
            "lscgid: root executable changed while it was checked", path);
    return 0;
}


/* Copy failures skip only that source, so keep them out of the request's
 * client-error callback while retaining the stderr diagnostic. */
int check_root_copy_source(char *path)
{
    rootcheck_error_cb saved = s_error_callback;
    int rc;

    s_error_callback = NULL;
    rc = walk_protected_file(path, COPY_SOURCE, NULL);
    s_error_callback = saved;
    return rc;
}


int check_root_copy_source_fd(char *path, int fd)
{
    rootcheck_error_cb saved = s_error_callback;
    struct stat walked, opened;
    int rc;

    s_error_callback = NULL;
    rc = walk_protected_file(path, COPY_SOURCE, &walked);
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
