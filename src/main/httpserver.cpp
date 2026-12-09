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

#include <config.h>

#include "httpserver.h"

#include <adns/adns.h>

#include "edio/aiooutputstream.h"
#if IOURING
#include "edio/iouring.h"
#include "edio/lsiouringreq.h"
#endif
#if defined(LS_AIO_USE_LINUX_AIO)
#include "edio/lslinuxaioreq.h"
#endif
#include "edio/lsposixaioreq.h"
#include <edio/multiplexer.h>
#include <edio/multiplexerfactory.h>
#include <edio/sigeventdispatcher.h>

#include <extensions/extworker.h>
#include <extensions/localworker.h>
#include <extensions/localworkerconfig.h>
#include <extensions/cgi/cgidworker.h>
#include <extensions/cgi/lscgiddef.h>
#include <extensions/cgi/suexec.h>
#include <extensions/cgi/cgidconfig.h>
#include <extensions/registry/extappregistry.h>
#include <extensions/registry/appconfig.h>

#include <http/accesslog.h>
#include <http/clientcache.h>
#include <http/connlimitctrl.h>
#include <http/contextlist.h>
#include <http/denieddir.h>
#include <http/eventdispatcher.h>
#include <http/handlerfactory.h>
#include <http/handlertype.h>
#include <http/httpaiosendfile.h>
#include <http/httpcgitool.h>
#include <http/httpcontext.h>
#include <http/httpdefs.h>
#include <http/httplistener.h>
#include <http/httplistenerlist.h>
#include <http/httplog.h>
#include <http/httpmime.h>
#include <http/multipartbodyguard.h>
#include <http/httpresourcemanager.h>
#include <http/httprespheaders.h>
#include <http/httpserverconfig.h>
#include <http/httpserverversion.h>
#include <http/httpsignals.h>
#include <http/httpstats.h>
#include <http/httpstatuscode.h>
#include <http/httpvhost.h>
#include <http/httpvhostlist.h>
#include <http/iptogeo2.h>
#include <http/iptoloc.h>
#include <http/ntwkiolink.h>
#include <http/platforms.h>
#include <http/recaptcha.h>
#include <http/serverprocessconfig.h>
#include <http/staticfilecache.h>
#include <http/staticfilecachedata.h>
#include <http/stderrlogger.h>
#include <http/vhostmap.h>
#include <http/useacme.h>
#include <http/clientinfo.h>

#include <log4cxx/appender.h>
#include <log4cxx/logger.h>
#include <lsr/ls_odc.h>
#include <lsr/ls_strtool.h>
#include <lsr/ls_time.h>

#include <main/configctx.h>
#include <main/mainserverconfig.h>
#include <main/plainconf.h>
#include <main/serverinfo.h>
#include <main/serverodc.h>
#include <main/workerstoredirs.h>
#include <main/zconfclient.h>
#include <main/zconfmanager.h>

#include <quic/quicengine.h>
#include <quic/udplistener.h>

#include <shm/lsshm.h>
#include <sslpp/sslcontext.h>
#include <sslpp/sslcontextconfig.h>
#include <sslpp/sslengine.h>
#include <sslpp/sslocspstapling.h>
#include <sslpp/sslsesscache.h>
#include <sslpp/sslticket.h>
#include <sslpp/sslutil.h>

#include <util/accesscontrol.h>
#include <util/accessdef.h>
#include <util/autostr.h>
#include <util/daemonize.h>
#include <util/datetime.h>
#include <util/gpath.h>
#include <util/pcregex.h>
#include <util/pcutil.h>
#include <util/vmembuf.h>
#include <util/xmlnode.h>
#include <util/stringtool.h>
#include <util/sysinfo/nicdetect.h>
#include <util/sysinfo/systeminfo.h>
#include <util/ni_fio.h>
#include <util/stringtool.h>

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pwd.h>
#include <stdio.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <sys/utsname.h>

#include <new>
#include <util/httpfetch.h>

#ifdef RUN_TEST
#include <httpdtest.h>
#include <extensions/fcgi/fcgiapp.h>
#include <extensions/fcgi/fcgiappconfig.h>
#include <extensions/jk/jworker.h>
#include <extensions/jk/jworkerconfig.h>
#include <http/htauth.h>
#include <http/httpresp.h>
#include <http/httpsession.h>
#endif


#define USE_REUSEPORT_BY_DEFAULT    1

#if defined(linux) || defined(__linux) || defined(__linux__) || defined(__gnu_linux__)
#include <sys/prctl.h>
#endif

#if defined(__FreeBSD__ ) || defined(__NetBSD__) || defined(__OpenBSD__) \
    || defined(macintosh) || defined(__APPLE__) || defined(__APPLE_CC__)
#include <sys/sysctl.h>
#endif

#define FILEMODE            0644

static int s_achPid[256];
static int s_curPid = 0;
//int     SslContext::s_iEnableMultiCerts = 0;
static int s_lsquic_inited;

const char *sStatDir = DEFAULT_TMP_DIR;

static void sigchild(int sig)
{
    int status, pid;
    while (true)
    {
        pid = waitpid(-1, &status, WNOHANG | WUNTRACED);
        if (pid <= 0)
        {
            //if ((pid < 1)&&( errno == EINTR ))
            //    continue;
            break;
        }
        if (s_curPid < 256)
            s_achPid[s_curPid++] = pid;
        //PidRegistry::remove( pid );
    }
    HttpSignals::orEvent(HS_CHILD);
}


void HttpServer::cleanPid()
{
    int pid;
    sigset_t newmask, oldmask;
    ExtWorker *pWorker;

    sigemptyset(&newmask);
    sigaddset(&newmask, SIGCHLD);
    if (sigprocmask(SIG_BLOCK, &newmask, &oldmask) < 0)
        return ;

    while (s_curPid > 0)
    {
        pid = s_achPid[--s_curPid];
        LS_DBG_L("Remove pid: %d", pid);
        pWorker = PidRegistry::remove(pid);
        if (pWorker)
            pWorker->removePid(pid);
    }
    sigprocmask(SIG_SETMASK, &oldmask, NULL);

}


LS_SINGLETON(HttpServer);


class HttpServerImpl
{
    friend class HttpServer;

private:

    // members
    HttpVHostMap        m_vhosts;
    HttpVHostMap        m_orgVHosts;
    VHostList           m_toBeReleasedVHosts;
    EventDispatcher     m_dispatcher;
    HttpListenerList    m_listeners;
    HttpListenerList    m_oldListeners;
    HttpListenerList    m_toBeReleasedListeners;
    ContextList         m_toBeReleasedContext;
    HttpContext         m_serverContext;
    AccessControl       m_accessCtrl;
    AutoStr             m_sSwapDirectory;
    AutoStr2            m_sRTReportFile;
    AutoStr2            m_sRTReportFileJson;
    AutoStr2            m_sIpv4;
    AutoStr2            m_sIpv6;
    HttpMime            m_httpMime;
    long                m_lStartTime;
    pid_t               m_pid;
    gid_t               m_pri_gid;
    HttpFetch          *m_pAutoUpdFetch[3];
    QuicEngine         *m_pQuicEngine;
    int                 m_iWebAdminEnabled;

    HttpServerImpl(const HttpServerImpl &rhs);
    void operator=(const HttpServerImpl &rhs);

    // interface functions
    HttpServerImpl(HttpServer *pServer)
        : m_sSwapDirectory(DEFAULT_SWAP_DIR)
        , m_pri_gid(0)
        , m_pQuicEngine(NULL)
        , m_iWebAdminEnabled(0)
    {
        ClientCache::initObjPool();
        ExtAppRegistry::init();
        HttpMime::setMime(&m_httpMime);
        m_serverContext.allocateInternal();
        HttpRespHeaders::buildCommonHeaders();
        m_sRTReportFile = DEFAULT_TMP_DIR "/.rtreport";
        SslContext::setSniLookupCb(VHostMapFindSslContext);
        memset(m_pAutoUpdFetch, 0, sizeof(m_pAutoUpdFetch));
    }

    ~HttpServerImpl()
    {
    }

    int initAdns()
    {
        ServerProcessConfig &procConfig = ServerProcessConfig::getInstance();
        if (Adns::getInstance().init() == -1)
            return LS_FAIL;
        if (Adns::getInstance().initShm(procConfig.getWrkUid(),
                                        procConfig.getGid()) == -1)
            return LS_FAIL;
        MultiplexerFactory::getMultiplexer()->add(&Adns::getInstance(),
                POLLIN | POLLHUP | POLLERR);
        return 0;
    }

    int initAioSendFile()
    {
        HttpAioSendFile *pHasf = new HttpAioSendFile();
        if (pHasf->initNotifier(MultiplexerFactory::getMultiplexer()))
            return LS_FAIL;
        else if (pHasf->startProcessor())
            return LS_FAIL;
        HttpAioSendFile::setHttpAioSendFile(pHasf);
        return HttpResourceManager::getInstance().initAiosfcbPool();
    }

    void releaseAll();
    int isServerOk();
    int setupSwap();
    void setSwapDir(const char *pDir);
    const char *getSwapDir() const     {   return m_sSwapDirectory.c_str();    }

    int start();
    int shutdown();
    void adjustListeners(int iNumChildren);
    int gracefulShutdown();
    int generateStatusReport();
    int generateStatusJsonReport();
    int generateResetAppsReport();
    void setRTReportName(int proc);
    int generateRTReport();
    int generateRTJsonReport();
    int generateProcessReport(int fd);
    int generateProcessJsonReport(AutoBuf *buf);
    HttpListener *newTcpListener(const char *pName, const char *pAddr, int reuseport);

    HttpListener *addListener(const char *pName, const char *pAddr, int reuseport);
    HttpListener *addListener(const char *pName)
    {   return addListener(pName, pName, 1);     }

    int removeListener(const char *pName);

    HttpListener *getListener(const char *pName)
    {
        return m_listeners.get(pName, NULL);
    }

    int addVHost(HttpVHost *pVHost);
    int removeVHost(const char *pName);
    HttpVHost *getVHost(const char *pName) const
    {
        return m_vhosts.get(pName);
    }

    int enableVHost(const char *pVHostName, int enable);
    int updateVHost(const char *pVHostName, HttpVHost *pVHost);
    void updateMapping();
    void beginConfig();
    void endConfig(int error);
    void offsetChroot();

    int removeVHostFromListener(const char *pListenerName,
                                const char *pVHostName);
    int mapListenerToVHost(const char *pListenerName,
                           const char *pKey,
                           const char *pVHostName);
    int mapListenerToVHost(HttpListener *pListener,
                           const char *pKey,
                           const char *pVHostName);
    int mapListenerToVHost(HttpListener *pListener,
                           HttpVHost    *pVHost,
                           const char *pDomains);


    void checkOLSUpdate();
    void onTimer();
    void onTimerDaily();
    void onTimer60Secs();
    void onTimer30Secs();
    void onTimer10Secs();
    void onTimerSecond();

    void setBlackBoard(char *pBB);

    int restartMark(int cmd);

    int  cleanUp(int pid, char *pBlackBoard);
    int  initSampleServer();
    int  initLscpd();
    int  reinitMultiplexer();
    int  authAdminReq(char *pAuth);

    void recycleContext(HttpContext *pContext)
    {
        pContext->setLastMod(DateTime::s_curTime);
        m_toBeReleasedContext.add(pContext, 1);
    }
    int addVirtualHostMapping(HttpListener *pListener, const char *value,
                              const char *pVHostName);
    int addVirtualHostMapping(HttpListener *pListener, const XmlNode *pNode,
                              const char *pVHostName);
    int configVirtualHostMappings(HttpListener *pListener,
                                  const XmlNode *pNode,
                                  const char *pVHostName);
    int configListenerVHostMap(const XmlNode *pRoot,
                               const char *pVHostName);

    void configCRL(const XmlNode *pNode, SslContext *pSsl);
    SslContext *newSSLContext(const XmlNode *pNode,
                              const char *pName, SslContext *pOldContext);
    int configStapling(const XmlNode *pNode, SslContextConfig *pConf);

    int enableQuicListener(HttpListener *pListener);
    HttpListener *configListener(const XmlNode *pNode, int isAdmin);
    int configListeners(const XmlNode *pRoot, int isAdmin);

    int startAdminListener(const XmlNode *pRoot, const char *pName);
    int startListeners(const XmlNode *pRoot);

    void mapDomainList(const XmlNode *pListenerNodes, HttpVHost *pVHost);
    int enableWebConsole();
    void setAdminThrottleLimits(HttpVHost *pVHostAdmin);
    int loadWebAdminAcl(AutoStr2 &sAcl);
    HttpVHost *createAdminVhost(LocalWorker *pFcgiApp, const char *pAcl,
                                int iChrootLen, char *pchPHPBin,
                                size_t phpBinLen);
    LocalWorker *createAdminPhpApp(const char *pChroot, int iChrootLen,
                                   const char *pURI, char *pchPHPBin,
                                   size_t szPhpBin);
    const char *configAdminPhpUri(const XmlNode *pNode);
    int configAdminConsole(const XmlNode *pNode);
    int configSysShmDirs(ConfigCtx *pConfigCtx, char *pConfDir);
    int configTuning(const XmlNode *pRoot);
    void setMaxConns(int32_t conns);
    void setMaxSSLConns(int32_t conns);
    int configSecurity(const XmlNode *pRoot);
    int configAccessDeniedDir(const XmlNode *pNode);

    void maybeDownloadQuicCloudTrustIp();
    static int asyncDownloadQuicCloudIpCb(void *pArg, HttpFetch *pHttpFetch);
    void asyncDownloadQuicCloudTrustIp();
    int downloadQuicCloudTrustIp();
    void gracefulRestartIfIpsChange();
    void updateQuicCloudTrustIp(bool force);
    void addCfTrustIp();
    void addLocalTrustIp();
    void detectAllIps();

    int denyAccessFiles(HttpVHost *pVHost, const char *pFile, int regex);
    int configMime(const XmlNode *pRoot);
    int  testAndFixDirs(int parentFd, const char *pName, uid_t uid, gid_t gid,
                        mode_t mod);
    void fixServerDirs(uid_t uid, uid_t wrkUid, gid_t gid);
    void fixConfDirsPermission();

    int configServerBasic2(const XmlNode *pRoot, const char *pSwapDir);
    int configMultiplexer(const XmlNode *pNode);
    void configVHTemplateToListenerMap(const XmlNodeList *pList,
                                       TPointerList<HttpListener> &listeners,
                                       XmlNode *pVhConfNode, XmlNode *pTmpConfNode, const char *pTemplateName);
    int configVHTemplate(const XmlNode *pNode);
    int configVHTemplates(const XmlNode *pRoot);
    int configVHosts(const XmlNode *pRoot);
    int configServerBasics(int reconfig, const XmlNode *pRoot);
    int configModules(const XmlNode *pRoot);
    int initGroups();
    int loadAdminConfig(XmlNode *pRoot);
    int configIpToGeo(const XmlNode *pNode);
    int configIpToLoc(const XmlNode *pNode);
    int configChroot(const XmlNode *pRoot);
    int configServer(int reconfig, XmlNode *pRoot);
    void enableCoreDump();
    int changeUserChroot();
//     int reconfigVHost( const char *pVHostName, HttpVHost * &pVHost, XmlNode* pRoot );
//     void reconfigVHost( char *pVHostName, XmlNode* pRoot );
    void setServerRoot(const char *pRoot);
    int initServer(XmlNode *pRoot, int reconfig);
    int initServer(XmlNode *pRoot, int &iReleaseXmlTree, int reconfig);

    void verifyStatDir(const char *path);

    void configZconfSvrConf(const XmlNode *pRoot);

    int configLsrecaptchaWorker(const XmlNode *pNode);
    int configLsrecaptchaContexts();
    int initLsrecaptcha(const XmlNode * pNode);

    int initQuic(const XmlNode *pNode);
    void initQuicEngine(const char *pShmDir,
                        const struct lsquic_engine_settings *settings,
                        const char *quicLogLevel);

public:
    void hideServerSignature(int sv);

    void addQuicEngine(QuicEngine *pEngine)
    {   m_pQuicEngine = pEngine;    }

    QuicEngine *getQuicEngine() const
    {   return m_pQuicEngine;   }

};

#include <http/userdir.h>
#include <http/reqparserparam.h>
#include <http/httplistener.h>
#include <http/httplistener.h>

int HttpServerImpl::authAdminReq(char *pAuth)
{
    char *pEnd = strchr(pAuth, '\n');
    if (strncasecmp(pAuth, "auth:", 5) != 0)
    {
        LS_ERROR("[ADMIN] missing authentication.");
        return LS_FAIL;
    }
    if (!pEnd)
    {
        LS_ERROR("[ADMIN] missing '\n' in authentication request.");
        return LS_FAIL;
    }
    char *pUserName = pAuth + 5;
    char *pPasswd = (char *)memchr(pUserName, ':', pEnd - pUserName);
    int nameLen;
    if (!pPasswd)
    {
        LS_ERROR("[ADMIN] invald authenticator.");
        return LS_FAIL;
    }
    nameLen = pPasswd - pUserName;
    *pPasswd++ = 0;
    HttpVHost *pAdmin = m_vhosts.get(DEFAULT_ADMIN_SERVER_NAME);
    if (!pAdmin)
    {
        LS_ERROR("[ADMIN] missing admin vhost.");
        return LS_FAIL;
    }
    UserDir *pRealm = pAdmin->getRealm(ADMIN_USERDB);
    if (!pRealm)
    {
        LS_ERROR("[ADMIN] missing authentication realm.");
        return LS_FAIL;
    }
    *pEnd = 0;
    int ret = pRealm->authenticate(NULL, pUserName, nameLen, pPasswd,
                                   ENCRYPT_PLAIN, NULL);
    if (ret != 0) {
        LS_DBG("[ADMIN] UserName %.*s, Password %s", nameLen, pUserName, pPasswd);
        LS_ERROR("[ADMIN] authentication failed!");
    }
    *pEnd = '\n';
    return ret;
}


static int isDefaultTmpDir(const char *path)
{
    struct stat pathSt, tmpSt;
    return stat(path, &pathSt) == 0
           && stat(DEFAULT_TMP_DIR, &tmpSt) == 0
           && pathSt.st_dev == tmpSt.st_dev && pathSt.st_ino == tmpSt.st_ino;
}


static const char *safeDefaultStatDir()
{
    struct stat st;
    if (stat("/dev/shm", &st) == 0 && S_ISDIR(st.st_mode))
        return "/dev/shm/ols/status";
    static char path[MAX_PATH_LEN];
    const char *root = MainServerConfig::getInstance().getServerRoot();
    int rootLen = strlen(root);
    while (rootLen > 1 && root[rootLen - 1] == '/')
        --rootLen;
    int n = snprintf(path, sizeof(path), "%.*s/tmp/status", rootLen, root);
    return n > 0 && n < (int)sizeof(path) ? path : NULL;
}


// The server root is trusted like /tmp; it may itself sit behind a symlink.
static int openConfiguredDir(const char *path, int createMode)
{
    const char *root = MainServerConfig::getInstance().getServerRoot();
    size_t len = strlen(root);
    while (len > 1 && root[len - 1] == '/')
        --len;
    if (len > 1 && strncmp(path, root, len) == 0 && path[len] == '/')
    {
        const char *rel = path + len;
        while (*rel == '/')
            ++rel;
        if (*rel)
        {
            AutoStr2 base(root, len);
            return GPath::openDir(base.c_str(), rel, createMode);
        }
    }
    return GPath::openDir(path, createMode);
}


static int openWorkerCacheDir(const char *path, int createMode)
{
    int fd = openConfiguredDir(path, createMode);
    if (fd == -1 || getuid() != 0)
        return fd;
    ServerProcessConfig &proc = ServerProcessConfig::getInstance();
    if (fchown(fd, proc.getWrkUid(), proc.getGid()) == -1)
    {
        int err = errno;
        close(fd);
        errno = err;
        return -1;
    }
    return fd;
}


static int prepareWorkerCacheDir(const char *path, int createMode)
{
    if (MainServerConfig::getInstance().getConfTestMode())
        return 0;
    int fd = openWorkerCacheDir(path, createMode);
    if (fd == -1)
        return -1;
    close(fd);
    return 0;
}


// Takes the store of the current worker account in the compressed static
// file cache directory, opened as pOpenPath, and appends its directory, if
// any, to pPath, the path workers use. Copies made by a previous worker
// account are removed in the background.
static void prepareCompressCacheStore(const char *pOpenPath, char *pPath,
                                      size_t size)
{
    static int s_storeFd = -1;
    if (MainServerConfig::getInstance().getConfTestMode())
        return;
    size_t len = strlen(pPath);
    if (len == 0 || len + 2 > size)
        return;
    int fd = openWorkerCacheDir(pOpenPath, 0700);
    if (fd != -1)
    {
        WorkerStoreDirs::noteStorageDir(fd, pOpenPath);
        if (pPath[len - 1] != '/')
            lstrncat(pPath, "/", size);
        fd = WorkerStoreDirs::openStore(fd, pPath, size, 0700);
    }
    if (fd == -1)
    {
        pPath[len] = 0;
        LS_ERROR("Cannot prepare the gzip cache directory %s: %s.",
                 pOpenPath, strerror(errno));
        return;
    }
    WorkerStoreDirs::lockStore(fd);
    if (s_storeFd != -1)
        close(s_storeFd);
    s_storeFd = fd;
    len = strlen(pPath);
    while (len > 1 && pPath[len - 1] == '/')
        pPath[--len] = 0;
}


void HttpServerImpl::setSwapDir(const char *pDir)
{
    if (pDir)
    {
        if (isDefaultTmpDir(pDir))
        {
            LS_WARN("swappingDir cannot use the root-owned temporary directory; "
                    "using the default swap directory");
            pDir = DEFAULT_SWAP_DIR;
        }
        m_sSwapDirectory = pDir;
        if (prepareWorkerCacheDir(pDir, -1) == -1 && errno != ENOENT)
            LS_ERROR("Cannot prepare swap directory %s: %s", pDir, strerror(errno));
    }
}


int HttpServerImpl::start()
{
    m_pid = getpid();
    DateTime::s_curTime = time(NULL);
    HttpSignals::init(sigchild);
    HttpCgiTool::buildServerEnv();
    if (isServerOk() == -1)
        return LS_FAIL;
    LS_NOTICE("Setup swapping space...");
    if (setupSwap() == - 1)
    {
        LS_ERROR("Failed to setup swapping space!");
        return LS_FAIL;
    }
    LS_NOTICE("%s starts successfully!",
              HttpServerVersion::getVersion());
    ConnLimitCtrl::getInstance().setListeners(&m_listeners);
    m_lStartTime = time(NULL);

    // if child 1
    if (1 == HttpServerConfig::getInstance().getProcNo())
        ZConfManager::getInstance().sendStartUp();
    m_dispatcher.run();
    LS_NOTICE("Start shutting down gracefully ...");
    gracefulShutdown();
    LS_NOTICE("Shut down successfully! ");
    StdErrLogger::getInstance().dupAppenderFdToStdErr();
    return 0;

}


int HttpServerImpl::shutdown()
{
    LS_NOTICE("Shutting down ...!");
    HttpSignals::setSigStop();
    return 0;
}

void HttpServerImpl::adjustListeners(int iNumChildren)
{
    int n = m_listeners.size();
    for (int i = 0; i < n; ++i)
    {
        HttpListener *p = m_listeners[i];
        p->adjustFds(iNumChildren);
    }
}


int HttpServerImpl::generateStatusReport()
{
    char achBuf[1024] = "";
    if (ServerProcessConfig::getInstance().getChroot() != NULL)
    {
        lstrncpy(achBuf,
                ServerProcessConfig::getInstance().getChroot()->c_str(),
                sizeof(achBuf));
    }
    lstrncat(achBuf, sStatDir, sizeof(achBuf));
    lstrncat(achBuf, "/.status", sizeof(achBuf));
    LOG4CXX_NS::Appender *pAppender = LOG4CXX_NS::Appender::getAppender(achBuf);
    pAppender->setAppendMode(0);
    if (pAppender->open())
    {
        LS_ERROR("Failed to open the status report: %s!", achBuf);
        return LS_FAIL;
    }
    int ret = m_listeners.writeStatusReport(pAppender->getfd());
    if (!ret)
        ret = m_vhosts.writeStatusReport(pAppender->getfd());
    if (ret)
        LS_ERROR("Failed to generate the status report!");
    char achBuf1[1024];
    ret = snprintf(achBuf1, 1024, "DEBUG_LOG: %d, VERSION: %s-%s\n",
                   (LS_LOG_ENABLED(LOG4CXX_NS::Level::DBG_LESS)) ? 1 : 0,
                   PACKAGE_VERSION, LS_PLATFORM);
    pAppender->append(achBuf1, ret);

    pAppender->append("EOF\n", 4);
    pAppender->close();
    generateStatusJsonReport();
    if (HttpServerConfig::getInstance().getNS() != HttpServerConfig::NS_DISABLED)
        generateResetAppsReport();
    return 0;
}


int HttpServerImpl::generateStatusJsonReport()
{
    if (!m_sRTReportFileJson.len())
    {
        LS_DBG("Json status reporting not enabled");
        return 0;
    }
    char achBuf[1024] = "";
    if (ServerProcessConfig::getInstance().getChroot() != NULL)
    {
        lstrncpy(achBuf,
                 ServerProcessConfig::getInstance().getChroot()->c_str(),
                 sizeof(achBuf));
    }
    lstrncat(achBuf, sStatDir, sizeof(achBuf));
    lstrncat(achBuf, "/.status.json", sizeof(achBuf));
    LOG4CXX_NS::Appender *pAppender = LOG4CXX_NS::Appender::getAppender(achBuf);
    pAppender->setAppendMode(0);
    if (pAppender->open())
    {
        LS_ERROR("Failed to open the status Json report: %s!", achBuf);
        return LS_FAIL;
    }
    char timeBuf[80];
    timeval now;
    gettimeofday(&now, NULL);
    strftime(timeBuf, sizeof(timeBuf), "%FT%T.", gmtime(&now.tv_sec));
    int lenJson = ls_snprintf(achBuf, sizeof(achBuf),
                              "{\n"
                              "  \"debugging\": %s,\n"
                              "  \"version\": \"%s\",\n"
                              "  \"platform\": \"%s\",\n"
                              "  \"load_timestamp\": \"%s%03dZ\",\n"
                              "  \"pid\": %d,\n"
                              "  \"ppid\": %d,\n",
                              (LS_LOG_ENABLED(LOG4CXX_NS::Level::DBG_LESS)) ? "true" : "false",
                              PACKAGE_VERSION, LS_PLATFORM,
                              timeBuf, now.tv_usec / 1000, getpid(), getppid());
    if (write(pAppender->getfd(), achBuf, lenJson) != lenJson)
    {
        LS_ERROR("File to write the status Json report first line: %s", strerror(errno));
        pAppender->close();
        return -1;
    }
    int ret = m_listeners.writeStatusJsonReport(pAppender->getfd());
    if (!ret)
        ret = m_vhosts.writeStatusJsonReport(pAppender->getfd());
    if (!ret)
        pAppender->append("}\n", 2);
    else
        LS_ERROR("Failed to generate the status report!");
    pAppender->close();
    return 0;
}


int HttpServerImpl::generateResetAppsReport()
{
    char achBuf[1024] = "";
    ls_snprintf(achBuf, sizeof(achBuf), "%s/lsns/conf/lscntr.txt",
                MainServerConfig::getInstance().getServerRoot());
    int fd = open(achBuf, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd == -1)
    {
        LS_ERROR("Error opening reset apps report: %s: %s", achBuf, strerror(errno));
        return -1;
    }
    AutoBuf buf;
    ExtAppRegistry::generateResetAppsJson(&buf);
    if (write(fd, buf.begin(), buf.size()) != buf.size())
    {
        LS_ERROR("Error writing reset apps report: %s: %s", achBuf, strerror(errno));
        close(fd);
        return -1;
    }
    close(fd);
    return 0;
}


int generateConnReport(int fd)
{
    ConnLimitCtrl &ctrl = ConnLimitCtrl::getInstance();
    char achBuf[4096];
    int SSLConns = ctrl.getMaxSSLConns() - ctrl.availSSLConn();
    HttpStats::getReqStats()->finalizeRpt();
    if (ctrl.getMaxConns() - ctrl.availConn() - HttpStats::getIdleConns() < 0)
        HttpStats::setIdleConns(ctrl.getMaxConns() - ctrl.availConn());
    int n = ls_snprintf(achBuf, 4096,
                        "BPS_IN: %ld, BPS_OUT: %ld, "
                        "SSL_BPS_IN: %ld, SSL_BPS_OUT: %ld\n"
                        "MAXCONN: %d, MAXSSL_CONN: %d, PLAINCONN: %d, "
                        "AVAILCONN: %d, IDLECONN: %d, SSLCONN: %d, AVAILSSL: %d\n"
                        "REQ_RATE []: REQ_PROCESSING: %d, REQ_PER_SEC: %d, TOT_REQS: %d, "
                        "PUB_CACHE_HITS_PER_SEC: %d, TOTAL_PUB_CACHE_HITS: %d, "
                        "PRIVATE_CACHE_HITS_PER_SEC: %d, TOTAL_PRIVATE_CACHE_HITS: %d, "
                        "STATIC_HITS_PER_SEC: %d, TOTAL_STATIC_HITS: %d\n",

                        HttpStats::getBytesRead() / 1024,
                        HttpStats::getBytesWritten() / 1024,
                        HttpStats::getSSLBytesRead() / 1024,
                        HttpStats::getSSLBytesWritten() / 1024,
                        ctrl.getMaxConns(), ctrl.getMaxSSLConns(),
                        ctrl.getMaxConns() - SSLConns - ctrl.availConn(),
                        ctrl.availConn(), HttpStats::getIdleConns(),
                        SSLConns, ctrl.availSSLConn(),
                        ctrl.getMaxConns() - ctrl.availConn()
                        - HttpStats::getIdleConns(),
                        HttpStats::getReqStats()->getRPS(),
                        HttpStats::getReqStats()->getTotal(),

                        HttpStats::getReqStats()->getPubHitsPS(),
                        HttpStats::getReqStats()->getTotalPubHits(),
                        HttpStats::getReqStats()->getPrivHitsPS(),
                        HttpStats::getReqStats()->getTotalPrivHits(),
                        HttpStats::getReqStats()->getHitsPS(),
                        HttpStats::getReqStats()->getTotalHits());

    write(fd, achBuf, n);

    return 0;
}


int generateConnJsonReport(AutoBuf *buf)
{
    ConnLimitCtrl &ctrl = ConnLimitCtrl::getInstance();
    if (buf->guarantee(4096))
        return -1;
    int SSLConns = ctrl.getMaxSSLConns() - ctrl.availSSLConn();
    //HttpStats::getReqStats()->finalizeRpt();
    //if (ctrl.getMaxConns() - ctrl.availConn() - HttpStats::getIdleConns() < 0)
    //    HttpStats::setIdleConns(ctrl.getMaxConns() - ctrl.availConn());
    int n = ls_snprintf(buf->end(), 4096,
                        "  \"bps_in\": %ld,\n"
                        "  \"bps_out\": %ld,\n"
                        "  \"ssl_bps_in\": %ld,\n"
                        "  \"ssl_bps_out\": %ld,\n"
                        "  \"max_conn\": %d,\n"
                        "  \"ssl_max_conn\": %d,\n"
                        "  \"plain_conn\": %d,\n"
                        "  \"avail_conn\": %d,\n"
                        "  \"idle_conn\": %d,\n"
                        "  \"ssl_conn\": %d,\n"
                        "  \"avail_ssl_conn\": %d,\n"
                        "  \"server_req_stats\":\n"
                        "  {\n"
                        "    \"processing\": %d,\n"
                        "    \"per_sec\": %d,\n"
                        "    \"total\": %d,\n"
                        "    \"pub_cache_hits_per_sec\": %d,\n"
                        "    \"total_pub_cache_hits\": %d,\n"
                        "    \"private_cache_hits_per_sec\": %d,\n"
                        "    \"total_private_cache_hits\": %d,\n"
                        "    \"static_hits_per_sec\": %d,\n"
                        "    \"total_static_hits\": %d\n"
                        "  }",
                        HttpStats::getBytesRead() / 1024,
                        HttpStats::getBytesWritten() / 1024,
                        HttpStats::getSSLBytesRead() / 1024,
                        HttpStats::getSSLBytesWritten() / 1024,
                        ctrl.getMaxConns(), ctrl.getMaxSSLConns(),
                        ctrl.getMaxConns() - SSLConns - ctrl.availConn(),
                        ctrl.availConn(), HttpStats::getIdleConns(),
                        SSLConns, ctrl.availSSLConn(),
                        ctrl.getMaxConns() - ctrl.availConn() -
                            HttpStats::getIdleConns(),
                        HttpStats::getReqStats()->getRPS(),
                        HttpStats::getReqStats()->getTotal(),
                        HttpStats::getReqStats()->getPubHitsPS(),
                        HttpStats::getReqStats()->getTotalPubHits(),
                        HttpStats::getReqStats()->getPrivHitsPS(),
                        HttpStats::getReqStats()->getTotalPrivHits(),
                        HttpStats::getReqStats()->getHitsPS(),
                        HttpStats::getReqStats()->getTotalHits());
    buf->used(n);
    return 0;
}


static void resetStats()
{
    HttpStats::setBytesRead(0);
    HttpStats::setBytesWritten(0);
    HttpStats::setSSLBytesRead(0);
    HttpStats::setSSLBytesWritten(0);
    HttpStats::getReqStats()->reset();

}


int HttpServerImpl::generateProcessReport(int fd)
{
    char achBuf[4096];
    long delta = time(NULL) - m_lStartTime;
    long days;
    int hours, mins, seconds;
    seconds = delta % 60;
    delta /= 60;
    mins = delta % 60;
    delta /= 60;
    hours = delta % 24;
    days = delta / 24;
    char *p = achBuf;
    p += ls_snprintf(p, &achBuf[4096] - p,
                     "VERSION: LiteSpeed Web Server/%s/%s\n",
                     "Open",
                     PACKAGE_VERSION);
    p += ls_snprintf(p, &achBuf[4096] - p, "UPTIME:");

    if (days)
        p += ls_snprintf(p, &achBuf[4096] - p, " %ld day%s", days,
                         (days > 1) ? "s" : "");
    p += ls_snprintf(p, &achBuf[4096] - p, " %02d:%02d:%02d\n", hours, mins,
                     seconds);
    write(fd, achBuf, p - achBuf);
    return 0;

}


int HttpServerImpl::generateProcessJsonReport(AutoBuf *buf)
{
    if (buf->guarantee(256))
        return -1;
    long delta = time(NULL) - m_lStartTime;
    long hours, mins, seconds;
    seconds = delta % 60;
    delta /= 60;
    mins = delta % 60;
    delta /= 60;
    hours = delta;
    int len = ls_snprintf(buf->end(), 256,
                          "{\n"
                          "  \"version\": \"%s\",\n"
                          "  \"running_time\": \"%02ld:%02ld:%02ld\",\n",
                          PACKAGE_VERSION,
                          hours, mins, seconds);
    buf->used(len);
    return 0;
}


void HttpServerImpl::setRTReportName(int proc)
{
    if (proc != 1)
    {
        char achBuf[256];
        ls_snprintf(achBuf, 256, "%s/.rtreport.%d", sStatDir, proc);
        m_sRTReportFile.setStr(achBuf);
        if (m_sRTReportFileJson.len())
        {
            ls_snprintf(achBuf, sizeof(achBuf), "%s/.rtreport.%d.json",
                        sStatDir, proc);
            m_sRTReportFileJson.setStr(achBuf);
        }
    }
}


static void createRtRptLink(int count, const char *pRptName,
                            const char *pStatusName)
{
    char achBuf[1024];
    char achTmp[1024];
    int i;
    for(i = 1; i <= count; ++i)
    {
        if (i > 1)
        {
            snprintf(achTmp, 1024, "%s/%s.%d", sStatDir, pRptName, i);
            snprintf(achBuf, 1024, "%s/%s.%d", DEFAULT_TMP_DIR, pRptName, i);
        }
        else
        {
            snprintf(achTmp, 1024, "%s/%s", sStatDir, pRptName);
            snprintf(achBuf, 1024, "%s/%s", DEFAULT_TMP_DIR, pRptName);
        }
        unlink(achBuf);
        symlink(achTmp, achBuf);
    }
    snprintf(achTmp, 1024, "%s/%s", sStatDir, pStatusName);
    snprintf(achBuf, 1024, "%s/%s", DEFAULT_TMP_DIR, pStatusName);
    unlink(achBuf);
    symlink(achTmp, achBuf);
}


int HttpServerImpl::generateRTReport()
{
    char achBuf[1024];
    snprintf(achBuf, 1024, "%s.tmp", m_sRTReportFile.c_str());

    LOG4CXX_NS::Appender *pAppender = LOG4CXX_NS::Appender::getAppender(
                                          achBuf);
    pAppender->setAppendMode(0);
    if (pAppender->open())
    {
        LS_ERROR("Failed to open the real time report: %s!", m_sRTReportFile.c_str());
        return LS_FAIL;
    }
    int ret;
    ret = generateProcessReport(pAppender->getfd());
    ret = generateConnReport(pAppender->getfd());
    ret = m_listeners.writeRTReport(pAppender->getfd());
    if (!ret)
        ret = m_vhosts.writeRTReport(pAppender->getfd());
    if (ret)
        LS_ERROR("Failed to generate the real time report!");
    ret = ExtAppRegistry::generateRTReport(pAppender->getfd());
    ret = ClientCache::getInstance().generateBlockedIPReport(
              pAppender->getfd());

    pAppender->append("EOF\n", 4);
    pAppender->close();

    rename(achBuf, m_sRTReportFile.c_str());

    generateRTJsonReport();
    resetStats();
    m_vhosts.resetStats();
    ExtAppRegistry::resetStats();
    return 0;
}


int HttpServerImpl::generateRTJsonReport()
{
    if (!m_sRTReportFileJson.len())
        return 0;
    int ret;
    AutoBuf buf;
    ret = buf.guarantee(8192);
    if (!ret)
        ret = generateProcessJsonReport(&buf);
    if (!ret)
        ret = generateConnJsonReport(&buf);
    //if (!ret)
        //ret = m_listeners.writeRTJsonReport(&buf); // Would do nothing
    if (!ret)
        ret = m_vhosts.writeRTJsonReport(&buf);
    if (!ret)
        ret = ExtAppRegistry::generateRTJsonReport(&buf);
    if (!ret)
        ret = ClientCache::getInstance().generateBlockedIPJsonReport(&buf);
    if (ret)
    {
        LS_ERROR("Failed to generate the json real time report!");
        return -1;
    }
    buf.append_unsafe("\n}\n", 3);

    char achBuf[1024];
    snprintf(achBuf, 1024, "%s.tmp", m_sRTReportFileJson.c_str());
    LOG4CXX_NS::Appender *pAppender = LOG4CXX_NS::Appender::getAppender(
                                          achBuf);
    pAppender->setAppendMode(0);
    if (pAppender->open())
    {
        LS_ERROR("Failed to open the json real time report: %s!", m_sRTReportFileJson.c_str());
        return LS_FAIL;
    }

    pAppender->append(buf.begin(), buf.size());
    pAppender->close();

    rename(achBuf, m_sRTReportFileJson.c_str());

    return 0;
}


HttpListener *HttpServerImpl::newTcpListener(const char *pName,
        const char  *pAddr, int reuseport)
{
    HttpListener *pListener = new HttpListener(pName, pAddr);
    if (pListener == NULL)
        return pListener;
    int ret;
    for (int i = 0; i < 8; ++i)
    {
        if (reuseport)
            pListener->enableReusePort();
        ret = pListener->start();
        if (!ret)
            return pListener;
        if (errno == EACCES)
            break;
        ls_sleep(500);
    }
    LS_ERROR("HttpListener::start(): Can't listen at address %s: %s!", pName,
             ::strerror(ret));
    //LS_ERROR( "Unable to add listener [%s]!", pName ));
    delete pListener;
    return NULL;
}


HttpListener *HttpServerImpl::addListener(const char *pName,
        const char *pAddr, int reuseport)
{
    HttpListener *pListener = NULL;
    if (!pName)
        return NULL;
    pListener = m_listeners.get(pName, pAddr);
    if (pListener)
    {
        LS_NOTICE("Reuse existing Listener [%s] [%s].", pName, pAddr);
        return pListener;
    }
    pListener = m_oldListeners.get(pName, pAddr);
    if (!pListener)
    {
        pListener = newTcpListener(pName, pAddr, reuseport);
        if (pListener)
            LS_NOTICE("Created new Listener [%s].", pName);
        else
        {
            LS_ERROR("HttpServer::addListener(%s) failed to create new listener"
                     , pName);
            return NULL;
        }
    }
    else
    {
        LS_NOTICE("Reuse current listener [%s].", pName);
        pListener->beginConfig();
        if (reuseport)
            pListener->enableReusePort();
        m_oldListeners.remove(pListener);
    }
    m_listeners.add(pListener);
    return pListener;
}


int HttpServerImpl::removeListener(const char *pName)
{
    HttpListener *pListener = m_listeners.get(pName, NULL);
    if (pListener != NULL)
    {
        LS_DBG_L("Removed listener [%s].", pName);
        m_listeners.remove(pListener);
        pListener->stop();
        if (pListener->getVHostMap()->getRef() > 0)
            m_toBeReleasedListeners.add(pListener);
        else
            delete pListener;
    }
    return 0;
}


int HttpServerImpl::addVHost(HttpVHost *pVHost)
{
    assert(pVHost);
//    if ( m_vhosts.size() > MAX_VHOSTS )
//    {
//        return LS_FAIL;
//    }
    int ret = m_vhosts.add(pVHost);
    return ret;
}


int HttpServerImpl::updateVHost(const char *pVHostName, HttpVHost *pVHost)
{
    HttpVHost *pOld = getVHost(pVHostName);
    if (pOld)
    {
        m_vhosts.remove(pOld);
        pVHost->enable(pOld->isEnabled());
        m_listeners.removeVHostMappings(pOld);
        assert(pOld->getMappingRef() == 0);
        if (pOld->getRef() > 0)
        {
            pOld->getAccessLog()->setAsyncAccessLog(0);
            m_toBeReleasedVHosts.push_back(pOld);
        }
        else
            delete pOld;
    }
    return addVHost(pVHost);

}


int HttpServerImpl::removeVHost(const char *pName)
{
    HttpVHost *pVHost = getVHost(pName);
    if (pVHost != NULL)
    {
        int ret = m_vhosts.remove(pVHost);
        if (ret)
        {
            LS_ERROR("HttpServer::removeVHost(): virtual host %s failed! ",
                     pName);
        }
        else
            LS_DBG_L("Removed virtual host %s!", pName);
        return ret;
    }
    else
        return 0;
}


int HttpServerImpl::mapListenerToVHost(HttpListener *pListener,
                                       HttpVHost    *pVHost,
                                       const char *pDomains)
{
    if (!pListener)
        return LS_FAIL;
    return pListener->mapDomainList(pVHost, pDomains);
}


int HttpServerImpl::mapListenerToVHost(HttpListener *pListener,
                                       const char *pKey,
                                       const char *pVHostName)
{
    HttpVHost *pVHost = getVHost(pVHostName);
    return mapListenerToVHost(pListener, pVHost, pKey);
}


int HttpServerImpl::mapListenerToVHost(const char *pListenerName,
                                       const char *pKey,
                                       const char *pVHostName)
{
    HttpListener *pListener = getListener(pListenerName);
    return mapListenerToVHost(pListener, pKey, pVHostName);
}


int HttpServerImpl::removeVHostFromListener(const char *pListenerName,
        const char *pVHostName)
{
    HttpListener *pListener = getListener(pListenerName);
    HttpVHost *pVHost = getVHost(pVHostName);
    if ((pListener == NULL) || (pVHost == NULL))
        return EINVAL;
    int ret = pListener->getVHostMap()->removeVHost(pVHost);
    LS_ERROR("Deassociates [%s] with [%s] on %s!",
             pVHostName, pListenerName, (ret ? "failed" : "succeed"));
    return ret;
}


void HttpServerImpl::beginConfig()
{
    assert(m_oldListeners.size() == 0);
    m_oldListeners.swap(m_listeners);
    m_vhosts.swap(m_orgVHosts);
    HttpVHost *pVHost = m_orgVHosts.get(DEFAULT_ADMIN_SERVER_NAME);
    if (pVHost)
    {
        m_orgVHosts.remove(pVHost);
        m_vhosts.add(pVHost);
    }
    UseAcmeMap::getInstance().beginConfig();
    //ClientCache::getClientCache()->dirtyAll();
}


void HttpServerImpl::updateMapping()
{
    int n = m_listeners.size();
    for (int i = 0; i < n; ++i)
        m_listeners[i]->getVHostMap()->updateMapping(m_vhosts);
}


void HttpServerImpl::endConfig(int error)
{
    if (error)
    {
        m_vhosts.moveNonExist(m_orgVHosts);
        m_listeners.moveNonExist(m_oldListeners);
        updateMapping();
    }
    m_oldListeners.saveInUseListnersTo(m_toBeReleasedListeners);
    m_orgVHosts.appendTo(m_toBeReleasedVHosts);
    m_listeners.endConfig();
    // ACME cleanup requires a complete configuration. Config-test mode
    // skips listeners, so their certificate references are missing.
    bool complete = !error && !MainServerConfig::getInstance().getConfTestMode();
    UseAcmeMap &useAcme = UseAcmeMap::getInstance();
    useAcme.endConfig(complete);
    if (complete)
    {
        useAcme.findDeleted();
        AcmeCertMap::getInstance().beginCerts();
    }
    ServerAddrRegistry::getInstance().init(&m_listeners);
}


int HttpServerImpl::enableVHost(const char *pVHostName, int enable)
{
    HttpVHost *pVHost = getVHost(pVHostName);
    if (pVHost)
    {
        pVHost->enable(enable);
        return 0;
    }
    return LS_FAIL;
}


void HttpServerImpl::onTimerSecond()
{
    HttpRespHeaders::updateDateHeader();
    HttpLog::onTimer();
    ClientCache::getInstance().onTimer();
    m_vhosts.onTimer();
    ServerOdc::onTimer();
    if (m_lStartTime > 0)
        generateRTReport();

    ServerInfo::getServerInfo()->setAdnsOp(1);
    Adns::getInstance().trimCache();
    ServerInfo::getServerInfo()->setAdnsOp(0);
}


void HttpServerImpl::onTimer10Secs()
{
    ExtAppRegistry::onTimer();
    HttpResourceManager::getInstance().onTimer();
    static int s_timeOut = 3;
    s_timeOut --;
    if (!s_timeOut)
    {
        s_timeOut = 3;
        onTimer30Secs();
    }
}


void HttpServerImpl::onTimer30Secs()
{
    /***
     * When server is quiting, do nothing
     */
    if (m_lStartTime <= 0)
        return ;

    ClientCache::getInstance().onTimer30Secs();
    StaticFileCache::getInstance().onTimer();
    m_vhosts.onTimer30Secs();
    static int s_timeOut = 2;
    s_timeOut --;
    if (!s_timeOut)
    {
        s_timeOut = 2;
        onTimer60Secs();
    }
    if (HttpStats::get503AutoFix() && (HttpStats::get503Errors() >= 30))
    {
        LS_NOTICE("There are %d '503 Errors' in last 30 seconds, "
                  "request a graceful restart", HttpStats::get503Errors());
        ServerInfo::getServerInfo()->setRestart(1);

    }
    HttpStats::set503Errors(0);
    SslTicket::onTimer();
}


static int readVersionStr(const char *s)
{
    int ver = 0;
    //a.b.c(.d) will return (((a * 100 + b) * 100) + c) * 100 + d
    //a, b, c and d will take up to 2 digits
    int a = 0, b = 0, c = 0, d = 0;
    //The .d may not exist
    if (sscanf(s, "%d.%d.%d.%d", &a, &b, &c, &d) >= 3)
    {
        if (a > 0 && a < 10)
            ver = (((a * 100 + b % 100) * 100) + c % 100) * 100 + d % 100;
    }
    return ver;
}


static int readVersion(const char *path)
{
    //a.b.c(.d) will return (((a * 100 + b) * 100) + c) * 100 + d
    //a, b, c and d will take up to 2 digits
    char s[21] = {0};
    int ver = 0;
    FILE *fp = nio_fopen_for_read(path);
    if (fp)
    {
        ssize_t bytes = fread(s, 1, 20, fp);
        fclose(fp);
        if (bytes > 0)
            ver = readVersionStr(s);
    }
    return ver;
}

static int autoUpdCheck(void *pArg, HttpFetch *pHttpFetch)
{
    //HttpServerImpl *pServerImpl = (HttpServerImpl *)pArg;
    int istatusCode = pHttpFetch->getStatusCode() ;
    const char *path = pHttpFetch->getResult()->getTempFileName();
    if (istatusCode != 200)
        unlink(path);
    else
    {
        chmod(path, 0744);
        int newVer = readVersion(path);
        if (newVer)
        {
            int curVer = readVersionStr(PACKAGE_VERSION);
            if (newVer > curVer)
                LS_NOTICE("[!!!UPDATE!!!] new stable version %d.%d.%d.%d is available.\n",
                          newVer / 1000000, (newVer / 10000) % 100,
                          (newVer / 100) % 100, newVer % 100);
        }
    }
    return 0;
}

static int autoUpdCheckCb(void *pArg, HttpFetch *pHttpFetch)
{
    //HttpServerImpl *pServerImpl = (HttpServerImpl *)pArg;
    int istatusCode = pHttpFetch->getStatusCode() ;
    const char *path = pHttpFetch->getResult()->getTempFileName();
    if (istatusCode != 200)
        unlink(path);
    else
    {
        chmod(path, 0744);
        int newVer = readVersion(path);
        if (newVer)
        {
            int curVer = readVersionStr(PACKAGE_VERSION);
            if (newVer > curVer)
                LS_NOTICE("[!!!UPDATE!!!] current branch new version %d.%d.%d.%d is available.\n",
                          newVer / 1000000, (newVer / 10000) % 100,
                          (newVer / 100) % 100, newVer % 100);
        }
    }
    return 0;
}

static const char *detectCp()
{
    struct stat st;
    const char *type;
    /*if (stat("/usr/local/cpanel", &st) == 0)
        type = "cpanel";
    else */if (stat("/usr/local/CyberCP", &st) == 0)
        type = "cyberpanel";
    else if (stat("/usr/local/CyberPanel", &st) == 0)
        type = "cyberpanel";
    else if (stat("/usr/local/directadmin", &st) == 0)
        type = "da";
    else if (stat("/etc/httpd/conf/plesk.conf.d/", &st) == 0
             || stat("/etc/apache2/plesk.conf.d/", &st) == 0)
        type = "plesk";
    else if (stat("/usr/local/interworx", &st) == 0)
        type = "interworx";
    else if (!MainServerConfig::getInstance().getDisableWebAdmin())
        type = "webadmin";
    else
        type = "unknown";
    return type;
}

static char *OsDetect(char *s, int max_len)
{
    struct utsname name;
    memset(&name, 0, sizeof(name));
    if (uname(&name) == -1)
        lstrncpy(s, "unknown", max_len - 1);
    else
        snprintf(s, max_len - 1, "%s_%s_%s", name.sysname, name.release, name.machine);
    return s;
}

static char *detectPlat(char *str, int max_len)
{
    char *p = str;
    AutoStr2 sPlat;
    sPlat.setStr(MainServerConfig::getInstance().getServerRoot());
    sPlat.append("/PLAT", 5);
    FILE *fp = nio_fopen_for_read(sPlat.c_str());
    if (fp)
    {
        if (!fgets(str, max_len - 1, fp))
            str[0] = 0x00;
        else
        {
            p = StringTool::strTrim(p);
            char *p1 = p;
            while(*p1 && !isspace(*p1))
                ++p1;
            *p1 = 0x00;
        }

        fclose(fp);
    }
    return p;
}

//autoupdate checking, this only do once per day, won't use much resource
void HttpServerImpl::checkOLSUpdate()
{
    time_t t = time(NULL);
    struct tm tstm;
    struct tm *tl = &tstm;
    localtime_r(&t,tl);

    struct stat sb;
    AutoStr2 sAutoUpdFile;
    sAutoUpdFile.setStr(MainServerConfig::getInstance().getServerRoot());
    sAutoUpdFile.append("autoupdate/release", 18);

    if (stat(sAutoUpdFile.c_str(), &sb) != -1)
    {
        if (t - sb.st_mtime < 86400) //Less than 1 day
            return ;
        else
            unlink(sAutoUpdFile.c_str());
    }

    if (m_pAutoUpdFetch[0])
        delete m_pAutoUpdFetch[0];
    m_pAutoUpdFetch[0] = new HttpFetch();
    m_pAutoUpdFetch[0]->setTimeout(15);  //Set Req timeout as 30 seconds
    m_pAutoUpdFetch[0]->setCallBack(autoUpdCheck, this);
    GSockAddr addrResponder, addrResponder2;
    char sUrl[256];
    char osstr[64] = {0};
    char plat[64] = {0};
    const char *httpUrl = "https://openlitespeed.org/";
    addrResponder.setHttpUrl(httpUrl, strlen(httpUrl));
    addrResponder2.setHttpUrl(httpUrl, strlen(httpUrl));
    snprintf(sUrl, sizeof(sUrl), "%s%s%s%s%s%s%s%s%s", httpUrl,
             "packages/release?ver=", PACKAGE_VERSION, "&os=",
             OsDetect(osstr, 64), "&env=", detectCp(),
#ifdef PREBUILT_VERSION
             "_pre_",
#else
             "_src_",
#endif
             detectPlat(plat, 64));
    m_pAutoUpdFetch[0]->startReq(sUrl, 1, 1, NULL, 0, sAutoUpdFile.c_str(), NULL,
                               addrResponder);

    /**
     * Since now on, we will fetch the latest version of current branch at
     * the same time and will send a notification if have newer version of
     * current branch (TBD)
     */
    sAutoUpdFile.setStr(MainServerConfig::getInstance().getServerRoot());
    sAutoUpdFile.append("autoupdate/releasecb", 20);
    if (m_pAutoUpdFetch[1])
        delete m_pAutoUpdFetch[1];
    m_pAutoUpdFetch[1] = new HttpFetch();

    m_pAutoUpdFetch[1]->setTimeout(15);  //Set Req timeout as 30 seconds
    m_pAutoUpdFetch[1]->setCallBack(autoUpdCheckCb, this);
    int curVer = readVersionStr(PACKAGE_VERSION);
    snprintf(sUrl, 255, "%spackages/relbr%d.%d?", httpUrl,
             curVer / 1000000, (curVer / 10000) % 100);
    m_pAutoUpdFetch[1]->startReq(sUrl, 1, 1, NULL, 0, sAutoUpdFile.c_str(), NULL,
                              addrResponder2);
}


int HttpServerImpl::asyncDownloadQuicCloudIpCb(void *pArg, HttpFetch *pHttpFetch)
{
    HttpServerImpl *pServerImpl = (HttpServerImpl *)pArg;
    int istatusCode = pHttpFetch->getStatusCode() ;
    const char *path = pHttpFetch->getResult()->getTempFileName();
    if (istatusCode != 200)
        unlink(path);
    else
    {
        pServerImpl->gracefulRestartIfIpsChange();

    }

    return 0;
}


void HttpServerImpl::asyncDownloadQuicCloudTrustIp()
{
    char path[4096];
    struct stat sb;

    if (m_pAutoUpdFetch[2])
    {
        if ((m_pAutoUpdFetch[2])->isInUse())
        {
            LS_INFO("HttpFetch is still in use for daily download QUIC.cloud whitelist IP, skip this attempt.");
            return;
        }
        delete m_pAutoUpdFetch[2];
        m_pAutoUpdFetch[2] = NULL;
    }

    lsnprintf(path, sizeof(path), "%stmp/download-quic-cloud-ips",
              MainServerConfig::getInstance().getServerRoot());

    if (stat(path, &sb) != -1)
    {
        if (DateTime::s_curTime - sb.st_mtime < 86400) //Less than 1 day
            return ;
    }

    LS_INFO("Daily download QUIC.cloud whitelist IP to tmp/download-quic-cloud-ips ...");
    lsnprintf(path, sizeof(path), "%stmp/download-quic-cloud-ips.tmp",
              MainServerConfig::getInstance().getServerRoot());

    m_pAutoUpdFetch[2] = new HttpFetch();
    m_pAutoUpdFetch[2]->setTimeout(15);  //Set Req timeout as 30 seconds
    m_pAutoUpdFetch[2]->setCallBack(asyncDownloadQuicCloudIpCb, this);
    m_pAutoUpdFetch[2]->startReq("https://quic.cloud/ips?ln", 1, 1, NULL, 0, path);
}


void HttpServerImpl::onTimer60Secs()
{
    m_toBeReleasedListeners.releaseUnused();
    m_toBeReleasedVHosts.releaseUnused();
    m_toBeReleasedContext.releaseUnused(DateTime::s_curTime,
                                        HttpServerConfig::getInstance().getConnTimeout());

#ifndef IS_LSCPD
    static int s_count = 0;
    if (s_count == 0)
    {
        if (1 == HttpServerConfig::getInstance().getProcNo())
        {
            checkOLSUpdate();
            asyncDownloadQuicCloudTrustIp();
        }
        s_count = 30;    //Check it every 30 minutes
    }
    --s_count;
#endif
}


void HttpServerImpl::onTimer()
{
    onTimerSecond();
    static int s_timeOut = 10;
    s_timeOut --;
    if (!s_timeOut)
    {
        s_timeOut = 10;
        onTimer10Secs();

    }
}


void HttpServerImpl::offsetChroot()
{

    AutoStr2 *pChroot = ServerProcessConfig::getInstance().getChroot();
    const char *pLogName = StdErrLogger::getInstance().getLogFileName();
    if (pLogName
        && strncmp(pChroot->c_str(), pLogName, pChroot->len()) == 0)
        StdErrLogger::getInstance().setLogFileName(pLogName + pChroot->len());
    HttpLog::offsetChroot(pChroot->c_str(), pChroot->len());
    ServerInfo::getServerInfo()->m_pChroot =
        ServerInfo::getServerInfo()->dupStr(pChroot->c_str(), pChroot->len());
    m_vhosts.offsetChroot(pChroot->c_str(), pChroot->len());
    ConfigCtx::setInChroot(1);
}

//FIXME: why we have this
// int HttpServerImpl::offsetChroot( char * dest, const char *path )
// {
//     AutoStr2 *pChroot = ServerProcessConfig::getInstance().getChroot();
//     if ( pChroot->c_str() &&
//         (strncmp( pChroot->c_str(), path, pChroot->len() ) == 0) &&
//         ( *(path + pChroot->len() ) == '/' ) )
//     {
//         struct stat st;
//         if ( nio_stat( dest, &st ) == -1 )
//         {
//             if ( nio_stat( dest + pChroot->len(), &st ) == 0 )
//             {
//                 memmove( dest, dest + pChroot->len(),
//                          strlen( dest ) - pChroot->len() + 1 );
//             }
//         }
//     }
//     return 0;
// }


void HttpServerImpl::releaseAll()
{
    LS_NOTICE("HttpServerImpl::releaseAll called.");
    ExtAppRegistry::stopAll();

//#define CRASH_TEST
#ifdef  CRASH_TEST
    //TEST crash here
    char *s = new char[10];
    delete []s;
    delete []s;
    delete []s;
#endif

    if (m_pQuicEngine)
        delete m_pQuicEngine;

#define  TO_AVOID_EXIT_CRASH
#ifndef  TO_AVOID_EXIT_CRASH
    StaticFileCache::getInstance().releaseAll();
#endif
    m_listeners.clear();
    m_oldListeners.clear();
    m_toBeReleasedListeners.clear();
    ::signal(SIGCHLD, SIG_DFL);

#ifndef  TO_AVOID_EXIT_CRASH
    m_vhosts.release_objects();
    m_toBeReleasedVHosts.release_objects();
    ExtAppRegistry::shutdown();
    ClientCache::clearObjPool();
    HttpResourceManager::getInstance().releaseAll();
#endif
    //delete HttpAioSendFile::getHttpAioSendFile();
    HttpMime::releaseMIMEList();
    if (s_lsquic_inited)
        lsquic_global_cleanup();
    Pcregex::releaseAll();
}


int HttpServerImpl::isServerOk()
{
    if (m_listeners.size() == 0)
    {
        LS_ERROR("No listener is available, stop server!");
        return LS_FAIL;
    }
    if (m_vhosts.size() == 0)
    {
        LS_ERROR("No virtual host is available, stop server!");
        return LS_FAIL;
    }
    return 0;
}


int removeMatchFile(const char *pDir, const char *prefix)
{
    DIR *d;
    struct dirent *entry;
    int i = 0;
    int prefixLen = strlen(prefix);
    char achTemp[512];
    if (memccpy(achTemp, pDir, 0, sizeof(achTemp)) == NULL)
        return LS_FAIL;
    int dirLen = strlen(achTemp);
    if (dirLen <= 0 || dirLen >= (int)sizeof(achTemp) - 1)
        return LS_FAIL;
    if (achTemp[dirLen - 1] != '/')
    {
        achTemp[dirLen++] = '/';
        achTemp[dirLen] = 0;
    }

    if ((d = opendir(achTemp)) == NULL)
        return LS_FAIL;

    // A main-process core may remain when archiving failed. Keep it until a
    // later startup can move it into the root-owned backup directory.
    int preserveCores = strncmp(achTemp, DEFAULT_SWAP_DIR,
                                strlen(DEFAULT_SWAP_DIR)) == 0;
    while ((entry = readdir(d)) != NULL)
    {
        if (!prefixLen || strncmp(entry->d_name, prefix, prefixLen) == 0)
        {
            if (preserveCores && strncmp(entry->d_name, "core", 4) == 0)
                continue;
            if (memccpy(&achTemp[dirLen], entry->d_name, 0,
                        sizeof(achTemp) - dirLen) == NULL)
                continue;
            unlink(achTemp);
            ++i;
        }
    }
    if (closedir(d))
        return LS_FAIL;

    return i ;
}


int HttpServerImpl::gracefulShutdown()
{
    int listenerStopped = 0;

    m_lStartTime = -1;
    if (restartMark(1))
    {
        LS_NOTICE("New litespeed process is ready, stop listeners");
        m_listeners.stopAll();
        listenerStopped = 1;
    }
    //close keepalive connections
    HttpServerConfig::getInstance().setMaxKeepAliveRequests(0);
    HttpServerConfig::getInstance().setKeepAliveTimeout(0);
    //HttpServerConfig::getInstance().setConnTimeOut(15);
    NtwkIOLink::setPrevToken(TIMER_PRECISION - 1);
    NtwkIOLink::setToken(0);
    MultiplexerFactory::getMultiplexer()->timerExecute();  //close keepalive connections
    // change to lower priority
    nice(3);
    //linger for a while
    LS_NOTICE("Event-loop lingering start.");
    int ret = m_dispatcher.linger(listenerStopped,
                               HttpServerConfig::getInstance().getRestartTimeout());
    LS_NOTICE("Event-loop lingering done.");
    return ret;
}


int HttpServerImpl::restartMark(int cmd)
{
    char achFile[2048];
    snprintf(achFile, 2048, "%s/admin/tmp/.restart",
             MainServerConfig::getInstance().getServerRoot());
    switch (cmd)
    {
    case 0:
        {
            int fd  = open(achFile, O_WRONLY | O_CREAT, 0644);
            if (fd >= 0)
                close(fd);
            break;
        }
    case 1:
        {
            struct stat st;
            return stat(achFile, &st) == -1;
        }
    case 2:
    default:
        unlink(achFile);
        break;
    }
    return 0;
}



int HttpServerImpl::reinitMultiplexer()
{
    int iProcNo;
    if (MultiplexerFactory::s_iMultiplexerType)
    {
        if (m_dispatcher.reinit())
            return LS_FAIL;
//         MultiplexerFactory::getMultiplexer()->add(
//             &StdErrLogger::getInstance(), POLLIN | POLLHUP | POLLERR);
    }
    int n = m_listeners.size();
    iProcNo = HttpServerConfig::getInstance().getProcNo();
    for (int i = 0; i < n; ++i)
    {
        HttpListener *p = m_listeners[i];
        if (p->isReusePort())
        {
            if (p->activeReusePort(iProcNo) == -1)
            {
                ;//FIXME
            }
            else
            {
                if (p->getQuicListener())
                    p->getQuicListener()->activeReusePort(
                        iProcNo, p->getAddrStr());
            }
        }
        else if (!(m_listeners[i]->getBinding() & (1L << (iProcNo - 1))))
        {
            p->stop();
            if (p->getQuicListener())
            {
                MultiplexerFactory::getMultiplexer()->remove(p->getQuicListener());
                close(p->getQuicListener()->getfd());
                p->getQuicListener()->setfd(-1);
            }
            m_listeners.remove(p);
            --i;
            --n;
            continue;
        }

        if (p->getQuicListener() && p->getQuicListener()->getfd() != -1
            && HttpServer::getInstance().getQuicEngine())
        {
            p->getQuicListener()->beginServe(HttpServer::getInstance().getQuicEngine());
        }
        //p->activeVHosts();
        p->beginServe();

    }
    ServerInfo::getServerInfo()->setAdnsOp(1);
    initAdns();
    ServerInfo::getServerInfo()->setAdnsOp(0);
//#if defined(LS_AIO_USE_SIGFD) || defined(LS_AIO_USE_SIGNAL)
//    SigEventDispatcher::init();
//#endif

    return 0;
}


int HttpServerImpl::setupSwap()
{
    char achDir[512];
    const char *pSwapDir = getSwapDir();
    if (pSwapDir == NULL || *pSwapDir == '\0')
        pSwapDir = DEFAULT_SWAP_DIR;
    lstrncpy(achDir, pSwapDir, sizeof(achDir));
    int len = strlen(achDir);
    if (len > 0 && achDir[len - 1] != '/')
        lstrncat(achDir, "/", sizeof(achDir));
    if (!GPath::isValid(achDir))
    {
        char *p = strchr(achDir + 1, '/');
        while (p)
        {
            *p = 0;
            mkdir(achDir, 0700);
            *p++ = '/';
            p = strchr(p, '/');
        }
    }
    if (!GPath::isWritable(achDir))
    {
        LS_WARN("Specified swapping directory is not writable:%s,"
                " use default!", achDir);
        lstrncpy(achDir, DEFAULT_SWAP_DIR, sizeof(achDir));
        len = strlen(achDir);
        if (len > 0 && achDir[len - 1] != '/')
            lstrncat(achDir, "/", sizeof(achDir));
        mkdir(achDir, 0700);
    }
    if (!GPath::isWritable(achDir))
    {
        LS_ERROR("Swapping directory is not writable:%s", achDir);
        fprintf(stderr, "Swapping directory is not writable:%s", achDir);
        return LS_FAIL;
    }
    if (HttpServerConfig::getInstance().getProcNo() != 1)
    {
        len = strlen(achDir);
        int remain = sizeof(achDir) - len;
        int n = ls_snprintf(achDir + len, remain, "s%d/",
                            HttpServerConfig::getInstance().getProcNo());
        if (n < 0 || n >= remain)
        {
            LS_ERROR("Swapping directory is too long:%s", achDir);
            return LS_FAIL;
        }
        mkdir(achDir, 0700);
    }
    // Remove only leftover buffer files made from the template below. Other
    // files here, such as ModSecurity's persistent collection database in
    // the worker's working directory, must survive worker restarts.
    if ((strncmp(achDir, DEFAULT_SWAP_DIR,
                 strlen(DEFAULT_SWAP_DIR)) == 0) || (getuid() != 0))
        removeMatchFile(achDir, "s-");
    lstrncat(achDir, "s-XXXXXX", sizeof(achDir));
    VMemBuf::setTempFileTemplate(achDir);
    return 0;

}


void HttpServerImpl::setBlackBoard(char *pBuf)
{
    ServerInfo *pInfo = new(pBuf) ServerInfo(
        pBuf + (sizeof(ServerInfo) + 15) / 16 * 16,
        pBuf + 32760);
    if (pInfo)
    {
        PidRegistry::setSimpleList(&(pInfo->m_pidList));
        ServerInfo::setServerInfo(pInfo);
    }
}


void HttpServerImpl::configZconfSvrConf(const XmlNode *pRoot)
{
    ConfigCtx currentCtx("server", "zconfclient");
    const XmlNode *pNode = pRoot->getChild("zconfClient");
    const char *pConfName, *pAdcList, *pAuth;

    if (!pNode)
    {
        LS_DBG_L("[ZCONFCLIENT] Not configured.");
        return;
    }
    if (0 == currentCtx.getLongValue(pNode, "zconfEnable", 0, 1, 0))
        return;

    pConfName = ConfigCtx::getCurConfigCtx()->getTag(pNode, "zconfName");

    if (NULL == pConfName)
    {
        LS_ERROR("[ZCONFCLIENT] A ZconfName is required if client is enabled.");
        return;
    }

    // domain:port or ip:port, comma delimited
    pAdcList = ConfigCtx::getCurConfigCtx()->getTag(pNode, "zconfAdcList");
    if (NULL == pAdcList)
    {
        LS_ERROR("[ZCONFCLIENT] A ZconfAdcList is required if client is enabled.");
        return;
    }

    pAuth = ConfigCtx::getCurConfigCtx()->getTag(pNode, "zconfAuth");
    if (NULL == pAuth)
    {
        LS_ERROR("[ZCONFCLIENT] A ZconfAuth parameter is required if client is enabled.");
        return;
    }

    ZConfManager::getInstance().init(pAuth, pAdcList, pConfName);
}


int HttpServerImpl::addVirtualHostMapping(HttpListener *pListener,
        const char *value,
        const char *pVHostName)
{
    char pVHost[256] = {0};
    const char *p = strchr(value, ' ');

    if (!p)
        p = strchr(value, '\t');

    if (p && p - value < 256)
        memcpy(pVHost, value, p - value);
    else
        return LS_FAIL;

    if ((pVHostName) && (strcmp(pVHostName, pVHost) != 0))
        return 1;

    if (strcmp(pVHost, DEFAULT_ADMIN_SERVER_NAME) == 0)
    {
        LS_ERROR(ConfigCtx::getCurConfigCtx(),
                 "can't bind administration server to normal listener %s, "
                 "instead, configure listeners for administration server in "
                 "$SERVER_ROOT/admin/conf/admin_config.conf", pListener->getAddrStr());
        return LS_FAIL;
    }

    //at least move ahead for one char position
    const char *pDomains = p;
    skip_leading_space(&pDomains);

    if (pDomains == NULL)
    {
        LS_ERROR(ConfigCtx::getCurConfigCtx(),
                 "missing <domain> in <vhostMap> - vhost = %s listener = %s",
                 pVHost, pListener->getAddrStr());
        return LS_FAIL;
    }

    return pListener->mapDomainList(getVHost(pVHost), pDomains);
}


int HttpServerImpl::addVirtualHostMapping(HttpListener *pListener,
        const XmlNode *pNode,
        const char *pVHostName)
{
    const char *pVHost = ConfigCtx::getCurConfigCtx()->getTag(pNode, "vhost");

    if (pVHost == NULL)
        return LS_FAIL;

    if ((pVHostName) && (strcmp(pVHostName, pVHost) != 0))
        return 1;

    if (strcmp(pVHost, DEFAULT_ADMIN_SERVER_NAME) == 0)
    {
        LS_ERROR(ConfigCtx::getCurConfigCtx(),
                 "can't bind administration server to normal listener %s, "
                 "instead, configure listeners for administration server in "
                 "$SERVER_ROOT/admin/conf/admin_config.conf", pListener->getAddrStr());
        return LS_FAIL;
    }

    const char *pDomains = pNode->getChildValue("domain");

    if (pDomains == NULL)
    {
        LS_ERROR(ConfigCtx::getCurConfigCtx(),
                 "missing <domain> in <vhostMap> - vhost = %s listener = %s",
                 pVHost, pListener->getAddrStr());
        return LS_FAIL;
    }

    return pListener->mapDomainList(getVHost(pVHost), pDomains);
}


int HttpServerImpl::configVirtualHostMappings(HttpListener *pListener,
        const XmlNode *pNode,
        const char *pVHostName)
{
    int add = 0;

    if ((pNode != NULL) && (pListener))
    {
        XmlNodeList list;
        pNode->getAllChildren(list);
        XmlNodeList::const_iterator iter;

        for (iter = list.begin(); iter != list.end(); ++iter)
        {
            if (strcasecmp((*iter)->getName(), "map") == 0)
            {
                if (addVirtualHostMapping(pListener, (*iter)->getValue(),
                                          pVHostName) == 0)
                    ++add;
            }
        }
    }

    return add;
}


int HttpServerImpl::configListenerVHostMap(const XmlNode *pRoot,
        const char *pVHostName)
{
    const XmlNode *pNode = pRoot;
    const XmlNodeList *pList = pNode->getChildren("listener");

    if (pList)
    {
        XmlNodeList::const_iterator iter;

        for (iter = pList->begin(); iter != pList->end(); ++iter)
        {
            const XmlNode *pListenerNode = *iter;
            const char *pName = pListenerNode->getChildValue("name", 1);
            HttpListener *pListener = getListener(pName);

            if (pListener)
            {
                if ((configVirtualHostMappings(pListener, pListenerNode, pVHostName) > 0)
                    && (pVHostName))
                    pListener->endConfig();

                if (pListener->isSendZConf())
                    ZConfManager::getInstance().appendListener(pListener);
            }
        }
    }

    return 0;
}


int HttpServerImpl::enableQuicListener(HttpListener *pListener)
{
    QuicEngine *pQuic = HttpServer::getInstance().getQuicEngine();
    assert(pQuic);

    if (pListener->getQuicListener() == NULL)
        pListener->bindUdpPort();

    //12/4/2020, David added to cover pUdp is not NULL case, reported by Gilles BOUVIER
    UdpListener *pUdp = pListener->getQuicListener();
    VHostMap *pMap = pListener->getVHostMap();
    if (pUdp)
    {
        int s;
        char alt_svc[512];
        pMap->setQuicListener(pUdp);
        s = pQuic->getAltSvcVerStr(pUdp->getPort(), alt_svc, sizeof(alt_svc));
        if (0 == s)
            pMap->setAltSvc(alt_svc);
        else
            LS_ERROR("cannot generate Alt-Svc string");
    }
    return 0;
}


HttpListener *HttpServerImpl::configListener(const XmlNode *pNode,
        int isAdmin)
{
    int iNumChildren;
    // extract listner info
    while (1)
    {
        if (strcmp(pNode->getName(), "listener") != 0)
            break;

        const char *pName = ConfigCtx::getCurConfigCtx()->getTag(pNode,  "name",
                            1);
        if (pName == NULL)
            break;

        ConfigCtx currentCtx(pName);
        const char *pAddr = ConfigCtx::getCurConfigCtx()->getTag(pNode,
                            "address");
        SslContext *pSSLCtx = NULL;
        if (pAddr == NULL)
            break;

        GSockAddr sockAddr;
        if (sockAddr.set(pAddr, 0) == -1)
        {
            LS_ERROR(&currentCtx, "Failed to config listener [%s]: bad socket address [%s]", pName, pAddr);
            break;
        }
        char buf[256];
        if (strncmp(pAddr, "*:", 2) != 0)
            pAddr = sockAddr.toString(buf, sizeof(buf));

        int secure = ConfigCtx::getCurConfigCtx()->getLongValue(pNode, "secure", 0,
                     1, 0);
        if (secure)
        {
            ConfigCtx currentCtx("ssl");
            pSSLCtx = ConfigCtx::getCurConfigCtx()->newSSLContext(pNode, pAddr, NULL, NULL);
            if (!pSSLCtx)
            {
                delete pSSLCtx;
                pSSLCtx = NULL;
                // A secure listener with no statically-configured certificate is
                // valid when ACME is enabled: it serves vhost (e.g. template
                // member) certificates obtained via ACME through SNI later on.
                // Only treat a missing certificate as fatal when ACME is off.
                if (HttpServerConfig::getInstance().getAcme() ==
                    HttpServerConfig::ACME_DISABLED)
                    break;
            }
        }

        //If Admin with port 80 or 443, it will be ignored.
        const char *pPort = strrchr(pAddr, ':');
        if (isAdmin && pPort)
        {
            int nPort = atoi(++pPort);
            if (nPort == 80 || nPort == 443)
            {
                LS_ERROR(&currentCtx, "Can not set address %s to webAdmin!", pAddr);
                break;
            }
        }
        LS_DBG_L("Config listener [%s] [%s]", pName, pAddr);


        int reuseport = 0;

        if (!isAdmin)
            reuseport = ConfigCtx::getCurConfigCtx()->getLongValue(
                    pNode, "reusePort", 0, 1, 1);

        HttpListener *pListener = NULL;
        pListener = addListener(pName, pAddr, reuseport);
        if (pListener == NULL)
        {
            LS_ERROR(&currentCtx, "failed to start listener on address %s!", pAddr);
            break;
        }
        pListener->setSecure(secure);

        if (!isAdmin)
        {
            const XmlNode *p0 = pNode->getChild("modulelist", 1);

            pListener->m_moduleConfig.init(
                ModuleManager::getInstance().getModuleCount());
            pListener->m_moduleConfig.inherit(ModuleManager::getInstance().getGlobalModuleConfig());

            const XmlNodeList *pModuleList = p0->getChildren("module");
            if (pModuleList)
                ModuleConfig::parseConfigList(pModuleList, &pListener->m_moduleConfig,
                                              LSI_CFG_LISTENER, pName);

            pListener->getSessionHooks()->inherit(NULL, 1);
            ModuleManager::getInstance().applyConfigToIolinkRt(
                pListener->getSessionHooks(),
                &pListener->m_moduleConfig);
        }
//        else
//            pListener->getSessionHooks()->disableAll();

        if (pSSLCtx)
        {
            pListener->getVHostMap()->setSslContext(pSSLCtx);

            //Allow quic
            int iEnableQuic = ConfigCtx::getCurConfigCtx()->getLongValue(pNode, "enableQuic", 0, 1, 1);
            QuicEngine *pQuic = HttpServer::getInstance().getQuicEngine();
            if (iEnableQuic && pQuic)
            {
                if (reuseport)
                    pListener->enableReusePort();
                enableQuicListener(pListener);
            }
        }

        iNumChildren = HttpServerConfig::getInstance().getChildren();
        if (iNumChildren > 1)
        {
            unsigned long long binding = ConfigCtx::getCurConfigCtx()->getLongValue(pNode, "binding",
                          LONG_MIN, LONG_MAX, -1);
            if (isAdmin)
                binding = 1;

            if ((binding & ((1 << iNumChildren) - 1)) == 0)
            {
                LS_WARN(&currentCtx, "This listener is not bound to any server process, "
                        "it is inaccessible.");
            }
            pListener->setBinding(binding);
        }

        const char *pAdcPortList = NULL;
        pListener->setSendZConf(ConfigCtx::getCurConfigCtx()->getLongValue(pNode,
                                    "zconfSend", 0, 1, 1));
        if (!isAdmin && pListener->isSendZConf())
        {
            pAdcPortList = pNode->getChildValue("zconfPortList");
            if (pAdcPortList)
                pListener->setAdcPortList(pAdcPortList);
        }

        pListener->setName(pName);
        pListener->setAdmin(isAdmin);
        return pListener;
    }

    return NULL;
}


int HttpServerImpl::configListeners(const XmlNode *pRoot, int isAdmin)
{
    XmlNodeList list;
    int c = pRoot->getAllChildren(list);
    int add = 0 ;

    for (int i = 0 ; i < c ; ++ i)
    {
        XmlNode *pListenerNode = list[i];

        if (configListener(pListenerNode, isAdmin) != NULL)
            ++add ;
    }

    return add;
}


//#define ADMIN_CONFIG_NODE           "AdminConfigNode"
int HttpServerImpl::startAdminListener(const XmlNode *pRoot, const char *pName)
{
    ConfigCtx currentCtx("admin", "listener");

    if (!pRoot->getChild(pName) || configListeners(pRoot->getChild(pName), 1) <= 0)
    {
        LS_ERROR(&currentCtx, "No listener is available for admin virtual host!");
        return LS_FAIL;
    }
    return 0;
}


int HttpServerImpl::startListeners(const XmlNode *pRoot)
{

    ConfigCtx currentCtx("server", "listener");

    if (configListeners(pRoot, 0) <= 0)
        LS_WARN(&currentCtx, "No listener is available for normal virtual host!");

    return 0;
}
#define DEFAULT_ADMIN_FCGI_NAME     "AdminPHP"
#define DEFAULT_ADMIN_PHP_FCGI      "$VH_ROOT/fcgi-bin/admin_php"
static int buildExtappSocket(char *buf, int size, const char *name)
{
    const char *root = MainServerConfig::getInstance().getServerRoot();
    int rootLen = strlen(root);
    while (rootLen > 1 && root[rootLen - 1] == '/')
        --rootLen;
    int len = snprintf(buf, size, "uds:/%.*s/extapp-sock/%s",
                       rootLen, root, name);
    return (len > 0 && len < size && len - 5 < LS_UDS_MAX_LEN) ? 0 : -1;
}


#define ADMIN_PHP_SESSION           "$SERVER_ROOT/admin/tmp"
#define WEBADMIN_ENABLE_FILE        "$SERVER_ROOT/admin/conf/enable_webadmin"
#define WEBADMIN_DISABLED_HTML      "html.disabled/"


int HttpServerImpl::configAdminConsole(const XmlNode *pNode)
{
    const char *pChroot = MainServerConfig::getInstance().getChroot();
    int iChrootLen = MainServerConfig::getInstance().getChrootlen();
    char achPHPBin[MAX_PATH_LEN];
    ConfigCtx currentCtx("admin");
    LocalWorker *pFcgiApp = NULL;
    AutoStr2 sAcl;

    // The admin vhost survives an in-process reconfig, so the enable file is
    // only checked when the vhost is created; a restart re-evaluates it.
    HttpVHost *pVHostAdmin = getVHost(DEFAULT_ADMIN_SERVER_NAME);
    if (!pVHostAdmin)
        m_iWebAdminEnabled = loadWebAdminAcl(sAcl);

    if (m_iWebAdminEnabled)
    {
        if (ConfigCtx::getCurConfigCtx()->getAbsoluteFile(achPHPBin,
                DEFAULT_ADMIN_PHP_FCGI) ||
            (access(achPHPBin, X_OK) != 0))
        {
            LS_ERROR(&currentCtx, "missing PHP binary for admin server - %s!",
                     achPHPBin);
            return LS_FAIL;
        }

        const char *pURI = configAdminPhpUri(pNode);
        if (pURI == NULL)
            return LS_FAIL;
        pFcgiApp = createAdminPhpApp(pChroot, iChrootLen, pURI,
                                     achPHPBin, sizeof(achPHPBin));
    }
    else
        LS_NOTICE(&currentCtx, "WebAdmin console is disabled by default, "
                  "create file %s and restart server to enable it.",
                  WEBADMIN_ENABLE_FILE);

    if (!pVHostAdmin)
    {
        if ((pVHostAdmin = createAdminVhost(pFcgiApp, sAcl.c_str(),
                                            iChrootLen, achPHPBin,
                                            sizeof(achPHPBin))) == NULL)
            return LS_FAIL;
    }
    setAdminThrottleLimits(pVHostAdmin);
    pVHostAdmin->configSecurity(pNode);
    pVHostAdmin->initErrorLog(pNode, 0);
    pVHostAdmin->initAccessLog(pNode, 0);
    pVHostAdmin->setFeature(VH_QUIC_LISTENER, 1);
    //test if file $SERVER_ROOT/conf/disablewebconsole exist
    //skip admin listener configuration
    if (!enableWebConsole())
        return 0;

    // A disabled console serves only static files, so it needs no rules.
    if (m_iWebAdminEnabled)
    {
        char achRules[] =
            "RewriteCond %{REQUEST_URI} !^/(index|login)\\.php$\n"
            "RewriteCond %{REQUEST_URI} !^/view/(serviceMgr|confMgr|ajax_data|dashboard|logviewer|compilePHP|realtimestats)\\.php$\n"
            "RewriteRule \\.php - [F]\n";
        pVHostAdmin->getRootContext().configRewriteRule(NULL, achRules, NULL);
        pVHostAdmin->getRootContext().enableRewrite(1);
    }

    mapDomainList(pNode, pVHostAdmin);
    return 0;
}


const char *HttpServerImpl::configAdminPhpUri(const XmlNode *pNode)
{
    const char *pURI;
    static char defaultURI[LS_UDS_MAX_LEN + 5];
    if (buildExtappSocket(defaultURI, sizeof(defaultURI), "admin_php.sock") == -1)
        return NULL;

    pURI = pNode->getChildValue("phpFcgiAddr");

    if (pURI)
    {
        if ((strncasecmp(pURI, "UDS://", 6) != 0) &&
            (strncasecmp(pURI, "127.0.0.1:", 10) != 0) &&
            (strncasecmp(pURI, "localhost:", 10) != 0))
        {
            LS_WARN(ConfigCtx::getCurConfigCtx(),
                    "The PHP fast CGI for admin server must"
                    " use localhost interface"
                    " or unix domain socket, use default!");
            pURI = defaultURI;
        }
    }
    else
        pURI = defaultURI;

    GSockAddr addr;

    if (addr.set(pURI, NO_ANY))
    {
        LS_ERROR(ConfigCtx::getCurConfigCtx(),
                 "failed to set socket address %s for %s!",
                 pURI, DEFAULT_ADMIN_FCGI_NAME);
        return NULL;
    }
    return pURI;
}


static void setPHPHandler(HttpContext *pCtx, HttpHandler *pHandler,
                          char *pSuffix)
{
    char achMime[100];
    ls_snprintf(achMime, 100, "application/x-httpd-%s", pSuffix);
    pCtx->initMIME();
    pCtx->getMIME()->addMimeHandler(pSuffix, achMime,
                                    pHandler, NULL,  TmpLogId::getLogId());
}


static int detectIP(char family, char *str, char *pEnd, int ip_only)
{
    struct ifi_info *pHead = NICDetect::get_ifi_info(family, 1);
    struct ifi_info *iter;
    char *pBegin = str;
    char temp[80];

    for (iter = pHead; iter != NULL; iter = iter->ifi_next)
    {
        if (iter->ifi_addr)
        {
            GSockAddr::ntop(iter->ifi_addr, temp, 80);

            if (family == AF_INET6)
            {
                const struct in6_addr *pV6 = & ((const struct sockaddr_in6 *)
                                                iter->ifi_addr)->sin6_addr;

                if ((!IN6_IS_ADDR_LINKLOCAL(pV6)) &&
                    (!IN6_IS_ADDR_SITELOCAL(pV6)) &&
                    (!IN6_IS_ADDR_MULTICAST(pV6)))
                {
                    if (pBegin != str)
                        *str++ = ',';
                    if (ip_only)
                        str += ls_snprintf(str, pEnd - str, "[%s]", temp);
                    else
                        str += ls_snprintf(str, pEnd - str, "%s:[%s]", iter->ifi_name, temp);
                }
            }
            else
            {
                if (pBegin != str)
                    *str++ = ',';

                if (ip_only)
                    str += ls_snprintf(str, pEnd - str, "%s", temp);
                else
                    str += ls_snprintf(str, pEnd - str, "%s:%s", iter->ifi_name, temp);
            }
        }
    }

    if (pHead)
        NICDetect::free_ifi_info(pHead);

    return 0;
}


LocalWorker *HttpServerImpl::createAdminPhpApp(const char *pChroot,
        int iChrootLen,
        const char *pURI, char *pchPHPBin, size_t szPhpBin)
{
    LocalWorker *pFcgiApp = (LocalWorker *) ExtAppRegistry::addApp(
                                EA_LSAPI, DEFAULT_ADMIN_FCGI_NAME);
    assert(pFcgiApp);
    pFcgiApp->setURL(pURI);
    lstrncat(pchPHPBin, " -c ../conf/php.ini", szPhpBin);
    pFcgiApp->getConfig().setAppPath(&pchPHPBin[iChrootLen]);
    pFcgiApp->getConfig().setBackLog(100);
    pFcgiApp->getConfig().setSelfManaged(0);
    pFcgiApp->getConfig().setStartByServer(EXTAPP_AUTOSTART_CGID);
    pFcgiApp->setMaxConns(4);
    pFcgiApp->getConfig().setKeepAliveTimeout(30);
    pFcgiApp->getConfig().setInstances(4);
    pFcgiApp->getConfig().clearEnv();
    pFcgiApp->getConfig().addEnv("PHP_FCGI_MAX_REQUESTS=1000");
    /**
     * Disable the below code for this env will be added later
     */
//     snprintf(pchPHPBin, MAX_PATH_LEN,
//              "LSWS_EDITION=LiteSpeed Web Server/%s/%s",
//              "Open", PACKAGE_VERSION);
//     pFcgiApp->getConfig().addEnv(pchPHPBin);

    snprintf(pchPHPBin, MAX_PATH_LEN, "LSWS_STATDIR=%s", sStatDir);
    pFcgiApp->getConfig().addEnv(pchPHPBin);

    RLimits limits;
    limits.setDataLimit(500 * 1024 * 1024, 500 * 1024 * 1024);
    limits.setProcLimit(1000, 1000);
    pFcgiApp->getConfig().setRLimits(&limits);

    char pEnv[8192];

    snprintf(pEnv, 2048, "LS_SERVER_ROOT=%s",
             MainServerConfig::getInstance().getServerRoot());
    pFcgiApp->getConfig().addEnv(pEnv);

    if (pChroot)
    {
        snprintf(pEnv, 2048, "LS_CHROOT=%s", pChroot);
        pFcgiApp->getConfig().addEnv(pEnv);
    }

    snprintf(pEnv, 2048, "LS_PRODUCT=ows");
    pFcgiApp->getConfig().addEnv(pEnv);

    snprintf(pEnv, 2048, "LS_PLATFORM=%s", LS_PLATFORM);
    pFcgiApp->getConfig().addEnv(pEnv);

    snprintf(pEnv, 2048, "LSWS_CHILDREN=%d",
             HttpServerConfig::getInstance().getChildren());
    pFcgiApp->getConfig().addEnv(pEnv);

    if (HttpServerConfig::getInstance().getAdminSock() != NULL)
    {
        snprintf(pEnv, 2048, "LSWS_ADMIN_SOCK=%s",
                 HttpServerConfig::getInstance().getAdminSock());
        pFcgiApp->getConfig().addEnv(pEnv);
    }

    lstrncpy(pEnv, "LSWS_IPV4_ADDRS=", sizeof(pEnv));

    if (detectIP(AF_INET, pEnv + strlen(pEnv), &pEnv[8192], 0) == 0)
        pFcgiApp->getConfig().addEnv(pEnv);

    lstrncpy(pEnv, "LSWS_IPV6_ADDRS=", sizeof(pEnv));

    if (detectIP(AF_INET6, pEnv + strlen(pEnv), &pEnv[8192], 0) == 0)
        pFcgiApp->getConfig().addEnv(pEnv);

    pFcgiApp->getConfig().addEnv("PATH=/bin:/usr/bin:/usr/local/bin");
    pFcgiApp->getConfig().addEnv(NULL);
    return pFcgiApp;
}


/**
 * WebAdmin is disabled unless WEBADMIN_ENABLE_FILE exists. The file may list
 * the IPs or subnets allowed to access WebAdmin, separated by whitespace or
 * commas; text after '#' to the end of the line is a comment. Returns 1 when
 * WebAdmin is enabled, with sAcl holding the allowed list (empty for no
 * extra restriction), 0 otherwise.
 */
int HttpServerImpl::loadWebAdminAcl(AutoStr2 &sAcl)
{
    char achFile[MAX_PATH_LEN];
    char achBuf[4096];
    int fd;
    ssize_t len;

    if ((ConfigCtx::getCurConfigCtx()->getAbsoluteFile(achFile,
            WEBADMIN_ENABLE_FILE) != 0) ||
        (access(achFile, F_OK) != 0))
        return 0;

    fd = open(achFile, O_RDONLY | O_NONBLOCK);
    if (fd == -1)
    {
        LS_ERROR(ConfigCtx::getCurConfigCtx(), "failed to read %s: %s, "
                 "keep WebAdmin disabled.", achFile, strerror(errno));
        return 0;
    }
    len = read(fd, achBuf, sizeof(achBuf));
    close(fd);
    // Refuse a truncated read rather than allow a cut-off address.
    if ((len < 0) || (len >= (ssize_t)sizeof(achBuf)))
    {
        LS_ERROR(ConfigCtx::getCurConfigCtx(), "failed to read %s, or file "
                 "is larger than %d bytes, keep WebAdmin disabled.", achFile,
                 (int)sizeof(achBuf) - 1);
        return 0;
    }

    char *p = achBuf;
    char *pEnd = achBuf + len;
    int hasEntry = 0;
    while (p < pEnd)
    {
        if (*p == '#')
        {
            while ((p < pEnd) && (*p != '\n'))
                *p++ = ' ';
            continue;
        }
        if ((*p == '\t') || (*p == '\0'))
            *p = ' ';
        else if (!isspace((unsigned char)*p) && (*p != ','))
            hasEntry = 1;
        ++p;
    }
    *pEnd = 0;
    if (hasEntry)
        sAcl.setStr(achBuf, len);
    LS_NOTICE(ConfigCtx::getCurConfigCtx(), "WebAdmin console is enabled by "
              "%s%s.", achFile, hasEntry ? " with IP access control" : "");
    return 1;
}


static void setWebAdminAcl(HttpContext *pContext, const char *pList)
{
    AccessControl *pAcl = new AccessControl();
    pAcl->addList("ALL", 0);
    if (pAcl->addList(pList, 1) == 0)
        LS_ERROR(ConfigCtx::getCurConfigCtx(), "no valid IP address in "
                 "%s, deny all access to WebAdmin.", WEBADMIN_ENABLE_FILE);
    pContext->setAccessControl(pAcl);
}


HttpVHost *HttpServerImpl::createAdminVhost(LocalWorker *pFcgiApp,
        const char *pAcl,
        int iChrootLen,
        char *pchPHPBin,
        size_t phpBinLen)
{
    const char *pAdminSock;
    char achRootPath[MAX_PATH_LEN];
    HttpVHost *pVHostAdmin = new HttpVHost(DEFAULT_ADMIN_SERVER_NAME);

    if (!pVHostAdmin)
    {
        ERR_NO_MEM("new HttpVHost()");
        return NULL;
    }

    if (addVHost(pVHostAdmin) != 0)
    {
        LS_ERROR(ConfigCtx::getCurConfigCtx(),
                 "failed to add admin virtual host!");
        delete pVHostAdmin;
        return NULL;
    }

    // Without the PHP app, WebAdmin is disabled: the document root holds
    // only the static notice page, and scripts are disabled.
    snprintf(pchPHPBin, phpBinLen, "%s%s",
             ConfigCtx::getCurConfigCtx()->getVhRoot(),
             pFcgiApp ? "html/" : WEBADMIN_DISABLED_HTML);
    pVHostAdmin->setDocRoot(pchPHPBin);
    ConfigCtx::getCurConfigCtx()->setDocRoot(pchPHPBin);
    pVHostAdmin->addContext("/", HandlerType::HT_NULL, pchPHPBin, NULL, 1);

    ConfigCtx::getCurConfigCtx()->getAbsoluteFile(achRootPath,
            "$SERVER_ROOT/docs/");
    HttpContext *pDocs = pVHostAdmin->addContext("/docs/",
                         HandlerType::HT_NULL, &achRootPath[iChrootLen], NULL, 1);
//     pVHostAdmin->addContext(pDocs);
    pDocs = &pVHostAdmin->getRootContext();
    if (pFcgiApp)
    {
        pFcgiApp->getConfig().setVHost(pVHostAdmin);

        pDocs->addDirIndexes("index.html, index.php");
        char achPHPSuffix[10] = "php";
        setPHPHandler(pDocs, pFcgiApp, achPHPSuffix);

        char achMIME[] = "text/html";
        lstrncpy(achPHPSuffix, "html", sizeof(achPHPSuffix));
        pDocs->getMIME()->addMimeHandler(achPHPSuffix, achMIME,
                                         HandlerFactory::getInstance(HandlerType::HT_NULL, NULL), NULL,
                                         TmpLogId::getLogId());
        // Set on the root context before contextInherit() so that every
        // admin context shares it.
        if (pAcl && *pAcl)
            setWebAdminAcl(pDocs, pAcl);
        pVHostAdmin->enableScript(1);
    }
    else
    {
        pDocs->addDirIndexes("index.html");
        pVHostAdmin->enableScript(0);
    }

    pVHostAdmin->followSymLink(2);
    pVHostAdmin->restrained(1);
    pVHostAdmin->getExpires().enable(1);
    pVHostAdmin->contextInherit();
    ConfigCtx::getCurConfigCtx()->getAbsoluteFile(achRootPath,
            "$SERVER_ROOT/conf/");
    pVHostAdmin->setUidMode(UID_DOCROOT);
    pVHostAdmin->updateUGid(TmpLogId::getLogId(), &achRootPath[iChrootLen], 0);

    pAdminSock = HttpServerConfig::getInstance().getAdminSock();
    if (pAdminSock != NULL)
        chown(&pAdminSock[5], pVHostAdmin->getUid(), pVHostAdmin->getGid());
    const char *pUserFile = "$SERVER_ROOT/admin/conf/htpasswd";

    if (ConfigCtx::getCurConfigCtx()->getValidFile(pchPHPBin, pUserFile,
            "user DB") == 0)
    {
        UserDir *pUserDir =
            pVHostAdmin->getFileUserDir(ADMIN_USERDB, pchPHPBin,
                                        NULL);

        if (!pUserDir)
            LS_ERROR(ConfigCtx::getCurConfigCtx(),
                     "Failed to create authentication DB.");
    }
    return pVHostAdmin;
}


void HttpServerImpl::setAdminThrottleLimits(HttpVHost *pVHostAdmin)
{
    ThrottleLimits *pTC = pVHostAdmin->getThrottleLimits();
#ifdef DEV_DEBUG
    pTC->setDynReqLimit(100);
    pTC->setStaticReqLimit(3000);
#else
    pTC->setDynReqLimit(2);
    pTC->setStaticReqLimit(30);
#endif

    if (ThrottleControl::getDefault()->getOutputLimit() != INT_MAX)
    {
        pTC->setOutputLimit(40960000);
        pTC->setInputLimit(204800);
    }
    else
    {
        pTC->setOutputLimit(INT_MAX);
        pTC->setInputLimit(INT_MAX);
    }
}


int HttpServerImpl::enableWebConsole()
{
    char theWebConsolePathe[MAX_PATH_LEN];
    if ((ConfigCtx::getCurConfigCtx()->getAbsoluteFile(theWebConsolePathe,
            "$SERVER_ROOT/conf/disablewebconsole") == 0) &&
        (access(theWebConsolePathe, F_OK) == 0))
        return 0;
    return 1;
}


void HttpServerImpl::mapDomainList(const XmlNode *pListenerNodes,
                                   HttpVHost *pVHost)
{
    const XmlNodeList *pList = pListenerNodes->getChildren("listener");
    if (pList)
    {
        XmlNodeList::const_iterator iter;

        for (iter = pList->begin(); iter != pList->end(); ++iter)
        {
            const XmlNode *pListenerNode = *iter;
            const char *pName = pListenerNode->getChildValue("name", 1);
            HttpListener *pListener = getListener(pName);

            if (pListener)
            {
                pListener->setBinding(1);
                pListener->getVHostMap()->clear();
                pListener->mapDomainList(pVHost, "*");
            }
        }
    }
}


void HttpServerImpl::setMaxConns(int32_t conns)
{
    if (conns > DEFAULT_MAX_CONNS)
        conns = DEFAULT_MAX_CONNS;
    ConnLimitCtrl::getInstance().setMaxConns(conns);
}


void HttpServerImpl::setMaxSSLConns(int32_t conns)
{
    if (conns > DEFAULT_MAX_SSL_CONNS)
        conns = DEFAULT_MAX_SSL_CONNS;
    ConnLimitCtrl::getInstance().setMaxSSLConns(conns);
}


// Creates pName and pName/ocspcache in the ramdisk for the server user,
// through fds opened without following links.
static int prepareRamdiskDir(const char *pRamdisk, const char *pName)
{
    ServerProcessConfig &procConf = ServerProcessConfig::getInstance();
    int ramFd = open(pRamdisk, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (ramFd == -1)
        return LS_FAIL;
    int fd = GPath::openOwnedDir(ramFd, pName, procConf.getWrkUid(),
                                 procConf.getGid(), 0750);
    close(ramFd);
    if (fd == -1)
        return LS_FAIL;
    int ocspFd = GPath::openOwnedDir(fd, "ocspcache", procConf.getWrkUid(),
                                     procConf.getGid(), 0700);
    close(fd);
    if (ocspFd == -1)
        return LS_FAIL;
    close(ocspFd);
    return 0;
}


int HttpServerImpl::configSysShmDirs(ConfigCtx *pConfigCtx, char *pConfDir)
{
    const char *pAppSuffix = "ols";
    const char *pRamdisk, *pBackup2 = "$SERVER_ROOT/admin/tmp";
    char achDir[MAX_PATH_LEN];


    if ((pConfDir != NULL)
        && ((LsShm::checkDirSpace(pConfDir) != LSSHM_OK)
            || (LsShm::addBaseDir(pConfDir) != LSSHM_OK)))
        LS_ERROR("Add configured default directory failed! '%s'", pConfDir);
    pRamdisk = LsShm::detectDefaultRamdisk();
    if (pRamdisk != NULL)
    {
        snprintf(achDir, MAX_PATH_LEN, "%s/%s/", pRamdisk, pAppSuffix);
        int ret = 0;
        if (!MainServerConfig::getInstance().getConfTestMode())
            ret = prepareRamdiskDir(pRamdisk, pAppSuffix);
        pRamdisk = NULL;
        if (ret != 0)
            LS_ERROR("Create default directory failed! '%s'", achDir);
        else if ((LsShm::checkDirSpace(achDir) != LSSHM_OK)
                 || (LsShm::addBaseDir(achDir) != LSSHM_OK))
            LS_ERROR("Add default directory failed!  '%s'", achDir);
        else
            pRamdisk = achDir;
    }
    pConfigCtx->initOcspCachePath(pRamdisk);
    snprintf(achDir, MAX_PATH_LEN, "/tmp/%s/shm/", pAppSuffix);
    if (LsShm::addBaseDir(achDir) != LSSHM_OK)
        LS_ERROR("Add backup directory 1 failed! '%s'", achDir);

    if (ConfigCtx::getCurConfigCtx()->getAbsolutePath(achDir, pBackup2) != 0)
        LS_DBG_L("Load backup dir failed");

    if (LsShm::addBaseDir(achDir) != LSSHM_OK)
        LS_DBG_L("Add backup directory 2 failed! '%s'", achDir);

    return LsShm::getBaseDirCount() != 0;
}


int HttpServerImpl::configTuning(const XmlNode *pRoot)
{
    ConfigCtx currentCtx("server", "tuning");
    const XmlNode *pNode = pRoot->getChild("tuning");

    if (pNode == NULL)
    {
        LS_NOTICE(&currentCtx, "no tuning set up!");
        return LS_FAIL;
    }

    //connections
    setMaxConns(currentCtx.getLongValue(pNode, "maxConnections", 1, 1000000,
                                        2000));
    setMaxSSLConns(currentCtx.getLongValue(pNode, "maxSslConnections", 0,
                                           1000000, 1000));
    HttpListener::setSockSendBufSize(
        currentCtx.getLongValue(pNode, "sndBufSize", 0, 512 * 1024, 0));
    HttpListener::setSockRecvBufSize(
        currentCtx.getLongValue(pNode, "rcvBufSize", 0, 512 * 1024, 0));
    HttpServerConfig &config = HttpServerConfig::getInstance();
    config.setKeepAliveTimeout(
        currentCtx.getLongValue(pNode, "keepAliveTimeout", 1, 10000, 15));
    config.setConnTimeOut(currentCtx.getLongValue(pNode, "connTimeout", 1,
                          10000, 30));
    config.setMaxKeepAliveRequests(
        currentCtx.getLongValue(pNode, "maxKeepAliveReq", 0, 32767, 100));

    //HTTP request/response
    config.setMaxURLLen(currentCtx.getLongValue(pNode, "maxReqURLLen", 100,
                        MAX_URL_LEN , DEFAULT_URL_LEN));
    config.setMaxHeaderBufLen(currentCtx.getLongValue(pNode,
                              "maxReqHeaderSize",
                              1024, MAX_REQ_HEADER_BUF_LEN, DEFAULT_REQ_HEADER_BUF_LEN));
    config.setMaxReqBodyLen(currentCtx.getLongValue(pNode, "maxReqBodySize",
                            4096, MAX_REQ_BODY_LEN, DEFAULT_REQ_BODY_LEN));
    config.setMaxDynRespLen(currentCtx.getLongValue(pNode, "maxDynRespSize",
                            4096,
                            MAX_DYN_RESP_LEN, DEFAULT_DYN_RESP_LEN));
    config.setMaxDynRespHeaderLen(currentCtx.getLongValue(pNode,
                                  "maxDynRespHeaderSize",
                                  200, MAX_DYN_RESP_HEADER_LEN, DEFAULT_DYN_RESP_HEADER_LEN));
    FileCacheDataEx::setTotalInMemCacheSize(currentCtx.getLongValue(pNode,
                                            "totalInMemCacheSize",
                                            0, LONG_MAX, DEFAULT_TOTAL_INMEM_CACHE));
    FileCacheDataEx::setTotalMMapCacheSize(currentCtx.getLongValue(pNode,
                                           "totalMMapCacheSize",
                                           0, LONG_MAX, DEFAULT_TOTAL_MMAP_CACHE));
    FileCacheDataEx::setMaxInMemCacheSize(currentCtx.getLongValue(pNode,
                                          "maxCachedFileSize",
                                          0, 16384, 4096));
    FileCacheDataEx::setMaxMMapCacheSize(currentCtx.getLongValue(pNode,
                                         "maxMMapFileSize",
                                         0, LONG_MAX, 256 * 1024));
    int etag = currentCtx.getLongValue(pNode, "fileETag", 0, 4 + 8 + 16,
                                       4 + 8 + 16);
    HttpServer::getInstance().getServerContext().setFileEtag(etag);

    int val = currentCtx.getLongValue(pNode, "useSendfile", 0, 1, 0);
    config.setUseSendfile(val);

    MultipartBodyGuard::setBlockEnabled(
        currentCtx.getLongValue(pNode, "blockUploadProgressNul", 0, 1, 0));
    MultipartBodyGuard::setScanLimit(currentCtx.getLongValue(
        pNode, "uploadProgressNulScanLimit", 0, MAX_REQ_BODY_LEN,
        MultipartBodyGuard::DEFAULT_SCAN_LIMIT));

    int maxAio = HttpServerConfig::AIO_POSIX;
#if IOURING
    maxAio = HttpServerConfig::AIO_IOURING;
#elif defined(LS_AIO_USE_LINUX_AIO)
    maxAio = AIO_LINUX_AIO;
#endif

    val = currentCtx.getLongValue(pNode, "useAIO", 0, maxAio, 0);
    if (val == HttpServerConfig::AIO_POSIX)
        LsPosixAioReq::load();

#if IOURING
    if (val == HttpServerConfig::AIO_IOURING && !Iouring::supported(false))
    {
        LS_NOTICE(&currentCtx, "io_uring specified, but not supported on this machine.  Downgrading to Linux Aio");
        val = HttpServerConfig::AIO_LINUX_AIO;
    }
#endif
    config.setUseAio(val);

    if (config.getUseAio())
    {
        int val = currentCtx.getLongValue(pNode, "aioBlockSize", 0, 7, 1);
        if (val == 0)
            val = 131072;
        else
            val = 65536 << val;
        LS_DBG("Using aioBlockSize: %d", val);
        config.setAioBlockSize(val);
    }

//     if (val)
//         FileCacheDataEx::setMaxMMapCacheSize(0);

    const char *pValue = pNode->getChildValue("sslDefaultCiphers");
    if (pValue)
        SslUtil::setDefaultCipherList(pValue);

    SslContext::setUseStrongDH(currentCtx.getLongValue(pNode, "SSLStrongDhKey",
                               0, 1, 1));

    // GZIP compression
    config.setGzipCompress(currentCtx.getLongValue(pNode, "enableGzipCompress",
                           0, 1, 1));
    config.setDynGzipCompress(currentCtx.getLongValue(pNode,
                              "enableDynGzipCompress",
                              0, 1, 0));
    config.setCompressLevel(currentCtx.getLongValue(pNode, "gzipCompressLevel",
                            1, 9, 4));
    config.setBrCompress(
#ifdef USE_BROTLI
        currentCtx.getLongValue(pNode, "enableBrCompress", 0, 6, 4)
#else
        0
#endif
    );
    config.setZstdCompress(
#ifdef USE_ZSTD
        currentCtx.getLongValue(pNode, "enableZstdCompress", 0, 6, 4)
#else
        0
#endif
    );
    config.setZstdCompressLevel(currentCtx.getLongValue(pNode,
                                "zstdCompressLevel", 1, 22, 3));
    pValue = pNode->getChildValue("compressibleTypes");
    if (pValue == NULL)
        pValue = "default";
    HttpMime::getMime()->setCompressibleByType(
        pValue, NULL, TmpLogId::getLogId());
    StaticFileCacheData::setUpdateStaticGzipFile(
        currentCtx.getLongValue(pNode, "gzipAutoUpdateStatic", 0, 1, 0),
        currentCtx.getLongValue(pNode, "gzipStaticCompressLevel", 1, 9, 6),
        currentCtx.getLongValue(pNode, "gzipMinFileSize", 200, LONG_MAX, 300),
        currentCtx.getLongValue(pNode, "gzipMaxFileSize", 200, LONG_MAX,
                                1024 * 1024)
    );
    StaticFileCacheData::setStaticBrOptions(
        currentCtx.getLongValue(pNode, "brStaticCompressLevel", 0, 11, 6)
    );
    StaticFileCacheData::setStaticZstdOptions(
        currentCtx.getLongValue(pNode, "zstdAutoUpdateStatic", 0, 1, 0),
        currentCtx.getLongValue(pNode, "zstdStaticCompressLevel", 0, 22, 3)
    );


    pValue = pNode->getChildValue("gzipCacheDir");
    char achBuf[MAX_PATH_LEN];
    const char *pOpenPath = NULL;

    if (!pValue)
        pValue = HttpServer::getInstance().getSwapDir();
    else
    {
        if (currentCtx.getAbsolutePath(achBuf, pValue) == -1)
        {
            LS_WARN(&currentCtx, "path of gzip cache is invalid, use default.");
            pValue = getSwapDir();
        }
        else
        {
            if (prepareWorkerCacheDir(achBuf, 0700) == -1)
            {
                LS_ERROR(&currentCtx, "Failed to create directory: %s .", achBuf);
                pValue = getSwapDir();
            }
            else
            {
                pOpenPath = achBuf;
                pValue = achBuf;
                pValue += MainServerConfig::getInstance().getChrootlen();
            }
        }
    }

    const size_t gzipCachePathReserve = 12 /* w<uid>/ */ + 5 /* /x/x/ */
                                        + 30 /* MD5 tail */ + 1;
    if (strlen(pValue) + gzipCachePathReserve > MAX_PATH_LEN)
    {
        LS_ERROR(&currentCtx, "path of gzip cache is too long, use default.");
        pValue = getSwapDir();
        pOpenPath = NULL;
    }
    char achGzipPath[MAX_PATH_LEN];
    lstrncpy(achGzipPath, pValue, sizeof(achGzipPath));
    prepareCompressCacheStore(pOpenPath ? pOpenPath : pValue, achGzipPath,
                              sizeof(achGzipPath));
    StaticFileCacheData::setCompressCachePath(achGzipPath);


    // shm
    const char *pShmDir = pNode->getChildValue("shmDefaultDir");
    char achShmDefDir[MAX_PATH_LEN];
    char *pConfDir = NULL;
    if (pShmDir != NULL)
    {
        if (currentCtx.getValidFile(achShmDefDir, pShmDir, "Shm Default Dir") == 0)
            pConfDir = achShmDefDir;
    }

    if (configSysShmDirs(&currentCtx, pConfDir) == 0)
    {
        LS_ERROR("Failed to init any system shm directories.");
        return -1;
    }

    int v = currentCtx.getLongValue(pNode, "sslEnableMultiCerts", 0, 1, 0);
    config.setEnableMultiCerts(v);

    int iSslCacheSize;
    int32_t iSslCacheTimeout;
    if (currentCtx.getLongValue(pNode, "sslSessionCache", 0, 1, 1) != 0)
    {
        iSslCacheSize = currentCtx.getLongValue(pNode, "sslSessionCacheSize",
                                                0, INT_MAX, 1000000);

        iSslCacheTimeout = currentCtx.getLongValue(pNode,
                           "sslSessionCacheTimeout",
                           0, INT_MAX, 216000);
        if (SslSessCache::getInstance().init(iSslCacheTimeout,
            iSslCacheSize, getuid(), getgid(), 0) != LS_OK)
        {
            LS_WARN("Failed to init SSL Session Id Cache");
            return -1;
        }
    }

    const char *pTKFile;
    char achTKFile[MAX_PATH_LEN];
    if (currentCtx.getLongValue(pNode, "sslSessionTickets", 0, 1, 1) == 1)
    {
        if ((pTKFile = pNode->getChildValue("sslSessionTicketKeyFile")) != NULL)
        {
            if (currentCtx.getValidFile(achTKFile, pTKFile,
                                        "Ticket Key File") == 0)
                pTKFile = achTKFile;
        }
        long iTicketLifetime = currentCtx.getLongValue(pNode,
                               "sslSessionTicketLifetime", 600, 86400, 3600);
        SslTicket::init(pTKFile, iTicketLifetime, getuid(), getgid());
    }

    const char *pOcspProxy;
    if ((pOcspProxy = pNode->getChildValue("sslOcspProxy")) != NULL)
    {
        int ret = SslOcspStapling::setProxy(pOcspProxy);
        LS_DBG("[OCSP] %s set OCSP verification using proxy server: %s",
               (ret == LS_OK) ? "Successfully" : "Failed to", pOcspProxy);
    }

    const char *pCAFile;
    char achCAFile[MAX_PATH_LEN];
    const char *pCAPath;
    char achCAPath[MAX_PATH_LEN];
    if ((pCAFile = pNode->getChildValue("sslDefaultCAFile")) != NULL)
    {
        if (currentCtx.getValidFile(achCAFile, pCAFile, "Default CA File") == 0)
            pCAFile = achCAFile;
    }
    if ((pCAPath = pNode->getChildValue("sslDefaultCAPath")) != NULL)
    {
        if (currentCtx.getValidFile(achCAPath, pCAPath, "Default CA Path") == 0)
            pCAPath = achCAPath;
    }
    SslUtil::initDefaultCA(pCAFile, pCAPath);

    SslContext::set_strict_sni(currentCtx.getLongValue(
                            pNode, "sslStrictSni", 0, 1, 0));

    initQuic(pNode);

    val = ConfigCtx::getCurConfigCtx()->getLongValue(pNode, "acme", 0, 2, 
            HttpServerConfig::ACME_OFF);
    HttpServerConfig::getInstance().setAcme((HttpServerConfig::AcmeConfigValues)val);


    pValue = pNode->getChildValue("proxyProtocol");
    if (pValue && *pValue)
    {
        AccessControl * proxyList = new AccessControl();
        if (proxyList->addList(pValue, AC_ALLOW) > 0)
        {
            LS_INFO("Enable PROXY protocol for %s", pValue);
            HttpServerConfig::getInstance().setProxyProtocolList(proxyList);
        }
        else
        {
            LS_WARN("Failed to enabled PROXY protocol for '%s'", pValue);
            delete proxyList;
        }
    }

    return 0;
}


int HttpServerImpl::configAccessDeniedDir(const XmlNode *pNode)
{
    int add = 0;
    DeniedDir *pDeniedDir = HttpServerConfig::getInstance().getDeniedDir();
    pDeniedDir->clear();
    const XmlNodeList *pList = pNode->getChildren("dir");

    if (pList)
    {
        XmlNodeList::const_iterator iter;

        for (iter = pList->begin(); iter != pList->end(); ++iter)
        {
            const XmlNode *pDir = *iter;

            if (pDir->getValue())
                if (pDeniedDir->addDir(pDir->getValue()) == 0)
                    add ++;
        }
    }

    return (add > 0);
}


void HttpServerImpl::maybeDownloadQuicCloudTrustIp()
{
    HttpFetch fetch;
    struct stat st;
    char path[4096];
    const char *pRoot = MainServerConfig::getInstance().getServerRoot();
    lsnprintf(path, sizeof(path), "%stmp/download-quic-cloud-ips",
              pRoot);
    if (lstat(path, &st) == 0)
    {
        if (!S_ISREG(st.st_mode) || st.st_nlink != 1)
        {
            LS_WARN("Removed invalid entry %s; downloading it again.", path);
            unlink(path);
        }
        else if (st.st_mtime > time(NULL) - 3600 * 24)
            return;
    }
    downloadQuicCloudTrustIp();
}


int HttpServerImpl::downloadQuicCloudTrustIp()
{
    HttpFetch fetch;
    char path[4096];
    const char *pRoot = MainServerConfig::getInstance().getServerRoot();

    LS_INFO("Download QUIC.cloud whitelist IP to tmp/download-quic-cloud-ips ...");
    lsnprintf(path, sizeof(path), "%stmp/download-quic-cloud-ips.tmp",
              pRoot);
    int ret = fetch.startReq("https://quic.cloud/ips?ln", 0, 1, NULL, 0, path);
    if (ret == 0)
    {
        ret = fetch.process();
        if (ret == LS_OK && fetch.getStatusCode() == 200)
        {
            char final_path[4096];
            lsnprintf(final_path, sizeof(final_path),
                    "%stmp/download-quic-cloud-ips",
                    pRoot);
            rename(path, final_path);
            return LS_OK;
        }
    }
    return LS_FAIL;
}


void HttpServerImpl::gracefulRestartIfIpsChange()
{
    char current_ip_list[40960] = "";
    int current_len;
    char new_ip_list[40960] = "";
    int new_len;
    const char *pRoot = MainServerConfig::getInstance().getServerRoot();

    new_len = GPath::readFile(new_ip_list, sizeof(new_ip_list) - 1,
                              "tmp/download-quic-cloud-ips.tmp", pRoot);
    if (new_len > 0)
        new_ip_list[new_len] = '\0';

    current_len = GPath::readFile(current_ip_list, sizeof(current_ip_list) - 1,
                                  "tmp/download-quic-cloud-ips", pRoot);
    if (current_len > 0)
        current_ip_list[current_len] = '\0';

    if (new_len > 0)
    {
        if (current_len != new_len
            || memcmp(new_ip_list, current_ip_list, new_len) != 0)
        {
            LS_NOTICE("QUIC.cloud IP list has been changed, request  "
                      "a graceful restart.");

            ServerInfo::getServerInfo()->setRestart(2);
        }
        char tmp_path[4096];
        lsnprintf(tmp_path, sizeof(tmp_path),
                "%stmp/download-quic-cloud-ips.tmp",
                MainServerConfig::getInstance().getServerRoot());
        char final_path[4096];
        lsnprintf(final_path, sizeof(final_path),
                "%stmp/download-quic-cloud-ips",
                MainServerConfig::getInstance().getServerRoot());
        if (rename(tmp_path, final_path))
            LS_INFO("Error renaming %s to %s: %s", tmp_path, final_path,
                    strerror(errno));
    }
}


void HttpServerImpl::updateQuicCloudTrustIp(bool force)
{
    char current_ip_list[40960] = "";
    int current_len;
    char new_ip_list[40960] = "";
    int new_len;
    char *list = current_ip_list;
    const char *pRoot = MainServerConfig::getInstance().getServerRoot();

    new_len = GPath::readFile(new_ip_list, sizeof(new_ip_list) - 1,
                              "tmp/download-quic-cloud-ips", pRoot);
    if (new_len > 0)
        new_ip_list[new_len] = '\0';

    current_len = GPath::readFile(current_ip_list, sizeof(current_ip_list) - 1,
                                  "admin/conf/quic-cloud-ips", pRoot);
    if (current_len > 0)
        current_ip_list[current_len] = '\0';

    if (new_len > 0)
    {
        if (current_len != new_len
            || memcmp(new_ip_list, current_ip_list, new_len) != 0)
        {
            GPath::writeFile(new_ip_list, new_len,
                             "admin/conf/quic-cloud-ips", 0644, pRoot);
            list = new_ip_list;
            current_len = new_len;
        }
        else if (!force)
            return;
    }
    else if (!force)
        return;
    if (current_len > 0)
    {
        if (!AccessControl::getAccessCtrl())
            AccessControl::setAccessCtrl(&m_accessCtrl);

        LS_INFO("Add QUIC.cloud IPs from admin/conf/quic-cloud-ips to trusted ACL ...");
        m_accessCtrl.addList(list, AC_TRUST);
    }
}


void HttpServerImpl::addCfTrustIp()
{
    static char s_cfSubnetV4[] =
            "173.245.48.0/20,103.21.244.0/22,103.22.200.0/22,"
            "103.31.4.0/22,141.101.64.0/18,108.162.192.0/18,"
            "190.93.240.0/20,188.114.96.0/20,197.234.240.0/22,"
            "198.41.128.0/17,162.158.0.0/15,104.16.0.0/13,"
            "104.24.0.0/14,172.64.0.0/13,131.0.72.0/22";
    static char s_cfSubnetV6[] =
            "2400:cb00::/32,2606:4700::/32,2803:f800::/32,"
            "2405:b500::/32,2405:8100::/32,2a06:98c0::/29,"
            "2c0f:f248::/32";

    if (!AccessControl::getAccessCtrl())
        AccessControl::setAccessCtrl(&m_accessCtrl);

    LS_INFO("Add CloudFlare Subnets to trusted ACL ...");
    int n = m_accessCtrl.addList(s_cfSubnetV4, AC_TRUST);
    LS_DBG("Add CloudFlare %d IPv4 subnets: '%s'", n, s_cfSubnetV4);
    n = m_accessCtrl.addList(s_cfSubnetV6, AC_TRUST);
    LS_DBG("Add CloudFlare %d IPv6 subnets: '%s'", n, s_cfSubnetV6);
}


void HttpServerImpl::addLocalTrustIp()
{
    if (m_sIpv4.len() > 0)
    {
        m_accessCtrl.addList(m_sIpv4.c_str(), AC_TRUST);
        LS_DBG("[ACL] Add local IPv4 as trusted IP: '%s'", m_sIpv4.c_str());
    }
    if (m_sIpv6.len() > 0)
    {
        m_accessCtrl.addList(m_sIpv6.c_str(), AC_TRUST);
        LS_DBG("[ACL] Add local IPv6 as trusted IP: '%s'", m_sIpv6.c_str());
    }
}



int HttpServerImpl::configSecurity(const XmlNode *pRoot)
{
    const XmlNode *pNode = pRoot->getChild("security", 1);
    {
        ConfigCtx currentCtx("server", "security");

        //const XmlNode* pNode = pRoot->getChild("security");
        if (pNode == NULL)
        {
            LS_NOTICE(&currentCtx, "no <security> section at server level.");
            return 1;
        }

        const XmlNode *pNode1 = pNode->getChild("accessDenyDir");

        if (pNode1 != NULL)
            configAccessDeniedDir(pNode1);

        HttpServerConfig &config = HttpServerConfig::getInstance();
        pNode1 = pNode->getChild("fileAccessControl");

        config.setFollowSymLink(
            currentCtx.getLongValue(pNode1, "followSymbolLink", 0, 2, 1));
        config.checkDeniedSymLink(currentCtx.getLongValue(pNode1,
                                  "checkSymbolLink", 0, 1, 0));
        config.forceStrictOwner(currentCtx.getLongValue(pNode1,
                                  "forceStrictOwnership", 0, 1, 0));

        config.setRequiredBits(
            currentCtx.getLongValue(pNode1, "requiredPermissionMask", 0, 0177777, 004,
                                    8));
        config.setForbiddenBits(
            currentCtx.getLongValue(pNode1, "restrictedPermissionMask", 0, 0177777,
                                    041111, 8));

        config.setScriptForbiddenBits(
            currentCtx.getLongValue(pNode1, "restrictedScriptPermissionMask", 0,
                                    0177777, 000, 8));
        config.setDirForbiddenBits(
            currentCtx.getLongValue(pNode1, "restrictedDirPermissionMask", 0, 0177777,
                                    000, 8));

        pNode1 = pNode->getChild("perClientConnLimit");

        if (pNode1)
        {
            ThrottleControl::getDefault()->config(pNode1,
                                                  ThrottleControl::getDefault(), &currentCtx);
            NtwkIOLink::enableThrottle((ThrottleControl::getDefault()->getOutputLimit()
                                        != INT_MAX));
            ClientCache::getInstance().resetThrottleLimit();
            ClientInfo::setPerClientSoftLimit(currentCtx.getLongValue(pNode1,
                                              "softLimit", 1, INT_MAX,
                                              INT_MAX));
            ClientInfo::setPerClientHardLimit(currentCtx.getLongValue(pNode1,
                                              "hardLimit", 1, INT_MAX,
                                              INT_MAX));
            ClientInfo::adjustStreamLimitBasedOnHardLimit();
            ClientInfo::setOverLimitGracePeriod(currentCtx.getLongValue(pNode1,
                                                "gracePeriod", 1, 3600,
                                                10));
            ClientInfo::setBanPeriod(currentCtx.getLongValue(pNode1,
                                     "banPeriod", 1, INT_MAX, 60));
        }

        const int iAllowExtAppSetuid = currentCtx.getLongValue(pNode,
                                                "allowExtAppSetuid", 0, 1, 1);
        LS_INFO("setuid %s allowed in Ext Apps",
            iAllowExtAppSetuid ? "is" : "is not");
        config.setAllowExtAppSetuid(iAllowExtAppSetuid);

        // bcrypt runs synchronously on the event loop; each cost step doubles
        // the work, so cap the cost accepted from password files.
        UserDir::setMaxBcryptCost(currentCtx.getLongValue(pNode,
                                  "maxBcryptCost", 4, 31, 12));

        // CGI
        CgidWorker *pWorker = (CgidWorker *) ExtAppRegistry::addApp(
                                  EA_CGID, LSCGID_NAME);
        pNode1 = pNode->getChild("CGIRLimit");

        if (pNode1)
        {
            if (pWorker)
                pWorker->config(pNode1);
        }
    }
    {

        ConfigCtx currentCtx("server", "security:accessControl");

        if (AccessControl::isAvailable(pNode))
        {
            currentCtx.configSecurity(&m_accessCtrl, pNode);
            AccessControl::setAccessCtrl(&m_accessCtrl);
        }
        else
            AccessControl::setAccessCtrl(NULL);
    }
    return 0;
}


int HttpServerImpl::configMime(const XmlNode *pRoot)
{
    const char *pValue = ConfigCtx::getCurConfigCtx()->getTag(pRoot, "mime");

    if (pValue != NULL)
    {
        char achBuf[MAX_PATH_LEN];

        if (ConfigCtx::getCurConfigCtx()->getValidFile(achBuf, pValue,
                "MIME config") != 0)
            return LS_FAIL;

        HttpMime::initBlank();
        if (HttpMime::getMime()->loadMime(achBuf) == 0)
        {
            //Check in the mime file
            plainconf::checkInFile(achBuf);
            return 0;
        }

        if (HttpMime::getMime()->getDefault() == 0)
            HttpMime::getMime()->initDefault();
    }

    return LS_FAIL;
}


int HttpServerImpl::denyAccessFiles(HttpVHost *pVHost, const char *pFile,
                                    int regex)
{
    HttpContext *pContext = new HttpContext();

    if (pContext)
    {
        pContext->setFilesMatch(pFile, regex);
        pContext->addAccessRule("*", 0);

        if (pVHost)
            pVHost->getRootContext().addFilesMatchContext(pContext);
        else
            m_serverContext.addFilesMatchContext(pContext);

        return 0;
    }

    return LS_FAIL;
}


int HttpServerImpl::testAndFixDirs(int parentFd, const char *pName,
                                   uid_t uid, gid_t gid, mode_t mod)
{
    if (parentFd == -1)
        return -1;
    if (getuid() != 0)
    {
        if (mkdirat(parentFd, pName, 0777) == 0)
            LS_NOTICE("[testAndFixDirs] \"%s\" not exist, created.", pName);
        return openat(parentFd, pName, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    }

    int replaced;
    int fd = GPath::openOwnedDir(parentFd, pName, uid, gid, mod, &replaced);
    if (replaced)
        LS_WARN("[testAndFixDirs] Removed non-directory entry \"%s\"; "
                "recreated it as a directory.", pName);
    if (fd == -1)
        LS_ERROR("[testAndFixDirs] Cannot prepare directory \"%s\": %s.",
                 pName, strerror(errno));
    return fd;
}


static void closeDirFd(int fd)
{
    if (fd != -1)
        close(fd);
}


void HttpServerImpl::fixServerDirs(uid_t uid, uid_t wrkUid, gid_t gid)
{
    int rootFd = open(MainServerConfig::getInstance().getServerRoot(),
                      O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (rootFd == -1)
    {
        LS_ERROR("[testAndFixDirs] Cannot open server root: %s.",
                 strerror(errno));
        return;
    }
    // The cache module keeps a workerUser store in a subdirectory.
    closeDirFd(testAndFixDirs(rootFd, "cachedata", uid, gid, 0755));
    closeDirFd(testAndFixDirs(rootFd, "autoupdate", wrkUid, gid, 0755));
    int tmpFd = testAndFixDirs(rootFd, "tmp", wrkUid, gid, 0755);
    closeDirFd(testAndFixDirs(tmpFd, "ocspcache", wrkUid, gid, 0700));
    closeDirFd(tmpFd);
    close(rootFd);
}

void HttpServerImpl::fixConfDirsPermission()
{
    bool rootuser = (getuid() == 0);
    if (!rootuser)
        return ;

    struct passwd *pw = getpwnam("lsadm");
    if (!pw)
    {
        LS_ERROR(ConfigCtx::getCurConfigCtx(), "Get lsadm passwd failed.");
        return ;
    }

    uid_t uid = pw->pw_uid;
    gid_t gid = ServerProcessConfig::getInstance().getGid();
    mode_t mod = 0750;
    bool needUpdated = false;

    char  achBuf[4096];
    const char *testDir[] = {"conf", "conf/templates", "conf/vhosts", };

    const char *pRoot = MainServerConfig::getInstance().getServerRoot();

    for (unsigned i = 0; i < sizeof(testDir) / sizeof(const char *); ++i)
    {
        ls_snprintf(achBuf, 4096, "%s/%s/", pRoot, testDir[i]);

        struct stat sb;
        int iStat = stat(achBuf, &sb);
        if (iStat == -1)
        {
            LS_NOTICE("[fixConfAndDirs] \"%s\" does not exist!!!", achBuf);
            break;
        }

        if (sb.st_uid != uid || sb.st_gid != gid || (sb.st_mode & 0777) != mod)
        {
            LS_NOTICE("[testAndFixDirs] \"%s\" own or permission need to be changed.", achBuf);
            needUpdated = true;
            break;
        }
    }

    if (needUpdated)
    {
        ls_snprintf(achBuf, 4096,
                    "chown -R %s:%s %s/conf/; "
                    "find %s/conf/ -type d -exec chmod 0750 {} +; "
                    "find %s/conf/ -type f -exec chmod 0640 {} +",
                    "lsadm", MainServerConfig::getInstance().getGroup(), pRoot,
                    pRoot, pRoot);
        system(achBuf);
    }

}


int HttpServerImpl::configServerBasic2(const XmlNode *pRoot,
                                       const char *pSwapDir)
{
    while (1)
    {
        const XmlNode *pNode;

        ConfigCtx currentCtx("server", "basics2");

        long inMemBufSize = ConfigCtx::getCurConfigCtx()->getLongValue(pRoot,
                            "inMemBufSize", 0,
                            LONG_MAX, 20 * 1024 * 1024);
        VMemBuf::setMaxAnonMapSize(inMemBufSize);
        //const char *pValue = m_pRoot->getChildValue( "swappingDir" );

        if (pSwapDir)
            setSwapDir(pSwapDir);

        // char  achBuf[4096];
        // ls_snprintf(achBuf, 4096, "%s/tmp/ocspcache/",
        //             MainServerConfig::getInstance().getServerRoot());
        // SslOcspStapling::setCachePath(achBuf);

        m_serverContext.configAutoIndex(pRoot);
        m_serverContext.configDirIndex(pRoot);
        int sv = ConfigCtx::getCurConfigCtx()->getLongValue(pRoot,
                 "showVersionNumber", 0, 2, 0);
        HttpRespHeaders::hideServerSignature(sv);

        if (!sv)
        {
            LS_INFO(&currentCtx,
                    "For better obscurity, server version number is hidden"
                    " in the response header.");
        }

        HttpServerConfig::getInstance().setUseProxyHeader(
            ConfigCtx::getCurConfigCtx()->getLongValue(pRoot,
                    "useIpInProxyHeader", 0, 4, 2));

        denyAccessFiles(NULL, ".ht*", 0);

        if (configMime(pRoot) != 0)
        {
            LS_ERROR(&currentCtx, "failed to load mime configure");
            break;
        }

        pNode = pRoot->getChild("expires");

        if (pNode)
        {
            m_serverContext.getExpires().config(pNode,
                                                NULL, &m_serverContext);

            HttpMime::getMime()->setExpiresByType(
                pNode->getChildValue("expiresByType"), NULL, TmpLogId::getLogId());
        }

        configSecurity(pRoot);

        sv = currentCtx.getLongValue(pRoot, "autoDetectCdn", 0, 3, 3);
        if (sv & 1)
        {   //quic.cloud
            maybeDownloadQuicCloudTrustIp();
            updateQuicCloudTrustIp(true);
        }
        if (sv & 2)
            addCfTrustIp();

        sv = currentCtx.getLongValue(pRoot, "autoWhiteListLocalIps", 0, 1, 1);
        if (sv)
            addLocalTrustIp();

        pNode = pRoot->getChild("lsrecaptcha");
        if (pNode) {
            initLsrecaptcha(pNode);
        }

        m_serverContext.setModuleConfig(ModuleManager::getInstance().getGlobalModuleConfig(), 0);
        m_serverContext.initExternalSessionHooks();
        return 0;

    }

    return LS_FAIL;

}


int HttpServerImpl::configMultiplexer(const XmlNode *pNode)
{
    const char *pType = NULL;
    //const XmlNode *pNode = m_pRoot->getChild( "tuning" );

    if (pNode)
        pType = pNode->getChildValue("eventDispatcher");

    if (m_dispatcher.init(pType) == -1)
    {
        LS_ERROR(ConfigCtx::getCurConfigCtx(),
                 "Failed to initialize I/O event dispatcher type: %s, error: %s",
                 pType, strerror(errno));

        if (pType && (strcasecmp(pType, "poll") != 0))
        {
            LS_NOTICE(ConfigCtx::getCurConfigCtx(),
                      "Fall back to I/O event dispatcher type: poll");
            return m_dispatcher.init("poll");
        }

        return LS_FAIL;
    }

    return 0;
}


void HttpServerImpl::configVHTemplateToListenerMap(
    const XmlNodeList *pList, TPointerList<HttpListener> &listeners,
    XmlNode *pVhConfNode, XmlNode *pTmpConfNode, const char *pTemplateName)
{
    XmlNodeList::const_iterator iter;

    for (iter = pList->begin(); iter != pList->end(); ++iter)
    {
        const char *pName = ConfigCtx::getCurConfigCtx()->getTag((*iter),
                            "name", 1);
        const char *pDomain = (*iter)->getChildValue("vhDomain");
        const char *pAliases = (*iter)->getChildValue("vhAliases");
        const char *pVhRoot = (*iter)->getChildValue("vhRoot");

        if (!pName)
            continue;

        if (!pDomain)
            pDomain = pName;

        if (getVHost(pName))
        {
            ConfigCtx currentCtx(pTemplateName);
            LS_INFO(&currentCtx,
                    "Virtual host %s already exists, skip template configuration.",
                    pName);
            continue;
        }
        ConfigCtx::getCurConfigCtx()->setVhName(pName);

        ConfigCtx currentCtx(pName);

        HttpVHost *pVHost = HttpVHost::configVHost(pTmpConfNode, pName,
                            pDomain, pAliases, pVhRoot, pVhConfNode);

        if (!pVHost)
            continue;

        if (addVHost(pVHost))
        {
            delete pVHost;
            continue;
        }

        if (listeners.size() > 0)
        {
            TPointerList<HttpListener>::iterator iter;

            for (iter = listeners.begin(); iter != listeners.end(); ++iter)
            {
                LS_DBG("Overall acme: %d, listener %s, secure: %d vhost acme: %d\n", 
                       HttpServerConfig::getInstance().getAcme(), (*iter)->getName(),
                       (*iter)->getSecure(), pVHost->getAcme());
                // getAcme()==1 means this member explicitly enabled ACME; ==2
                // means it explicitly opted out and must not get a cert even
                // under global AutoCert. Pure global-ON members (==0) are
                // handled by UseAcme::vhostActivate() below, not here.
                if ((*iter)->getSecure() &&
                    (pVHost->getAcme() == 1 &&
                     HttpServerConfig::getInstance().getAcme() != HttpServerConfig::ACME_DISABLED))
                {
                    UseAcme *useAcme = UseAcme::acmeVhost(pVHost, pDomain, pAliases,
                                                          (*iter)->getAddrStr());
                    // A listener dedicated to template members has no inline
                    // map entries, so it never obtained a base SSL context at
                    // listener-config time. Without one the listener cannot
                    // start a TLS handshake or dispatch SNI to the per-vhost
                    // ACME certificate. Give it its own base context (owned
                    // solely by this listener's VHostMap) built from the
                    // member's ACME certificate.
                    if (useAcme && !(*iter)->getVHostMap()->getSslContext())
                    {
                        SslContext *pSSLCtx =
                            ConfigCtx::getCurConfigCtx()->justSSLContext(
                                NULL, (*iter)->getName(), NULL, useAcme);
                        if (pSSLCtx)
                            (*iter)->getVHostMap()->setSslContext(pSSLCtx);
                    }
                }
                mapListenerToVHost((*iter), pVHost, pDomain);

                if (pAliases)
                    mapListenerToVHost((*iter), pVHost, pAliases);

            }

        }

        UseAcme::vhostActivate(pVHost);
    }
}


int HttpServerImpl::configVHTemplate(const XmlNode *pNode)
{
    XmlNode *pVhConfNode;
    XmlNode *pTmpConfNode;
    TPointerList<HttpListener> listeners;
    const char *pTemplateName = ConfigCtx::getCurConfigCtx()->getTag(pNode,
                                "name", 1);
    {
        if (!pTemplateName)
            return LS_FAIL;

        ConfigCtx currentCtx(pTemplateName);

        const char *pConfFile = ConfigCtx::getCurConfigCtx()->getTag(pNode,
                                "templateFile");

        if (!pConfFile)
            return LS_FAIL;

        char achTmpConf[MAX_PATH_LEN];

        if (ConfigCtx::getCurConfigCtx()->getValidFile(achTmpConf, pConfFile,
                "vhost template config") != 0)
            return LS_FAIL;

        pTmpConfNode = plainconf::parseFile(achTmpConf, "virtualHostTemplate");

        if (pTmpConfNode == NULL)
        {
            LS_ERROR(&currentCtx, "cannot load configure file - %s !", achTmpConf);
            return LS_FAIL;
        }

        pVhConfNode = pTmpConfNode->getChild("virtualHostConfig");

        if (!pVhConfNode)
        {
            LS_ERROR(&currentCtx, "missing <virtualHostConfig> tag in the template");
            delete pTmpConfNode;
            return LS_FAIL;
        }

        const char *pListeners = pNode->getChildValue("listeners");

        if (pListeners)
        {
            StringList  listenerNames;
            listenerNames.split(pListeners, strlen(pListeners) + pListeners, ",");
            StringList::iterator iter;

            for (iter = listenerNames.begin(); iter != listenerNames.end(); ++iter)
            {
                HttpListener *p = getListener((*iter)->c_str());

                if (!p)
                    LS_ERROR(&currentCtx, "Listener [%s] does not exist", (*iter)->c_str());
                else
                    listeners.push_back(p);
            }
        }
    }
    const XmlNodeList *pList = pNode->getChildren("member");

    if (pList)
        configVHTemplateToListenerMap(pList, listeners, pVhConfNode, pTmpConfNode,
                                      pTemplateName);

    delete pTmpConfNode;
    return 0;
}


int HttpServerImpl::configVHTemplates(const XmlNode *pRoot)
{
    ConfigCtx currentCtx("template");
    const XmlNode *pNode = pRoot->getChild("vhTemplateList", 1);

    const XmlNodeList *pList = pNode->getChildren("vhTemplate");

    if (pList)
    {
        XmlNodeList::const_iterator iter;

        for (iter = pList->begin(); iter != pList->end(); ++iter)
            configVHTemplate(*iter);
    }

    return 0;
}


int HttpServerImpl::configVHosts(const XmlNode *pRoot)
{
    ConfigCtx currentCtx("server", "vhosts");
    const XmlNode *pNode = pRoot->getChild("virtualHostList", 1);

    const XmlNodeList *pList = pNode->getChildren("virtualHost");

    if (pList)
    {
        XmlNodeList::const_iterator iter;

        for (iter = pList->begin(); iter != pList->end(); ++iter)
        {
            const XmlNode *pVhostNode = *iter;
            //m_achVhRoot[0] = 0;
            ConfigCtx::getCurConfigCtx()->clearVhRoot();
            HttpVHost *pVHost = HttpVHost::configVHost(const_cast <XmlNode *>
                                (pVhostNode));

            if (pVHost)
            {
                addVHost(pVHost);
            }
        }
    }

    return 0;
}


// Opens the parent of path, creating it if missing. *ppName is set to the
// last component, which is copied into achDir.
static int openStatDirParent(const char *path, char *achDir, size_t size,
                             const char **ppName, int mod)
{
    size_t len = strlen(path);
    while (len > 1 && path[len - 1] == '/')
        --len;
    if (len >= size - 1)
        return -1;
    memcpy(achDir, path, len);
    achDir[len] = 0;
    char *p = strrchr(achDir, '/');
    if (!p || !p[1])
        return -1;
    *ppName = p + 1;
    char ch = p[1];
    p[1] = 0;
    int fd = open(achDir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd == -1 && errno == ENOENT
        && GPath::createMissingPath(achDir, mod) == 0)
        fd = open(achDir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    p[1] = ch;
    return fd;
}


void HttpServerImpl::verifyStatDir(const char *path)
{
    if (!path || !*path)
        return;
    if (MainServerConfig::getInstance().getConfTestMode())
    {
        sStatDir = path;
        return;
    }
    bool root = getuid() == 0;
    int mod = (root ? 0755 : 0777);
    char achDir[MAX_PATH_LEN];
    const char *pName;
    int parentFd = openStatDirParent(path, achDir, sizeof(achDir), &pName,
                                     mod);
    if (parentFd == -1)
    {
        LS_ERROR("Cannot open the parent directory of %s.", path);
        return;
    }
    int replaced;
    int fd = GPath::openDirAt(parentFd, pName, mod, LS_ODC_LINK_OWNER, NULL,
                              &replaced);
    close(parentFd);
    if (replaced)
        LS_WARN("Removed non-directory entry %s; recreated it as a "
                "directory.", path);
    if (fd == -1)
    {
        LS_ERROR("Cannot open statistics directory %s: %s", path, strerror(errno));
        return;
    }
    struct stat st;
    ServerProcessConfig &proc = ServerProcessConfig::getInstance();
    int ret = fstat(fd, &st);
    if (!ret && root)
    {
        struct stat tmp;
        bool pidFiles = stat(DEFAULT_TMP_DIR, &tmp) == 0
            && st.st_dev == tmp.st_dev && st.st_ino == tmp.st_ino;
        ret = proc.handoffWorkerDir(fd, pidFiles);
    }
    if (!ret && !root && st.st_uid != getuid())
        ret = access(path, W_OK | X_OK);
    if (!ret && (root || st.st_uid == getuid()) && (st.st_mode & 0005) != 0005)
        ret = fchmod(fd, (st.st_mode & 07777) | 0005);
    if (ret == 0)
        sStatDir = path;
    else
        LS_ERROR("Cannot prepare statistics directory %s: %s", path, strerror(errno));
    close(fd);
}


static int fixSymLinkLog(const char *pPath)
{
    struct stat st;
    int ret = lstat(pPath, &st);
    if (ret == 0)
    {
        if (S_ISLNK(st.st_mode))
        {
            unlink(pPath);
            return 1;
        }
    }
    return 0;
}


static void recreateLinkedLog(const char *pPath)
{
    if (fixSymLinkLog(pPath))
    {
        int fd = GPath::safeCreateFile(pPath, 0640);
        if (fd != -1)
            close(fd);
    }
}


// Sets the owner of a regular, single-link log file through an fd opened
// without following a link at the name.
static void chownLogFile(const char *pPath, uid_t uid, gid_t gid)
{
    if (!pPath)
        return;
    int fd = open(pPath, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    if (fd == -1)
        return;
    struct stat st;
    if (GPath::isSingleLinkRegular(fd, &st)
        && (st.st_uid != uid || st.st_gid != gid)
        && fchown(fd, uid, gid) == -1)
        LS_WARN("Cannot set the owner of log file %s: %s.", pPath,
                strerror(errno));
    close(fd);
}


int HttpServerImpl::configServerBasics(int reconfig, const XmlNode *pRoot)
{
    struct passwd *pw;
    MainServerConfig  &MainServerConfigObj =  MainServerConfig::getInstance();
    ServerProcessConfig &procConf = ServerProcessConfig::getInstance();

    ConfigCtx currentCtx("server", "basics");

    // This process-wide filesystem view is selected only at process startup.
    if (!reconfig)
    {
        const char *value = pRoot->getChildValue("workerVault");
        if (value && strcmp(value, "0") && strcmp(value, "1"))
        {
            LS_ERROR("workerVault must be 0 or 1");
            return LS_FAIL;
        }
        MainServerConfigObj.setWorkerVault(value && *value == '1');
    }

    while (1)
    {
#if defined(LS_AIO_USE_KQ)
        AioOutputStream::setAiokoLoaded();
#endif

        if (!MainServerConfigObj.getConfTestMode())
        {
            //if ( m_pServer->initErrorLog( pRoot, 1 ) )
            if (HttpServer::getInstance().initErrorLog(pRoot, 1))
                break;
        }
        else
        {
            HttpServer::getInstance().setErrorLogFile(TEST_CONF_LOG);
            HttpServer::getInstance().setLogLevel("WARN");
        }

        const char *pValue = pRoot->getChildValue("serverName");
        if (pValue != NULL)
            MainServerConfigObj.setServerName(pValue);
        else
        {
            //Since may run multiple instances, if empty here, use binary path for it
            pid_t pid = getpid();
            char bin_path[1024];
            ssize_t len;
            char sExe[128];
            sprintf(sExe, "/proc/%d/exe", pid);

            if ((len = readlink(sExe, bin_path, sizeof(bin_path)-1)) != -1)
            {
               bin_path[len] = '\0';
               MainServerConfigObj.setServerName(bin_path);
            }
            else
            {
                //MAC OS may go here
#ifndef HOST_NAME_MAX
#define HOST_NAME_MAX       64
#endif
                char hostname[HOST_NAME_MAX];
                if (gethostname(hostname, HOST_NAME_MAX)==0)
                    MainServerConfigObj.setServerName(hostname);
                else
                    MainServerConfigObj.setServerName("anonymous");
            }
        }


        if (!reconfig)
        {
            HttpServerConfig::getInstance().setAutoLoadHtaccess(
                currentCtx.getLongValue(pRoot, "autoLoadHtaccess", 0, 1, 0));

            const char *pUser = pRoot->getChildValue("user");
            const char *pGroup = pRoot->getChildValue("group");
            if (pGroup)
                MainServerConfigObj.setGroup(pGroup);
            if (pUser)
                MainServerConfigObj.setUser(pUser);
            gid_t gid = procConf.getGid();
            pw = Daemonize::configUserGroup(pUser, pGroup, gid);
            procConf.setGid(gid);
            if (!pw)
            {
                LS_ERROR(ConfigCtx::getCurConfigCtx(), "Invalid User Name(%s) "
                         "or Group Name(%s)!", pUser, pGroup);
                break;
            }

            procConf.setUid(pw->pw_uid);
            m_pri_gid = pw->pw_gid;

            const char *pWorkerUser = pRoot->getChildValue("workerUser");
            const char *error = procConf.configWorkerUser(pWorkerUser,
                                                         MainServerConfigObj.getWorkerVault());
            if (error)
            {
                LS_ERROR("workerUser '%s': %s", pWorkerUser ? pWorkerUser : "", error);
                if (MainServerConfigObj.getConfTestMode())
                    fprintf(stderr, "%s\n", error);
                break;
            }
            if (pWorkerUser && *pWorkerUser)
                LS_NOTICE(ConfigCtx::getCurConfigCtx(), "Workers run as '%s' "
                          "(uid %d); external applications default to '%s'.",
                          pWorkerUser, (int)procConf.getWrkUid(), pUser);

            if (!MainServerConfigObj.getConfTestMode())
            {
                recreateLinkedLog(HttpLog::getErrorLogFileName());
                chownLogFile(HttpLog::getErrorLogFileName(),
                             procConf.getWrkUid(), procConf.getGid());
            }

            if (getuid() == 0 && !MainServerConfigObj.getConfTestMode())
            {
                // Root creates the CGI daemon socket in cgid/; the server
                // group only needs to reach it. Set again at each start, as
                // the configured group may change.
                int rootFd = open(MainServerConfigObj.getServerRoot(),
                                  O_RDONLY | O_DIRECTORY | O_CLOEXEC);
                closeDirFd(testAndFixDirs(rootFd, "cgid", 0,
                                          procConf.getGid(), 0710));
                closeDirFd(rootFd);
            }
        }

        const char *pAdminEmails = pRoot->getChildValue("adminEmails");

        if (!pAdminEmails)
            pAdminEmails = "";

        MainServerConfigObj.setAdminEmails(pAdminEmails);

        const char *sDisableWebAdmin = pRoot->getChildValue("disableWebAdmin");
        if (sDisableWebAdmin != NULL)
            MainServerConfigObj.setDisableWebAdmin(atoi(sDisableWebAdmin));

        procConf.setPriority(ConfigCtx::getCurConfigCtx()->getLongValue(pRoot,
                             "priority", -20, 20, 0));

#ifndef IS_LSCPD
        int iNumProc = PCUtil::getNumProcessors();
        iNumProc = (iNumProc > 8 ? 8 : iNumProc);
        HttpServerConfig::getInstance().setChildren(
            ConfigCtx::getCurConfigCtx()->getLongValue(pRoot,
                    "httpdWorkers", 1, 16, iNumProc));
        LS_INFO(ConfigCtx::getCurConfigCtx(), "httpdWorkers: %d, "
                "Num of Processors: %d",
                HttpServerConfig::getInstance().getChildren(),
                iNumProc);
#else
        HttpServerConfig::getInstance().setChildren(1);
#endif


        const char *pGDBPath = pRoot->getChildValue("gdbPath");

        if (pGDBPath)
            MainServerConfigObj.setGDBPath(pGDBPath);

        MainServerConfigObj.setDisableLogRotateAtStartup(
            ConfigCtx::getCurConfigCtx()->getLongValue(pRoot, "disableInitLogRotation",
                    0, 1, 1));

        HttpStats::set503AutoFix(ConfigCtx::getCurConfigCtx()->getLongValue(
                                     pRoot, "AutoFix503", 0, 1, 1));
        HttpServerConfig::getInstance().setEnableH2c(
            ConfigCtx::getCurConfigCtx()->getLongValue(pRoot, "enableh2c",
                    0, 1, 0));

        long val = ConfigCtx::getCurConfigCtx()->getLongValue(pRoot,
                 "gracefulRestartTimeout", -1, INT_MAX, 300);
        if (val == -1)
            val = 3600 * 24;
        HttpServerConfig::getInstance().setRestartTimeOut(val);

        val = ConfigCtx::getCurConfigCtx()->getLongValue(pRoot, "enableLVE",
                                                         0, 3, 0);
        HttpServerConfig::getInstance().setEnableLve(val);
        LS_INFO(ConfigCtx::getCurConfigCtx(), "enableLVE: %ld", val);

        HttpServerConfig::getInstance().setCpuAffinity(
            ConfigCtx::getCurConfigCtx()->getLongValue(pRoot, "cpuAffinity", 0,
                                                       64, 0));
        val = ConfigCtx::getCurConfigCtx()->getLongValue(pRoot, "bubbleWrap",
                0, 2, HttpServerConfig::BWRAP_DISABLED);
        HttpServerConfig::getInstance().setBwrap((HttpServerConfig::BwrapConfigValues)val);

        const char *cmd = ConfigCtx::getCurConfigCtx()->getTag(pRoot, "bubbleWrapCmd", 0, 0);
        if (cmd)
            HttpServerConfig::getInstance().setBwrapCmdLine(cmd);
        LS_INFO(ConfigCtx::getCurConfigCtx(), "bubbleWrap: %ld, cmd: '%s'", val, cmd);

        if (HttpServerConfig::getInstance().getBwrap() == HttpServerConfig::BWRAP_DISABLED ||
            HttpServerConfig::getInstance().getBwrap() == HttpServerConfig::BWRAP_OFF)
        {
            long l = ConfigCtx::getCurConfigCtx()->getLongValue(pRoot, "nameSpace",
                    0, 2, HttpServerConfig::NS_DISABLED);
            HttpServerConfig::getInstance().setNS((HttpServerConfig::NSConfigValues)l);

            if (HttpServerConfig::getInstance().getNS() != HttpServerConfig::NS_DISABLED)
            {
                char conf_file[MAX_PATH_LEN];
                const char *conf = ConfigCtx::getCurConfigCtx()->getTag(
                    pRoot, "nameSpaceConf", 0, 0);
                if (conf)
                {
                    if (ConfigCtx::getCurConfigCtx()->getAbsoluteFile(conf_file, conf))
                        break;
                    if (access(conf_file, 0))
                    {
                        LS_ERROR("Specified name space config file does not exist: %s\n", conf);
                        conf = NULL;
                    }
                    else
                        HttpServerConfig::getInstance().setNSConf(strdup(conf_file));
                }
                LS_INFO("nameSpace: %ld, file: '%s'", l, conf);
            }
        }

        //this value can only be set once when server start.
        if (MainServerConfigObj.getCrashGuard() == 2)
            MainServerConfigObj.setCrashGuard(1);

        pValue = pRoot->getChildValue("statDir");
        if (pValue && isDefaultTmpDir(pValue))
        {
            LS_WARN("statDir cannot use the root-owned temporary directory; "
                    "using the default status directory");
            pValue = safeDefaultStatDir();
        }
        if (pValue == NULL)
            pValue = safeDefaultStatDir();
        if (!pValue)
        {
            LS_ERROR("Default status directory path is too long");
            return LS_FAIL;
        }
        verifyStatDir(pValue);
        m_sRTReportFile = sStatDir;
        m_sRTReportFile.append("/.rtreport", 10);
        int jsonStatus = ConfigCtx::getCurConfigCtx()->getLongValue(pRoot,
                         "jsonReports", 0, 1, 0);
        if (jsonStatus)
        {
            m_sRTReportFileJson = sStatDir;
            m_sRTReportFileJson.append("/.rtreport.json", 15);
            LS_DBG("Activated Json reports");
        }
        else
            LS_DBG("Json reports NOT activated");
        if (!MainServerConfigObj.getConfTestMode()
            && strcmp(sStatDir, DEFAULT_TMP_DIR) != 0)
        {
            createRtRptLink(HttpServerConfig::getInstance().getChildren(),
                            ".rtreport", ".status");
            if (m_sRTReportFileJson.len())
                createRtRptLink(HttpServerConfig::getInstance().getChildren(),
                                ".rtreport.json", ".status.json");
        }

        // A configuration test leaves the file system unchanged.
        if (!MainServerConfigObj.getConfTestMode())
        {
            fixServerDirs(procConf.getUid(), procConf.getWrkUid(),
                          procConf.getGid());
            fixConfDirsPermission();

            char syscmd[1024] = {0};
#if defined(linux) || defined(__linux) || defined(__linux__) || defined(__gnu_linux__)
            snprintf(syscmd, 1024, "usermod -a -G %s lsadm", MainServerConfigObj.getGroup());
#endif

#if defined(__FreeBSD__ ) || defined(__NetBSD__) || defined(__OpenBSD__)
            snprintf(syscmd, 1024, "pw usermod lsadm -G %s", MainServerConfigObj.getGroup());
#endif

#if defined(macintosh) || defined(__APPLE__) || defined(__APPLE_CC__)
            snprintf(syscmd, 1024, "dseditgroup -o edit -a lsadm -t user %s", MainServerConfigObj.getGroup());
#endif
            if (*syscmd)
                ::system(syscmd);
        }

        return 0;
    }

    return LS_FAIL;
}


//Global level module config
int HttpServerImpl::configModules(const XmlNode *pRoot)
{
    const XmlNode *pNode = pRoot->getChild("modulelist", 1);
    if (ModuleManager::getInstance().initModule() != 0)
    {
        LS_DBG_L("ModuleManager initModule failed.");
        return LS_FAIL;
    }

    const XmlNodeList *pList = pNode->getChildren("module");
    int moduleCount = ModuleManager::getInstance().loadModules(pList);
    ModuleManager::getInstance().getGlobalModuleConfig()->init(moduleCount);
    //If global level is "not set", by default is enable, so set to 1 here, other level won't do that
    for (int i = 0; i < moduleCount; ++i)
        ModuleManager::getInstance().getGlobalModuleConfig()->get(i)->filters_enable = 1;
    ModuleConfig::parseConfigList(pList,
                                  ModuleManager::getInstance().getGlobalModuleConfig(), LSI_CFG_SERVER,
                                  pRoot->getName());
    ModuleManager::getInstance().runModuleInit();

    //all hooks are ready, init the RtHooks for ServerHooks
    LsiApiHooks::s_pServerSessionHooks->inherit(NULL, 1);
    ModuleManager::getInstance().applyConfigToServerRt(
        LsiApiHooks::s_pServerSessionHooks,
        ModuleManager::getInstance().getGlobalModuleConfig());

    LsiApiHooks::initModuleEnableHooks();
    return 0;
}


int HttpServerImpl::initGroups()
{
    char achBuf[256];

    if (Daemonize::initGroups(
            MainServerConfig::getInstance().getUser(),
            ServerProcessConfig::getInstance().getGid(),
            m_pri_gid, achBuf, 256))
    {
        LS_ERROR(ConfigCtx::getCurConfigCtx(), "%s", achBuf);
        return LS_FAIL;
    }

    return 0;
}


#define DEFAULT_ADMIN_CONFIG_FILE   "$VH_ROOT/conf/admin_config.conf"
#define ADMIN_CONFIG_NODE           "AdminConfigNode"
int HttpServerImpl::loadAdminConfig(XmlNode *pRoot)
{
    ConfigCtx currentCtx("admin");
    const char *pAdminRoot = "$SERVER_ROOT/admin";

    if (ConfigCtx::getCurConfigCtx()->getValidChrootPath(pAdminRoot,
            "admin vhost root") != 0)
    {
        LS_ERROR(&currentCtx, "The value of root directory to "
                 "admin server is invalid - %s!", pAdminRoot);
        return LS_FAIL;
    }

    char achConfFile[MAX_PATH_LEN];

    if (ConfigCtx::getCurConfigCtx()->getValidFile(achConfFile,
            DEFAULT_ADMIN_CONFIG_FILE,
            "configuration file for admin vhost") != 0)
    {
        LS_ERROR(&currentCtx, "missing configuration file for admin server: %s!",
                 achConfFile);
        return LS_FAIL;
    }

    XmlNode *pAdminConfNode = plainconf::parseFile(achConfFile, "adminConfig");

    if (pAdminConfNode == NULL)
    {
        LS_ERROR(&currentCtx, "cannot load configure file for admin server - %s !",
                 achConfFile);
        return LS_FAIL;
    }

    pRoot->addChild(ADMIN_CONFIG_NODE, pAdminConfNode);

    MainServerConfig::getInstance().setEnableCoreDump(
        ConfigCtx::getCurConfigCtx()->getLongValue(pAdminConfNode,
                "enableCoreDump", 0, 1, 0));
    return 0;
}


/**
 * detectMmdb: With XmlNodeList
 * "GeoIP DB": If the old keyword is generated with a mmdb file, let's
 *             offer this option to support it.  This function lets you know
 *             which object to instantiate (iptogeo2 or iptogeo).
 * returns 1 if new file, something else (0 or -1 if not).
 */
static int detectMmdb(const XmlNodeList *pList)
{
    XmlNodeList::const_iterator iter;

    LS_DBG("[GEO] configOldKeywordNewFile?\n");
    for (iter = pList->begin(); iter != pList->end(); ++iter)
    {
        XmlNode *p = *iter;
        const char *pFile = p->getValue();

        if (pFile && strstr(pFile, ".mmdb"))
        {
            LS_DBG("[GEO] detects MMDB file: %s\n", pFile);
            return 1;
        }
    }
    LS_DBG("[GEO] Did not find new file format\n");
    return 0;
}


int HttpServerImpl::configIpToGeo(const XmlNode *pNode)
{
    const XmlNodeList *pList = pNode->getChildren("geoipDB");
    Ip2Geo *pIp2Geo = NULL;

    if ((!pList) || (pList->size() == 0))
        return 0;

#ifdef ENABLE_IPTOGEO2
    if (detectMmdb(pList))
        pIp2Geo = new IpToGeo2();
#endif

    if (!pIp2Geo)
        return LS_FAIL;

    if (pIp2Geo->config(pList) == -1)
    {
        delete pIp2Geo;
        return LS_FAIL;
    }
    ClientCache::setIp2Geo(pIp2Geo);
    return 0;
}


int HttpServerImpl::configIpToLoc(const XmlNode *pNode)
{
    const XmlNode *p = pNode->getChild("ip2locDB");

    if (!p)
        return 0;

#ifdef USE_IP2LOCATION
    LS_DBG_H("Try to configure IP2Location.");
    IpToLoc *pIpToLoc = new IpToLoc();

    if (!pIpToLoc)
    {
        LS_NOTICE("Failed to create IpToLoc instance.");
        return LS_FAIL;
    }
    if (pIpToLoc->config(p) == LS_FAIL)
        delete pIpToLoc;
    else
    {
        LS_DBG_H("Successfully set up an IP2Location DB!");
        m_serverContext.setIpToLoc(1);
    }
#endif

    return 0;
}


int HttpServerImpl::configLsrecaptchaWorker(const XmlNode *pNode)
{
    const char *pName = "lsrecaptcha";
    int iAutoStart = EXTAPP_AUTOSTART_CGID;
    int backlog = 10;
    int instances = 1;
    int iMaxConns = 35;
    int iRetryTimeout = 15;
    int iInitTimeout = 60;
    int iBuffer = 0;
    int iKeepAlive = 1;
    int iKeepAliveTimeout = 60;

    char pAddr[LS_UDS_MAX_LEN + 5];
    if (buildExtappSocket(pAddr, sizeof(pAddr), "lsrecaptcha.sock") == -1)
        return -1;

    // FIXME: is this necessary?
    GSockAddr addr;
    if ( addr.set( pAddr, NO_ANY ) )
    {
        LS_ERROR(ConfigCtx::getCurConfigCtx(), "failed to set socket address %s!", pAddr);
        return -1;
    }

    const char *pPath = "$SERVER_ROOT/lsrecaptcha/_recaptcha";
    char achPath[MAX_PATH_LEN];
    if (ConfigCtx::getCurConfigCtx()->getAbsoluteFile(achPath, pPath) != 0) {
        LS_NOTICE(ConfigCtx::getCurConfigCtx(), "Module path is invalid.");
        return -1;
    }
    pPath = achPath;

    int selfManaged = 1;

    ExtWorker * pWorker = ExtAppRegistry::addApp(EA_LSAPI, pName);
    if ( !pWorker )
    {
        LS_ERROR(ConfigCtx::getCurConfigCtx(), "failed to add external processor!");
        return -1;
    }

    ExtWorkerConfig * pConfig = pWorker->getConfigPointer();
    assert( pConfig );
    if (pWorker->setURL(pAddr))
    {
        LS_ERROR(ConfigCtx::getCurConfigCtx(), "failed to set socket address to %s!",
                 pAddr);
        return -1;
    }

    pWorker->setRole( HandlerType::ROLE_RESPONDER );
    pConfig->setPersistConn( iKeepAlive );
    pConfig->setKeepAliveTimeout( iKeepAliveTimeout );
    pWorker->setMaxConns( iMaxConns );
    pConfig->setTimeout( iInitTimeout );
    pConfig->setRetryTimeout( iRetryTimeout );
    pConfig->setBuffering( iBuffer );

    pConfig->clearEnv();

    LocalWorker * pApp = dynamic_cast<LocalWorker *>( pWorker );
    if ( NULL == pApp )
    {
        LS_ERROR(ConfigCtx::getCurConfigCtx(), "Worker is not a localworker!. Fail configuration");
        return -1;
    }
    LocalWorkerConfig& config = pApp->getConfig();
    config.setBackLog( backlog );
    config.setAppPath( pPath );
    config.setInstances( instances );
    config.setPriority(ServerProcessConfig::getInstance().getPriority());
    config.setSelfManaged( selfManaged );
    if ( instances == 1 && selfManaged )
    {
        config.setRunOnStartUp( 0 );
        config.setStartByServer( iAutoStart );
        config.setDetached(1);
    }
    config.setMaxIdleTime( INT_MAX );
    //if (( instances != 1 )&&
    //    ( config.getMaxConns() > instances ))
    //{
    //    LS_NOTICE(ConfigCtx::getCurConfigCtx(), "Possible mis-configuration: 'Instances'=%d, "
    //            "'Max connections'=%d, unless one Fast CGI process is "
    //            "capable of handling multiple connections, "
    //            "you should set 'Instances' greater or equal to "
    //            "'Max connections'.", instances, config.getMaxConns());
    //    pApp->setMaxConns( instances );
    //}

    RLimits limits;
    config.setRLimits( &limits );

    config.applyStderrLog();
    Env * pEnv = config.getEnv();
    if ( pEnv->find( "PATH" ) == NULL )
    {
        pEnv->add( "PATH=/bin:/usr/bin" );
    }
    char achBuf[256];
    snprintf(achBuf, 200, "LSAPI_PPID_NO_CHECK=1");
    pEnv->add(achBuf);
    snprintf(achBuf, 200, "LSAPI_PGRP_MAX_IDLE=300");
    pEnv->add(achBuf);

    pEnv->add( 0, 0, 0, 0 );
    return 0;
}


int HttpServerImpl::configLsrecaptchaContexts()
{
    char achPath[MAX_PATH_LEN], achContext[MAX_PATH_LEN];

    HttpVHost *pGlobalVHost = HttpServerConfig::getInstance().getGlobalVHost();
    const char *pStaticUrl = Recaptcha::getStaticUrl()->c_str();
    const char *pStaticUrlEnd = (const char *)strrchr(pStaticUrl, '/');
    assert(pStaticUrlEnd != NULL);
    memcpy(achContext, pStaticUrl, pStaticUrlEnd - pStaticUrl);
    achContext[pStaticUrlEnd - pStaticUrl] = '\0';

    if (ConfigCtx::getCurConfigCtx()->getAbsolutePath(achPath, "$SERVER_ROOT/lsrecaptcha/") != 0) {
        LS_NOTICE(ConfigCtx::getCurConfigCtx(), "Recaptcha path is invalid.");
        return -1;
    }
    HttpContext *pStaticContext = pGlobalVHost->addContext(achContext,
            HandlerType::HT_SSI, achPath, NULL, 1);
    if (NULL == pStaticContext)
    {
        LS_NOTICE(ConfigCtx::getCurConfigCtx(), "Failed to add static lsrecaptcha context.");
        return -1;
    }

    if (ConfigCtx::getCurConfigCtx()->getAbsoluteFile(achPath, "$SERVER_ROOT/lsrecaptcha/_recaptcha_custom.shtml") == 0
        && access(achPath, F_OK) == 0 )
    {
        LS_INFO(ConfigCtx::getCurConfigCtx(),
                "Detect and use custom recaptcha page, %s.", achPath);
        Recaptcha::setStaticUrl("/.lsrecap/_recaptcha_custom.shtml");
    }

    char headers[] = "set cache-control no-cache,no-store,private\n"
                      "set x-frame-options SAMEORIGIN\n"  ;
    pStaticContext->setHeaderOps(ConfigCtx::getCurConfigCtx()->getLogId(),
                                 headers, sizeof(headers) - 1);
    pStaticContext->setIncludesNoExec(1);

    HttpContext *pVerifierCtx = pGlobalVHost->addContext(Recaptcha::getDynUrl()->c_str(),
            HandlerType::HT_LSAPI, NULL, "lsrecaptcha", 1);
    if (NULL == pVerifierCtx)
    {
        LS_NOTICE(ConfigCtx::getCurConfigCtx(), "Failed to add static lsrecaptcha context.");
        return -1;
    }
    pVerifierCtx->setCheckCaptcha(1);
    Recaptcha::setStaticCtx(pStaticContext);
    Recaptcha::setDynCtx(pVerifierCtx);
    return 0;
}


int HttpServerImpl::initLsrecaptcha(const XmlNode *pNode)
{
    ConfigCtx currentCtx("server", "recaptcha");

    uint16_t allowedBotHits = ConfigCtx::getCurConfigCtx()->getLongValue(pNode,
                                    "allowedRobotHits", 0, SHRT_MAX, 3);
    ClientInfo::setMaxAllowedBotHits(allowedBotHits);

    if (HttpServerConfig::getInstance().getGlobalVHost()->configRecaptcha(pNode))
        return -1;

    int ret = configLsrecaptchaWorker( pNode );
    if (ret)
        return ret;

    return configLsrecaptchaContexts();
}


int HttpServerImpl::configChroot(const XmlNode *pRoot)
{
    MainServerConfig  &MainServerConfigObj =  MainServerConfig::getInstance();
    if ((getuid() == 0)
        && (ConfigCtx::getCurConfigCtx()->getLongValue(pRoot, "enableChroot", 0, 1,
                0)))
    {
        const char *pValue = pRoot->getChildValue("chrootPath");

        if (pValue)
        {
            char achTemp[512];
            char *pChroot = achTemp;
            lstrncpy(pChroot, pValue, sizeof(achTemp));
            int len = strlen(pChroot);
            len = GPath::checkSymLinks(pChroot, pChroot + len,
                                       pChroot + sizeof(achTemp), pChroot, 1);

            if (len == -1)
            {
                LS_ERROR(ConfigCtx::getCurConfigCtx(), "Invalid chroot path.");
                return LS_FAIL;
            }

            if (* (pChroot + len - 1) != '/')
            {
                * (pChroot + len++) = '/';
                * (pChroot + len) = 0;
            }

            if ((*pChroot != '/')
                || (access(pChroot, F_OK) != 0))
            {
                LS_ERROR(ConfigCtx::getCurConfigCtx(),
                         "chroot must be valid absolute path: %s",
                         pChroot);
                lstrncpy(pChroot, "/", sizeof(achTemp) - strlen(achTemp));
                len = 1;
            }

            if (strncmp(pChroot, MainServerConfigObj.getServerRoot(), len) != 0)
            {
                LS_ERROR(ConfigCtx::getCurConfigCtx(),
                         "Server root: %s falls out side of chroot: %s, "
                         "disable chroot!", MainServerConfigObj.getServerRoot(), pChroot);
                lstrncpy(pChroot, "/", sizeof(achTemp) - strlen(achTemp));
            }

            if (strcmp(pChroot, "/") != 0)
            {
                * (pChroot + --len) = 0;
                MainServerConfigObj.setChroot(pChroot);
                ServerProcessConfig::getInstance().setChroot(
                    (AutoStr2 *)MainServerConfigObj.getpsChroot());
                char achTemp[512];
                lstrncpy(achTemp, MainServerConfigObj.getServerRoot() +
                        MainServerConfigObj.getChrootlen(), sizeof(achTemp));
                setServerRoot(achTemp);
            }
        }
    }
    else
        LS_NOTICE(ConfigCtx::getCurConfigCtx(), "chroot is disabled.");

    return 0;
}


#define QUIC_ENABLED_BY_DEFAULT 1


void HttpServerImpl::initQuicEngine(const char *pShmDir,
                                const struct lsquic_engine_settings *settings,
                                const char *quicLogLevel)
{
    if (getQuicEngine() == NULL)
    {
        QuicEngine *pEngine = new QuicEngine();
        if (pEngine->init(MultiplexerFactory::getMultiplexer(), pShmDir,
                            settings, quicLogLevel) != LS_FAIL)
            addQuicEngine(pEngine);
        else
            delete pEngine;
    }
}


int HttpServerImpl::initQuic(const XmlNode *pNode)
{
    int enableQuic;
    const char *pShmDir;
    const char *pVersions;
    const char *pLogLevel;
    struct lsquic_engine_settings settings;
    char err_buf[100];

    ConfigCtx currentCtx("server", "quic");

#define GET_VAL(node, name, min, max, def) \
    ConfigCtx::getCurConfigCtx()->getLongValue(node, name, min, max, def)

    //Server tunning level enable quic
    enableQuic = GET_VAL(pNode, "quicEnable", 0, 1, QUIC_ENABLED_BY_DEFAULT);
    if (!enableQuic)
        return 0;

    lsquic_global_init(LSQUIC_GLOBAL_SERVER);
    s_lsquic_inited = 1;

    assert(pNode);
    pShmDir = pNode->getChildValue("quicShmDir");

    lsquic_engine_init_settings(&settings, LSENG_SERVER);

    int connTimeout = HttpServerConfig::getInstance().getConnTimeout() + 30;
    if (connTimeout > 600)
        settings.es_noprogress_timeout = 0;
    else if (connTimeout > (int)settings.es_noprogress_timeout)
        settings.es_noprogress_timeout = connTimeout;

    settings.es_versions = (1 << LSQVER_I002) | (1 << LSQVER_I001)
                            | (1 << LSQVER_ID29);

    pVersions = pNode->getChildValue("quicVersions");
    if (pVersions)
    {
        int ver = 0;
        enum lsquic_version quic_version;
        StrParse strparse(pVersions, pVersions + strlen(pVersions), ", ");
        const char *p;
        while (!strparse.isEnd())
        {
            p = strparse.trim_parse();
            if (!p)
                break;
            if (p != strparse.getStrEnd())
            {
                quic_version = lsquic_str2ver(p, strparse.getStrEnd() - p);
                if ((enum lsquic_version) -1 != quic_version &&
                                                quic_version < N_LSQVER)
                    ver |= 1 << quic_version;
            }
        }
        if (ver != 0)
            settings.es_versions = ver;
    }

    settings.es_cfcw     = GET_VAL(pNode, "quicCfcw", 64 * 1024,
                                512 * 1024 * 1024,  3 * 1024 * 512);
    settings.es_max_cfcw = GET_VAL(pNode, "quicMaxCfcw", 64 *1024,
                                512 * 1024 * 1024, 0);
    settings.es_sfcw     = GET_VAL(pNode, "quicSfcw",
                                64 * 1024, 128 * 1024 * 1024,  1 * 1024 * 1024);
    settings.es_max_sfcw = GET_VAL(pNode, "quicMaxSfcw", 64 * 1024,
                                128 * 1024 * 1024, 0);
    settings.es_max_streams_in
                         = GET_VAL(pNode, "quicMaxStreams",
                                10, 1000, 500);
    settings.es_init_max_streams_bidi
                         = GET_VAL(pNode, "quicInitMaxIncomingStreamsBidi",
                                10, 1000, 500);
    settings.es_idle_conn_to
                         = GET_VAL(pNode, "quicIdleTimeout", 10, 30, 30)
                                                  * 1000000 /* Microseconds */;
    settings.es_handshake_to
                     = GET_VAL(pNode, "quicHandshakeTimeout", 1, 15, 10)
                                              * 1000000 /* Microseconds */;

    settings.es_ping_period = 21;

    settings.es_support_push = GET_VAL(pNode, "quicPush", 0, 1, 1);
    int cc_value = GET_VAL(pNode, "quicCongestionCtrl", LSQUIC_CC_FIRST,
                           LSQUIC_CC_LAST, LSQUIC_DF_CC_ALGO);
    if (cc_value == 3)
        cc_value = LSQUIC_DF_CC_ALGO;

    settings.es_cc_algo = (enum lsquic_cc)cc_value;

    settings.es_qpack_experiment = GET_VAL(pNode, "quicQPACKExperiment", 0,
        LONG_MAX /* No limit for future compatibility */, LSQUIC_DF_QPACK_EXPERIMENT);

    /* Settings dealing with the Delayed ACKS extension: */
    settings.es_delayed_acks = GET_VAL(pNode, "quicDelayedAcks", 0, 1,
                                                        LSQUIC_DF_DELAYED_ACKS);
    settings.es_ptpc_periodicity = GET_VAL(pNode, "quicPtpcPeriodicity", 0,
                                        LONG_MAX, LSQUIC_DF_PTPC_PERIODICITY);
    settings.es_ptpc_dyn_target = GET_VAL(pNode, "quicPtpcDynTarget", 0, 1,
                                        LSQUIC_DF_PTPC_DYN_TARGET);
    settings.es_ptpc_max_packtol = GET_VAL(pNode, "quicPtpcMaxPacktol", 0, LONG_MAX,
                                        LSQUIC_DF_PTPC_MAX_PACKTOL);
    settings.es_qpack_dec_max_blocked = 0;

    const struct {
        const char  *name;
        float       *setting;
    } *fs, float_settings[] = {
        { "quicPtpcTarget",     &settings.es_ptpc_target,      },
        { "quicPtpcPropGain",   &settings.es_ptpc_prop_gain,   },
        { "quicPtpcIntGain",    &settings.es_ptpc_int_gain,    },
        { "quicPtpcErrThresh",  &settings.es_ptpc_err_thresh,  },
        { "quicPtpcErrDivisor", &settings.es_ptpc_err_divisor, },
    };
    for (fs = float_settings; fs < float_settings + sizeof(float_settings)
                                            / sizeof(float_settings[0]); ++fs)
    {
        const char *val_str = pNode->getChildValue(fs->name);
        if (val_str)
        {
            const float val = atof(val_str);
            if (!isnan(val))
                *fs->setting = val;
        }
    }

    settings.es_proc_time_thresh = 100000;
    settings.es_pace_packets = 1;

    settings.es_dplpmtud = GET_VAL(pNode, "quicEnableDPLPMTUD", 0, 1, 1);
    /* 28: 20 bytes for IPv4 header and 8 for UDP header.
     * The default is 0 to let lsquic pick.
     */
    settings.es_base_plpmtu = GET_VAL(pNode, "quicBasePLPMTU", 0, USHRT_MAX - 28, 0);
    settings.es_max_plpmtu = GET_VAL(pNode, "quicMaxPLPMTU", 0, USHRT_MAX - 28, 0);
    settings.es_mtu_probe_timer = GET_VAL(pNode, "quicMTUProbeTimer", 0, UINT_MAX, 0);

    pLogLevel = pNode->getChildValue("quicLogLevel");
    if (!pLogLevel || strlen(pLogLevel) < 4)
        pLogLevel = "warn";

    if (0 == lsquic_engine_check_settings(&settings, LSENG_SERVER,
                                          err_buf, sizeof(err_buf)))
        initQuicEngine(pShmDir, &settings, pLogLevel);
    else
    {
        LS_NOTICE("[QUIC] %s, using defaults", err_buf);
        initQuicEngine(pShmDir, NULL, pLogLevel);
    }

    return 0;

#undef GET_VAL
}


void HttpServerImpl::detectAllIps()
{
    char buf[8192];
    if (detectIP(AF_INET, buf, &buf[8191], 1) == 0)
        m_sIpv4.setStr(buf);
    if (detectIP(AF_INET6, buf, &buf[8191], 1) == 0)
        m_sIpv6.setStr(buf);
}


int HttpServerImpl::configServer(int reconfig, XmlNode *pRoot)
{
    int ret;

    if (!reconfig)
    {
        SystemInfo::maxOpenFile(4096);
        configMultiplexer(pRoot->getChild("tuning"));
        m_oldListeners.recvListeners();
        StdErrLogger::getInstance().initLogger(
            MultiplexerFactory::getMultiplexer());
        if (configChroot(pRoot))
            return LS_FAIL;

        int pri = getpriority(PRIO_PROCESS, 0);
        setpriority(PRIO_PROCESS, 0,
                    ServerProcessConfig::getInstance().getPriority());
        int new_pri = getpriority(PRIO_PROCESS, 0);
        LS_INFO(ConfigCtx::getCurConfigCtx(), "old priority: %d, new priority: %d",
                pri, new_pri);
    }

    detectAllIps();

    ret = configServerBasic2(pRoot, pRoot->getChildValue("swappingDir"));

    if (ret)
        return ret;

    ret = loadAdminConfig(pRoot);
    if (ret)
        return ret;

    configTuning(pRoot);

    // mod_acme must get the account key's thumbprint; a config test only reads.
    UseAcme::syncThumbprint(pRoot,
                            !MainServerConfig::getInstance().getConfTestMode());
    //Must load modules before parse and set scriptHandlers
    configModules(pRoot);


    if (!MainServerConfig::getInstance().getConfTestMode())
    {
        if (!MainServerConfig::getInstance().getDisableWebAdmin())
        {
            if (startAdminListener(pRoot, ADMIN_CONFIG_NODE))
                return LS_FAIL;
        }

        //All other server listeners
        startListeners(pRoot);
    }

    int maxconns = ConnLimitCtrl::getInstance().getMaxConns();
    unsigned long long maxfds = SystemInfo::maxOpenFile(maxconns * 5);
    LS_NOTICE(ConfigCtx::getCurConfigCtx(),
              "The maximum number of file descriptor limit is set to %llu.",
              maxfds);

    if ((unsigned long long) maxconns + 100 > maxfds)
    {
        LS_WARN(ConfigCtx::getCurConfigCtx(),
                "Current per process file descriptor limit: %llu is too low comparing to "
                "you currnet 'Max connections' setting: %d, consider to increase "
                "your system wide file descriptor limit by following the instruction "
                "in our HOWTO #1.", maxfds, maxconns);
    }
    if (initGroups())
        return LS_FAIL;

    if (!MainServerConfig::getInstance().getDisableWebAdmin())
    {
        ret = configAdminConsole(pRoot->getChild(ADMIN_CONFIG_NODE));
        if (ret)
        {
            LS_ERROR(ConfigCtx::getCurConfigCtx(),
                     "Failed to setup the WEB administration interface!");
            return ret;
        }
    }

    {
        ConfigCtx currentCtx("server", "epsr");
        ExtAppRegistry::configExtApps(pRoot, NULL);
    }

    {
        ConfigCtx currentCtx("server", "rails");
        AppConfig::s_rubyAppConfig.loadAppDefault(pRoot->getChild("railsDefaults"));
    }

    {
        ConfigCtx currentCtx("server", "python");
        AppConfig::s_wsgiAppConfig.loadAppDefault(pRoot->getChild("wsgiDefaults"));
    }

    {
        ConfigCtx currentCtx("server", "nodejs");
        AppConfig::s_nodeAppConfig.loadAppDefault(pRoot->getChild("nodeDefaults"));
    }

    const XmlNode *p0 = pRoot->getChild("scriptHandler");
    if (p0 != NULL)
    {
        const XmlNodeList *pList = p0->getChildren("add");

        if (pList && pList->size() > 0)
            HttpMime::configScriptHandler(pList, NULL, NULL);
    }

    HttpServerConfig::getInstance().setEarlyHints(
        ConfigCtx::getCurConfigCtx()->getLongValue(pRoot, "enableEarlyHints", 0, 2, 1));

    int val = ConfigCtx::getCurConfigCtx()->getLongValue(pRoot, "enableIpGeo", -1, 1, -1);
    configIpToGeo(pRoot);
    configIpToLoc(pRoot);
    if (val == -1)
        val = ClientCache::getIp2Geo() != NULL;
    HttpServer::getInstance().getServerContext().setGeoIP(val);

    const char *pVal = pRoot->getChildValue("suspendedVhosts");
    if (pVal)
    {
        MainServerConfig::getInstance().getSuspendedVhosts().split(pVal,
                pVal + strlen(pVal), ",");
        MainServerConfig::getInstance().getSuspendedVhosts().sort();
    }


    HttpServer::getInstance().initAccessLog(pRoot, 1);
    ServerProcessConfig &procConf = ServerProcessConfig::getInstance();
    if (!MainServerConfig::getInstance().getConfTestMode())
    {
        if (HttpLog::getAccessLogFileName())
            recreateLinkedLog(HttpLog::getAccessLogFileName());
        chownLogFile(HttpLog::getAccessLogFileName(),
                     procConf.getWrkUid(), procConf.getGid());
    }

    configVHosts(pRoot);
    configZconfSvrConf(pRoot);
    configListenerVHostMap(pRoot, NULL);
    if (!MainServerConfig::getInstance().getConfTestMode())
    {
        configVHTemplates(pRoot);
    }

    ZConfManager::getInstance().prepareServerUp();
    return ret;
}


int HttpServerImpl::changeUserChroot()
{
    if (getuid() != 0)
        return 0;
    const char *pChroot = MainServerConfig::getInstance().getChroot();
    const char *pUser = MainServerConfig::getInstance().getUser();

#if defined(__FreeBSD__ ) || defined(__NetBSD__) || defined(__OpenBSD__) \
    || defined(macintosh) || defined(__APPLE__) || defined(__APPLE_CC__)
    enableCoreDump();
#endif
    LS_DBG_L(ConfigCtx::getCurConfigCtx(),
             "try to give up super user privilege!");
    char achBuf[256];
    ServerProcessConfig &procConf = ServerProcessConfig::getInstance();

    if (Daemonize::changeUserChroot(pUser, procConf.getWrkUid(),
                                    pChroot, achBuf, 256))
    {
        LS_ERROR(ConfigCtx::getCurConfigCtx(), "%s", achBuf);
        return LS_FAIL;
    }
    else
    {
        if (procConf.getWrkUid() != procConf.getUid())
            LS_NOTICE(ConfigCtx::getCurConfigCtx(),
                      "Successfully change current user to workerUser "
                      "(uid %d)", (int)procConf.getWrkUid());
        else
            LS_NOTICE(ConfigCtx::getCurConfigCtx(),
                      "Successfully change current user to %s", pUser);
#if defined(linux) || defined(__linux) || defined(__linux__) || defined(__gnu_linux__)
        enableCoreDump();
#endif

        if (pChroot)
        {
            LS_NOTICE(ConfigCtx::getCurConfigCtx(),
                      "Successfully change root directory to %s", pChroot);
        }
    }

    return 0;
}


void HttpServerImpl::enableCoreDump()
{
#if defined(__FreeBSD__ ) || defined(__NetBSD__) || defined(__OpenBSD__) \
    || defined(macintosh) || defined(__APPLE__) || defined(__APPLE_CC__)
    int  mib[2];
    size_t len;

    len = 2;
    int ienableCoreDump = MainServerConfig::getInstance().getEnableCoreDump();
    if (sysctlnametomib("kern.sugid_coredump", mib, &len) == 0)
    {
        len = sizeof(ienableCoreDump);

        if (sysctl(mib, 2, NULL, 0, &ienableCoreDump, len) == -1)
            LS_WARN(ConfigCtx::getCurConfigCtx(),
                    "sysctl: Failed to set 'kern.sugid_coredump', "
                    "core dump may not be available!");
        else
        {
            int dumpable;
            MainServerConfig::getInstance().setEnableCoreDump(ienableCoreDump);

            if (sysctl(mib, 2, &dumpable, &len, NULL, 0) != -1)
            {
                LS_WARN(ConfigCtx::getCurConfigCtx(), "Core dump is %s.",
                        (dumpable) ? "enabled" : "disabled");
            }
        }
    }


#endif

#if defined(linux) || defined(__linux) || defined(__linux__) || defined(__gnu_linux__)

    if (prctl(PR_SET_DUMPABLE,
              MainServerConfig::getInstance().getEnableCoreDump()) == -1)
        LS_WARN(ConfigCtx::getCurConfigCtx(), "prctl: Failed to set dumpable, "
                "core dump may not be available!");

    {
        int dumpable = prctl(PR_GET_DUMPABLE);

        if (dumpable == -1)
            LS_WARN(ConfigCtx::getCurConfigCtx(), "prctl: get dumpable failed ");
        else
            LS_NOTICE(ConfigCtx::getCurConfigCtx(), "Core dump is %s.",
                      (dumpable) ? "enabled" : "disabled");
    }
#endif
}


/* COMMENT: Not support reconfigVHost NOW.
void HttpServerImpl::reconfigVHost( char *pVHostName, XmlNode* pRoot )
{
    HttpVHost *pNew;

    if ( !reconfigVHost( pVHostName, pNew, pRoot ) )
        if ( updateVHost( pVHostName, pNew ) )
            if ( pNew )
                delete pNew;

    configListenerVHostMap( pRoot, pVHostName );
}

int HttpServerImpl::reconfigVHost( const char *pVHostName, HttpVHost * &pVHost, XmlNode* pRoot )
{
    pVHost = NULL;

    XmlNode *pNode = pRoot->getChild( "virtualHostList" );

    if ( !pNode )
        pNode = pRoot;

    const XmlNodeList *pList = pNode->getChildren( "virtualHost" );

    if ( pList )
    {
        XmlNodeList::const_iterator iter;

        for( iter = pList->begin(); iter != pList->end(); ++iter )
        {
            XmlNode *pVhostNode = *iter;
            ConfigCtx::getCurConfigCtx()->clearVhRoot();
            const char *pName = pVhostNode->getChildValue( "name" );

            if ( ( pName ) && ( strcmp( pName, pVHostName ) == 0 ) )
            {
                pVHost = HttpVHost::configVHost( pVhostNode );
                break;
            }
        }
    }

    return 0;

}
*/


void HttpServerImpl::setServerRoot(const char *pRoot)
{
    MainServerConfig::getInstance().setServerRoot(pRoot);
}


static void setupSUExec()
{
    SUExec::initSUExec();
}


int HttpServerImpl::initServer(XmlNode *pRoot, int &iReleaseXmlTree,
                               int reconfig)
{
    int ret;
    iReleaseXmlTree = 0;

    if (ConfigCtx::getCurConfigCtx())
    {
        ConfigCtx *pCurConfigCtx = new ConfigCtx();
        LS_NOTICE(pCurConfigCtx, "initServer.... ");
    }

    if (!reconfig)
    {
        HttpVHost *pVHost = new HttpVHost("LswsDefault");
        pVHost->setDocRoot("/Does not exist path/");
        HttpServerConfig::getInstance().setGlobalVHost(pVHost);
        setupSUExec();
    }

    //ret = configServerBasics( reconfig );
//     ret = configServerBasics(reconfig, pRoot);
//
//     if (ret)
//         return ret;

    beginConfig();
    //ret = configServer( reconfig );
    ret = configServer(reconfig, pRoot);
    endConfig(ret);
    iReleaseXmlTree = 1;

    //releaseConfigXmlTree();
    return ret;
}

int HttpServerImpl::initLscpd()
{
    int ret = 0;
#ifdef IS_LSCPD

#define LSCPD_PROXY_APP_NAME    "gunicorn"
#define LSCPD_FILEMANAGER_PROXY_APP_NAME    "filemanager"
#define LSCPD_VHOST_NAME        "cyberpanel"
#define LSCPD_PROXY_ADDRESS     "127.0.0.1:5003"
#define LSCPD_FILEMANAGER_PROXY_ADDRESS     "localhost:80"
#define LSCPD_LISTENER_ADDRESS  "*:8090"

    MainServerConfig  &mainServerConfig =  MainServerConfig::getInstance();
    char achBuf[256], achBuf1[256];
    char *p = achBuf;
    lstrncpy(p, mainServerConfig.getServerRoot(), sizeof(achBuf));
    assert(p != NULL);
    char *pEnd = p + strlen(p);
    lstrncpy(achBuf1, achBuf, sizeof(achBuf1));

    beginConfig();
    ServerProcessConfig &procConfig = ServerProcessConfig::getInstance();
    HttpServerConfig &httpServerConfig = HttpServerConfig::getInstance();

#if defined(LS_AIO_USE_KQ)
        AioOutputStream::setAiokoLoaded();
#endif

    //similar as configServerBasics
    HttpServer::getInstance().initAllLog(mainServerConfig.getServerRoot());
    mainServerConfig.setServerName("lscp");

    const char *pUser = OPENLSWS_USER;
    const char *pGroup = OPENLSWS_GROUP;
    mainServerConfig.setGroup(pGroup);
    mainServerConfig.setUser(pUser);

    gid_t gid = procConfig.getGid();
    struct passwd *pw = Daemonize::configUserGroup(pUser, pGroup, gid);
    procConfig.setGid(gid);
    if (!pw)
    {
        LS_ERROR(ConfigCtx::getCurConfigCtx(), "Invalid User Name(%s) "
                 "or Group Name(%s)!", pUser, pGroup);
        return -1;
    }

    procConfig.setUid(pw->pw_uid);
    m_pri_gid = pw->pw_gid;

    if (getuid() == 0)
    {
        chownLogFile(HttpLog::getErrorLogFileName(),
                     procConfig.getWrkUid(), procConfig.getGid());
        chownLogFile(HttpLog::getAccessLogFileName(),
                     procConfig.getWrkUid(), procConfig.getGid());
    }

    mainServerConfig.setAdminEmails("root@localhost");
    mainServerConfig.setDisableWebAdmin(1);
    procConfig.setPriority(0);

    httpServerConfig.setChildren(1);
    mainServerConfig.setDisableLogRotateAtStartup(0);
    HttpStats::set503AutoFix(1);
    httpServerConfig.setEnableH2c(0);
    httpServerConfig.setRestartTimeOut(300);

    //this value can only be set once when server start.
    if (mainServerConfig.getCrashGuard() == 2)
        mainServerConfig.setCrashGuard(1);

    m_sRTReportFile = sStatDir;
    m_sRTReportFile.append("/.rtreport", 10);

    setupSUExec();
    //
    SystemInfo::maxOpenFile(4096);
    m_dispatcher.init("best");
    m_oldListeners.recvListeners();

    //configServerBasic2
    VMemBuf::setMaxAnonMapSize(20 * 1024 * 1024);
    setSwapDir(DEFAULT_TMP_DIR "/swap");

    ls_snprintf(achBuf, 256, "%s/tmp/ocspcache/",
                mainServerConfig.getServerRoot());
    SslOcspStapling::setCachePath(achBuf);

    HttpRespHeaders::hideServerSignature(0);
    HttpServer::getInstance().getServerContext().setGeoIP(0);
    HttpServer::getInstance().getServerContext().setIpToLoc(0);
    httpServerConfig.setUseProxyHeader(0);
    denyAccessFiles(NULL, ".ht*", 0);

    ls_snprintf(achBuf, 256, "%s/conf/mime.properties",
                mainServerConfig.getServerRoot());
    HttpMime::getMime()->loadMime(achBuf);
    if (HttpMime::getMime()->getDefault() == 0)
        HttpMime::getMime()->initDefault();

    m_serverContext.setConfigBit(BIT_ENABLE_EXPIRES, 1);
    m_serverContext.getExpires().enable(1);
    m_serverContext.getExpires().parse("image/*=A604800, text/css=A604800, application/x-javascript=A604800");
    m_serverContext.setConfigBit(BIT_EXPIRES_DEFAULT, 1);

    //configSecurity
    DeniedDir *pDeniedDir = httpServerConfig.getDeniedDir();
    pDeniedDir->clear();
    pDeniedDir->addDir("/");
    pDeniedDir->addDir("/etc/*");
    pDeniedDir->addDir("/dev/*");
    ls_snprintf(achBuf, 256, "%s/conf/*",
                mainServerConfig.getServerRoot());
    pDeniedDir->addDir(achBuf);


    httpServerConfig.setFollowSymLink(1);
    httpServerConfig.checkDeniedSymLink(0);
    httpServerConfig.setRequiredBits(000);
    httpServerConfig.setForbiddenBits(041111);
    httpServerConfig.setScriptForbiddenBits(000);
    httpServerConfig.setDirForbiddenBits(0000);

    NtwkIOLink::enableThrottle(1);
    ClientCache::initClientCache(1000);
    ClientCache::getClientCache()->resetThrottleLimit();
    ClientInfo::setPerClientSoftLimit(10000);
    ClientInfo::setPerClientHardLimit(10000);
    ClientInfo::setOverLimitGracePeriod(15);
    ClientInfo::setBanPeriod(300);

    RLimits limits;
    limits.setDataLimit(460 * 1024 * 1024, 470 * 1024 * 1024);
    limits.setProcLimit(400, 450);
    ExtAppRegistry::setRLimits(&limits);
    ExtAppRegistry::getRLimits()->setCPULimit(10, 50);

    procConfig.setUidMin(11);
    procConfig.setGidMin(10);
    procConfig.setForceGid(0);

    char achMIME[] = "application/x-httpd-cgi";
    HttpMime::getMime()->addMimeHandler("", achMIME,
                                        HandlerFactory::getInstance(HandlerType::HT_CGI, NULL), NULL,
                                        TmpLogId::getLogId());

    m_serverContext.setModuleConfig(ModuleManager::getInstance().getGlobalModuleConfig(), 0);
    m_serverContext.initExternalSessionHooks();


    httpServerConfig.setConnTimeOut(300);
    httpServerConfig.setKeepAliveTimeout(5);
    httpServerConfig.setSmartKeepAlive(0);
    httpServerConfig.setFollowSymLink(1);
    httpServerConfig.setMaxKeepAliveRequests(1000);
    httpServerConfig.setMaxDynRespLen(30 * 1024 * 1024); //30MB

    ThrottleLimits *pLimit = ThrottleControl::getDefault();
    pLimit->setDynReqLimit(INT_MAX);
    pLimit->setStaticReqLimit(INT_MAX);
    pLimit->setInputLimit(INT_MAX);
    pLimit->setOutputLimit(INT_MAX);

    ConnLimitCtrl::getInstance().setMaxConns(2000);
    ConnLimitCtrl::getInstance().setMaxSSLConns(1000);
    m_accessCtrl.addSubNetControl("ALL", 1);
    AccessControl::setAccessCtrl(&m_accessCtrl);

    //proxy
    ExtWorker *pProxy = ExtAppRegistry::addApp(EA_PROXY, LSCPD_PROXY_APP_NAME);
    pProxy->setURL(LSCPD_PROXY_ADDRESS);
    pProxy->getConfigPointer()->setMaxConns(100);
    pProxy->getConfigPointer()->setKeepAliveTimeout(60);
    pProxy->getConfigPointer()->setTimeout(60);
    pProxy->getConfigPointer()->setRetryTimeout(0);
    pProxy->getConfigPointer()->setBuffering(0);

    //proxy filemanager

    ExtWorker *fileProxy = ExtAppRegistry::addApp(EA_PROXY, LSCPD_FILEMANAGER_PROXY_APP_NAME);
    fileProxy->setURL(LSCPD_FILEMANAGER_PROXY_ADDRESS);
    fileProxy->getConfigPointer()->setMaxConns(100);
    fileProxy->getConfigPointer()->setKeepAliveTimeout(60);
    fileProxy->getConfigPointer()->setTimeout(60);
    fileProxy->getConfigPointer()->setRetryTimeout(0);
    fileProxy->getConfigPointer()->setBuffering(0);

    //php
    LocalWorker *pPhp = (LocalWorker *)ExtAppRegistry::addApp(EA_LSAPI, "php");
    assert(pPhp);
    pPhp->setURL("UDS://tmp/lscpd/lsphp.sock");
    lstrncpy(pEnd, "/fcgi-bin/lsphp", sizeof(achBuf) - (pEnd - achBuf));
    pPhp->getConfig().setAppPath(achBuf);
    pPhp->getConfig().setMaxConns(50);
    pPhp->getConfig().setTimeout(60);
    pPhp->getConfig().setRetryTimeout(0);
    pPhp->getConfig().setBuffering(0);
    limits.setDataLimit(2047 * 1024 * 1024, 2047 * 1024 * 1024);
    limits.setProcLimit(400, 500);
    pPhp->getConfig().setRLimits(&limits);


    pPhp->getConfig().addEnv("PHP_LSAPI_MAX_REQUESTS=500");
    pPhp->getConfig().addEnv("PHP_LSAPI_CHILDREN=20");

    //listener
    lstrncat(achBuf1, "/key.pem", achBuf1);
    lstrncpy(pEnd, "/cert.pem", sizeof(achBuf) - (pEnd - achBuf));
    HttpListener *pListener = addListener("DefaultSSL", LSCPD_LISTENER_ADDRESS);
    if (!pListener)
    {
        LS_ERROR("Failed to addListener <DefaultSSL> to port <%s>.",
                 LSCPD_LISTENER_ADDRESS);
        return LS_FAIL;
    }

    SslContextConfig config;
    config.m_sName = "DefaultSSL";
    config.m_sKeyFile[0] = achBuf1;
    config.m_sCertFile[0] = achBuf;
    config.m_sCiphers = "ALL:!ADH:!EXPORT56:RC4+RSA:+HIGH:+MEDIUM:+SSLv2:+EXP";
    config.m_iProtocol = 28;
    config.m_iEnableECDHE = 1;
    config.m_iEnableDHE = 1;
    config.m_iEnableTicket = -1;
    pListener->getVHostMap()->setSslContext(SslContext::config(NULL, &config));

    //vhost
    HttpVHost *pVHost = new HttpVHost(LSCPD_VHOST_NAME);
    if (pVHost == NULL)
    {
        LS_ERROR("Failed to create VHost <%s>.", LSCPD_VHOST_NAME);
        return LS_FAIL;
    }

    pVHost->getRootContext().setParent(
        &HttpServer::getInstance().getServerContext());
    pVHost->getRootContext().inherit(&HttpServer::getInstance().getServerContext());
    pVHost->contextInherit();

    lstrncpy(pEnd, "/" LSCPD_VHOST_NAME "/", sizeof(achBuf) - (pEnd - achBuf));
    pVHost->setVhRoot(achBuf);
    lstrncpy(pEnd, "/" LSCPD_VHOST_NAME "/logs/error.log",
            sizeof(achBuf) - (pEnd - achBuf));
    pVHost->setErrorLogFile(achBuf);
    pVHost->setErrorLogRollingSize( 10 * 1024 * 1024, 30, 0);
    pVHost->setLogLevel( "DEBUG" );

    lstrncpy(pEnd, "/" LSCPD_VHOST_NAME "/access.log",
            sizeof(achBuf) - (pEnd - achBuf));
    pVHost->setAccessLogFile(achBuf, 1 );
    pVHost->getLogger()->getAppender()->setRollingSize(30 * 1024 * 1024);
    pVHost->getLogger()->getAppender()->setKeepDays(30);
    pVHost->getLogger()->getAppender()->setCompress(0);
    pVHost->setUidMode(0);
    pVHost->followSymLink(1);
    pVHost->enableScript(1);
    pVHost->restrained(1);
    pVHost->enableGzip(1);
    HttpContext *pContext = pVHost->addContext("/", HandlerType::HT_NULL,
                                               pVHost->getVhRoot()->c_str(),
                                               NULL, true);
    pContext->addDirIndexes("index.php, index.html, index.htm, default.html");

    //update mime
    char achMIMEHtml[] = "text/html";
    HttpMime::getMime()->updateMIME(achMIMEHtml,
                                    HttpMime::setCompressible, (void *)1, NULL);
    StaticFileCacheData::setUpdateStaticGzipFile(1, 6, 300, 1024 * 1024);

    //add scripthandler
    HttpMime *pMime = pVHost->getMIME();
    HttpMime::getMime()->addMimeHandler("php", NULL, pPhp, NULL, "");

    //Vhost config
    pVHost->setDocRoot(pVHost->getVhRoot()->c_str());
    pVHost->getRootContext().setAutoIndex(1);

    pVHost->getRootContext().enableScript(1);
    pVHost->getRootContext().setCustomErrUrls("404", "/error404.html");
    pVHost->getRootContext().getExpires().enable(1);
    pVHost->getRootContext().setConfigBit(BIT_ENABLE_EXPIRES, 1);

    pVHost->getRootContext().enableRewrite(1);
    pVHost->setRewriteLogLevel(0);

    char *pRules = "RewriteRule ^/preview/([^/]*)/(.*) http://" LSCPD_FILEMANAGER_PROXY_APP_NAME "/$2 [P,E=Proxy-Host:$1]\r\n"
                   "RewriteRule ^/filemanager/([^/]*)/php/fileManager.php http://" LSCPD_FILEMANAGER_PROXY_APP_NAME "/.filemanager/php/fileManager.php [P,E=Proxy-Host:$1]\r\n"
                   "RewriteRule ^/filemanager/([^/]*)/php/caller.php http://" LSCPD_FILEMANAGER_PROXY_APP_NAME "/.filemanager/php/caller.php [P,E=Proxy-Host:$1]\r\n"
                   "RewriteCond %{ORG_REQ_URI} !/static\r\n"
                   "RewriteCond %{ORG_REQ_URI} !/rainloop\r\n"
                   "RewriteCond %{ORG_REQ_URI} !/phpmyadmin\r\n"
                   "RewriteCond %{ORG_REQ_URI} !/noVNC\r\n"
                   "RewriteRule ^/(.*)$ http://" LSCPD_PROXY_APP_NAME "/$1 [P]\r\n";

    pVHost->getRootContext().configRewriteRule(pVHost->getRewriteMaps(), pRules, "");

    if (addVHost(pVHost) == 0)
    {
    }
    if (mapListenerToVHost(pListener, "*", LSCPD_VHOST_NAME) == 0)
    {
    }

    CgidWorker * pWorker = (CgidWorker *)ExtAppRegistry::addApp(
                            EA_CGID, LSCGID_NAME );

    char cgidSocket[LS_UDS_MAX_LEN + 5];
    if (buildExtappSocket(cgidSocket, sizeof(cgidSocket), "cgid.sock") == -1)
        return LS_FAIL;
    pWorker->getConfig().setSocket(cgidSocket);
    pWorker->start(mainServerConfig.getServerRoot(), NULL,
                   getuid(), getgid(), getpriority(PRIO_PROCESS, 0));
    endConfig(0);
#endif
    return ret;
}


#ifdef RUN_TEST


int HttpServerImpl::initSampleServer()
{
    beginConfig();
    HttpListener *pListener;
    HttpServerConfig &serverConfig = HttpServerConfig::getInstance();
    char achBuf[256], achBuf1[256];
    char *p = achBuf;
    lstrncpy(p, MainServerConfig::getInstance().getServerRoot(), sizeof(achBuf));
    assert(p != NULL);
    char *pEnd = p + strlen(p);
    lstrncpy(achBuf1, achBuf, sizeof(achBuf1));

    m_dispatcher.init("poll");

    serverConfig.setConnTimeOut(3000000);
    serverConfig.setKeepAliveTimeout(15);
    serverConfig.setSmartKeepAlive(0);
    serverConfig.setFollowSymLink(1);
    serverConfig.setMaxKeepAliveRequests(10000);

    ThrottleLimits *pLimit = ThrottleControl::getDefault();
    pLimit->setDynReqLimit(INT_MAX);
    pLimit->setStaticReqLimit(INT_MAX);
    pLimit->setInputLimit(INT_MAX);
    pLimit->setOutputLimit(INT_MAX);

    serverConfig.setDebugLevel(0);
    ClientInfo::setPerClientSoftLimit(1000);
    serverConfig.setGzipCompress(6);
    serverConfig.setDynGzipCompress(1);
    serverConfig.setMaxURLLen(8192);
    serverConfig.setMaxHeaderBufLen(16380);
    serverConfig.setMaxDynRespLen(2047 * 1024 * 1024); //2047M

    ConnLimitCtrl::getInstance().setMaxConns(1000);
    ConnLimitCtrl::getInstance().setMaxSSLConns(1);
    //enableScript( 1 );
    setSwapDir(DEFAULT_TMP_DIR "1/swap");

    m_accessCtrl.addSubNetControl("192.168.2.0", "255.255.255.0", false);
    AccessControl::setAccessCtrl(&m_accessCtrl);
    //strcpy( pEnd, "/logs/error.log" );
    //setErrorLogFile( achBuf );
    lstrncpy(pEnd, "/logs/access.log", sizeof(achBuf) - (pEnd - achBuf));
    HttpLog::setAccessLogFile(achBuf, 0);
    lstrncpy(pEnd, "/logs/stderr.log", sizeof(achBuf) - (pEnd - achBuf));
    StdErrLogger::getInstance().setLogFileName(achBuf);
    HttpLog::setLogPattern("%d [%p] %m");
    HttpLog::setLogLevel("DEBUG");
    lstrncat(achBuf1, "/cert/server.crt", sizeof(achBuf1));
    lstrncpy(pEnd, "/cert/server.pem", sizeof(achBuf) - (pEnd - achBuf));



    if (addListener("*:3080") == 0)
    {
    }
    SslContextConfig config;
    config.m_sName = "*:1443";
    config.m_sKeyFile[0] = achBuf1;
    config.m_sCertFile[0] = achBuf;
    config.m_sCiphers = "ALL:!ADH:!EXPORT56:RC4+RSA:+HIGH:+MEDIUM:+SSLv2:+EXP";
    config.m_iProtocol = 13;
    config.m_iEnableECDHE = 1;
    config.m_iEnableDHE = 1;
    config.m_iEnableTicket = -1;
    pListener = addListener( "*:1443" );
    pListener->getVHostMap()->setSslContext(SslContext::config(NULL, &config));



    HttpVHost *pVHost = new HttpVHost("vhost1");
    HttpVHost *pVHost2 = new HttpVHost("vhost2");
    assert(pVHost != NULL);
    pVHost->getRootContext().setParent(
        &HttpServer::getInstance().getServerContext());
    pVHost2->getRootContext().setParent(
        &HttpServer::getInstance().getServerContext());
    lstrncpy(pEnd, "/logs/vhost1.log", sizeof(achBuf) - (pEnd - achBuf));
    pVHost->setErrorLogFile(achBuf);
    pVHost->setErrorLogRollingSize(8192, 10, 0);
    pVHost->setLogLevel("DEBUG");
    //strcpy( pEnd, "/logs/vhost1_access.log" );
    //pVHost->setAccessLogFile( achBuf );

    pVHost->enableAccessCtrl();
    pVHost->getAccessCtrl()->addSubNetControl("192.168.1.0", "255.255.255.0",
            false);

    pVHost->getRootContext().addDirIndexes(
        "index.htm, index.php, index.html, default.html");
    pVHost->setMaxKAReqs(100);

    pLimit = pVHost->getThrottleLimits();
    pLimit->setDynReqLimit(2);
    pLimit->setStaticReqLimit(20);

    //load Http mime types
    lstrncpy(pEnd, "/conf/mime.properties", sizeof(achBuf) - (pEnd - achBuf));
    if (HttpMime::getMime()->loadMime(achBuf) == 0)
    {
    }
    char achMIMEHtml[] = "text/html";
    HttpMime::getMime()->updateMIME(achMIMEHtml,
                                    HttpMime::setCompressible, (void *)1, NULL);
    StaticFileCacheData::setUpdateStaticGzipFile(1, 6, 300, 1024 * 1024);

    //protected context
    lstrncpy(pEnd, "/wwwroot/protected/", sizeof(achBuf) - (pEnd - achBuf));
    HttpContext *pContext = pVHost->addContext("/protected/",
                            HandlerType::HT_NULL, achBuf, NULL, true);



    lstrncpy(pEnd, "/htpasswd", sizeof(achBuf) - (pEnd - achBuf));
    lstrncpy(&achBuf1[pEnd - achBuf], "/htgroup",
            sizeof(achBuf1) - (pEnd - achBuf));
    UserDir *pDir
        = pVHost->getFileUserDir("RistrictedArea", achBuf, achBuf1);

    HTAuth *pAccess = new HTAuth();
    pContext->setAuthRequired("user test");
    pAccess->setUserDir(pDir);
    pAccess->setName(pDir->getName());
    pContext->setHTAuth(pAccess);

    AccessControl *pControl = new AccessControl();
    pControl->addSubNetControl("192.168.0.0", "255.255.255.0", false);
    pControl->addIPControl("192.168.0.10", true);
    pContext->setAccessControl(pControl);

    //FileMatch Context
    pContext = new HttpContext();
    if (pContext)
    {
        pContext->setFilesMatch(".ht*", 0);
        pContext->addAccessRule("*", 0);
        m_serverContext.addFilesMatchContext(pContext);
    }

    lstrncpy(pEnd, "/wwwroot/", sizeof(achBuf) - (pEnd - achBuf));
    pContext =  pVHost->addContext("/", HandlerType::HT_NULL, achBuf, NULL,
                                   true);

    lstrncpy(pEnd, "/wwwroot/phpinfo.php$3?username=$1",
            sizeof(achBuf) - (pEnd - achBuf));
    HttpContext *pMatchContext = new HttpContext();
    pVHost->setContext(pMatchContext, "exp: ^/~(([a-z])[a-z0-9]+)(.*)",
                       HandlerType::HT_NULL, achBuf, NULL, true);
    pContext->addMatchContext(pMatchContext);

    pMatchContext = new HttpContext();
    pVHost->setContext(pMatchContext, "exp: ^/!(.*)", HandlerType::HT_REDIRECT,
                       "/phpinfo.php/path/info?username=$1", NULL, true);
    pMatchContext->redirectCode(SC_302);
    pContext->addMatchContext(pMatchContext);

    pContext = pVHost->addContext("/redirauth/",
                                  HandlerType::HT_REDIRECT, "/private/", NULL , false);

    pContext = pVHost->addContext("/redirect/",
                                  HandlerType::HT_REDIRECT, "/test", NULL, false);

    pContext = pVHost->addContext("/redirabs/", HandlerType::HT_REDIRECT,
                                  "http:/index.html", NULL, false);
    pContext->redirectCode(SC_301);

    pContext = pVHost->addContext("/redircgi/", HandlerType::HT_REDIRECT,
                                  "/cgi-bin/", NULL, false);

    pContext = pVHost->addContext("/denied/", HandlerType::HT_NULL,
                                  "denied/", NULL, false);


    //CGI context
    lstrncpy(pEnd, "/cgi-bin/", sizeof(achBuf) - (pEnd - achBuf));
    pContext = pVHost->addContext("/cgi-bin/", HandlerType::HT_CGI,
                                  achBuf, "lscgid", true);

    //servlet engines
    JWorker *pSE = (JWorker *)ExtAppRegistry::addApp(EA_JENGINE, "tomcat1");
    assert(pSE);
    pSE->setURL("localhost:8009");
    pSE->getConfig().setMaxConns(10);

//    m_builder.importWebApp( pVHost, "/examples/",
//        "/opt/tomcat/webapps/examples/", "tomcat1", true );


    ExtWorker *pProxy = ExtAppRegistry::addApp(EA_PROXY, "proxy1");
    assert(pProxy);
    pProxy->setURL("192.168.0.10:5080");
    pProxy->getConfigPointer()->setMaxConns(10);

    //Fast cgi application
    lstrncpy(pEnd, "/fcgi-bin/lt-echo-cpp", sizeof(achBuf) - (pEnd - achBuf));
    //strcpy( pEnd, "/fcgi-bin/echo" );
    //FcgiApp * pFcgiApp = addFcgiApp( "localhost:5558" );
    FcgiApp *pFcgiApp = (FcgiApp *)ExtAppRegistry::addApp(
                            EA_FCGI, "localhost:5558");
    assert(pFcgiApp != NULL);
    pFcgiApp->setURL("UDS://tmp/echo");
    pFcgiApp->getConfig().setAppPath(achBuf);
    pFcgiApp->getConfig().setBackLog(20);
    pFcgiApp->getConfig().setInstances(3);
    pFcgiApp->getConfig().setMaxConns(3);


    lstrncpy(pEnd, "/fcgi-bin/logger.pl", sizeof(achBuf) - (pEnd - achBuf));
    pFcgiApp = (FcgiApp *)ExtAppRegistry::addApp(
                   EA_LOGGER, "logger");
    assert(pFcgiApp);
    //pFcgiApp.setURL( "localhost:5556" );
    pFcgiApp->setURL("UDS://tmp/logger.sock");
    pFcgiApp->getConfig().setAppPath(achBuf);
    pFcgiApp->getConfig().setBackLog(20);
    pFcgiApp->getConfig().setMaxConns(10);
    pFcgiApp->getConfig().setInstances(10);
    pVHost->setAccessLogFile("logger", 1);
    pVHost->getAccessLog()->setLogHeaders(LOG_REFERER | LOG_USERAGENT);
    pFcgiApp->getConfig().setVHost(pVHost);

    lstrncpy(pEnd, "/fcgi-bin/php", sizeof(achBuf) - (pEnd - achBuf));
    pFcgiApp = (FcgiApp *)ExtAppRegistry::addApp(
                   EA_FCGI, "php-fcgi");
    assert(pFcgiApp);
    //pFcgiApp.setURL( "localhost:5556" );
    pFcgiApp->setURL("UDS://tmp/php.sock");
    pFcgiApp->getConfig().setAppPath(achBuf);
    pFcgiApp->getConfig().setBackLog(20);
    pFcgiApp->getConfig().setMaxConns(20);
    pFcgiApp->getConfig().addEnv("FCGI_WEB_SERVER_ADDRS=127.0.0.1");
    pFcgiApp->getConfig().addEnv("PHP_FCGI_CHILDREN=2");
    pFcgiApp->getConfig().addEnv("PHP_FCGI_MAX_REQUESTS=1000");

    //echo Fast CGI context
    pContext = pVHost->addContext("/fcgi-bin/echo", HandlerType::HT_FASTCGI,
                                  NULL, "localhost:5558", false);
    //setContext( pContext, "/", HandlerType::HT_FASTCGI, NULL, "localhost:5558", false );


    pContext = pVHost->addContext("/fcgi-bin/php", HandlerType::HT_FASTCGI,
                                  NULL, "localhost:5556", false);

    pContext = pVHost->addContext("/proxy/", HandlerType::HT_PROXY,
                                  NULL, "proxy1", false);
    //pContext->allowOverride( 0 );
    //pContext->setConfigBit( BIT_ALLOW_OVERRIDE, 1 );

//    ScriptHandlerMap& map = pVHost->getScriptHandlerMap();
    pVHost->getRootContext().initMIME();
    HttpMime *pMime = pVHost->getMIME();
    HttpMime::getMime()->addMimeHandler("php", NULL, pFcgiApp, NULL, "");
    //pMime->addMimeHandler( "cgi", NULL, HandlerType::HT_CGI, NULL, NULL, "" );
    pMime->addMimeHandler("jsp", NULL, pSE, NULL, "");
    pVHost->enableScript(1);

    pContext = new HttpContext();
    if (pContext)
    {
        char achType[] = "application/x-httpd-php";
        pContext->setFilesMatch("phpinfo", 0);
        pContext->setForceType(achType, "");
        m_serverContext.addFilesMatchContext(pContext);
    }

    //pVHost->setCustomErrUrls( 404, "/baderror404.html" );
    //pVHost->setCustomErrUrls( 403, "/cgi-bin/error403" );

//    CgidWorker * pWorker = (CgidWorker *)ExtAppRegistry::addApp(
//                        EA_CGID, LSCGID_NAME );
//    CgidWorker::start("/home/gwang/lsws/", NULL, getuid(), getgid(),
//                        getpriority(PRIO_PROCESS, 0));

    lstrncpy(pEnd, "/wwwroot/", sizeof(achBuf) - (pEnd - achBuf));
    //printf( "WWW root = %s\n", achBuf );
    pVHost->setDocRoot(achBuf);
    ConfigCtx::getCurConfigCtx()->setDocRoot(achBuf);
    if (addVHost(pVHost) == 0)
    {
    }
    if (addVHost(pVHost2) == 0)
    {
    }
    if (mapListenerToVHost("*:3080", "*", "vhost1") == 0)
    {
    }
    if (mapListenerToVHost("*:3080", "test.com", "vhost2"))
    {
    }
    if (mapListenerToVHost("*:1443", "*", "vhost1") == 0)
    {
    }
    pVHost->getRootContext().inherit(NULL);
    pVHost->contextInherit();
    endConfig(0);

    lstrncpy(pEnd, "/conf/httpd.conf", sizeof(achBuf) - (pEnd - achBuf));
    return 0;
}


int HttpServer::test_main(const char *pArgv0)
{
    char achServerRoot[1024];
    printf("sizeof( HttpSession ) = %d, \n"
           "sizeof( HttpReq ) = %d, \n"
           "sizeof( HttpResp ) = %d, \n"
           "sizeof( NtwkIOLink ) = %d, \n"
           "sizeof( HttpVHost ) = %d, \n"
           "sizeof( LogTracker ) = %d, \n",
           (int)sizeof(HttpSession),
           (int)sizeof(HttpReq),
           (int)sizeof(HttpResp),
           (int)sizeof(NtwkIOLink),
           (int)sizeof(HttpVHost),
           (int)sizeof(LogSession));
    HttpFetch fetch;
    if (*pArgv0 != '/')
    {
        getcwd(achServerRoot, sizeof(achServerRoot) - 1);
        lstrncat(achServerRoot,"/", sizeof(achServerRoot));
    }
    else
        achServerRoot[0] = 0;
    lstrncat(achServerRoot, pArgv0, sizeof(achServerRoot));
    const char *pEnd = strrchr(achServerRoot, '/');
    if (pEnd)
    {
        --pEnd;
        while (pEnd > achServerRoot && *pEnd != '/')
            --pEnd;
        --pEnd;
        while (pEnd > achServerRoot && *pEnd != '/')
            --pEnd;
        ++pEnd;

        lstrncpy(&achServerRoot[pEnd - achServerRoot], "test/serverroot",
                 sizeof(achServerRoot) - (pEnd - achServerRoot));
    }
    MainServerConfig::getInstance().setServerRoot(achServerRoot);

//    if ( fetch.startReq( "http://www.litespeedtech.com/index.html", 0, "lst_index.html" ) == 0 )
//        fetch.process();

    HttpServerConfig::getInstance().setGzipCompress(1);
    HttpdTest::runTest();
    SystemInfo::maxOpenFile(2048);
    m_impl->initSampleServer();
    /*
    int pid = fork();
    if ( pid == 0 )
    {
        char achCmd[4096];
        lstrncpy( achCmd, MainServerConfig::getInstance().getServerRoot(), sizeof(achCmd) );
        lstrncat( achCmd, "/wwwroot/systemTest", sizeof(achCmd) );
        sleep( 5 );
        printf( "run systemTest..." );
        system( achCmd );
        printf( "finished systemTest" );
        exit( 0 );
    }
    */
    start();
    releaseAll();
    return 0;
}
#endif


/////////////////////////////////////////////////////////////////
//      Interface function
/////////////////////////////////////////////////////////////////

HttpServer::HttpServer()
{
    m_impl = new HttpServerImpl(this);
}


HttpServer::~HttpServer()
{
//    if ( m_impl )
//        delete m_impl;
}


int HttpServer::removeListener(const char *pName)
{
    return m_impl->removeListener(pName);
}


HttpListener *HttpServer::getListener(const char *pName) const
{
    return m_impl->getListener(pName);
}


int HttpServer::addVHost(HttpVHost *pVHost)
{
    return m_impl->addVHost(pVHost);
}


int HttpServer::removeVHost(const char *pName)
{
    return m_impl->removeVHost(pName);
}


HttpVHost *HttpServer::getVHost(const char *pName) const
{
    return m_impl->getVHost(pName);
}


void HttpServer::checkSuspendedVHostList(HttpVHost *pVHost)
{
    if (MainServerConfig::getInstance().getSuspendedVhosts().bfind(
            pVHost->getName()))
    {
        pVHost->enable(0);
        LS_DBG_L("VHost %s disabled.", pVHost->getName());
    }
}


int HttpServer::mapListenerToVHost(const char *pListener,
                                   const char *pKey,
                                   const char *pVHost)
{
    return m_impl->mapListenerToVHost(pListener, pKey, pVHost);
}

int HttpServer::mapListenerToVHost(const char *pListenerName,
                                   HttpVHost    *pVHost,
                                   const char *pDomains)
{
    HttpListener *pListener = getListener(pListenerName);
    return m_impl->mapListenerToVHost(pListener, pVHost, pDomains);
}

int HttpServer::mapListenerToVHost(HttpListener *pListener,
                                   HttpVHost    *pVHost, const char *pDomains)
{
    return m_impl->mapListenerToVHost(pListener, pVHost, pDomains);
}


int HttpServer::removeVHostFromListener(const char *pListener,
                                        const char *pVHost)
{
    return m_impl->removeVHostFromListener(pListener, pVHost);
}


int HttpServer::start()
{
    return m_impl->start();
}


int HttpServer::shutdown()
{
    return m_impl->shutdown();
}


AccessControl *HttpServer::getAccessCtrl() const
{
    return &(m_impl->m_accessCtrl);
}


int HttpServer::getVHostCounts() const
{
    return m_impl->m_vhosts.size();
}


HttpVHost *HttpServer::getVHost(int index) const
{
    return m_impl->m_vhosts.get(index);
}


void HttpServer::beginConfig()
{
    m_impl->beginConfig();
}


void HttpServer::endConfig(int error)
{
    m_impl->endConfig(error);
}


void HttpServer::onTimer()
{
    m_impl->onTimer();
}


const AutoStr2 *HttpServer::getErrDocUrl(int statusCode) const
{
    return m_impl->m_serverContext.getErrDocUrl(statusCode);
}


void HttpServer::releaseAll()
{
    if (m_impl)
    {
        m_impl->releaseAll();
        delete m_impl;
        m_impl = NULL;
    }
}


void HttpServer::setLogLevel(const char *pLevel)
{
    HttpLog::setLogLevel(pLevel);
}


int HttpServer::setErrorLogFile(const char *pFileName)
{
    return HttpLog::setErrorLogFile(pFileName);
}


int HttpServer::setAccessLogFile(const char *pFileName, int pipe)
{
    return HttpLog::setAccessLogFile(pFileName, pipe);
}


void HttpServer::setErrorLogRollingSize(off_t size, int keep_days, int compress)
{
    HttpLog::getErrorLogger()->getAppender()->setRollingSize(size);
    HttpLog::getErrorLogger()->getAppender()->setKeepDays(keep_days);
    if (compress != -1)
        HttpLog::getErrorLogger()->getAppender()->setCompress(compress);
}


AccessLog *HttpServer::getAccessLog() const
{
    return HttpLog::getAccessLog();
}

void HttpServer::startServing()
{
    pid_t pid = getpid();
    LsShmPool::setPid(pid);
    QuicEngine::setpid(pid);

    reinitMultiplexer();

//     ExtAppRegistry::markDaemonAppsRemote();
//     EvtcbQue::getInstance().initNotifier();

}


void HttpServer::enableAioLogging()
{
#if defined(LS_AIO_USE_AIO)
    int i, count = getVHostCounts();
#if defined(LS_AIO_USE_KQ)
    if (AioOutputStream::aiokoIsLoaded())
    {
#endif
#if defined(LS_AIO_USE_SIGNAL)
        AioReq::setSigNo(SigEventDispatcher::getInstance()
                            .registerRtsig(SIG_EVT_HANDLER, NULL, 0));
#endif
        HttpLogSource::setAioServerAccessLog(m_iAioAccessLog);
        HttpLogSource::setAioServerErrorLog(m_iAioErrorLog);
        if (m_iAioAccessLog == 1)
        {
            getAccessLog()->getAppender()->setAsync(1);
            LS_DBG_L("Enabling AIO for Server Access Logging!");
        }
        if (m_iAioErrorLog == 1)
        {
            HttpLog::getErrorLogger()->setAsync(1);
            LS_DBG_L("Enabling AIO for Server Error Logging!");
        }

        for (i = 0; i < count; ++i)
            getVHost(i)->enableAioLogging();
        return;
#if defined(LS_AIO_USE_KQ)
    }
#endif
#endif // defined(LS_AIO_USE_AIO)
    LS_NOTICE("AIO is not supported on this machine!");
}


const StringList *HttpServer::getIndexFileList() const
{
    return m_impl->m_serverContext.getIndexFileList();
}


void HttpServer::setSwapDir(const char *pDir)
{
    m_impl->setSwapDir(pDir);
}


const char *HttpServer::getSwapDir()
{
    return m_impl->getSwapDir();
}


int HttpServer::setupSwap()
{
    return m_impl->setupSwap();
}


void HttpServer::onVHostTimer()
{
    m_impl->m_vhosts.onTimer();
}


int HttpServer::enableVHost(const char *pVHostName, int enable)
{
    return m_impl->enableVHost(pVHostName, enable);
}


int HttpServer::isServerOk()
{
    return m_impl->isServerOk();
}


void HttpServer::offsetChroot()
{
    return m_impl->offsetChroot();
}


void HttpServer::setProcNo(int proc)
{
    HttpServerConfig::getInstance().setProcNo(proc);
    m_impl->setRTReportName(proc);
}


void HttpServer::setBlackBoard(char *pBuf)
{   m_impl->setBlackBoard(pBuf);      }


void HttpServer::generateStatusReport()
{   m_impl->generateStatusReport();     }


void HttpServer::generateJsonStatusReport()
{   m_impl->generateStatusJsonReport();     }


int HttpServer::updateVHost(const char *pName, HttpVHost *pVHost)
{
    return m_impl->updateVHost(pName, pVHost);
}

void HttpServer::adjustListeners(int iNumChildren)
{
    return m_impl->adjustListeners(iNumChildren);
}

void HttpServer::passListeners()
{
    m_impl->m_listeners.passListeners();
}


void HttpServer::stopListeners()
{
    LS_INFO("Stop all listeners.");
    m_impl->m_listeners.stopAll();
    HttpServerConfig::getInstance().setMaxKeepAliveRequests(0);
}


void HttpServer::recoverListeners()
{
    m_impl->m_oldListeners.recvListeners();
}

int  HttpServer::restartMark(int cmd)
{
    return m_impl->restartMark(cmd);
}


int HttpServer::initMultiplexer(const char *pType)
{
    return m_impl->m_dispatcher.init(pType);
}


int HttpServer::reinitMultiplexer()
{
    return m_impl->reinitMultiplexer();
}


int HttpServer::initAdns()
{
    return m_impl->initAdns();
}


int HttpServer::initAioSendFile()
{
    return m_impl->initAioSendFile();
}


int HttpServer::initLscpd()
{
    return m_impl->initLscpd();
}

int HttpServer::authAdminReq(char *pAuth)
{
    return m_impl->authAdminReq(pAuth);
}


HttpContext &HttpServer::getServerContext()
{
    return m_impl->m_serverContext;
}


int HttpServer::configServerBasics(int reconfig, const XmlNode *pRoot)
{
    return m_impl->configServerBasics(reconfig, pRoot);
}


int HttpServer::configServer(int reconfig, XmlNode *pRoot)
{
    return m_impl->configServer(reconfig, pRoot);
}


int HttpServer::changeUserChroot()
{
    return m_impl->changeUserChroot();
}


//COMMENT: Not support reconfigVHost NOW.
// void HttpServer::reconfigVHost( char *pVHostName, XmlNode* pRoot )
// {
//     return m_impl->reconfigVHost( pVHostName, pRoot );
// }

void HttpServer::setServerRoot(const char *pRoot)
{
    return m_impl->setServerRoot(pRoot);
}


int HttpServer::initServer(XmlNode *pRoot, int &iReleaseXmlTree,
                           int reconfig)
{
    return m_impl->initServer(pRoot, iReleaseXmlTree, reconfig);
}


void HttpServer::addQuicEngine(QuicEngine *pEngine)
{
    return m_impl->addQuicEngine(pEngine);
}

QuicEngine *HttpServer::getQuicEngine() const
{   return m_impl->getQuicEngine();     }
