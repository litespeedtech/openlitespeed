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
#include "httpreq.h"
#include "handlerfactory.h"

#include <http/accesscache.h>
#include <http/denieddir.h>
#include <http/handlertype.h>
#include <http/hotlinkctrl.h>
#include <http/htauth.h>
#include <http/httpcontext.h>
#include <http/httpdefs.h>
#include <http/httpmethod.h>
#include <http/httpmime.h>
#include <http/httpresourcemanager.h>
#include <http/httpserverconfig.h>
#include <http/httpstatuscode.h>
#include <http/httpver.h>
#include <http/httpvhost.h>
#include <http/recaptcha.h>
#include <http/requestvars.h>
#include <http/serverprocessconfig.h>
#include <http/vhostmap.h>
#include <http/httprespheaders.h>

#include "staticfilecachedata.h"
#include <log4cxx/logger.h>
#include <lsr/ls_fcntl.h>
#include <lsr/ls_fileio.h>
#include <lsr/ls_hash.h>
#include <lsr/ls_odc.h>
#include <lsr/ls_strtool.h>
#include <lsr/ls_xpool.h>
#include <h2/h2connection.h>
#include <h2/unpackedheaders.h>
#include <ssi/ssiruntime.h>
#include <util/blockbuf.h>
#include <util/gpath.h>
#include <util/httputil.h>
#include <util/iovec.h>
#include <util/radixtree.h>
#include <util/vmembuf.h>
#include <util/datetime.h>

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#ifdef __linux__
#include <sys/syscall.h>

#ifndef SYS_openat2
#ifdef __NR_openat2
#define SYS_openat2 __NR_openat2
#else
#define SYS_openat2 437
#endif
#endif
#endif

#include <limits>
#include <new>



#define URL_INDEX_PAD 32

#ifdef __linux__
#define LS_RESOLVE_NO_MAGICLINKS 0x02
#define LS_RESOLVE_NO_SYMLINKS   0x04
#define LS_RESOLVE_BENEATH       0x08

struct ls_open_how
{
    uint64_t flags;
    uint64_t mode;
    uint64_t resolve;
};

//Request path resolution is single-threaded per worker.  Once an old kernel
//reports ENOSYS, avoid repeating that failed syscall on every cache miss.
static int s_openat2Available = 1;


static int openWithResolve(int baseFd, const char *path, int flags,
                           unsigned resolve)
{
    if (!s_openat2Available)
    {
        errno = ENOSYS;
        return -1;
    }
    struct ls_open_how how = {};
    how.flags = flags;
    how.resolve = resolve;
    int fd = syscall(SYS_openat2, baseFd, path, &how, sizeof(how));
    if (fd == -1 && errno == ENOSYS)
        s_openat2Available = 0;
    return fd;
}


static int openNoSymlinkAt(int baseFd, const char *pPath)
{
    const char *p = pPath;
    int dirFd = baseFd;

    for (;;)
    {
        while (*p == '/')
            ++p;
        if (!*p)
        {
            if (dirFd != baseFd)
                close(dirFd);
            errno = EISDIR;
            return -1;
        }

        const char *pEnd = p;
        while (*pEnd && *pEnd != '/')
            ++pEnd;
        int len = pEnd - p;
        if (len > NAME_MAX)
        {
            if (dirFd != baseFd)
                close(dirFd);
            errno = ENAMETOOLONG;
            return -1;
        }
        if (len == 2 && p[0] == '.' && p[1] == '.')
        {
            if (dirFd != baseFd)
                close(dirFd);
            errno = EPERM;
            return -1;
        }

        char name[NAME_MAX + 1];
        memcpy(name, p, len);
        name[len] = 0;
        while (*pEnd == '/')
            ++pEnd;
        int final = !*pEnd;
        int flags = O_CLOEXEC | O_NOFOLLOW;
        if (final)
            flags |= O_RDONLY | O_NONBLOCK;
        else
            flags |= O_PATH | O_DIRECTORY;

        int fd = openat(dirFd, name, flags);
        int err = errno;
        if (dirFd != baseFd)
            close(dirFd);
        if (fd == -1)
        {
            errno = err;
            return -1;
        }
        if (final)
            return fd;
        dirFd = fd;
        p = pEnd;
    }
}
#endif


static int staticFileOpenError(int err)
{
    switch (err)
    {
    case EACCES:
    case ELOOP:
    case EPERM:
    case EXDEV:
        return SC_403;
    case ENOENT:
    case ENOTDIR:
        return SC_404;
    case EMFILE:
    case ENFILE:
        return SC_503;
    default:
        return SC_500;
    }
}


static int isPathWithin(const char *pPath, int pathLen,
                        const char *pRoot, int rootLen)
{
    while (rootLen > 1 && pRoot[rootLen - 1] == '/')
        --rootLen;
    if (pathLen < rootLen || strncmp(pPath, pRoot, rootLen) != 0)
        return 0;
    return rootLen == 1 || pathLen == rootLen || pPath[rootLen] == '/';
}


static int isPathWithinConfiguredRoot(const char *pPath, int pathLen,
                                      const char *pRoot, int rootLen)
{
    if (!pRoot || rootLen == 0)
        return 0;
    if (isPathWithin(pPath, pathLen, pRoot, rootLen))
        return 1;
    char resolved[MAX_BUF_SIZE];
    if (!realpath(pRoot, resolved))
        return 0;
    return isPathWithin(pPath, pathLen, resolved, strlen(resolved));
}


static const HttpContext *getTrustedPathContext(const HttpContext *pContext)
{
    while (pContext->isAutoContext() && pContext->getParent())
        pContext = pContext->getParent();
    return pContext;
}


//A restrained vhost may follow links anywhere under its vhost root, e.g. a
//Laravel public/storage link into storage/app/public, but not beyond it.
//The document root and configured context locations stay trusted for
//vhosts that place them outside the vhost root.
static int isPathWithinTrustedRoot(const char *pPath, int pathLen,
                                   const HttpVHost *pVHost,
                                   const HttpContext *pContext)
{
    const AutoStr2 *pVhRoot = pVHost->getVhRoot();
    //An empty root would match every absolute path.
    if (pVhRoot->len() > 0
        && isPathWithinConfiguredRoot(pPath, pathLen, pVhRoot->c_str(),
                                      pVhRoot->len()))
        return 1;

    const AutoStr2 *pDocRoot = pVHost->getDocRoot();
    if (isPathWithinConfiguredRoot(pPath, pathLen, pDocRoot->c_str(),
                                   pDocRoot->len()))
        return 1;

    pContext = getTrustedPathContext(pContext);
    return isPathWithinConfiguredRoot(pPath, pathLen,
                                      pContext->getLocation(),
                                      pContext->getLocationLen());
}

#ifdef __linux__
//Return the length of a configured root in the physical spelling of path.
static int physicalRootPrefix(const char *path, int len, const char *root)
{
    if (!root || !*root)
        return 0;
    char physical[PATH_MAX];
    if (!realpath(root, physical))
        return 0;
    int n = strlen(physical);
    return isPathWithin(path, len, physical, n) ? n : 0;
}


//A relative link between vhost subdirectories, e.g. Laravel's
//public/storage -> ../storage/app/public, resolves beneath the vhost root
//in one lookup.
static int openBeneathVhRoot(const char *pPath, int pathLen,
                             const char *pBase, const AutoStr2 *pVhRoot)
{
    const char *pRoot = pVhRoot->c_str();
    int rootLen = pVhRoot->len();
    while (rootLen > 1 && pRoot[rootLen - 1] == '/')
        --rootLen;
    if (rootLen <= 1 || rootLen >= PATH_MAX || pBase - pPath <= rootLen
        || !isPathWithin(pPath, pathLen, pRoot, rootLen))
    {
        errno = EXDEV;
        return -1;
    }
    char root[PATH_MAX];
    memcpy(root, pRoot, rootLen);
    root[rootLen] = 0;
    int rootFd = ::open(root, O_PATH | O_DIRECTORY | O_CLOEXEC);
    if (rootFd == -1)
        return -1;
    int fd = openWithResolve(rootFd, pPath + rootLen + 1,
                             O_RDONLY | O_CLOEXEC | O_NONBLOCK,
                             LS_RESOLVE_BENEATH | LS_RESOLVE_NO_MAGICLINKS);
    int err = errno;
    close(rootFd);
    errno = err;
    return fd;
}


static int openWithoutLinks(int dirFd, const char *path, int flags)
{
    unsigned resolve = LS_RESOLVE_NO_SYMLINKS;
    if (dirFd != AT_FDCWD)
        resolve |= LS_RESOLVE_BENEATH;
    int fd = openWithResolve(dirFd, path, flags | O_CLOEXEC, resolve);
    if (fd != -1 || (errno != ENOSYS && errno != EINVAL))
        return fd;
    if (dirFd != AT_FDCWD)
        return openNoSymlinkAt(dirFd, path);
    if (flags & O_DIRECTORY)
        return ls_odc_open_dir(path, strlen(path), LS_ODC_LINK_NEVER);
    return ls_odc_open_file(path, strlen(path), LS_ODC_LINK_NEVER);
}


//If this lookup succeeds, the pathname is already in physical form.
static int openDirectStaticFile(const char *path)
{
    if (*path != '/' || strstr(path, "//") || strstr(path, "/."))
        return -1;
    return openWithResolve(AT_FDCWD, path, O_RDONLY | O_NONBLOCK | O_CLOEXEC
                           | O_NOCTTY, LS_RESOLVE_NO_SYMLINKS);
}


//realpath supplies a candidate name. Open its components without following
//links and bind it to the request fd before using it for a policy decision.
static int openCheckedStaticFile(const char *path, const HttpVHost *vhost,
                                 const HttpContext *context, DeniedDir *denied,
                                 bool mappedBeneathRoot)
{
    if (mappedBeneathRoot && (!vhost->restrained()
        || isPathWithinTrustedRoot(path, strlen(path), vhost, context)))
    {
        int direct = openDirectStaticFile(path);
        if (direct != -1)
        {
            if (!denied || !denied->isDenied(path))
                return direct;
            close(direct);
            errno = EACCES;
            return -1;
        }
    }
    char physical[PATH_MAX];
    if (!realpath(path, physical))
        return -1;
    if (denied && denied->isDenied(physical))
    {
        errno = EACCES;
        return -1;
    }
    const int flags = O_RDONLY | O_NONBLOCK | O_NOCTTY;
    if (!vhost->restrained())
        return openWithoutLinks(AT_FDCWD, physical, flags);

    int len = strlen(physical);
    int rootLen = physicalRootPrefix(physical, len, vhost->getDocRoot()->c_str());
    if (!rootLen)
        rootLen = physicalRootPrefix(physical, len, vhost->getVhRoot()->c_str());
    if (!rootLen)
        rootLen = physicalRootPrefix(physical, len,
                                     getTrustedPathContext(context)->getLocation());
    if (!rootLen)
    {
        errno = EACCES;
        return -1;
    }
    if (rootLen == 1 || rootLen == len)
        return openWithoutLinks(AT_FDCWD, physical, flags);
    physical[rootLen] = 0;
    int rootFd = openWithoutLinks(AT_FDCWD, physical, O_PATH | O_DIRECTORY);
    if (rootFd == -1)
        return -1;
    int fd = openWithoutLinks(rootFd, physical + rootLen + 1, flags);
    int err = errno;
    close(rootFd);
    errno = err;
    return fd;
}
#endif


static int parseContentLength(const char *pCur, const char *pEnd,
                              off_t &contentLen)
{
    off_t value = 0;
    while (pCur < pEnd)
    {
        if (!isdigit((unsigned char)*pCur))
            return SC_400;
        int digit = *pCur++ - '0';
        if (value > (std::numeric_limits<off_t>::max() - digit) / 10)
            return SC_413;
        value = value * 10 + digit;
    }
    contentLen = value;
    return 0;
}

static bool isReqTargetValid(const char *value, int len)
{
    const unsigned char *p = (const unsigned char *)value;
    const unsigned char *end = p + len;
    bool query = false;
    for (; p < end; ++p)
    {
        if (*p < 0x20 || *p == 0x7f)
            return false;
        if (*p == '?')
            query = true;
        else if (*p == '\\' && !query)
            return false;
    }
    return true;
}

static bool isDecodedReqPathValid(const char *value, int len)
{
    const unsigned char *p = (const unsigned char *)value;
    const unsigned char *end = p + len;
    for (; p < end; ++p)
        if (*p < 0x20 || *p == 0x7f || *p == '\\')
            return false;
    return true;
}


static bool isReqHeaderValueValid(const char *value, int len)
{
    const unsigned char *p = (const unsigned char *)value;
    const unsigned char *end = p + len;
    for (; p < end; ++p)
        if ((*p < 0x20 && *p != '\t') || *p == 0x7f)
            return false;
    return true;
}


static int normalizeDecodedReqPath(char *value, int len)
{
    if (len <= 0 || *value != '/' || !isDecodedReqPathValid(value, len))
        return LS_FAIL;
    int normalizedLen = GPath::clean(value, len);
    return normalizedLen > 0 ? normalizedLen : LS_FAIL;
}


static int decodeReqPath(const char *pSrc, int len, char *pDest)
{
    const char *pEnd = pSrc + len;
    const char *pEscape = (const char *)memchr(pSrc, '%', len);
    if (!pEscape)
    {
        memcpy(pDest, pSrc, len);
        return len;
    }

    const char *p = pSrc;
    char *pOut = pDest;
    while (p < pEnd)
    {
        unsigned char ch = *p++;
        if (ch == '%')
        {
            if (pEnd - p < 2
                || !isxdigit((unsigned char)p[0])
                || !isxdigit((unsigned char)p[1]))
                return LS_FAIL;
            ch = (hexdigit(p[0]) << 4) + hexdigit(p[1]);
            p += 2;
        }
        else if (ch == '/' && p < pEnd && *p == '/'
                 && (p - pSrc < 2 || p[-2] != ':'))
            continue;
        *pOut++ = ch;
    }
    return pOut - pDest;
}


static bool isReqSchemeValid(const char *value, int len)
{
    if (len <= 0
        || !((*value >= 'A' && *value <= 'Z')
             || (*value >= 'a' && *value <= 'z')))
        return false;
    const unsigned char *p = (const unsigned char *)value + 1;
    const unsigned char *end = (const unsigned char *)value + len;
    for (; p < end; ++p)
        if (!((*p >= '0' && *p <= '9')
              || (*p >= 'A' && *p <= 'Z')
              || (*p >= 'a' && *p <= 'z'))
            && *p != '+' && *p != '-' && *p != '.')
            return false;
    return true;
}

static int getAuthorityHostLen(const char *value, int len)
{
    if (len <= 0)
        return -1;

    const char *end = value + len;
    const char *hostEnd;
    bool bracketed = *value == '[';
    if (bracketed)
    {
        hostEnd = (const char *)memchr(value + 1, ']', end - value - 1);
        if (hostEnd == NULL || hostEnd == value + 1)
            return -1;
        ++hostEnd;
    }
    else
    {
        hostEnd = (const char *)memchr(value, ':', len);
        if (hostEnd == NULL)
            hostEnd = end;
        if (hostEnd == value)
            return -1;
    }

    const unsigned char *p = (const unsigned char *)value;
    const unsigned char *hostPartEnd = (const unsigned char *)hostEnd;
    for (; p < hostPartEnd; ++p)
    {
        if (*p <= 0x20 || *p >= 0x7f)
            return -1;
        switch (*p)
        {
        case '/': case '\\': case '?': case '#': case '@': case ',':
            return -1;
        case '[':
            if (!bracketed || p != (const unsigned char *)value)
                return -1;
            break;
        case ']':
            if (!bracketed || p + 1 != hostPartEnd)
                return -1;
            break;
        case '%':
            if (p + 2 >= hostPartEnd || !isxdigit(p[1]) || !isxdigit(p[2]))
                return -1;
            p += 2;
            break;
        default:
            break;
        }
    }

    if (hostEnd < end)
    {
        if (*hostEnd++ != ':' || hostEnd == end)
            return -1;
        unsigned port = 0;
        for (const char *portChar = hostEnd; portChar < end; ++portChar)
        {
            if (!isdigit((unsigned char)*portChar))
                return -1;
            port = port * 10 + (*portChar - '0');
            if (port > 65535)
                return -1;
        }
    }
    return hostPartEnd - (const unsigned char *)value;
}


bool HttpReq::isNewHostValid() const
{
    int len = ls_str_len(&m_newHost);
    return len == 0 || getAuthorityHostLen(ls_str_cstr(&m_newHost), len) >= 0;
}


int HttpReq::getNewHostNameLen() const
{
    int len = ls_str_len(&m_newHost);
    return len > 0 ? getAuthorityHostLen(ls_str_cstr(&m_newHost), len) : 0;
}


static bool hasReqHeaderToken(const char *value, int valueLen,
                              const char *token, int tokenLen)
{
    const char *end = value + valueLen;
    while (value < end)
    {
        const char *itemEnd = (const char *)memchr(value, ',', end - value);
        if (itemEnd == NULL)
            itemEnd = end;
        while (value < itemEnd && (*value == ' ' || *value == '\t'))
            ++value;
        const char *trimmedEnd = itemEnd;
        while (trimmedEnd > value
               && (trimmedEnd[-1] == ' ' || trimmedEnd[-1] == '\t'))
            --trimmedEnd;
        if (trimmedEnd - value == tokenLen
            && strncasecmp(value, token, tokenLen) == 0)
            return true;
        value = itemEnd + (itemEnd < end);
    }
    return false;
}


static int parseAcceptEncodingQuality(const char *value, const char *end)
{
    while (value < end && (*value == ' ' || *value == '\t'))
        ++value;
    if (value == end)
        return 1;
    if (*value++ != ';')
        return -1;
    while (value < end && (*value == ' ' || *value == '\t'))
        ++value;
    if (value == end || (*value != 'q' && *value != 'Q'))
        return -1;
    ++value;
    while (value < end && (*value == ' ' || *value == '\t'))
        ++value;
    if (value == end || *value++ != '=')
        return -1;
    while (value < end && (*value == ' ' || *value == '\t'))
        ++value;
    if (value == end || (*value != '0' && *value != '1'))
        return -1;

    bool integerOne = *value++ == '1';
    bool positive = integerOne;
    if (value < end && *value == '.')
    {
        ++value;
        // Extra decimal precision does not change acceptance or framing.
        while (value < end && isdigit((unsigned char)*value))
        {
            if (*value != '0')
            {
                if (integerOne)
                    return -1;
                positive = true;
            }
            ++value;
        }
    }
    while (value < end && (*value == ' ' || *value == '\t'))
        ++value;
    return value == end ? positive : -1;
}


//seen/accepted/rejected codings, ACCEPT_ENCODING_BITS each, in uint16_t state.
enum
{
    ACCEPT_GZIP = 1,
    ACCEPT_BR = 2,
    ACCEPT_ZSTD = 4,
    ACCEPT_WILDCARD = 8,
    ACCEPT_ENCODING_MASK = 15,
    ACCEPT_ENCODING_BITS = 4
};


static void parseAcceptEncoding(const char *value, int valueLen,
                                uint16_t &state)
{
    int seen = state & ACCEPT_ENCODING_MASK;
    int accepted = (state >> ACCEPT_ENCODING_BITS) & ACCEPT_ENCODING_MASK;
    int rejected = (state >> (ACCEPT_ENCODING_BITS * 2)) & ACCEPT_ENCODING_MASK;
    const char *end = value + valueLen;
    while (value < end)
    {
        const char *itemEnd = (const char *)memchr(value, ',', end - value);
        if (itemEnd == NULL)
            itemEnd = end;
        const char *codingEnd = (const char *)memchr(value, ';',
                                                         itemEnd - value);
        const char *quality = codingEnd;
        if (codingEnd == NULL)
            codingEnd = itemEnd;
        while (value < codingEnd && (*value == ' ' || *value == '\t'))
            ++value;
        while (codingEnd > value
               && (codingEnd[-1] == ' ' || codingEnd[-1] == '\t'))
            --codingEnd;

        int coding = 0;
        if (codingEnd - value == 4
            && strncasecmp(value, "gzip", 4) == 0)
            coding = ACCEPT_GZIP;
        else if (codingEnd - value == 6
                 && strncasecmp(value, "x-gzip", 6) == 0)
            coding = ACCEPT_GZIP;
        else if (codingEnd - value == 2
                 && strncasecmp(value, "br", 2) == 0)
            coding = ACCEPT_BR;
        else if (codingEnd - value == 4
                 && strncasecmp(value, "zstd", 4) == 0)
            coding = ACCEPT_ZSTD;
        else if (codingEnd - value == 1 && *value == '*')
            coding = ACCEPT_WILDCARD;

        if (coding)
        {
            int qualityValue = quality == NULL ? 1
                               : parseAcceptEncodingQuality(quality, itemEnd);
            seen |= coding;
            if (qualityValue > 0 && !(rejected & coding))
                accepted |= coding;
            else
            {
                rejected |= coding;
                accepted &= ~coding;
            }
        }
        value = itemEnd + (itemEnd < end);
    }
    state = seen | (accepted << ACCEPT_ENCODING_BITS)
            | (rejected << (ACCEPT_ENCODING_BITS * 2));
}


static bool isReqConnectionOptionValid(const char *value, int valueLen)
{
    const char *end = value + valueLen;
    while (value < end)
    {
        const char *itemEnd = (const char *)memchr(value, ',', end - value);
        if (itemEnd == NULL)
            itemEnd = end;
        while (value < itemEnd && (*value == ' ' || *value == '\t'))
            ++value;
        const char *trimmedEnd = itemEnd;
        while (trimmedEnd > value
               && (trimmedEnd[-1] == ' ' || trimmedEnd[-1] == '\t'))
            --trimmedEnd;
        int len = trimmedEnd - value;
        if (len != 0)
        {
            const unsigned char *p = (const unsigned char *)value;
            const unsigned char *tokenEnd = p + len;
            for (; p < tokenEnd; ++p)
            {
                if ((*p >= '0' && *p <= '9')
                    || (*p >= 'A' && *p <= 'Z')
                    || (*p >= 'a' && *p <= 'z'))
                    continue;
                switch (*p)
                {
                case '!': case '#': case '$': case '%': case '&': case '\'':
                case '*': case '+': case '-': case '.': case '^': case '_':
                case '`': case '|': case '~':
                    continue;
                default:
                    return false;
                }
            }
            if ((len == 4 && strncasecmp(value, "host", 4) == 0)
                || (len == 14
                    && strncasecmp(value, "content-length", 14) == 0))
                return false;
        }
        value = itemEnd + (itemEnd < end);
    }
    return true;
}

struct envAlias_t
{
    const char *orgName;
    unsigned short orgNameLen;
    const char *inuseName;
    unsigned short inuseNameLen;
};


const envAlias_t envAlias[] =
{
    {"cache-control", 13, "LS_CACHE_CTRL", 13},
};


#define HEADER_BUF_INIT_SIZE 2048
#define REQ_BUF_INIT_SIZE    1024
static const char s_hex[17] = "0123456789ABCDEF";
static char *escape_uri(char *p, char *pEnd, const char *pURI, int uriLen)
{
    const char *pURIEnd = pURI + uriLen;
    char ch;
    while ((pURI < pURIEnd) && (p < pEnd))
    {
        ch = *pURI++;
        if (isalnum((unsigned char)ch))
            *p++ = ch;
        else
        {
            switch (ch)
            {
            case '_':
            case '-':
            case '!':
            case '~':
            case '*':
            case '\\':
            case '(':
            case ')':
            case '/':
            case '\'':
            case ';':
            case ':':
            case '$':
            case '.':
                *p++ = ch;
                break;
            default:
                if (p >= pEnd - 3)
                    break;
                *p++ = '%';
                *p++ = s_hex[((unsigned char)ch) >> 4 ];
                *p++ = s_hex[ ch & 0xf ];
                break;
            }
        }
    }
    return p;
}


//Encode a decoded request path for an origin-form request line. RFC 3986
//pchar and '/' stay literal, since percent-encoding sub-delims or '@'
//changes what path the backend sees. An already encoded path keeps its valid
//escapes.
static char *escape_req_path(char *p, const char *path, int pathLen,
                             bool encoded)
{
    const unsigned char *src = (const unsigned char *)path;
    const unsigned char *end = src + pathLen;
    while (src < end)
    {
        unsigned char ch = *src++;
        if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z')
            || (ch >= '0' && ch <= '9'))
        {
            *p++ = ch;
            continue;
        }
        switch (ch)
        {
        case '-': case '.': case '_': case '~':
        case '!': case '$': case '&': case '\'': case '(': case ')':
        case '*': case '+': case ',': case ';': case '=':
        case ':': case '@': case '/':
            *p++ = ch;
            break;
        case '%':
            if (encoded && end - src >= 2 && isxdigit(src[0])
                && isxdigit(src[1]))
            {
                *p++ = ch;
                break;
            }
        //fall through
        default:
            *p++ = '%';
            *p++ = s_hex[ch >> 4];
            *p++ = s_hex[ch & 0xf];
            break;
        }
    }
    return p;
}


static char *escape_req_query(char *p, const char *query, int queryLen)
{
    const unsigned char *src = (const unsigned char *)query;
    const unsigned char *end = src + queryLen;
    while (src < end)
    {
        unsigned char ch = *src++;
        if (ch > 0x20 && ch != 0x7f && ch != '#')
            *p++ = ch;
        else
        {
            *p++ = '%';
            *p++ = s_hex[ch >> 4];
            *p++ = s_hex[ch & 0xf];
        }
    }
    return p;
}


HttpReq::HttpReq()
    : m_pVHostMap(NULL)
    , m_pSslConn(NULL)
    , m_headerBuf(HEADER_BUF_INIT_SIZE)
    , m_fdReqFile(-1)
    , m_lastStatPath("")
{
    m_headerBuf.resize(HEADER_BUF_PAD);
    *((int *)m_headerBuf.begin()) = 0;
    m_iReqHeaderBufRead = m_iReqHeaderBufFinished = HEADER_BUF_PAD;
    //m_pHTAContext = NULL;
    m_pContext = NULL;
    m_pMimeType = NULL;
    ::memset(m_commonHeaderLen, 0,
             (char *)(&m_code + 1) - (char *)m_commonHeaderLen);
    m_upgradeProto = UPD_PROTO_NONE;
    m_pRealPath = NULL;
    m_pPool = ls_xpool_new();
    ls_xpool_skipfree(m_pPool);
    uSetURI(NULL, 0);
    ls_str_set(&m_curUrl.val, NULL, 0);
    m_pUrls = (ls_strpair_t *)malloc(sizeof(ls_strpair_t) *
                                     (MAX_REDIRECTS + 1));
    memset(m_pUrls, 0, sizeof(ls_strpair_t) * (MAX_REDIRECTS + 1));
    m_pEnv = NULL;
    m_pAuthUser = NULL;
    m_pRange = NULL;
    m_iBodyType = REQ_BODY_UNKNOWN;
    m_cookies.init();
    m_pUrlStaticFileData = NULL;
    memset(&m_fileStat, 0, sizeof(m_fileStat));
    m_pEncodedURI = NULL;
    m_pLogSession = NULL;
    m_pILog = NULL;
}


HttpReq::~HttpReq()
{
    if (m_pUpkdHeaders)
        delete m_pUpkdHeaders;
    if (m_fdReqFile != -1)
        ::close(m_fdReqFile);
    m_unknHeaders.release(m_pPool);
    ls_xpool_delete(m_pPool);
    m_pPool = NULL;
    uSetURI(NULL, 0);
    ls_str_set(&m_curUrl.val, NULL, 0);
    if (m_pUrls)
        free(m_pUrls);
    m_pUrls = NULL;
    m_pEnv = NULL;
    m_pAuthUser = NULL;
    m_pRange = NULL;
    m_cookies.clear();
    m_pUrlStaticFileData = NULL;
}


void HttpReq::reset(int discard)
{
    if (m_fdReqFile != -1)
    {
        ::close(m_fdReqFile);
        m_fdReqFile = -1;
    }
    if (m_pReqBodyBuf)
    {
        if (!m_pReqBodyBuf->isMmaped())
            delete m_pReqBodyBuf;
        else
            HttpResourceManager::getInstance().recycle(m_pReqBodyBuf);
    }
    if (m_pUpkdHeaders)
        delete m_pUpkdHeaders;
    ::memset(m_commonHeaderLen, 0,
             (char *)(&m_code + 1) - (char *)m_commonHeaderLen);

    m_pHttpHandler = NULL;
    m_pSslConn = NULL;
    resetHeaderBuf(discard);
    m_upgradeProto = UPD_PROTO_NONE;
    m_pRealPath = NULL;
    ls_xpool_reset(m_pPool);
    ls_xpool_skipfree(m_pPool);
    m_unknHeaders.init();
    m_cookies.reset();
    m_cookies.init();
    uSetURI(NULL, 0);
    ls_str_set(&m_curUrl.val, NULL, 0);
    memset(m_pUrls, 0, sizeof(ls_strpair_t) * (MAX_REDIRECTS + 1));
    m_pEnv = NULL;
    m_pAuthUser = NULL;
    m_pRange = NULL;
    m_lastStatPath.setStr("");
    m_pUrlStaticFileData = NULL;
    memset(&m_fileStat, 0, sizeof(m_fileStat));
    m_pEncodedURI = NULL;
    m_iBodyType = REQ_BODY_UNKNOWN;
    m_multipartBodyGuard.reset();
}



void HttpReq::resetHeaderBuf(int discard)
{
    if (m_iReqHeaderBufFinished == HEADER_BUF_PAD)
        return;

     if (!discard && m_iReqHeaderBufRead - m_iReqHeaderBufFinished > 0)
    {
        memmove(m_headerBuf.begin() + HEADER_BUF_PAD,
                m_headerBuf.begin() + m_iReqHeaderBufFinished,
                m_iReqHeaderBufRead - m_iReqHeaderBufFinished);
        m_headerBuf.resize(HEADER_BUF_PAD + m_iReqHeaderBufRead -
                           m_iReqHeaderBufFinished);
        m_iReqHeaderBufRead = m_headerBuf.size();
        m_iReqHeaderBufFinished = HEADER_BUF_PAD;
    }
    else
    {
        m_iReqHeaderBufRead = m_iReqHeaderBufFinished = HEADER_BUF_PAD;
        m_headerBuf.resize(HEADER_BUF_PAD);
    }
    if (!discard)
        restoreHeaderLeftOver();
}


// void HttpReq::reset()
// {
//     if (m_fdReqFile != -1)
//     {
//         ::close(m_fdReqFile);
//         m_fdReqFile = -1;
//     }
//     if (m_pReqBodyBuf)
//     {
//         if (!m_pReqBodyBuf->isMmaped())
//             delete m_pReqBodyBuf;
//         else
//             HttpResourceManager::getInstance().recycle(m_pReqBodyBuf);
//     }
//     ::memset(m_commonHeaderOffset, 0,
//              (char *)(&m_code + 1) - (char *)m_commonHeaderOffset);
//     m_pRealPath = NULL;
//     m_cookies.clear();
//     ls_xpool_reset(m_pPool);
//     ls_xpool_skipfree(m_pPool);
//     m_unknHeaders.init();
//     uSetURI(NULL, 0);
//     ls_str_set(&m_curUrl.value, NULL, 0);
//     ls_str_set(&m_location, NULL, 0);
//     ls_str_set(&m_pathInfo, NULL, 0);
//     ls_str_set(&m_newHost, NULL, 0);
//     memset(m_pUrls, 0, sizeof(ls_strpair_t) * (MAX_REDIRECTS + 1));
//     m_pEnv = NULL;
//     m_pAuthUser = NULL;
//     m_pRange = NULL;
//     m_cookies.init();
// }
//
//
// void HttpReq::resetHeaderBuf()
// {
//     m_iReqHeaderBufFinished = HEADER_BUF_PAD;
//     m_headerBuf.resize(HEADER_BUF_PAD);
// }
//
//
// void HttpReq::reset2()
// {
//     if (m_iReqHeaderBufFinished == HEADER_BUF_PAD)
//         return;
//
//     reset();
//     if (m_headerBuf.size() - m_iReqHeaderBufFinished > 0)
//     {
//         memmove(m_headerBuf.begin() + HEADER_BUF_PAD,
//                 m_headerBuf.begin() + m_iReqHeaderBufFinished,
//                 m_headerBuf.size() - m_iReqHeaderBufFinished);
//         m_headerBuf.resize(HEADER_BUF_PAD + m_headerBuf.size() -
//                            m_iReqHeaderBufFinished);
//         m_iReqHeaderBufFinished = HEADER_BUF_PAD;
//     }
//     else
//         resetHeaderBuf();
// }


int HttpReq::setQS(const char *qs, int qsLen)
{
    if (m_iRedirects > 0 && m_curUrl.val.ptr == m_pUrls[m_iRedirects - 1].val.ptr)
        ls_str_set(&m_curUrl.val, NULL, 0);
    return ls_str_xsetstr(&m_curUrl.val, qs, qsLen, m_pPool);
}


void HttpReq::uSetURI(char *pURI, int uriLen)
{
    ls_str_set(&m_curUrl.key, pURI, uriLen);
    //Cached mapping results for the previous URI must not serve the new one.
    m_pUrlStaticFileData = NULL;
    m_pRealPath = NULL;
    if (m_pFMContext)
    {
        m_pFMContext = NULL;
        m_iContextState &= ~CONTEXT_AUTH_CHECKED;
    }
}


int HttpReq::appendPendingHeaderData(const char *pBuf, int len)
{
    if (m_headerBuf.available() < len)
        if (m_headerBuf.grow(len))
            return LS_FAIL;
    memmove(m_headerBuf.end(), pBuf, len);
    m_headerBuf.used(len);
    return 0;
}


int HttpReq::processHeader()
{
    if (m_iHeaderStatus == HEADER_REQUEST_LINE)
    {
        int ret = processRequestLine();
        if (ret)
        {
            if ((m_iHeaderStatus == HEADER_REQUEST_LINE) &&
                (m_iReqHeaderBufFinished >=
                 HttpServerConfig::getInstance().getMaxURLLen()))
            {
                m_reqLineLen = m_iReqHeaderBufFinished - m_reqLineOff;
                return SC_414;
            }
        }

        return ret;
    }
    else
        return processHeaderLines();
}

#define MAX_HEADER_TAG_LEN  20

const HttpVHost *HttpReq::matchVHost(const VHostMap *pVHostMap)
{
    const HttpVHost *pVHost = NULL;
    char *pHost = m_headerBuf.begin() + m_iHostOff;
    char *pHostEnd = pHost + m_iHostLen;
    char ch = *pHostEnd;
    int  www = 4;
    if (m_iLeadingWWW && pVHostMap->isStripWWW())
    {
        pHost += www;
        www = 0;
    }
    *pHostEnd = 0;
    pVHost = pVHostMap->matchVHost(pHost, pHostEnd);
    if (www && !pVHost && m_iLeadingWWW)
    {
        pHost += 4;
        pVHost = pVHostMap->matchVHost(pHost, pHostEnd);
    }
    *pHostEnd = ch;
    return pVHost;
}

const HttpVHost *HttpReq::matchVHost()
{
    if (!m_pVHostMap)
        return NULL;
    m_pVHost = m_pVHostMap->getDedicated();
    if (!m_pVHost)
    {
        char *pHost = m_headerBuf.begin() + m_iHostOff;
        char *pHostEnd = pHost + m_iHostLen;
        char ch = *pHostEnd;
        if (m_iLeadingWWW)
            pHost += 4;
        *pHostEnd = 0;
        m_pVHost = m_pVHostMap->matchVHost(pHost, pHostEnd);
        *pHostEnd = ch;
    }
    if (m_pVHost)
        ((HttpVHost *)m_pVHost)->incRef();
    return m_pVHost;
}


int HttpReq::removeSpace(const char **pCur, const char *pBEnd)
{
    while (1)
    {
        if (*pCur >= pBEnd)
        {
            m_iReqHeaderBufFinished = *pCur - m_headerBuf.begin();
            return 1;
        }
        if (isspace(**pCur))
            ++*pCur;
        else
            return 0;
    }
}


static int processUserAgent(const char *pUserAgent, int len)
{
    int iType = UA_UNKNOWN;
    if (len <= 0 || !pUserAgent)
        return iType;

    char achUA[256];
    switch(*pUserAgent)
    {
        case 'l': case 'L':
        case 'a': case 'A':
        case 'g': case 'G':
        case 'm': case 'M':
        case 'c': case 'C':
        case 'w': case 'W':
            break;
        default:
            return 0;
    }
    if (len > 255)
        len = 255;
    ls_strnlower(pUserAgent, achUA, &len);
    achUA[len] = 0;
    switch(*achUA)
    {
    case 'l':
        if (strncmp(achUA, "litemage_", 9) == 0)
        {
            if (strncmp(&achUA[9], "walker", 6) == 0)
                iType = UA_LITEMAGE_CRAWLER;
            else if (strncmp(&achUA[9], "runner", 6) == 0)
                iType = UA_LITEMAGE_RUNNER;
        }
        else if (strncmp(achUA, "lscache_", 8) == 0)
        {
            if (strncmp(&achUA[8], "walker", 6) == 0)
                iType = UA_LSCACHE_WALKER;
            else if (strncmp(&achUA[8], "runner", 6) == 0)
                iType = UA_LSCACHE_RUNNER;
        }
        break;
    case 'a':
        if (strncmp(achUA, "apachebench/", 12) == 0)
            iType = UA_BENCHMARK_TOOL;
        break;
    case 'g':
        if (strncmp(achUA, "googlebot/", 10) == 0
            || (len > 35 && strncmp(&achUA[25], "googlebot/", 10) == 0))
        {
            //NOTE: Fastest way to dectect possible Googlebot UA string listed by
            //         http://www.useragentstring.com/pages/Googlebot/
            // Mozilla/5.0 (compatible; Googlebot/2.1; +http://www.google.com/bot.html)
            // Googlebot/2.1 (+http://www.googlebot.com/bot.html)
            // Googlebot/2.1 (+http://www.google.com/bot.html)
            iType = UA_GOOGLEBOT_POSSIBLE;
        }
        break;
    case 'm':
        if (len > 40 && strstr(&achUA[len-40], "chrome") == NULL
            && strstr(&achUA[len-16], "safari") != NULL)
            iType = UA_SAFARI;
        break;
    case 'c':
        if (strncmp(achUA, "curl/", 5) == 0)
            iType = UA_CURL;
        break;
    case 'w':
        if (strncmp(achUA, "wget/", 5) == 0)
            iType = UA_WGET;
        break;
    }
    return iType;
}


void HttpReq::classifyUrl()
{
    const char *pUrl = ls_str_cstr(&m_curUrl.key);
    int iUrlLen = ls_str_len(&m_curUrl.key);
    if (iUrlLen < 11)
        return;
    const AutoStr2 *pRecaptchaUrl = Recaptcha::getDynUrl();
    const char *pUrlEnd = pUrl + iUrlLen;

    if (memcmp(pUrlEnd - 11, "/robots.txt", 11) == 0)
        m_iUrlType = URL_ROBOTS_TXT;
    else if (iUrlLen >= 12
            && memcmp(pUrlEnd- 12, "/favicon.ico", 12) == 0)
        m_iUrlType = URL_FAVICON;
    else if (iUrlLen >= 13 && memcmp(pUrl, "/.well-known/", 13) == 0)
    {
        if (iUrlLen >= 28 && memcmp(pUrl + 13, "acme-challenge/", 15) == 0)
            m_iUrlType = URL_ACME_CHALLENGE;
        else
            m_iUrlType = URL_WELL_KNOWN;
    }
    else if (iUrlLen >= pRecaptchaUrl->len()
            && memcmp(pUrlEnd- pRecaptchaUrl->len(), pRecaptchaUrl->c_str(), pRecaptchaUrl->len()) == 0)
        m_iUrlType = URL_CAPTCHA_VERIFY;
}


int HttpReq::processUnpackedHeaders(UnpackedHeaders *header)
{
    int reqLineOverhead = header->getMethodLen() + 12;
    int maxReqLineLen = HttpServerConfig::getInstance().getMaxURLLen();
    if (reqLineOverhead > maxReqLineLen
        || header->getUrlLen() > maxReqLineLen - reqLineOverhead)
        return SC_414;

    AutoBuf *buf = header->getBuf();
    LS_DBG_L(getLogSession(), "zero-copy unpacked headers: %d, "
            "method len: %d, url len: %d.", buf->size(),
            header->getMethodLen(), header->getUrlLen());
    getHeaderBuf().swap(*buf);

    int result = 0;
    const char *pCur = m_headerBuf.begin() + HEADER_BUF_PAD;
    const char *p = pCur + header->getMethodLen();
    m_reqLineOff = HEADER_BUF_PAD;
    result = parseMethod(pCur, p);
    m_reqLineLen = 0;
    if (result)
        return result;

    pCur = p + 1;
    m_reqURLOff = pCur - m_headerBuf.begin();
    m_reqURLLen = header->getUrlLen();
    p = pCur + header->getUrlLen();
    m_reqLineLen = p - m_headerBuf.begin() - m_reqLineOff + 9;
    result = parseURL(pCur, p);
    if (result)
        return result;

    m_ver = HTTP_1_1;
    keepAlive(0);

    result = processUnpackedHeaderLines(header);
    if (!result)
    {
        m_pUpkdHeaders = header;
        m_pUpkdHeaders->setSharedBuf(&m_headerBuf);
        m_pUpkdHeaders->clearHostLen();
        dropReqHeader(HttpHeader::H_EXPECT);
        dropUnknownReqHeader("Expect", 6);
    }
    return result;
}


int HttpReq::processRequestLine()
{
    int result = 0;
    const char *pCur = m_headerBuf.begin() + m_iReqHeaderBufFinished;
    const char *pBEnd = m_headerBuf.end();
    int iBufLen = pBEnd - pCur;
    if (iBufLen < 0)
        return SC_500;

    int isLongLine = 0;
    if (pBEnd > HttpServerConfig::getInstance().getMaxURLLen() +
        m_headerBuf.begin())
    {
        pBEnd = HttpServerConfig::getInstance().getMaxURLLen() +
                m_headerBuf.begin();
        isLongLine = 1;
    }

    const char *pLineEnd;
    while ((pLineEnd = (const char *)memchr(pCur, '\n', pBEnd - pCur)) != NULL)
    {
        if (pLineEnd == pCur || pLineEnd[-1] != '\r')
            return SC_400;
        isLongLine = 0;
        if (pLineEnd == pCur + 1)
        {
            pCur = pLineEnd + 1;
            m_iReqHeaderBufFinished = pCur - m_headerBuf.begin();
            continue;
        }
        if (isspace((unsigned char)*pCur))
            return SC_400;
        break;
    }
    if (pLineEnd == NULL)
    {
        if (isLongLine)
            return SC_414;
        if (iBufLen < MAX_BUF_SIZE + 20)
            return 1;
        else
        {
             LS_DBG_L(getLogSession(), "processRequestLine error 1.\n%.*s\n",
                m_headerBuf.size(), m_headerBuf.begin());
            return SC_400;
        }
    }
    m_reqLineOff = pCur - m_headerBuf.begin();
    m_reqLineLen = 0;

    const char *p = pCur;
    while ((p < pLineEnd) && ((*p != ' ') && (*p != '\t')))
        ++p;
    result = parseMethod(pCur, p);
    if (result)
    {
        LS_DBG_L(getLogSession(), "processRequestLine Method error.\n%.*s\n",
                m_headerBuf.size(), m_headerBuf.begin());
        return result;
    }
    if (p >= pLineEnd || *p != ' ' || p + 1 >= pLineEnd
        || p[1] == ' ' || p[1] == '\t')
        return SC_400;
    pCur = ++p;
    result = parseHost(pCur, pLineEnd);
    if (result)
    {
        LS_DBG_L(getLogSession(), "processRequestLine host error.\n%.*s\n",
                m_headerBuf.size(), m_headerBuf.begin());
        return result;
    }
    if (m_iHostOff)
        p = m_headerBuf.begin() + m_iHostOff + m_iHostLen;
    if (*p == '*')
    {
        //asterisk-form is only valid as the whole request target
        if (p + 1 >= pLineEnd || p[1] != ' ')
            return SC_400;
        pCur = p;
    }
    else
        pCur = (char *)memchr(p, '/', (pLineEnd - p));
    //FIXME:should we handle other cases?
    if (!pCur || pCur > pLineEnd)
    {
        LS_DBG_L(getLogSession(), "processRequestLine format error 1.\n%.*s\n",
                m_headerBuf.size(), m_headerBuf.begin());
        return SC_400;
    }
    while (p < pLineEnd && *p != ' ' && *p != '\t' && *p != '\r')
        ++p;
    if (p >= pLineEnd || pCur > p)
    {
        LS_DBG_L(getLogSession(), "processRequestLine format error 2.\n%.*s\n",
                m_headerBuf.size(), m_headerBuf.begin());
        return SC_400;
    }
    m_reqURLOff = pCur - m_headerBuf.begin();
    if (!isReqTargetValid(pCur, p - pCur))
        return SC_400;
    result = parseURL(pCur, p);
    if (result)
    {
        LS_DBG_L(getLogSession(), "processRequestLine url error.\n%.*s\n",
                m_headerBuf.size(), m_headerBuf.begin());
        return result;
    }

    if (*p != ' ' || p + 1 >= pLineEnd
        || p[1] == ' ' || p[1] == '\t')
        return SC_400;
    pCur = p + 1;

    result = parseProtocol(pCur, pLineEnd);
    if (result)
    {
        LS_DBG_L(getLogSession(), "processRequestLine Protocol error.\n%.*s\n",
                m_headerBuf.size(), m_headerBuf.begin());
        return result;
    }
    if (pCur < pLineEnd - 1)
    {
        LS_DBG_L(getLogSession(), "Bad request, garbage after protocol string.\n%.*s\n",
                m_headerBuf.size(), m_headerBuf.begin());
        return SC_400;
    }
    m_reqLineLen = pLineEnd - m_headerBuf.begin() - m_reqLineOff;
    if (*(pLineEnd - 1) == '\r')
        m_reqLineLen --;

    m_iHeaderStatus = HEADER_HEADER;
    m_iHS1 = 0;
    m_iHS2 = HttpHeader::H_HEADER_END;
    m_iHS3 = 0;
    m_iReqHeaderBufFinished = pLineEnd + 1 - m_headerBuf.begin();
    result = processHeaderLines();

    return result;
}


int HttpReq::parseProtocol(const char *&pCur, const char *pBEnd)
{
    if (pBEnd - pCur < 8)
        return SC_400;
    if (memcmp(pCur, "HTTP/1.", 7) != 0)
        return SC_400;
    pCur += 7;
    {
        if (*pCur == '1')
        {
            m_ver = HTTP_1_1;
            keepAlive(1);
            ++pCur;
        }
        else if (*pCur == '0')
        {
            keepAlive(0);
            m_ver = HTTP_1_0;
            *(char *)pCur++ = '1';  //for mod_proxy, always use HTTP/1.1
        }
        else
        {
            m_ver = HTTP_1_1;
            return SC_505;
        }
    }
    return 0;
}


int HttpReq::parseURL(const char *pCur, const char *pBEnd)
{
    const char *pFound = pCur, *pMark = (const char *)memchr(pCur, '?',
                                        pBEnd - pCur);
    int result = 0;
    if (pMark)
    {
        pCur = pMark + 1;
        setQS(pCur, pBEnd - pCur);
    }
    else
    {
        ls_str_set(&m_curUrl.val, NULL, 0);
        pMark = pBEnd;
    }
    result = parseURI(pFound, pMark);
    if (result != 0)
        return result;
    m_reqURLLen = pBEnd - m_headerBuf.begin() - m_reqURLOff;
    //m_reqURLLen = pCur - m_headerBuf.begin() - m_reqURLOff;
    classifyUrl();
    return 0;
}


int HttpReq::parseURI(const char *pCur, const char *pBEnd)
{
    int len = pBEnd - pCur;
    char *p = (char *)ls_xpool_alloc(m_pPool, len + URL_INDEX_PAD);
    if (len == 1 && *pCur == '*')
    {
        if (m_method != HttpMethod::HTTP_OPTIONS)
            return SC_400;
        *p = '*';
        p[1] = 0;
        uSetURI(p, 1);
        return 0;
    }
    int n = decodeReqPath(pCur, len, p);
    if (n == LS_FAIL)
        return SC_400;
    p[n] = 0;
    n = normalizeDecodedReqPath(p, n);
    if (n == LS_FAIL)
    {
        LS_INFO(getLogSession(), "Status 400: invalid decoded request URI!");
        return SC_400;
    }
    *(p + n) = '\0';
    uSetURI(p, n);
    return 0;
}


int HttpReq::parseHost(const char *pCur, const char *pBEnd)
{
    //nohost case, return directly
    if ((*pCur == '/') || (*pCur == '%') || (*pCur == '*'))
        return 0;

    const char *pHost;
    pHost = (const char *)memchr(pCur, ':', pBEnd - pCur);
    if ((pHost) && (pHost + 2 < pBEnd))
    {
        if (!isReqSchemeValid(pCur, pHost - pCur)
            || (*(pHost + 1) != '/') || (*(pHost + 2) != '/'))
            return SC_400;
    }
    else
    {
        m_iReqHeaderBufFinished = pCur - m_headerBuf.begin();
        return 1;
    }

    pHost += 3;
    const char *pHostEnd = (const char *)memchr(pHost, '/', (pBEnd - pHost));
    if (pHostEnd != NULL)
    {
        m_iHostLen = pHost - pCur;
        int result = postProcessHost(pHost, pHostEnd);
        if (result)
            return result;
        m_iHostOff = pHost - m_headerBuf.begin();
        setNewHost(pHost, pHostEnd - pHost);
    }
    else
    {
        pCur = pBEnd;
        m_iReqHeaderBufFinished = m_headerBuf.size();
        return 1;
    }
    if (!m_iHostLen)
        m_iHostOff = 0;

    return 0;
}


int HttpReq::parseMethod(const char *pCur, const char *pBEnd)
{

    if ((m_method = HttpMethod::parse2(pCur)) == 0)
        return SC_400;

    if (m_method == HttpMethod::HTTP_HEAD)
        setNoRespBody();

    if ((m_method < HttpMethod::HTTP_OPTIONS) ||
        (m_method >= HttpMethod::HTTP_METHOD_END))
        return SC_505;

//     if (m_method == HttpMethod::HTTP_OPTIONS)
//         return SC_405;

    pCur += HttpMethod::getLen(m_method);
    if ((*pCur != ' ') && (*pCur != '\t'))
        return SC_400;
    return 0;
}


void HttpReq::setScriptNameLen(int n)
{
    m_iScriptNameLen = n;
    ls_str_set(&m_pathInfo, (char *)getURI() + m_iScriptNameLen,
               getURILen() - n);
}


int HttpReq::processHeaderLines()
{
    const char *pBEnd = m_headerBuf.end();
    const char *pColon = NULL;
    const char *pLineEnd = NULL;
    const char *pLineBegin  = m_headerBuf.begin() + m_iReqHeaderBufFinished;
    const char *pTemp = NULL;
    const char *pTemp1 = NULL;
    key_value_pair *pCurHeader = NULL;
    bool headerfinished = false;
    int index;
    int nameLen;
    int ret = 0;

    while ((pLineEnd  = (const char *)memchr(pLineBegin, '\n',
                        pBEnd - pLineBegin)) != NULL)
    {
        if (pLineEnd == pLineBegin || pLineEnd[-1] != '\r')
            return SC_400;
        pColon = (const char *)memchr(pLineBegin, ':', pLineEnd - pLineBegin);
        if (pColon != NULL)
        {
            if (pLineEnd + 1 >= pBEnd)
            {
                m_iReqHeaderBufFinished = pLineBegin - m_headerBuf.begin();
                return 1;
            }
            if ((*(pLineEnd + 1) == ' ') || (*(pLineEnd + 1) == '\t'))
                return SC_400;

            nameLen = pColon - pLineBegin;

            pTemp = pColon + 1;
            pTemp1 = pLineEnd - 1;
            skipSpaceBothSide(pTemp, pTemp1);
            if (pTemp1 - pTemp >= 4 && memcmp(pTemp, "() {", 4) == 0)
            {
                LS_INFO(getLogSession(), "Status 400: CVE-2014-6271, "
                        "CVE-2014-7169 signature detected in request header!");
                return SC_400;
            }
            if (!isReqHeaderValueValid(pTemp, pTemp1 - pTemp))
            {
                LS_INFO(getLogSession(),
                        "Status 400: control byte in header value!");
                return SC_400;
            }

            index = HttpHeader::getIndex(pLineBegin, nameLen);
            if (index == HttpHeader::H_COOKIE && pTemp1 - pTemp > 65535)
            {
                LS_INFO(getLogSession(), "Status 400: Cookie header is too large!");
                return SC_400;
            }
            if (index < HttpHeader::H_TE)
            {
                if (m_commonHeaderOffset[index] == 0)
                {
                    m_commonHeaderLen[index] = pTemp1 - pTemp;
                    m_commonHeaderOffset[index] = pTemp - m_headerBuf.begin();
                    ret = processHeader(index);
                }
                else
                {
                    if (index == HttpHeader::H_HOST)
                    {
                        LS_INFO(getLogSession(), "Status 400: duplicate Host "
                                "header!");
                        return SC_400;
                    }
                    else if (index == HttpHeader::H_CONTENT_LENGTH)
                    {
                        LS_INFO(getLogSession(), "Status 400: duplicate content-length!");
                        return SC_400;
                    }
                    else if (index == HttpHeader::H_TRANSFER_ENCODING)
                    {
                        LS_INFO(getLogSession(), "Status 400: duplicate "
                                "Transfer-Encoding header!");
                        return SC_400;
                    }
                    else if (index == HttpHeader::H_AUTHORIZATION)
                    {
                        LS_INFO(getLogSession(), "Status 400: duplicate "
                                "Authorization header!");
                        return SC_400;
                    }
                    else if (index == HttpHeader::H_ACC_ENCODING)
                        processAcceptEncoding(pTemp, pTemp1 - pTemp);
                    else if (index == HttpHeader::H_COOKIE)
                        m_iReqFlag |= IS_DUP_COOKIE;
                    index = HttpHeader::H_HEADER_END;
                }
            }
            else if (index >= HttpHeader::H_TE
                && index < HttpHeader::H_HEADER_END )
            {
                if (index == HttpHeader::H_EXPECT
                    && (ret = processExpectHeader(pTemp,
                                                  pTemp1 - pTemp)) != 0)
                    return ret;
                if (m_otherHeaderLen[ index - HttpHeader::H_TE] == 0)
                {
                    int valLen = pTemp1 - pTemp;
                    if (index == HttpHeader::H_UPGRADE)
                    {
                        if (valLen == 9 && strncasecmp(pTemp, "websocket", 9) == 0)
                            m_upgradeProto = UPD_PROTO_WEBSOCKET;
                        else if (valLen == 3 && strncasecmp(pTemp, "h2c", 3) == 0)
                        {
                            m_upgradeProto = UPD_PROTO_HTTP2;
                            //Destroy it, to avoid loop calling
                            *(char *)pLineBegin = 'x';
                            pLineBegin = pLineEnd + 1;
                            continue;
                        }
                    }
                    m_otherHeaderLen[ index - HttpHeader::H_TE] = pTemp1 - pTemp;
                    m_otherHeaderOffset[index - HttpHeader::H_TE] = pTemp - m_headerBuf.begin();
                }
                else
                    index = HttpHeader::H_HEADER_END;
                ret = 0;
            }
            if (index == HttpHeader::H_HEADER_END)
            {
                if (validateHeaderName(pLineBegin, pColon - pLineBegin) == false)
                    return SC_400;
                pCurHeader = newUnknownHeader();
                pCurHeader->keyOff = pLineBegin - m_headerBuf.begin();
                pCurHeader->keyLen = skipSpace(pColon, pLineBegin) - pLineBegin;
                pCurHeader->valOff = pTemp - m_headerBuf.begin();
                pCurHeader->valLen = pTemp1 - pTemp;
                ret = processUnknownHeader(pCurHeader, pLineBegin, pTemp);
            }

            if (ret != 0)
                return ret;
            pLineBegin = pLineEnd + 1;
        }
        else
        {
            int lineLen = pLineEnd - pLineBegin;
            if (lineLen == 0 || (lineLen == 1 && *pLineBegin == '\r'))
            {
                pLineBegin = pLineEnd + 1;
                headerfinished = true;
                break;
            }
            LS_INFO(getLogSession(), "Status 400: header line missing ':', "
                    "header data: '%.*s'", (int)(pLineEnd - pLineBegin), pLineBegin);
            pLineBegin = pLineEnd + 1;
            return SC_400;
        }
    }
    m_iReqHeaderBufFinished = pLineBegin - m_headerBuf.begin();
    if (headerfinished)
    {
        if (!validateConnectionOptions())
            return SC_400;
        if (m_ver == HTTP_1_1
            && !isHeaderSet(HttpHeader::H_HOST))
        {
            LS_INFO(getLogSession(), "Status 400: HTTP/1.1 request has no "
                    "Host header!");
            return SC_400;
        }
        if ((m_iReqFlag & IS_DUP_COOKIE)
            && (ret = mergeDupCookieHeaders()) != 0)
            return ret;
        if (m_upgradeProto != UPD_PROTO_NONE
            && !hasConnectionOption("upgrade", 7))
        {
            m_upgradeProto = UPD_PROTO_NONE;
            dropUnknownReqHeader("Upgrade", 7);
        }
        if (m_upgradeProto == UPD_PROTO_HTTP2
            && (!hasConnectionOption("http2-settings", 14)
                || getHttp2SettingsCount() != 1
                || !isHttp2SettingsValid()))
        {
            // A malformed optional upgrade is still a valid HTTP/1 request.
            m_upgradeProto = UPD_PROTO_NONE;
            dropUnknownReqHeader("Upgrade", 7);
            dropUnknownReqHeader("HTTP2-Settings", 14);
        }
        m_iHttpHeaderEnd = m_iReqHeaderBufFinished;
        m_iReqHeaderBufRead = m_headerBuf.size();
        m_iHeaderStatus = HEADER_OK;
        dropReqHeader(HttpHeader::H_EXPECT);
        dropUnknownReqHeader("Expect", 6);
        return 0;
    }
    else
    {
        LS_DBG_L(getLogSession(), "Request header not finished. \n%.*s\n",
                m_headerBuf.size(), m_headerBuf.begin());
    }
    return 1;
}


bool HttpReq::validateConnectionOptions() const
{
    if (isHeaderSet(HttpHeader::H_CONNECTION)
        && !isReqConnectionOptionValid(getHeader(HttpHeader::H_CONNECTION),
                                       getHeaderLen(HttpHeader::H_CONNECTION)))
        return false;

    int index = 0;
    key_value_pair *header;
    while ((header = m_unknHeaders.getObj(index++)) != NULL)
    {
        if (header->keyLen == 10
            && strncasecmp(m_headerBuf.getp(header->keyOff), "connection",
                           10) == 0
            && !isReqConnectionOptionValid(
                    m_headerBuf.getp(header->valOff), header->valLen))
            return false;
    }
    return true;
}


bool HttpReq::hasConnectionOption(const char *token, int len) const
{
    if (isHeaderSet(HttpHeader::H_CONNECTION)
        && hasReqHeaderToken(getHeader(HttpHeader::H_CONNECTION),
                             getHeaderLen(HttpHeader::H_CONNECTION),
                             token, len))
        return true;

    int index = 0;
    key_value_pair *header;
    while ((header = m_unknHeaders.getObj(index++)) != NULL)
    {
        if (header->keyLen == 10
            && strncasecmp(m_headerBuf.getp(header->keyOff), "connection",
                           10) == 0
            && hasReqHeaderToken(m_headerBuf.getp(header->valOff),
                                 header->valLen, token, len))
            return true;
    }
    return false;
}


int HttpReq::getHttp2SettingsCount() const
{
    int count = 0;
    int index = 0;
    key_value_pair *header;
    while ((header = m_unknHeaders.getObj(index++)) != NULL)
        if (header->keyLen == 14
            && strncasecmp(m_headerBuf.getp(header->keyOff),
                           "HTTP2-Settings", 14) == 0)
            ++count;
    return count;
}


bool HttpReq::isHttp2SettingsValid() const
{
    int len;
    const char *encoded = getHttp2Settings(len);
    AutoBuf decoded(0);
    return H2Connection::decodeH2cSettings(encoded, len, decoded) == LS_OK;
}


bool HttpReq::validateHeaderName(const char *name, int name_len)
{
    if (name_len <= 0)
        return false;
    const unsigned char *p = (const unsigned char *)name;
    const unsigned char *end = p + name_len;
    for (; p < end; ++p)
    {
        if ((*p >= '0' && *p <= '9')
            || (*p >= 'A' && *p <= 'Z')
            || (*p >= 'a' && *p <= 'z'))
            continue;
        switch (*p)
        {
        case '!': case '#': case '$': case '%': case '&': case '\'':
        case '*': case '+': case '-': case '.': case '^': case '_':
        case '`': case '|': case '~':
            continue;
        default:
            goto ERROR;
        }
    }
    return true;
ERROR:
    LS_INFO(getLogSession(),
            "Status 400: Invalid character in header name: '%.*s'",
            name_len, name);
    return false;
}


static void shiftReqHeaderOffsets(int *offset, const int *end,
                                  int lineBegin, int lineEnd, int shift)
{
    for (; offset < end; ++offset)
        if (*offset >= lineBegin && *offset < lineEnd)
            *offset -= shift;
}


// HTTP/1 clients may split cookies across several Cookie lines. Fold them
// into one "Cookie: a; b" line inserted before the blank line ending the
// header block, as HTTP/2 does, so cookie lookup, rewrite variables, cache
// keys, the litespeed_role check, and backends all see the same value.
// Duplicate lines were kept as unknown headers while parsing; remove their
// storage as well, since the proxy forwards the raw header buffer.
int HttpReq::mergeDupCookieHeaders()
{
    key_value_pair *pHeader;
    key_value_pair *pEnd = m_unknHeaders.end();
    int valLen = m_commonHeaderLen[HttpHeader::H_COOKIE];
    for (pHeader = m_unknHeaders.begin(); pHeader < pEnd; ++pHeader)
    {
        if (pHeader->keyLen == 6 && pHeader->valLen > 0
            && strncasecmp(m_headerBuf.getp(pHeader->keyOff), "Cookie", 6) == 0)
            valLen += pHeader->valLen + (valLen ? 2 : 0);
    }
    if (valLen > 65535)
    {
        LS_INFO(getLogSession(), "Status 400: merged Cookie header is too large!");
        return SC_400;
    }

    AutoBuf cookie(0);
    if (cookie.guarantee(valLen + 10) == -1)
        return SC_500;
    char *pBuf = m_headerBuf.begin();
    char *p = cookie.begin();
    memcpy(p, "Cookie: ", 8);
    p += 8;
    memcpy(p, getHeader(HttpHeader::H_COOKIE),
           m_commonHeaderLen[HttpHeader::H_COOKIE]);
    p += m_commonHeaderLen[HttpHeader::H_COOKIE];
    for (pHeader = m_unknHeaders.begin(); pHeader < pEnd; ++pHeader)
    {
        if (pHeader->keyLen == 6 && pHeader->valLen > 0
            && strncasecmp(pBuf + pHeader->keyOff, "Cookie", 6) == 0)
        {
            if (p > cookie.begin() + 8)
            {
                memcpy(p, "; ", 2);
                p += 2;
            }
            memcpy(p, pBuf + pHeader->valOff, pHeader->valLen);
            p += pHeader->valLen;
        }
    }
    memcpy(p, "\r\n", 2);

    // Compact in one pass. Indexed offsets move with their containing line;
    // unknown headers are ordered by wire position and move with one cursor.
    char *pRead = pBuf + m_reqLineOff + m_reqLineLen + 2;
    char *pWrite = pRead;
    char *pHeaderEnd = pBuf + m_iReqHeaderBufFinished - 2;
    key_value_pair *pReadHeader = m_unknHeaders.begin();
    key_value_pair *pWriteHeader = pReadHeader;
    int oldCfHeader = m_iCfRealIpHeader;
    m_iCfRealIpHeader = 0;
    while (pRead < pHeaderEnd)
    {
        char *pNext = (char *)memchr(pRead, '\n', pHeaderEnd - pRead);
        assert(pNext);
        ++pNext;
        bool drop = pNext - pRead >= 8
                    && strncasecmp(pRead, "Cookie:", 7) == 0;
        int shift = pRead - pWrite;
        int lineBegin = pRead - pBuf;
        int lineEnd = pNext - pBuf;
        if (!drop && shift)
        {
            shiftReqHeaderOffsets(m_commonHeaderOffset,
                                  m_commonHeaderOffset + HttpHeader::H_TE,
                                  lineBegin, lineEnd, shift);
            shiftReqHeaderOffsets(m_otherHeaderOffset,
                                  m_otherHeaderOffset + HttpHeader::H_HEADER_END
                                      - HttpHeader::H_TE,
                                  lineBegin, lineEnd, shift);
            if (m_iHostOff >= lineBegin && m_iHostOff < lineEnd)
                m_iHostOff -= shift;
        }
        while (pReadHeader < pEnd && pReadHeader->keyOff < lineEnd)
        {
            if (!drop)
            {
                *pWriteHeader = *pReadHeader;
                pWriteHeader->keyOff -= shift;
                pWriteHeader->valOff -= shift;
                if (oldCfHeader == pReadHeader - m_unknHeaders.begin() + 1)
                    m_iCfRealIpHeader = pWriteHeader - m_unknHeaders.begin() + 1;
                ++pWriteHeader;
            }
            ++pReadHeader;
        }
        if (!drop)
        {
            memmove(pWrite, pRead, pNext - pRead);
            pWrite += pNext - pRead;
        }
        pRead = pNext;
    }
    while (m_unknHeaders.end() > pWriteHeader)
        m_unknHeaders.pop();

    // The merged line fits in the removed lines' space. Move buffered body
    // or pipelined bytes once, preserving the final CRLF before them.
    assert(pHeaderEnd - pWrite >= valLen + 10);
    m_commonHeaderOffset[HttpHeader::H_COOKIE] = pWrite - pBuf + 8;
    m_commonHeaderLen[HttpHeader::H_COOKIE] = valLen;
    memcpy(pWrite, cookie.begin(), valLen + 10);
    pWrite += valLen + 10;
    int removed = pHeaderEnd - pWrite;
    memmove(pWrite, pHeaderEnd, m_headerBuf.end() - pHeaderEnd);
    m_headerBuf.resize(m_headerBuf.size() - removed);
    m_iReqHeaderBufFinished -= removed;
    return processHeader(HttpHeader::H_COOKIE);
}


int HttpReq::processUnpackedHeaderLines(UnpackedHeaders *headers)
{
    const char *name;
    const char *value;
    key_value_pair *pCurHeader = NULL;
    int index;
    int ret = 0;
    int cookie_headers = 0;
    const lsxpack_header *begin = headers->req_hdr_begin();
    const lsxpack_header *end   = headers->end();

    m_upgradeProto = UPD_PROTO_NONE; //0;
    while (begin < end)
    {
        name = m_headerBuf.begin() + begin->name_offset;
        value = m_headerBuf.begin() + begin->val_offset;
        if (begin->val_len >= 4 && memcmp(value, "() {", 4) == 0)
        {
            LS_INFO(getLogSession(), "Status 400: CVE-2014-6271, "
                    "CVE-2014-7169 signature detected in request header!");
            return SC_400;
        }
        if (memchr(value, 0, begin->val_len))
        {
            LS_INFO(getLogSession(), "Status 400: NUL byte in header value!");
            return SC_400;
        }
        if (memchr(value, '\r', begin->val_len))
        {
            LS_INFO(getLogSession(), "Status 400: '\r' in header value!");
            return SC_400;
        }

        index = begin->app_index;
        if (index == UPK_HDR_UNKNOWN)
        {
            index = HttpHeader::getIndex(name, begin->name_len);
            ((lsxpack_header *)begin)->app_index = index;
            ((lsxpack_header *)begin)->flags = (lsxpack_flag)(begin->flags | LSXPACK_APP_IDX);
        }
        if (index >= 0 && index < HttpHeader::H_TE)
        {
            if (index == HttpHeader::H_COOKIE)
            {
                if (begin->val_len > 15
                    && memmem(value, begin->val_len, "litespeed_role=", 15) != NULL)
                    m_iReqFlag |= IS_BL_COOKIE;

                m_iContextState |= COOKIE_PARSED;
                parseCookies(value, value + begin->val_len);
                ++cookie_headers;
                if (m_commonHeaderOffset[HttpHeader::H_COOKIE] == 0)
                {
                    m_commonHeaderOffset[HttpHeader::H_COOKIE] = begin->val_offset;
                    headers->setHeaderPos(index, begin - headers->begin());
                }
                m_commonHeaderLen[HttpHeader::H_COOKIE] = begin->val_offset + begin->val_len
                            - m_commonHeaderOffset[HttpHeader::H_COOKIE];
            }
            else
            {
                assert((index == HttpHeader::H_HOST
                         && (!begin->name_offset || !begin->name_len
                            || memcmp(name, ":authority", 10) == 0))
                       || index == (int)HttpHeader::getIndex(name, begin->name_len));
                if (m_commonHeaderOffset[index] == 0)
                {
                    m_commonHeaderLen[index] = begin->val_len;
                    m_commonHeaderOffset[index] = begin->val_offset;
                    ret = processHeader(index);
                    headers->setHeaderPos(index, begin - headers->begin());
                }
                else
                {
                    if (index == HttpHeader::H_CONTENT_LENGTH)
                    {
                        LS_INFO(getLogSession(), "Status 400: duplicate content-length!");
                        return SC_400;
                    }
                    if (index == HttpHeader::H_AUTHORIZATION)
                    {
                        LS_INFO(getLogSession(), "Status 400: duplicate "
                                "Authorization header!");
                        return SC_400;
                    }
                    if (index == HttpHeader::H_HOST && begin->name_len == 4)
                    {
                        *((char *)name + 3) = '2';
                        headers->markNameUpdated((lsxpack_header *)begin);
                    }
                    if (index == HttpHeader::H_ACC_ENCODING)
                        processAcceptEncoding(value, begin->val_len);
                    index = HttpHeader::H_HEADER_END;
                }
            }
        }
        else if (index >= HttpHeader::H_TE && index < HttpHeader::H_HEADER_END)
        {
            if (index == HttpHeader::H_EXPECT
                && (ret = processExpectHeader(value, begin->val_len)) != 0)
                return ret;
            m_otherHeaderLen[ index - HttpHeader::H_TE] = begin->val_len;
            m_otherHeaderOffset[index - HttpHeader::H_TE] = value - m_headerBuf.begin();
            ret = 0;
        }
        if (index == HttpHeader::H_HEADER_END)
        {
            if (validateHeaderName(name, begin->name_len) == false)
                return SC_400;
            pCurHeader = newUnknownHeader();
            pCurHeader->keyOff = begin->name_offset;
            pCurHeader->keyLen = begin->name_len;
            pCurHeader->valOff = value - m_headerBuf.begin();
            pCurHeader->valLen = begin->val_len;

            ret = processUnknownHeader(pCurHeader, name, value);
            if (*name == ' ')   //has been erased
                ((lsxpack_header *)begin)->buf = NULL;
        }
        if (ret != 0)
            return ret;
        ++begin;
    }

    if (cookie_headers < m_cookies.size())
        orContextState(REBUILD_COOKIE_UPKHDR);

    m_iHttpHeaderEnd = m_iReqHeaderBufFinished
        = m_iReqHeaderBufRead = m_headerBuf.size();
    m_iHeaderStatus = HEADER_OK;
    return 0;
}


int HttpReq::processHeader(int index)
{
    if (index >= HttpHeader::H_TE || index < 0)
        return 0;

    const char *pCur = m_headerBuf.begin() + m_commonHeaderOffset[index];
    int len = m_commonHeaderLen[index];
    const char *pBEnd = pCur + len;
    int ret;
    switch (index)
    {
    case HttpHeader::H_HOST:
        if (m_iHostOff == 0)
        {
            m_iHostOff = m_commonHeaderOffset[index];
            ret = postProcessHost(pCur, pBEnd);
            if (ret)
                return ret;
        }
        else if (getNewHostLen() > 0
                 && (getNewHostLen() != len
                     || strncasecmp(getNewHost(), pCur, len) != 0))
        {
            LS_INFO(getLogSession(), "Status 400: Host does not match "
                    "absolute request target!");
            return SC_400;
        }
        break;
    case HttpHeader::H_CONTENT_LENGTH:
        if (len == 0)
            return SC_400;
        if (!isdigit(*pCur))
            return SC_400;
        if (m_lEntityLength == LSI_BODY_SIZE_CHUNK)
            return SC_400;
        ret = parseContentLength(pCur, pBEnd, m_lEntityLength);
        if (ret)
            return ret;
        break;
    case HttpHeader::H_CONTENT_TYPE:
        updateBodyType(pCur, len);
        break;
    case HttpHeader::H_TRANSFER_ENCODING:
        if (*pCur == ',')
        {
            LS_INFO(getLogSession(), "Status 400: bad Transfer-Encoding starts with ','!");
            return SC_400;
        }
        if (isHeaderSet(HttpHeader::H_CONTENT_LENGTH))
        {
            LS_INFO(getLogSession(), "Status 400: both Transfer-Encoding and "
                    "Content-Length are present!");
            return SC_400;
        }
        if (len == 7 && strncasecmp(pCur, "chunked", 7) == 0)
        {
            if (getMethod() <= HttpMethod::HTTP_HEAD)
                return SC_400;
            m_lEntityLength = LSI_BODY_SIZE_CHUNK;
        }
        else
            return SC_501;
        break;
    case HttpHeader::H_USERAGENT:
        m_iUserAgentType = processUserAgent(pCur, pBEnd - pCur);
        break;
    case HttpHeader::H_ACC_ENCODING:
        processAcceptEncoding(pCur, len);
        break;
    case HttpHeader::H_CONNECTION:
        if (m_ver == HTTP_1_1)
            keepAlive(!hasReqHeaderToken(pCur, len, "close", 5));
        else
            keepAlive(hasReqHeaderToken(pCur, len, "keep-alive", 10));
        break;
    case HttpHeader::H_COOKIE:
        if (len > 15 && memmem(pCur, len, "litespeed_role=", 15) != NULL)
            m_iReqFlag |= IS_BL_COOKIE;
        break;
    default:
        break;
    }
    return 0;
}


void HttpReq::processAcceptEncoding(const char *value, int valueLen)
{
    parseAcceptEncoding(value, valueLen, m_iAcceptEncodingState);
    int seen = m_iAcceptEncodingState & ACCEPT_ENCODING_MASK;
    int accepted = (m_iAcceptEncodingState >> ACCEPT_ENCODING_BITS)
                   & ACCEPT_ENCODING_MASK;
    bool wildcard = (seen & ACCEPT_WILDCARD)
                    && (accepted & ACCEPT_WILDCARD);
    bool gzip = (seen & ACCEPT_GZIP) ? (accepted & ACCEPT_GZIP) : wildcard;
    bool br = (seen & ACCEPT_BR) ? (accepted & ACCEPT_BR) : wildcard;
    bool zstd = (seen & ACCEPT_ZSTD) ? (accepted & ACCEPT_ZSTD) : wildcard;
    m_iAcceptGzip = gzip ? REQ_GZIP_ACCEPT |
        (HttpServerConfig::getInstance().getGzipCompress() ? GZIP_ENABLED : 0)
        : 0;
    m_iAcceptBr = br ? REQ_BR_ACCEPT |
        (HttpServerConfig::getInstance().getBrCompress() ? BR_ENABLED : 0)
        : 0;
    m_iAcceptZstd = zstd ? REQ_ZSTD_ACCEPT |
        (HttpServerConfig::getInstance().getZstdCompress() ? ZSTD_ENABLED : 0)
        : 0;
}


int HttpReq::processExpectHeader(const char *value, int len)
{
    if (len == 0)
        return 0;
    if (len != 12 || strncasecmp(value, "100-continue", 12) != 0)
        return SC_417;
    orContextState(EXPECT_100);
    return 0;
}


int HttpReq::processUnknownHeader(key_value_pair *pCurHeader,
                                  const char *name, const char *value)
{
    LS_DBG_L(getLogSession(), "process unknown header '%.*s':'%.*s'",
             pCurHeader->keyLen, name, pCurHeader->valLen, value);
    if (pCurHeader->keyLen == 7 && strncasecmp(name, "Upgrade", 7) == 0)
    {
        if (pCurHeader->valLen == 9 && strncasecmp(value, "websocket", 9) == 0)
        {
            LS_DBG_L(getLogSession(), "mark for websocket upgrade");
            m_upgradeProto = UPD_PROTO_WEBSOCKET;
        }
        else if (pCurHeader->valLen == 3
                 && strncasecmp(value, "h2c", 3) == 0)
        {
            m_upgradeProto = UPD_PROTO_HTTP2;
            //Destroy it, to avoid loop calling
            memset((char *)(name - 2), 0x20, 7 + pCurHeader->valLen + 4);//
        }
    }
    else if ((pCurHeader->keyLen == 16
                 && (strncasecmp(name, "CF-Connecting-IP", 16) == 0))
             || (pCurHeader->keyLen == 9
                 && (strncasecmp(name, "X-Real-IP", 9) == 0)))
        m_iCfRealIpHeader = m_unknHeaders.getSize();
    else if (pCurHeader->keyLen == 17
                && strncasecmp(name, "X-Forwarded-Proto", 17) == 0)
    {
        if (pCurHeader->valLen == 5 && strncasecmp(value, "https", 5) == 0)
            m_iReqFlag |= IS_FORWARDED_HTTPS;
    }
    else if (pCurHeader->keyLen == 18
                && strncasecmp(name, "X-Forwarded-scheme", 18) == 0)
    {
        if (pCurHeader->valLen == 5 && strncasecmp(value, "https", 5) == 0)
        {
            memcpy((char *)name + 12, "Proto: ", 7);
            pCurHeader->keyLen = 17;
            m_iReqFlag |= IS_FORWARDED_HTTPS;
        }
    }
    else if (pCurHeader->keyLen == 5
                && (strncasecmp(name, "proxy", 5) == 0))
    {
        LS_INFO(getLogSession(), "Status 400: HTTPOXY attack detected!");
        return SC_400;
    }
    else if (pCurHeader->keyLen == 6
                && strncasecmp(name, "EXPECT", 6) == 0)
        return processExpectHeader(value, pCurHeader->valLen);
     return 0;
}


void HttpReq::processCacheFrontendHeader(bool trusted)
{
    if (!trusted || (m_iContextState & LSCACHE_FRONTEND))
        return;

    int valueLen;
    if (getHeader("X-LSCACHE", 9, valueLen)
        || getHeader("X-LITEMAGE", 10, valueLen))
    {
        m_iContextState |= LSCACHE_FRONTEND;
        addEnv("LSCACHE_FRONTEND", 16, "1", 1);
    }
}

int HttpReq::postProcessHost(const char *pCur, const char *pBEnd)
{
    int hostLen = getAuthorityHostLen(pCur, pBEnd - pCur);
    if (hostLen < 0)
    {
        LS_INFO(getLogSession(), "Status 400: invalid request authority!");
        m_iHostOff = 0;
        m_iHostLen = 0;
        return SC_400;
    }
    if ((pCur + 4) < pBEnd)
    {
        char ch1;
        int iNum = pBEnd - pCur;
        for (int i = 0; i < iNum; i++)
        {
            ch1 = pCur[i];
            if ((ch1 >= 'A') && (ch1 <= 'Z'))
            {
                ch1 |= 0x20;
                ((char *)pCur)[i] = ch1;
            }
        }
        if (strncmp((char *)pCur, "www.", 4) == 0)
            m_iLeadingWWW = 1;
    }
    m_iHostLen = hostLen;

    return 0;
}


const char *HttpReq::skipSpace(const char *pOrg, const char *pDest)
{
    char ch;
    if (pOrg > pDest)
    {
        //pTemp = pOrg - 1;
        for (; pOrg > pDest; pOrg--)
        {
            ch = *(pOrg - 1);
            if ((ch == ' ') || (ch == '\t') || (ch == '\r'))
                continue;
            else
                break;
        }
    }
    else
    {
        for (; pOrg < pDest; pOrg++)
        {
            if ((*pOrg == ' ') || (*pOrg == '\t') || (*pOrg == '\r'))
                continue;
            else
                break;
        }
    }
    return pOrg;
}


int HttpReq::skipSpaceBothSide(const char *&pHBegin, const char *&pHEnd)
{
    char ch;
    for (; pHBegin <= pHEnd; pHEnd--)
    {
        if (pHBegin == pHEnd)
            break;
        ch = *(pHEnd - 1);
        if ((ch == ' ') || (ch == '\t'))
            continue;
        else
            break;
    }
    if (pHBegin + 1 >= pHEnd)
        return (pHEnd - pHBegin);
    for (; pHBegin <= pHEnd; pHBegin++)
    {
        if (pHBegin == pHEnd)
            break;
        if ((*pHBegin == ' ') || (*pHBegin == '\t'))
            continue;
        else
            break;
    }
    return (pHEnd - pHBegin);
}


key_value_pair *HttpReq::newKeyValueBuf()
{
    return (key_value_pair *)ls_xpool_alloc(m_pPool, sizeof(key_value_pair));
}


key_value_pair *HttpReq::newUnknownHeader()
{
    if (m_unknHeaders.capacity() == 0)
        m_unknHeaders.guarantee(m_pPool, 16);
    else if (m_unknHeaders.capacity() <= m_unknHeaders.size() + 1)
        m_unknHeaders.guarantee(m_pPool, m_unknHeaders.capacity());
    return m_unknHeaders.getNew();
}


key_value_pair *HttpReq::getUnknHeaderByKey(const AutoBuf &buf,
        const char  *pName, int namelen) const
{
    const char *p;
    int index = 0;
    key_value_pair *ptr;
    while ((ptr = m_unknHeaders.getObj(index)) != NULL)
    {
        if (namelen == ptr->keyLen)
        {
            p = buf.getp(ptr->keyOff);
            if (strncasecmp(p, pName, namelen) == 0)
                return ptr;
        }
        ++index;
    }
    return NULL;
}


int HttpReq::processNewReqData(const struct sockaddr *pAddr)
{
    if (!m_pVHost->isEnabled())
    {
        LS_INFO(getLogSession(), "VHost disabled [%s], access denied.",
                getVHost()->getName());
        return SC_403;
    }
    if (m_iReqFlag & IS_BL_COOKIE)
    {
        LS_INFO(getLogSession(), "Forbidden cookie detected, access denied.");
        return SC_403;
    }

    if (!m_pVHost->enableGzip())
        andGzip(~GZIP_ENABLED);

    if (!m_pVHost->enableBr())
        andBr(~BR_ENABLED);

    if (!m_pVHost->enableZstd())
        andZstd(~ZSTD_ENABLED);
    AccessCache *pAccessCache = m_pVHost->getAccessCache();
    if (pAccessCache)
    {
        if (//!m_accessGranted &&
            !pAccessCache->isAllowed(pAddr))
        {
            LS_INFO(getLogSession(),
                    "[ACL] Access to virtual host [%s] is denied.",
                    getVHost()->getName());
            return SC_403;
        }
    }

    m_iScriptNameLen = getURILen();
    if (getLogger() && LS_LOG_ENABLED(LOG4CXX_NS::Level::DBG_LESS))
    {
        const char *pQS = getQueryString();
        int len = getQueryStringLen();
        LS_DBG_L(getLogSession(), "New request: Method=[%s], URI=[%s],"
                 " QueryString=[%.*s], Content Length=%lld\n",
                 HttpMethod::get(getMethod()), getURI(), len, pQS,
                 (long long)getContentLength());
    }
    //access control of virtual host
    return 0;
}


int HttpReq::getPort() const
{
    return m_pVHostMap->getPort();
}


const AutoStr2 &HttpReq::getPortStr() const
{
    return m_pVHostMap->getPortStr();
}


const AutoStr2 *HttpReq::getLocalAddrStr() const
{
    return m_pVHostMap->getAddrStr();
}


void HttpReq::getAAAData(struct AAAData &aaa, int &satisfyAny)
{
    m_pContext->getAAAData(aaa);
    if (aaa.m_pHTAuth)
    {
        m_pHTAuth = aaa.m_pHTAuth;
        m_pAuthRequired = m_pContext->getAuthRequired();
    }
    satisfyAny = m_pContext->isSatisfyAny();
    if (m_pFMContext)
    {
        if (m_pFMContext->getConfigBits() & BIT_ACCESS)
            aaa.m_pAccessCtrl = m_pFMContext->getAccessControl();
        if (m_pFMContext->getConfigBits() & BIT_AUTH)
            m_pHTAuth = aaa.m_pHTAuth = m_pFMContext->getHTAuth();
        if (m_pFMContext->getConfigBits() & BIT_AUTH_REQ)
            m_pAuthRequired = aaa.m_pRequired = m_pFMContext->getAuthRequired();
        if (m_pFMContext->getConfigBits() & BIT_SATISFY)
            satisfyAny      = m_pFMContext->isSatisfyAny();
    }
}


int HttpReq::isPythonContext() const
{
    return m_pContext && m_pContext->isPythonContext();
}


int HttpReq::isAppContext() const
{
    return m_pContext && m_pContext->isAppContext();
}


int HttpReq::translatePath(const char *pURI, int uriLen, char *pReal,
                           int len) const
{

    const HttpContext *pContext = m_pContext;
    *pReal = 0;
    if ((!pContext) ||
        (strncmp(pContext->getURI(), pURI, pContext->getURILen()) != 0))
        pContext = m_pVHost->bestMatch(pURI, uriLen);

    if (pContext && pContext->getHandlerType() > HandlerType::HT_STATIC)
        pContext = NULL;
    return translate(pURI, uriLen, pContext, pReal, len);
}


int HttpReq::translate(const char *pURI, int uriLen,
                       const HttpContext *pContext, char *pReal, int len) const
{
    char *pHead = pReal;
    int l;
    *pReal = 0;
    //offset context URI from request URI
    if (pContext != NULL)
    {
        //assert( pContext->match( pURI ) );
        l = pContext->getLocationLen();
        if (l >= len)
            return LS_FAIL;
        ::memmove(pReal, pContext->getLocation(), l);
        len -= l;
        pReal += l;
        if ('/' == *pURI)
        {
            uriLen -= pContext->getURILen();
            pURI += pContext->getURILen();
        }
    }
    else
    {
        const AutoStr2 *pDocRoot = m_pVHost->getDocRoot();
        l = pDocRoot->len();
        if (l >= len)
            return LS_FAIL;
        ::memmove(pReal , pDocRoot->c_str(), l);
        len -= l;
        pReal += l;
        ++pURI;
        --uriLen;
    }
    if (uriLen > 0)
    {
        if (uriLen >= len)
            return LS_FAIL;
        ::memmove(pReal, pURI, uriLen);
        pReal += uriLen;
    }
    *pReal = 0;
    return pReal - pHead;
}


int HttpReq::setCurrentURL(const char *pURL, int len, int alloc)
{
    assert(pURL);
    if (len <= 0 || *pURL != '/' || !isReqTargetValid(pURL, len))
    {
        LS_DBG_L(getLogSession(), "Invalid internal redirect URL.");
        return SC_400;
    }
    char *pURI;
    int iURILen = len;
    const char *pArgs = pURL;
    if (getLocation() == pURL)
    {
        //share the buffer of location
        pURI = (char *)getLocation();
        ls_str_set(&m_location, NULL, 0);
    }
    else
    {
        pURI = (char *)ls_xpool_alloc(m_pPool, len + URL_INDEX_PAD);
        if (!pURI)
            return SC_500;
    }
    //decode URI
    int n = HttpUtil::unescapeInPlace(pURI, iURILen, pArgs);
    if (n == -1)
    {
        LS_DBG_L(getLogSession(), "Unable to decode request URI: %.*s.",
                 len, pURL);
        return SC_400;    //invalid url format
    }
    iURILen = normalizeDecodedReqPath(pURI, iURILen);
    if (iURILen == LS_FAIL)
    {
        LS_DBG_L(getLogSession(), "Invalid decoded internal redirect URI.");
        return SC_400;
    }
    uSetURI(pURI, iURILen);
    if ((alloc) || (n - 1 - (pArgs - pURI) > 0))
        setQS(getURI() + (pArgs - pURI), n - 1 - (pArgs - pURI));
    else
        m_curUrl.val = m_pUrls[m_iRedirects - 1].val;
    m_iScriptNameLen = getURILen();
    ls_str_setlen(&m_pathInfo, 0);
    return 0;
}


int HttpReq::setRewriteURI(const char *pURL, int len, int encoded)
{
    if (!pURL || len <= 0 || *pURL != '/')
        return LS_FAIL;
    if (len > MAX_URL_LEN)
        len = MAX_URL_LEN;
    char *pURI = (char *)ls_xpool_alloc(m_pPool, len + URL_INDEX_PAD);
    if (!pURI)
        return LS_FAIL;
    memcpy(pURI, pURL, len);
    pURI[len] = 0;
    int uriLen = normalizeDecodedReqPath(pURI, len);
    if (uriLen == LS_FAIL)
        return LS_FAIL;
    pURI[uriLen] = 0;
    setNormalizedURI(pURI, uriLen, encoded);
    return 0;
}


//pURI must be a normalized pool buffer with URL_INDEX_PAD spare bytes.
void HttpReq::setNormalizedURI(char *pURI, int uriLen, int encoded)
{
    uSetURI(pURI, uriLen);
    //A [P,NE] target is already percent-encoded for the backend.
    m_pEncodedURI = encoded ? pURI : NULL;
    m_iScriptNameLen = getURILen();
}


int HttpReq::appendIndexToUri(const char *pIndex, int indexLen)
{
    ls_str_xappend(&m_curUrl.key, pIndex, indexLen, m_pPool);
    m_iScriptNameLen = getURILen();
    ls_str_setlen(&m_pathInfo, 0);
    return 0;
}


int HttpReq::setRewriteQueryString(const char *pQS, int len)
{
    setQS(pQS, len);
    return 0;
}


static void sanitizeHeaderValue(char *pHeaderVal, int len)
{
    char *pHeaderEnd = pHeaderVal + len;
    while(pHeaderVal < pHeaderEnd)
    {
        if (*pHeaderVal == '\r' || *pHeaderVal == '\n')
            *pHeaderVal = ' ';
        ++pHeaderVal;
    }
}


int HttpReq::setRewriteLocation(char *pURI, int uriLen,
                                const char *pQS, int qsLen, int escape)
{
    if (uriLen < 0 || qsLen < 0)
        return LS_FAIL;
    long long needLen = (long long)uriLen + qsLen + 12
                        + ((escape) ? uriLen : 0);
    int totalLen = (needLen > MAX_URL_LEN) ? MAX_URL_LEN + 10
                                           : (int)needLen;

    char *p = (char *)ls_xpool_alloc(m_pPool, totalLen + URL_INDEX_PAD);
    char *pEnd = p + totalLen - 8;
    ls_str_set(&m_location, p, totalLen);
    if (escape)
        p += HttpUtil::escape(pURI, uriLen, p, pEnd - p + 1);
    else
    {
        if (uriLen > pEnd - p)
            uriLen = pEnd - p;
        memcpy(p, pURI, uriLen);
        sanitizeHeaderValue(p, uriLen);
        p += uriLen;
    }
    if (qsLen != 0 && p < pEnd)
    {
        *p++ = '?';
        if (qsLen > pEnd - p)
            qsLen = pEnd - p;
        memmove(p, pQS, qsLen);
        sanitizeHeaderValue(p, qsLen);
        p += qsLen;
    }
    *p = 0;
    ls_str_setlen(&m_location, p - getLocation());
    return 0;
}


int HttpReq::saveCurURL()
{
    if (m_iRedirects >= MAX_REDIRECTS)
    {
        LS_ERROR(getLogSession(), "Maximum number of redirect reached.");
        return SC_500;
    }
    m_pUrls[m_iRedirects].key = m_curUrl.key;
    m_pUrls[m_iRedirects++].val = m_curUrl.val;

    return 0;
}


int HttpReq::internalRedirect(const char *pURL, int len, int alloc)
{
    assert(pURL);
    int ret = saveCurURL();
    if (ret)
        return ret;
    ret = setCurrentURL(pURL, len, alloc);
    if (ret)
    {
        --m_iRedirects;
        m_curUrl.key = m_pUrls[m_iRedirects].key;
        m_curUrl.val = m_pUrls[m_iRedirects].val;
        return ret;
    }
    ls_str_setlen(&m_pathInfo, 0);
    return detectLoopRedirect();
}


int HttpReq::internalRedirectURI(const char *pURI, int len,
                                 int resetPathInfo, int encoded)
{
    assert(pURI);
    int ret = saveCurURL();
    if (ret)
        return ret;
    ret = setRewriteURI(pURI, len, encoded);
    if (ret)
    {
        --m_iRedirects;
        m_curUrl.key = m_pUrls[m_iRedirects].key;
        m_curUrl.val = m_pUrls[m_iRedirects].val;
        return SC_400;
    }
    if (resetPathInfo)
    {
        ls_str_setlen(&m_pathInfo, 0);
        return detectLoopRedirect();
    }
    return 0;
}

int HttpReq::detectLoopRedirect(const char *pURI, int uriLen,
                                const char *pArg, int qsLen, int isSSL)
{
    //detect loop
    int i;
    if (!pURI || uriLen < 0 || qsLen < 0 || (qsLen > 0 && !pArg))
        return 0;
    const char *p = pURI;
    int relativeLen = uriLen;

    if (isHttps())
        isSSL = 1;

    int schemeLen = 0;
    if (uriLen >= 7 && strncasecmp(p, "http://", 7) == 0)
        schemeLen = 7;
    else if (uriLen >= 8 && strncasecmp(p, "https://", 8) == 0)
        schemeLen = 8;
    if (schemeLen)
    {
        int targetIsHttps = schemeLen == 8;
        if (targetIsHttps != isSSL)
            return 0;
        p += schemeLen;
        const char *pOldHost = getHeader(HttpHeader::H_HOST);
        int oldHostLen = getHeaderLen(HttpHeader::H_HOST);
        const char *pEnd = pURI + uriLen;
        if (!*pOldHost || oldHostLen >= pEnd - p
            || strncasecmp(p, pOldHost, oldHostLen) != 0)
            return 0;
        p += oldHostLen;
        if (*p != '/')
            return 0;
        relativeLen = pEnd - p;
    }

    const char *pCurURI = getURI();
    const char *pCurArg = getQueryString();
    int         iCurURILen = getURILen();
    int         iCurQSLen = getQueryStringLen();
    if ((iCurURILen == relativeLen) && (iCurQSLen == qsLen)
        && (pCurURI != p) &&
        (strncmp(p, pCurURI, iCurURILen) == 0) &&
        (iCurQSLen == 0 || memcmp(pArg, pCurArg, iCurQSLen) == 0))
        return 1;
    for (i = 0; i < m_iRedirects; ++i)
    {
        ls_strpair_t tmp = m_pUrls[i];
        if (((((int)ls_str_len(&tmp.key) == uriLen)
              && (strncmp(ls_str_cstr(&tmp.key), pURI,
                          ls_str_len(&tmp.key)) == 0))
             || (((int)ls_str_len(&tmp.key) == relativeLen)
                 && (strncmp(ls_str_cstr(&tmp.key), p,
                             ls_str_len(&tmp.key)) == 0)))
            && ((int)ls_str_len(&tmp.val) == qsLen)
            && (qsLen == 0 || memcmp(ls_str_cstr(&tmp.val), pArg,
                                     qsLen) == 0))
            break;
    }
    if (i < m_iRedirects)   //loop detected
        return 1;

    return 0;
}

int HttpReq::detectLoopRedirect(int cmpCurUrl, const char *pUri,
                                int uriLen,
                                const char *pArg, int argLen)
{
    if (!pUri || uriLen < 0 || argLen < 0 || (argLen > 0 && !pArg))
        return 0;
    int i = 0;
    ls_strpair_t *pUrlQs;

    if (cmpCurUrl)
    {
        i = -1;
        pUrlQs = &m_curUrl;
    }
    else
        pUrlQs = &m_pUrls[i];
    while (i < m_iRedirects)
    {
        if
        (
            ((int)ls_str_len(&pUrlQs->key) == uriLen)
            && (memcmp(ls_str_cstr(&pUrlQs->key), pUri, uriLen) == 0)
            && ((int)ls_str_len(&pUrlQs->val) == argLen)
            && (argLen == 0
                || memcmp(ls_str_cstr(&pUrlQs->val), pArg, argLen) == 0)
        )
            break;
        ++i;
        pUrlQs = &m_pUrls[i];

    }
    if (i < m_iRedirects)   //loop detected
    {
        // cmpCurUrl starts with the live URL at index -1.  There is no saved
        // redirect to pop when that entry itself matches.
        if (i >= 0 && m_iRedirects > 0)
        {
            --m_iRedirects;
            m_curUrl.key = m_pUrls[m_iRedirects].key;
            m_curUrl.val = m_pUrls[m_iRedirects].val;
        }
        LS_ERROR(getLogSession(), "Detected loop redirection.");
        //FIXME:
        // print the redirect url stack.
        return SC_500;
    }
    LS_DBG_L(getLogSession(), "Redirect to: \n\tURI=[%.*s],\n"
             "\tQueryString=[%.*s]", uriLen, pUri, argLen, pArg);
    if (m_pReqBodyBuf)
        m_pReqBodyBuf->rewindReadBuf();

    return 0;
}


int HttpReq::redirect(const char *pURL, int len, int alloc)
{
    //int method = getMethod();
    if (//( HttpMethod::HTTP_PUT < method )||
        (*pURL != '/'))
    {
        if (pURL != getLocation())
            setLocation(pURL, len);
        //Do not remove this line, otherwise, external custom error page breaks
        setStatusCode(SC_302);
        return SC_302;
    }
    return internalRedirect(pURL, len, alloc);
}


int HttpReq::contextRedirect(const HttpContext *pContext, int destLen)
{
    int code = pContext->redirectCode();
    if ((code >= SC_400) || ((code != -1) && (code < SC_300)))
        return code;
    char *pDestURI = HttpResourceManager::getGlobalBuf();
    const int maxRedirectLen = GLOBAL_BUF_SIZE - 1;
    if (!destLen)
    {
        int contextURILen = pContext->getURILen();
        int uriLen = getURILen();
        destLen = pContext->getLocationLen();
        int appendLen = (contextURILen < uriLen) ? uriLen - contextURILen : 0;
        if (destLen < 0 || appendLen > maxRedirectLen - destLen)
            return SC_414;
        memmove(pDestURI, pContext->getLocation(), destLen);
        if (appendLen > 0)
        {
            memmove(pDestURI + destLen, getURI() + contextURILen,
                    appendLen);
            destLen += appendLen;
        }
        pDestURI[destLen] = 0;
    }
    else if (destLen > maxRedirectLen)
        return SC_414;

    if ((code != -1) || (*pDestURI != '/'))
    {
        if (code == -1)
            code = SC_302;
        if (memchr(pDestURI, '?', destLen) == NULL)
        {
            int qslen = getQueryStringLen();
            if (qslen > 0)
            {
                if (qslen >= maxRedirectLen - destLen)
                    return SC_414;
                memmove(pDestURI + destLen + 1, getQueryString(), qslen);
                *(pDestURI + destLen++) = '?';
                destLen += qslen;
                pDestURI[destLen] = 0;
            }
        }
        setLocation(pDestURI, destLen);
        return code;
    }
    else
        return internalRedirect(pDestURI, destLen);
}


static const char *findSuffix(const char *pBegin, const char *pEnd)
{
    const char *pCur = pEnd;
    if (pBegin < pEnd - 32)
        pBegin = pEnd - 32;
    while (pCur > pBegin)
    {
        char ch = *(pCur - 1);
        if (ch == '/')
            break;
        if (ch == '.')
            return pCur;
        --pCur;
    }
    return NULL;
}


int HttpReq::processMatchList(const HttpContext *pContext,
                              const char *pURI, int iURILen)
{
    m_iMatchedLen = 2048;
    const HttpContext *pMatchContext = pContext->match(pURI, iURILen,
                                       HttpResourceManager::getGlobalBuf(),
                                       m_iMatchedLen);
    if (pMatchContext)
    {
        m_pContext = pMatchContext;
        m_pHttpHandler = m_pContext->getHandler();
        if (m_pContext->isAppContext())
            return 0;
        if (pMatchContext->getHandlerType() != HandlerType::HT_REDIRECT)
        {
            char *p = strchr(HttpResourceManager::getGlobalBuf(), '?');
            if (p)
            {
                *p = 0;
                int newLen = p - HttpResourceManager::getGlobalBuf();
                ++p;
                int qsLen = m_iMatchedLen - newLen - 1;
                if (qsLen < 0)
                    qsLen = 0;
                setQS(p, qsLen);
                m_iMatchedLen = newLen;
            }
        }
        if (m_iMatchedLen == 0)
        {
            m_iMatchedLen = iURILen;
            memmove(HttpResourceManager::getGlobalBuf(), pURI, iURILen + 1);
        }
    }
    else
        m_iMatchedLen = 0;
    return m_iMatchedLen;
}


int HttpReq::checkSuffixHandler(const char *pURI, int len, int &cacheable)
{
    if (!m_iMatchedLen)
    {
        const char *pURIEnd = pURI + len - 1;
        int ret = processSuffix(pURI, pURIEnd, cacheable);
        if (ret)
            return ret;
    }
    if (m_pHttpHandler->getType() == HandlerType::HT_PROXY)
        return -2;
    if (!m_pContext->isAppContext())
        LS_DBG_L(getLogSession(), "Cannot find appropriate handler for [%s].",
                 pURI);

#ifdef LS_ENABLE_DEBUG
    LS_ERROR(getLogSession(), "checkSuffixHandler for [%s] return 404.", pURI);
#endif
    return SC_404;
}


int HttpReq::processSuffix(const char *pURI, const char *pURIEnd,
                           int &cacheable)
{
    const char *pSuffix = findSuffix(pURI, pURIEnd);
    if (pSuffix)
    {
        const HotlinkCtrl *pHLC = m_pVHost->getHotlinkCtrl();
        if (pHLC)
        {
            int ret = checkHotlink(pHLC, pSuffix);
            if (ret)
            {
                if (cacheable)
                    cacheable = ret;
                else
                    return ret;
            }
        }
    }
    if (m_pHttpHandler->getType() == HandlerType::HT_NULL)
        return setMimeBySuffix(pSuffix);
    return 0;
}


const char *HttpReq::getMimeBySuffix(const char *pSuffix)
{
    const MimeSetting *pMime = m_pContext->determineMime(pSuffix,
                               (char *)m_pForcedType);
    if (pMime)
        return pMime->getMIME()->c_str();
    else
        return NULL;
}


int HttpReq::setMimeBySuffix(const char *pSuffix)
{
    if (!m_pMimeType)
        m_pMimeType = m_pContext->determineMime(pSuffix, (char *)m_pForcedType);
    m_pHttpHandler = m_pMimeType->getHandler();
    if (!m_pHttpHandler)
    {
        LS_INFO(getLogSession(),
                "Missing handler for suffix [.%s], access denied.",
                pSuffix ? pSuffix : "");
        return SC_403;
    }
    if (m_pHttpHandler->getType() != HandlerType::HT_NULL)
    {
        LS_DBG_L(getLogSession(), "Find handler [%s] for [.%s].",
                 m_pHttpHandler->getName(), pSuffix ? pSuffix : "");
        if (!m_pContext->isScriptEnabled())
        {
            LS_INFO(getLogSession(), "Scripting is disabled for "
                    "VHost [%s], context [%s] access denied.",
                    m_pVHost->getName(), m_pContext->getURI());
            return SC_403;
        }
    }
    else
    {
        if (getPathInfoLen() > 0)   //Path info is not allowed for static file
        {
            LS_ERROR(getLogSession(),
                    "URI '%s' refers to a static file with PATH_INFO [%s].",
                    getURI(), getPathInfo());
            return SC_404;
        }
        if ((m_pMimeType->getMIME()->len() > 20) &&
            (strncmp("x-httpd-", m_pMimeType->getMIME()->c_str() + 12, 8) == 0))
        {
            LS_ERROR(getLogSession(), "MIME type [%s] for suffix '.%s' does not "
                     "allow serving as static file, access denied!",
                     m_pMimeType->getMIME()->c_str(), pSuffix ? pSuffix : "");
            dumpHeader();
            return SC_403;
        }
    }
    return 0;
}


static int normalizeInternalRedirectPath(char *pPath, int len)
{
    if (len <= 0 || *pPath != '/')
        return LS_FAIL;

    char *pSrc = pPath + 1;
    char *pEnd = pPath + len;
    char *pDest = pPath + 1;
    bool trailingSlash = len > 1 && pEnd[-1] == '/';
    while (pSrc < pEnd)
    {
        while (pSrc < pEnd && *pSrc == '/')
            ++pSrc;
        const char *pSegment = pSrc;
        while (pSrc < pEnd && *pSrc != '/')
        {
            unsigned char ch = (unsigned char)*pSrc;
            if (ch < 0x20 || ch == 0x7f || ch == '\\')
                return LS_FAIL;
            ++pSrc;
        }
        int segmentLen = pSrc - pSegment;
        if (segmentLen == 0)
            break;
        if (segmentLen == 2 && pSegment[0] == '.' && pSegment[1] == '.')
            return LS_FAIL;
        if (segmentLen == 1 && pSegment[0] == '.')
            continue;
        if (pDest != pPath + 1)
            *pDest++ = '/';
        memmove(pDest, pSegment, segmentLen);
        pDest += segmentLen;
    }
    if (trailingSlash && pDest != pPath + 1 && pDest[-1] != '/')
        *pDest++ = '/';
    *pDest = 0;
    return pDest - pPath;
}


int HttpReq::locationToUrl(const char *pLocation, int len)
{
    if (!pLocation || !m_pVHost || len <= 0 || len > MAX_URL_LEN
        || *pLocation != '/')
        return LS_FAIL;

    const char *pQuery = (const char *)memchr(pLocation, '?', len);
    int pathLen = pQuery ? pQuery - pLocation : len;
    int queryLen = len - pathLen;
    char *pDecoded = (char *)ls_xpool_alloc(m_pPool, pathLen + 1);
    if (!pDecoded)
        return LS_FAIL;
    int decodedLen = decodeReqPath(pLocation, pathLen, pDecoded);
    if (decodedLen == LS_FAIL)
        return LS_FAIL;
    pDecoded[decodedLen] = 0;
    decodedLen = normalizeInternalRedirectPath(pDecoded, decodedLen);
    if (decodedLen == LS_FAIL)
    {
        LS_WARN(getLogSession(), "Rejected unsafe internal redirect location.");
        return LS_FAIL;
    }

    const char *pMapped = pDecoded;
    int mappedLen = decodedLen;
    const HttpContext *pNewCtx = m_pVHost->matchLocation(pDecoded,
                                                         decodedLen);
    if (pNewCtx)
    {
        int locationLen = pNewCtx->getLocationLen();
        int suffixLen = decodedLen - locationLen;
        int contextURILen = pNewCtx->getURILen();
        if (suffixLen < 0 || contextURILen > MAX_URL_LEN - suffixLen)
            return LS_FAIL;
        mappedLen = contextURILen + suffixLen;
        char *pURI = (char *)ls_xpool_alloc(m_pPool, mappedLen + 1);
        if (!pURI)
            return LS_FAIL;
        memcpy(pURI, pNewCtx->getURI(), contextURILen);
        memcpy(pURI + contextURILen, pDecoded + locationLen, suffixLen);
        pURI[mappedLen] = 0;
        pMapped = pURI;
        LS_DBG_H(getLogSession(), "File [%s] has been mapped to URI: [%s],"
                 " via context: [%s]", pDecoded, pMapped,
                 pNewCtx->getURI());
    }

    size_t escapedSize = (size_t)mappedLen * 3 + queryLen + 4;
    char *pEscaped = (char *)ls_xpool_alloc(m_pPool, escapedSize);
    if (!pEscaped)
        return LS_FAIL;
    char *pEscapedEnd = escape_uri(pEscaped, pEscaped + escapedSize - 1,
                                   pMapped, mappedLen);
    int escapedLen = pEscapedEnd - pEscaped;
    if (escapedLen > MAX_URL_LEN - queryLen)
        return LS_FAIL;
    if (queryLen)
    {
        memcpy(pEscapedEnd, pQuery, queryLen);
        pEscapedEnd += queryLen;
        escapedLen += queryLen;
    }
    *pEscapedEnd = 0;
    if (setLocation(pEscaped, escapedLen) != escapedLen)
        return LS_FAIL;
    return 0;
}


int HttpReq::postRewriteProcess(const char *pURI, int len)
{
    //if is rewriten to file path, reverse lookup context from file path
    if (!pURI || len <= 0 || len > MAX_URL_LEN)
        return LS_FAIL;
    char *pNormalized = (char *)ls_xpool_alloc(m_pPool, len + URL_INDEX_PAD);
    if (!pNormalized)
        return LS_FAIL;
    memcpy(pNormalized, pURI, len);
    pNormalized[len] = 0;
    len = normalizeDecodedReqPath(pNormalized, len);
    if (len == LS_FAIL)
        return LS_FAIL;
    pNormalized[len] = 0;
    pURI = pNormalized;

    const HttpContext *pNewCtx;
    pNewCtx = m_pVHost->matchLocation(pURI, len);
    if (pNewCtx)
    {
        // should skip context processing;
        m_iContextState &= ~PROCESS_CONTEXT;
        //The rewrite target is a new file, so a prior FilesMatch is stale.
        if (pNewCtx != m_pContext || m_pFMContext)
            m_iContextState &= ~CONTEXT_AUTH_CHECKED;
        m_pFMContext = NULL;
        m_pContext = pNewCtx;
        m_pHttpHandler = pNewCtx->getHandler();
        m_pMimeType = NULL;
        m_iMatchedLen = len;
        memmove(HttpResourceManager::getGlobalBuf(), pURI, len + 1);
    }
    else
    {
        setNormalizedURI(pNormalized, len, 0);
        if (m_pContext && len > m_pContext->getURILen())
        {
            const HttpContext *pContext = m_pVHost->bestMatch(pURI, len);
            if (pContext != m_pContext)
            {
                m_pContext = pContext;
                m_iContextState &= ~CONTEXT_AUTH_CHECKED;
                return 1;
            }
        }
        if (m_pContext && (strncmp(m_pContext->getURI(), pURI,
                                   m_pContext->getURILen()) != 0))
        {
            if (m_pContext->shouldMatchFiles())
                filesMatch(getURI() + getURILen());
            return 1;
        }
    }
    return 0;
}


int HttpReq::processContext()
{
    const char *pURI;
    int   iURILen;
    const HttpContext *pOldCtx = m_pContext;
    pURI = getURI();
    iURILen = getURILen();
    m_pMimeType = NULL;
    m_iMatchedLen = 0;
    HttpVHost *pGlobalVHost = HttpServerConfig::getInstance().getGlobalVHost();

    if (!m_pVHost)
    {
        LS_ERROR(getLogSession(), "No Vhost found");
        return SC_404;
    }
    if (m_pVHost->getRootContext().getMatchList())
        processMatchList(&m_pVHost->getRootContext(), pURI, iURILen);
    if (!m_iMatchedLen && (pGlobalVHost) && pGlobalVHost->getRootContext().getMatchList())
    {
        processMatchList(&pGlobalVHost->getRootContext(), pURI, iURILen);
    }

    if (!m_iMatchedLen)
    {
        m_pContext = m_pVHost->bestMatch(pURI, iURILen);
        if (!m_pContext)
        {
            LS_ERROR(getLogSession(), "No context found for URI: [%s].", pURI);
            //Add the below asset will casue DEBUG version crash
            assert(!(iURILen == 1 && pURI[0] == '/'));
            return SC_404;
        }
        LS_DBG_H(getLogSession(), "Find context with URI: [%s], "
                 "location: [%s].", m_pContext->getURI(),
                 m_pContext->getLocation() ? m_pContext->getLocation() : "");

        if ((*(m_pContext->getURI() + m_pContext->getURILen() - 1) == '/') &&
            (*(pURI + m_pContext->getURILen() - 1) != '/'))
            return redirectDir(pURI);
        if (((m_pContext->getURILen() == 1)
                || (m_pContext->getHandler()->getType() == HandlerType::HT_NULL))
            && (pGlobalVHost))
        {
            const HttpContext *pGCtx = pGlobalVHost->bestMatch(pURI, iURILen);
            if ((pGCtx) && (pGCtx->getURILen() > 1))
            {
                m_pContext = pGCtx;
                orContextState(GLOBAL_VH_CTX);
                LS_DBG_H(getLogSession(), "Find global context with URI: [%s], "
                            "location: [%s]",
                            m_pContext->getURI(),
                            m_pContext->getLocation() ? m_pContext->getLocation() : "");
            }
        }
        m_pHttpHandler = m_pContext->getHandler();

        if (m_pContext->getMatchList())   //regular expression match
            processMatchList(m_pContext, pURI, iURILen);
    }
    if (m_pContext != pOldCtx)
    {
        m_pFMContext = NULL;
        m_iContextState &= ~CONTEXT_AUTH_CHECKED;
    }
    if (m_pHttpHandler->getType() == HandlerType::HT_PROXY)
        return -2;
    if (m_pHttpHandler->getType() == HandlerType::HT_MODULE
        && m_iMatchedLen == 0)
    {
      setScriptNameLen(m_pContext->getURILen());
    }
    return 0;
}


int HttpReq::processContextPath()
{
    clearContextState(NATIVE_AUTOINDEX);
    int ret;
    const char *pURI;
    int   iURILen;
    pURI = getURI();
    iURILen = getURILen();
    if (m_pContext->getHandlerType() == HandlerType::HT_REDIRECT)
    {
        ret = contextRedirect(m_pContext, m_iMatchedLen);
        if (ret)
            return ret;
        return LS_FAIL;
    }

    if (m_iMatchedLen)
        return processMatchedURI(pURI, iURILen,
                                 HttpResourceManager::getGlobalBuf(),
                                 m_iMatchedLen);

    int cacheable = 0;
    ret = processURIEx(pURI, iURILen, cacheable);


    if (cacheable > 1)         //hotlinking status
        return cacheable;
    return ret;
}


char *HttpReq::allocateAuthUser()
{
    m_pAuthUser = (char *)ls_xpool_alloc(m_pPool, AUTH_USER_SIZE);
    return m_pAuthUser;
}


int HttpReq::redirectDir(const char *pURI)
{
    char newLoc[MAX_URL_LEN];
    char *p = newLoc;
    char *pEnd = newLoc + sizeof(newLoc);
    p += HttpUtil::escape(pURI, p, MAX_URL_LEN - 4);
    *p++ = '/';
    const char *pQueryString = getQueryString();
    if (pQueryString)
    {
        int len = getQueryStringLen();
        *p++ = '?';
        if (len > pEnd - p)
            len = pEnd - p;
        memmove(p, pQueryString, len);
        p += len;
    }
    setLocation(newLoc, p - newLoc);
    return SC_301;
}


int HttpReq::processMatchedURI(const char *pURI, int uriLen,
                               char *pMatched, int len)
{
    if (!m_pContext->allowBrowse())
    {
        LS_INFO(getLogSession(), "Context [%s] is not accessible: access denied.",
                m_pContext->getURI());
        return SC_403; //access denied
    }
    if (m_pHttpHandler->getType() >= HandlerType::HT_FASTCGI)
    {
        m_pRealPath = NULL;
        return 0;
    }
    char *pBegin = pMatched + 1;
    char *pEnd = pMatched + len;
    int cacheable = 0;
    return processPath(pURI, uriLen, pMatched, pBegin, pEnd, cacheable);

}


int HttpReq::processURIEx(const char *pURI, int uriLen, int &cacheable)
{
    if (m_pContext)
    {
        if (!m_pContext->allowBrowse())
        {
            LS_INFO(getLogSession(), "Context [%s] is not accessible: "
                    "access denied.", m_pContext->getURI());
            return SC_403; //access denied
        }
        if (m_pContext->getHandlerType() >= HandlerType::HT_FASTCGI)
        {
            int contextLen = m_pContext->getURILen();
            cacheable = (contextLen >= uriLen);
            m_iScriptNameLen = contextLen;
            if ((contextLen != uriLen)
                && (*(m_pContext->getURI() + contextLen - 1) == '/'))
                --contextLen;
            if (contextLen < uriLen)
                ls_str_xsetstr(&m_pathInfo, pURI + contextLen, uriLen - contextLen,
                               m_pPool);
            m_pRealPath = NULL;
            return 0;
        }
    }
    char *pBuf = HttpResourceManager::getGlobalBuf();
    int pathLen = translate(pURI, uriLen, m_pContext,
                            pBuf, GLOBAL_BUF_SIZE - 1);
    if (pathLen == -1)
    {
        LS_ERROR(getLogSession(),
                 "translate() failed, translation buffer is too small.");
        return SC_500;
    }
    char *pEnd = pBuf + pathLen;
    char *pBegin = pEnd - uriLen;
    if (m_pContext)
    {
        pBegin += m_pContext->getURILen();
        if (*(pBegin - 1) == '/')
            --pBegin;

        //Auto contexts include URI-derived directory components in their
        //locations.  Start at the configured ancestor so those components
        //cannot hide a symlink from the per-request check.
        const HttpContext *pCheckContext = m_pContext;
        while (pCheckContext->isAutoContext()
               && pCheckContext->getParent())
            pCheckContext = pCheckContext->getParent();
        if (pCheckContext != m_pContext)
        {
            int locationLen = pCheckContext->getLocationLen();
            if (locationLen <= pathLen
                && strncmp(pBuf, pCheckContext->getLocation(), locationLen) == 0)
                pBegin = pBuf + locationLen;
            else
                pBegin = pBuf;
        }
    }
    if (m_pUrlStaticFileData
        && m_pUrlStaticFileData->tmaccess == DateTime::s_curTime)
    {
        //Serve the cached entry; a real path left from before an internal
        //redirect names another file.
        m_pRealPath = NULL;
        m_fileStat = m_pUrlStaticFileData->st;
        return 0;
    }
    else if (m_pContext)
        return processPath(pURI, uriLen, pBuf, pBegin, pEnd, cacheable);
    return 0;
}


int HttpReq::processPath(const char *pURI, int uriLen, char *pBuf,
                         char *pBegin, char *pEnd,  int &cacheable)
{
    int ret;
    char *p;
    //find the first valid file or directory
    p = pEnd;
    do
    {
        while ((p > pBegin) && (*(p - 1) == '/'))
            --p;
        *p = 0;
        ret = fileStat(pBuf, &m_fileStat);
        if (ret == -1 && m_lastStatRes == EACCES)
        {

#ifdef LS_ENABLE_DEBUG
            LS_ERROR(getLogSession(),
#else
            LS_DBG_L(getLogSession(),
#endif
                        "File not accessible [%s].", pBuf);

            return SC_403;
        }

        if (p != pEnd)
            *p = '/';
        if (ret != -1)
        {
            if ((S_ISDIR(m_fileStat.st_mode)))
            {
                if (p == pEnd)
                    return redirectDir(pURI);
                else
                {
                    if (++p != pEnd)
                    {

                        if ((!m_pContext->isAppContext()) &&  (!isFavicon()))
                        {

#ifdef LS_ENABLE_DEBUG
                            LS_ERROR(getLogSession(),
#else
                            LS_DBG_L(getLogSession(),
#endif
                                    "File not found [%s].", pBuf);
                        }
                        return SC_404;
                    }
                }
            }
            break;
        }
        while ((--p > pBegin) && (*p != '/'))
            ;
    }
    while (p >= pBegin);
    if (ret == -1)
    {
        if ((!m_pContext->isAppContext()) && (!isFavicon()))
            LS_DBG_L(getLogSession(), "(stat)File not found [%s].", pBuf);
        return checkSuffixHandler(pURI, uriLen, cacheable);
    }
    //A FIFO handed to a script handler blocks the worker that opens it
    //until a writer appears; refuse anything but files and directories.
    if (!S_ISREG(m_fileStat.st_mode) && !S_ISDIR(m_fileStat.st_mode))
    {
        LS_DBG_L(getLogSession(), "Not a regular file [%s].", pBuf);
        return SC_403;
    }
    if (p != pEnd)
    {
        // set PATH_INFO and SCRIPT_NAME
        ls_str_xsetstr(&m_pathInfo, p, pEnd - p, m_pPool);
        int orgURILen = getOrgURILen();
        if (pEnd - p < orgURILen)
        {
            if (strncmp(getOrgURI() + orgURILen - (pEnd - p), p, pEnd - p) == 0)
                m_iScriptNameLen = uriLen - (pEnd - p);
        }
        *p = 0;
    }
    else
        cacheable = 1;
    // if it is a directory then try to append index file
    if (S_ISDIR(m_fileStat.st_mode))
    {
        if (p != pEnd)
            return checkSuffixHandler(pURI, uriLen, cacheable);
        //NOTE: why need to check this?
        //if (m_pHttpHandler->getType() != HandlerType::HT_NULL )
        //    return SC_404;
        int l = pBuf + GLOBAL_BUF_SIZE - p;
        const StringList *pIndexList = m_pContext->getIndexFileList();
        if (pIndexList)
        {
            StringList::const_iterator iter;
            StringList::const_iterator iterEnd = pIndexList->end();
            for (iter = pIndexList->begin();
                 iter < iterEnd; ++iter)
            {
                int n = (*iter)->len() + 1;
                if (n > l)
                    continue;
                memcpy(p, (*iter)->c_str(), n);
                //Skip index entries that are not regular files (FIFO, ...).
                if (ls_fio_stat(pBuf, &m_fileStat) != -1
                    && S_ISREG(m_fileStat.st_mode))
                {
                    p += n - 1;
                    l = 0;
                    appendIndexToUri((*iter)->c_str(), n - 1);
                    break;
                }
            }
        }
        cacheable = 0;
        if (l)
        {
            *p = 0;
            if (m_pContext->isAutoIndexOn())
            {
                ret = checkSymLink(pBuf, p - pBuf, pBegin);
                if (ret)
                    return ret;
                //Index probes may have overwritten m_fileStat, including on
                //failure. Re-stat the directory before checking its owner.
                if (fileStat(pBuf, &m_fileStat) == -1)
                    return SC_403;
                ret = checkStrictOwnership(pBuf, m_fileStat.st_uid);
                if (ret)
                    return ret;
                int pathLen = p - pBuf;
                if (m_sRealPathStore.setStr(pBuf, pathLen) != pathLen)
                    return SC_500;
                m_pRealPath = &m_sRealPathStore;
                m_pUrlStaticFileData = NULL;
                m_pHttpHandler = HandlerFactory::getInstance(
                                        HandlerType::HT_STATIC, NULL);
                if (!m_pHttpHandler)
                    return SC_500;
                orContextState(NATIVE_AUTOINDEX);
                return 0;
            }
            if (!m_pContext->isAppContext())
                LS_DBG_L(getLogSession(), "Index file is not available in [%s].",
                         pBuf);
            return SC_404; //can't find a index file
        }
    }
    *p = 0;
    {
        ret = checkSymLink(pBuf, p - pBuf, pBegin);
        if (ret)
            return ret;

        int forcedType = 0;
        if (m_pContext->shouldMatchFiles())
            forcedType = filesMatch(p);
        if ((!forcedType) &&
            (m_pHttpHandler->getType() == HandlerType::HT_NULL))
        {
            //m_pMimeType = NULL;
            ret = processSuffix(pBuf, p, cacheable);
            if (ret)
                return ret;
        }

    }
    m_sRealPathStore.setStr(pBuf, p - pBuf);

    if (m_pUrlStaticFileData)
    {
        if (m_pVHost->checkFileChanged(m_pUrlStaticFileData, m_fileStat) == 0)
        {
            m_pUrlStaticFileData->tmaccess = DateTime::s_curTime;
            m_pUrlStaticFileData->st = m_fileStat;
            m_pRealPath = NULL;
            return 0;
        }
        else
            m_pUrlStaticFileData = NULL;
    }

    if (m_pHttpHandler->getType() == HandlerType::HT_NULL
        || m_pHttpHandler->getType() == HandlerType::HT_SSI)
    {
        ret = openStaticFileFd(pBuf, p - pBuf, pBegin);
        if (ret)
            return ret;
    }

    m_pRealPath = &m_sRealPathStore;
    return checkStrictOwnership(m_sRealPathStore.c_str(), m_fileStat.st_uid);
}


int HttpReq::openStaticFileFd(const char *pPath, int pathLen,
                              const char *pBegin)
{
    int fd = -1;
#ifdef __linux__
    HttpServerConfig &conf = HttpServerConfig::getInstance();
    DeniedDir *denied = conf.checkDeniedSymLink() ? conf.getDeniedDir() : NULL;
    bool verifyPath = denied && !denied->empty();
    bool neverFollow = m_pVHost->followSymLink() == LS_NEVER_FOLLOW;
    if (m_pVHost->restrained() || neverFollow)
    {
        while (pBegin > pPath && *pBegin != '/')
            --pBegin;
        int baseLen = pBegin - pPath + 1;
        char basePath[PATH_MAX];
        if (baseLen <= 0 || baseLen >= (int)sizeof(basePath) || baseLen > pathLen)
            return SC_500;
        memcpy(basePath, pPath, baseLen);
        basePath[baseLen] = 0;
        int baseFd = ::open(basePath, O_PATH | O_DIRECTORY | O_CLOEXEC);
        if (baseFd == -1)
            return staticFileOpenError(errno);

        if (neverFollow)
            fd = openWithoutLinks(baseFd, pBegin + 1, O_RDONLY | O_NONBLOCK | O_NOCTTY);
        else
            fd = openWithResolve(baseFd, pBegin + 1, O_RDONLY | O_CLOEXEC | O_NONBLOCK,
                                 LS_RESOLVE_BENEATH | LS_RESOLVE_NO_MAGICLINKS);
        int err = errno;
        close(baseFd);
        if (fd == -1 && err == EXDEV && !neverFollow && !verifyPath)
        {
            fd = openBeneathVhRoot(pPath, pathLen, pBegin, m_pVHost->getVhRoot());
            err = errno;
        }
        if (fd == -1)
        {
            if (!neverFollow && (err == EXDEV || err == ENOSYS || err == EINVAL))
                verifyPath = true;
            else
                return staticFileOpenError(err);
        }
    }
    else if (verifyPath)
    {
        fd = openDirectStaticFile(pPath);
        if (fd != -1)
        {
            if (denied->isDenied(pPath))
            {
                close(fd);
                return SC_403;
            }
            verifyPath = false;
        }
    }
    bool mappedBeneathRoot = fd != -1;
#endif
    if (fd == -1)
        fd = ::open(pPath, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOCTTY);
    if (fd == -1)
        return staticFileOpenError(errno);

    struct stat st;
    if (fstat(fd, &st) == -1)
    {
        int err = errno;
        close(fd);
        return staticFileOpenError(err);
    }
    if (!S_ISREG(st.st_mode))
    {
        close(fd);
        return SC_403;
    }
#ifdef __linux__
    if (verifyPath)
    {
        int checked = openCheckedStaticFile(pPath, m_pVHost, m_pContext,
                                            denied, mappedBeneathRoot);
        struct stat checkedStat;
        int err = 0;
        if (checked == -1 || fstat(checked, &checkedStat) == -1)
            err = errno;
        else if (checkedStat.st_dev != st.st_dev || checkedStat.st_ino != st.st_ino)
            err = EACCES;
        close(fd);
        if (err)
        {
            if (checked != -1)
                close(checked);
            return staticFileOpenError(err);
        }
        fd = checked;
        st = checkedStat;
    }
#endif
    if (m_fdReqFile != -1)
        close(m_fdReqFile);
    m_fdReqFile = fd;
    m_fileStat = st;
    return 0;
}


int HttpReq::checkStrictOwnership(const char *path, uid_t st_uid)
{
    if (!m_pVHost->isStrictOwner())
        return 0;
    if (m_pContext->getURILen() == 1
        || strncmp(m_pContext->getLocation(),
                   m_pVHost->getDocRoot()->c_str(),
                   m_pVHost->getDocRoot()->len()) == 0)
    {
        uid_t uid = m_pVHost->getOwnerUid();
        if (st_uid != uid && st_uid != m_pVHost->getUid()
            && st_uid != ServerProcessConfig::getInstance().getUid()
            && st_uid != 0)
        {
            LS_INFO(getLogSession(),
                    "owner of file does not match owner of vhost, path [%s], access denied.",
                    path);
            return SC_403;
        }
    }
    return 0;
}


int HttpReq::filesMatch(const char *pEnd)
{
    int len;
    const char *p = pEnd;

    while (*(p - 1) != '/')
        --p;
    len = pEnd - p;
    if (len)
    {
        assert(!m_pFMContext);
        m_pFMContext = m_pContext->matchFilesContext(p, len);
        if (m_pFMContext)
            m_iContextState &= ~CONTEXT_AUTH_CHECKED;
        if ((m_pFMContext) && (m_pFMContext->getConfigBits()& BIT_FORCE_TYPE))
        {
            if (m_pFMContext->getForceType())
            {
                m_pMimeType = m_pFMContext->getForceType();
                m_pHttpHandler = m_pMimeType->getHandler();
                return 1;
            }
        }
    }
    return 0;
}


int HttpReq::checkSymLink(const char *pPath, int pathLen,
                          const char *pBegin)
{
    if (pathLen < 0 || pathLen >= MAX_BUF_SIZE)
        return SC_500;

    int follow = m_pVHost->followSymLink();
    int restrained = m_pVHost->restrained();
    int hasLink = 0;
    HttpServerConfig &httpServConf = HttpServerConfig::getInstance();
    if ((follow == LS_ALWAYS_FOLLOW) && !restrained &&
        (httpServConf.checkDeniedSymLink() == 0))
        return 0;
    //--pBegin;
    while (*pBegin != '/' && pBegin > pPath)
        --pBegin;
    char achTmp[MAX_BUF_SIZE];
    char *pEnd;
    memmove(achTmp, pPath, pathLen);
    pEnd = &achTmp[ pathLen ];
    *pEnd = 0;
    //int rpathLen = GPath::checkSymLinks( pBuf, p, pBuf + MAX_BUF_SIZE,
    //                pBegin, follow, &hasLink );
    int rpathLen = GPath::checkSymLinks(achTmp, pEnd,
                                        &achTmp[MAX_BUF_SIZE - 1],
                                        &achTmp[pBegin - pPath], follow, &hasLink);
    if (rpathLen > 0)
    {
        if (httpServConf.checkDeniedSymLink())
        {
            if (httpServConf.getDeniedDir()->isDenied(achTmp))
            {
                LS_INFO(getLogSession(), "checkSymLinks() pBuf:%p, pBegin: %p, "
                        "target: %s, return: %d, hasLink: %d, errno: %d",
                        pPath, pBegin, achTmp, rpathLen, hasLink, errno);
                LS_INFO(getLogSession(),
                        "Path [%s] is in access denied list, access denied.",
                        achTmp);
                return SC_403;
            }
        }
        //p = pBuf + rpathLen;
    }
    else
    {
        LS_INFO(getLogSession(),
                "Found symbolic link, or owner of symbolic link and link "
                "target does not match for path [%s], access denied. ret=%d, errno=%d",
                pPath, rpathLen, errno);
        return SC_403;
    }
    if (hasLink && restrained)
    {
        if (!isPathWithinTrustedRoot(achTmp, rpathLen,
                                     m_pVHost, m_pContext))
        {
            LS_INFO(getLogSession(),
                    "Path [%s] is beyond restrained VHOST root [%s]",
                    achTmp, m_pVHost->getVhRoot()->c_str());

            return SC_403;
        }
    }
    LS_DBG_H(getLogSession(),
             "Check Symbolic link for [%s] is successful, access to target "
             "[%s] is granted", pPath, achTmp);
    return 0;
}


int HttpReq::checkPathInfo(const char *pURI, int iURILen, int &pathLen,
                           short &scriptLen, short &pathInfoLen,
                           const HttpContext *pContext)
{
    if (!pContext)
    {
        pContext = m_pVHost->bestMatch(pURI, iURILen);
        if (!pContext)
            pContext = &m_pVHost->getRootContext();
    }
    int contextLen = pContext->getURILen();
    char *pBuf = HttpResourceManager::getGlobalBuf();
    if (pContext->getHandlerType() >= HandlerType::HT_FASTCGI)
    {
        scriptLen = contextLen;
        if (*(pContext->getURI() + contextLen - 1) == '/')
            --contextLen;
        if (contextLen < iURILen)
            pathInfoLen = iURILen - contextLen;
        memccpy(pBuf, getDocRoot()->c_str(), 0, GLOBAL_BUF_SIZE - 1);
        pathLen = getDocRoot()->len();
        memccpy(pBuf + pathLen, pURI, 0, GLOBAL_BUF_SIZE - pathLen);
        pathLen += contextLen;
        return 0;
    }
    if (m_iMatchedLen > 0)
        pathLen = m_iMatchedLen;
    else
        pathLen = translate(pURI, iURILen, pContext,
                            pBuf, GLOBAL_BUF_SIZE - 1);
    if (pathLen == -1)
        return LS_FAIL;
    char *pEnd = pBuf + pathLen;
    char *pBegin = pEnd - iURILen;
    if (*pURI == '/')
        pBegin += pContext->getURILen() - 1;
    //find the first valid file or directory
    char *p = NULL;
    char *p1 = pEnd;
    char *pTest;
    int ret;

    do
    {
        pTest = p1;
        while ((pTest > pBegin) && (*(pTest - 1) == '/'))
            --pTest;
        *pTest = 0;
        ret = fileStat(pBuf, &m_fileStat);

        if (pTest != pEnd)
            *pTest = '/';
        if (ret != -1)
        {
            if (S_ISREG(m_fileStat.st_mode))
                p = pTest;
            break;
        }
        p1 = p = pTest;
        while ((--p1 > pBegin) && (*p1 != '/'))
            ;
    }
    while (p1 > pBegin);
    if (!p)
        p = pTest;
    // set PATH_INFO and SCRIPT_NAME
    pathInfoLen = (pEnd - p);
    int orgURILen = getOrgURILen();
    if (pathInfoLen < orgURILen)
    {
        if (strncmp(getOrgURI() + orgURILen - pathInfoLen, p, pathInfoLen) == 0)
            scriptLen = getURILen() - pathInfoLen;
    }
    pathLen = p - pBuf;
    return 0;
}


void HttpReq::fixRailsPathInfo()
{
    m_iScriptNameLen = m_pContext->getParent()->getURILen() - 1;

    int orgURILen = getOrgURILen();
    int pathInfoOff = m_iScriptNameLen;
    if (pathInfoOff > orgURILen)
        pathInfoOff = orgURILen;
    ls_str_set(&m_pathInfo, (char *)getOrgURI() + pathInfoOff,
               orgURILen - pathInfoOff);
}


int HttpReq::addWWWAuthHeader(HttpRespHeaders &buf) const
{
    if (m_pHTAuth)
        return m_pHTAuth->addWWWAuthHeader(buf);
    else
        return 0;
}


//NOTICE: Returns length set, currently return value isn't used, so may switch to new string if needed.
int HttpReq::setLocation(const char *pLoc, int len)
{
    assert(pLoc);
    int ret = ls_str_xsetstr(&m_location, pLoc, len, m_pPool);
    if (m_location.ptr != NULL)
        sanitizeHeaderValue(m_location.ptr, m_location.len);
    return ret;
}


int  HttpReq::appendRedirHdr(const char *pDisp, int len)
{
    if (len < 0)
        return LS_FAIL;
    ls_str_xappend(&m_redirHdrs, pDisp, len, m_pPool);
    ls_str_xappend(&m_redirHdrs, "\r\n", 2, m_pPool);
    return len + 2;
}


void HttpReq::updateBodyType(const char *pHeader, int len)
{
    if (len >= 33 && strncasecmp(pHeader,
                    "application/x-www-form-urlencoded", 33) == 0)
        m_iBodyType = REQ_BODY_FORM;
    else if (len >= 19 && strncasecmp(pHeader, "multipart/form-data", 19) == 0)
    {
        m_iBodyType = REQ_BODY_MULTIPART;
        if (MultipartBodyGuard::getBlockEnabled())
            m_multipartBodyGuard.init(
                pHeader, len,
                MultipartBodyGuard::getScanLimit());
    }
}


#define HTTP_PAGE_SIZE 4096
int HttpReq::prepareReqBodyBuf()
{
//     if ((m_lEntityLength != CHUNKED) &&
//         (m_lEntityLength <= m_headerBuf.capacity() - m_iReqHeaderBufFinished))
//     {
//         m_pReqBodyBuf = new VMemBuf();
//         if (!m_pReqBodyBuf)
//             return SC_500;
//         BlockBuf *pBlock = new BlockBuf(m_headerBuf.begin() +
//                                         m_iReqHeaderBufFinished, m_lEntityLength);
//         if (!pBlock)
//             return SC_500;
//         m_pReqBodyBuf->set(pBlock);
//     }
//     else
    {
        m_pReqBodyBuf = HttpResourceManager::getInstance().getVMemBuf();
        if (!m_pReqBodyBuf || m_pReqBodyBuf->reinit(m_lEntityLength))
        {
            LS_ERROR(getLogSession(),
                     "Failed to obtain or reinitialize VMemBuf.");
            return SC_500;
        }
    }
    return 0;
}


void HttpReq::replaceBodyBuf(VMemBuf *pBuf)
{
    VMemBuf *pOld = getBodyBuf();
    setContentLength(pBuf->getCurWOffset());
    m_pReqBodyBuf = pBuf;
    if (pOld)
    {
        if (pOld->isMmaped())
            HttpResourceManager::getInstance().recycle(pOld);
        else
            delete pOld;
    }
}


void HttpReq::processReqBodyInReqHeaderBuf()
{
    int already = m_iReqHeaderBufRead - m_iReqHeaderBufFinished;
    if (!already)
        return;
    if (already > m_lEntityLength)
        already = m_lEntityLength;
    size_t size;
    if (m_lEntityLength > m_headerBuf.capacity() - m_iReqHeaderBufFinished)
    {
        char *pBuf = getBodyBuf()->getWriteBuffer(size);
        assert(pBuf);
        assert((int)size >= already);
        memmove(pBuf, m_headerBuf.begin() + m_iReqHeaderBufFinished, already);
    }
    getBodyBuf()->writeUsed(already);
    m_lEntityFinished = already;
    m_iReqHeaderBufFinished += already;
}


void HttpReq::tranEncodeToContentLen()
{
    int off = m_commonHeaderOffset[HttpHeader::H_TRANSFER_ENCODING];
    if (!off)
        return;
    dropReqHeader(HttpHeader::H_CONTENT_LENGTH);
    int oldLen = 8;
    char *pBegin = m_headerBuf.begin() + off - 1;
    while (*pBegin != ':')
    {
        ++oldLen;
        --pBegin;
    }
    if ((pBegin[-1] | 0x20) != 'g')
        return;
    pBegin -= 17;
    oldLen += 17;

    char achLength[64];
    int n = snprintf(achLength, sizeof(achLength), "Content-length: %lld",
                     (long long)m_lEntityFinished);
    if (n < 0)
        return;

    m_lEntityLength = m_lEntityFinished;
    if (n <= oldLen)
    {
        memmove(pBegin, achLength, n);
        memset(pBegin + n, ' ', oldLen - n);
        m_commonHeaderOffset[HttpHeader::H_CONTENT_LENGTH] =
            pBegin + 16 - m_headerBuf.begin();
        m_commonHeaderLen[ HttpHeader::H_CONTENT_LENGTH] = n - 16;
        m_commonHeaderOffset[HttpHeader::H_TRANSFER_ENCODING] = 0;
    }
    else
    {
        dropReqHeader(HttpHeader::H_TRANSFER_ENCODING);
        addContentLenHeader((size_t)m_lEntityFinished);
    }
}


const AutoStr2 *HttpReq::getDocRoot() const
{
    return m_pVHost->getDocRoot();
}


const ExpiresCtrl *HttpReq::shouldAddExpires()
{
    const ExpiresCtrl *p;
    if (m_pContext)
        p = &m_pContext->getExpires();
    else if (m_pVHost)
        p = &m_pVHost->getExpires();
    else
        p = HttpMime::getMime()->getDefault()->getExpires();
    if (p->isEnabled())
    {
        if (m_pMimeType && m_pMimeType->getExpires()->getBase())
            p = m_pMimeType->getExpires();
        else if (!p->getBase())
            p = NULL;
    }
    else
        p = NULL;
    return p;
}


int HttpReq::checkHotlink(const HotlinkCtrl *pHLC, const char *pSuffix)
{
    if ((!pHLC) ||
        (pHLC->getSuffixList()->find(pSuffix) == NULL))
        return 0;
    int ret = 0;
    const char *pRef = getHeader(HttpHeader::H_REFERER);
    const char *pRefEnd = pRef + getHeaderLen(HttpHeader::H_REFERER);
    const char *pRefHost = NULL;
    const char *pRefHostEnd;
    if (pRefEnd - pRef >= 7)
    {
        const char *p = (const char *)memchr(pRef + 4, ':', 2);
        if (p && pRefEnd - p >= 3 && p[1] == '/' && p[2] == '/')
            pRefHost = p + 3;
    }
    if (!pRefHost)
    {
        if (!pHLC->allowDirectAccess())
        {
            LS_INFO(getLogSession(),
                    "[HOTLINK] Direct access detected, access denied.");
            ret = SC_403;
        }
    }
    else
    {
        pRefHostEnd = pRefHost;
        while (pRefHostEnd < pRefEnd && *pRefHostEnd != '/'
               && *pRefHostEnd != ':')
            ++pRefHostEnd;
        int len = pRefHostEnd - pRefHost;
        if (pHLC->onlySelf())
        {
            const char *pHost = getHeader(HttpHeader::H_HOST);
            int hostLen = getHeaderLen(HttpHeader::H_HOST);
            if (len != hostLen || strncasecmp(pHost, pRefHost, hostLen) != 0)
            {
                LS_INFO(getLogSession(), "[HOTLINK] Reference from other "
                        "website, access denied, referrer: [%.*s]",
                        len, pRefHost);
                ret = SC_403;
            }
        }
        else
        {
            if (!pHLC->allowed(pRefHost, len))
            {
                LS_INFO(getLogSession(), "[HOTLINK] Disallowed referrer,"
                        " access denied, referrer: [%.*s]", len, pRefHost);
                ret = SC_403;
            }
        }
    }
    if (ret)
    {
        const char *pRedirect = pHLC->getRedirect();
        if (pRedirect)
        {
            if (strcmp(pRedirect, getURI()) == 0)     //redirect to the same url
                return 0;
            setLocation(pRedirect, pHLC->getRedirectLen());
            return SC_302;
        }
    }
    return ret;
}


void HttpReq::dumpHeader()
{
    const char *pBegin = getOrgReqLine();
    char *pEnd = (char *)pBegin + getOrgReqLineLen();
    if (m_iHeaderStatus == HEADER_REQUEST_LINE)
        return;
    if (pEnd >= m_headerBuf.begin() + m_iReqHeaderBufFinished)
    {
        pEnd = m_headerBuf.begin() + m_iReqHeaderBufFinished;
        if (pEnd >= m_headerBuf.begin() + m_headerBuf.capacity())
            pEnd = m_headerBuf.begin() + m_headerBuf.capacity() - 1;
    }
    if (pEnd < pBegin)
        pEnd = (char *)pBegin;
    *pEnd = 0;
    LS_INFO(getLogSession(), "Content len: %lld, request line: '%s'",
            (long long)m_lEntityLength, pBegin);
    if (m_iRedirects > 0)
    {
        LS_INFO(getLogSession(), "Redirect: #%d, URL: %s",
                m_iRedirects, getURI());
    }
}


int HttpReq::getUGidChroot(uid_t *pUid, gid_t *pGid,
                           const AutoStr2 **pChroot)
{
    ServerProcessConfig &procConfig = ServerProcessConfig::getInstance();
    bool sbitSet = m_fileStat.st_mode & (S_ISUID | S_ISGID);
    if (sbitSet)
    {
        if (!m_pContext || !m_pContext->allowSetUID())
        {
            LS_INFO(getLogSession(), "Context [%s] set UID/GID mode is "
                    "not allowed, access denied.",
                    m_pContext ? m_pContext->getURI() : "NULL");
            return SC_403;
        }
    }

    if (m_pVHost && !m_pContext)
        m_pContext = &m_pVHost->getRootContext();
    char chMode = UID_FILE;
    if (m_pContext && !sbitSet)
        chMode = m_pContext->getSetUidMode();
    switch (chMode)
    {
    case UID_FILE:
        *pUid = m_fileStat.st_uid;
        *pGid = m_fileStat.st_gid;
        break;
    case UID_DOCROOT:
        if (m_pVHost)
        {
            *pUid = m_pVHost->getUid();
            *pGid = m_pVHost->getGid();
            break;
        }
        //fall through
    case UID_SERVER:
    default:
        *pUid = procConfig.getUid();
        *pGid = procConfig.getGid();
    }
    if (procConfig.isDedicatedWorkerUid(*pUid))
    {
        LS_INFO(getLogSession(), "CGI cannot run as the dedicated worker UID %u.",
                (unsigned)*pUid);
        return SC_403;
    }
    if (procConfig.getForceGid())
        *pGid = procConfig.getForceGid();
    if ((*pUid < procConfig.getUidMin()) ||
        (*pGid < procConfig.getGidMin()))
    {
        LS_INFO(getLogSession(), "CGI's UID or GID is smaller "
                "than the minimum UID, GID configured, access denied.");
        return SC_403;
    }
    *pChroot = NULL;
    if (m_pVHost)
    {
        if (!m_pContext)
            m_pContext = &m_pVHost->getRootContext();
        chMode = m_pContext->getChrootMode();
        switch (chMode)
        {
        case CHROOT_VHROOT:
            *pChroot = m_pVHost->getVhRoot();
            break;
        case CHROOT_PATH:
            *pChroot = m_pVHost->getChroot();
            if (!(*pChroot)->c_str())
                *pChroot = NULL;
        }
    }
    if (!*pChroot)
        *pChroot = procConfig.getChroot();
    return 0;

}


const AutoStr2 *HttpReq::getDefaultCharset() const
{
    if (m_pContext)
        return m_pContext->getDefaultCharset();
    return NULL;
}


const char *HttpReq::findEnvAlias(const char *pKey, int keyLen,
                                  int &aliasKeyLen) const
{
    int count = sizeof(envAlias) / sizeof(envAlias_t);
    for (int i = 0; i < count; ++i)
    {
        if (envAlias[i].orgNameLen == keyLen &&
            strncasecmp(envAlias[i].orgName, pKey, keyLen) == 0)
        {
            aliasKeyLen = envAlias[i].inuseNameLen;
            return envAlias[i].inuseName;
        }
    }

    //can't find alias, use the org one
    aliasKeyLen = keyLen;
    return pKey;
}


ls_strpair_t *HttpReq::addEnv(const char *pOrgKey, int orgKeyLen,
                              const char *pValue, int valLen)
{
    int keyLen = 0;
    const char *pKey = findEnvAlias(pOrgKey, orgKeyLen, keyLen);
    ls_strpair_t *sp;

    if (m_pEnv == NULL)
        m_pEnv = RadixNode::newNode(m_pPool, NULL, NULL);

    if ((sp = (ls_strpair_t *)m_pEnv->find(pKey, keyLen)) == NULL)
    {
        sp = (ls_strpair_t *)ls_xpool_alloc(m_pPool, sizeof(ls_strpair_t));
        ls_str_x(&sp->key, pKey, keyLen, m_pPool);
        ls_str_x(&sp->val, pValue, valLen, m_pPool);
        if (m_pEnv->insert(m_pPool, ls_str_cstr(&sp->key),
                           ls_str_len(&sp->key), sp) == NULL)
            return NULL;

        ++m_iEnvCount;
    }
    else if (strncasecmp(ls_str_cstr(&sp->val), pValue, valLen) != 0)
        ls_str_xsetstr(&sp->val, pValue, valLen, m_pPool);

    return sp;
}


const char *HttpReq::getEnv(const char *pOrgKey, int orgKeyLen,
                            int &valLen) const
{
    int keyLen = 0;
    const char *pKey = findEnvAlias(pOrgKey, orgKeyLen, keyLen);
    ls_strpair_t *sp;

    if ((m_pEnv != NULL)
        && ((sp = (ls_strpair_t *)m_pEnv->find(pKey, keyLen)) != NULL))
    {
        valLen = ls_str_len(&sp->val);
        return ls_str_cstr(&sp->val);
    }
    return NULL;
}


const RadixNode *HttpReq::getEnvNode() const
{
    return m_pEnv;
}


int HttpReq::getEnvCount()
{
    return m_iEnvCount;
}


void HttpReq::unsetEnv(const char *pKey, int keyLen)
{
    ls_strpair_t *sp;

    if (m_pEnv != NULL)
    {
        sp = (ls_strpair_t *)m_pEnv->erase(pKey, keyLen);
        if (sp == NULL)
            return;
        ls_str_xd(&sp->key, m_pPool);
        ls_str_xd(&sp->val, m_pPool);
        ls_xpool_free(m_pPool, sp);
        --m_iEnvCount;
    }
}


const char *HttpReq::getUnknownHeaderByIndex(int idx, int &keyLen,
        const char *&pValue, int &valLen) const
{
    key_value_pair *pIdx = getUnknHeaderPair(idx);
    if (pIdx)
    {
        pValue = m_headerBuf.getp(pIdx->valOff);
        valLen = pIdx->valLen;
        keyLen = pIdx->keyLen;
        return m_headerBuf.getp(pIdx->keyOff);
    }
    return NULL;
}


const char *HttpReq::getCfRealIpHeader(char *name, int &len)
{
    key_value_pair *pIdx = getUnknHeaderPair(m_iCfRealIpHeader - 1);
    if (pIdx)
    {
        assert(pIdx->keyLen < 20);
        memcpy(name, m_headerBuf.getp(pIdx->keyOff), pIdx->keyLen);
        name[pIdx->keyLen] = 0;
        len = pIdx->valLen;
        len = pIdx->valLen;
        return m_headerBuf.getp(pIdx->valOff);
    }
    return NULL;
}


char HttpReq::getRewriteLogLevel() const
{
    if (LS_LOG_ENABLED(log4cxx::Level::DBG_HIGH))
        return 9;
    else
        return m_pVHost->getRewriteLogLevel();
}


void HttpReq::appendHeaderIndexes(IOVec *pIOV, int cntUnknown)
{
    pIOV->append(&m_commonHeaderLen,
                 (char *)&m_headerIdxOff - (char *)&m_commonHeaderLen);
    if (cntUnknown > 0)
    {
        key_value_pair *pIdx = getUnknHeaderPair(0);
        pIOV->append(pIdx, sizeof(key_value_pair) * cntUnknown);
    }
}


char HttpReq::isGeoIpOn() const
{
    return (m_pContext) ? m_pContext->isGeoIpOn() : 0;
}


uint32_t HttpReq::isIpToLocOn() const
{
    return (m_pContext) ? m_pContext->isIpToLocOn() : 0;
}


bool HttpReq::isGoodBot() const
{
    switch (m_iUserAgentType)
    {
    case UA_GOOGLEBOT_CONFIRMED: case UA_BENCHMARK_TOOL:
    case UA_LITEMAGE_CRAWLER: case UA_LITEMAGE_RUNNER:
    case UA_LSCACHE_WALKER: case UA_LSCACHE_RUNNER:
    case UA_CURL: case UA_WGET:
        return true;
    default:
        break;
    }
    return false;
}


bool HttpReq::isUnlimitedBot() const
{
    switch (m_iUserAgentType)
    {
    case UA_GOOGLEBOT_CONFIRMED:
    case UA_LITEMAGE_CRAWLER: case UA_LITEMAGE_RUNNER:
    case UA_LSCACHE_WALKER: case UA_LSCACHE_RUNNER:
        return true;
    default:
        break;
    }
    return false;
}


const char *HttpReq::encodeReqLine(int &len)
{
    const char *pURI = getURI();
    int uriLen = getURILen();
    int qsLen = getQueryStringLen();
    int methodLen = HttpMethod::getLen(m_method);
    //"METHOD " + escaped path + "?" + escaped query
    long long required = (long long)methodLen + 2
                         + ((long long)uriLen + qsLen) * 3;
    if (uriLen < 0 || qsLen < 0
        || required > std::numeric_limits<int>::max() - 10)
    {
        len = LS_FAIL;
        return NULL;
    }
    char *p = (char *)ls_xpool_alloc(m_pPool, (int)required + 10);
    if (!p)
    {
        len = LS_FAIL;
        return NULL;
    }
    char *pStart = p;
    memmove(p, HttpMethod::get(m_method), methodLen);
    p += methodLen;
    *p++ = ' ';
    p = escape_req_path(p, pURI, uriLen, pURI == m_pEncodedURI);
    if (qsLen > 0)
    {
        *p++ = '?';
        p = escape_req_query(p, getQueryString(), qsLen);
    }
    len = p - pStart;
    return pStart;
}


const char *HttpReq::encodeProxyReqLine(int &len)
{
    if (getRedirects() > 0)
        return encodeReqLine(len);

    const char *pReqLine = getOrgReqLine();
    int prefixLen = HttpMethod::getLen(m_method) + 1;
    const char *pTarget = pReqLine + prefixLen;
    const char *pOriginTarget = getOrgReqURL();
    if (pTarget == pOriginTarget)
    {
        len = 0;
        return NULL;
    }

    int targetLen = getOrgReqURLLen();
    char *pEncoded = (char *)ls_xpool_alloc(m_pPool, prefixLen + targetLen);
    if (pEncoded == NULL)
    {
        len = LS_FAIL;
        return NULL;
    }
    memmove(pEncoded, pReqLine, prefixLen);
    memmove(pEncoded + prefixLen, pOriginTarget, targetLen);
    len = prefixLen + targetLen;
    return pEncoded;
}


int HttpReq::getDecodedOrgReqURI(char *&pValue)
{
    if (m_iRedirects > 0)
    {
        pValue = ls_str_buf(&(m_pUrls[0].key));
        return ls_str_len(&(m_pUrls[0].key));
    }
    else
    {
        pValue = ls_str_buf(&m_curUrl.key);
        return getURILen();
    }
}


SsiConfig *HttpReq::getSsiConfig()
{
    if (m_pContext)
        return m_pContext->getSsiConfig();
    return NULL;
}


uint32_t HttpReq::isXbitHackFull() const
{
    return (m_pContext) ? (m_pContext->isXbitHackFull() &&
                           (S_IXGRP & m_fileStat.st_mode)) : 0 ;
}


uint32_t HttpReq::isIncludesNoExec() const
{
    return (m_pContext) ? m_pContext->isIncludesNoExec() : 1 ;
}


// void HttpReq::backupPathInfo()
// {
//     getReq()->getSsi->savePathInfo(m_pathInfo, m_iRedirects);
// }
//
//
// void HttpReq::restorePathInfo()
// {
//     int oldRedirects = m_iRedirects;
//     m_pSsiRuntime->restorePathInfo(m_pathInfo, m_iRedirects);
//     if (m_iRedirects < oldRedirects)
//     {
//         m_curUrl.key = m_pUrls[m_iRedirects].key;
//         m_curUrl.val = m_pUrls[m_iRedirects].val;
//     }
// }


void HttpReq::stripRewriteBase(const HttpContext *pCtx,
                               const char *&pURL, int &iURLLen)
{
    if ((pCtx->getLocationLen() <= m_iMatchedLen) &&
        (strncmp(HttpResourceManager::getGlobalBuf(), pCtx->getLocation(),
                 pCtx->getLocationLen()) == 0))
    {
        pURL = HttpResourceManager::getGlobalBuf() + pCtx->getLocationLen();
        iURLLen = m_iMatchedLen - pCtx->getLocationLen();
    }
}


int HttpReq::fileStat(const char *pPath, struct stat *st)
{
    int ret = 0;
    if (!st || !pPath)
        return -1;
    if (strcmp(pPath, m_lastStatPath.c_str()) != 0)
    {
        m_lastStatPath.setStr(pPath);
        m_lastStatRes = ls_fio_stat(pPath, &m_lastStat);
        if (m_lastStatRes == -1)
        {
            m_lastStatRes = errno;
            return -1;
        }
    }
    if (!m_lastStatRes)
        memmove(st, &m_lastStat, sizeof(m_lastStat));
    else
    {
        errno = m_lastStatRes;
        ret = -1;
    }
    return ret;
}


int HttpReq::getETagFlags() const
{
    //int tagMod = 0;
    int etag;
    if (m_pContext)
        etag = m_pContext->getFileEtag();
    else if (m_pVHost)
        etag = m_pVHost->getRootContext().getFileEtag();
    else
    {
        etag = HttpServerConfig::getInstance()
               .getGlobalVHost()->getRootContext().getFileEtag();
    }
    //if (tagMod)
    //{
    //    int mask = (tagMod & ETAG_MOD_ALL) >> 3;
    //    etag = (etag & ~mask) | (tagMod & mask);
    //}
    return etag;
}


int HttpReq::checkScriptPermission()
{
    if (!m_pRealPath)
        return 1;
    if (m_fileStat.st_mode &
        HttpServerConfig::getInstance().getScriptForbiddenBits())
    {
        LS_INFO(getLogSession(),
                "[%s] file permission is restricted for script %s.",
                getVHost()->getName(), m_pRealPath->c_str());
        return 0;
    }
    return 1;
}


void HttpReq::eraseHeader(key_value_pair * pHeader)
{
    char *pKey = m_headerBuf.get_ptr(pHeader->keyOff);
    char *p = pKey;
    if (*(p - 1) == '\n')
    {
        --p;
        if (*(p - 1) == '\r')
            --p;
    }
    //Folding the field into the previous line would pad the request line
    //with spaces, so the first field becomes an empty "xx:" field instead.
    if (p <= m_headerBuf.get_ptr(m_reqLineOff + m_reqLineLen))
    {
        memset(pKey, 'x', pHeader->keyLen);
        p = m_headerBuf.get_ptr(pHeader->valOff);
    }
    memset(p, ' ', m_headerBuf.get_ptr(pHeader->valOff)
                   + pHeader->valLen - p);
}


int HttpReq::removeCookie(const char *pName, int nameLen)
{
    cookieval_t *pEntry = getCookie(pName, nameLen);
    if (pEntry)
    {
        orContextState(REBUILD_COOKIE_UPKHDR);
        if (m_cookies.getSize() == 1)
            m_commonHeaderOffset[ HttpHeader::H_COOKIE ] = 0;
        else
        {
            const char *p = m_headerBuf.getp(pEntry->keyOff);
            memset((char *)p, ' ', m_headerBuf.getp(pEntry->valOff)
                   + pEntry->valLen - p);
            pEntry->keyLen = pEntry->keyOff = 0;
        }
        return 1;
    }
    return 0;
}


cookieval_t *HttpReq::setCookie(const char *pName, int nameLen,
                                const char *pValue, int valLen)
{
    char *p;
    cookieval_t *pIdx = NULL;
    int is_delete = 0;
    int keyOff, valOff;
    if ((int)m_commonHeaderLen[ HttpHeader::H_COOKIE ] + valLen + nameLen + 1 >
        65535)
    {
        LS_DBG_L(getLogSession(),
                 "Cookie size [%hd] is too large, stop updating cookie from Set-Cookie.",
                 m_commonHeaderLen[ HttpHeader::H_COOKIE ]);
        return NULL;
    }
    if (!pValue || strncasecmp(pValue, "deleted", 7) == 0)
        is_delete = 1;
    pIdx = getCookie(pName, nameLen);
    if (pIdx)
    {
        if (valLen <= pIdx->valLen)
        {
            p = (char *)m_headerBuf.getp(pIdx->valOff);
            if ((valLen == pIdx->valLen) && pValue &&
                (memcmp(pValue, p, valLen) == 0))
            {
                LS_DBG_L(getLogSession(), "same value [%.*s=%.*s].",
                         nameLen, pName, valLen, pValue);
                return NULL;
            }
            clearContextState(CACHE_PRIVATE_KEY | CACHE_KEY);

            if (pValue)
                memmove(p, pValue, valLen);
            LS_DBG_L(getLogSession(), "replace cookie [%.*s] with new value [%.*s].",
                     nameLen, pName, valLen, pValue);
            pIdx->flag |= COOKIE_FLAG_RESP_UPDATE;
            int diff = pIdx->valLen - valLen;
            if (diff > 0)
            {
                if (pIdx->valLen + pIdx->valOff ==
                    m_commonHeaderOffset[ HttpHeader::H_COOKIE ] +
                    m_commonHeaderLen[ HttpHeader::H_COOKIE ])
                    m_commonHeaderLen[ HttpHeader::H_COOKIE ] -= diff;
                memset(p + valLen, ' ', diff);
                pIdx->valLen = valLen;
            }
            orContextState(REBUILD_COOKIE_UPKHDR);
            return pIdx;
        }
        p = m_headerBuf.getp(pIdx->keyOff);
        memset((char *)p, ' ', m_headerBuf.getp(pIdx->valOff) + pIdx->valLen
               - p);
    }
    orContextState(REBUILD_COOKIE_UPKHDR);
    if (is_delete)
        return NULL;

    if (m_cookies.getSize() == 0)
    {
        //create cookie: header
        m_headerBuf.append("Cookie: ", 8);
        m_commonHeaderOffset[ HttpHeader::H_COOKIE ] = m_headerBuf.size();
        m_commonHeaderLen[ HttpHeader::H_COOKIE ] = 0;
    }
    else if (m_headerBuf.size() > m_commonHeaderOffset[ HttpHeader::H_COOKIE ]
             + m_commonHeaderLen[ HttpHeader::H_COOKIE ] + 4)
    {
        copyCookieHeaderToBufEnd(m_commonHeaderOffset[ HttpHeader::H_COOKIE ],
                                 NULL, m_commonHeaderLen[ HttpHeader::H_COOKIE ]);
    }
    else
        m_headerBuf.resize(m_commonHeaderOffset[ HttpHeader::H_COOKIE ]
                           + m_commonHeaderLen[ HttpHeader::H_COOKIE ]);

    if (!pIdx)
    {
        pIdx = m_cookies.insertCookieIndex(m_pPool, &m_headerBuf, pName, nameLen);
        pIdx->flag = 0;
        m_cookies.cookieClassify(pIdx, pName, nameLen, pValue, valLen);
        LS_DBG_L(getLogSession(), "insert new cookie[%.*s].",
                 nameLen, pName);
    }

    if (m_commonHeaderLen[ HttpHeader::H_COOKIE ] > 0)
    {
        if (*(m_headerBuf.end() - 1) != ';')
        {
            m_headerBuf.append(";", 1);
            ++m_commonHeaderLen[ HttpHeader::H_COOKIE ];
        }
    }

    keyOff = m_headerBuf.size();
    valOff = keyOff + nameLen + 1;
    if (pValue == pName + nameLen + 1)
    {
        m_headerBuf.append(pName, nameLen + valLen + 1);
        *m_headerBuf.getp(valOff - 1) = '=';
    }
    else
    {
        m_headerBuf.append(pName, nameLen);
        m_headerBuf.append("=", 1);
        m_headerBuf.append(pValue, valLen);
    }
    LS_DBG_L(getLogSession(), "append cookie [%.*s] with new value [%.*s].",
             nameLen, pName, valLen, pValue);

    pIdx->keyOff = keyOff;
    pIdx->flag |= COOKIE_FLAG_RESP_UPDATE;
    pIdx->keyLen = nameLen;
    pIdx->valOff = valOff;
    pIdx->valLen = valLen;
    m_commonHeaderLen[ HttpHeader::H_COOKIE ] += nameLen + valLen + 1;

    m_headerBuf.append("\r\n\r\n", 4);

    clearContextState(CACHE_PRIVATE_KEY | CACHE_KEY);

    m_iReqHeaderBufFinished = m_iHttpHeaderEnd = m_headerBuf.size();

    return pIdx;

}


int HttpReq::processSetCookieHeader(const char *pValue, int valLen)
{
    const char *pEnd = pValue + valLen;
    const char *pCookieName, *pCookieValue;
    int cookieNameLen, cookieValueLen;
    if (getContextState(DUM_BENCHMARK_TOOL))
        return 0;
    while ((pValue < pEnd) && isspace(*pValue))
        ++pValue;
    pCookieName = pValue;
    pValue = pCookieValue = (const char *)memchr(pValue, '=', pEnd - pValue);
    if (!pCookieValue)
        return -1;
    while (pValue > pCookieName && isspace(pValue[-1]))
        --pValue;
    cookieNameLen = pValue - pCookieName;
    if (cookieNameLen <= 0)
        return -1;

    ++pCookieValue;
    pValue = (const char *)memchr(pCookieValue, ';', pEnd - pCookieValue);
    if (!pValue)
        pValue = pEnd;
    while (pValue > pCookieValue && isspace(pValue[-1]))
        --pValue;
    while (pValue > pCookieValue && isspace(*pCookieValue))
        ++pCookieValue;
    cookieValueLen = pValue - pCookieValue;
    return (setCookie(pCookieName, cookieNameLen, pCookieValue,
                      cookieValueLen) != NULL);
}


cookieval_t *HttpReq::getCookie(const char *pName, int nameLen)
{
    int i;
    parseCookies();

    for (i = 0; i < m_cookies.getSize(); ++i)
    {
        cookieval_t *pEntry = m_cookies.getObj(i);
        if (pEntry->keyLen == nameLen)
        {
            char *p = (char *)m_headerBuf.getp(pEntry->keyOff);
            if (strncasecmp(pName, p, nameLen) == 0)
                return pEntry;
        }
    }
    return NULL;
}


int HttpReq::parseCookies()
{
    const char *cookies;
    if (m_iContextState & COOKIE_PARSED)
        return 0;
    m_iContextState |= COOKIE_PARSED;

    if (isHeaderSet(HttpHeader::H_COOKIE))
    {
        cookies = getHeader(HttpHeader::H_COOKIE);
        return parseCookies(cookies, cookies + getHeaderLen(HttpHeader::H_COOKIE));
    }
    return 0;
}


int HttpReq::parseCookies(const char *cookies, const char *end)
{
    const char *pValEnd;

    if (!*cookies || end <= cookies)
        return 0;
    for (; cookies < end; cookies = pValEnd + 1)
    {
        pValEnd = (const char *)memchr(cookies, ';', end - cookies);
        if (!pValEnd)
            pValEnd = end;
        if (parseOneCookie(cookies, pValEnd) == LS_FAIL)
            return LS_FAIL;
    }
    return 0;
}


int HttpReq::parseOneCookie(const char *cookie, const char *val_end)
{
    const char *pVal;
    const char *pNameEnd;
    while (cookie < val_end && isspace(*cookie))
        ++cookie;
    if (val_end <= cookie)
        return LS_OK;
    pVal = (const char *)memchr(cookie, '=', val_end - cookie);
    if (!pVal)
        return LS_OK;
    pNameEnd = pVal++;
    while (pVal < val_end && isspace(*pVal))
        ++pVal;
    int nameOff = cookie - m_headerBuf.begin();
    int valOff = pVal - m_headerBuf.begin();
    while (val_end > pVal && isspace(val_end[-1]))
        --val_end;

    cookieval_t *pCookieEntry = m_cookies.insertCookieIndex(m_pPool,
                                    &m_headerBuf, cookie, pNameEnd - cookie);
    if (!pCookieEntry)
        return LS_FAIL;

    pCookieEntry->keyOff    = nameOff;
    pCookieEntry->flag      = 0;
    pCookieEntry->keyLen    = pNameEnd - cookie;
    pCookieEntry->valOff    = valOff;
    pCookieEntry->valLen    = val_end - pVal;
    if (m_cookies.cookieClassify(pCookieEntry, cookie, pCookieEntry->keyLen,
                                    pVal, pCookieEntry->valLen))
    {
        LS_DBG_L(getLogSession(), "Session ID cookie[%.*s=%.*s].",
                    (int)pCookieEntry->keyLen, cookie,
                    (int)pCookieEntry->valLen, pVal);
    }
    return LS_OK;
}


cookieval_t *CookieList::insertCookieIndex(ls_xpool_t *pool,
        AutoBuf *pData,
        const char *pName, int nameLen)
{
    if (capacity() == 0)
        guarantee(pool, 8);
    else if (capacity() <= getSize() + 1)
        guarantee(pool, capacity());

    cookieval_t *pCookieEntry = getNew();
    if (!pCookieEntry)
        return NULL;

    while (pCookieEntry > begin())
    {
        cookieval_t *pCmp = pCookieEntry - 1;
        const char *pCmpName = pData->getp(pCmp->keyOff);
        int len = pCmp->keyLen;
        if (len > nameLen)
            len = nameLen;
        int res = strncasecmp(pCmpName, pName, len);
        if (res > 0 || (res == 0 && pCmp->keyLen > nameLen))
            --pCookieEntry;
        else
            break;
    }
    if (pCookieEntry != end() - 1)
    {
        memmove(pCookieEntry + 1, pCookieEntry,
                (char *)(end() - 1) - (char *)pCookieEntry);
        if (m_iSessIdx && m_iSessIdx - 1 >= pCookieEntry - begin())
            ++m_iSessIdx;
    }
    return pCookieEntry;
}


int CookieList::cookieClassify(cookieval_t *pCookieEntry,
                                const char *pCookies, int nameLen,
                                const char *pVal, int valLen)
{
    if (valLen < 16)
        return 0;
    int set = 0;
    switch(nameLen)
    {
    case 8:
        if (strncasecmp(pCookies, "frontend", 8) == 0)
        {
            pCookieEntry->flag |= COOKIE_FLAG_FRONTEND;
            if (!isSessIdxSet() ||
                ((begin() + getSessIdx())->flag & COOKIE_FLAG_PHPSESSID))
                set = 1;
        }
        break;
    case 9:
        if (strncasecmp(pCookies, "PHPSESSID", 9) == 0)
        {
            pCookieEntry->flag |= COOKIE_FLAG_PHPSESSID;
            if (!isSessIdxSet())
                set = 1;
        }
        break;
    case 10:
        if (strncasecmp(pCookies, "xf_session", 10) == 0)
        {
            pCookieEntry->flag |= COOKIE_FLAG_APP_SESSID;
            if (!isSessIdxSet() ||
                ((begin() + getSessIdx())->flag & COOKIE_FLAG_PHPSESSID))
                set = 1;
        }
        break;
    case 11:
        if (strncasecmp(pCookies, "lsc_private", 11) == 0)
        {
            pCookieEntry->flag |= COOKIE_FLAG_APP_SESSID;
            if (!isSessIdxSet() ||
                ((begin() + getSessIdx())->flag & COOKIE_FLAG_PHPSESSID))
                set = 1;
        }
        break;
    default:
        if ((nameLen > 23)
            && (strncasecmp(pCookies, "wp_woocommerce_session_", 23) == 0
                || strncasecmp(pCookies, "wordpress_logged_in_", 20) == 0))
        {
            pCookieEntry->flag |= COOKIE_FLAG_APP_SESSID;
            if (!isSessIdxSet() ||
                ((begin() + getSessIdx())->flag & COOKIE_FLAG_PHPSESSID))
                set = 1;

        }
    }
    if (set)
    {
        setSessIdx(pCookieEntry - begin());
    }
    return set;
}

int HttpReq::copyCookieHeaderToBufEnd(int oldOff, const char *pCookie,
                                      int cookieLen)
{
    int offset, diff;
    char *pBuf;
    m_headerBuf.append("Cookie: ", 8);
    offset = m_headerBuf.size();
    m_headerBuf.appendAllocOnly(cookieLen + 2);

    if (!pCookie)
        pCookie = m_headerBuf.getp(
                      m_commonHeaderOffset[ HttpHeader::H_COOKIE ]);

    m_commonHeaderOffset[ HttpHeader::H_COOKIE ] = offset;

    pBuf = m_headerBuf.getp(offset);
    memmove(pBuf, pCookie, cookieLen);
    pBuf += cookieLen;
    *pBuf++ = '\r';
    *pBuf++ = '\n';

    diff = offset - oldOff;
    if (diff == 0)
        return 0;

    cookieval_t *p = m_cookies.begin();
    while (p < m_cookies.end())
    {
        p->keyOff += diff;
        p->valOff += diff;
        ++p;
    }
    return 0;
}

int HttpReq::checkUrlStaicFileCache()
{
    if (!m_pUrlStaticFileData)
    {

        HttpVHost *host = (HttpVHost *)getVHost();
        m_pUrlStaticFileData = host->getUrlStaticFileData(getURI());
        if (m_pUrlStaticFileData
            && m_pUrlStaticFileData->tmaccess < DateTime::s_curTime - 1)
            m_pUrlStaticFileData->tmaccess = DateTime::s_curTime - 1;
    }
    return 0;
}


int HttpReq::toLocalAbsUrl(const char *pOrgUrl, int urlLen,
                           char *pAbsUrl, int absLen)
{
    if (!pOrgUrl || urlLen <= 0 || !pAbsUrl || absLen <= 0)
        return -1;
    const char *p1 = pOrgUrl;
    const char *pEnd = pOrgUrl + urlLen;
    int schemeLen = 0;
    if (urlLen >= 7 && strncasecmp(p1, "http://", 7) == 0)
        schemeLen = 7;
    else if (urlLen >= 8 && strncasecmp(p1, "https://", 8) == 0)
        schemeLen = 8;
    if (schemeLen)
    {
        p1 += schemeLen;
        const char *p2 = (const char *)memchr(p1, '/', pEnd - p1);
        if (!p2)
            return -1;
        int targetHostLen = getAuthorityHostLen(p1, p2 - p1);
        if (targetHostLen != getHostStrLen()
            || strncasecmp(p1, getHostStr(), targetHostLen) != 0)
            return -1;
        int pathLen = pEnd - p2;
        if (pathLen >= absLen)
            return -1;
        memmove(pAbsUrl, p2, pathLen);
        pAbsUrl[pathLen] = 0;
        return pathLen;
    }
    const char *pURI = getURI();
    p1 = pURI + getURILen() - getPathInfoLen();
    while ((p1 > pURI) && p1[-1] != '/')
        --p1;
    int prefix_len = p1 - pURI;
    if (absLen <= urlLen + prefix_len)
        return -1;
    memmove(pAbsUrl + prefix_len, pOrgUrl, urlLen);
    memmove(pAbsUrl, pURI, prefix_len);
    pAbsUrl[urlLen + prefix_len] = 0;
    return urlLen + prefix_len;
}


int HttpReq::createHeaderValue(HttpSession *pSession, const char *pFmt, int len,
                               char *pBuf, int maxLen)
{
    char *pDest = pBuf;
    char *pDestEnd = pBuf + maxLen - 10;
    char *pEnvNameEnd;
    const char *pEnd = pFmt + len;
    while (pFmt < pEnd && pDest < pDestEnd)
    {
        const char *p = (const char *)memchr(pFmt, '%', pEnd - pFmt);
        if (!p || p == pEnd - 1)
            p = pEnd;
        if (p > pFmt)
        {
            int l = p - pFmt;
            if (l > pDestEnd - pDest)
                l = pDestEnd - pDest;
            memmove(pDest, pFmt, l);
            pDest += l;
        }
        if (p == pEnd)
            break;
        pFmt = p + 1;
        switch (*pFmt)
        {
        case 'D':
            *pDest++ = *pFmt++;
            *pDest++ = '=';

            break;
        case 't':
            *pDest++ = *pFmt++;
            *pDest++ = '=';
            break;
        case '{':
            pEnvNameEnd = (char *)memchr(pFmt + 1, '}', pEnd - pFmt - 1);
            if (pEnvNameEnd && pEnvNameEnd + 1 < pEnd
                && (*(pEnvNameEnd + 1) == 'e'
                                || *(pEnvNameEnd + 1) == 's'))
            {
                const char *env_name = pFmt + 1;
                int env_name_len = pEnvNameEnd - pFmt - 1;
                int ret = RequestVars::parseBuiltIn(env_name, env_name_len, 0);
                if (ret != -1)
                {
                    char *p = pDest;
                    int avail = pDestEnd - pDest;
                    int val_len = RequestVars::getReqVar(pSession, ret, p,
                                                         avail);
                    if (val_len > avail)
                        val_len = avail;
                    if (p != pDest && val_len > 0)
                    {
                        memmove(pDest, p, val_len);
                    }
                    if (val_len > 0)
                        pDest += val_len;
                }
                else
                {
                    int envLen;
                    const char *pEnv = RequestVars::getEnv(pSession, env_name, env_name_len, envLen);
                    if (pEnv)
                    {
                        if (envLen > pDestEnd - pDest)
                            envLen = pDestEnd - pDest;
                        memmove(pDest, pEnv, envLen);
                        pDest += envLen;
                    }
                }
                pFmt = pEnvNameEnd + 2;
            }
            break;
        case '%':
            *pDest++ = *pFmt++;
            break;
        default:
            *pDest++ = '%';
            *pDest++ = *pFmt++;
        }
    }
    return pDest - pBuf;
}


int HttpReq::dropReqHeader(int index)
{
    if (index < 0 || index >= HttpHeader::H_HEADER_END)
        return 0;
    int *pOffset;
    uint16_t *pLen;
    if (index < HttpHeader::H_TE)
    {
        pOffset = &m_commonHeaderOffset[index];
        pLen = &m_commonHeaderLen[index];
    }
    else
    {
        pOffset = &m_otherHeaderOffset[index - HttpHeader::H_TE];
        pLen = &m_otherHeaderLen[index - HttpHeader::H_TE];
    }
    if (*pOffset == 0)
        return 0;
    char *pOld = (char *)getHeader(index);
    char *pHeaderName = pOld - HttpHeader::getHeaderStringLen(index) - 1;
    if (*pHeaderName != '\n')
    {
        while(pHeaderName[-1] != '\n')
            --pHeaderName;
    }
    if (m_pUpkdHeaders)
        m_pUpkdHeaders->dropHeader(index, 0);
    memset(pHeaderName, 'x', HttpHeader::getHeaderStringLen(index));
    *pOffset = 0;
    *pLen = 0;
    return 0;
}


static int getConnectionHeaderIndex(const char *name, int len)
{
    int index = HttpHeader::getIndex(name, len);
    if (index != HttpHeader::H_HEADER_END)
        return index;

    for (index = HttpHeader::H_TE;
         index < HttpHeader::H_HEADER_END; ++index)
    {
        if (HttpHeader::getHeaderStringLen(index) == len
            && strncasecmp(HttpHeader::getHeaderName(index), name, len) == 0)
            return index;
    }
    return HttpHeader::H_HEADER_END;
}


int HttpReq::dropConnectionHeaders()
{
    AutoBuf options(0);
    if (isHeaderSet(HttpHeader::H_CONNECTION)
        && options.append(getHeader(HttpHeader::H_CONNECTION),
                          getHeaderLen(HttpHeader::H_CONNECTION)) == -1)
        return LS_FAIL;

    int index = 0;
    key_value_pair *header;
    while ((header = m_unknHeaders.getObj(index++)) != NULL)
    {
        if (header->keyLen != 10
            || strncasecmp(m_headerBuf.getp(header->keyOff), "connection",
                           10) != 0)
            continue;
        const char comma = ',';
        if (options.append(&comma, 1) == -1)
            return LS_FAIL;
        if (options.append(m_headerBuf.getp(header->valOff),
                           header->valLen) == -1)
            return LS_FAIL;
    }

    if (options.empty())
    {
        dropReqHeader(HttpHeader::H_CONNECTION);
        dropUnknownReqHeader("Connection", 10);
        return 0;
    }

    const char *token = options.begin();
    const char *end = options.end();
    while (token < end)
    {
        const char *itemEnd = (const char *)memchr(token, ',', end - token);
        if (itemEnd == NULL)
            itemEnd = end;
        while (token < itemEnd && (*token == ' ' || *token == '\t'))
            ++token;
        const char *trimmedEnd = itemEnd;
        while (trimmedEnd > token
               && (trimmedEnd[-1] == ' ' || trimmedEnd[-1] == '\t'))
            --trimmedEnd;
        int len = trimmedEnd - token;
        if (len > 0)
        {
            int headerIndex = getConnectionHeaderIndex(token, len);
            if (headerIndex != HttpHeader::H_HEADER_END)
                dropReqHeader(headerIndex);
            dropUnknownReqHeader(token, len);
        }
        token = itemEnd + (itemEnd < end);
    }
    dropReqHeader(HttpHeader::H_CONNECTION);
    dropUnknownReqHeader("Connection", 10);
    return 0;
}


void HttpReq::dropUnknownReqHeader(const char *pName, int nameLen)
{
    if (m_unknHeaders.size() == 0)
        return;

    key_value_pair *pRead = m_unknHeaders.begin();
    key_value_pair *pWrite = pRead;
    key_value_pair *pEnd = m_unknHeaders.end();
    int oldCfHeader = m_iCfRealIpHeader;
    m_iCfRealIpHeader = 0;

    while (pRead < pEnd)
    {
        bool drop = pRead->keyLen == nameLen
                    && strncasecmp(m_headerBuf.getp(pRead->keyOff),
                                   pName, nameLen) == 0;
        if (drop)
        {
            if (m_pUpkdHeaders)
                m_pUpkdHeaders->dropHeader(HttpHeader::H_UNKNOWN,
                                           pRead->valOff);
            eraseHeader(pRead);
        }
        else
        {
            if (pWrite != pRead)
                *pWrite = *pRead;
            if (oldCfHeader == pRead - m_unknHeaders.begin() + 1)
                m_iCfRealIpHeader = pWrite - m_unknHeaders.begin() + 1;
            ++pWrite;
        }
        ++pRead;
    }
    while (m_unknHeaders.end() > pWrite)
        m_unknHeaders.pop();
}


int HttpReq::applyOp(HttpSession *pSession, const HeaderOp *pOp)
{
    if (pOp->getOperator() == LSI_HEADER_UNSET)
    {
        if (pOp->getIndex() < HttpHeader::H_TE)
        {
            dropReqHeader(pOp->getIndex());
        }
        else if (pOp->getIndex() == HttpHeader::H_HEADER_END)
            dropUnknownReqHeader(pOp->getName(), pOp->getNameLen());
        return 0;
    }
    const char *pValue = pOp->getValue();
    int valLen = pOp->getValueLen();
    char achBuf[8192];
    int maxLen = sizeof(achBuf);
    if (pOp->isComplexValue())
    {
        valLen = createHeaderValue(pSession, pValue, valLen, achBuf, maxLen);
        pValue = achBuf;
    }
    switch(pOp->getOperator())
    {
    case LSI_HEADER_SET:
        if (pOp->getIndex() != HttpHeader::H_HEADER_END)
        {
            updateReqHeader(pOp->getIndex(), pOp->getValue(), pOp->getValueLen());
            break;
        }
        //not an indexed header, remove the existing one before adding it back
        dropUnknownReqHeader(pOp->getName(), pOp->getNameLen());
        //fall through
    case LSI_HEADER_ADD:    //add a new line
    case LSI_HEADER_APPEND: //Add with a comma to seperate
        appendReqHeader(pOp->getName(), pOp->getNameLen(),
                        pOp->getValue(), pOp->getValueLen());
        break;
    case LSI_HEADER_MERGE:  //append unless exist
        break;
    }
    return 0;
}


int HttpReq::applyOp(HttpSession *pSession, HttpRespHeaders *pRespHeader,
                     const HeaderOp *pOp)
{
    if (pOp->isReqHeader())
    {
        if (pRespHeader)
            return 0;
        return ((HttpReq *)this)->applyOp(pSession, pOp);
    }
    else if (!pRespHeader)
        return 0;

    if (pOp->getOperator() == LSI_HEADER_UNSET)
    {
        if (pOp->getIndex() != HttpRespHeaders::H_UNKNOWN)
            pRespHeader->del((HttpRespHeaders::INDEX)pOp->getIndex());
        else
            pRespHeader->del(pOp->getName(), pOp->getNameLen());
    }
    else
    {
        const char *pValue = pOp->getValue();
        int valLen = pOp->getValueLen();
        char achBuf[8192];
        int maxLen = sizeof(achBuf);
        if (pOp->isComplexValue())
        {
            valLen = createHeaderValue(pSession, pValue, valLen, achBuf, maxLen);
            pValue = achBuf;
        }
        if (pOp->getIndex() != HttpRespHeaders::H_UNKNOWN)
            pRespHeader->add((HttpRespHeaders::INDEX)pOp->getIndex(),
                             pValue, valLen, pOp->getOperator());
        else
            pRespHeader->add(pOp->getName(), pOp->getNameLen(),
                             pValue, valLen, pOp->getOperator());
    }
    return 0;
}


int HttpReq::applyOps(HttpSession * pSession,
                       HttpRespHeaders *pRespHeader,
                       const HttpHeaderOps *pHeaders, int noInherited,
                       bool linksOnly)
{
    const HeaderOp *iter;
    if (!pHeaders)
        return LS_OK;
    if (pRespHeader)
    {
        if (!pHeaders->has_resp_op())
            return LS_OK;
    }
    else
    {
        if (!pHeaders->has_req_op())
            return LS_OK;
    }
    for (iter = pHeaders->begin(); iter < pHeaders->end(); ++iter)
    {
        if (noInherited && iter->isInherited())
            continue;
        if (linksOnly)
        {
            if (iter->isReqHeader()
                || iter->getIndex() != HttpRespHeaders::H_LINK)
                continue;
            //An unresolved operation may replace or remove earlier links.
            //Defer the entire batch until normal header processing.
            if (iter->isComplexValue() || iter->getEnv())
                return LS_AGAIN;
        }
        applyOp(pSession, pRespHeader, iter);
    }
    return LS_OK;
}


bool HttpReq::hasLinkHeaderOps() const
{
    const HttpHeaderOps *ops;
    if (getContextState(GLOBAL_VH_CTX) && m_pVHost)
    {
        ops = m_pVHost->getRootContext().getHeaderOps();
        if (ops && ops->hasLinkOp())
            return true;
    }
    ops = m_pContext ? m_pContext->getHeaderOps() : NULL;
    return ops && ops->hasLinkOp();
}


int HttpReq::applyHeaderOps(HttpSession * pSession,
                            HttpRespHeaders *pRespHeader, bool linksOnly)
{
    if (getContextState(GLOBAL_VH_CTX))
    {
        if (m_pVHost && m_pVHost->getRootContext().getHeaderOps())
            if (applyOps(pSession, pRespHeader,
                         m_pVHost->getRootContext().getHeaderOps(), 1,
                         linksOnly) != LS_OK)
                return LS_AGAIN;
    }
    if (m_pContext && m_pContext->getHeaderOps())
    {
        return applyOps(pSession, pRespHeader, m_pContext->getHeaderOps(), 0,
                        linksOnly);
    }
    return 0;
}


void HttpReq::saveHeaderLeftOver()
{
    if (m_iReqHeaderBufFinished < m_headerBuf.size())
    {
        m_headerLeftOver.setStr(m_headerBuf.get_ptr(m_iReqHeaderBufFinished),
                                m_headerBuf.size() - m_iReqHeaderBufFinished);
    }
}


void HttpReq::restoreHeaderLeftOver()
{
    if (m_headerLeftOver.len() > 0)
    {
        m_headerBuf.append(m_headerLeftOver.c_str(), m_headerLeftOver.len());
        m_iReqHeaderBufRead = m_headerBuf.size();
        m_headerLeftOver.release();
    }
}


void HttpReq::popHeaderEndCrlf()
{
    int pop = 1;
    if (m_iHttpHeaderEnd < m_headerBuf.size())
    {
        saveHeaderLeftOver();
        m_headerBuf.resize(m_iHttpHeaderEnd);
        m_iReqHeaderBufFinished = m_iHttpHeaderEnd;
    }
    if (*(m_headerBuf.end() - 2) == '\r')
        ++pop;
    m_headerBuf.pop_end(pop);
}


void HttpReq::appendReqHeader( const char *pName, int iNameLen,
                               const char *pValue, int iValLen)
{
    popHeaderEndCrlf();
    if (m_headerBuf.available() < iValLen + iNameLen + 4)
        m_headerBuf.grow(iValLen + iNameLen + 4 - m_headerBuf.available());

    int nameOff = m_headerBuf.size();
    m_headerBuf.append(pName, iNameLen);
    m_headerBuf.append(": ", 2);
    int valOff = m_headerBuf.size();
    m_headerBuf.append(pValue, iValLen);
    m_headerBuf.append("\r\n\r\n", 4);
    m_iReqHeaderBufFinished = m_iHttpHeaderEnd = m_headerBuf.size();

    if (HttpHeader::getIndex(pName, iNameLen) == HttpHeader::H_HEADER_END)
    {
        key_value_pair *pIdx = newUnknownHeader();
        pIdx->keyOff = nameOff;
        pIdx->keyLen = iNameLen;
        pIdx->valOff = valOff;
        pIdx->valLen = iValLen;
    }
}



const Recaptcha *HttpReq::getRecaptcha() const
{
    if (!m_pVHost)
        return HttpServerConfig::getInstance().getGlobalVHost()->getRecaptcha();
    const Recaptcha *pRecaptcha = m_pVHost->getRecaptcha();
    return (pRecaptcha ? pRecaptcha : HttpServerConfig::getInstance()
               .getGlobalVHost()->getRecaptcha());
}


void HttpReq::setRecaptchaEnvs()
{
    const Recaptcha *pRecaptcha = getRecaptcha();
    const Recaptcha *pServerRecaptcha = HttpServerConfig::getInstance()
            .getGlobalVHost()->getRecaptcha();

    const AutoStr2 *pSiteKey = pRecaptcha->getSiteKey();
    const AutoStr2 *pSecretKey = pRecaptcha->getSecretKey();
    const char *pTypeParam = pRecaptcha->getTypeParam();
    const AutoStr2 *js_url = pRecaptcha->getJsUrl();
    const AutoStr2 *js_obj_name = pRecaptcha->getJsObjName();

    if (NULL == pSiteKey || NULL == pSecretKey)
    {
        pSiteKey = pServerRecaptcha->getSiteKey();
        pSecretKey = pServerRecaptcha->getSecretKey();
        pTypeParam = pServerRecaptcha->getTypeParam();
        js_url = pServerRecaptcha->getJsUrl();
    }

    assert(pSiteKey != NULL && pSecretKey != NULL);

    if (isCaptchaVerify() && HttpMethod::HTTP_POST == getMethod())
    {
        addEnv(Recaptcha::getSecretKeyName()->c_str(),
                Recaptcha::getSecretKeyName()->len(),
                pSecretKey->c_str(), pSecretKey->len());
    }

    addEnv(Recaptcha::getSiteKeyName()->c_str(),
            Recaptcha::getSiteKeyName()->len(),
            pSiteKey->c_str(), pSiteKey->len());

    if (pTypeParam != NULL)
    {
        addEnv(Recaptcha::getTypeParamName()->c_str(),
                Recaptcha::getTypeParamName()->len(),
                pTypeParam, strlen(pTypeParam));
    }
    addEnv("LSRECAPTCHA_JS_URI", 18, js_url->c_str(), js_url->len());
    addEnv("LSRECAPTCHA_JS_OBJ_NAME", 23, js_obj_name->c_str(), js_obj_name->len());
}


int HttpReq::rewriteToRecaptcha(const char *reason)
{
    LS_INFO(getLogSession(), "[RECAPTCHA] Reason: %s.", reason);
    setRecaptchaEnvs();

    if (!m_pVHost)
        m_pVHost = HttpServerConfig::getInstance().getGlobalVHost();

    if (isCaptchaVerify() && HttpMethod::HTTP_POST == getMethod())
    {
        LS_DBG_M(getLogSession(), "[RECAPTCHA] Already a captcha request.");
        m_pContext = Recaptcha::getDynCtx();
        m_pHttpHandler = m_pContext->getHandler();
        return 0;
    }

    const AutoStr2 *pUrl = Recaptcha::getStaticUrl();

    LS_DBG_M(getLogSession(), "[RECAPTCHA] Internal redirect to [%s].",
            pUrl->c_str());
    addEnv("modcache", 8, "0", 1);

    m_iUrlType = URL_CAPTCHA_REQ;
    internalRedirect(pUrl->c_str(), pUrl->len(), 1);
    m_pContext = Recaptcha::getStaticCtx();
    const char *pSuffix = findSuffix(pUrl->c_str(), pUrl->c_str() + pUrl->len());
    if (pSuffix)
        m_pMimeType = m_pContext->determineMime(pSuffix, NULL);
    else
        m_pMimeType = NULL;
    m_pHttpHandler = m_pContext->getHandler();
    processContextPath();
    setStatusCode(SC_200);

    return 1;
}


const char *HttpReq::getVhostName() const
{
    return m_pVHost ? m_pVHost->getName() : NULL;
}


const AccessControl *HttpReq::getVHostAccessCtrl() const
{
    if (m_pVHost && m_pVHost->getAccessCache())
        return m_pVHost->getAccessCache()->getAccessCtrl();
    return NULL;
}
