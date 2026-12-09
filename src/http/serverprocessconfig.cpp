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

#include "serverprocessconfig.h"

#include <lsr/ls_fcntl.h>

#include <dirent.h>
#include <errno.h>
#include <pwd.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>


LS_SINGLETON(ServerProcessConfig);


ServerProcessConfig::ServerProcessConfig()
    : m_uid(500)
    , m_wrkUid(500)
    , m_gid(500)
    , m_uidMin(100)
    , m_gidMin(100)
    , m_forceGid(0)
    , m_iPriority(3)
    , m_iUMask(022)
    , m_pChroot(NULL)
    , m_cgroupAllow(0)
    , m_cgroupDefault(0)
{}

ServerProcessConfig::~ServerProcessConfig()
{}



const char *ServerProcessConfig::configWorkerUser(const char *name, bool vault)
{
    if (!name || !*name)
    {
        if (vault)
            return "workerVault requires a dedicated workerUser (for example, workerUser lswrkr)";
        m_wrkUid = m_uid;
        return NULL;
    }
    struct passwd *pw = getpwnam(name);
    if (!pw || pw->pw_uid <= 10 || pw->pw_uid == m_uid)
        return "workerUser must be an existing unprivileged account distinct from user";
    uid_t uid = pw->pw_uid;
    pw = getpwnam("lsadm");
    if (pw && pw->pw_uid == uid)
        return "workerUser must be distinct from lsadm";
    m_wrkUid = uid;
    return NULL;
}


static bool isWorkerStateFile(const char *name, bool appPidFiles)
{
    const char *suffix = strrchr(name, '.');
    if (appPidFiles && suffix && strcmp(suffix, ".pid") == 0)
        return strcmp(name, "lshttpd.pid") != 0;
    if (strcmp(name, ".status") == 0 || strcmp(name, ".status.json") == 0)
        return true;
    if (strncmp(name, ".rtreport", 9) != 0)
        return false;
    suffix = name + 9;
    if (*suffix == '.' && suffix[1] >= '0' && suffix[1] <= '9')
        suffix += 1 + strspn(suffix + 1, "0123456789");
    if (strncmp(suffix, ".json", 5) == 0)
        suffix += 5;
    return !*suffix || strcmp(suffix, ".tmp") == 0;
}


int ServerProcessConfig::handoffWorkerDir(int fd, bool appPidFiles) const
{
    struct stat dirStat;
    if (fstat(fd, &dirStat) == -1)
        return -1;
    if (dirStat.st_uid != 0 && dirStat.st_uid != m_wrkUid)
    {
        int scanFd = dup(fd);
        if (scanFd == -1)
            return -1;
        DIR *dir = fdopendir(scanFd);
        if (!dir)
        {
            close(scanFd);
            return -1;
        }
        int err = 0;
        struct dirent *entry;
        for (;;)
        {
            errno = 0;
            entry = readdir(dir);
            if (!entry)
            {
                err = errno;
                break;
            }
            if (!isWorkerStateFile(entry->d_name, appPidFiles))
                continue;
#if defined(__linux__)
            int flags = O_PATH;
#else
            int flags = O_RDONLY | O_NONBLOCK | O_NOCTTY;
#endif
            int file = openat(fd, entry->d_name, flags | O_NOFOLLOW | O_CLOEXEC);
            if (file == -1)
            {
                if (errno == ENOENT || errno == ELOOP)
                    continue;
                err = errno;
                break;
            }
            struct stat st;
            if (fstat(file, &st) == -1)
                err = errno;
            else if (S_ISREG(st.st_mode) && st.st_nlink == 1
                     && st.st_uid == dirStat.st_uid)
            {
#if defined(__linux__)
                if (fchownat(file, "", m_wrkUid, m_gid, AT_EMPTY_PATH) == -1)
#else
                if (fchown(file, m_wrkUid, m_gid) == -1)
#endif
                    err = errno;
            }
            close(file);
            if (err)
                break;
        }
        closedir(dir);
        if (err)
        {
            errno = err;
            return -1;
        }
    }
    if (dirStat.st_uid == m_wrkUid && dirStat.st_gid == m_gid)
        return 0;
    return fchown(fd, m_wrkUid, m_gid);
}
