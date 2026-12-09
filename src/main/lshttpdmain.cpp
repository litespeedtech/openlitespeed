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
#include "lshttpdmain.h"
#include "workervault.h"
#include "workerstoredirs.h"

#include <adns/adns.h>
#include <edio/iouring.h>
#include <edio/linuxaio.h>
#include <edio/lsposixaioreq.h>
#include <http/httpaiosendfile.h>
#include <http/httplog.h>
#include <http/httpserverconfig.h>
#include <http/httpserverversion.h>
#include <http/httpsignals.h>
#include <http/serverprocessconfig.h>
#include <http/stderrlogger.h>
#include <http/useacme.h>
#include <log4cxx/logger.h>
#include <log4cxx/logrotate.h>
#include <lsiapi/lsiapihooks.h>
#include <lsiapi/modulehandler.h>
#include <lsr/ls_time.h>
#include <lsr/ls_odc.h>
#include <lsr/ls_fileio.h>
#include <lsr/ls_strtool.h>
#include <main/configctx.h>
#include <main/httpserver.h>
#include <main/httpconfigloader.h>
#include <main/mainserverconfig.h>
#include <main/plainconf.h>
#include <main/serverinfo.h>
#include <main/serverodc.h>
#include <quic/quicengine.h>
#include <shm/lsshmpool.h>
#include <socket/coresocket.h>
#include <util/datetime.h>
#include <util/daemonize.h>
#include <util/emailsender.h>
#include <util/gpath.h>
#include <util/pcutil.h>
#include <util/stringlist.h>
#include <util/signalutil.h>
#include <util/vmembuf.h>
#include <util/httpfetch.h>
#include <socket/gsockaddr.h>
#include <edio/evtcbque.h>

#if defined(linux) || defined(__linux) || defined(__linux__) || defined(__gnu_linux__)
//For non-linux, we do not need this include file
#else
#include <sys/sysctl.h>
#endif

#include <extensions/cgi/cgidworker.h>
#include <extensions/registry/extappregistry.h>
#include <openssl/crypto.h>
#include <assert.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <signal.h>
#include <stdio.h>
#include <pwd.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <config.h>
#include <sys/stat.h>

#define GRACEFUL_PID_FILE   DEFAULT_TMP_DIR "/graceful.pid"
#define CORE_DUMP_DIR       DEFAULT_TMP_DIR "/swap"
#define CORE_ARCHIVE_DIR    DEFAULT_TMP_DIR "/bak_core"

static WorkerVault s_workerVault;

static int prepareWorkerVault(WorkerVault &container, bool validateOnly)
{
    MainServerConfig &config = MainServerConfig::getInstance();
    const char *root = config.getServerRoot();
    int rootLen = strlen(root);
    while (rootLen > 1 && root[rootLen - 1] == '/') --rootLen;
    AutoStr2 policy(root, rootLen), storage(root, rootLen);
    policy.append("/conf/worker_vault.conf", sizeof("/conf/worker_vault.conf") - 1);
    storage.append("/lsns/worker", sizeof("/lsns/worker") - 1);
    // lsadm already controls server configuration. It must not be the worker UID.
    uid_t owner = 0;
    struct passwd *admin = getpwnam("lsadm");
    if (admin && admin->pw_uid != ServerProcessConfig::getInstance().getWrkUid())
        owner = admin->pw_uid;
    if (container.prepare(policy.c_str(),
                          storage.c_str(), validateOnly, owner,
                          ServerProcessConfig::getInstance().getWrkUid()))
    {
        LS_ERROR("[Worker vault] %s", container.error());
        if (config.getConfTestMode())
        {
            fprintf(stderr, "[ERROR] [Worker vault] %s\n", container.error());
            // init() returns early here, bypassing normal -t log cleanup.
            unlink(TEST_CONF_LOG);
        }
        return LS_FAIL;
    }
    LS_INFO("[Worker vault] %s", container.report());
    return 0;
}


/***
 * Do not change the below format, it will be set correctly while packing the code
 */
#define BUILDTIME  "built: Wed Dec  9 20:34:00 UTC 2026"

static const char s_pVersionFull[] = "LiteSpeed/" PACKAGE_VERSION
        " Open (" LS_MODULE_VERSION_INFO_ONELINE ") BUILD (" BUILDTIME ")";
static const char *getVersionFull() {   return s_pVersionFull;  }

#define GlobalServerSessionHooks (LsiApiHooks::getServerSessionHooks())

static int  s_iRunning = 0;
static long s_tmDelayShutdown = 0;
static long s_tmGraceful = 0;
char *argv0 = NULL;
static int s_iCpuCount = 1;

LshttpdMain::LshttpdMain()
    : m_pServer(NULL)
    , m_pBuilder(NULL)
    , m_pid(0)
    , m_noDaemon(0)
    , m_noCrashGuard(0)
    , m_iConfTestMode(0)
    , m_pProcState(NULL)
    , m_curChildren(0)
    , m_fdAdmin(-1)
    , m_fdCmd(-1)
    , m_btCollectorPid(0)
{
    m_pServer = &HttpServer::getInstance();

#ifndef IS_LSCPD
    m_pBuilder = new HttpConfigLoader();
#endif
}


LshttpdMain::~LshttpdMain()
{
    if (HttpServerConfig::getInstance().getChildren() >= 32)
        free(m_pProcState);
    if (m_pBuilder)
        delete m_pBuilder;
}


int LshttpdMain::forkTooFreq()
{
    LS_WARN("[AutoRestarter] forking too frequently, suspend for a while!");
    return 0;
}


int LshttpdMain::preFork()
{
    LS_DBG_L("[AutoRestarter] prepare to fork new child process to handle request!");

    if (GlobalServerSessionHooks->isEnabled(LSI_HKPT_MAIN_PREFORK))
        GlobalServerSessionHooks->runCallbackNoParam(LSI_HKPT_MAIN_PREFORK, NULL);
    return 0;
}


int LshttpdMain::forkError(int err)
{
    return 0;
}


int LshttpdMain::postFork(pid_t pid)
{
    LS_NOTICE("[AutoRestarter] new child process with pid=%d is forked!",
              pid);
    return 0;
}


int LshttpdMain::childExit(pid_t ch_pid, int stat)
{
    LS_NOTICE("[AutoRestarter] child process with pid=%d exited with status=%d!",
              ch_pid, stat);
    if (stat != 100)
        return 0;
    return 0;
}


static int isCoreFile(int fd, const char *name)
{
    struct stat st;
    return strncmp(name, "core", 4) == 0
           && fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW) == 0
           && S_ISREG(st.st_mode);
}


static void archiveCoreFiles()
{
    int parentFd = open(DEFAULT_TMP_DIR,
                        O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (parentFd == -1)
        return;
    int coreFd = openat(parentFd, "swap",
                        O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (coreFd == -1)
    {
        close(parentFd);
        return;
    }
    if (mkdirat(parentFd, "bak_core", 0700) == -1 && errno != EEXIST)
    {
        close(coreFd);
        close(parentFd);
        return;
    }
    int bakFd = openat(parentFd, "bak_core",
                       O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (bakFd == -1)
    {
        LS_WARN("Cannot open core backup directory: %s", strerror(errno));
        close(coreFd);
        close(parentFd);
        return;
    }
    if ((getuid() == 0 && fchown(bakFd, 0, 0) == -1)
        || fchmod(bakFd, 0700) == -1)
    {
        LS_WARN("Cannot secure core backup directory: %s", strerror(errno));
        close(bakFd);
        close(coreFd);
        close(parentFd);
        return;
    }

    DIR *dir = fdopendir(dup(bakFd));
    if (dir)
    {
        struct dirent *entry;
        int count = 0;
        while ((entry = readdir(dir)) != NULL)
            if (isCoreFile(bakFd, entry->d_name))
                ++count;
        if (count >= 5)
        {
            rewinddir(dir);
            while ((entry = readdir(dir)) != NULL)
                if (isCoreFile(bakFd, entry->d_name))
                    unlinkat(bakFd, entry->d_name, 0);
        }
        closedir(dir);
    }

    dir = fdopendir(dup(coreFd));
    if (dir)
    {
        struct dirent *entry;
        while ((entry = readdir(dir)) != NULL)
        {
            if (!isCoreFile(coreFd, entry->d_name))
                continue;
            if (renameat(coreFd, entry->d_name,
                         bakFd, entry->d_name) == -1)
                LS_WARN("Failed to archive core file %s: %s",
                        entry->d_name, strerror(errno));
            else if (!isCoreFile(bakFd, entry->d_name))
                unlinkat(bakFd, entry->d_name, 0);
        }
        closedir(dir);
    }
    close(bakFd);
    close(coreFd);
    close(parentFd);
}


int LshttpdMain::childSignaled(pid_t pid, int signal, int coredump)
{
    static char pCoreFile[2][30] =
    {
        "no core file is created",
        "a core file is created"
    };
    LS_NOTICE("[AutoRestarter] child process with pid=%d received signal=%d, %s!",
              (int)pid, signal, pCoreFile[ coredump != 0 ]);
    //cleanUp();

#if 1
    LS_NOTICE("[***] will create core file.");
//#ifdef LS_ENABLE_DEBUG
//    LS_NOTICE("[*****] Debug version running, will create core file.");
    //We are in middle of graceful shutdown, do not restart another copy
    SendCrashNotification(pid, signal, coredump, pCoreFile[coredump != 0]);
#else

    AutoStr2 sCmd;
    sCmd.setStr(MainServerConfig::getInstance().getServerRoot());
    sCmd.append("/admin/misc/testbeta.sh", 23);
    static time_t upLastCheckingTm = 0;
    //Flag exist and less than 1 day
    if (upLastCheckingTm + 86400 > DateTime::s_curTime ||
        access(sCmd.c_str(), F_OK) == -1)
    {
        LS_NOTICE("[*****] non-Debug version running and ols updating, will create core file.");
        //We are in middle of graceful shutdown, do not restart another copy
        SendCrashNotification(pid, signal, coredump, pCoreFile[coredump != 0]);
    }
    else
    {
        upLastCheckingTm = DateTime::s_curTime;

        coredump = 0;
        //Since it is not DEBUG version, I will download the DEBUG version to run.
        const char *pVer = PACKAGE_VERSION;
        sCmd.append(" -d ", 4);
        sCmd.append(pVer, strlen(pVer));

        LS_NOTICE("[*****] non-debug version running, run cmd \"%s\".",
                sCmd.c_str());

        if (fork() == 0)  // run it in child process
            ::system(sCmd.c_str());
    }
#endif

    if (coredump)
        archiveCoreFiles();
    return 0;
}


#define STACK_BT_TIMEOUT    30

static const char *findGdbPath()
{
    static const char *s_gdbPaths[] =
    {   "/usr/bin/gdb", "/usr/local/bin/gdb", "/bin/gdb", NULL  };
    // Running as root: never resolve GDB through the inherited PATH.
    const char *pGDB = MainServerConfig::getInstance().getGDBPath();
    if (pGDB && *pGDB == '/' && access(pGDB, X_OK) == 0)
        return pGDB;
    for (const char **p = s_gdbPaths; *p; ++p)
    {
        if (access(*p, X_OK) == 0)
            return *p;
    }
    return NULL;
}


static int collectChildStackBt(pid_t pid, const char *pGdb,
                               const char *output_file)
{
    // Inherited watchdog handlers only set flags; restore the defaults so
    // the collector can be stopped and can wait for its own GDB child.
    static const int s_sigs[] =
    {   SIGCHLD, SIGTERM, SIGINT, SIGHUP, SIGALRM, SIGUSR1, SIGUSR2   };
    for (const int *p = s_sigs; p < s_sigs + sizeof(s_sigs) / sizeof(int);
         ++p)
        signal(*p, SIG_DFL);

    int fd = open(output_file, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW,
                  0600);
    if (fd == -1)
    {
        LS_ERROR("[Worker diagnostics] Cannot open %s for pid %d: %s",
                 output_file, (int)pid, strerror(errno));
        return 1;
    }
    char pidBuf[32];
    snprintf(pidBuf, sizeof(pidBuf), "%d", (int)pid);
    pid_t debugger = fork();
    if (debugger == 0)
    {
        if (dup2(fd, STDOUT_FILENO) == -1
            || dup2(fd, STDERR_FILENO) == -1)
            _exit(126);
        int nullFd = open("/dev/null", O_RDONLY);
        if (nullFd == -1 || dup2(nullFd, STDIN_FILENO) == -1)
            _exit(126);
        // Do not retain listeners, control sockets, or log descriptors in GDB.
        PCUtil::closeFdsFrom(3);
        unsetenv("DEBUGINFOD_URLS");
        // -iex settings apply before the attach loads symbols.
        const char *argv[] =
        {
            pGdb, "--nx", "--nh", "--batch", "--quiet",
            "-iex", "set auto-load off",
            "-iex", "set debuginfod enabled off",
            "-iex", "set pagination off",
            "-iex", "set width 0",
            "-ex", "set print elements 128",
            "-ex", "info threads",
            "-ex", "thread apply all bt full",
            "-ex", "thread apply all info registers",
            "-ex", "thread apply all x/16i $pc",
            "-ex", "info proc status",
            "-ex", "info proc mappings",
            "-ex", "info sharedlibrary",
            "-ex", "detach", "--pid", pidBuf, NULL
        };
        execv(pGdb, (char *const *)argv);
        dprintf(STDERR_FILENO, "Cannot execute %s: %s\n", pGdb,
                strerror(errno));
        _exit(127);
    }
    if (debugger == -1)
    {
        LS_ERROR("[Worker diagnostics] Cannot fork GDB for pid %d: %s",
                 (int)pid, strerror(errno));
        close(fd);
        return 1;
    }
    close(fd);

    // Only the collector waits here; the watchdog has already returned.
    time_t deadline = time(NULL) + STACK_BT_TIMEOUT;
    int status = 0;
    pid_t ret;
    while ((ret = waitpid(debugger, &status, WNOHANG)) == 0
           || (ret == -1 && errno == EINTR))
    {
        if (time(NULL) >= deadline)
        {
            kill(debugger, SIGKILL);
            while (waitpid(debugger, &status, 0) == -1 && errno == EINTR)
                ;
            // The kernel detaches a dead tracer's tracee, but the worker
            // may remain in the SIGSTOP group-stop from PTRACE_ATTACH.
            kill(pid, SIGCONT);
            LS_ERROR("[Worker diagnostics] GDB timed out after %d seconds "
                     "for pid %d, output: %s", STACK_BT_TIMEOUT, (int)pid,
                     output_file);
            return 1;
        }
        usleep(100000);
    }
    if (ret == debugger && WIFEXITED(status) && WEXITSTATUS(status) == 0)
    {
        LS_NOTICE("[Worker diagnostics] GDB completed for pid %d, output: %s",
                  (int)pid, output_file);
        return 0;
    }
    LS_ERROR("[Worker diagnostics] GDB failed for pid %d, output: %s "
             "(wait result %d, status %d)", (int)pid, output_file,
             (int)ret, ret == debugger ? status : -1);
    return 1;
}


int LshttpdMain::getChildStackBtFile(pid_t pid, char *pBuf, int bufLen)
{
    struct timeval tv;
    struct tm tm;
    char achName[128];
    gettimeofday(&tv, NULL);
    localtime_r(&tv.tv_sec, &tm);
    // Millisecond resolution keeps snapshots of the same pid distinct.
    snprintf(achName, sizeof(achName),
             "logs/stackbt.%d.%04d%02d%02d-%02d%02d%02d.%03d.log", (int)pid,
             tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour,
             tm.tm_min, tm.tm_sec, (int)(tv.tv_usec / 1000));
    int len = getFullPath(achName, pBuf, bufLen);
    if (len <= 0 || len >= bufLen - 1)
        return -1;
    return len;
}


int LshttpdMain::checkChildStackBt(pid_t pid, const char *output_file)
{
    if (!output_file || !*output_file || !findChild(pid))
    {
        LS_ERROR("[Worker diagnostics] Invalid pid %d or output file.",
                 (int)pid);
        errno = EINVAL;
        return -1;
    }
    if (m_btCollectorPid > 0)
    {
        LS_NOTICE("[Worker diagnostics] Collector %d still running, "
                  "skip GDB for pid %d.", (int)m_btCollectorPid, (int)pid);
        errno = EBUSY;
        return -1;
    }
    const char *pGdb = findGdbPath();
    if (!pGdb)
    {
        LS_ERROR("[Worker diagnostics] GDB not found, skip pid %d.",
                 (int)pid);
        errno = ENOENT;
        return -1;
    }

    pid_t collector = fork();
    if (collector == -1)
    {
        int err = errno;
        LS_ERROR("[Worker diagnostics] Cannot fork for pid %d: %s",
                 (int)pid, strerror(err));
        errno = err;
        return -1;
    }
    if (collector == 0)
        _exit(collectChildStackBt(pid, pGdb, output_file));

    // Parent never waits for GDB. waitChildren() reaps the collector.
    m_btCollectorPid = collector;
    LS_NOTICE("[Worker diagnostics] Scheduled GDB for pid %d, "
              "collector %d, output: %s", (int)pid, (int)collector,
              output_file);
    return 0;
}


static void appendCoreBacktrace(int outFd)
{
    const char *pGdb = findGdbPath();
    if (!pGdb)
        return;
    glob_t gl;
    if (glob(CORE_DUMP_DIR "/core*", 0, NULL, &gl) != 0)
        return;
    const char *pServerRoot = MainServerConfig::getInstance().getServerRoot();
    char achCmdArg[4096];
    char achBinary[4096];
    int n1 = snprintf(achCmdArg, sizeof(achCmdArg),
                      "--command=%s/admin/misc/gdb-bt", pServerRoot);
    int n2 = snprintf(achBinary, sizeof(achBinary), "%s/bin/lshttpd",
                      pServerRoot);
    if (n1 <= 0 || n1 >= (int)sizeof(achCmdArg)
        || n2 <= 0 || n2 >= (int)sizeof(achBinary))
    {
        globfree(&gl);
        return;
    }
    const char *argv[] =
    {   pGdb, "--batch", achCmdArg, achBinary, gl.gl_pathv[0], NULL   };

    pid_t pid = fork();
    if (pid == 0)
    {
        if (dup2(outFd, STDOUT_FILENO) == -1)
            _exit(126);
        int nullFd = open("/dev/null", O_RDONLY);
        if (nullFd == -1 || dup2(nullFd, STDIN_FILENO) == -1)
            _exit(126);
        PCUtil::closeFdsFrom(3);
        execv(pGdb, (char *const *)argv);
        _exit(127);
    }
    globfree(&gl);
    if (pid == -1)
    {
        LS_ERROR("Cannot fork GDB for core backtrace: %s", strerror(errno));
        return;
    }
    int status;
    while (waitpid(pid, &status, 0) == -1 && errno == EINTR)
        ;
}


int LshttpdMain::SendCrashNotification(pid_t pid, int signal, int coredump,
                                       char *pCoreFile)
{
    MainServerConfig  &MainServerConfigObj =  MainServerConfig::getInstance();
    char achSubject[512];
    char achContent[2048];
    char achTime[50];
    static struct utsname      s_uname;
    const char *pAdminEmails = MainServerConfigObj.getAdminEmails();
    if ((!pAdminEmails) || (!*pAdminEmails))
        return 0;
    memset(&s_uname, 0, sizeof(s_uname));
    if (uname(&s_uname) == -1)
        LS_WARN("uname() failed!");
    ls_snprintf(achSubject, sizeof(achSubject) - 1,
                "Web server %s on %s is automatically restarted",
                MainServerConfigObj.getServerName(), s_uname.nodename);
    DateTime::getLogTime(DateTime::s_curTime, achTime);
    achTime[28] = 0;
    int len = ls_snprintf(achContent, sizeof(achContent) - 1,
                          "At %s, web server with pid=%d received unexpected signal=%d, %s."
                          " A new instance of web server will be started automatically!\n\n"
                          , achTime, (int)pid, signal, pCoreFile);
    if (coredump)
    {

        len += ls_snprintf(achContent + len, sizeof(achContent) - len - 1,
                           "Please forward the following debug information to bug@litespeedtech.com.\n"
                           "Environment:\n\n"
                           "Server: %s\n"
                           "OS: %s\n"
                           "Release: %s\n"
                           "Version: %s\n"
                           "Build: %s\n"
                           "Machine: %s\n\n"
                           "If the call stack information does not show up here, "
                           "please compress and forward the core file located in %s.\n\n",
                           getVersionFull(),
                           BUILDTIME,
                           s_uname.sysname,
                           s_uname.release,
                           s_uname.version,
                           s_uname.machine,
                           CORE_ARCHIVE_DIR);
    }
    char achFileName[50] = "/tmp/m-XXXXXX";
    int fd = mkstemp(achFileName);
    if (fd == -1)
        return LS_FAIL;
    write(fd, achContent, len);
    if (coredump)
        appendCoreBacktrace(fd);
    close(fd);
    EmailSender::sendFile(achSubject, pAdminEmails, achFileName);
    ::unlink(achFileName);
    return 0;
}


static void onTimerCheckKill();

void LshttpdMain::onGuardTimer()
{
    MainServerConfig  &MainServerConfigObj =  MainServerConfig::getInstance();
    static int s_count = 0;
    static time_t prev = 0;
    DateTime::s_curTime = time(NULL);

    if (s_iRunning <= 0)
        return;

    onTimerCheckKill();
    if (prev == DateTime::s_curTime)
        return;
    prev = DateTime::s_curTime;

    if (m_pidFile.testAndRelockPidFile(getPidFile(), m_pid))
    {
        LS_NOTICE("Failed to lock PID file, restart server gracefully ...");
        gracefulRestart();
        return;
    }
    UseAcmeMap::getInstance().renewCerts();

    CgidWorker::checkRestartCgid(MainServerConfigObj.getServerRoot(),
                                 MainServerConfigObj.getChroot(),
                                 ServerProcessConfig::getInstance().getPriority());
    HttpLog::onTimer();
    m_pServer->onVHostTimer();
    ServerOdc::onTimer();
    s_count = (s_count + 1) % 5;
    clearToStopApp();

    //processAdminCtrlFile( m_sCtrlFile.c_str());

    checkRestartReq();
}


int LshttpdMain::processAdminCmd(char *pCmd, char *pEnd, int &apply)
{
    if (strncasecmp(pCmd, "reload:", 7) == 0)
    {
        apply = 1;
        pCmd += 7;
        if (strncasecmp(pCmd, "config", 6) == 0)
        {
            LS_NOTICE("Reload configuration request from admin interface!");
            reconfig();
        }
        /* COMMENT: Not support reconfigVHost NOW.
        else if ( strncasecmp( pCmd, "vhost:", 6 ) == 0 )
        {
            pCmd += 6;
            LS_NOTICE( "Reload configuration for virtual host %s!", pCmd ));
            if ( m_pBuilder->loadConfigFile( NULL ) == 0 )
                m_pServer->reconfigVHost( pCmd, m_pBuilder->getRoot() );
                //m_pBuilder->reconfigVHost( pCmd );
        }*/
    }
    else if (strncasecmp(pCmd, "enable:", 7) == 0)
    {
        apply = 1;
        pCmd += 7;
        if (strncasecmp(pCmd, "vhost:", 6) == 0)
        {
            pCmd += 6;
            if (!m_pServer->enableVHost(pCmd, 1))
                LS_NOTICE("Virtual host %s is enabled!", pCmd);
            else
                LS_ERROR("Virtual host %s can not be enabled, reload first!", pCmd);
        }
    }
    else if (strncasecmp(pCmd, "disable:", 8) == 0)
    {
        apply = 1;
        pCmd += 8;
        if (strncasecmp(pCmd, "vhost:", 6) == 0)
        {
            pCmd += 6;
            if (!m_pServer->enableVHost(pCmd, 0))
                LS_NOTICE("Virtual host %s is disabled!", pCmd);
            else
                LS_ERROR("Virtual host %s can not be disabled, reload first!", pCmd);
        }
    }
    else if (strncasecmp(pCmd, "restart", 7) == 0)
    {
        LS_NOTICE("Server restart request from admin interface!");
        gracefulRestart();
    }
    else if (strncasecmp(pCmd, "toggledbg", 7) == 0)
    {
        LS_NOTICE("Toggle debug logging request from admin interface!");
        broadcastSig(SIGUSR2, 0);
        HttpLog::toggleDebugLog();
        apply = 0;
    }
    return 0;
}


int LshttpdMain::getFullPath(const char *pRelativePath, char *pBuf,
                             int bufLen)
{
    AutoStr2 *pProcChroot = ServerProcessConfig::getInstance().getChroot();
    return ls_snprintf(pBuf, bufLen, "%s%s%s",
                       (pProcChroot != NULL) ? pProcChroot->c_str() : "",
                       MainServerConfig::getInstance().getServerRoot(),
                       pRelativePath);

}


int LshttpdMain::execute(const char *pExecCmd, const char *pParam)
{
    char achBuf[512];
    int n = getFullPath(pExecCmd, achBuf, 511);
    ls_snprintf(&achBuf[n], 511 - n, " %s", pParam);
    int ret = system(achBuf);
    return ret;
}


int LshttpdMain::startAdminSocket()
{
    int i;
    char achBuf[1024];
    AutoStr2 *pProcChroot = ServerProcessConfig::getInstance().getChroot();
    if (m_fdAdmin != -1)
        return 0;
    srand(time(NULL));
    for (i = 0; i < 100; ++i)
    {
        snprintf(achBuf, 132, "uds:/%s%sadmin/tmp/admin.sock.%d",
                 (pProcChroot != NULL) ? pProcChroot->c_str() : "",
                 MainServerConfig::getInstance().getServerRoot(),
                 7000 + rand() % 1000);
        //snprintf(achBuf, 255, "127.0.0.1:%d", 7000 + rand() % 1000 );
        if (CoreSocket::listen(achBuf, 10, &m_fdAdmin, 0 , 0) == 0)
            break;
        if (i > 0 && !(i % 10))
        {
            snprintf(achBuf, 1024, "rm -rf '%s%sadmin/tmp/'admin.sock.*",
                     (pProcChroot != NULL) ? pProcChroot->c_str() : "",
                     MainServerConfig::getInstance().getServerRoot());
            system(achBuf);
        }
    }
    if (i == 100)
        return LS_FAIL;
    if (m_fdAdmin != -1)
        ::fcntl(m_fdAdmin, F_SETFD, FD_CLOEXEC);
    HttpServerConfig::getInstance().setAdminSock(strdup(achBuf));
    LS_NOTICE("[ADMIN] server socket: %s, fd %d.", achBuf, m_fdAdmin);
    return 0;
}


int LshttpdMain::closeAdminSocket()
{
    const char *pAdminSock = HttpServerConfig::getInstance().getAdminSock();
    if (pAdminSock != NULL)
    {
        if (strncmp(pAdminSock, "uds://", 6) == 0)
            unlink(&pAdminSock[5]);
    }
    if (m_fdAdmin != -1)
    {
        close(m_fdAdmin);
        m_fdAdmin = -1;
    }
    return 0;
}


int LshttpdMain::acceptAdminSockConn()
{
    struct sockaddr_in peer;
    socklen_t addrlen;
    addrlen = sizeof(peer);
    if (m_fdAdmin == -1)
        return LS_FAIL;
    int fd = accept(m_fdAdmin, (struct sockaddr *)&peer, &addrlen);
    if (fd == -1)
        return LS_FAIL;
    int ret = 0;
    ::fcntl(fd, F_SETFD, FD_CLOEXEC);
    //TODO: add access control here
    ret = processAdminSockConn(fd);
    if (ret != 2)
    {
        static const char *pCode[2] = {"OK", "Failed"};
        if (ret != 0)
            ret = 1;
        ls_fio_write(fd, pCode[ret], strlen(pCode[ret]));
    }
    close(fd);
    return 0;
}


int LshttpdMain::processAdminSockConn(int fd)
{
    char achBuf[4096];
    char *pEnd = &achBuf[4096];
    char *p = achBuf;
    int len;
    while ((len = ls_fio_read(fd, p, pEnd - p)) > 0)
        p += len;

    if ((len == -1) || (pEnd == p))
    {
        LS_ERROR("[ADMIN] failed to read command, command buf len=%d",
                 (int)(p - achBuf));
        return LS_FAIL;
    }
    char *pEndAuth = strchr(achBuf, '\n');
    if (!pEndAuth)
        return LS_FAIL;
    if (m_pServer->authAdminReq(achBuf) != 0)
        return LS_FAIL;
    ++pEndAuth;
    return processAdminBuffer(pEndAuth, p);

}


int LshttpdMain::processAdminBuffer(char *p, char *pEnd)
{
    while ((pEnd > p) && isspace(pEnd[-1]))
        --pEnd;
    if (pEnd - p < 14)
        return LS_FAIL;
    if (strncasecmp(pEnd - 14, "end of actions", 14) != 0)
    {
        LS_ERROR("[ADMIN] failed to read command, command buf len=%d",
                 (int)(pEnd - p));
        return LS_FAIL;
    }
    pEnd -= 14;
    int apply = 0;
    char *pLineEnd;
    while (p < pEnd)
    {
        pLineEnd = (char *)memchr(p, '\n', pEnd - p);
        if (pLineEnd == NULL)
            pLineEnd = pEnd;
        char *pTemp = pLineEnd;
        while ((pLineEnd > p) && isspace(pLineEnd[-1]))
            --pLineEnd;
        *pLineEnd = 0;
        if (processAdminCmd(p, pLineEnd, apply))
            break;
        p = pTemp + 1;
    }
    m_pBuilder->releaseConfigXmlTree();
    if (s_iRunning > 0)
        m_pServer->generateStatusReport();
    if (apply)
        applyChanges();
    return 0;
}


#define DEFAULT_CONFIG_FILE         "conf/httpd_config.conf"

int LshttpdMain::testServerRoot(const char *pRoot)
{
    struct stat st;
    if (ls_fio_stat(pRoot, &st) == -1)
        return LS_FAIL;
    if (!S_ISDIR(st.st_mode))
        return LS_FAIL;
    char achBuf[MAX_PATH_LEN] = {0};

#ifndef IS_LSCPD
    if (GPath::getAbsoluteFile(achBuf, MAX_PATH_LEN, pRoot,
                               DEFAULT_CONFIG_FILE) == 0)
    {
        if (access(achBuf, R_OK) == 0)
            m_pBuilder->setConfigFilePath(achBuf);
        else
            return LS_FAIL;
    }
#else
    lstrncpy(achBuf, pRoot, sizeof(achBuf));
#endif

    int len = strlen(pRoot);
    if (len <= 0 || len >= MAX_PATH_LEN - 1)
        return LS_FAIL;
    if (pRoot[len - 1] == '/')
        achBuf[len] = 0;
    else
        achBuf[++len] = 0;
    if (GPath::checkSymLinks(achBuf, &achBuf[len],
                             &achBuf[MAX_PATH_LEN], achBuf, 1) == -1)
        return LS_FAIL;
    m_pServer->setServerRoot(achBuf);
    return 0;
}


int LshttpdMain::getServerRootFromExecutablePath(const char *command,
        char  *pBuf, int len)
{
    char achBuf[MAX_PATH_LEN] = "";
    int left_len = MAX_PATH_LEN - 3;
    if (*command != '/')
    {
        getcwd(achBuf, left_len - 1);
        lstrncat(achBuf, "/", sizeof(achBuf));
        left_len -= strlen(achBuf);
    }

    if (left_len >= (int)strlen(command))
        lstrncat(achBuf, command, sizeof(achBuf));
    else
    {
        printf("Warn: Command too long, bypass it.");
    }

    char *p = strrchr(achBuf, '/');
    if (p)
    {
        *(p + 1) = 0;
        lstrncat(p, "../", sizeof(achBuf) - (p - achBuf));
    }
    GPath::clean(achBuf);
    memccpy(pBuf, achBuf, 0, len);
    return 0;
}


int LshttpdMain::guessCommonServerRoot()
{
    const char *pServerRoots[] =
    {
        NULL,
        "/usr/local/",
        "/opt/",
        "/usr/",
        "/var/",
        "/home/",
        "/usr/share/",
        "/usr/local/share/"
    };
    const char *pServerDirs[] =
    {
        "lsws/",
        "lshttpd/"
    };
    char *pHome = getenv("HOME");
    pServerRoots[0] = pHome;
    char achBuf[MAX_PATH_LEN];
    for (size_t i = 0; i < sizeof(pServerRoots) / sizeof(char *); ++i)
    {
        if (!pServerRoots[i])
            continue;
        lstrncpy(achBuf, pServerRoots[i], sizeof(achBuf));
        for (size_t j = 0; j < sizeof(pServerDirs) / sizeof(char *); ++j)
        {
            lstrncat(achBuf, pServerDirs[j], sizeof(achBuf));
            if (testServerRoot(achBuf) == 0)
                return 0;
        }
    }
    return LS_FAIL;
}


int LshttpdMain::getServerRoot(int argc, char *argv[])
{
    char achServerRoot[MAX_PATH_LEN];

    char pServerRootEnv[2][20] = {"LSWS_HOME", "LSHTTPD_HOME"};
    for (int i = 0; i < 2; ++i)
    {
        const char *pRoot = getenv(pServerRootEnv[i]);
        if (pRoot)
        {
            if (testServerRoot(pRoot) == 0)
                return 0;
        }
    }
    if (getServerRootFromExecutablePath(argv[0],
                                        achServerRoot, MAX_PATH_LEN) == 0)
    {
        if (testServerRoot(achServerRoot) == 0)
            return 0;
    }
    if (guessCommonServerRoot() == 0)
        return 0;
    return LS_FAIL;
}


int LshttpdMain::config()
{
    int iReleaseXmlTree;
    int ret = m_pServer->initServer(m_pBuilder->getRoot(), iReleaseXmlTree);
    if (iReleaseXmlTree)
        m_pBuilder->releaseConfigXmlTree();
    if (ret != 0)
        return 1;

    if (m_iConfTestMode)
        return 0;

    if (m_pServer->isServerOk())
        return 2;
//    if ( ServerProcessConfig::getInstance.getChroot != NULL )
//    {
//        mkdir( DEFAULT_TMP_DIR,  0755 );
//        PidFile PidFile;
//        PidFile.writePidFile( PID_FILE, m_pid );
//    }
    m_pServer->generateStatusReport();
    return 0;

}


int LshttpdMain::reconfig()
{
    int iReleaseXmlTree;
    int ret = m_pServer->initServer(m_pBuilder->getRoot(), iReleaseXmlTree, 1);
    if (iReleaseXmlTree)
        m_pBuilder->releaseConfigXmlTree();
    if (ret != 0)
    {
        LS_WARN("Reconfiguration failed, server is restored to "
                "the state before reconfiguration as much as possible, "
                "if any problem, please restart server!");
    }
    else
        LS_NOTICE("Reconfiguration succeed! ");
    m_pServer->generateStatusReport();
    return 0;
}


static void perr(const char *pErr)
{
    fprintf(stderr,  "[ERROR] %s\n", pErr);
}


const char *LshttpdMain::getPidFile()
{
    const char *pidFile = getenv("OLS_PID_FILE");
    if (!pidFile)
        pidFile = PID_FILE;

    return pidFile;
}

int LshttpdMain::testRunningServer()
{
    int count = 0;
    int ret;
    do
    {
        ret = m_pidFile.lockPidFile(getPidFile());
        if (ret)
        {
            if ((ret == -2) && (errno == EACCES || errno == EAGAIN))
            {
                ++count;
                if (count >= 10)
                {
                    perr("LiteSpeed Web Server is running!");
                    return 2;
                }
                ls_sleep(100);
            }
            else
            {
                fprintf(stderr, "[ERROR] Failed to write to pid file:%s!\n",
                    getPidFile());
                return ret;
            }
        }
        else
            break;
    }
    while (true);
    return ret;
}


void LshttpdMain::printVersion()
{
    printf("%s (BUILD %s)%s\n\tmodule versions:\n%s\n",
           HttpServerVersion::getVersion(), BUILDTIME,

#ifdef LS_ENABLE_DEBUG
           " (DEBUG)",
#else
           " ",
#endif
           LS_MODULE_VERSION_INFO);
}

void LshttpdMain::parseOpt(int argc, char *argv[])
{
    const char *opts = "cdntv";
    int c;
    char achCwd[512];
    getServerRootFromExecutablePath(argv[0], achCwd, 512);
    opterr = 0;
    while ((c = getopt(argc, argv, opts)) != EOF)
    {
        switch (c)
        {
        case 'c':
            m_noCrashGuard = 1;
            break;
        case 'd':
            m_noDaemon = 1;
            m_noCrashGuard = 1;
            break;
        case 'n':
            m_noDaemon = 1;
            break;
        case 't':
            m_noDaemon = 1;
            m_noCrashGuard = 1;
            m_iConfTestMode = 1;
            break;
        case 'v':
            printVersion();
            exit(0);
            break;
        case '?':
            break;

        default:
            printf("?? getopt returned character code -%o ??\n", c);
        }
    }
}


static void enableCoreDump()
{
    struct  rlimit rl;
    if (getrlimit(RLIMIT_CORE, &rl) == -1)
        LS_WARN("getrlimit( RLIMIT_CORE, ...) failed!");
    else
    {
        //LS_DBG_L( "rl.rlim_cur=%d, rl.rlim_max=%d", rl.rlim_cur, rl.rlim_max );
        if ((getuid() == 0) && (rl.rlim_max < 10240000))
            rl.rlim_max = 10240000;
        rl.rlim_cur = rl.rlim_max;
        ::setrlimit(RLIMIT_CORE, &rl);
    }

#if defined(RLIMIT_AS) || defined(RLIMIT_DATA) || defined(RLIMIT_VMEM)
    rl.rlim_cur = rl.rlim_max = RLIM_INFINITY;

#if defined(RLIMIT_AS)
    setrlimit(RLIMIT_AS, &rl);
#elif defined(RLIMIT_DATA)
    setrlimit(RLIMIT_DATA, &rl);
#elif defined(RLIMIT_VMEM)
    setrlimit(RLIMIT_VMEM, &rl);
#endif

#endif

    if (::chdir(CORE_DUMP_DIR) == -1)
        LS_WARN("Cannot change to core directory %s: %s",
                CORE_DUMP_DIR, strerror(errno));
}


static int removeOldOwnedEntries(int fd, uid_t oldOwner, dev_t device,
                                 int depth, int *count)
{
    DIR *dir = fdopendir(dup(fd));
    if (!dir)
        return LS_FAIL;
    struct dirent *entry;
    int ret = 0;
    while (1)
    {
        errno = 0;
        entry = readdir(dir);
        if (!entry)
        {
            if (errno)
                ret = -1;
            break;
        }
        if (strcmp(entry->d_name, ".") == 0
            || strcmp(entry->d_name, "..") == 0
            || (depth == 0 && (strcmp(entry->d_name, "swap") == 0
                               || strcmp(entry->d_name, "lshttpd.pid") == 0)))
            continue;
        struct stat st;
        if (fstatat(fd, entry->d_name, &st, AT_SYMLINK_NOFOLLOW) == -1)
        {
            if (errno == ENOENT)
                continue;
            ret = -1;
            break;
        }
        if (st.st_uid != oldOwner)
            continue;
        if (++*count > 10000)
        {
            errno = E2BIG;
            ret = -1;
            break;
        }
        if (S_ISDIR(st.st_mode))
        {
            if (depth >= 32 || st.st_dev != device)
            {
                errno = ELOOP;
                ret = -1;
                break;
            }
            int childFd = openat(fd, entry->d_name,
                                 O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            struct stat opened;
            if (childFd == -1 || fstat(childFd, &opened) == -1
                || opened.st_uid != oldOwner || opened.st_dev != device
                || opened.st_ino != st.st_ino)
            {
                if (childFd != -1)
                    close(childFd);
                errno = EAGAIN;
                ret = -1;
                break;
            }
            ret = removeOldOwnedEntries(childFd, oldOwner, device,
                                        depth + 1, count);
            close(childFd);
            if (ret == -1)
                break;
            ret = unlinkat(fd, entry->d_name, AT_REMOVEDIR);
        }
        else
            ret = unlinkat(fd, entry->d_name, 0);
        if (ret == -1)
            break;
    }
    int savedErrno = errno;
    closedir(dir);
    if (ret == -1)
        errno = savedErrno;
    return ret;
}


static int cleanMigratedTmpDir(uid_t oldOwner)
{
    int fd = open(DEFAULT_TMP_DIR,
                  O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd == -1)
        return LS_FAIL;
    struct stat st;
    int count = 0;
    int ret = fstat(fd, &st);
    if (ret == 0)
        ret = removeOldOwnedEntries(fd, oldOwner, st.st_dev, 0, &count);
    close(fd);
    return ret;
}


// Opens DEFAULT_TMP_DIR; a link or other non-directory entry at its name
// is replaced by a new directory.
static int openTmpDir()
{
    char achParent[sizeof(DEFAULT_TMP_DIR)];
    memcpy(achParent, DEFAULT_TMP_DIR, sizeof(DEFAULT_TMP_DIR));
    char *pName = strrchr(achParent, '/');
    *pName++ = 0;
    int parentFd = open(achParent, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (parentFd == -1)
        return LS_FAIL;
    int replaced;
    int fd = GPath::openDirAt(parentFd, pName, 0755, LS_ODC_LINK_NEVER,
                              NULL, &replaced);
    int err = errno;
    close(parentFd);
    if (replaced)
        fprintf(stderr, "[WARN] Replaced non-directory entry %s with a "
                "directory.\n", DEFAULT_TMP_DIR);
    errno = err;
    return fd;
}


// The PID file must be a regular file with a single link. Old installations
// can leave a worker-owned one; once the parent is secure, bring it under
// root's control. Any other entry at the name is removed.
static int preparePidEntry(int dirFd)
{
    int pidFd = openat(dirFd, "lshttpd.pid",
                       O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (pidFd == -1 && errno == ENOENT)
        return 0;
    struct stat st;
    if (pidFd != -1 && fstat(pidFd, &st) == 0 && S_ISREG(st.st_mode)
        && st.st_nlink == 1)
    {
        int ret = fchown(pidFd, 0, 0);
        close(pidFd);
        return ret;
    }
    if (pidFd != -1)
        close(pidFd);
    if (unlinkat(dirFd, "lshttpd.pid", 0) == -1 && errno != ENOENT)
        return LS_FAIL;
    fprintf(stderr, "[WARN] Removed invalid PID file entry %s/lshttpd.pid.\n",
            DEFAULT_TMP_DIR);
    return 0;
}


static int prepareTmpDirOnce(uid_t *oldOwner)
{
    int fd = openTmpDir();
    if (fd == -1)
        return LS_FAIL;
    struct stat st, pathSt;
    int ret = fstat(fd, &st);
    if (ret == 0)
        *oldOwner = st.st_uid;
    if (ret == 0 && (!S_ISDIR(st.st_mode)
                     || (getuid() != 0 && st.st_uid != getuid())))
    {
        errno = EPERM;
        ret = -1;
    }
    if (ret == 0 && getuid() == 0)
        ret = fchown(fd, 0, 0);
    if (ret == 0)
        ret = fchmod(fd, 0755);
    // A previous owner could replace the entry in sticky /tmp before fchown().
    if (ret == 0 && (lstat(DEFAULT_TMP_DIR, &pathSt) == -1
                     || !S_ISDIR(pathSt.st_mode)
                     || fstat(fd, &st) == -1
                     || st.st_dev != pathSt.st_dev || st.st_ino != pathSt.st_ino))
    {
        errno = EAGAIN;
        ret = -1;
    }
    if (ret == 0 && getuid() == 0)
        ret = preparePidEntry(fd);
    close(fd);
    return ret;
}


static int prepareTmpDir(uid_t *oldOwner)
{
    int ret = LS_FAIL;
    for (int attempt = 0; attempt < 3; ++attempt)
    {
        ret = prepareTmpDirOnce(oldOwner);
        if (ret == 0 || errno != EAGAIN)
            break;
    }
    return ret;
}


static int openOwnedChild(int parentFd, const char *name, uid_t uid,
                          gid_t gid, mode_t mode)
{
    int replaced;
    int fd = GPath::openOwnedDir(parentFd, name, uid, gid, mode, &replaced);
    if (replaced)
        LS_WARN("Removed non-directory entry %s; recreating it as a "
                "directory", name);
    return fd;
}


// Detached applications started under a previous worker account keep
// running across a restart. Their sockets and pid files are handed to the
// new worker account, so the new workers keep using those applications.
static void adoptAppSockets(int dirFd, uid_t oldUid, uid_t uid, gid_t gid)
{
    int fd = openat(dirFd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    DIR *dir = (fd == -1) ? NULL : fdopendir(fd);
    if (!dir)
    {
        if (fd != -1)
            close(fd);
        return;
    }
    int count = 0;
    struct dirent *pEnt;
    struct stat st;
    while ((pEnt = readdir(dir)) != NULL)
    {
        if (fstatat(dirFd, pEnt->d_name, &st, AT_SYMLINK_NOFOLLOW) == -1
            || st.st_uid != oldUid || st.st_nlink != 1
            || !(S_ISSOCK(st.st_mode) || S_ISREG(st.st_mode)))
            continue;
        if (fchownat(dirFd, pEnt->d_name, uid, gid, AT_SYMLINK_NOFOLLOW) == 0)
            ++count;
        else
            LS_WARN("Failed to change owner of extapp-sock/%s: %s",
                    pEnt->d_name, strerror(errno));
    }
    closedir(dir);
    if (count > 0)
        LS_NOTICE("Changed owner of %d entries in extapp-sock from uid %d "
                  "to the worker user.", count, (int)oldUid);
}


// Hands swap entries left by a previous worker owner to the current one: the
// per-worker directories (s<N>), which each worker empties in setupSwap(), and
// single-link regular files kept across restarts in the workers' working
// directory, such as ModSecurity's persistent collection database.
static void handoffSwapEntries(int swapFd, uid_t uid, gid_t gid)
{
    int scanFd = dup(swapFd);
    if (scanFd == -1)
        return;
    DIR *dir = fdopendir(scanFd);
    if (!dir)
    {
        close(scanFd);
        return;
    }
    int files = 0;
    struct dirent *entry;
    struct stat st;
    while ((entry = readdir(dir)) != NULL)
    {
        const char *p = entry->d_name;
        if (*p == 's' && p[1] && !p[1 + strspn(p + 1, "0123456789")])
        {
            int sub = openat(swapFd, p,
                             O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (sub == -1)
                continue;
            if (fstat(sub, &st) == 0 && (st.st_uid != uid || st.st_gid != gid)
                && fchown(sub, uid, gid) == -1)
                LS_WARN("Cannot set the owner of swap directory %s: %s.", p,
                        strerror(errno));
            close(sub);
            continue;
        }
        if (fstatat(swapFd, p, &st, AT_SYMLINK_NOFOLLOW) == -1
            || !S_ISREG(st.st_mode) || st.st_uid == uid || st.st_uid == 0)
            continue;
        int fd = openat(swapFd, p, O_RDONLY | O_NOFOLLOW | O_NONBLOCK
                        | O_NOCTTY | O_CLOEXEC);
        if (fd == -1)
            continue;
        if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_nlink == 1
            && st.st_uid != uid && st.st_uid != 0)
        {
            if (fchown(fd, uid, gid) == 0)
                ++files;
            else
                LS_WARN("Cannot set the owner of swap file %s: %s.", p,
                        strerror(errno));
        }
        close(fd);
    }
    if (files > 0)
        LS_NOTICE("Changed owner of %d files in the swap directory to the "
                  "worker user.", files);
    closedir(dir);
}


int LshttpdMain::changeOwner()
{
    ServerProcessConfig &procConfig = ServerProcessConfig::getInstance();
    uid_t wrkUid = procConfig.getWrkUid();
    gid_t gid = procConfig.getGid();
    int tmpFd = open(DEFAULT_TMP_DIR,
                     O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (tmpFd == -1)
        return LS_FAIL;
    int fd = openOwnedChild(tmpFd, "swap", wrkUid, gid, 0700);
    close(tmpFd);
    if (fd == -1)
        return LS_FAIL;
    if (getuid() == 0)
        handoffSwapEntries(fd, wrkUid, gid);
    close(fd);

    int rootFd = open(MainServerConfig::getInstance().getServerRoot(),
                      O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (rootFd == -1)
        return LS_FAIL;
    struct stat st;
    bool ownerChanged = (getuid() == 0
        && fstatat(rootFd, "extapp-sock", &st, AT_SYMLINK_NOFOLLOW) == 0
        && S_ISDIR(st.st_mode) && st.st_uid != 0 && st.st_uid != wrkUid);
    fd = openOwnedChild(rootFd, "extapp-sock", wrkUid, gid, 0711);
    close(rootFd);
    if (fd == -1)
        return LS_FAIL;
    if (ownerChanged)
        adoptAppSockets(fd, st.st_uid, wrkUid, gid);
    close(fd);
    return 0;
}


void LshttpdMain::removeOldRtreport()
{
    char achBuf[8192];
    int i = 1;
    int ret, len;
    ConfigCtx::getCurConfigCtx()->getAbsolute(achBuf, sStatDir, 0);
    len = strlen(achBuf);
    while (1)
    {
        ret = ::unlink(achBuf);
        if (ret == -1)
            break;
        ++i;
        achBuf[len] = '.';
        snprintf(&achBuf[len + 1], sizeof(achBuf) - len - 1, "%d", i);
    };
}


int LshttpdMain::init(int argc, char *argv[])
{
    int ret;
    uid_t oldTmpOwner = 0;
    ServerProcessConfig &procConfig = ServerProcessConfig::getInstance();
    if (argc > 1)
        parseOpt(argc, argv);

    if (getServerRoot(argc, argv) != 0)
    {
        //LS_ERROR("Failed to determine the root directory of server!" ));
        fprintf(stderr,
                "Can't determine the Home of LiteSpeed Web Server, exit!\n");
        return 1;
    }


    if (!m_iConfTestMode)
    {
        if (prepareTmpDir(&oldTmpOwner) == -1)
        {
            fprintf(stderr, "[ERROR] Invalid temporary directory %s: %s\n",
                    DEFAULT_TMP_DIR, strerror(errno));
            return 1;
        }

        if (testRunningServer() != 0)
            return 2;
        if (getuid() == 0 && oldTmpOwner != 0
            && cleanMigratedTmpDir(oldTmpOwner) == -1)
        {
            fprintf(stderr, "[ERROR] Failed to remove old temporary entries: %s\n",
                    strerror(errno));
            return 1;
        }
    }
    else
        MainServerConfig::getInstance().setConfTestMode(1);

#ifndef IS_LSCPD

    //load the config
    m_pBuilder->loadConfigFile();

    HttpLog::setServerRoot(MainServerConfig::getInstance().getServerRoot());
//    m_pBuilder->loadPlainConfigFile();
    if (m_pServer->configServerBasics(0, m_pBuilder->getRoot()))
        return 1;
#else
    //init lscpd
    if (m_pServer->initLscpd())
        return 1;
#endif

    if (!m_iConfTestMode && !MainServerConfig::getInstance().getDisableLogRotateAtStartup())
        LOG4CXX_NS::LogRotate::roll(HttpLog::getErrorLogger()->getAppender(),
                                    procConfig.getWrkUid(),
                                    procConfig.getGid(), 1);

    if (procConfig.getUid() <= 10 || procConfig.getGid() < 10)
    {
        MainServerConfig  &MainServerConfigObj =  MainServerConfig::getInstance();
        LS_ERROR("It is not allowed to run LiteSpeed web server on behalf of a "
                 "privileged user/group, user id must not be "
                 "less than 50 and group id must not be less than 10."
                 "UID of user '%s' is %d, GID of group '%s' is %d. "
                 "Please fix above problem first!",
                 MainServerConfigObj.getUser(), procConfig.getUid(),
                 MainServerConfigObj.getGroup(), procConfig.getGid());
        return 1;
    }
    if (!m_iConfTestMode && changeOwner() == -1)
    {
        fprintf(stderr, "[ERROR] Failed to prepare swap or extapp-sock: %s\n",
                strerror(errno));
        return 1;
    }
    if (!m_iConfTestMode)
        archiveCoreFiles();

#ifndef IS_LSCPD
    plainconf::flushErrorLog();
#endif


    LS_NOTICE("Loading %s ...", getVersionFull());
    LS_NOTICE("Using [%s]", SSLeay_version(SSLEAY_VERSION));


    if (!m_noDaemon)
    {
        if (Daemonize::daemonize(1, 1))
            return 3;
        LS_DBG_L("Daemonized!");
#ifndef RUN_TEST
        Daemonize::close();
#endif
    }

    m_pid = getpid();
    MainServerConfig::getInstance().setWatchDogPid(m_pid);

    if (!m_iConfTestMode)
    {
        enableCoreDump();

        if (testRunningServer() != 0)
            return 2;
        if (m_pidFile.writePid(m_pid))
            return 2;
        PidFile varRunPid;
        varRunPid.writePidFile("/var/run/openlitespeed.pid", m_pid);
        varRunPid.closePidFile();

        if (!MainServerConfig::getInstance().getDisableWebAdmin())
            startAdminSocket();
    }

    HttpLog::updateLogPatternWithPid(m_pid);

    QuicEngine::setpid(m_pid);

#ifndef IS_LSCPD
    ret = config();
    if (ret && !m_iConfTestMode)
    {
        LS_ERROR("Fatal error in configuration, exit!");
        fprintf(stderr, "[ERROR] Fatal error in configuration, shutdown!\n");
        return ret;
    }

#endif

    if (MainServerConfig::getInstance().getWorkerVault())
    {
        if ((!m_iConfTestMode && (m_noCrashGuard
                || !MainServerConfig::getInstance().getCrashGuard()))
            || procConfig.getChroot() != NULL)
        {
            LS_ERROR("[Worker vault] Requires crash-guard mode without server chroot");
            if (m_iConfTestMode)
            {
                fprintf(stderr, "[ERROR] [Worker vault] Server chroot is unsupported\n");
                unlink(TEST_CONF_LOG);
            }
            return LS_FAIL;
        }
        if (prepareWorkerVault(s_workerVault, m_iConfTestMode != 0))
            return LS_FAIL;
        if (!m_iConfTestMode && s_workerVault.probe())
        {
            LS_ERROR("[Worker vault] %s", s_workerVault.error());
            fprintf(stderr, "[ERROR] [Worker vault] %s\n", s_workerVault.error());
            return LS_FAIL;
        }
        if (!m_iConfTestMode)
            LS_NOTICE("[Worker vault] Prepared %s (%u directory mounts per worker)",
                      s_workerVault.generation(), s_workerVault.rootCount());
    }
    if (m_iConfTestMode)
    {
        return 0;
    }

    removeOldRtreport();
    {
        char achBuf[8192];

        if (procConfig.getChroot() != NULL)
        {
            PidFile pidfile;
            ConfigCtx::getCurConfigCtx()->getAbsolute(achBuf, getPidFile(), 0);
            pidfile.writePidFile(achBuf, m_pid);
        }
    }

#if defined(__FreeBSD__)
    //setproctitle( "%s", "lshttpd" );
    const char *pCleanupTitle = NULL;
#else
    argv[1] = NULL;
#ifdef IS_LSCPD
    strcpy(argv[0], "lscpd (lscpd - main)");
    const char *pCleanupTitle = "lscpd (lscpd - cleanup)";
#else
    strcpy(argv[0], "openlitespeed (lshttpd - main)");
    const char *pCleanupTitle = "openlitespeed (lshttpd - cleanup)";
#endif
#endif
    //if ( !m_noCrashGuard && ( m_pBuilder->getCrashGuard() ))
    s_iCpuCount = PCUtil::getNumProcessors();

    int staleDirs = WorkerStoreDirs::startCleanup(argv[0], pCleanupTitle);
    if (staleDirs > 0)
        LS_NOTICE("Removing data of previous worker accounts from %d "
                  "storage directories in the background.", staleDirs);

    //Server init done
    if (GlobalServerSessionHooks->isEnabled(LSI_HKPT_MAIN_INITED))
        GlobalServerSessionHooks->runCallbackNoParam(LSI_HKPT_MAIN_INITED, NULL);

    startCmdChannel();
    if (!m_noCrashGuard && (MainServerConfig::getInstance().getCrashGuard()))
    {
        if (guardCrash())
            return 8;
        m_pidFile.closePidFile();
    }
    else
    {
        HttpServerConfig::getInstance().setProcNo(1);
        allocatePidTracker();
        m_pServer->initAdns();
        m_pServer->enableAioLogging();
        m_pServer->startServing();
        EvtcbQue::getInstance().initNotifier();
        initAio();
        cleanEnvVars();

        WorkCrew * pGWC = ModuleHandler::getGlobalWorkCrew();
        pGWC->startProcessing();
    }
    //if ( fcntl( 5, F_GETFD, 0 ) > 0 )
    //    printf( "find it!\n" );
    ServerOdc::onServingStart();
    if (getuid() == 0)
    {
        if (m_pServer->changeUserChroot() == -1)
            return LS_FAIL;
        if (procConfig.getChroot() != NULL)
            m_pServer->offsetChroot();
    }

    if (1 == HttpServerConfig::getInstance().getProcNo())
        ExtAppRegistry::runOnStartUp();

    if (GlobalServerSessionHooks->isEnabled(LSI_HKPT_WORKER_INIT))
        GlobalServerSessionHooks->runCallbackNoParam(LSI_HKPT_WORKER_INIT,
                NULL);

    return 0;
}


int LshttpdMain::main(int argc, char *argv[])
{
    argv0 = argv[0];

    VMemBuf::initAnonPool();
    umask(022);
    HttpLog::init();
    LsiApiHooks::initGlobalHooks();
#ifdef RUN_TEST
    if ((argc == 2) && (strcmp(argv[1], "-x") == 0))
    {
        allocatePidTracker();
        m_pServer->initMultiplexer("best");
        m_pServer->initAdns();
        m_pServer->test_main(argv0);
    }
    else
#endif
    {
        int ret = init(argc, argv);

        if (ret != 0)
            return ret;

        if (!m_iConfTestMode)
        {
            m_pServer->start();

            //If HttpServerConfig::s_iProcNo is 0, is main process
            if (GlobalServerSessionHooks->isEnabled(LSI_HKPT_WORKER_ATEXIT))
                GlobalServerSessionHooks->runCallbackNoParam(LSI_HKPT_WORKER_ATEXIT, NULL);
        }
        m_pServer->releaseAll();

        if (m_iConfTestMode)
        {
            int ret = 0;
            int fd = ::open(TEST_CONF_LOG, O_RDONLY | O_NONBLOCK);
            if (fd != -1)
            {
                struct stat st;
                if (fstat(fd, &st) == 0 && st.st_size > 0)
                {
                    ret = 1;
                    unsigned char *buff  = (unsigned char *)mmap((caddr_t)0,
                                                                 st.st_size,
                                                                 PROT_READ,
                                                                 MAP_SHARED,
                                                                 fd,
                                                                 0);
                    if (buff != (unsigned char *)(-1))
                    {
                        printf("%.*s", (int)st.st_size, buff);

                        if (strstr((const char *)buff, "[ERROR]") != NULL)
                            ret = 2;
                    }
                    munmap((caddr_t)buff, st.st_size);
                }

                close(fd);
                unlink(TEST_CONF_LOG);
            }
            return ret;
        }
    }
    return 0;
}


static void sigchild(int sig)
{
    //printf( "signchild()!\n" );
    HttpSignals::orEvent(HS_CHILD);
}


#define BB_SIZE 32768
int LshttpdMain::allocatePidTracker()
{
    char *pBuf = allocateBlackBoard();
    if (pBuf == MAP_FAILED)
    {
        LOG_ERR_CODE((errno));
        return LS_FAIL;

    }
    m_pServer->setBlackBoard(pBuf);
    return 0;
}


char *LshttpdMain::allocateBlackBoard()
{
    char *pBuf = (char *) mmap(NULL, BB_SIZE, PROT_READ | PROT_WRITE,
                               MAP_ANON | MAP_SHARED, -1, 0);
    return pBuf;
}


void LshttpdMain::deallocateBlackBoard(char *pBuf)
{
    munmap(pBuf, BB_SIZE);
}


void LshttpdMain::releaseExcept(ChildProc *pCurProc)
{
    ChildProc *pProc;
    pProc = (ChildProc *)m_childrenList.pop();
    while (pProc)
    {
        if ((pProc != pCurProc) && (pProc->m_pBlackBoard))
            deallocateBlackBoard(pProc->m_pBlackBoard);
        m_pool.recycle(pProc);
        pProc = (ChildProc *)m_childrenList.pop();
    }
}


int LshttpdMain::getFirstAvailSlot()
{
    int mask = 2;
    int *pState;
    int i;
    int iNumChildren = HttpServerConfig::getInstance().getChildren();
    if (iNumChildren >= 32)
        pState = m_pProcState;
    else
        pState = (int *)&m_pProcState;
    for (i = 1; i <= iNumChildren; ++i)
    {
        if (!(*pState & mask))
            break;
        mask <<= 1;
        if (mask == 0)
        {
            ++pState;
            mask = 1;
        }
    }
    return i;
}


void LshttpdMain::setChildSlot(int num, int val)
{
    int *pState;
    if (num > HttpServerConfig::getInstance().getChildren())
        return;
    if (HttpServerConfig::getInstance().getChildren() >= 32)
        pState = m_pProcState;
    else
        pState = (int *)&m_pProcState;
    pState += num >> 5;
    int mask = 1 << (num & 31);
    *pState = (val) ? *pState | mask : *pState & ~mask;

}


void LshttpdMain::initAio()
{
    if ((HttpServerConfig::getInstance().getUseAio() == HttpServerConfig::AIO_POSIX
        && LsPosixAioReq::load())
#if defined(LS_AIO_USE_LINUX_AIO)
        || (HttpServerConfig::getInstance().getUseAio() == HttpServerConfig::AIO_LINUX_AIO
            && LinuxAio::getInstance().load())
#endif
#if defined(IOURING)
        || (HttpServerConfig::getInstance().getUseAio() == HttpServerConfig::AIO_IOURING
            && Iouring::getInstance().load())
#endif
        )
    {
        HttpServerConfig::getInstance().setUseAio(HttpServerConfig::AIO_OFF);
    }
}


#ifdef _PROFILE_
#include <sys/gmon.h>
#endif
void LshttpdMain::onNewChildStart(ChildProc * pProc)
{
#ifdef _PROFILE_
    extern char __executable_start;
    extern char __etext;
    monstartup ((u_long) &__executable_start, (u_long) &__etext);
#endif

    pProc->m_pid = getpid();
    HttpLog::updateLogPatternWithPid(pProc->m_pid);

    int cpu_count = HttpServerConfig::getInstance().getCpuAffinity();
    if (cpu_count > 0)
    {
        cpu_set_t       cpu_affinity;

        PCUtil::getAffinityMask(s_iCpuCount, pProc->m_iProcNo - 1, cpu_count,
                                &cpu_affinity);
        PCUtil::setCpuAffinity(&cpu_affinity);
    }
    setpgid(0, 0);
    m_pServer->setBlackBoard(pProc->m_pBlackBoard);
    m_pServer->setProcNo(pProc->m_iProcNo);
    //setAffinity( 0, pProc->m_iProcNo);  //TEST: need uncomment and debug
    releaseExcept(pProc);
    LsShmPool::setPid(pProc->m_pid);
    StdErrLogger::getInstance().movePipeFdToStdErr();
    m_pServer->startServing();
    //setIntercommFds(pProc->m_iProcNo);
    m_pServer->enableAioLogging();
    EvtcbQue::getInstance().initNotifier();
    initAio();
    if (m_fdAdmin != -1)
    {
        close(m_fdAdmin);
        m_fdAdmin = -1;
    }

#ifdef IS_LSCPD
    snprintf(argv0, 80, "lscpd (lscpd - #%02d)", pProc->m_iProcNo);
#else
    snprintf(argv0, 80, "openlitespeed (lshttpd - #%02d)", pProc->m_iProcNo);
#endif

    LsShmPool::setPid(pProc->m_pid);
    QuicEngine::setpid(pProc->m_pid);

    m_pool.recycle(pProc);
}

int LshttpdMain::startChild(ChildProc *pProc)
{
    if (!pProc->m_pBlackBoard)
    {
        pProc->m_pBlackBoard = allocateBlackBoard();
        if (!pProc->m_pBlackBoard)
            return LS_FAIL;
    }
    pProc->m_iProcNo = getFirstAvailSlot();
    if (pProc->m_iProcNo > HttpServerConfig::getInstance().getChildren())
        return LS_FAIL;
    preFork();
    pProc->m_pid = fork();
    if (pProc->m_pid == -1)
    {
        forkError(errno);
        return LS_FAIL;
    }
    if (pProc->m_pid == 0)
    {
        // Apply the filesystem view before AIO threads and module worker hooks.
        if (MainServerConfig::getInstance().getWorkerVault()
            && s_workerVault.enter())
        {
            LS_ERROR("[Worker vault] Worker setup failed: %s",
                     s_workerVault.error());
            _exit(LS_FAIL);
        }
        onNewChildStart(pProc);
        return 0;
    }

    if (GlobalServerSessionHooks->isEnabled(LSI_HKPT_MAIN_POSTFORK))
        GlobalServerSessionHooks->runCallbackNoParam(LSI_HKPT_MAIN_POSTFORK, NULL);
    postFork(pProc->m_pid);
    m_childrenList.push(pProc);
    pProc->m_iState = CP_RUNNING;
    setChildSlot(pProc->m_iProcNo, 1);

    ++m_curChildren;
    return pProc->m_pid;
}


void LshttpdMain::waitChildren()
{
    int rpid;
    int  stat;
    int ret;
    //printf( "waitpid()\n" );
    while ((rpid = ::waitpid(-1, &stat, WNOHANG)) > 0)
    {
        if (rpid == m_btCollectorPid)
        {
            // Not a worker; never report it as a crash.
            m_btCollectorPid = 0;
            if (WIFSIGNALED(stat))
                LS_ERROR("[Worker diagnostics] Collector %d killed by "
                         "signal %d.", rpid, WTERMSIG(stat));
            continue;
        }
        if (WIFEXITED(stat))
        {
            ret = WEXITSTATUS(stat);
            if (childDead(rpid))
                childExit(rpid, ret);
        }
        else if (WIFSIGNALED(stat))
        {
            int sig_num = WTERMSIG(stat);
            ret = childSignaled(rpid, sig_num,
#ifdef WCOREDUMP
                                WCOREDUMP(stat)
#else
                                - 1
#endif
                               );
            childDead(rpid);
        }
    }
}


int LshttpdMain::cleanUp(int pid, char *pBB)
{
    if (pBB)
    {
        LS_NOTICE("[AutoRestarter] cleanup children processes and "
                  "unix sockets belong to process %d !", pid);
        ((ServerInfo *)pBB)->cleanUp();
    }
    return 0;
}


int LshttpdMain::checkRestartReq()
{
    MainServerConfig  &MainServerConfigObj =  MainServerConfig::getInstance();
    ChildProc *pProc;
//    LinkedObj * pPrev = m_childrenList.head();
    pProc = (ChildProc *)m_childrenList.begin();
    while (pProc)
    {
        int restart = ((ServerInfo *)pProc->m_pBlackBoard)->getRestart();
        if (restart)
        {
            LS_NOTICE("Child Process:%d request a graceful server restart: %d ...",
                      pProc->m_pid, restart);
            const char *pAdminEmails = MainServerConfigObj.getAdminEmails();
            if (restart == 1 && (pAdminEmails) && (*pAdminEmails))
            {
                char achSubject[512];
                static struct utsname      s_uname;
                memset(&s_uname, 0, sizeof(s_uname));
                if (uname(&s_uname) == -1)
                    LS_WARN("uname() failed!");
                ls_snprintf(achSubject, sizeof(achSubject) - 1,
                            "LiteSpeed Web server %s on %s restarts "
                            "automatically to fix 503 Errors",
                            MainServerConfigObj.getServerName(), s_uname.nodename);
                EmailSender::send(
                    achSubject, pAdminEmails, "");
            }
            gracefulRestart();
            return 0;
        }
//        pPrev = pProc;
        pProc = (ChildProc *)pProc->next();
    }
    return 0;
}


int LshttpdMain::recoverShmCrash(ChildProc *pProc)
{
    if (((ServerInfo *)pProc->m_pBlackBoard)->isAdnsOp())
    {
        Adns::deleteCache();
    }
    return 0;
}


ChildProc *LshttpdMain::findChild(pid_t pid)
{
    ChildProc *pProc = (ChildProc *)m_childrenList.begin();
    while (pProc)
    {
        if (pProc->m_pid == pid)
            return pProc;
        pProc = (ChildProc *)pProc->next();
    }
    return NULL;
}


int LshttpdMain::childDead(int pid)
{
    ChildProc *pProc;
    LinkedObj *pPrev = m_childrenList.head();
    pProc = (ChildProc *)m_childrenList.begin();
    while (pProc)
    {
        if (pProc->m_pid == pid)
        {
            recoverShmCrash(pProc);
            cleanUp(pid, pProc->m_pBlackBoard);
            if (pProc->m_iState == CP_RUNNING)
            {
                setChildSlot(pProc->m_iProcNo, 0);
                --m_curChildren;
            }
            m_childrenList.removeNext(pPrev);
            m_pool.recycle(pProc);
            return 1;
        }
        else
        {
            pPrev = pProc;
            pProc = (ChildProc *)pProc->next();
        }
    }
    return 0;
}


int LshttpdMain::clearToStopApp()
{
    ChildProc *pProc;
    pProc = (ChildProc *)m_childrenList.begin();
    while (pProc)
    {
        ((ServerInfo *)pProc->m_pBlackBoard)->cleanPidList(1);
        pProc = (ChildProc *)pProc->next();
    }
    return 0;
}


void LshttpdMain::broadcastSig(int sig, int changeState)
{
    ChildProc *pProc;
    pProc = (ChildProc *)m_childrenList.begin();
    while (pProc)
    {
        if (pProc->m_pid > 0)
            kill(pProc->m_pid, sig);
        if ((changeState) && (pProc->m_iState == CP_RUNNING))
        {
            pProc->m_iState = CP_SHUTDOWN;
            setChildSlot(pProc->m_iProcNo, 0);
            --m_curChildren;
        }
        pProc = (ChildProc *)pProc->next();
    }
}


void LshttpdMain::stopAllChildren(int nowait)
{
    ChildProc *pProc;
    broadcastSig(SIGTERM, 0);

    long tmBeginWait = time(NULL);
    long tmEndWait;
    if (nowait)
        tmEndWait = tmBeginWait + 10;
    else
        tmEndWait = tmBeginWait + 300 +
                    HttpServerConfig::getInstance().getRestartTimeout();
    while ((m_childrenList.size() > 0) &&
           (time(NULL) < tmEndWait))
    {
        sleep(1);
        waitChildren();
    }

    if (m_childrenList.size() > 0)
    {
        pProc = (ChildProc *)m_childrenList.begin();
        while (pProc)
        {
            kill(pProc->m_pid, SIGKILL);
            cleanUp(pProc->m_pid, pProc->m_pBlackBoard);
            pProc = (ChildProc *)pProc->next();
        }
    }
    unlink(GRACEFUL_PID_FILE);
}


void LshttpdMain::applyChanges()
{
    LS_DBG_L("Applying new configuration. ");
    broadcastSig(SIGTERM, 1);
}


void LshttpdMain::gracefulRestart()
{
    LS_DBG_L("Graceful Restart... ");
    m_pServer->restartMark(0);
    if (m_fdAdmin != -1)
    {
        close(m_fdAdmin);
        m_fdAdmin = -1;
    }
    broadcastSig(SIGTERM, 1);
    s_tmDelayShutdown = 0;
    s_tmGraceful = DateTime::s_curTime;
    s_iRunning = 0;
    m_pidFile.closePidFile();
    unlink(getPidFile());
    m_pidFile.writePidFile(GRACEFUL_PID_FILE, m_pid);

    int pid = fork();
    if (!pid)
    {
        pid = getpid();
        LS_NOTICE( "Forked [%d] for graceful restart.", pid);

        LS_NOTICE( "Start passing listener sockets through forked child [%d].", pid);
        HttpLog::updateLogPatternWithPid(pid);
        m_pServer->passListeners();

        char achCmd[1024];
        int fd = StdErrLogger::getInstance().getStdErr();
        if (fd != 2)
            close(fd);
        int len = getFullPath("bin/litespeed", achCmd, 1024);
        achCmd[len - 10] = 0;
        chdir(achCmd);
        achCmd[len - 10] = '/';
        umask(022);
        LS_NOTICE( "Starting new instance: execute '%s'.", achCmd);
        if (execl(achCmd, "litespeed", NULL))
            LS_ERROR("Failed to start new instance of LiteSpeed Web server!");
        _exit(0);
    }
    if (pid == -1)
        LS_ERROR("Failed to restart the server!");
}


static void startTimer()
{
    struct itimerval tmv;
    memset(&tmv, 0, sizeof(struct itimerval));
    tmv.it_interval.tv_sec = 1;
    gettimeofday(&tmv.it_value, NULL);
    tmv.it_value.tv_sec = 0;
    tmv.it_value.tv_usec = 1000000 - tmv.it_value.tv_usec;
    setitimer(ITIMER_REAL, &tmv, NULL);
}


int LshttpdMain::guardCrash()
{
    long lLastForkTime  = DateTime::s_curTime = time(NULL);
    int  iForkCount     = 0;
    int  ret            = 0;
    int  iNumChildren = HttpServerConfig::getInstance().getChildren();
    struct pollfd   pfds[3] = {{-1, 0, 0}, {-1, 0, 0}, {-1, 0, 0}};
    HttpSignals::init(sigchild);
    if (iNumChildren >= 32)
    {
        m_pProcState = (int *)malloc(((iNumChildren >> 5) + 1) * sizeof(
                                         int));
        memset(m_pProcState, 0, ((iNumChildren >> 5) + 1) * sizeof(int));
    }
    if (!MainServerConfig::getInstance().getDisableWebAdmin())
    {
        startAdminSocket();
    }
    else
        m_fdAdmin = -1;

    if (m_fdCmd != -1)
    {
        pfds[0].fd = m_fdCmd;
        pfds[0].events = POLLIN;
    }

    if (m_fdAdmin != -1)
    {
        pfds[1].fd = m_fdAdmin;
        pfds[1].events = POLLIN;

    }

    pfds[2].fd = StdErrLogger::getInstance().getfd();
    pfds[2].events = POLLIN;

    s_iRunning = 1;

    LS_NOTICE("Instance is ready for service. m_fdCmd %d, m_fdAdmin %d.", m_fdCmd, m_fdAdmin);
    m_pServer->restartMark(2);

    m_pServer->adjustListeners(iNumChildren);

    startTimer();

    while (s_iRunning > 0)
    {
        if (DateTime::s_curTime - lLastForkTime > 60)
        {
            iForkCount = 0;
            lLastForkTime = DateTime::s_curTime;
        }
        else
        {

            if (iForkCount > (iNumChildren << 3))
            {
                ret = forkTooFreq();
                if (ret > 0)
                    break;
                iForkCount = -1;
            }
            else if (iForkCount >= 0)
            {
                while (m_curChildren < iNumChildren)
                {
                    ++iForkCount;
                    ChildProc *pProc = m_pool.get();
                    if (pProc)
                    {
                        ret = startChild(pProc);
                        if (ret == 0)    //children process
                            return 0;
                        else if (ret == -1)
                            m_pool.recycle(pProc);
                    }
                }
            }
        }
        ret = ::poll(pfds, 3, 1000);
        if (ret > 0)
        {
            //LS_NOTICE("guardCrash poll return %d.", ret);
            if (pfds[0].revents && m_fdCmd != -1)
                processChildCmd();
            else if (pfds[1].revents && m_fdAdmin != -1)
            {
                if (pfds[1].revents == POLLNVAL)
                {
                    closeAdminSocket();
                    pfds[1].fd = -1;
                }
                else
                    acceptAdminSockConn();
            }
            else if (pfds[2].revents)
                StdErrLogger::getInstance().handleEvents(POLLIN);
            continue;
        }

        if (HttpSignals::gotEvent())
            processSignal();
        if ((s_tmDelayShutdown > 0)&&(DateTime::s_curTime > s_tmDelayShutdown))
        {
            LS_NOTICE("Delayed shutdown timeout reached, stop server...");
            s_iRunning = -1;
        }
    }
    if (m_childrenList.size() > 0)
        stopAllChildren(s_iRunning < 0);

    //Server Exit hookpoint called here
    if (GlobalServerSessionHooks->isEnabled(LSI_HKPT_MAIN_ATEXIT))
        GlobalServerSessionHooks->runCallbackNoParam(LSI_HKPT_MAIN_ATEXIT, NULL);

    LS_NOTICE("Server Stopped!\n");
    exit(ret);
}


void LshttpdMain::processSignal()
{
    if (HttpSignals::gotSigAlarm())
        onGuardTimer();
    if (HttpSignals::gotSigStop())
    {
        LS_NOTICE("SIGTERM received, stop server...");
        struct rusage rself;
        struct rusage rchildren;
        getrusage(RUSAGE_SELF, &rself);
        getrusage(RUSAGE_CHILDREN, &rchildren);
        LS_NOTICE("Parent CPU %ld.%ld seconds user time, %ld.%ld seconds system time\n"
                  "Child tasks %ld.%ld seconds user time, %ld.%ld seconds system time\n",
                  rself.ru_utime.tv_sec, rself.ru_utime.tv_usec,
                  rself.ru_stime.tv_sec, rself.ru_stime.tv_usec,
                  rchildren.ru_utime.tv_sec, rchildren.ru_utime.tv_usec,
                  rchildren.ru_stime.tv_sec, rchildren.ru_stime.tv_usec);
        s_iRunning = -1;
    }
    if (HttpSignals::gotSigUsr1())
    {
        LS_NOTICE("Server Restart Request via Signal...");
        gracefulRestart();
    }
    if (HttpSignals::gotSigHup())
    {
        LS_NOTICE("SIGHUP received, start count down to stop server...");
        s_tmDelayShutdown = DateTime::s_curTime + 1;
    }

//     if ( HttpSignals::gotSigHup() )
//     {
//         LS_NOTICE( "SIGHUP received, Reloading configuration file..."));
//         if ( reconfig() == -1)
//         {
//             s_iRunning = 0;
//             return;
//         }
//         applyChanges();
//     }
    if (HttpSignals::gotSigChild())
        waitChildren();
    HttpSignals::resetEvents();
}


/*
void LshttpdMain::setAffinity( pid_t pid, int cpuId )
{
    if (numCPU <= 1)
        return ;

#ifndef LSWS_NO_SET_AFFINITY
    cpu_set_t mask;
    CPU_ZERO(&mask);
    CPU_SET((cpuId - 1)% numCPU, &mask);
    if (SET_AFFINITY(pid, sizeof(cpu_set_t), &mask) < 0)
        LS_ERROR( "[main] setAffinity error, pid %d cpuId %d [numCPU=%d]", pid, cpuId, numCPU ));
    else
        LS_DBG_L( "[main] setAffinity, pid %d cpuId %d [numCPU=%d]", pid, cpuId, numCPU );
#endif
}
*/


#if defined(macintosh) || defined(__APPLE__) || defined(__APPLE_CC__)
#include <crt_externs.h>
#else
extern char ** environ;
#endif
void LshttpdMain::cleanEnvVars()
{
    char **env;
#if defined(macintosh) || defined(__APPLE__) || defined(__APPLE_CC__)
    env = *_NSGetEnviron();
#else
    env = environ;
#endif
    while( env != NULL && *env != NULL )
    {
        if (
                !strncmp( *env, "PATH=", sizeof("PATH=") - 1)
            // ||  !strncmp( *env, "HOME=", sizeof("HOME=") - 1 )
            ||  !strncmp( *env, "CWD=", sizeof("CWD=") - 1 )
            // ||  !strncmp( *env, "IFS=", sizeof("IFS=") - 1 )
            ||  !strncmp( *env, "LD_LIBRARY_PATH=", sizeof("LD_LIBRARY_PATH=") - 1)
            )
        {
            ++env;
        }
        else {
            char ** del = env;
            do
                *del = del[1];
            while( *del++ );
        }
        if (-1 == setenv("IFS", " \t\n", 1))
        {
                LS_ERROR("Could not reset IFS!");
        }
    }
}


int LshttpdMain::startCmdChannel()
{
    int fds[2];
    if (socketpair(AF_UNIX, SOCK_DGRAM, 0, fds) == -1)
    {
        m_fdCmd = -1;
    }
    else
    {
        fcntl(fds[0], F_SETFD, FD_CLOEXEC);
        fcntl(fds[1], F_SETFD, FD_CLOEXEC);
        fcntl(fds[0], F_SETFL, fcntl(fds[0], F_GETFL, 0) | O_NONBLOCK);
        m_fdCmd = fds[0];
        MainServerConfig::getInstance().setGlobalfdCmd(fds[1]);
    }
    return 0;
}


enum
{
    FIX_CACHE_CREATE_ROOT,
    FIX_CACHE_UPDATE_PERM,
    FIX_CACHE_REMOVE_OLD,
    EXTAPP_KILL,
};

//Currently we only support EXTAPP_KILL type
static int parseChildCmd(const char *pAction)
{
    if (strcasecmp(pAction, "createcacheroot") == 0)
        return FIX_CACHE_CREATE_ROOT;
    else if (strcasecmp(pAction, "fixcacheperm") == 0)
        return FIX_CACHE_UPDATE_PERM;
    else if (strcasecmp(pAction, "removecacheroot") == 0)
        return FIX_CACHE_REMOVE_OLD;
    else if (strcasecmp(pAction, "extappkill") == 0)
        return EXTAPP_KILL;
    else
        return -1;
}


#if defined(__FreeBSD__ ) || defined(__NetBSD__) || defined(__OpenBSD__) \
    || defined(macintosh) || defined(__APPLE__) || defined(__APPLE_CC__)
#include <sys/types.h>
#include <sys/sysctl.h>
#include <sys/user.h>
static long getProcessNameStartTime(int pid, char *proc_name)
{
    int             mib[4];
    size_t          len;
    struct kinfo_proc   kp;

    len = 4;
    mib[0] = CTL_KERN;
    mib[1] = KERN_PROC;
    mib[2] = KERN_PROC_PID;
    mib[3] = pid;
    len = sizeof(kp);
    if (sysctl(mib, 4, &kp, &len, NULL, 0) != 0) {
        return -1;
    }
    memccpy(proc_name, kp.ki_comm, 0, COMMLEN + 1);

    return kp.ki_start.tv_sec;
}
#endif


#if defined(linux) || defined(__linux) || defined(__linux__) || defined(__gnu_linux__)

static long s_boot_time = 0;
static long s_jiffies_per_sec = 100;
static long getBootTime()
{
    if (s_boot_time)
        return s_boot_time;
    s_jiffies_per_sec = sysconf(_SC_CLK_TCK);
    char stat_buf[40960];
    int fd = open("/proc/stat", O_RDONLY | O_NONBLOCK);

    if (fd < 0)
        return -1;

    int ret = read(fd, stat_buf, sizeof(stat_buf));

    close(fd);

    if (ret < 0)
        return -1;

    char *p = (char *)memmem(stat_buf, ret, "btime ", 6);
    if (!p)
        return -1;
    p += 6;

    sscanf(p,"%lu", &s_boot_time);
    return s_boot_time;
}


static long getProcessNameStartTimeSinceBoot(int pid, char *proc_name)
{
    char stat_buf[4096];
    char proc_pid_path[80];
    snprintf(proc_pid_path, sizeof(proc_pid_path), "/proc/%d/stat", pid);
    int fd = open(proc_pid_path, O_RDONLY | O_NONBLOCK);

    if(fd < 0)
        return -1;

    int ret = read(fd, stat_buf, sizeof(stat_buf));
    close(fd);

    if(ret < 0)
        return -1;
    char *pName = (char *)memchr(stat_buf, '(', ret);
    if (!pName)
        return -1;
    ++pName;

    char *p = (char *)memchr(stat_buf, ')', ret);
    if (!p)
        return -1;
    if (p - pName <= 0 || p - pName > 255)
        return -1;
    memcpy(proc_name, pName, p - pName);
    proc_name[p - pName] = '\0';

    char *end = p + ret;
    p += 2;
    int i;
    for(i = 0; i < 19; ++i)
    {
        p = (char *)memchr(p, ' ', end - p);
        if (!p)
            return -1;
        ++p;
    }
    long diff = strtol(p, NULL, 10);
    return diff;
}


static long getProcessNameStartTime(int pid, char *proc_name)
{
    long diff = getProcessNameStartTimeSinceBoot(pid, proc_name);
    if (diff == -1)
        return -1;
    long boot_time = getBootTime();
    if (boot_time == -1)
        return -1;
    long real = boot_time + diff / s_jiffies_per_sec;
    return real;
}
#endif


struct KillData
{
    long start_time;
    int pid;
    int kill_type;
};

#include <util/objarray.h>
typedef TObjArray<KillData> KillTracker;

static KillTracker *s_pKillTrackerFree = NULL;
static KillTracker *s_pKillTrackerCur = NULL;


static int killExtApp(char *pCmd, int cmdLen)
{
    char *colon = (char *)memchr(pCmd, ':', cmdLen);
    if (!colon)
        return -1;
    *colon++ = 0;
    int pid = atoi(pCmd);
    int kill_type = atoi(colon);

    colon = (char *)memchr(colon, ':', pCmd + cmdLen - colon);
    long timestamp = 0;
    if (colon)
    {
        ++colon;
        timestamp = atol(colon);
    }
    char proc_name[256];
    long start_time = getProcessNameStartTime(pid, proc_name);
    if (start_time == -1)
    {
        LS_INFO("Failed to get process [%d] start time, not running, skip killing.", pid);
        return -1;
    }

    if (timestamp && start_time - timestamp > 60)
    {
        LS_INFO("process [%d] start time does match, skip killing, expected: %ld, get: %ld.", pid, timestamp, start_time);
        return -1;
    }

    if (strcmp(proc_name, "systemd-journald") == 0
        || strcmp(proc_name, "dovecot") == 0)
    {
        LS_INFO("Process %d (%s) should not be killed, skip.", pid, proc_name);
        return -1;
    }

    static int s_sigKillType[3] = { SIGUSR1, SIGTERM, SIGKILL };
    if (pid > 1 && kill_type >= KILL_TYPE_USR1 && kill_type <= KILL_TYPE_KILL)
    {
        if (::kill(pid, s_sigKillType[ kill_type + 4 ]) == 0)
        {
            LS_INFO("[CLEANUP] Send signal: %d to process: %d (%s)",
                    s_sigKillType[ kill_type + 4 ], pid, proc_name);
        }
        if (kill_type == KILL_TYPE_TERM)
        {
            if (s_pKillTrackerCur == NULL)
                s_pKillTrackerCur = new KillTracker();
            KillData * data = s_pKillTrackerCur->newObj();
            if (data)
            {
                data->pid = pid;
                data->kill_type = kill_type;
                data->start_time = start_time;
            }
        }
    }
    return 0;
}


static void onTimerCheckKill()
{
    KillTracker *p = s_pKillTrackerFree;
    s_pKillTrackerFree = s_pKillTrackerCur;
    s_pKillTrackerCur = p;
    if (!p)
        return;
    KillTracker::iterator iter;
    for(iter = p->begin(); iter != p->end(); ++iter)
    {
        char proc_name[256];
        long start_time = getProcessNameStartTime(iter->pid, proc_name);
        if (start_time != -1 && start_time == iter->start_time)
        {
            if (::kill(iter->pid, SIGKILL) == 0)
            {
                LS_INFO("[CLEANUP] Process %d (%s) wont stop after SIGTERM, send SIGKILL.",
                        iter->pid, proc_name);
            }
        }
    }
    p->clear();
}


int LshttpdMain::processChildCmd()
{
    char achBuf[4096];
    int n = read(m_fdCmd, &achBuf, 4095);
    if (n > 0)
    {
        achBuf[n] = 0;
        LS_NOTICE("Cmd from child: [%.*s]", n, achBuf);

        char *colon = (char *)memchr(achBuf, ':', n);
        if (!colon)
            return 0;
        *colon++ = 0;
        int action = parseChildCmd(achBuf);
        if (action == EXTAPP_KILL)
        {
            return killExtApp(colon, &achBuf[n] - colon);
        }
//         else if (action >= 0)
//         {
//             return fixCacheDir(action, colon, &achBuf[n] - colon);
//         }
        else
        {
            return -1;
        }
    }
    return 0;
}

