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
#include "localworker.h"

#include "localworkerconfig.h"
#include "pidlist.h"
#include "cgi/suexec.h"
#include "registry/extappregistry.h"

#include <http/httpserverconfig.h>
#include <http/httpvhost.h>
#include <http/httpserverconfig.h>
#include <http/serverprocessconfig.h>
#include <log4cxx/logger.h>
#include <lsr/ls_fileio.h>
#include <lsr/ls_strtool.h>
#include <main/configctx.h>
#include <main/mainserverconfig.h>
#include <main/serverinfo.h>
#include <socket/gsockaddr.h>
#include <util/datetime.h>
#include <util/env.h>

#include <errno.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include <fcntl.h>
#include <util/ni_fio.h>
#include <socket/coresocket.h>
#include <http/httpstatuscode.h>

#define GRACE_TIMEOUT 20
#define KILL_TIMEOUT 25

time_t LocalWorker::s_tmRestartPhp = 0;

LocalWorker::LocalWorker(int type)
    : ExtWorker(type)
    , m_fdApp(-1)
    , m_sigGraceStop(SIGTERM)
    , m_tmResourceLimited(0)
    , m_forceStop(0)
    , m_pidList(NULL)
    , m_pidListStop(NULL)
    , m_pRestartMarker(NULL)
    , m_pDetached(NULL)
    , m_tmAppBindStart(0)
    , m_usAppBindStart(0)
{
    m_pidList = new PidList();
    m_pidListStop = new PidList();

}


LocalWorkerConfig &LocalWorker::getConfig() const
{   return *(static_cast<LocalWorkerConfig *>(getConfigPointer()));  }


LocalWorker::~LocalWorker()
{
    if (m_pidList)
        delete m_pidList;
    if (m_pidListStop)
        delete m_pidListStop;
}


static void killProcess(pid_t pid)
{
    if (((kill(pid, SIGTERM) == -1) && (errno == EPERM)) ||
        ((kill(pid, SIGUSR1) == -1) && (errno == EPERM)))
        PidRegistry::markToStop(pid, KILL_TYPE_TERM);
}


void LocalWorker::moveToStopList()
{
    PidList::iterator iter;
    for (iter = m_pidList->begin(); iter != m_pidList->end();
         iter = m_pidList->next(iter))
        m_pidListStop->add((int)(long)iter->first(), DateTime::s_curTime);
    m_pidList->clear();
}


void LocalWorker::moveToStopList(int pid)
{
    PidList::iterator iter = m_pidList->find((void *)(long)pid);
    if (iter != m_pidList->end())
    {
        killProcess(pid);
        m_pidListStop->add(pid, DateTime::s_curTime - GRACE_TIMEOUT);
        m_pidList->erase(iter);
    }
}


void LocalWorker::cleanStopPids()
{
    if ((m_pidListStop) &&
        (m_pidListStop->size() > 0))
    {
        pid_t pid;
        PidList::iterator iter, iterDel;
        for (iter = m_pidListStop->begin(); iter != m_pidListStop->end();)
        {
            pid = (pid_t)(long)iter->first();
            long delta = DateTime::s_curTime - (long)iter->second();
            int sig = 0;
            iterDel = iter;
            iter = m_pidListStop->next(iter);
            if (delta > GRACE_TIMEOUT)
            {
                if ((kill(pid, 0) == -1) && (errno == ESRCH))
                {
                    m_pidListStop->erase(iterDel);
                    PidRegistry::remove(pid);
                    continue;
                }
                if (delta > KILL_TIMEOUT)
                {
                    sig = SIGKILL;
                    LS_NOTICE("[%s] Send SIGKILL to process [%d] that won't stop.",
                              getName(), pid);
                }
                else
                {
                    sig = m_sigGraceStop;
                    LS_NOTICE("[%s] Send SIGTERM to process [%d].",
                              getName(), pid);
                }
                if (kill(pid , sig) != -1)
                    LS_DBG_L("[%s] kill pid: %d", getName(), pid);
                else if (errno == EPERM)
                    PidRegistry::markToStop(pid, KILL_TYPE_TERM);
            }
        }
    }
}


void LocalWorker::detectDiedPid()
{
    PidList::iterator iter;
    for (iter = m_pidList->begin(); iter != m_pidList->end();)
    {
        pid_t pid = (pid_t)(long)iter->first();
        if ((kill(pid, 0) == -1) && (errno == ESRCH))
        {
            LS_INFO("Process with PID: %d is dead ", pid);
            PidList::iterator iterNext = m_pidList->next(iter);
            m_pidList->erase(iter);
            PidRegistry::remove(pid);

            iter = iterNext;

        }
        else
            iter = m_pidList->next(iter);
    }
}


void LocalWorker::addPid(pid_t pid)
{
    m_pidList->insert((void *)(unsigned long)pid, this);
}


void LocalWorker::removePid(pid_t pid)
{
    m_pidList->remove(pid);
    m_pidListStop->remove(pid);
}


int LocalWorker::selfManaged() const
{   return getConfig().getSelfManaged();    }


#define APP_BIND_SOCKET_START_GRACE 30
// Starts in a row that end before the application binds its socket (it exits,
// or stays up without binding for the grace period) before starting it again
// is held back, for 10 seconds doubling up to a minute.
#define APP_BIND_EARLY_EXIT_MAX     3
#define APP_BIND_BACKOFF_MIN        10
#define APP_BIND_BACKOFF_MAX        60

static int appBindBackoffSecs(uint32_t earlyExits)
{
    int secs = APP_BIND_BACKOFF_MIN;
    while (earlyExits-- > APP_BIND_EARLY_EXIT_MAX && secs < APP_BIND_BACKOFF_MAX)
        secs *= 2;
    return (secs < APP_BIND_BACKOFF_MAX) ? secs : APP_BIND_BACKOFF_MAX;
}

static int getStatCtime(const struct stat *st, time_t *sec, long *nsec)
{
#if defined(linux) || defined(__linux) || defined(__linux__) || defined(__gnu_linux__)
    *sec = st->st_ctim.tv_sec;
    *nsec = st->st_ctim.tv_nsec;
    return 1;
#elif defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__) \
    || defined(macintosh) || defined(__APPLE__) || defined(__APPLE_CC__)
    *sec = st->st_ctimespec.tv_sec;
    *nsec = st->st_ctimespec.tv_nsec;
    return 1;
#else
    *sec = st->st_ctime;
    *nsec = 0;
    return 0;
#endif
}

void LocalWorker::markAppBindStart()
{
    struct timeval tv;
    if (gettimeofday(&tv, NULL) == -1)
    {
        m_tmAppBindStart = DateTime::s_curTime;
        m_usAppBindStart = DateTime::s_curTimeUs;
    }
    else
    {
        m_tmAppBindStart = tv.tv_sec;
        m_usAppBindStart = tv.tv_usec;
    }
}

int LocalWorker::appBindSocketReady(const char *path, struct stat *st) const
{
    if (!path || nio_stat(path, st) == -1)
        return 0;
    if (!S_ISSOCK(st->st_mode))
        return 0;

    time_t sec;
    long nsec;
    int hasSubSecCtime = getStatCtime(st, &sec, &nsec);
    if (sec > m_tmAppBindStart)
        return 1;
    if (sec < m_tmAppBindStart)
        return 0;
    if (!hasSubSecCtime || nsec == 0)
        return 1;
    return nsec > (long)m_usAppBindStart * 1000;
}

int LocalWorker::stillStartingApp() const
{
    if (!getConfig().getAppBindSocket() || m_tmAppBindStart == 0)
        return 0;
    if (DateTime::s_curTime - m_tmAppBindStart >= APP_BIND_SOCKET_START_GRACE)
        return 0;
    // Only keep waiting while the app process is actually alive; if it died,
    // fall through to the normal restart path instead of stalling requests.
    if (getConfig().isDetached())
    {
        if (!m_pDetached || m_pDetached->pid_info.pid < 0)
            return 0;
        if (m_pDetached->pid_info.pid == 0)
            return 1; // async start in progress, pid not known yet
        return (kill(m_pDetached->pid_info.pid, 0) == 0);
    }
    return (m_pidList && m_pidList->size() > 0);
}


// appBindSocket mode: the application bind()s the listening socket itself, so
// LiteSpeed must not pre-bind it. Make sure the directory exists.
// cannot remove socket as the socket may still in use.
int LocalWorker::prepareAppBindSocket(LocalWorkerConfig &config)
{
    const GSockAddr &addr = config.getServerAddr();
    if (addr.family() != PF_UNIX)
        return 0;
    const char *pPath = addr.getUnix();
    if (!pPath || !*pPath)
        return 0;
    char achDir[4096];
    lstrncpy(achDir, pPath, sizeof(achDir));
    char *pSlash = strrchr(achDir, '/');
    if (pSlash)
    {
        *pSlash = '\0';
        // Create the per-uid directory so the app's socket can be created in it;
        // lscgid (root, at spawn) then enforces the
        // final owner (app uid), group (server worker gid) and set-gid mode.
        // 0750 (not world-readable) for the brief window before lscgid runs.
        mkdir(achDir, 0750);    // best-effort; may already exist
    }
    return 0;
}


int LocalWorker::runOnStartUp()
{
    if (getConfig().getRunOnStartUp()
        && getConfig().getRunOnStartUp() != EXTAPP_RUNONSTART_DETACHED)
        return startEx();
    return 0;
}


int LocalWorker::startOnDemond(int force)
{
    if (!m_pidList)
        return LS_FAIL;
    int nProc = m_pidList->size();
    if ((getConfig().getRunOnStartUp()) && (nProc > 0))
        return 0;
    if (force)
    {
        if (nProc >= getConfig().getInstances())
        {
//            if ( getConfig().getInstances() > 1 )
//                return restart();
//            else
            return LS_FAIL;
        }
    }
    else
    {
        if (nProc >= getConnPool().getTotalConns())
            return 0;
        if ((nProc == 0)
            && (getConnPool().getTotalConns() > 2))     //server socket is in use.
            return 0;
    }
    return startEx();
}

static int unlockClosePidFile(int fd);

// Stop the detached instance this process last saw and remove its socket,
// under the start lock.  Every server process runs the stop paths on its own
// (connection errors, its own timer seeing a restart marker or binary change),
// so the instance may be being started, or already replaced, by another one;
// its new socket must not be removed then.  A restart request (restart marker,
// server level PHP restart) passes its time as startedBefore: an instance
// started at or after it already is the restarted one, whichever process
// started it, and is kept.  Returns 1 if stopped, 0 if left alone.
int LocalWorker::stopDetachedLocked(time_t startedBefore)
{
    // This process is starting it, and closing another descriptor of the pid
    // file below would drop the lock that start holds.
    if (m_pDetached->fd_pid_file != -1)
        return 0;
    int knownPid = m_pDetached->pid_info.pid;
    // Busy means another process is starting it; any other failure (EMFILE,
    // ...) leaves no way to tell, and stopping unlocked could remove a live
    // socket, so leave it alone in both cases.
    char pidBuf[4096];
    int fd_pid_file = openLockPidFile(getPidFileBase(pidBuf, sizeof(pidBuf)));
    if (fd_pid_file == -1)
        return 0;
    int stopped = 1;
    if (isDetachedAlreadyRunning(fd_pid_file) == 1
        && m_pDetached->pid_info.pid != knownPid)
    {
        LS_DBG_L("[%s] replaced by another process as pid: %d, keep it.",
                 getName(), m_pDetached->pid_info.pid);
        stopped = 0;
    }
    else if (startedBefore > 0 && m_pDetached->pid_info.pid > 0
             && m_pDetached->pid_info.last_modify >= startedBefore)
    {
        LS_DBG_L("[%s] pid: %d started after the restart request, keep it.",
                 getName(), m_pDetached->pid_info.pid);
        stopped = 0;
    }
    else
        killOldDetachedInstance(&m_pDetached->pid_info);
    unlockClosePidFile(fd_pid_file);
    return stopped;
}


int LocalWorker::stopDetachedWorker()
{
    if (!getConfig().isDetached())
        return -1;
    if (!m_pDetached)
        return 0;
    // A connection error disproves the same-second "running" answer even
    // when another process holds the lock and nothing is stopped here.
    m_pDetached->last_check_time = 0;
    stopDetachedLocked();
    setState(ST_NOTSTARTED);
    return 0;
}


int LocalWorker::stop()
{
    if (getConfig().isDetached() && m_pDetached)
        return -1;
    pid_t pid;
    int ret;
    PidList::iterator iter;
    if (getConnPool().getTotalConns() > 0)
        LS_NOTICE("[%s] stop worker processes", getName());
    ret = clearCurConnPool();
    removeUnixSocket();
    if (ret <= 0)
    {
        for (iter = getPidList()->begin(); iter != getPidList()->end();)
        {
            pid = (pid_t)(long)iter->first();
            iter = getPidList()->next(iter);
            killProcess(pid);
            LS_DBG_L("[%s] kill pid: %d", getName(), pid);
        }
    }
    else
    {
        if (LS_LOG_ENABLED(log4cxx::Level::DBG_LOW))
            LS_INFO("[%s] %d request being processed, kill external app later.",
                    getName(), ret);
    }
    moveToStopList();
    setState(ST_NOTSTARTED);

    return 0;
}


void LocalWorker::removeUnixSocket()
{
    const GSockAddr &addr = ((LocalWorkerConfig *)
                             getConfigPointer())->getServerAddr();
    if ((m_fdApp >= 0) && (getPidList()->size() > 0) &&
        (addr.family() == PF_UNIX))
    {
        LS_DBG_L("[%s] remove unix socket: %s", getName(),
                 addr.getUnix());
        unlink(addr.getUnix());
        close(m_fdApp);
        m_fdApp = -2;
        getConfigPointer()->altServerAddr();
    }
}


int LocalWorker::addNewProcess()
{
    if ((getConfigPointer()->getURL()) &&
        (((LocalWorkerConfig *)getConfigPointer())->getCommand()))
        return startEx();
    return 1;
}

//every 10 seconds timer
void LocalWorker::onTimer()
{
    if (m_pRestartMarker && m_pDetached && isDetachedAlreadyRunning() &&
        m_pRestartMarker->checkRestart(DateTime::s_curTime))
        restart();
    checkAndStopWorker();
}


int LocalWorker::readyToConnect()
{
    // appBindSocket detached apps bind their listening socket asynchronously, so
    // there is nothing to connect to until the app comes up. The "waiting" state
    // is simply "pid file still held open with the socket inode not yet recorded"
    // (fd_pid_file != -1 && inode == 0); finalize clears it. That is a cheap field
    // check, so getConn() can call this on every request without cost once the
    // app is up.
    if (!getConfig().getAppBindSocket() || !getConfig().isDetached()
        || !m_pDetached || m_pDetached->fd_pid_file == -1
        || m_pDetached->pid_info.inode != 0)
        return 1;
    // Still waiting. isDetachedAlreadyRunning() self-throttles the stat + kill
    // probe to once per second (via last_check_time); it finalizes the pid file
    // the moment the socket appears (clearing the waiting state above) or fails
    // fast if the app died first.
    if (isDetachedAlreadyRunning() != 2)  // 2 == still starting
        return 1;
    // Keep the request queued during the startup grace window; once it expires an
    // app that stayed alive but never bound falls through to the normal
    // connect-failure restart path. Cheap time check, no syscall.
    return DateTime::s_curTime - m_tmAppBindStart >= APP_BIND_SOCKET_START_GRACE;
}


int LocalWorker::tryRestart()
{
    if (DateTime::s_curTime - getLastRestart() > 10)
    {
        LS_NOTICE("[%s] try to fix 503 error by restarting external application",
                  getName());
        return restart();
    }
    return 0;
}


int LocalWorker::restart()
{
    setLastRestart(DateTime::s_curTime);
    clearCurConnPool();
    if ((getConfigPointer()->getURL()) &&
        (((LocalWorkerConfig *)getConfigPointer())->getCommand()))
    {
        removeUnixSocket();
        moveToStopList();
        return start();
    }
    return 1;
}


int LocalWorker::getCurInstances() const
{   return getPidList()->size();  }


// void LocalWorker::setPidList( PidList * l)
// {
//     m_pidList = l;
//     if (( l )&& !m_pidListStop )
//         m_pidListStop = new PidList();
// }


// static int workerSUExec( LocalWorkerConfig& config, int fd )
// {
//     const HttpVHost * pVHost = config.getVHost();
//     if (( !HttpGlobals::s_pSUExec )||( !pVHost ))
//         return LS_FAIL;
//     int mode = pVHost->getRootContext().getSetUidMode();
//     if ( mode != UID_DOCROOT )
//         return LS_FAIL;
//     uid_t uid = pVHost->getUid();
//     gid_t gid = pVHost->getGid();
//     if (( uid == HttpGlobals::s_uid )&&
//         ( gid == HttpGlobals::s_gid ))
//         return LS_FAIL;
//
//     if (( uid < HttpGlobals::s_uidMin )||
//         ( gid < HttpGlobals::s_gidMin ))
//     {
//         LS_INFO( "[VHost:%s] Fast CGI [%s]: suExec access denied,"
//                     " UID or GID of VHost document root is smaller "
//                     "than minimum UID, GID configured. ", pVHost->getName(),
//                     config.getName() ));
//         return LS_FAIL;
//     }
//     const char * pChroot = NULL;
//     int chrootLen = 0;
// //    if ( HttpGlobals::s_psChroot )
// //    {
// //        pChroot = HttpGlobals::s_psChroot->c_str();
// //        chrootLen = HttpGlobals::s_psChroot->len();
// //    }
//     char achBuf[4096];
//     memccpy( achBuf, config.getCommand(), 0, 4096 );
//     char * argv[256];
//     char * pDir ;
//     SUExec::buildArgv( achBuf, &pDir, argv, 256 );
//     if ( pDir )
//         *(argv[0]-1) = '/';
//     else
//         pDir = argv[0];
//     HttpGlobals::s_pSUExec->prepare( uid, gid, config.getPriority(),
//           pChroot, chrootLen,
//           pDir, strlen( pDir ), config.getRLimits() );
//     int rfd = -1;
//     int pid = HttpGlobals::s_pSUExec->suEXEC( HttpGlobals::s_pServerRoot, &rfd, fd, argv,
//                 config.getEnv()->get(), NULL );
// //    if ( pid != -1)
// //    {
// //        char achBuf[2048];
// //        int ret;
// //        while( ( ret = read( rfd, achBuf, 2048 )) > 0 )
// //        {
// //            write( 2, achBuf, ret );
// //        }
// //    }
//     if ( rfd != -1 )
//         close( rfd );
//
//     return pid;
// }


int LocalWorker::workerExec(LocalWorkerConfig &config, int fd)
{
    ServerProcessConfig &procConfig = ServerProcessConfig::getInstance();
    if (SUExec::getSUExec() == NULL)
        return LS_FAIL;
    uid_t uid;
    gid_t gid;
    const HttpVHost *pVHost = config.getVHost();
    uid = config.getUid();
    gid = config.getGid();
    if ((int)uid == -1)
        uid = procConfig.getUid();
    if ((int)gid == -1)
        gid = procConfig.getGid();

    if (pVHost)
    {
        LS_NOTICE("[LocalWorker::workerExec] VHost:%s suExec check "
                "uid %d gid %d setuidmode %d.",
                pVHost->getName(), pVHost->getUid(), pVHost->getGid(),
                pVHost->getRootContext().getSetUidMode());
    }

    if (pVHost && pVHost->getRootContext().getSetUidMode() == UID_DOCROOT)
    {
        uid = pVHost->getUid();
        gid = pVHost->getGid();
        if (procConfig.getForceGid() != 0)
            gid = procConfig.getForceGid();

        if ((uid < procConfig.getUidMin()) ||
            (gid < procConfig.getGidMin()))
        {
            if (LS_LOG_ENABLED(LOG4CXX_NS::Level::DBG_LESS))
                LS_ERROR("[VHost:%s] Fast CGI [%s]: suExec access denied,"
                        " UID or GID of VHost document root is smaller "
                        "than minimum UID, GID configured. ", pVHost->getName(),
                        config.getName());
            return LS_FAIL;
        }


        LS_INFO("[LocalWorker::workerExec] VHost:%s suExec check "
                "uid %d gid %d setuidmode %d.",
                pVHost->getName(), pVHost->getUid(), pVHost->getGid(),
                pVHost->getRootContext().getSetUidMode());
    }
    //if (( uid == HttpGlobals::s_uid )&&
    //    ( gid == HttpGlobals::s_gid ))
    //    return LS_FAIL;
    const AutoStr2 *pChroot = NULL;
    const char *pChrootPath = NULL;
    int chrootLen = 0;
    int chMode = 0;
    if (pVHost)
    {
        chMode = pVHost->getRootContext().getChrootMode();
        switch (chMode)
        {
        case CHROOT_VHROOT:
            pChroot = pVHost->getVhRoot();
            break;
        case CHROOT_PATH:
            pChroot = pVHost->getChroot();
            if (!pChroot->c_str())
                pChroot = NULL;
        }
        //Since we already in the chroot jail, do not use the global jail path
        //If start external app with lscgid, apply global chroot path,
        //  as lscgid is not inside chroot
        if (config.getStartByServer() == EXTAPP_AUTOSTART_CGID)
        {
            if (!pChroot)
                pChroot = procConfig.getChroot();
        }
        if (pChroot)
        {
            pChrootPath = pChroot->c_str();
            chrootLen = pChroot->len();
        }
    }
    char achBuf[4096];
    const char *pCommand = config.getCommand();
    if (!pCommand || memccpy(achBuf, pCommand, 0, sizeof(achBuf)) == NULL)
    {
        LS_ERROR("[LocalWorker::workerExec] Config[%s]: command is missing "
                 "or too long.", config.getName());
        return LS_FAIL;
    }
    char *argv[256];
    char *pDir ;
    SUExec::buildArgv(achBuf, &pDir, argv, 256);
    if (pDir)
        *(argv[0] - 1) = '/';
    else
        pDir = argv[0];

    LS_DBG("Check ns, pVHost: %p\n", pVHost);

    int flags = 0;
    LS_DBG("Check bwrap, cgroups, pVHost: %p\n", pVHost);
    if ((pVHost && pVHost->enableBwrap())
        || (!pVHost && HttpServerConfig::getInstance().getBwrap() == HttpServerConfig::BWRAP_ON))
    {
        flags |= LSCGID_FLAG_BWRAP;
        LS_DBG("Enabling bwrap from %s\n", pVHost ? "VHost" : "ServerConfig");
    }
    else
    {
        LS_DBG("pVHost enableBwrap: %d, procConfig.getBwrap: %d\n",
               pVHost && pVHost->enableBwrap(), HttpServerConfig::getInstance().getBwrap());

        if ((pVHost && pVHost->enableNS())
            || (!pVHost && HttpServerConfig::getInstance().getNS() == HttpServerConfig::NS_ON))
        {
            flags |= LSCGID_FLAG_NAMESPACE;
            LS_DBG("Enabling namespace from %s\n", pVHost ? "VHost" : "ServerConfig");
        }
        else
            LS_DBG("pVHost enableNS: %d, procConfig.getNS: %d\n",
                pVHost && pVHost->enableNS(), HttpServerConfig::getInstance().getNS());
    }

    if ((pVHost && pVHost->enableCGroup())
        || (!pVHost && ServerProcessConfig::getInstance().getCGroupDefault() == ServerProcessConfig::CGROUP_CONFIG_DEFAULT_ON))
    {
        LS_DBG("Enabling Cgroups from %s\n", pVHost ? "VHost" : "ServerConfig");
        flags |= LSCGID_FLAG_CGROUP;
    }

    if (config.getDropCaps())
    {
        LS_DBG("LSCGID_FLAG_DROP_CAPS is set\n");
        flags |= LSCGID_FLAG_DROP_CAPS;
    }
    SUExec::getSUExec()->prepare(uid, gid, config.getPriority(),
                                 config.getUmask(),
                                 pChrootPath, chrootLen,
                                 pDir, strlen(pDir),
                                 argv, config.getEnv()->get(),
                                 config.getRLimits(),
                                 flags, pVHost);

    LS_NOTICE("[LocalWorker::workerExec] Config[%s]: suExec uid %d gid %d cmd %s,"
            " final uid %d gid %d, flags: %d.",
            config.getName(), config.getUid(),
            config.getGid(), config.getCommand(),
            uid, gid, flags);

    int rfd = -1;
    int pid;

    pid = SUExec::getSUExec()->cgidSuEXEC(
              MainServerConfig::getInstance().getServerRoot(), &rfd, fd);

    if (pid == -1)
    {
        LS_ERROR("[LocalWorker::workerExec] Config[%s]: cgidSuEXEC failed.",
            config.getName());
    }
    if (rfd != -1)
        close(rfd);

    return pid;
}


int LocalWorker::startWorker()
{
    if (getConfig().isDetached())
        return startDetachedWorker(0);

    int fd = getfd();
//      if (m_tmResourceLimited == DateTime::s_curTime)
//         return -SC_508;
    LocalWorkerConfig &config = getConfig();
    struct stat st;
//    if (( stat( config.getCommand(), &st ) == -1 )||
//        ( access(config.getCommand(), X_OK) == -1 ))
//    {
//        LS_ERROR("Start FCGI [%s]: invalid path to executable - %s,"
//                 " not exist or not executable ",
//                config.getName(),config.getCommand() ));
//        return LS_FAIL;
//    }
//    if ( st.st_mode & S_ISUID )
//    {
//        LS_DBG_L( "Fast CGI [%s]: Setuid bit is not allowed : %s\n",
//                config.getName(), config.getCommand());
//        return LS_FAIL;
//    }
    int instances = config.getInstances();
    int cur_instances = getCurInstances();
    int new_instances = getConnPool().getTotalConns() + 2 - cur_instances;
    if (new_instances <= 0)
        new_instances = 1;
    if (instances < new_instances + cur_instances)
        new_instances = instances - cur_instances;
    if (new_instances <= 0)
        return 0;
    if (config.getAppBindSocket())
    {
        // The app creates/binds the listening socket itself; LiteSpeed only
        // connects to it by path. Do not pre-bind the socket here.
        prepareAppBindSocket(config);
        markAppBindStart();
    }
    else if (fd < 0)
    {
        fd = ExtWorker::startServerSock(&config, config.getBackLog());
        if (fd != -1)
        {
            setfd(fd);
            if (config.getServerAddr().family() == PF_UNIX)
            {
                ls_fio_stat(config.getServerAddr().getUnix(), &st);
                ServerInfo::getServerInfo()->addUnixSocket(
                    config.getServerAddr().getUnix(), &st);
            }
        }
        else
            return LS_FAIL;
    }
    int devnull = -1;
    if (config.getAppBindSocket())
    {
        // The child must not inherit a listening socket on fd 0 in this mode.
        devnull = open("/dev/null", O_RDWR);
        fd = devnull;
    }
    int i;
    for (i = 0; i < new_instances; ++i)
    {
        int pid;
        pid = workerExec(config, fd);
        if (pid > 0)
        {
            LS_NOTICE("[%s] add child process pid: %d.", getName(), pid);
            PidRegistry::add(pid, this, 0);
        }
        else
        {
            LS_ERROR("Start [%s]: failed to start the # %d of %d instances.",
                     config.getName(), i + 1, instances);
            break;
        }
    }
    if (devnull >= 0)
        close(devnull);
    return (i == 0) ? LS_FAIL : LS_OK;
}

// int LocalWorker::startOneWorker()
// {
//     int pid;
//     int fd;
// //     if (m_tmResourceLimited == DateTime::s_curTime)
// //         return -SC_508;
//     fd = getfd();
//     LocalWorkerConfig &config = getConfig();
//
//     if (fd == -1)
//     {
//         //config.altServerAddr();
//         fd = ExtWorker::startServerSock(&config, config.getBackLog());
//     }
//     pid = workerExec(config, fd);
//     if (pid != 0)
//         return processPid(pid);
//     return 0;
// }


void LocalWorker::configRlimit(RLimits *pRLimits, const XmlNode *pNode)
{
    if (!pNode)
        return;

    pRLimits->setProcLimit(
        ConfigCtx::getCurConfigCtx()->getLongValue(pNode, "procSoftLimit", 0,
                INT_MAX, 0),
        ConfigCtx::getCurConfigCtx()->getLongValue(pNode, "procHardLimit", 0,
                INT_MAX, 0));

    pRLimits->setCPULimit(
        ConfigCtx::getCurConfigCtx()->getLongValue(pNode, "CPUSoftLimit", 0,
                INT_MAX, 0),
        ConfigCtx::getCurConfigCtx()->getLongValue(pNode, "CPUHardLimit", 0,
                INT_MAX, 0));
    long memSoft = ConfigCtx::getCurConfigCtx()->getLongValue(pNode,
                   "memSoftLimit", -1, LONG_MAX, 0);
    long memHard = ConfigCtx::getCurConfigCtx()->getLongValue(pNode,
                   "memHardLimit", -1, LONG_MAX, 0);

    if ((memSoft > 0 && (memSoft < 1024 * 1024)) ||
        (memHard > 0 && (memHard < 1024 * 1024)))
    {
        LS_ERROR(ConfigCtx::getCurConfigCtx(),
                 "Memory limit is too low with %ld/%ld",
                 memSoft, memHard);
    }
    else
        pRLimits->setDataLimit(memSoft, memHard);
}

void LocalWorker::setRestartMarker(const char* path, int reset_me_path_pos)
{
    if (path && *path == '/')
    {
        if (m_pRestartMarker)
        {
            if (m_pRestartMarker->isSamePath(path))
                return;
            delete m_pRestartMarker;
        }
        m_pRestartMarker = new RestartMarker(path);
        m_pRestartMarker->set_lsapi_reset_me_path_pos(reset_me_path_pos);
        m_pRestartMarker->checkRestart(time(NULL));
    }
}




bool LocalWorker::serverLevelRestartPhp()
{
    return (getConfig().isPhpHandler() && m_pDetached
            && m_pDetached->pid_info.last_modify < s_tmRestartPhp);
}


void LocalWorker::checkAndStopWorker()
{
    int s = 0;
    // Every server process sees the restart request on its own timer, the
    // first one restarts the application; the others must not stop the
    // instance it started, see stopDetachedLocked().
    time_t startedBefore = 0;
    if (getState() == ST_GOOD && m_pRestartMarker)
    {
        if (m_pRestartMarker->checkRestart(DateTime::s_curTime))
            startedBefore = m_pRestartMarker->getLastReset();
        else if (serverLevelRestartPhp())
            startedBefore = s_tmRestartPhp;
        if (startedBefore)
        {
            LS_INFO("[%s] detect restart request, stopping ...", getName());
            s = 1;
        }
    }

    if (getState() == ST_GOOD && m_pDetached && m_pDetached->pid_info.pid > 0)
    {
        if (detectBinaryChange())
        {
            LS_INFO("[%s] detected binary change [%s], stopping ...",
                    getName(),
                    ((LocalWorkerConfig *)getConfigPointer())->getCommand());
            s = 2;
        }
    }

    if (!s)
    {
        if (m_forceStop)
        {
            m_forceStop = 0;
            LS_INFO("[%s] force stop requested, stopping ...", getName());
            s = 2;
        }
        else
            return;
    }
    if (getConfig().isDetached())
    {
        if (m_pDetached && (s == 2 ||
            (m_pDetached->pid_info.pid > 0
            && DateTime::s_curTime - m_pDetached->last_stop_time > 60)))
        {
            m_pDetached->last_stop_time = DateTime::s_curTime;
            // Binary change and force stop replace whatever runs now.
            stopDetachedLocked(s == 2 ? 0 : startedBefore);
        }
    }
    else
    {
        stop();
    }
}



static int lockFile(int fd, short lockType)
{
    int ret;
    struct flock lock;
    lock.l_type = lockType;
    lock.l_start = 0;
    lock.l_whence = SEEK_SET;
    lock.l_len = 0;
    while (1)
    {
        ret = fcntl(fd, F_SETLK, &lock);
        if ((ret == -1) && (errno == EINTR))
            continue;
        if (ret == 0)
            return ret;
        int err = errno;
        lock.l_pid = 0;
        if (fcntl(fd, F_GETLK, &lock) == 0 && lock.l_pid > 0)
            ret = lock.l_pid;
        errno = err;
        return ret;
    }
}


// Path the detached pid lock file is based on (callers append ".pid"). In
// app-bind mode the socket lives in an app-owned per-uid subdirectory, so we
// keep the pid file one level up in the server-owned parent directory, where the
// app uid cannot unlink or forge it. The socket basename (<vhost>_<app>.sock) is
// globally unique, so it stays unique in the parent. Returns buf (the rewritten
// path) or, for the normal case / on any unexpected shape, the socket path.
const char *LocalWorker::getPidFileBase(char *buf, int len)
{
    const char *sock = getConfig().getServerAddr().getUnix();
    if (!getConfig().getAppBindSocket() || !sock || !*sock)
        return sock;
    const char *name = strrchr(sock, '/');          // "/<vhost>_<app>.sock"
    if (!name || name == sock)
        return sock;
    int dirLen = (int)(name - sock);                // ".../<uid>"
    char dir[4096];
    if (dirLen <= 0 || dirLen >= (int)sizeof(dir))
        return sock;
    memcpy(dir, sock, dirLen);
    dir[dirLen] = '\0';
    char *parent = strrchr(dir, '/');               // "/<uid>"
    if (!parent || parent == dir)
        return sock;
    *parent = '\0';                                 // dir = parent directory
    snprintf(buf, len, "%s%s", dir, name);          // parent + "/<name>.sock"
    return buf;
}


int LocalWorker::openLockPidFile(const char *pSocketPath)
{
    char bufPidFile[4096];
    snprintf(bufPidFile, sizeof(bufPidFile), "%s.pid",
             pSocketPath);
    // No O_TRUNC: the file is opened before the lock is tried, truncating it
    // would wipe the record of a process that holds the lock.  The record is
    // rewritten in place at offset 0.  Read access lets the lock holder
    // re-check the record through this descriptor.
    int fd = nio_open(bufPidFile, O_RDWR | O_CREAT | O_NOFOLLOW, 0644);
    if (fd == -1)
    {
        int err = errno;
        LS_NOTICE("[%s]: Failed to open pid file [%s]: %s",
                 getName(), bufPidFile, strerror(errno));
        errno = err;
        return -1;
    }
    int ret;
    if ((ret = lockFile(fd, F_WRLCK)) != 0)
    {
        int err = errno;
        // Busy while another server process starts the application, which
        // every connection attempt meanwhile runs into.
        if (err == EAGAIN || err == EACCES)
            LS_DBG_L("[%s]: pid file [%s] is locked by PID: %d",
                     getName(), bufPidFile, ret);
        else
            LS_NOTICE("[%s]: Failed to lock pid file [%s]: %s, locked by PID: %d",
                      getName(), bufPidFile, strerror(errno), ret);
        close(fd);
        errno = err;
        return -1;
    }
    LS_INFO("[%s]: locked pid file [%s].", getName(), bufPidFile);
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    return fd;
}


static int unlockClosePidFile(int fd)
{
    lockFile(fd, F_UNLCK);
    close(fd);
    return 0;
}


int LocalWorker::processPid(int pid, const char * path)
{
    if (pid > 0)
    {
        const char *pLogId = getName();
        if (getConfig().getRunOnStartUp() != EXTAPP_RUNONSTART_DAEMON
            && !getConfig().isDetached())
        {
            //if ( getConfig().getStartByServer() == EXTAPP_AUTOSTART_CGID )
            //    addPid( pid );
            //else
            PidRegistry::add(pid, this, 0);
        }
        LS_NOTICE("[%s] add child process pid: %d", pLogId, pid);
        if (getConfig().isDetached())
        {
            m_pDetached->pid_info.pid = pid;
            if (getConfig().getAppBindSocket())
            {
                struct stat st;
                if (appBindSocketReady(path, &st))
                    saveDetachedPid(m_pDetached->fd_pid_file,
                                    &m_pDetached->pid_info, path, &st);
                else
                    saveDetachedPid(m_pDetached->fd_pid_file,
                                    &m_pDetached->pid_info, NULL);
            }
            else
                saveDetachedPid(m_pDetached->fd_pid_file,
                                &m_pDetached->pid_info, path);
        }

    }
    else
    {

        if (pid <= -600)
            pid = -SC_500;
        if (pid < -100)
            pid = -HttpStatusCode::getInstance().codeToIndex(-pid);
        LS_ERROR("[%s]: Failed to start one instance. pid: %d %s",
                 getName(), pid, (pid == -SC_508) ? "Resource limit reached!" : "");
        if (pid == -SC_508)
            m_tmResourceLimited = DateTime::s_curTime;
        if (getConfig().isDetached())
            setState(ST_NOTSTARTED);
    }
    if (getConfig().isDetached() && (pid < 0 || m_pDetached->pid_info.inode != 0))
    {
        if (m_pDetached->fd_pid_file != -1)
        {
            unlockClosePidFile(m_pDetached->fd_pid_file);
            LS_INFO("[%s]: unlocked pid file [%s.pid].",
                    getName(), getConfig().getServerAddr().getUnix());
            m_pDetached->fd_pid_file = -1;
        }
    }
    return pid;
}


#define DETACHED_PIDINFO_MIN_SIZE 24
bool LocalWorker::loadDetachedPid(int fd, DetachedPidInfo_t *detached_pid)
{
    memset((void *) detached_pid, 0, sizeof(*detached_pid));
    return pread(fd, detached_pid, sizeof(DetachedPidInfo_t), 0)
            >= DETACHED_PIDINFO_MIN_SIZE;
}


void LocalWorker::saveDetachedPid(int fd, DetachedPidInfo_t *detached_pid,
                                  const char *path, const struct stat *pStat)
{
    struct stat st;
    if (!pStat && path && stat(path, &st) == 0)
        pStat = &st;
    if (pStat)
    {
        detached_pid->inode = pStat->st_ino;
        detached_pid->last_modify = pStat->st_mtime;
    }

    const char *bin_path = ((LocalWorkerConfig *)getConfigPointer())->getCommand();
    if (bin_path && nio_stat(bin_path, &st) == 0)
        detached_pid->bin_last_mod = st.st_mtime;
    pwrite(fd, detached_pid, sizeof(DetachedPidInfo_t), 0);
}

bool LocalWorker::detectBinaryChange()
{
    struct stat st;
    const char *bin_path = ((LocalWorkerConfig *)getConfigPointer())->getCommand();
    if (bin_path && nio_stat(bin_path, &st) == 0)
    {
        if (m_pDetached->pid_info.bin_last_mod != st.st_mtime)
            return true;
    }
    return false;
}


void LocalWorker::removeOldDetachedSocket()
{
    if (getConfig().getAppBindSocket())
    {
        LS_DBG_L("[%s] leave app-managed unix socket in place: %s",
                 getName(), getConfig().getServerAddr().getUnix());
        return;
    }
    LS_INFO("[%s] remove unix socket for detached process: %s",
            getName(), getConfig().getServerAddr().getUnix());
    unlink( getConfig().getServerAddr().getUnix() );
}


void LocalWorker::killOldDetachedInstance(DetachedPidInfo_t *detached_pid)
{
    LS_INFO("[%s] kill current detached process: %d",
            getName(), m_pDetached->pid_info.pid);
    // Drop the same-second "running" answer, a restart right after this must
    // start a new instance; the pid stays for the cleanup below.
    m_pDetached->last_check_time = 0;
    removeOldDetachedSocket();
    int pid = detached_pid->pid;
    if (pid <= 1)
        return;
    PidRegistry::addMarkToStop(pid, KILL_TYPE_TERM,
                                m_pDetached->pid_info.last_modify);
    //NOTE: do not do this, let server detect pid change then react.
    //      otherwise, when under resource limit cannot start again,
    //      cause more downtime, and not able to recover.
    //detached_pid->pid = -1;
}



// App-bind mode: count a start that ended before the application bound its
// socket.  The count is kept in the pid file (DetachedPidInfo::reserved), so
// every server process backs off the same start loop; a start that binds
// resets it.  Called with the pid file locked by this process.
void LocalWorker::recordAppBindEarlyExit()
{
    DetachedPidInfo_t &info = m_pDetached->pid_info;
    if (info.reserved < 0xffff)
        ++info.reserved;
    info.pid = -1;
    info.inode = 0;
    pwrite(m_pDetached->fd_pid_file, &info, sizeof(info), 0);
    if (info.reserved >= APP_BIND_EARLY_EXIT_MAX)
        LS_NOTICE("[%s]: application did not bind its socket in %u starts in "
                  "a row, hold back restarting it for %d seconds.", getName(),
                  info.reserved, appBindBackoffSecs(info.reserved));
}


// App-bind mode, with the pid file locked: the seconds left before starting
// the application again, after too many starts in a row ended before it bound
// its socket.  The pid file was last written when the last one ended.  A
// restart requested after that (restart marker) does not wait.
int LocalWorker::appBindStartBackoff(int fdLocked, uint32_t *earlyExits)
{
    DetachedPidInfo_t info;
    struct stat st;
    *earlyExits = 0;
    if (!loadDetachedPid(fdLocked, &info) || info.inode != 0)
        return 0;
    *earlyExits = info.reserved;
    if (info.reserved < APP_BIND_EARLY_EXIT_MAX || fstat(fdLocked, &st) == -1)
        return 0;
    if (m_pRestartMarker && m_pRestartMarker->getLastReset() >= st.st_mtime)
        return 0;
    long wait = (long)st.st_mtime + appBindBackoffSecs(info.reserved)
                - (long)DateTime::s_curTime;
    return (wait > 0) ? (int)wait : 0;
}


int LocalWorker::isDetachedAlreadyRunning(int fdLocked)
{
    char bufPidFile[4096];
    int ret;
    if (m_pDetached)
    {
        // App-bind mode: the socket is bound by the application after it is
        // spawned, so at spawn time the pid file was left open/locked with the
        // socket inode not yet recorded (inode == 0). Poll here (driven from the
        // per-second connection-retry path via readyToConnect(), and from
        // onTimer) to either:
        //   - finalize once the socket appears: record its inode/mtime and
        //     release the pid file, so the normal "already running" check below
        //     applies from then on; or
        //   - fail fast if the application exited before binding its socket:
        //     release the pid file and report not-running so it can be restarted
        //     immediately instead of waiting out the startup grace window.
        if (m_pDetached->fd_pid_file != -1
            && getConfig().getAppBindSocket()
            && m_pDetached->pid_info.inode == 0)
        {
            // The stat + kill probe below is relatively costly and this is polled
            // from the connect path on every request; run it at most once per
            // second and report the cached "still starting" in between.
            if (m_pDetached->last_check_time == DateTime::s_curTime)
                return 2;
            m_pDetached->last_check_time = DateTime::s_curTime;

            int pid = m_pDetached->pid_info.pid;
            const char *sockPath = getConfig().getServerAddr().getUnix();
            struct stat st;
            if (appBindSocketReady(sockPath, &st))
            {
                m_pDetached->pid_info.reserved = 0;
                saveDetachedPid(m_pDetached->fd_pid_file,
                                &m_pDetached->pid_info, sockPath, &st);
                unlockClosePidFile(m_pDetached->fd_pid_file);
                m_pDetached->fd_pid_file = -1;
                LS_INFO("[%s]: detached application socket [%s] is ready, "
                        "pid: %d.", getName(), sockPath, pid);
                return 1;
            }
            if (pid > 0 && kill(pid, 0) == -1 && errno == ESRCH)
            {
                LS_NOTICE("[%s]: detached application (pid: %d) exited before "
                          "binding its socket, allow restart.", getName(), pid);
                recordAppBindEarlyExit();
                unlockClosePidFile(m_pDetached->fd_pid_file);
                m_pDetached->fd_pid_file = -1;
                m_pDetached->pid_info.pid = -1;
                return 0;
            }
            // Still running but never bound: nothing would ever connect to
            // it, and this process would hold the start lock until it exits.
            if (DateTime::s_curTime - m_tmAppBindStart
                >= APP_BIND_SOCKET_START_GRACE)
            {
                LS_NOTICE("[%s]: detached application (pid: %d) did not bind "
                          "its socket [%s] in %d seconds, stop it.", getName(),
                          pid, sockPath, APP_BIND_SOCKET_START_GRACE);
                if (pid > 1)
                    killOldDetachedInstance(&m_pDetached->pid_info);
                recordAppBindEarlyExit();
                unlockClosePidFile(m_pDetached->fd_pid_file);
                m_pDetached->fd_pid_file = -1;
                m_pDetached->pid_info.pid = -1;
                return 0;
            }
            LS_DBG_L("[%s] app-bind socket not ready yet, still starting.",
                     getName());
            return 2;
        }
        // The cached answer is only for unlocked callers; one holding the
        // lock must see what another process may have just published.
        if (fdLocked == -1
            && m_pDetached->last_check_time == DateTime::s_curTime
            && m_pDetached->pid_info.pid > 0)
        {
            LS_DBG_L("[%s] is running as pid: %d.",
                     getName(), m_pDetached->pid_info.pid);
            return 1;
        }
        else if (m_pDetached->fd_pid_file != -1) //starting
        {
            LS_DBG_L("[%s] is starting up by current process.", getName());
            return 2;
        }
    }

    const GSockAddr &service_addr = getConfig().getServerAddr();
    if (service_addr.family() != PF_UNIX)
        return -1;

    struct stat st;
    if (nio_stat(service_addr.getUnix(), &st) == -1)
        return -1;

    // Closing any descriptor of the pid file drops this process's fcntl()
    // lock on it, so a caller holding the lock passes its descriptor.
    int fd = fdLocked;
    if (fd == -1)
    {
        char pidBuf[4096];
        snprintf(bufPidFile, sizeof(bufPidFile), "%s.pid",
                 getPidFileBase(pidBuf, sizeof(pidBuf)));
        fd = open(bufPidFile, O_RDONLY | O_NONBLOCK);
        if (fd == -1)
            return -1;
    }

    if (!m_pDetached)
        m_pDetached = new DetachedProcess_t();
    ret = loadDetachedPid(fd, &m_pDetached->pid_info);
    if (fd != fdLocked)
        close(fd);
    if (ret != 1)
    {
        m_pDetached->pid_info.pid = -1;
        return -1;
    }
    if (m_pDetached->pid_info.pid > 0
        && m_pDetached->pid_info.inode == st.st_ino
        && m_pDetached->pid_info.last_modify == st.st_mtime)
    {
        ret = kill(m_pDetached->pid_info.pid, 0);
        if (ret == 0 || errno != ESRCH)
            return 1;
    }
    m_pDetached->pid_info.pid = -1;
    return 0;
}


// return 0    start in progress
// return > 0  started/already running
// return < 0  something wrong, cannot start
//             can be `-HTTP_Status_Code`

int LocalWorker::startDetachedWorker(int force)
{
    int pid;
    int fd;
    int ret;
    int stopPid = -1;
    if (m_tmResourceLimited == DateTime::s_curTime)
        return -SC_508;

    ret = isDetachedAlreadyRunning();
    if (ret == 1)
    {
        if (!force && m_pRestartMarker)
        {
            if (m_pRestartMarker->getLastReset()
                > m_pDetached->pid_info.last_modify)
                force = 1;
        }
        // Stopped below, once the lock shows no other process replaced it.
        if (force || serverLevelRestartPhp())
            stopPid = m_pDetached->pid_info.pid;
        else
            return 1;
    }
    else if (ret == 2)
        return 0;

    LocalWorkerConfig &config = getConfig();
    const GSockAddr &service_addr = config.getServerAddr();
    // For app-bind mode the socket lives in an app-owned per-uid subdirectory;
    // ensure that directory exists for the socket (lscgid enforces its final
    // ownership/mode at spawn). The pid lock file itself stays in the
    // server-owned parent directory (getPidFileBase) so the app cannot tamper
    // with it.
    if (config.getAppBindSocket())
        prepareAppBindSocket(config);
    char pidBuf[4096];
    const char *pidBase = getPidFileBase(pidBuf, sizeof(pidBuf));
    int fd_pid_file = openLockPidFile(pidBase);
    if (fd_pid_file == -1)
    {
        // The kernel drops an fcntl() lock when its holder closes the file or
        // exits, so a busy lock means another server process is starting the
        // application right now.  Never break it: that process has already
        // bound the socket path and is waiting for lscgid, a second start
        // would replace its socket and leave its instance unreachable.
        if (errno == EAGAIN || errno == EACCES)
        {
            LS_DBG_L("[%s] is starting up by another process.", getName());
            // App-bind mode: that process holds the lock until the app binds
            // its socket, connects meanwhile fail with ENOENT/ECONNREFUSED.
            // Let stillStartingApp() queue them here too, not restart and 503.
            if (config.getAppBindSocket())
            {
                if (!m_pDetached)
                    m_pDetached = new DetachedProcess();
                m_pDetached->pid_info.pid = 0;
                markAppBindStart();
            }
            return 0;
        }
        LS_ERROR("[%s]: Failed to lock pid file for [%s]: %s",
                 getName(), service_addr.getUnix(), strerror(errno));
        return -1;
    }

    // Another server process may have finished a start between the check
    // above and taking the lock; one that is not the instance to stop is the
    // one to use.
    if (isDetachedAlreadyRunning(fd_pid_file) == 1)
    {
        if (m_pDetached->pid_info.pid != stopPid)
        {
            unlockClosePidFile(fd_pid_file);
            LS_DBG_L("[%s] started by another process as pid: %d.",
                     getName(), m_pDetached->pid_info.pid);
            return 1;
        }
        killOldDetachedInstance(&m_pDetached->pid_info);
    }

    uint32_t earlyExits = 0;
    if (config.getAppBindSocket())
    {
        int wait = appBindStartBackoff(fd_pid_file, &earlyExits);
        if (wait > 0)
        {
            unlockClosePidFile(fd_pid_file);
            // Nothing is starting: drop the "being started" mark (pid 0) a
            // busy lock left, or stillStartingApp() keeps the requests of
            // this process queued through the whole backoff.
            if (m_pDetached)
                m_pDetached->pid_info.pid = -1;
            LS_DBG_L("[%s] application keeps ending before binding its socket, "
                     "start it again in %d seconds.", getName(), wait);
            return -SC_503;
        }
    }

    removeOldDetachedSocket();

    if (config.getAppBindSocket())
    {
        // The app bind()s its own listening socket; LiteSpeed connects to it by
        // path. Do not pre-bind (the per-uid dir was already prepared above),
        // and hand the child /dev/null on fd 0 instead of a listening socket.
        markAppBindStart();
        fd = open("/dev/null", O_RDWR);
    }
    else
    {
        ret = CoreSocket::listen(service_addr, config.getBackLog(), &fd,
                                 LS_SOCK_NODELAY, -1, -1);
        if (fd == -1)
        {
            LS_ERROR("[%s]: Failed to listen socket [%s]: %s",
                     getName(), service_addr.getUnix(), strerror(errno));
            unlockClosePidFile(fd_pid_file);
            return -1;
        }
        fcntl(fd, F_SETFD, FD_CLOEXEC);
    }

    if (!m_pDetached)
        m_pDetached = new DetachedProcess();
    m_pDetached->fd_pid_file = fd_pid_file;
    m_pDetached->last_check_time = DateTime::s_curTime;
    m_pDetached->pid_info = DetachedPidInfo_t();
    m_pDetached->pid_info.reserved = earlyExits;
    if (config.getAppBindSocket())
        saveDetachedPid(fd_pid_file, &m_pDetached->pid_info, NULL);
    else
        saveDetachedPid(fd_pid_file, &m_pDetached->pid_info,
                        service_addr.getUnix());


    pid = workerExec(config, fd);
    // SCM_RIGHTS gives lscgid its own descriptor; do not retain the listener
    // (or, in app-bind mode, /dev/null).
    close(fd);
    if (pid != 0)
    {
        ret = processPid(pid, service_addr.getUnix());
        return ret;
    }
    else
    {
        LS_DBG_L("[%s] async exec in background.", getName());
        m_pDetached->pid_info.pid = 0;
    }
    return 0;
}


int LocalWorker::generateResetAppsJson(AutoBuf *buf, int *did)
{
    int guarantee_size = 1024;
    if (!m_pRestartMarker)
        return 0;
        
    if (!buf->size())
        guarantee_size = 8192;
    if (buf->guarantee(guarantee_size))
    {
        LS_ERROR("Insufficent memory creating reset apps list");
        return -1;
    }
    if (!buf->size())
    {
        memcpy(buf->end(), "{\n", 2);
        buf->used(2);
    }
    else
    {
        int total = -2; // Remove JSON termination
        if (*did)
            total -= 6; // Remove list termination too
        buf->used(total);
        *(buf->end()) = 0;
        LS_DBG("ResetAppsJson: Remove JSON suffix (total: %d, len: %ld): %s", total, buf->end() - buf->begin(), buf->begin());
    }
    int len = ls_snprintf(buf->end(), 1024,
                          "%s"
                          "        \"%s\"\n"
                          "    ]\n}",
                          !*did ? "    \"reset_list\":\n    [\n" : ",\n",
                          m_pRestartMarker->getMarkerPath()->c_str());
    buf->used(len);
    LS_DBG("ResetAppsJson: %s", buf->begin());
    *did = 1;
    return 0;    
}


bool RestartMarker::isSamePath(const char* path)
{
    return strcmp(path, m_markerPath.c_str()) == 0;
}


bool RestartMarker::checkRestart(time_t now)
{
    bool ret = false;
    if ( now == m_lastCheck)
        return false;
    if (m_markerPath.c_str())
    {
        struct stat st;
        if (stat(m_markerPath.c_str(), &st) == 0)
        {
            if (st.st_mtime != m_lastmod)
            {
                m_lastmod = st.st_mtime;
                ret = (m_lastCheck != -1);
            }
        }
        if (!ret && m_lsapi_reset_me_path_pos > 0)
        {
            char reset_me_path[PATH_MAX];
            snprintf(reset_me_path, PATH_MAX, "%.*smod_lsapi_reset_me",
                     m_lsapi_reset_me_path_pos, m_markerPath.c_str());
            if (stat(reset_me_path, &st) == 0)
            {
                if (st.st_mtime != m_lastmod_reset_me)
                {
                    m_lastmod_reset_me = st.st_mtime;
                    ret = (m_lastCheck != -1);
                }
            }

        }
    }
    m_lastCheck = now;
    return ret;
}
