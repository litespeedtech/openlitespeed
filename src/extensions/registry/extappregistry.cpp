/*****************************************************************************
*    Open LiteSpeed is an open source HTTP server.                           *
*    Copyright (C) 2013 - 2025  LiteSpeed Technologies, Inc.                 *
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
#include "extappregistry.h"

#include <config.h>

#include <http/handlerfactory.h>
#include <http/handlertype.h>
#include <http/serverprocessconfig.h>
#include <http/httpvhost.h>
#include <log4cxx/logger.h>
#include <main/configctx.h>
#include <main/mainserverconfig.h>
#include <socket/gsockaddr.h>
#include <util/autobuf.h>
#include <util/daemonize.h>
#include <util/hashstringmap.h>
#include <util/rlimits.h>
#include <util/staticobj.h>
#include <util/stringlist.h>
#include <util/stringtool.h>
#include <util/xmlnode.h>

#include <extensions/extworker.h>
#include <extensions/loadbalancer.h>
#include <extensions/localworkerconfig.h>
#include <extensions/pidlist.h>
#include <extensions/cgi/cgidworker.h>
#include <extensions/fcgi/fcgiapp.h>
#include <extensions/jk/jworker.h>
#include <extensions/lsapi/lsapiworker.h>
#include <extensions/proxy/proxyconfig.h>
#include <extensions/proxy/proxyworker.h>
#include <lsdef.h>
#include <extensions/scgi/scgiapp.h>
#include <extensions/uwsgi/uwsgiapp.h>
#include <pwd.h>
#include <unistd.h>
#include "../pidlist.h"


static ExtWorker *newWorker(int type, const char *pName);
static StaticObj< ExtAppSubRegistry > s_registry[EA_NUM_APP];
static StaticObj< PidList > s_pidList;
static PidSimpleList *s_pSimpleList = NULL;

RLimits *ExtAppRegistry::s_pRLimits = NULL;
AppUriHashT *ExtAppRegistry::s_pAppUriHashT = NULL;
char s_lsphpRestartFlagFile[MAX_PATH_LEN] = {0};

class ExtAppMap : public HashStringMap< ExtWorker * >
{
public:
    ExtAppMap()
    {}
    ~ExtAppMap()
    {   removeAll();    }
    void removeAll();
    LS_NO_COPY_ASSIGN(ExtAppMap);
};


void ExtAppMap::removeAll()
{
    release_objects();
}


ExtAppSubRegistry::ExtAppSubRegistry()
    : m_pRegistry(new ExtAppMap())
    , m_pOldWorkers(new ExtAppMap())
{
}


ExtAppSubRegistry::~ExtAppSubRegistry()
{
    if (m_pRegistry)
        delete m_pRegistry;
    if (m_pOldWorkers)
        delete m_pOldWorkers;
    s_toBeStoped.release_objects();
}


ExtWorker *ExtAppSubRegistry::addWorker(int type, const char *pName)
{
    if (pName == NULL)
        return NULL;
    ExtAppMap::iterator iter = m_pRegistry->find(pName);
    if (iter != m_pRegistry->end())
    {
        LS_ERROR("Fail to addWorker(\"%s\") which is already added.", pName);
        return iter.second();
    }
    else
    {
        ExtWorker *pApp = NULL;
        iter = m_pOldWorkers->find(pName);
        if (iter != m_pOldWorkers->end())
        {
            pApp = iter.second();
            m_pOldWorkers->remove(pApp->getName());
        }
        else
            pApp = newWorker(type, pName);
        if (pApp)
            m_pRegistry->insert(pApp->getName(), pApp);
        return pApp;
    }
}


ExtWorker *ExtAppSubRegistry::getWorker(const char *pName)
{
    if ((pName == NULL) || (strlen(pName) == 0))
        return NULL;
    ExtAppMap::iterator iter = m_pRegistry->find(pName);
    if (iter == m_pRegistry->end())
        return NULL;
//    if ( iter.second()->notStarted() )
//    {
//        if ( iter.second()->start() == -1 )
//            return NULL;
//    }
    return iter.second();

}


int ExtAppSubRegistry::stopWorker(ExtWorker *pApp)
{
    if (pApp)
        return pApp->stop();
    return 0;
}


int ExtAppSubRegistry::stopAllWorkers()
{
    ExtAppMap::iterator iter;
    for (iter = m_pRegistry->begin();
         iter != m_pRegistry->end();
         iter = m_pRegistry->next(iter))
        iter.second()->stop();
    return 0;
}


void ExtAppSubRegistry::runOnStartUp()
{
    ExtAppMap::iterator iter;
    for (iter = m_pRegistry->begin();
         iter != m_pRegistry->end();
         iter = m_pRegistry->next(iter))
        iter.second()->runOnStartUp();
}


void ExtAppSubRegistry::beginConfig()
{
    assert(m_pOldWorkers->size() == 0);
    m_pRegistry->swap(*m_pOldWorkers);

}


void ExtAppSubRegistry::endConfig()
{
    ExtAppMap::iterator iter;
    for (iter = m_pOldWorkers->begin();
         iter != m_pOldWorkers->end();
         iter = m_pRegistry->next(iter))
    {
        if (iter.second()->canStop())
            delete iter.second();
        else
            s_toBeStoped.push_back(iter.second());
    }
    m_pOldWorkers->clear();
}


void ExtAppSubRegistry::onTimer()
{
    ExtAppMap::iterator iter;
    for (iter = m_pRegistry->begin();
         iter != m_pRegistry->end();
         iter = m_pRegistry->next(iter))
        iter.second()->onTimer();

    //Every 10 seconds to check the restart file changed or not
    struct stat st;
    if(stat(s_lsphpRestartFlagFile, &st) == 0)
    {
        LocalWorker::s_tmRestartPhp = st.st_mtime;
    }


}


void ExtAppSubRegistry::clear()
{
    m_pRegistry->release_objects();
    m_pOldWorkers->release_objects();
}


static const char *s_pTypeName[] =
{
    "CGI",
    "FastCGI",
    "Proxy",
    "Servlet",
    "LSAPI",
    "Logger",
    "LB",
    "SCGI",
    "uWSGI",
};

int ExtAppSubRegistry::generateRTReport(int fd, int type)
{
    ExtAppMap::iterator iter;
    for (iter = m_pRegistry->begin();
         iter != m_pRegistry->end();
         iter = m_pRegistry->next(iter))
        iter.second()->generateRTReport(fd, s_pTypeName[ type ]);
    return 0;
}


int ExtAppSubRegistry::generateRTJsonReport(AutoBuf *buf, int type, int *did)
{
    ExtAppMap::iterator iter;
    for (iter = m_pRegistry->begin();
         iter != m_pRegistry->end();
         iter = m_pRegistry->next(iter))
        iter.second()->generateRTJsonReport(buf, s_pTypeName[ type ], did);
    return 0;
}


int ExtAppSubRegistry::generateResetAppsJson(AutoBuf *buf)
{
    int did = 0;
    ExtAppMap::iterator iter;
    for (iter = m_pRegistry->begin();
         iter != m_pRegistry->end();
         iter = m_pRegistry->next(iter))
    {
        LocalWorker *localWorker = dynamic_cast<LocalWorker *>(iter.second());
        if (localWorker)
            localWorker->generateResetAppsJson(buf, &did);
    }
    return 0;

}


int ExtAppSubRegistry::resetStats(int type)
{
    int rc = 0;
    ExtAppMap::iterator iter;
    for (iter = m_pRegistry->begin();
         iter != m_pRegistry->end();
         iter = m_pRegistry->next(iter))
        if (iter.second()->resetStats(s_pTypeName[ type ]))
            rc = -1;
    return rc;
}


static ExtWorker *newWorker(int type, const char *pName)
{
    ExtWorker *pWorker;
    switch (type)
    {
    case EA_CGID:
        pWorker = new CgidWorker(pName);
        break;
    case EA_FCGI:
        pWorker = new FcgiApp(pName);
        break;
    case EA_PROXY:
        pWorker = new ProxyWorker(pName);
        break;
    case EA_JENGINE:
        pWorker = new JWorker(pName);
        break;
    case EA_LSAPI:
        pWorker = new LsapiWorker(pName);
        break;
    case EA_LOGGER:
        pWorker = new FcgiApp(pName);
        break;
    case EA_LOADBALANCER:
        pWorker = new LoadBalancer(pName);
        break;
    case EA_SCGI:
        pWorker = new ScgiApp(pName);
        break;
    case EA_UWSGI:
        pWorker = new UwsgiApp(pName);
        break;
    default:
        return NULL;
    }
    return pWorker;
}


ExtWorker *ExtAppRegistry::addApp(int type, const char *pName, int *exist)
{
    assert(type >= 0 && type < EA_NUM_APP);

    if (exist)
    {
        //check if we already added it
        ExtWorker *pWorker = s_registry[type]()->getWorker(pName);
        *exist = (pWorker != NULL);
        if (*exist)
            return pWorker;
    }

    return s_registry[type]()->addWorker(type, pName);
}


ExtWorker *ExtAppRegistry::getApp(int type, const char *pName)
{
    assert(type >= 0 && type < EA_NUM_APP);
    return s_registry[type]()->getWorker(pName);
}


int ExtAppRegistry::stopApp(ExtWorker *pApp)
{
    if (pApp)
        return pApp->stop();
    return 0;
}


int ExtAppRegistry::stopAll()
{
    for (int i = 0; i < EA_NUM_APP; ++i)
        s_registry[i]()->stopAllWorkers();
    return 0;
}


void ExtAppRegistry::beginConfig()
{
    for (int i = 0; i < EA_NUM_APP; ++i)
        s_registry[i]()->beginConfig();
}


void ExtAppRegistry::endConfig()
{
    for (int i = 0; i < EA_NUM_APP; ++i)
        s_registry[i]()->endConfig();
}


void ExtAppRegistry::clear()
{
    for (int i = 0; i < EA_NUM_APP; ++i)
        s_registry[i]()->clear();
}


void ExtAppRegistry::onTimer()
{
    for (int i = 0; i < EA_NUM_APP; ++i)
        s_registry[i]()->onTimer();
}


void ExtAppRegistry::init()
{
    for (int i = 0; i < EA_NUM_APP; ++i)
        s_registry[i].construct();
    s_pidList.construct();
    s_pAppUriHashT = new AppUriHashT(5, GHash::hfString, GHash::cmpString);
}


void ExtAppRegistry::shutdown()
{
    s_pidList.destruct();
    s_pSimpleList = NULL;
    for (int i = 0; i < EA_NUM_APP; ++i)
    {
        s_registry[i]()->clear();
        s_registry[i].destruct();
    }
    s_pAppUriHashT->release_objects();
    delete s_pAppUriHashT;
}


void ExtAppRegistry::runOnStartUp()
{
    for (int i = 0; i < EA_NUM_APP; ++i)
    {
        if (i != EA_LOGGER)
            s_registry[i]()->runOnStartUp();
    }
}


int ExtAppRegistry::generateRTReport(int fd)
{
    for (int i = 0; i < EA_NUM_APP; ++i)
    {
        if (i != EA_LOGGER)
            s_registry[i]()->generateRTReport(fd, i);
    }
    return 0;
}

int ExtAppRegistry::generateRTJsonReport(AutoBuf *buf)
{
    int did = 0;
    for (int i = 0; i < EA_NUM_APP; ++i)
    {
        if (i != EA_LOGGER)
            s_registry[i]()->generateRTJsonReport(buf, i, &did);
    }
    if (did && buf->append("\n  ]", 4) == -1)
        return -1;

    return 0;
}

int ExtAppRegistry::generateResetAppsJson(AutoBuf *buf)
{
    return s_registry[EA_LSAPI]()->generateResetAppsJson(buf);
}

int ExtAppRegistry::resetStats()
{
    int rc = 0;
    for (int i = 0; i < EA_NUM_APP; ++i)
    {
        if (i != EA_LOGGER && s_registry[i]()->resetStats(i))
            rc = -1;
    }
    return rc;
}


// Return 1 when an old direct-child socket was moved, 0 when unchanged, or -1
// when the new socket path cannot fit. The caller decides whether it starts
// this app; externally managed sockets must keep their configured address.
static int remapLegacyTmpSocket(char *address, int size)
{
    const char *socketPath = NULL;
    if (strncasecmp(address, "uds://", 6) == 0
        || strncasecmp(address, "unix:/", 6) == 0)
        socketPath = address + 5;
    if (!socketPath)
        return 0;

    while (socketPath[0] == '/' && socketPath[1] == '/')
        ++socketPath;
    size_t tmpLen = strlen(DEFAULT_TMP_DIR);
    if (strncmp(socketPath, DEFAULT_TMP_DIR, tmpLen) != 0
        || socketPath[tmpLen] != '/' || !socketPath[tmpLen + 1]
        || strchr(socketPath + tmpLen + 1, '/') != NULL)
        return 0;

    const char *base = socketPath + tmpLen + 1;
    if (strcmp(base, ".") == 0 || strcmp(base, "..") == 0)
        return -1;
    char name[256];
    if (strlen(base) >= sizeof(name))
        return -1;
    lstrncpy(name, base, sizeof(name));

    const char *root = MainServerConfig::getInstance().getServerRoot();
    int rootLen = strlen(root);
    while (rootLen > 1 && root[rootLen - 1] == '/')
        --rootLen;
    int n = snprintf(address, size, "uds:/%.*s/extapp-sock/%s",
                     rootLen, root, name);
    return (n < 0 || n >= size || n - 5 >= LS_UDS_MAX_LEN) ? -1 : 1;
}


/**
 * This is only for php which set different user/group in vhost and server level
 * and which is defined as extApp in server level
 */
int ExtAppRegistry::configVhostOwnPhp(HttpVHost *pVHost)
{
    int iType = HandlerType::HT_LSAPI - HandlerType::HT_CGI;
    char achAddress[256];
    GSockAddr addr;
    char appName[256];
    const char *pUri;
    char buf[MAX_PATH_LEN];
    int iAutoStart = EXTAPP_AUTOSTART_OFF;
    const char *pPath = NULL;
    ExtWorker *pWorker = NULL;
    ExtWorkerConfig *pConfig = NULL;
    int len = 0;
    if (ServerProcessConfig::getInstance().getChroot() != NULL)
        len = ServerProcessConfig::getInstance().getChroot()->len();

    int count = ((HttpVHost *)pVHost)->getPhpXmlNodeSSize();
    php_xml_st *pPhpXmlNodeS;
    XmlNode *pNode;
    for (int i=0; i<count; ++i)
    {
        pPhpXmlNodeS = pVHost->getPhpXmlNodeS(i);
        pVHost->getUniAppName(pPhpXmlNodeS->app_name.c_str(), appName, 256);

        ConfigCtx currentCtx(appName);
        pNode = pPhpXmlNodeS->xml_node;
        pUri = ConfigCtx::getCurConfigCtx()->getExpandedTag(pNode, "address",
                                                            achAddress, 128);
        if (!pUri)
        {
            LS_ERROR(&currentCtx, "unable to get address for vhost");
            return -1;
        }

        iAutoStart = ConfigCtx::getCurConfigCtx()->
                     getLongValue(pNode, "autoStart", 0, 2, 1);
        if (iAutoStart)
        {
            int moved = remapLegacyTmpSocket(achAddress, sizeof(achAddress));
            if (moved == -1)
            {
                LS_ERROR(&currentCtx, "External app socket path is too long");
                return -1;
            }
            if (moved)
                LS_NOTICE(&currentCtx, "Using %s for the external app socket",
                          achAddress);
        }

        ExtAppRegistry::getUniAppUri(pUri, achAddress, 256, pVHost->getUid());
        assert(pUri == achAddress);
        if (strncasecmp(achAddress, "uds://", 6) == 0
            && strlen(achAddress) - 5 >= LS_UDS_MAX_LEN)
        {
            LS_ERROR(&currentCtx, "Vhost PHP socket path is too long");
            return -1;
        }

        /**
         * Add the VHost name to the end of the pURI to avoid conflict with others
         *
         */
        if (addr.set(pUri, NO_ANY | DO_NSLOOKUP))
        {
            LS_ERROR(&currentCtx, "failed to set socket address %s!", pUri);
            return -1;
        }

        LS_DBG(&currentCtx, "iType: %d", iType);
        pPath = pNode->getChildValue("path");

        if (iAutoStart)
        {
            if (!pPath || ConfigCtx::getCurConfigCtx()->getAbsoluteFile(buf, pPath) != 0)
                return -1;

            char *pCmd = buf;
            char *p = (char *) StringTool::strNextArg(pCmd);

            if (p)
                *p = 0;

            if (access(pCmd, X_OK) == -1)
            {
                LS_ERROR(&currentCtx, "invalid path -- %s, "
                         "it cannot be started by Web server!", buf);
                return -1;
            }

            if (p)
                *p = ' ';

            if (pCmd != buf)
                buf[len] = *buf;

            pPath = &buf[len];
        }

        int exist = 0;
        pWorker = addApp(iType, (const char *)appName, &exist);
        if (!pWorker)
        {
            LS_ERROR(&currentCtx, "failed to add external processor!");
            return -1;
        }
        if (exist)
        {
            LS_DBG(&currentCtx, "external processor %s exist, no need to addApp again!",
                   appName);
            return 0;
        }

        pConfig = pWorker->getConfigPointer();
        assert(pConfig);

        if (pWorker->setURL(pUri))
        {
            LS_ERROR(&currentCtx, "failed to set socket address to %s!",
                     appName);
            return -1;
        }

        pWorker->setRole(HandlerType::ROLE_RESPONDER);
        pWorker->getConfigPointer()->setVHost(pVHost);

        pConfig->config(pNode);

        if (!iAutoStart)
        {
            pConfig->getEnv()->add(0, 0, 0, 0);
            continue;
        }

        LocalWorker *pApp = static_cast<LocalWorker *>(pWorker);
        if (pApp)
        {
            LocalWorkerConfig &config = pApp->getConfig();
            config.setAppPath(pPath);
            config.setStartByServer(iAutoStart);
            config.setPhpHandler(1);
            config.config(pNode);
            config.setUGid(pVHost->getUid(), pVHost->getGid());
        }
    }

    return 0;
}


int ExtAppRegistry::hasUri(const char *uri)
{
    AppUriHashT::iterator it = s_pAppUriHashT->find(uri);
    if (it != s_pAppUriHashT->end())
        return 1;
    else
        return 0;
}


void ExtAppRegistry::getUniAppUri(const char *app_uri, char *dst,
                                  int dst_len, int uid, uint loop)
{
    if (dst_len <= 0)
        return;

    char *pNul;
    if (app_uri != dst)
    {
        pNul = (char *)memccpy(dst, app_uri, 0, dst_len);
        if (!pNul)
        {
            dst[dst_len - 1] = 0;
            LS_ERROR("getUniAppUri error: dst_len %d smaller than uri.",
                     dst_len);
            return;
        }
        --pNul;
    }
    else
        pNul = (char *)memchr(dst, 0, dst_len);

    if (!pNul)
    {
        dst[dst_len - 1] = 0;
        LS_ERROR("getUniAppUri error: dst_len %d smaller than uri.",
                 dst_len);
        return;
    }

    int len = pNul - dst;
    int n;
    if (loop == 0)
        n = lsnprintf(dst + len, dst_len - len, ".%d%u", uid, loop);
    else
        n = lsnprintf(dst + len, dst_len - len, ".%d.%u", uid, loop);
    if (n >= dst_len - len - 1)
    {
        dst[len] = 0;
        LS_ERROR("getUniAppUri error: dst_len %d too small for generated uri.",
                 dst_len);
    }
}


static bool isBlackListed(const char *key, const char **blacklist, int size)
{
    for (int i = 0; i < size; ++i)
        if (0 == strcmp(blacklist[i], key))
            return true;
    return false;
}


static int validateBinPath(const char *path)
{
    const char *p;
    if (!path)
        return LS_OK;
    if (strstr(path, "/../"))
        return LS_FAIL;
    p = strrchr(path, '/');
    if (!p)
        p = path;
    else
        p += 1;

    static const char *s_blocked[] =
    {   "bash", "dash", "ksh", "sh", "ncat", "nc"   };

    if (isBlackListed(p, s_blocked, sizeof(s_blocked)/sizeof(const char *)))
        return LS_FAIL;
    return LS_OK;
}


static int validateCmdParam(const char *param)
{
    const char *p = param;
    while(isspace(*p))
        ++p;
    if (!*p)
        return LS_OK;
    if (strstr(param, "/dev/tcp/") != NULL)
        return LS_FAIL;

    const char *s_blocked_cmd[] =
    {   "bash", "dash", "ksh", "sh"     };
    int s_blocked_cmd_len[] =
    {   4, 4, 3, 2  };

    for(uint i = 0; i < sizeof(s_blocked_cmd) / sizeof(const char *); ++i)
    {
        const char *begin = param;
        while((p = strstr(begin, s_blocked_cmd[i])) != NULL)
        {
            char ch = *(p - 1);
            if (isspace(ch) || (ispunct(ch) && ch != '.' && ch != '_' && ch != '-'))
            {
                char after = *(p + s_blocked_cmd_len[i]);
                if (after == '\0' || isspace(after)
                    || (ispunct(ch) && ch != '.' && ch != '_' && ch != '-'))
                    return LS_FAIL;
            }
            begin += s_blocked_cmd_len[i];
        }
    }
    return LS_OK;
}


/**
 * When it is from server level, the pVhost is NULL
 */
ExtWorker *ExtAppRegistry::configExtApp(const XmlNode *pNode, const HttpVHost *pVHost)
{
    int iType;
    int role;
    char achAddress[128];
    GSockAddr addr;
    char achName[256];
    char appNameVh[256];
    char appUriVh[256];
    const char *pName;
    const char *pType;
    const char *pUri;
    char buf[MAX_PATH_LEN];
    int iAutoStart = EXTAPP_AUTOSTART_OFF;
    const char *pPath = NULL;
    ExtWorker *pWorker = NULL;
    ExtWorkerConfig *pConfig = NULL;
    int isHttps = 0;
    int len = 0;

    if (ServerProcessConfig::getInstance().getChroot() != NULL)
        len = ServerProcessConfig::getInstance().getChroot()->len();
    if (strncasecmp(pNode->getName(), "extProcessor", 12) != 0)
        return NULL;

    pName = ConfigCtx::getCurConfigCtx()->getExpandedTag(pNode, "name",
            achName, 256, 1);
    if (pName == NULL)
        return NULL;

    pType = ConfigCtx::getCurConfigCtx()->getTag(pNode, "type");
    if (!pType)
        return NULL;

    iType = HandlerType::getHandlerType(pType, role);
    if ((iType < HandlerType::HT_FASTCGI) ||
        (iType >= HandlerType::HT_END))
    {
        LS_ERROR("Unknown external processor <type>: %s", pType);
        return NULL;
    }

    if (HandlerType::HT_LOADBALANCER == iType)
        return NULL;


    /**
     * For proxy type, will not add the uid to the name to avoid
     * can not find it later
     */
    if(pVHost && iType != HandlerType::HT_PROXY && iType != HandlerType::HT_LOGGER)
    {
        pVHost->getUniAppName(pName, appNameVh, 256);
        pName = appNameVh;
    }
    ConfigCtx currentCtx(pName);

    iType -= HandlerType::HT_CGI;


    pWorker = getApp(iType, pName);
    if (pWorker)
    {
        LS_DBG(&currentCtx, "external processor %s exist, no need to addApp again!",
                pName);
        return pWorker;
    }


    pUri = ConfigCtx::getCurConfigCtx()->getExpandedTag(pNode, "address",
            achAddress, 128);
    if ((pUri == NULL) && (iType != HandlerType::HT_LOGGER))
        return NULL;

    if (iType == EA_LOGGER)
        iAutoStart = EXTAPP_AUTOSTART_CGID;
    else if (iType == EA_FCGI || iType == EA_LSAPI)
        iAutoStart = ConfigCtx::getCurConfigCtx()->getLongValue(pNode, "autoStart",
                     0, 2, 1);

    // Older generated configurations place server-started app sockets in the
    // temporary parent, which the worker can no longer write.
    if (iAutoStart && pUri)
    {
        int moved = remapLegacyTmpSocket(achAddress, sizeof(achAddress));
        if (moved == -1)
        {
            LS_ERROR(&currentCtx, "External app socket path is too long");
            return NULL;
        }
        if (moved)
            LS_NOTICE(&currentCtx, "Using %s for the external app socket",
                      achAddress);
    }

    //Check whether proxy is a UNIX Domain Type.  If it is not, check http
    //or https.
    if (iType == EA_PROXY)
    {
        if (strncasecmp(pUri, "uds://", 6) == 0
            || strncasecmp(pUri, "unix:/", 6) == 0)
        {
            LS_DBG_L(&currentCtx, "ExtApp Proxy UNIX Domain Socket `%s'",
                                                                    pUri + 5);
            goto set_addr;
        }

        if (strncasecmp(pUri, "https://", 8) == 0)
            isHttps = 1;

        //Remove the protocol prefix
        if (strstr(pUri, "//"))
            pUri = strstr(pUri, "//") + 2;

        //Remove last '/' if exists
        int l = strlen(achAddress);
        if (achAddress[l - 1] == '/')
            achAddress[l - 1] = 0x00;

        if (strchr(pUri, ':') == NULL)
            lstrncat(achAddress, (isHttps ? ":443" : ":80"), sizeof(achAddress));

        LS_DBG_L(&currentCtx, "ExtApp Proxy isHttps %d, Uri %s.",  isHttps, pUri);
    }

  set_addr:
    if (addr.set(pUri, NO_ANY | DO_NSLOOKUP))
    {
        LS_ERROR(&currentCtx, "failed to set socket address %s!", pUri);
        return NULL;
    }

    if ((iType == EA_FCGI) || (iType == EA_LOGGER) || (iType == EA_LSAPI) || (iType == EA_SCGI) || (iType == EA_UWSGI))
    {
        if (iAutoStart && strlen(pUri) > 6 && strncasecmp(pUri, "uds://", 6) == 0)
        {
            int loop = 0;
            int uriInUse = 0;
            uint hash = 0;
            const char *pOrgUri = pUri;
            if ((uriInUse = hasUri(pUri)) != 0)
            {
                LS_INFO(&currentCtx, "socket address %s is used", pUri);
                hash = XXH32(pName, strlen(pName), 0);
                ExtAppRegistry::getUniAppUri(pOrgUri, appUriVh, 256,
                                        (pVHost ? pVHost->getUid() :
                                        ServerProcessConfig::getInstance().getUid()),
                                        hash % 10000);
                LS_INFO(&currentCtx, "will try %s instead.", appUriVh);
                pUri = appUriVh;

            }
            while (((uriInUse = hasUri(pUri)) != 0) && ++loop < 10)
            {
                LS_INFO(&currentCtx, "socket address %s is used", pUri);
                ExtAppRegistry::getUniAppUri(pOrgUri, appUriVh, 256,
                                        (pVHost ? pVHost->getUid() :
                                        ServerProcessConfig::getInstance().getUid()),
                                        loop);
                LS_INFO(&currentCtx, "will try %s instead.", appUriVh);
                pUri = appUriVh;
            }

            if (uriInUse)
            {
                LS_ERROR(&currentCtx, "socket address %s is used, give up!", pUri);
                return NULL;
            }
            else
            {
                app_uri_info *data = new app_uri_info;
                data->uri.setStr(pUri, strlen(pUri));
                AppUriHashT::iterator it = s_pAppUriHashT->insert(data->uri.c_str(),
                                                                  data);
                if (!it)
                {
                    LS_ERROR(&currentCtx, "Failed to add socket address %s!",
                             pUri);
                    return NULL;
                }
            }
        }

        pPath = pNode->getChildValue("path");

        if ((iAutoStart) && ((!pPath || !*pPath)))
        {
            currentCtx.logErrorMissingTag("path");
            return NULL;
        }

        if (iAutoStart)
        {
            const char *extUser = pNode->getChildValue("extUser");
            if (extUser)
            {
                gid_t gid;
                struct passwd *pw = Daemonize::configUserGroup(extUser, NULL, gid);
                if (pw && ServerProcessConfig::getInstance().isDedicatedWorkerUid(pw->pw_uid))
                {
                    LS_ERROR(&currentCtx, "extUser '%s' is reserved for server workers.", extUser);
                    return NULL;
                }
            }
            if (ConfigCtx::getCurConfigCtx()->getAbsoluteFile(buf, pPath) != 0)
                return NULL;

            char *pCmd = buf;
            char *p = (char *) StringTool::strNextArg(pCmd);

            if (p)
                *p = 0;

            if (validateBinPath(pCmd) == LS_FAIL)
            {
                LS_ERROR(&currentCtx, "invalid command path - '%s', "
                         "it cannot be started by Web server!",
                         pCmd);
                return NULL;
            }

            if (access(pCmd, X_OK) == -1)
            {
                LS_ERROR(&currentCtx, "invalid path - %s, "
                         "it cannot be started by Web server!", buf);
                return NULL;
            }

            if (p)
            {
                *p = ' ';
                if (validateCmdParam(p + 1) == LS_FAIL)
                {
                    LS_ERROR(&currentCtx, "invalid command parameter - '%s', "
                            "it cannot be started by Web server!", p + 1);
                    return NULL;
                }
            }

            if (pCmd != buf)
                buf[len] = *buf;

            pPath = &buf[len];
        }
    }

    pWorker = addApp(iType, pName, NULL);
    if (!pWorker)
    {
        LS_ERROR(&currentCtx, "failed to add external processor: %s!", pName);
        return NULL;
    }

    pConfig = pWorker->getConfigPointer();
    assert(pConfig);

    if (pUri)
    {
        if (iType == EA_PROXY)
            ((ProxyWorker *)pWorker)->getConfig().setSsl(isHttps);

        if (pWorker->setURL(pUri))
        {
            LS_ERROR(&currentCtx, "failed to set socket address to %s!", pName);
            return NULL;
        }
    }

    pWorker->setRole(role);

    pConfig->config(pNode);

    if (!iAutoStart)
    {
        pConfig->getEnv()->add(0, 0, 0, 0);
        return pWorker;
    }

    LocalWorker *pApp = static_cast<LocalWorker *>(pWorker);

    if (pApp)
    {
        char achName[MAX_PATH_LEN] = {0};
        LocalWorkerConfig &config = pApp->getConfig();
        config.setAppPath(pPath);
        config.setStartByServer(iAutoStart);
        config.setPhpHandler(iType == EA_LSAPI);
        config.config(pNode);
        config.configExtAppUserGroup(pNode, iType, achName, sizeof(achName));

        if (config.isDetached())
        {
            if (!pVHost)
            {
                snprintf(s_lsphpRestartFlagFile, MAX_PATH_LEN,
                         "%sadmin/tmp/.lsphp_restart.txt",
                         MainServerConfig::getInstance().getServerRoot());
                pApp->setRestartMarker(s_lsphpRestartFlagFile, 0);
            }
            else
            {
                lstrncat(achName, "/.lsphp_restart.txt", sizeof(achName));
                pApp->setRestartMarker(achName, 0);
            }
        }
    }


    /***
     * If is server level, need to save the XmlNode
     *
     */
    if (!pVHost)
    {
        app_node_st key_ptr;
        key_ptr.key.setStr(pName);
        key_ptr.xml_node = (void *)pNode;
        key_ptr.worker = (void *)pWorker;
        int ret = MainServerConfig::getInstance().insertExtAppXmlNode(&key_ptr);
        if (ret == -1)
        {
            LS_ERROR(&currentCtx, "Failed to insert extApp '%s' with Node %p due"
                      " to  too many items(> %d defined as MAX_EXT_APP_NUMBER).",
                      pName, pNode, MAX_EXT_APP_NUMBER);
        }
    }


    return pWorker;

}


int ExtAppRegistry::configLoadBalacner(const XmlNode *pNode,
                                       const HttpVHost *pVHost)
{
    if (strncasecmp(pNode->getName(), "extProcessor", 12) != 0)
        return 1;

    char achName[256];
    const char *pName = ConfigCtx::getCurConfigCtx()->getExpandedTag(pNode,
                        "name", achName, 256, 1);

    if (pName == NULL)
        return 1;

    ConfigCtx currentCtx(pName);

    const char *pType = ConfigCtx::getCurConfigCtx()->getTag(pNode, "type");

    if (!pType)
        return 1;

    int iType;
    int role;
    iType = HandlerType::getHandlerType(pType, role);

    if (HandlerType::HT_LOADBALANCER != iType)
        return 1;

    iType -= HandlerType::HT_CGI;

    LoadBalancer *pLB;

    pLB = (LoadBalancer *) addApp(iType, pName);

    if (!pLB)
    {
        LS_ERROR(&currentCtx, "failed to add load balancer!");
        return 1;
    }
    else
    {
        pLB->clearWorkerList();

        if (pVHost)
            pLB->getConfigPointer()->setVHost(pVHost);

        const char *pWorkers = pNode->getChildValue("workers");

        if (pWorkers)
        {
            StringList workerList;
            workerList.split(pWorkers, pWorkers + strlen(pWorkers), ",");
            StringList::const_iterator iter;

            for (iter = workerList.begin(); iter != workerList.end(); ++iter)
            {
                const char *pType = (*iter)->c_str();
                char *pName = (char *) strstr(pType, "::");

                if (!pName)
                {
                    LS_ERROR(&currentCtx, "invalid worker syntax [%s].", pType);
                    continue;
                }

                *pName = 0;
                pName += 2;
                iType = HandlerType::getHandlerType(pType, role);

                if ((iType == HandlerType::HT_LOADBALANCER) ||
                    (iType == HandlerType::HT_LOGGER) ||
                    (iType < HandlerType::HT_CGI))
                {
                    LS_ERROR(&currentCtx,
                             "invalid handler type [%s] for load balancer worker.",
                             pType);
                    continue;
                }

                const ExtWorker *pWorker = static_cast<const ExtWorker *>
                                           (HandlerFactory::getHandler(pType, pName));

                if (pWorker)
                {
                    if (pWorker->getConfigPointer()->getVHost() != pVHost)
                    {
                        LS_ERROR(&currentCtx, "Access to handler [%s:%s] is denied!",
                                 pType, pName);
                        continue;
                    }
                }

                if (pWorker)
                    pLB->addWorker((ExtWorker *) pWorker);
            }
        }
    }

    return 0;

}


int ExtAppRegistry::configExtApps(const XmlNode *pRoot,
                                  const HttpVHost *pVHost)
{
    const XmlNode *pNode = pRoot->getChild("extProcessorList", 1);

    XmlNodeList list;
    int c = pNode->getAllChildren(list);
    int add = 0 ;
    XmlNode *pExtAppNode;

    for (int i = 0 ; i < c ; ++ i)
    {
        pExtAppNode = list[i];
        ExtWorker *pWorker = configExtApp(pExtAppNode, pVHost);
        if (pWorker != NULL)
        {
            if (pVHost)
                pWorker->getConfigPointer()->setVHost(pVHost);
            ++add ;
        }
    }

    for (int i = 0 ; i < c ; ++ i)
    {
        pExtAppNode = list[i];

        if (configLoadBalacner(pExtAppNode, pVHost) == 0)
            ++add ;
    }

    return 0;

}


PidRegistry::PidRegistry()
{
}


PidRegistry::~PidRegistry()
{
}


void PidRegistry::add(pid_t pid, ExtWorker *pApp, long tm)
{
    s_pidList()->add(pid, tm);
    if (pApp)
        pApp->addPid(pid);

    if (s_pSimpleList)
        s_pSimpleList->add(pid, getpid(), pApp);
}


ExtWorker *PidRegistry::remove(pid_t pid)
{
    ExtWorker *pWorker = NULL;
    if (s_pSimpleList)
    {
        pWorker = s_pSimpleList->remove(pid);
        s_pidList()->remove(pid);
    }
    return pWorker;

}


void PidRegistry::setSimpleList(PidSimpleList *pList)
{
    s_pSimpleList = pList;
}


void PidRegistry::sendKillCmdToWatchdog(pid_t pid, int kill_type, long lastmod)
{
    if (MainServerConfig::getInstance().getGlobalfdCmd() == -1)
        return;
    char buf[256];
    int len = snprintf(buf, 256, "extappkill:%d:%d:%ld", pid, kill_type, lastmod);
    LS_NOTICE("sendKillCmdToWatchdog: '%.*s'.", len, buf);
    write(MainServerConfig::getInstance().getGlobalfdCmd(), buf, len);
}


int PidRegistry::markToStop(pid_t pid, int kill_type)
{
    if (kill_type == KILL_TYPE_NEVER)
    {
        if (s_pSimpleList)
            return s_pSimpleList->markToStop(pid, kill_type);
    }
    else
    {
        sendKillCmdToWatchdog(pid, kill_type, 0);
    }
    return 1;
}


void PidRegistry::addMarkToStop(pid_t pid, int kill_type, long lastmod)
{
    if (kill_type == KILL_TYPE_NEVER)
    {
        if (s_pSimpleList)
            s_pSimpleList->add(pid, kill_type, NULL);
    }
    else
    {
        sendKillCmdToWatchdog(pid, kill_type, lastmod);
    }
}
