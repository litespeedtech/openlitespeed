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
#include <util/emailsender.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <lsdef.h>

EmailSender::EmailSender()
{
}
EmailSender::~EmailSender()
{
}


static int waitChild(pid_t pid)
{
    int status;
    while (waitpid(pid, &status, 0) == -1)
    {
        if (errno != EINTR)
            return LS_FAIL;
    }
    return status;
}


static int runMailCmd(const char *pMailCmd, char *const argv[],
                      const char *pFileName)
{
    static char *const s_env[] =
    {
        (char *)"PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin",
        NULL
    };
    pid_t pid = fork();
    if (pid == -1)
        return LS_FAIL;
    if (pid == 0)
    {
        int fd = open(pFileName, O_RDONLY);
        if (fd == -1)
            _exit(1);
        if (fd != STDIN_FILENO)
        {
            dup2(fd, STDIN_FILENO);
            close(fd);
        }
        execve(pMailCmd, argv, s_env);
        _exit(127);
    }
    return waitChild(pid);
}


static void replaceCtrlChars(char *p)
{
    for (; *p; ++p)
    {
        if ((unsigned char)*p < 0x20 || *p == 0x7f)
            *p = ' ';
    }
}


static int isAddrSep(char ch)
{
    return ch == ' ' || ch == '\t' || ch == ',' || ch == '\r' || ch == '\n';
}


int EmailSender::send(const char *pSubject, const char *to,
                      const char *content, const char *cc,
                      const char *bcc)
{
    char achFileName[50] = "/tmp/m-XXXXXX";
    int fd = mkstemp(achFileName);
    if (fd == -1)
        return LS_FAIL;
    write(fd, content, strlen(content));
    close(fd);
    int ret = sendFile(pSubject, to, achFileName, cc, bcc);
    ::unlink(achFileName);
    return ret;
}

int EmailSender::sendFile(const char *pSubject, const char *to,
                          const char *pFileName, const char *cc ,
                          const char *bcc)
{
    static const char *pMailCmds[] =
    {
        "/usr/bin/mailx", "/bin/mailx", "/usr/bin/mail", "/bin/mail",
        "/usr/local/bin/mailx", "/usr/local/bin/mail"
    };
    static const int nMailCmds = sizeof(pMailCmds) / sizeof(pMailCmds[0]);
    if ((!pSubject) || (!to) || (!pFileName))
    {
        errno = EINVAL;
        return LS_FAIL;
    }
    const char *pMailCmd = pMailCmds[0];
    for (int i = 0; i < nMailCmds; ++i)
    {
        if (access(pMailCmds[i], X_OK) == 0)
        {
            pMailCmd = pMailCmds[i];
            break;
        }
    }

    int toLen = strlen(to);
    int maxArgs = 8 + toLen / 2 + 1;
    char *pSubjectCopy = strdup(pSubject);
    char *pToCopy = strdup(to);
    char **argv = (char **)malloc(maxArgs * sizeof(char *));
    if (!pSubjectCopy || !pToCopy || !argv)
    {
        free(pSubjectCopy);
        free(pToCopy);
        free(argv);
        return LS_FAIL;
    }
    replaceCtrlChars(pSubjectCopy);

    char **pArg = argv;
    *pArg++ = (char *)pMailCmd;
    if (bcc && *bcc)
    {
        *pArg++ = (char *)"-b";
        *pArg++ = (char *)bcc;
    }
    if (cc && *cc)
    {
        *pArg++ = (char *)"-c";
        *pArg++ = (char *)cc;
    }
    *pArg++ = (char *)"-s";
    *pArg++ = pSubjectCopy;

    char **pFirstAddr = pArg;
    char *p = pToCopy;
    char *pEnd = pToCopy + toLen;
    while (p < pEnd)
    {
        while (p < pEnd && isAddrSep(*p))
            *p++ = 0;
        if (p >= pEnd)
            break;
        *pArg++ = p;
        while (p < pEnd && !isAddrSep(*p))
            ++p;
    }
    *pArg = NULL;

    int ret;
    if (pArg == pFirstAddr)
    {
        errno = EINVAL;
        ret = LS_FAIL;
    }
    else
        ret = runMailCmd(pMailCmd, argv, pFileName);
    free(argv);
    free(pToCopy);
    free(pSubjectCopy);
    return ret;
}

