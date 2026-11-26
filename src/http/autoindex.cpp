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
#include "autoindex.h"

#include <http/httpcgitool.h>
#include <http/httpcontext.h>
#include <http/httpmethod.h>
#include <http/httpreq.h>
#include <http/httpresp.h>
#include <http/httpserverconfig.h>
#include <http/httpsession.h>
#include <http/httpstatuscode.h>

#include <util/objarray.h>

#include <stdlib.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

namespace
{
//Bound synchronous work and memory in the event loop. Fail rather than return
//a partial listing that silently hides files.
const size_t MAX_ENTRIES = 10000;
const size_t MAX_PAGE_SIZE = 8 * 1024 * 1024;
const size_t MAX_INCLUDE_SIZE = 64 * 1024;
const int MAX_IGNORE_PATTERNS = 64;
const int MAX_IGNORE_PATTERN_LEN = 255;

struct DirectoryCloser
{
    DIR *dir;
    explicit DirectoryCloser(DIR *p) : dir(p) {}
    ~DirectoryCloser() { closedir(dir); }
};

struct Entry
{
    const char *name;
    int nameOffset;
    int nameLen;
    off_t size;
    time_t mtime;
    bool directory;
};

template<char column, bool descending>
int compareEntries(const void *first, const void *second)
{
    const Entry &a = *(const Entry *)first;
    const Entry &b = *(const Entry *)second;
    if (a.directory != b.directory)
        return a.directory ? -1 : 1;
    int cmp = 0;
    if (column == 'S' && !a.directory)
        cmp = (a.size > b.size) - (a.size < b.size);
    else if (column == 'M')
        cmp = (a.mtime > b.mtime) - (a.mtime < b.mtime);
    if (!cmp)
        cmp = strcasecmp(a.name, b.name);
    if (!cmp)
        cmp = strcmp(a.name, b.name);
    //Normalize before negation: strcmp is allowed to return INT_MIN.
    cmp = (cmp > 0) - (cmp < 0);
    return descending ? -cmp : cmp;
}

int append(AutoBuf &buf, const char *text, int len)
{
    if (len < 0 || (size_t)buf.size() + len > MAX_PAGE_SIZE)
        return -1;
    return buf.append(text, len);
}

int append(AutoBuf &buf, const char *text)
{   return append(buf, text, strlen(text));   }

int append(AutoBuf &buf, char ch)
{   return append(buf, &ch, 1);   }

int append(AutoBuf &buf, const AutoBuf &text)
{   return append(buf, text.begin(), text.size());   }

int escapeHtml(AutoBuf &out, const char *s, size_t len)
{
    const char *end = s + len;
    const char *start = s;
    for (; s < end; ++s)
    {
        const char *escaped = NULL;
        switch (*s)
        {
        case '&': escaped = "&amp;"; break;
        case '<': escaped = "&lt;"; break;
        case '>': escaped = "&gt;"; break;
        case '"': escaped = "&quot;"; break;
        case '\'': escaped = "&#39;"; break;
        default:
            if ((unsigned char)*s < 32 && *s != '\n' && *s != '\t')
                escaped = "&#xfffd;";
        }
        if (escaped)
        {
            if (append(out, start, s - start) < 0 || append(out, escaped) < 0)
                return -1;
            start = s + 1;
        }
    }
    return append(out, start, end - start) < 0 ? -1 : 0;
}

int escapeName(AutoBuf &out, const char *name, int len)
{
    const unsigned char *p = (const unsigned char *)name;
    const unsigned char *end = p + len;
    const char hex[] = "0123456789ABCDEF";
    for (; p < end; ++p)
    {
        if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z')
            || (*p >= '0' && *p <= '9') || *p == '-'
            || *p == '_' || *p == '.' || *p == '~')
        {
            if (append(out, (char)*p) < 0)
                return -1;
        }
        else
        {
            char encoded[] = { '%', hex[*p >> 4], hex[*p & 15] };
            if (append(out, encoded, sizeof(encoded)) < 0)
                return -1;
        }
    }
    return 0;
}

int appendIcon(AutoBuf &page, const char *icon, const char *alt)
{
    if (append(page, "<img class=\"icon\" src=\"/_autoindex/assets/icons/") < 0)
        return -1;
    if (append(page, icon) < 0)
        return -1;
    if (append(page, ".svg\" alt=\"") < 0)
        return -1;
    if (append(page, alt) < 0)
        return -1;
    if (append(page, "\">") < 0)
        return -1;
    return 0;
}

const char *fileIcon(const char *name)
{
    const char *dot = strrchr(name, '.');
    if (!dot)
        return "file";
    const char *suffix = dot + 1;
    struct IconMapping
    {
        const char *suffix;
        const char *icon;
    };
    static const IconMapping icons[] =
    {
        { "gif", "image" }, { "png", "image" }, { "jpg", "image" },
        { "jpeg", "image" }, { "webp", "image" }, { "tif", "image" },
        { "tiff", "image" }, { "bmp", "image" }, { "svg", "image" },
        { "raw", "image" }, { "txt", "file-text" }, { "md5", "file-text" },
        { "c", "file-text" }, { "cpp", "file-text" }, { "cc", "file-text" },
        { "h", "file-text" }, { "sh", "file-text" }, { "html", "file-text" },
        { "htm", "file-text" }, { "shtml", "file-text" }, { "php", "file-text" },
        { "phtml", "file-text" }, { "css", "file-text" }, { "js", "file-text" },
        { "mpg", "video" }, { "avi", "video" }, { "mpeg", "video" },
        { "ram", "video" }, { "wmv", "video" }, { "mp3", "music" },
        { "mp2", "music" }, { "ogg", "music" }, { "wav", "music" },
        { "wma", "music" }, { "aac", "music" }, { "mp4", "music" },
        { "rm", "music" }
    };
    for (const IconMapping *p = icons;
         p < icons + sizeof(icons) / sizeof(icons[0]); ++p)
        if (strcmp(suffix, p->suffix) == 0)
            return p->icon;
    return "file";
}

int appendNumber(AutoBuf &page, long long number)
{
    char buf[32];
    snprintf(buf, sizeof(buf), "%lld", number);
    if (append(page, buf) < 0)
        return -1;
    return 0;
}

bool excluded(const char *name, const AutoBuf &patterns)
{
    static const char *defaults[] =
    {
        ".*", "*~", "*#", "HEADER*", "README*", "RCS", "CVS",
        "*,v", "*,t", "*.lsz", "*.lsb", "*.lzs"
    };
    for (const char *const *p = defaults;
         p < defaults + sizeof(defaults) / sizeof(defaults[0]); ++p)
        if (fnmatch(*p, name, 0) == 0)
            return true;
    const char *p = patterns.begin();
    const char *end = patterns.end();
    while (p < end)
    {
        if (*p && fnmatch(p, name, 0) == 0)
            return true;
        p += strlen(p) + 1;
    }
    return false;
}

bool permittedMode(const struct stat &st)
{
    HttpServerConfig &config = HttpServerConfig::getInstance();
    if (S_ISDIR(st.st_mode))
        return !(st.st_mode & config.getDirForbiddenBits());
    unsigned required = config.getRequiredBits();
    return (st.st_mode & required) == required
        && !(st.st_mode & config.getForbiddenBits());
}

}

//Never follow include symlinks or read devices/FIFOs. Use the opened fd's
//metadata so a replacement between discovery and open cannot bypass checks.
int AutoIndex::includeText(AutoBuf &page, int dirfd, const char *name,
                            HttpReq &req)
{
    const char *suffixes[] = { ".html", ".htm", "" };
    for (const char **p = suffixes; p < suffixes + 3; ++p)
    {
        char file[16];
        snprintf(file, sizeof(file), "%s%s", name, *p);
        AutoBuf path;
        if (path.append(req.getRealPath()->c_str(), req.getRealPath()->len()) < 0
            || path.append(file, strlen(file) + 1) < 0)
            return -1;
        int fd = openat(dirfd, file, O_RDONLY | O_NONBLOCK
                        | O_NOFOLLOW | O_CLOEXEC);
        if (fd == -1)
            continue;
        struct stat st;
        if (fstat(fd, &st) == -1 || !S_ISREG(st.st_mode)
            || !permittedMode(st)
            || req.checkStrictOwnership(path.begin(), st.st_uid)
            || st.st_size < 0
            || st.st_size > (off_t)MAX_INCLUDE_SIZE)
        {
            close(fd);
            continue;
        }
        //The bounded LSR buffer also caps files that grow while being read.
        AutoBuf buf(MAX_INCLUDE_SIZE);
        if (buf.capacity() < (int)MAX_INCLUDE_SIZE
            && buf.reserve(MAX_INCLUDE_SIZE) < 0)
        {
            close(fd);
            return -1;
        }
        size_t used = 0;
        ssize_t n;
        do
        {
            n = read(fd, buf.begin() + used, MAX_INCLUDE_SIZE - used);
            if (n > 0)
                used += n;
        }
        while (used < MAX_INCLUDE_SIZE && (n > 0 || (n < 0 && errno == EINTR)));
        close(fd);
        if (n < 0)
            return 0;
        if (append(page, strcmp(name, "HEADER") == 0
                        ? "<div class=\"header-text\">\n"
                        : "<div class=\"readme-text\">\n") < 0
            || escapeHtml(page, buf.begin(), used) < 0
            || append(page, "</div>\n") < 0)
            return -1;
        return 0;
    }
    return 0;
}

int AutoIndex::generate(HttpReq &req, AutoBuf &page)
{
    page.clear();
    if (!req.getContextState(NATIVE_AUTOINDEX) || !req.getRealPath()
        || !req.getContext() || !req.getContext()->isAutoIndexOn())
        return SC_403;
    DIR *dir = opendir(req.getRealPath()->c_str());
    if (!dir)
        return errno == ENOMEM || errno == EMFILE || errno == ENFILE
            ? SC_503 : SC_403;
    DirectoryCloser closer(dir);
    struct stat directoryStat;
    if (fstat(dirfd(dir), &directoryStat) == -1 || !permittedMode(directoryStat)
        || directoryStat.st_dev != req.getFileStat().st_dev
        || directoryStat.st_ino != req.getFileStat().st_ino
        || req.checkStrictOwnership(req.getRealPath()->c_str(), directoryStat.st_uid))
        return SC_403;
    AutoBuf patterns;
    int len = 0;
    const char *ignore = req.getEnv("LS_AI_INDEX_IGNORE", 18, len);
    if (ignore && len)
    {
        int patternLen = 0;
        int patternCount = 0;
        for (const char *p = ignore; p < ignore + len; ++p)
        {
            if (*p == ' ')
            {
                if (patternLen && ++patternCount > MAX_IGNORE_PATTERNS)
                    return SC_503;
                patternLen = 0;
            }
            else if (++patternLen > MAX_IGNORE_PATTERN_LEN)
                return SC_503;
        }
        if (patternLen && ++patternCount > MAX_IGNORE_PATTERNS)
            return SC_503;
        if (patterns.append(ignore, len) < 0 || patterns.append("", 1) < 0)
            return SC_503;
        char *end = patterns.end();
        for (char *p = patterns.begin(); p < end; ++p)
            if (*p == ' ')
                *p = 0;
    }
    TObjArray<Entry> entries;
    AutoBuf names;
    AutoBuf path;
    const int rootLen = req.getRealPath()->len();
    if (path.append(req.getRealPath()->c_str(), rootLen) < 0)
        return SC_503;
    size_t scanned = 0;
    for (;;)
    {
        errno = 0;
        struct dirent *de = readdir(dir);
        if (!de)
        {
            if (errno)
                return SC_403;
            break;
        }
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
            continue;
        if (++scanned > MAX_ENTRIES)
            return SC_503;
        if (excluded(de->d_name, patterns))
            continue;
        struct stat st;
        if (fstatat(dirfd(dir), de->d_name, &st, AT_SYMLINK_NOFOLLOW) == -1)
            continue;
        int nameLen = strlen(de->d_name);
        path.resize(rootLen);
        if (path.append(de->d_name, nameLen + 1) < 0)
            return SC_503;
        if (S_ISLNK(st.st_mode))
        {
            if (req.checkSymLink(path.begin(), path.size() - 1,
                    path.begin() + req.getRealPath()->len() - 1)
                || fstatat(dirfd(dir), de->d_name, &st, 0) == -1)
                continue;
        }
        if ((!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode))
            || !permittedMode(st)
            || req.checkStrictOwnership(path.begin(), st.st_uid))
            continue;
        Entry *entry = entries.getNew();
        if (!entry)
            return SC_503;
        entry->nameOffset = names.size();
        entry->nameLen = nameLen;
        if (names.append(de->d_name, nameLen + 1) < 0)
            return SC_503;
        entry->directory = S_ISDIR(st.st_mode);
        entry->size = st.st_size;
        entry->mtime = st.st_mtime;
    }
    char column = 'N';
    bool descending = false;
    const char *qs = req.getQueryString();
    if (req.getQueryStringLen() == 2
        && (qs[0] == 'N' || qs[0] == 'M' || qs[0] == 'S')
        && (qs[1] == 'A' || qs[1] == 'D'))
    {
        column = qs[0];
        descending = qs[1] == 'D';
    }
    Entry *entryEnd = entries.end();
    for (Entry *p = entries.begin(); p < entryEnd; ++p)
        p->name = names.begin() + p->nameOffset;
    int (*compare)(const void *, const void *);
    if (column == 'S')
        compare = descending ? compareEntries<'S', true> : compareEntries<'S', false>;
    else if (column == 'M')
        compare = descending ? compareEntries<'M', true> : compareEntries<'M', false>;
    else
        compare = descending ? compareEntries<'N', true> : compareEntries<'N', false>;
    if (entries.size() > 1)
        qsort(entries.begin(), entries.size(), sizeof(Entry), compare);
    const char *plain = req.getEnv("LS_FI_OFF", 9, len);
    bool fancy = !plain || !len || (len == 1 && *plain == '0');
    AutoBuf title;
    if (append(title, "Index of ") < 0
        || escapeHtml(title, req.getURI(), req.getURILen()) < 0
        || append(page, "<!DOCTYPE html><html><head>"
            "<meta http-equiv=\"Content-type\" content=\"text/html; charset=UTF-8\">"
            "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1.0\">"
            "<link rel=\"stylesheet\" href=\"/_autoindex/assets/css/autoindex.css\">"
            "<script src=\"/_autoindex/assets/js/tablesort.js\"></script>"
            "<script src=\"/_autoindex/assets/js/tablesort.number.js\"></script>"
            "<title>") < 0
        || append(page, title) < 0
        || append(page, "</title></head>"
            "<body><div class=\"content\"><h1>") < 0
        || append(page, title) < 0 || append(page, "</h1>\n") < 0
        || includeText(page, dirfd(dir), "HEADER", req) < 0)
        return SC_503;
    if (entries.size() >= 6
        && append(page, "<div id=\"table-filter\"><input type=\"text\" name=\"keyword\" "
            "id=\"filter-keyword\" placeholder=\"Filter Name\" "
            "aria-label=\"Filter Name\"></div>\n") < 0)
        return SC_503;
    if (append(page, "<div id=\"table-list\"><table id=\"table-content\">"
                    "<thead class=\"t-header\"><tr>") < 0)
        return SC_503;
    const char *columns = fancy ? "NMS" : "N";
    for (const char *p = columns; *p; ++p)
    {
        if (append(page, "<th class=\"colname\" scope=\"col\"") < 0
            || (*p != 'N' && append(page, " data-sort-method=\"number\"") < 0)
            || (*p == column && append(page, descending
                ? " aria-sort=\"descending\"" : " aria-sort=\"ascending\"") < 0)
            || append(page, "><a") < 0
            || (*p == 'N' && append(page, " class=\"name\"") < 0)
            || append(page, " href=\"?") < 0 || append(page, *p) < 0
            || append(page, *p == column && !descending ? 'D' : 'A') < 0
            || append(page, "\">") < 0
            || append(page, *p == 'N' ? "Name" : *p == 'M' ? "Last Modified" : "Size") < 0
            || append(page, "</a></th>") < 0)
            return SC_503;
    }
    if (append(page, "</tr></thead><tbody>\n") < 0)
        return SC_503;
    if (req.getURILen() > 1)
    {
        if (append(page, "<tr data-sort-method=\"none\"><td><a href=\"../\">") < 0
            || (fancy && appendIcon(page, "corner-left-up", "Up") < 0)
            || append(page, "Parent Directory</a></td>") < 0
            || (fancy && append(page, "<td></td><td></td>") < 0)
            || append(page, "</tr>\n") < 0)
            return SC_503;
    }
    for (const Entry *p = entries.begin(); p < entryEnd; ++p)
    {
        if (append(page, "<tr class=\"entry\"><td data-sort=\"") < 0
            || (p->directory && append(page, '*') < 0)
            || escapeHtml(page, p->name, p->nameLen) < 0
            || append(page, "\"><a href=\"./") < 0
            || escapeName(page, p->name, p->nameLen) < 0
            || (p->directory && append(page, '/') < 0)
            || append(page, "\">") < 0
            || (fancy && appendIcon(page,
                p->directory ? "folder-fill" : fileIcon(p->name),
                p->directory ? "Directory" : "File") < 0))
            return SC_503;
        int nameLen = p->nameLen;
        if (nameLen > 80)
        {
            nameLen = 77;
            //Do not split a UTF-8 sequence at the display-width boundary.
            while (nameLen && ((unsigned char)p->name[nameLen] & 0xc0) == 0x80)
                --nameLen;
        }
        if (escapeHtml(page, p->name, nameLen) < 0
            || (nameLen < p->nameLen && append(page, "...") < 0)
            || append(page, "</a></td>") < 0)
            return SC_503;
        if (fancy)
        {
            char date[32] = "";
            struct tm tm;
            if (localtime_r(&p->mtime, &tm))
                strftime(date, sizeof(date), "%Y-%m-%d %H:%M", &tm);
            if (append(page, "<td data-sort=\"") < 0
                || appendNumber(page, (long long)p->mtime
                                - (p->directory ? 1576800000 : 0)) < 0
                || append(page, "\">") < 0 || append(page, date) < 0
                || append(page, "</td><td data-sort=\"") < 0
                || appendNumber(page, p->directory ? -1 : p->size) < 0
                || append(page, "\">") < 0)
                return SC_503;
            if (p->directory)
            {
                if (append(page, '-') < 0)
                    return SC_503;
            }
            else
            {
                char size[32];
                snprintf(size, sizeof(size), "%7lldk",
                         (long long)(p->size / 1024 + (p->size % 1024 != 0)));
                if (append(page, size) < 0)
                    return SC_503;
            }
            if (append(page, "</td>") < 0)
                return SC_503;
        }
        if (append(page, "</tr>\n") < 0)
            return SC_503;
    }
    if (append(page, "</tbody></table></div>\n") < 0
        || includeText(page, dirfd(dir), "README", req) < 0
        || append(page, "<address>Proudly Served by LiteSpeed Web Server") < 0)
        return SC_503;
    if (req.getHostStrLen()
        && (append(page, " at ") < 0
            || escapeHtml(page, req.getHostStr(), req.getHostStrLen()) < 0))
        return SC_503;
    if (req.getVHostMap()
        && (append(page, " Port ") < 0 || appendNumber(page, req.getPort()) < 0))
        return SC_503;
    if (append(page, "</address></div>"
        "<script src=\"/_autoindex/assets/js/autoindex.js\"></script>"
        "</body></html>\n") < 0)
        return SC_503;
    return 0;
}

int AutoIndex::process(HttpSession *session)
{
    HttpReq &req = *session->getReq();
    HttpResp *resp = session->getResp();
    if (req.getMethod() != HttpMethod::HTTP_GET
        && req.getMethod() != HttpMethod::HTTP_HEAD)
    {
        if (resp->getRespHeaders().add("Allow", 5, "GET, HEAD", 9,
                                      LSI_HEADEROP_ADD) < 0)
            return SC_500;
        return SC_405;
    }
    AutoBuf page;
    int ret = generate(req, page);
    if (ret)
        return ret;
    char type[] = "text/html; charset=UTF-8";
    static const char cacheControl[] = "private, no-store";
    static const char contentSecurityPolicy[] =
        "default-src 'none'; style-src 'self'; script-src 'self'; "
        "img-src 'self'; base-uri 'none'; form-action 'none'; "
        "frame-ancestors 'none'";
    HttpRespHeaders &headers = resp->getRespHeaders();
    if (HttpCgiTool::processContentType(session, type, sizeof(type) - 1) < 0
        || headers.add("Cache-Control", 13, cacheControl,
                       sizeof(cacheControl) - 1, LSI_HEADEROP_ADD) < 0
        || headers.add("Content-Security-Policy", 23,
                       contentSecurityPolicy,
                       sizeof(contentSecurityPolicy) - 1,
                       LSI_HEADEROP_ADD) < 0
        || headers.add("Referrer-Policy", 15, "no-referrer", 11,
                       LSI_HEADEROP_ADD) < 0
        || headers.add("X-Frame-Options", 15, "DENY", 4,
                       LSI_HEADEROP_ADD) < 0
        || headers.add("X-Content-Type-Options", 22, "nosniff", 7,
                       LSI_HEADEROP_ADD) < 0)
        return SC_500;
    if (!HttpServerConfig::getInstance().getDynGzipCompress())
        req.andGzip(~GZIP_ENABLED);
    resp->setContentLen(page.size());
    if (req.noRespBody())
    {
        //The normal header writer skips Content-Length for HEAD. Only report
        //the generated length when GET would send the identity representation.
        if (req.gzipAcceptable() != GZIP_REQUIRED)
            resp->appendContentLenHeader();
    }
    else
    {
        if (session->setupDynRespBodyBuf() < 0)
            return SC_500;
        int appended = session->appendDynBody(page.begin(), page.size());
        if (appended != page.size())
            return SC_500;
    }
    return session->endResponse(1);
}
