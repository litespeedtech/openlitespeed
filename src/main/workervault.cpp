/*****************************************************************************
*    Open LiteSpeed is an open source HTTP server.                           *
*    Copyright (C) 2013 - 2022  LiteSpeed Technologies, Inc.                 *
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
#include "workervault.h"

#include <util/autostr.h>
#include <util/autobuf.h>
#include <util/gpointerlist.h>
#include <util/hashstringmap.h>
#include <lsr/ls_fcntl.h>

#include <errno.h>
#include <stdio.h>
#include <string.h>

#if defined(__linux__)
#include <dirent.h>
#include <limits.h>
#include <sched.h>
#include <stdlib.h>
#include <sys/mount.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <signal.h>
#include <pwd.h>
#include <sys/stat.h>
#include <unistd.h>

namespace
{
class Fd
{
    int m_fd;
    Fd(const Fd &);
    Fd &operator=(const Fd &);
public:
    explicit Fd(int fd = -1) : m_fd(fd) {}
    ~Fd() { if (m_fd != -1) close(m_fd); }
    int get() const { return m_fd; }
    int release() { int fd = m_fd; m_fd = -1; return fd; }
    void reset(int fd) { if (m_fd != -1) close(m_fd); m_fd = fd; }
};

struct Rule
{
    AutoStr2 source, dest;
    bool directory, optional;
    unsigned line;
};

struct DataOwner
{
    AutoStr2 prefix;
    uid_t uid;
};

struct Root
{
    AutoStr2 path;
    struct stat st;
};

static AutoStr2 join(const AutoStr2 &a, const AutoStr2 &b,
                     const AutoStr2 &c = "")
{
    AutoStr2 result(a);
    result.append(b.c_str(), b.len());
    result.append(c.c_str(), c.len());
    return result;
}

static bool beneath(const AutoStr2 &path, const AutoStr2 &root)
{
    return path.len() > root.len()
        && !memcmp(path.c_str(), root.c_str(), root.len()) && path.c_str()[root.len()] == '/';
}

static bool validPath(const AutoStr2 &path)
{
    if (!path.len() || path.c_str()[0] != '/' || path.len() >= PATH_MAX)
        return false;
    const char *p = path.c_str() + 1;
    while (*p)
    {
        const char *end = strchr(p, '/');
        if (!end) end = p + strlen(p);
        if (end == p || (end - p == 1 && *p == '.')
            || (end - p == 2 && p[0] == '.' && p[1] == '.'))
            return false;
        p = *end ? end + 1 : end;
    }
    return path == "/" || path.c_str()[path.len() - 1] != '/';
}

static AutoStr2 fdPath(int fd)
{
    char buf[64];
    snprintf(buf, sizeof(buf), "/proc/self/fd/%d", fd);
    return buf;
}

static bool protectedObject(const struct stat &st, uid_t owner,
                            bool intermediate)
{
    if (st.st_uid != 0 && st.st_uid != owner)
        return false;
    if (S_ISLNK(st.st_mode))
        return true;
    // Permit traversal of root-owned sticky directories such as /tmp.
    if (intermediate && S_ISDIR(st.st_mode) && st.st_uid == 0
        && (st.st_mode & S_ISVTX))
        return true;
    return !(st.st_mode & 0022);
}

// Resolve links while validating every original AND resolved component. O_PATH
// pins each object without blocking on a FIFO or opening a device as root.
static int openProtected(const AutoStr2 &path, uid_t owner,
                         AutoStr2 &resolved,
                         const TPointerList<DataOwner> *dataOwners = NULL,
                         bool *serviceOwned = NULL)
{
    Fd parent(open("/", O_PATH | O_DIRECTORY | O_CLOEXEC));
    if (parent.get() == -1) return -1;
    resolved = "/";
    AutoStr2 pending = path;
    AutoStr2 trustedPrefix("");
    unsigned links = 0;
    while (pending.len())
    {
        const char *start = pending.c_str();
        while (*start == '/') ++start;
        if (!*start) break;
        const char *end = strchr(start, '/');
        if (!end) end = start + strlen(start);
        AutoStr2 part(start, end - start);
        AutoStr2 rest(end);
        pending = rest;
        if (part == ".") continue;
        Fd next(openat(parent.get(), part.c_str(), O_PATH | O_NOFOLLOW | O_CLOEXEC));
        if (next.get() == -1) return -1;
        struct stat st;
        if (fstat(next.get(), &st) == -1) return -1;
        AutoStr2 candidate = resolved;
        if (part == "..")
        {
            const char *slash = strrchr(resolved.c_str(), '/');
            candidate.setStr(resolved.c_str(), slash == resolved.c_str()
                             ? 1 : slash - resolved.c_str());
        }
        else
            candidate = join(resolved, resolved == "/" ? "" : "/", part);
        uid_t allowed = owner;
        if (dataOwners && st.st_uid != 0)
        {
            for (TPointerList<DataOwner>::const_iterator it = dataOwners->begin(),
                 end = dataOwners->end(); it != end; ++it)
                if (st.st_uid == (*it)->uid
                    && (candidate == (*it)->prefix || beneath(candidate, (*it)->prefix)))
                {
                    allowed = (*it)->uid;
                    if (!trustedPrefix.len()) trustedPrefix = (*it)->prefix;
                    if (serviceOwned) *serviceOwned = true;
                    break;
                }
        }
        if (!protectedObject(st, allowed, pending.len()))
        {
            errno = EACCES;
            return -1;
        }
        if (S_ISLNK(st.st_mode))
        {
            if (++links > 40) { errno = ELOOP; return -1; }
            char target[PATH_MAX];
            ssize_t len = readlinkat(next.get(), "", target, sizeof(target));
            if (len <= 0 || len == sizeof(target))
            { errno = ENAMETOOLONG; return -1; }
            pending = join(AutoStr2(target, len), pending);
            if (target[0] == '/')
            {
                parent.reset(open("/", O_PATH | O_DIRECTORY | O_CLOEXEC));
                if (parent.get() == -1) return -1;
                resolved = "/";
            }
            continue;
        }
        if (pending.len() && !S_ISDIR(st.st_mode))
        { errno = ENOTDIR; return -1; }
        resolved = candidate;
        parent.reset(next.release());
    }
    // A service may replace links within its directory. Never let that make
    // the root builder copy an unrelated root-only source outside its scope.
    if (trustedPrefix.len() && !(resolved == trustedPrefix)
        && !beneath(resolved, trustedPrefix))
    {
        errno = EACCES;
        return -1;
    }
    return parent.release();
}

static int readable(int pathFd, bool directory)
{
    return open(fdPath(pathFd).c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK
                | (directory ? O_DIRECTORY : 0));
}

static bool unchanged(const struct stat &a, const struct stat &b)
{
    return a.st_dev == b.st_dev && a.st_ino == b.st_ino
        && a.st_mode == b.st_mode && a.st_uid == b.st_uid && a.st_gid == b.st_gid
        && a.st_size == b.st_size
        && a.st_mtim.tv_sec == b.st_mtim.tv_sec
        && a.st_mtim.tv_nsec == b.st_mtim.tv_nsec
        && a.st_ctim.tv_sec == b.st_ctim.tv_sec
        && a.st_ctim.tv_nsec == b.st_ctim.tv_nsec;
}

// Only used beneath the private staging directory, never on host destinations.
static int makeDirs(int root, const AutoStr2 &path)
{
    Fd dir(dup(root));
    const char *p = path.c_str();
    while (*p == '/') ++p;
    while (*p)
    {
        const char *end = strchr(p, '/');
        if (!end) end = p + strlen(p);
        AutoStr2 part(p, end - p);
        if (mkdirat(dir.get(), part.c_str(), 0755) == -1 && errno != EEXIST)
            return -1;
        int next = openat(dir.get(), part.c_str(), O_RDONLY | O_DIRECTORY
                          | O_NOFOLLOW | O_CLOEXEC);
        if (next == -1) return -1;
        dir.reset(next);
        p = *end ? end + 1 : end;
    }
    return dir.release();
}

static void removeTree(int parent, const char *name)
{
    int fd = openat(parent, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd == -1) { unlinkat(parent, name, 0); return; }
    fchmod(fd, 0700);
    DIR *dir = fdopendir(fd);
    if (!dir) { close(fd); return; }
    struct dirent *entry;
    while ((entry = readdir(dir)))
    {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
        removeTree(fd, entry->d_name);
    }
    closedir(dir);
    unlinkat(parent, name, AT_REMOVEDIR);
}

// Serialize individual fields rather than struct stat padding. Policy/stamp
// identity and nanosecond timestamps make touch/replacement explicit rebuilds.
static int appendStamp(AutoBuf &key, const struct stat &st)
{
    char fields[320];
    int n = snprintf(fields, sizeof(fields),
                     "%llu %llu %u %u %u %lld %lld %ld %lld %ld\n",
                     (unsigned long long)st.st_dev, (unsigned long long)st.st_ino,
                     (unsigned)st.st_mode, (unsigned)st.st_uid, (unsigned)st.st_gid,
                     (long long)st.st_size, (long long)st.st_mtim.tv_sec,
                     st.st_mtim.tv_nsec, (long long)st.st_ctim.tv_sec,
                     st.st_ctim.tv_nsec);
    return key.append(fields, n);
}

static int writeAll(int fd, const char *p, int length)
{
    const char *end = p + length;
    while (p != end)
    {
        ssize_t n = write(fd, p, end - p);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        p += n;
    }
    return 0;
}

static bool forbiddenRoot(const AutoStr2 &path)
{
    static const char *const paths[] = {
        "/", "/usr", "/usr/local", "/lib", "/lib64", "/usr/lib", "/usr/lib64",
        "/proc", "/sys", "/dev", "/run", "/var", "/tmp", "/home", NULL
    };
    for (const char *const *p = paths; *p; ++p)
        if (path == *p) return true;
    return false;
}
}
#endif

struct WorkerVault::Impl
{
    AutoStr2 error, generation;
    AutoBuf report;
#if defined(__linux__)
    TPointerList<Rule> rules;
    TPointerList<Root> roots;
    HashStringMap<AutoStr2 *> destinations;
    size_t bytes, entries;
    int stageFd;
    Fd lease;
    uid_t workerUid;
    TPointerList<DataOwner> dataOwners;
    AutoBuf cacheKey;
    unsigned line;
    Impl() : error(""), generation(""), bytes(0), entries(0), stageFd(-1),
             workerUid((uid_t)-1), line(0) {}
    ~Impl()
    {
        rules.release_objects();
        roots.release_objects();
        dataOwners.release_objects();
        destinations.release_objects();
    }
    int fail(const AutoStr2 &operation, const AutoStr2 &path)
    {
        char message[PATH_MAX + 512];
        snprintf(message, sizeof(message), "line %u: %s '%s': %s", line,
                 operation.c_str(), path.c_str(), strerror(errno));
        error = message;
        return -1;
    }
    int reject(const AutoStr2 &operation, const AutoStr2 &path)
    { errno = EINVAL; return fail(operation, path); }
    int parse(const char *policy, uid_t owner);
    int plan(const char *storage);
    int finishCacheKey(const char *policy, uid_t owner);
    bool matchesCache(int directory);
    int populate();
    int copy(const AutoStr2 &source, const AutoStr2 &dest,
             dev_t device, unsigned depth, bool child);
    int mountRoots();
#else
    Impl() : error(""), generation("") {}
#endif
};

WorkerVault::WorkerVault() : m_impl(new Impl) {}
WorkerVault::~WorkerVault() { delete m_impl; }
const char *WorkerVault::error() const { return m_impl->error.c_str(); }
const char *WorkerVault::report() const
{
    m_impl->report.append('\0');
    m_impl->report.pop_back();
    return m_impl->report.begin();
}
const char *WorkerVault::generation() const { return m_impl->generation.c_str(); }
unsigned WorkerVault::rootCount() const
{
#if defined(__linux__)
    return m_impl->roots.size();
#else
    return 0;
#endif
}

#if defined(__linux__)
int WorkerVault::Impl::parse(const char *policy, uid_t owner)
{
    AutoStr2 resolved;
    Fd path(openProtected(policy, owner, resolved));
    if (path.get() == -1) return fail("open policy", policy);
    struct stat before, after;
    if (fstat(path.get(), &before) == -1) return fail("stat policy", policy);
    if (!S_ISREG(before.st_mode) || before.st_size <= 0 || before.st_size > 262144)
        return reject("policy must be a regular file of 1..262144 bytes", policy);
    Fd fd(readable(path.get(), false));
    if (fd.get() == -1) return fail("read policy", policy);
    AutoBuf text;
    char buffer[4096];
    ssize_t n;
    while ((n = read(fd.get(), buffer, sizeof(buffer))) != 0)
    {
        if (n < 0) { if (errno == EINTR) continue; return fail("read policy", policy); }
        if (text.append(buffer, n) == -1) return fail("read policy", policy);
        if (text.size() > 262144 || memchr(buffer, 0, n))
            return reject("invalid or oversized policy", policy);
    }
    if (fstat(fd.get(), &after) == -1 || !unchanged(before, after))
        return reject("policy changed while reading", policy);
    // Increment this format version when skeleton-building semantics change.
    if (cacheKey.append("WorkerVault 1\n") == -1
        || appendStamp(cacheKey, before) == -1
        || cacheKey.append(text.begin(), text.size()) == -1
        || cacheKey.append("\0", 1) == -1)
        return fail("record policy cache key", policy);
    const char *p = text.begin(), *end = p + text.size();
    while (p < end)
    {
        ++line;
        const char *eol = (const char *)memchr(p, '\n', end - p);
        if (!eol) eol = end;
        if (eol - p > 8192) return reject("policy line too long", policy);
        AutoStr2 args[3];
        unsigned argc = 0;
        while (p < eol)
        {
            while (p < eol && (*p == ' ' || *p == '\t' || *p == '\r')) ++p;
            if (p == eol || *p == '#') break;
            char quote = (*p == '\'' || *p == '"') ? *p++ : 0;
            const char *begin = p;
            if (quote)
            {
                while (p < eol && *p != quote) ++p;
                if (p == eol) return reject("unclosed quote", policy);
            }
            else
                while (p < eol && *p != ' ' && *p != '\t' && *p != '\r') ++p;
            if (argc == 3) return reject("extra argument", policy);
            args[argc++].setStr(begin, p - begin);
            if (quote)
            {
                ++p;
                if (p < eol && *p != ' ' && *p != '\t' && *p != '\r' && *p != '#')
                    return reject("characters after quote", policy);
            }
        }
        p = eol == end ? end : eol + 1;
        if (!argc) continue;
        Rule rule;
        rule.line = line;
        const AutoStr2 &op = args[argc - 1];
        if (op == "data-owner" || op == "data-owner-try")
        {
            if (argc != 3 || !validPath(args[0]) || args[0] == "/")
                return reject("expected source-prefix account data-owner[-try]", policy);
            errno = 0;
            struct passwd *pw = getpwnam(args[1].c_str());
            if (!pw)
            {
                if (op == "data-owner-try"
                    && (!errno || errno == ENOENT || errno == ESRCH))
                {
                    report.append(join("skip absent data owner ", args[1], "\n").c_str());
                    continue;
                }
                return reject("unknown data owner", args[1]);
            }
            if (pw->pw_uid == workerUid)
                return reject("data owner must differ from worker UID", args[1]);
            DataOwner owner;
            owner.prefix = args[0];
            owner.uid = pw->pw_uid;
            DataOwner *added = new DataOwner(owner);
            if (dataOwners.push_back(added) == -1)
            {
                delete added;
                errno = ENOMEM;
                return fail("record owner", policy);
            }
            if (dataOwners.size() > 32) return reject("too many data owners", policy);
            continue;
        }
        rule.directory = op == "dir" || op == "dir-try";
        rule.optional = op == "dir-try" || op == "copy-try";
        if ((rule.directory && argc != 2)
            || (!rule.directory && (argc != 3 || (!(op == "copy") && !(op == "copy-try")))))
            return reject("expected destination dir[-try] or source destination copy[-try]", policy);
        rule.dest = args[rule.directory ? 0 : 1];
        if (!rule.directory) rule.source = args[0];
        if (!validPath(rule.dest) || (!rule.directory && !validPath(rule.source)))
            return reject("expected absolute path without dot components", policy);
        Rule *added = new Rule(rule);
        if (rules.push_back(added) == -1)
        {
            delete added;
            errno = ENOMEM;
            return fail("record rule", policy);
        }
        if (rules.size() > 1024) return reject("too many rules", policy);
    }
    return 0;
}

int WorkerVault::Impl::plan(const char *storage)
{
    // Directory aliases are resolved before any source is hidden.
    for (TPointerList<Rule>::iterator it = rules.begin(),
         end = rules.end(); it != end; ++it)
    {
        if (!(*it)->directory) continue;
        line = (*it)->line;
        AutoStr2 resolved;
        Fd fd(openProtected((*it)->dest, 0, resolved));
        if (fd.get() == -1)
        {
            if ((*it)->optional && errno == ENOENT)
            {
                report.append(join("skip absent directory ", (*it)->dest, "\n").c_str());
                continue;
            }
            return fail("resolve replacement directory", (*it)->dest);
        }
        Root root;
        root.path = resolved;
        if (fstat(fd.get(), &root.st) == -1) return fail("stat directory", resolved);
        if (!S_ISDIR(root.st.st_mode) || forbiddenRoot(resolved)
            || resolved == storage || beneath(storage, resolved)
            || beneath(resolved, storage))
            return reject("unsafe replacement directory", resolved);
        bool found = false;
        for (TPointerList<Root>::iterator r = roots.begin(),
             end = roots.end(); r != end; ++r)
        {
            if ((*r)->path == resolved) { found = true; break; }
            if (beneath((*r)->path, resolved) || beneath(resolved, (*r)->path))
                return reject("overlapping replacement roots", resolved);
        }
        if (!found)
        {
            Root *added = new Root(root);
            if (roots.push_back(added) == -1)
            {
                delete added;
                errno = ENOMEM;
                return fail("record root", resolved);
            }
            report.append(join("replace directory ", resolved, "\n").c_str());
        }
        if (roots.size() > 128) return reject("too many replacement roots", resolved);
    }
    if (roots.empty()) return reject("no effective replacement directories", "policy");
    for (TPointerList<Rule>::iterator it = rules.begin(),
         end = rules.end(); it != end; ++it)
    {
        if ((*it)->directory) continue;
        line = (*it)->line;
        bool found = false;
        for (TPointerList<Rule>::const_iterator d = rules.begin(),
             end = rules.end(); d != end; ++d)
        {
            if (!(*d)->directory || !beneath((*it)->dest, (*d)->dest)) continue;
            AutoStr2 resolved;
            Fd fd(openProtected((*d)->dest, 0, resolved));
            if (fd.get() == -1) continue;
            (*it)->dest = join(resolved, (*it)->dest.c_str() + (*d)->dest.len());
            found = true;
            break;
        }
        if (!found) return reject("copy destination must be below an effective dir rule", (*it)->dest);
        for (TPointerList<Rule>::const_iterator other = rules.begin(); other != it; ++other)
            if (!(*other)->directory && ((*other)->dest == (*it)->dest
                || beneath((*other)->dest, (*it)->dest) || beneath((*it)->dest, (*other)->dest)))
                return reject("overlapping copy destinations", (*it)->dest);
    }
    return 0;
}

int WorkerVault::Impl::finishCacheKey(const char *policy, uid_t owner)
{
    char fields[160];
    int n = snprintf(fields, sizeof(fields), "%u %u\n", (unsigned)owner,
                     (unsigned)workerUid);
    if (cacheKey.append(fields, n) == -1) return fail("record cache key", policy);
    for (TPointerList<DataOwner>::const_iterator it = dataOwners.begin(),
         end = dataOwners.end(); it != end; ++it)
    {
        n = snprintf(fields, sizeof(fields), "%u\n", (unsigned)(*it)->uid);
        if (cacheKey.append(fields, n) == -1) return fail("record data owner", policy);
    }
    for (TPointerList<Root>::const_iterator it = roots.begin(),
         end = roots.end(); it != end; ++it)
    {
        const struct stat &st = (*it)->st;
        n = snprintf(fields, sizeof(fields), "%llu %llu %u %u\n",
                     (unsigned long long)st.st_dev, (unsigned long long)st.st_ino,
                     (unsigned)st.st_mode, (unsigned)st.st_gid);
        if (cacheKey.append((*it)->path.c_str(), (*it)->path.len() + 1) == -1
            || cacheKey.append(fields, n) == -1)
            return fail("record replacement root", (*it)->path);
    }
    AutoStr2 stamp = join(policy, ".stamp"), resolved;
    if (!validPath(stamp)) return reject("invalid rebuild stamp path", stamp);
    Fd fd(openProtected(stamp, owner, resolved));
    if (fd.get() == -1)
    {
        if (errno != ENOENT) return fail("open rebuild stamp", stamp);
        if (cacheKey.append("no stamp\n") == -1) return fail("record stamp", stamp);
        return 0;
    }
    struct stat st;
    if (fstat(fd.get(), &st) == -1) return fail("stat rebuild stamp", stamp);
    if (!S_ISREG(st.st_mode)) return reject("rebuild stamp must be a regular file", stamp);
    if (appendStamp(cacheKey, st) == -1) return fail("record stamp", stamp);
    return 0;
}

bool WorkerVault::Impl::matchesCache(int directory)
{
    struct stat st;
    if (fstat(directory, &st) == -1 || st.st_uid != 0 || (st.st_mode & 0077))
        return false;
    Fd fd(openat(directory, ".cache", O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
    if (fd.get() == -1 || fstat(fd.get(), &st) == -1
        || !S_ISREG(st.st_mode) || st.st_uid != 0 || (st.st_mode & 0077)
        || st.st_size != cacheKey.size()) return false;
    const char *p = cacheKey.begin(), *end = cacheKey.end();
    char buffer[4096];
    while (p != end)
    {
        size_t length = end - p;
        if (length > sizeof(buffer)) length = sizeof(buffer);
        ssize_t n = read(fd.get(), buffer, length);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0 || memcmp(buffer, p, n)) return false;
        p += n;
    }
    // A completed generation always contains every replacement root.
    for (TPointerList<Root>::const_iterator it = roots.begin(),
         last = roots.end(); it != last; ++it)
    {
        Fd root(openat(directory, (*it)->path.c_str() + 1,
                       O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        if (root.get() == -1 || fstat(root.get(), &st) == -1
            || st.st_uid != 0 || (st.st_mode & 0222)) return false;
    }
    return true;
}

int WorkerVault::Impl::copy(const AutoStr2 &source, const AutoStr2 &dest,
                                 dev_t device, unsigned depth, bool child)
{
    if (depth > 32 || ++entries > 20000)
        return reject("copy depth/entry limit exceeded", source);
    AutoStr2 resolved;
    bool serviceOwned = false;
    Fd path(openProtected(source, 0, resolved, &dataOwners, &serviceOwned));
    if (path.get() == -1) return fail("open copy source", source);
    struct stat st, after;
    if (fstat(path.get(), &st) == -1) return fail("stat copy source", source);
    bool isDir = S_ISDIR(st.st_mode);
    if (serviceOwned && !isDir && (st.st_mode & 0111))
        return reject("service-owned source must be non-executable data", source);
    if ((!isDir && !S_ISREG(st.st_mode))
        || (child && isDir && (!(resolved == source) || device != st.st_dev)))
        return reject("special file, directory symlink or nested filesystem", source);
    if (destinations.find(dest.c_str()) != destinations.end())
        return reject("duplicate copy destination", dest);
    AutoStr2 *key = new AutoStr2(dest);
    if (destinations.insert(key->c_str(), key) == destinations.end())
    {
        delete key;
        errno = ENOMEM;
        return fail("record copy destination", dest);
    }
    Fd input(readable(path.get(), isDir));
    if (input.get() == -1) return fail("read copy source", source);
    if (isDir)
    {
        Fd output(stageFd == -1 ? -1 : makeDirs(stageFd, dest));
        if (stageFd != -1 && output.get() == -1) return fail("create skeleton directory", dest);
        DIR *dir = fdopendir(dup(input.get()));
        if (!dir) return fail("read source directory", source);
        int rc = 0;
        struct dirent *entry;
        errno = 0;
        while ((entry = readdir(dir)))
        {
            if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
            rc = copy(join(resolved, "/", entry->d_name), join(dest, "/", entry->d_name),
                      st.st_dev, depth + 1, true);
            if (rc) break;
            errno = 0;
        }
        if (!rc && errno) rc = fail("read source directory", source);
        closedir(dir);
        if (rc) return rc;
        if (output.get() != -1 && (fchown(output.get(), 0, st.st_gid) == -1
            || fchmod(output.get(), st.st_mode & 0555) == -1))
            return fail("set copied directory permissions", dest);
    }
    else
    {
        if (st.st_size < 0 || st.st_size > 64 * 1024 * 1024)
            return reject("file exceeds 64 MiB copy limit", source);
        Fd parent, output;
        if (stageFd != -1)
        {
            const char *slash = strrchr(dest.c_str(), '/');
            parent.reset(makeDirs(stageFd, AutoStr2(dest.c_str(), slash - dest.c_str())));
            if (parent.get() == -1) return fail("create copy parent", dest);
            output.reset(openat(parent.get(), slash + 1,
                O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
            if (output.get() == -1) return fail("create skeleton file", dest);
        }
        char buf[32768];
        size_t fileBytes = 0;
        ssize_t n;
        while ((n = read(input.get(), buf, sizeof(buf))) != 0)
        {
            if (n < 0) { if (errno == EINTR) continue; return fail("read source", source); }
            bytes += n;
            fileBytes += n;
            if (bytes > 256 * 1024 * 1024 || fileBytes > 64 * 1024 * 1024)
                return reject("copy byte limit exceeded", source);
            if (output.get() == -1) continue;
            const char *p = buf, *end = buf + n;
            while (p < end)
            {
                ssize_t written = write(output.get(), p, end - p);
                if (written <= 0)
                {
                    if (written < 0 && errno == EINTR) continue;
                    return fail("write skeleton file", dest);
                }
                p += written;
            }
        }
        if (output.get() != -1 && (fchown(output.get(), 0, st.st_gid) == -1
            || fchmod(output.get(), st.st_mode & 0555) == -1))
            return fail("set copied file permissions", dest);
    }
    if (fstat(input.get(), &after) == -1 || !unchanged(st, after))
        return reject("source changed while copying", source);
    return 0;
}

int WorkerVault::Impl::populate()
{
    for (TPointerList<Root>::iterator r = roots.begin(),
         end = roots.end(); r != end; ++r)
    {
        if (stageFd == -1) continue;
        Fd fd(makeDirs(stageFd, (*r)->path));
        if (fd.get() == -1) return fail("create skeleton root", (*r)->path);
    }
    for (TPointerList<Rule>::iterator it = rules.begin(),
         end = rules.end(); it != end; ++it)
    {
        if ((*it)->directory) continue;
        line = (*it)->line;
        AutoStr2 resolved;
        Fd fd(openProtected((*it)->source, 0, resolved, &dataOwners));
        if (fd.get() == -1)
        {
            if ((*it)->optional && errno == ENOENT)
            {
                report.append(join("skip absent source ", (*it)->source, "\n").c_str());
                continue;
            }
            return fail("resolve copy source", (*it)->source);
        }
        if (copy((*it)->source, (*it)->dest, 0, 0, false)) return -1;
        report.append(join("copy ", (*it)->source, " -> ").c_str());
        report.append(join((*it)->dest, "\n").c_str());
    }
    for (TPointerList<Root>::iterator r = roots.begin(),
         end = roots.end(); r != end; ++r)
    {
        if (stageFd == -1) continue;
        Fd fd(makeDirs(stageFd, (*r)->path));
        if (fd.get() == -1 || fchown(fd.get(), 0, (*r)->st.st_gid) == -1
            || fchmod(fd.get(), (*r)->st.st_mode & 0555) == -1)
            return fail("seal skeleton root", (*r)->path);
    }
    return 0;
}
#endif

int WorkerVault::prepare(const char *policy, const char *storage,
                         bool validateOnly, uid_t configOwner, uid_t workerUid)
{
    delete m_impl;
    m_impl = new Impl;
#if !defined(__linux__)
    m_impl->error = "workerVault requires Linux";
    return -1;
#else
    if (geteuid() != 0)
    { errno = EPERM; return m_impl->fail("workerVault requires root startup", policy); }
    if (!validPath(policy) || !validPath(storage) || !strcmp(storage, "/"))
        return m_impl->reject("invalid policy/storage path", policy);
    m_impl->workerUid = workerUid;
    if (m_impl->parse(policy, configOwner)) return -1;

    // Resolve storage before checking replacement roots, including in -t mode.
    // An alias must not let a replacement cover the generation it mounts from.
    size_t slash = strrchr(storage, '/') - storage;
    AutoStr2 parentPath = slash ? AutoStr2(storage, slash) : AutoStr2("/"), resolved;
    Fd parent(openProtected(parentPath, 0, resolved));
    if (parent.get() == -1) return m_impl->fail("open skeleton storage parent", parentPath);
    const char *name = storage + slash + 1;
    AutoStr2 canonical = join(resolved, resolved == "/" ? "" : "/", name);
    if (m_impl->plan(canonical.c_str())
        || m_impl->finishCacheKey(policy, configOwner)) return -1;
    if (!validateOnly && mkdirat(parent.get(), name, 0700) == -1 && errno != EEXIST)
        return m_impl->fail("create skeleton storage", storage);
    Fd base(openat(parent.get(), name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (validateOnly && base.get() == -1 && errno == ENOENT)
        return m_impl->populate();
    struct stat st;
    if (base.get() == -1 || fstat(base.get(), &st) == -1)
        return m_impl->fail("open skeleton storage", storage);
    if (st.st_uid != 0 || (st.st_mode & 0077))
        return m_impl->reject("skeleton storage must be root-owned mode 0700", storage);
    if (validateOnly) return m_impl->populate();
    // Serialize publication and collection; leases protect active generations.
    Fd buildLock(openat(base.get(), ".build.lock", O_RDWR | O_CREAT | O_NONBLOCK
                       | O_NOFOLLOW | O_CLOEXEC, 0600));
    if (buildLock.get() == -1 || fstat(buildLock.get(), &st) == -1)
        return m_impl->fail("open skeleton storage lock", storage);
    if (!S_ISREG(st.st_mode) || st.st_uid != 0 || (st.st_mode & 0077))
        return m_impl->reject("unsafe skeleton storage lock", storage);
    if (flock(buildLock.get(), LOCK_EX) == -1)
        return m_impl->fail("lock skeleton storage", storage);
    DIR *old = fdopendir(dup(base.get()));
    if (!old) return m_impl->fail("scan old skeletons", storage);
    struct dirent *entry;
    while ((entry = readdir(old)))
    {
        if (strncmp(entry->d_name, "generation-", 11)) continue;
        Fd dir(openat(base.get(), entry->d_name,
                      O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        if (dir.get() == -1 || !m_impl->matchesCache(dir.get())) continue;
        Fd lease(openat(dir.get(), ".lease", O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
        if (lease.get() == -1 || fstat(lease.get(), &st) == -1
            || !S_ISREG(st.st_mode) || st.st_uid != 0 || (st.st_mode & 0077)
            || flock(lease.get(), LOCK_SH | LOCK_NB) == -1) continue;
        m_impl->lease.reset(lease.release());
        m_impl->generation = join(canonical, "/", entry->d_name);
        break;
    }
    rewinddir(old);
    while ((entry = readdir(old)))
    {
        if (strncmp(entry->d_name, "generation-", 11)
            && strncmp(entry->d_name, ".staging-", 9)) continue;
        Fd dir(openat(base.get(), entry->d_name,
                      O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        if (dir.get() == -1) continue;
        Fd lease(openat(dir.get(), ".lease", O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
        // Legacy snapshots without leases might still have draining workers.
        if (lease.get() == -1 || fstat(lease.get(), &st) == -1
            || !S_ISREG(st.st_mode) || st.st_uid != 0 || (st.st_mode & 0077)
            || flock(lease.get(), LOCK_EX | LOCK_NB) == -1) continue;
        removeTree(base.get(), entry->d_name);
    }
    closedir(old);
    if (m_impl->generation.len())
    {
        m_impl->report.append("reuse prepared vault\n");
        return 0;
    }
    AutoStr2 temp = join(canonical, "/.staging-XXXXXX");
    if (!mkdtemp(temp.buf())) return m_impl->fail("create staging directory", storage);
    AutoStr2 leaf(strrchr(temp.c_str(), '/') + 1);
    Fd stage(openat(base.get(), leaf.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (stage.get() != -1)
        m_impl->lease.reset(openat(stage.get(), ".lease", O_RDWR | O_CREAT | O_EXCL
                                   | O_NOFOLLOW | O_CLOEXEC, 0600));
    if (m_impl->lease.get() == -1 || flock(m_impl->lease.get(), LOCK_SH) == -1)
    {
        int rc = m_impl->fail("lock skeleton generation", temp);
        removeTree(base.get(), leaf.c_str());
        return rc;
    }
    m_impl->stageFd = stage.get();
    int rc = stage.get() == -1 ? m_impl->fail("open staging directory", temp)
                              : m_impl->populate();
    m_impl->stageFd = -1;
    if (!rc)
    {
        Fd cache(openat(stage.get(), ".cache", O_WRONLY | O_CREAT | O_EXCL
                        | O_NOFOLLOW | O_CLOEXEC, 0600));
        if (cache.get() == -1 || writeAll(cache.get(), m_impl->cacheKey.begin(),
                                         m_impl->cacheKey.size()))
            rc = m_impl->fail("write vault cache key", temp);
    }
    if (!rc)
    {
        AutoStr2 ready = join("generation-", leaf.c_str() + 9);
        if (renameat(base.get(), leaf.c_str(), base.get(), ready.c_str()) == -1)
            rc = m_impl->fail("publish skeleton", temp);
        else
        {
            m_impl->generation = join(canonical, "/", ready);
            m_impl->report.append("built prepared vault\n");
        }
    }
    if (rc) removeTree(base.get(), leaf.c_str());
    return rc;
#endif
}

int WorkerVault::enter()
{
#if !defined(__linux__)
    m_impl->error = "workerVault requires Linux";
    return -1;
#else
    if (!m_impl->generation.len()) return m_impl->reject("no prepared skeleton", "");
    if (unshare(CLONE_NEWNS) == -1 || mount(NULL, "/", NULL, MS_REC | MS_SLAVE, NULL) == -1)
        return m_impl->fail("create private mount namespace", "/");
    // Executed worker helpers must retain the lifetime lease too. Master copies
    // keep CLOEXEC so a graceful re-exec cannot pin the preceding generation.
    if (fcntl(m_impl->lease.get(), F_SETFD, 0) == -1)
        return m_impl->fail("retain generation lease", m_impl->generation);
    return m_impl->mountRoots();
#endif
}

int WorkerVault::probe()
{
#if !defined(__linux__)
    m_impl->error = "workerVault requires Linux";
    return -1;
#else
    int pipefd[2];
    if (pipe2(pipefd, O_CLOEXEC) == -1)
        return m_impl->fail("create namespace probe pipe", "");
    Fd input(pipefd[0]), output(pipefd[1]);
    pid_t pid = fork();
    if (pid == -1) return m_impl->fail("fork namespace probe", "");
    if (!pid)
    {
        input.reset(-1);
        signal(SIGALRM, SIG_DFL);
        sigset_t set;
        sigemptyset(&set);
        sigaddset(&set, SIGALRM);
        sigprocmask(SIG_UNBLOCK, &set, NULL);
        alarm(15);
        if (enter())
        {
            const char *p = error();
            size_t length = strlen(p);
            if (length > 1023) length = 1023;
            while (length)
            {
                ssize_t n = write(output.get(), p, length);
                if (n < 0 && errno == EINTR) continue;
                if (n <= 0) break;
                p += n;
                length -= n;
            }
            _exit(1);
        }
        _exit(0);
    }
    output.reset(-1);
    AutoStr2 message("");
    char buf[256];
    ssize_t n;
    while ((n = read(input.get(), buf, sizeof(buf))) != 0)
    {
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) break;
        message.append(buf, n);
    }
    int status;
    pid_t waited;
    do { waited = waitpid(pid, &status, 0); } while (waited == -1 && errno == EINTR);
    if (waited != pid) return m_impl->fail("wait for namespace probe", "");
    if (!WIFEXITED(status) || WEXITSTATUS(status))
    {
        m_impl->error = join("namespace startup probe failed: ",
            message.len() ? message.c_str() : "child terminated or timed out");
        return -1;
    }
    return 0;
#endif
}

#if defined(__linux__)
int WorkerVault::Impl::mountRoots()
{
    char cwd[PATH_MAX];
    if (!getcwd(cwd, sizeof(cwd)))
        cwd[0] = 0;
    // Refuse stale directory/executable handles into trees about to be hidden.
    // Close them before mounting, when /proc fd links still show host paths.
    if (chdir("/") == -1) return fail("change worker cwd", "/");
    DIR *fds = opendir("/proc/self/fd");
    if (!fds) return fail("inspect inherited descriptors", "/proc/self/fd");
    int rc = 0;
    for (;;)
    {
        errno = 0;
        struct dirent *entry = readdir(fds);
        if (!entry)
        {
            if (errno)
                rc = fail("scan inherited descriptors", "/proc/self/fd");
            break;
        }
        char *end;
        long fd = strtol(entry->d_name, &end, 10);
        if (*end || fd < 0 || fd == dirfd(fds)) continue;
        struct stat st;
        int flags = fcntl(fd, F_GETFL);
        if (fstat(fd, &st) == -1 || flags == -1)
        {
            if (errno == EBADF) continue;
            rc = fail("inspect inherited descriptor", fdPath(fd));
            break;
        }
        if (S_ISDIR(st.st_mode) || (flags & O_PATH))
        {
            close(fd);
            continue;
        }
        if (fd < 3) continue;
        char target[PATH_MAX];
        ssize_t n = readlink(fdPath(fd).c_str(), target, sizeof(target));
        if (n <= 0 || n == sizeof(target))
        {
            if (n == sizeof(target)) errno = ENAMETOOLONG;
            if (n == 0) errno = EIO;
            rc = fail("resolve inherited descriptor", fdPath(fd));
            break;
        }
        AutoStr2 path(target, n);
        for (TPointerList<Root>::const_iterator r = roots.begin(),
             end = roots.end(); r != end; ++r)
            if (path == (*r)->path || beneath(path, (*r)->path))
            { close(fd); break; }
    }
    closedir(fds);
    if (rc) return rc;
    for (TPointerList<Root>::const_iterator r = roots.begin(),
         end = roots.end(); r != end; ++r)
    {
        struct stat st;
        AutoStr2 resolved;
        Fd dest(openProtected((*r)->path, 0, resolved));
        if (dest.get() == -1 || fstat(dest.get(), &st) == -1)
            return fail("open mount destination", (*r)->path);
        if (!(resolved == (*r)->path) || st.st_dev != (*r)->st.st_dev || st.st_ino != (*r)->st.st_ino)
            return reject("mount destination changed; restart required", (*r)->path);
        AutoStr2 source = join(generation, (*r)->path);
        Fd src(openProtected(source, 0, resolved));
        if (src.get() == -1) return fail("open prepared subtree", source);
        if (mount(fdPath(src.get()).c_str(), (*r)->path.c_str(), NULL, MS_BIND, NULL) == -1
            || mount(NULL, (*r)->path.c_str(), NULL,
                     MS_REMOUNT | MS_BIND | MS_RDONLY | MS_NOSUID | MS_NODEV, NULL) == -1)
            return fail("mount prepared subtree read-only", (*r)->path);
    }
    // Return to the inherited working directory, looked up again in the
    // worker view, so relative paths used by modules and libraries (such as
    // ModSecurity's ./modsec-shared-collections) keep their location. A
    // directory missing from that view leaves the worker at "/".
    if (cwd[0] == '/' && chdir(cwd) == -1)
        errno = 0;
    return 0;
}
#endif
