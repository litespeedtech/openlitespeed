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
#ifndef CONFIGCTX_H
#define CONFIGCTX_H

#include <lsdef.h>
#include <log4cxx/tmplogid.h>
#include <stdarg.h>

typedef struct ssl_ctx_st SSL_CTX;

//class HttpContext;
class HttpVHost;
class XmlNode;
class HttpHandler;
class AccessControl;
class SslContext;
class SslContextConfig;
class AutoBuf;
class UseAcme;

#define MAX_PATH_LEN                4096
extern long long getLongValue(const char *pValue, int base = 10);
class ConfigCtx : public TmpLogId
{
public:

    explicit ConfigCtx(const char *pAppendId1 = NULL,
                       const char *pAppendId2 = NULL)
        : m_pParent(s_pCurConfigCtx)
    {
        s_pCurConfigCtx = this;
        if (pAppendId1)
        {
            appendLogId(":");
            appendLogId(pAppendId1);
        }
        if (pAppendId2)
        {
            appendLogId(":");
            appendLogId(pAppendId2);
        }
    }
    ~ConfigCtx()
    {
        s_pCurConfigCtx = m_pParent;
    }

    void logErrorPath(const char *pstr1,  const char *pstr2);
    void logErrorInvalTag(const char *pstr1,  const char *pstr2);
    void logErrorMissingTag(const char *pstr1);
    const char *getTag(const XmlNode *pNode, const char *pName,
                       int bKeyName = 0, int errorIfNotExist = 1);
    long long getLongValue(const XmlNode *pNode, const char *pTag,
                           long long min, long long max, long long def, int base = 10);
    int getRootPath(const char *&pRoot, const char *&pFile);
    int expandVariable(const char *pValue, char *pBuf, int bufLen,
                       int allVariable = 0);
    int getAbsolute(char *dest, const char *path, int pathOnly);
    int getAbsoluteFile(char *dest, const char *file);
    int getAbsolutePath(char *dest, const char *path);
    int getLogFilePath(char *pBuf, const XmlNode *pNode);
    int getValidFile(char *dest, const char *file, const char *desc);
    int getValidPath(char *dest, const char *path, const char *desc);
    int getValidChrootPath(const char *path, const char *desc);
    char *getExpandedTag(const XmlNode *pNode,
                         const char *pName, char *pBuf, int bufLen, int bKeyName = 0);
    int expandDomainNames(const char *pDomainNames,
                          char *achDomains, int len, char dilemma = ',');
    int checkAccess(char *pReal);
    int checkPath(char *pPath, const char *desc, int follow);
    int convertToRegex(const char   *pOrg, char *pDestBuf, int bufLen);
    XmlNode *parseFile(const char *configFilePath, const char *rootTag);
    int configSecurity(AccessControl *pCtrl, const XmlNode *pNode);
    static const AutoStr2 *getVhName()               {   return &s_vhName;          }
    static const AutoStr2 *getVhDomain()             {   return &s_vhDomain;         }
    static const AutoStr2 *getVhAliases()            {   return &s_vhAliases;        }
    static void setVhName(const char *pVhName)             { s_vhName.setStr(pVhName);  }
    static void setVhDomain(const char *pvhDomain)         { s_vhDomain.setStr(pvhDomain);  }
    static void setVhAliases(const char *pvhAliases)       { s_vhAliases.setStr(pvhAliases);  }
    static const char *getVhRoot()         {   return s_aVhRoot;     }
    static void setVhRoot(const char *pVhRoot)
    { memcpy(s_aVhRoot, pVhRoot, strlen(pVhRoot) + 1); }
    static void clearVhRoot()               {   s_aVhRoot[0] = 0;     }
    static ConfigCtx   *getCurConfigCtx()   {   return s_pCurConfigCtx; }
    //static void setCurConfigCtx( ConfigCtx* pConfigCtx ) { s_pCurConfigCtx = pConfigCtx; }
    static void clearDocRoot()              {   s_aDocRoot[0] = 0;    }
    static void setDocRoot(const char *pDocRoot)
    { memcpy(s_aDocRoot, pDocRoot, strlen(pDocRoot) + 1); }
    static const char *getDocRoot()         {   return s_aDocRoot;    }

    // Called once the process runs inside the server chroot; getAbsolute()
    // then stops adding the chroot prefix.
    static void setInChroot(int inChroot)   {   s_iInChroot = inChroot;   }
    static int isInChroot()                 {   return s_iInChroot;   }
    // pPath as seen from inside the server chroot: without the chroot
    // prefix if it has one.
    static const char *skipChroot(const char *pPath);


    SslContext *newSSLContext(const XmlNode *pNode, const char *pName,
                              SslContext *pOldContext, HttpVHost *vhost);
    SslContext *justSSLContext(const XmlNode *pNode, const char *pName, 
                               SslContext *pOldContext, UseAcme *useAcme,
                               bool logAcme = true);
    void configCRL(const XmlNode *pNode, SslContext *pSSL);
    int initOcspCachePath(const char *pBase);
    int configStapling(const XmlNode *pNode, SslContextConfig *pConf);

    static int getPrivateKeyPem(SSL_CTX *pCtx, AutoBuf *pBuf);
    static int getCertPem(SSL_CTX *pCtx, AutoBuf *pBuf);
    static int getCertChainPem(SSL_CTX *pCtx, AutoBuf *pBuf);

private:
    ConfigCtx      *m_pParent;
    static AutoStr2        s_vhName;
    static AutoStr2        s_vhDomain;
    static AutoStr2        s_vhAliases;
    static char            s_aVhRoot[MAX_PATH_LEN];
    static ConfigCtx      *s_pCurConfigCtx;
    static char            s_aDocRoot[MAX_PATH_LEN];
    static int             s_iInChroot;

    LS_NO_COPY_ASSIGN(ConfigCtx);
};

#endif // CONFIGCTX_H
