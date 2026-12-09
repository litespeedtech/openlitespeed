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
#ifndef _XPG4_2
# define _XPG4_2
#endif

#include "suexec.h"
#include "cgidworker.h"
#include "cgidconfig.h"

#include <http/serverprocessconfig.h>
#include <http/httpserverconfig.h>
#include <http/httpvhost.h>
#include <log4cxx/logger.h>
#include <lsdef.h>
#include <lsr/ls_fileio.h>
#include <socket/coresocket.h>
#include "socket/gsockaddr.h"
#include <util/pcutil.h>
#include <util/rlimits.h>
#include <util/stringtool.h>
#include <openssl/rand.h>

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#if defined(__FreeBSD__)
# include <sys/param.h>
#endif


SUExec *SUExec::s_pSUExec = NULL;


SUExec::SUExec()
{
}


SUExec::~SUExec()
{
}


int SUExec::buildArgv(char *pCmd, char **pDir,
                      char **pArgv, int argvLen)
{
    if (!pCmd || !pDir || !pArgv)
        return LS_FAIL;
    *pDir = NULL;
    char *p = (char *)StringTool::strNextArg(pCmd);
    if (p)
        *p++ = 0;
    char *pAppName = strrchr(pCmd, '/');
    if (pAppName)
    {
        *pAppName++ = 0;
        *pDir = pCmd;
        pCmd = pAppName;
    }
    int nargv = 0;
    pArgv[nargv++] =  pCmd;
    if (p)
    {
        while (*p == ' ' || *p == '\t')
            ++p;
        while (*p)
        {
            if (nargv < argvLen - 1)
                pArgv[nargv++] = p;
            if (('"' == *p) || ('\'' == *p))
                ++pArgv[nargv - 1];
            p = (char *)StringTool::strNextArg(p);
            if (p)
                *p++ = 0;
            else
                break;
            while (*p == ' ' || *p == '\t')
                ++p;
        }
    }
    pArgv[nargv++] = NULL;
    return 0;
}


void generateSecret(char *pBuf)
{
    RAND_bytes((uint8_t*)pBuf, 16);
}


/*
int
send_fd(int sock, int fd )
{
    struct msghdr msghdr;
    char nothing = '!';
    struct iovec nothing_ptr;
    struct cmsghdr *cmsg;
    char buffer[ sizeof( struct cmsghdr) + sizeof(int) ];

    nothing_ptr.iov_base = &nothing;
    nothing_ptr.iov_len = 1;
    msghdr.msg_name = NULL;
    msghdr.msg_namelen = 0;
    msghdr.msg_iov = &nothing_ptr;
    msghdr.msg_iovlen = 1;
    msghdr.msg_flags = 0;
    msghdr.msg_control = buffer;
    msghdr.msg_controllen = sizeof( buffer );
    cmsg = CMSG_FIRSTHDR(&msghdr);
    cmsg->cmsg_len = msghdr.msg_controllen;
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    *((int *)CMSG_DATA(cmsg)) = fd;
    return(sendmsg(sock, &msghdr, 0) >= 0 ? 0 : -1);
}
*/

#ifndef __CMSG_ALIGN
#define __CMSG_ALIGN(p) (((u_int)(p) + sizeof(int) - 1) &~(sizeof(int) - 1))
#endif

/* Length of the contents of a control message of length len */
#ifndef CMSG_LEN
#define CMSG_LEN(len)   (__CMSG_ALIGN(sizeof(struct cmsghdr)) + (len))
#endif

/* Length of the space taken up by a padded control message of
length len */
#ifndef CMSG_SPACE
#define CMSG_SPACE(len) (__CMSG_ALIGN(sizeof(struct cmsghdr)) + __CMSG_ALIGN(len))
#endif


int send_fd(int fd, int sendfd)
{
    struct msghdr    msg;
    struct iovec    iov[1];
    char nothing = '!';

#if (!defined(sun) && !defined(__sun)) || defined(_XPG4_2) || defined(_KERNEL)
    int             control_space = CMSG_SPACE(sizeof(int));
    union
    {
        struct cmsghdr    cm;
        char                control[sizeof(struct cmsghdr) + sizeof(int) + 8];
    } control_un;
    struct cmsghdr    *cmptr;
    int *pSendFd;

    msg.msg_control = control_un.control;
    msg.msg_controllen = control_space;

    cmptr = CMSG_FIRSTHDR(&msg);
    cmptr->cmsg_len = CMSG_LEN(sizeof(int));
    cmptr->cmsg_level = SOL_SOCKET;
    cmptr->cmsg_type = SCM_RIGHTS;
    pSendFd = (int *)CMSG_DATA(cmptr);
    *pSendFd = sendfd;
#else
    msg.msg_accrights = (caddr_t) &sendfd;
    msg.msg_accrightslen = sizeof(int);
#endif

    msg.msg_name = NULL;
    msg.msg_namelen = 0;
    msg.msg_flags = 0;

    iov[0].iov_base = &nothing;
    iov[0].iov_len = 1;
    msg.msg_iov = iov;
    msg.msg_iovlen = 1;

    return (sendmsg(fd, &msg, 0));
}


int SUExec::prepare(int uid, int gid, int priority, int umaskVal,
            const char *pChroot, int chrootLen,
            const char *pReal, int pathLen,
            const char *const *pArgv, const char *const *env,
            const RLimits *pLimits, int flags, const HttpVHost *pVHost)
{
    int ret = m_req.buildReqHeader(uid, gid, priority, umaskVal,
                                pChroot, chrootLen, pReal, pathLen, pLimits,
                                flags);
    while (1)
    {
        ++pArgv;        //skip the first argv
        m_req.appendArgv(*pArgv, *pArgv ? strlen(*pArgv) : 0);
        if (!*pArgv)
            break;
    }

    while (1)
    {
        if (!*env)
        {
            int n;
            char buf[4096];
            if (flags & LSCGID_FLAG_BWRAP)
            {
                n = lsnprintf(buf, sizeof(buf), "LS_BWRAP=1");
                m_req.appendEnv(buf, n);
                const char *cmdline = HttpServerConfig::getInstance().getBwrapCmdLine();
                if (cmdline)
                    m_req.add("LS_BWRAP_CMDLINE", cmdline);

            }
            if (flags & LSCGID_FLAG_CGROUP)
            {
                n = lsnprintf(buf, sizeof(buf), "LS_CGROUP=1");
                m_req.appendEnv(buf, n);
            }

            if (flags & LSCGID_FLAG_NAMESPACE)
            {
                n = snprintf(buf, sizeof(buf), "LS_NS=1");
                m_req.appendEnv(buf, n);
                if (HttpServerConfig::getInstance().getNSConf())
                {
                    n = snprintf(buf, sizeof(buf), "LS_NS_CONF=%s",
                        HttpServerConfig::getInstance().getNSConf());
                    m_req.appendEnv(buf, n);
                }
                if (pVHost && pVHost->enableNS())
                {
                    n = snprintf(buf, sizeof(buf), "LS_NS_VHOST=%s",
                                 pVHost->getName());
                    m_req.appendEnv(buf, n);
                    if (pVHost->getNSConf2())
                    {
                        n = snprintf(buf, sizeof(buf), "LS_NS_CONF2=%s",
                            pVHost->getNSConf2());
                        m_req.appendEnv(buf, n);
                    }
                }
            }

        }
        m_req.appendEnv(*env, *env ? strlen(*env) : 0);
        if (!*env)
            break;
        ++env;
    }
    return ret;
}


int SUExec::cgidSuEXEC(const char *pServerRoot, int *pfd, int listenFd)
{
    //NOTE: should this happen?
    if (CgidWorker::getCgidWorker() == NULL)
        return LS_FAIL;

    int pid = -1;
    int fdReq = -1;

    int ret = CoreSocket::connect(
        CgidWorker::getCgidWorker()->getConfig().getServerAddr(), 0,
        &fdReq, 1);

    if (ret || fdReq == -1)
    {
        const GSockAddr &server = CgidWorker::getCgidWorker()->
                                getConfig().getServerAddr();
        LS_ERROR("[suEXEC] Failed to connect %s, return %d, fdReq %d.",
                 server.toString(), ret, fdReq);
    }

    if (fdReq != -1)
    {
        m_req.finalize(0, CgidWorker::getCgidWorker()->getConfig().getSecret(),
                       LSCGID_TYPE_SUEXEC);
        int size = m_req.size();
        int len = write(fdReq, m_req.get(), size);
#if 0
        FILE *fp=fopen("/tmp/dumpreq.txt", "wb");
        fwrite(m_req.get(), size, 1, fp);
        fclose(fp);
#endif
        if (len != size)
        {
            LS_ERROR("[suEXEC] Failed to write %d bytes to lscgid, written: %d",
                     size, len);
        }
        if (send_fd(fdReq, listenFd) < 0)
        {
            LS_ERROR("[suEXEC] Failed to send to fdReq: %s", strerror(errno));
            close(fdReq);
            return LS_FAIL;
        }

        pid = 0;
        if (read(fdReq, &pid, 4) != 4)
        {
            close(fdReq);
            LS_ERROR("[suEXEC] Failed to read 4 bytes pid from fdReq");
            return LS_FAIL;
        }
    }
    if (pfd)
        *pfd = fdReq;
    else if (fdReq != -1)
        close(fdReq);
    return pid;

}
