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
#ifndef USEACME_H
#define USEACME_H

#include <util/autostr.h>
#include <util/gpointerlist.h>
#include <util/hashstringmap.h>
#include <util/stringlist.h>
#include <util/tsingleton.h>

class AcmeAlias
{
public:
    AcmeAlias()
        : m_optional(false)
        , m_explicit(false)
        , m_inCert(false)   {}
    ~AcmeAlias()    {}
    const char *getAlias()          {   return m_alias.c_str();     }
    void setAlias(const char *a)    {   m_alias = a;                }
    /* An optional alias (www.<primary>) is left out of the cert when it can't
     * be reached instead of failing the whole cert. */
    void setOptional(bool o)        {   m_optional = o;             }
    bool getOptional()              {   return m_optional;          }
    /* Listed in the settings, as opposed to added for www.<primary>. */
    void setExplicit(bool e)        {   m_explicit = e;             }
    bool getExplicit()              {   return m_explicit;          }
    /* Already a name of the issued cert (its Le_Alt). */
    void setInCert(bool c)          {   m_inCert = c;               }
    bool getInCert()                {   return m_inCert;            }
    /* The vhosts that asked a queued cert for this alias. */
    void addVhost(const char *vhost)
        {   if (!m_vhosts.find(vhost)) m_vhosts.add(vhost);         }
    StringList *getVhosts()         {   return &m_vhosts;           }
private:
    AutoStr2    m_alias;
    bool        m_optional;
    bool        m_explicit;
    bool        m_inCert;
    StringList  m_vhosts;
};

class AcmeAliasMap : public HashStringMap< AcmeAlias * >
{
public:
    AcmeAliasMap()  {}
    ~AcmeAliasMap() {   release_objects();  }
    AcmeAlias *addAlias(const char *primary, const char *alias,
                        bool optional = false, const char *vhost = NULL);
    bool releaseVhost(const char *vhost);
    void dnsOnly();
};

/* How a vhost wants its certs validated.  The strings are copies: the vhost
 * may be reconfigured while a cert is queued. */
class AcmeChallenge
{
public:
    enum { CH_DEFAULT = 0, CH_DNS = 1, CH_INVALID = 2 };
    AcmeChallenge()
        : m_type(CH_DEFAULT)    {}
    void set(int type, const char *api, const char *env)
    {
        // A dns-01 request is of no use without the provider settings.
        if (type == CH_DNS && !(api && *api && env && *env))
            type = CH_INVALID;
        m_type = type;
        if (type == CH_DNS)
        {
            m_api = api;
            m_env = env;
        }
        else
        {
            m_api.release();
            m_env.release();
        }
    }
    int getType()                   {   return m_type;              }
    const char *getApi()            {   return m_api.len() ? m_api.c_str() : NULL;  }
    const char *getEnv()            {   return m_env.len() ? m_env.c_str() : NULL;  }
    bool sameAs(AcmeChallenge *o)
    {
        if (m_type != o->m_type)
            return false;
        return m_type != CH_DNS
               || (!strcmp(m_api.c_str(), o->m_api.c_str())
                   && !strcmp(m_env.c_str(), o->m_env.c_str()));
    }
private:
    int         m_type;
    AutoStr2    m_api;
    AutoStr2    m_env;
};

class AcmeCert 
{
public:
    AcmeCert() 
        : m_renew(false)  
        , m_force(false)
        , m_wildcard(false)
        , m_vhostOk(false)
        , m_ifChanged(false)
        , m_dns(false)
        , m_saved(false)        {}
    ~AcmeCert()     {}
    void setDomainAddr(const char *domain, const char *addr)
        {   m_domain = domain; m_addr = addr;   }
    const char *getDomain()         {   return m_domain.c_str();    }
    const char *getAddr()           {   return m_addr.c_str();      }
    void setVhost(const char *v)    {   m_vhost = v;                }
    const char *getVhost()          {   return m_vhost.c_str();     }
    AcmeAliasMap *getAcmeAliasMap() {   return &m_acmeAliasMap;     }
    void setRenew(bool renew)       {   m_renew = renew;            }
    bool getRenew()                 {   return m_renew;             }
    void setForce(bool force)       {   m_force = force;            }
    bool getForce()                 {   return m_force;             }
    void setWildcard(bool wildcard) {   m_wildcard = wildcard;      }
    bool getWildcard()              {   return m_wildcard;          }
    void setVhostOk(bool ok)        {   m_vhostOk = ok;             }
    bool getVhostOk()               {   return m_vhostOk;           }
    /* The vhosts asked for dns-01 validation. */
    void setDnsChallenge(bool dns)  {   m_dns = dns;                }
    /* DNS-01 is used for an explicit request and for a wildcard. */
    bool getDns()                   {   return m_dns || m_wildcard; }
    /* A cert only a certificate setting uses: it keeps what acme.sh saved. */
    void setSaved(bool saved)       {   m_saved = saved;            }
    bool getSaved()                 {   return m_saved;             }
    /* Renew a still valid cert only if the reachable aliases changed. */
    void setIfChanged(bool c)       {   m_ifChanged = c;            }
    bool getIfChanged()             {   return m_ifChanged;         }
    // Copies: the vhost that set them may let the cert go to another.
    void setDnsApi(const char *p)
        {   if (p) m_dnsApi = p; else m_dnsApi.release();           }
    const char *getDnsApi()
        {   return m_dnsApi.len() ? m_dnsApi.c_str() : NULL;        }
    void setDnsEnv(const char *p)
        {   if (p) m_dnsEnv = p; else m_dnsEnv.release();           }
    const char *getDnsEnv()
        {   return m_dnsEnv.len() ? m_dnsEnv.c_str() : NULL;        }
private:
    AutoStr2        m_domain;
    AutoStr2        m_addr;
    AutoStr2        m_vhost;
    AcmeAliasMap    m_acmeAliasMap;
    bool            m_renew;
    bool            m_force;
    bool            m_wildcard;
    bool            m_vhostOk;
    bool            m_ifChanged;
    bool            m_dns;
    bool            m_saved;
    AutoStr2        m_dnsApi;
    AutoStr2        m_dnsEnv;
};

struct ifaddrs;
class AutoBuf;
class GSockAddr;
class HttpVHost;
class XmlNode;
/* The key is the primary domain */
class AcmeCertMap : public HashStringMap< AcmeCert * >, public TSingleton<AcmeCertMap>
{
public:
   AcmeCertMap()  
        : m_ifaddrs(NULL)
        , m_pidRunning(-1)
        , m_runsLocked(false)   {}
    ~AcmeCertMap();
    void finished();
    struct ifaddrs *getIfAddrs();
    AcmeCert *doQueue(const char *vhost, const char *domain, bool vhostOk,
                      const char *pAddr);
    bool beginCerts();
    void reconcileChallenges();
    int acmeRequest(char *acmeFile, char *desc, char * const *argv,
                    const char *env, bool sensitive = false);
    static int lockRuns(const char *configDir, bool exclusive);
    bool validateDomain(const char *domain, const char *pAddr);
    bool resolvesInOtherFamily(const char *domain, const char *pAddr);
    bool isRunning(char *configDir);
    void releaseCert(const char *vhost, AcmeCert *acmeCert);
    void deleteCert(AcmeCert *acmeCert);
private:
    char **getEnv(char **argv);
    struct ifaddrs *isMatch(GSockAddr *sockaddr, void *addr);
    void processCerts(char *acmeDir, char *configDir);
    static bool accountNeedsRekey(const char *configDir);
    bool rekeyAccount(char *acmeDir, char *configDir);
    static void restartServer(const char *why);
    int requestCert(char *acmeFile, char *configDir, AcmeCert *cert);
    int runAcme(char *acmeFile, AcmeCert *cert, const char **aliases,
                int numAliases);
    int envCount(char *pos);
    int reportStd(AutoBuf *autobuf, const char *fdname, int fd, 
                  char *msg, int *pos, int *closed);
    void reportStds(AutoBuf *autoBuf, int outfd, int errfd);
    void reportAutoBuf(const char *desc, AutoBuf *autobuf, int err);
    struct ifaddrs *m_ifaddrs;
    pid_t           m_pidRunning;
    bool            m_runsLocked;   // An account switch holds the run lock
    const int       s_num_env = 4;
};
LS_SINGLETON_DECL(AcmeCertMap);

class SslContext;
class UseAcme
{
public:
    UseAcme()
        : m_renewal(0)
        , m_wildcard(false)
        , m_vhostOk(false)
        , m_fileOnly(false)
        , m_sslContext(NULL)   {}
    ~UseAcme() {}

    static bool acmeInstalled(char *acmeDir, char *configDir, int dirlen);
    static UseAcme *acmeFound(const XmlNode *pNode, const char *pAddr);
    static UseAcme *acmeVhost(HttpVHost *vhost, const char *domain, 
                              const char *aliases, const char *pAddr);
    static UseAcme *vhostActivate(HttpVHost *vhost);
    static char *getServer()            {   return s_server;            }
    const char *getDomain()             {   return m_domain.c_str();    }
    void setDomain(const char *d)       {   m_domain = d;               }
    const char *getVhost()              {   return m_vhost.c_str();     }
    void setVhost(const char *v)        {   m_vhost = v;                }
    const char *getAddr()               {   return m_addr.c_str();      }
    void setAddr(const char *a)         {   m_addr = a;                 }
    const char *getKey()                {   return m_key.c_str();       }
    const char *getCert()               {   return m_cert.c_str();      }
    const char *getCertPath()           {   return m_certPath.c_str();  }
    const char *getCA()                 {   return m_CA.c_str();        }
    const char *getFullChain()          {   return m_fullChain.c_str(); }
    AcmeAliasMap *getAcmeAliasMap()     {   return &m_acmeAliasMap;     }
    time_t getRenewal()                 {   return m_renewal;           }
    bool getWildcard()                  {   return m_wildcard;          }
    void setWildcard(bool wildcard)     {   m_wildcard = wildcard;      }
    void setVhostOk(bool ok)            {   m_vhostOk = ok;             }
    bool getVhostOk()                   {   return m_vhostOk;           }
    void setFileOnly(bool f)            {   m_fileOnly = f;             }
    bool getFileOnly()                  {   return m_fileOnly;          }
    void setSslContext(SslContext *c);
    SslContext *getSslContext()         {   return m_sslContext;        }
    bool rereadRenewal(char *configDir);
    static const char *getFileDomain(const char *domain);
    static char *getDomainDir(char *configDir, char dir[], size_t dirlen);
    static char *getDomainDirName(char *configDir, const char *domain, char dir[], 
                                  size_t dirlen);
    static FILE *openConfFile(char *configDir, const char *domain, char *confFile);
    static bool getAlt(FILE *fp, char *alts, size_t altsLen);
    static bool getWebroot(FILE *fp, char *webroot, size_t webrootLen);
    static bool writeAlt(const char *confFile, const char *alts);
    static bool writeWebroot(const char *confFile, const char *webroot);
    static bool getKeylength(FILE *fp, char *keylength, size_t keylengthLen);
    static bool writeKeylength(const char *confFile, const char *keylength);
    static UseAcme *setupRenew(UseAcme *useAcme, bool force, bool ifChanged);
    static UseAcme *fileCertUse(char *configDir, const char *domain);
    static void accountKeyPath(const char *configDir, char *path,
                               size_t pathLen);
    static bool accountThumbprint(const char *keyFile, char *thumb,
                                  size_t thumbLen, int *nid);
    static bool applyThumbprint(XmlNode *pRoot, const char *thumb,
                                const char *confFile, bool save);
    static void syncThumbprint(XmlNode *pRoot, bool save);
private:
    static char *getDomainDirNameOnly(const char *domain, char *dironly, 
                                      size_t dironlylen);
    static UseAcme *addDomain(char *configDir, const char *domain, const char *vhostName, 
                              bool vhostOk, const char *pAddr, AcmeAliasMap **acmeAliasMap, 
                              AcmeCert **acmeCert);
    static UseAcme *validateAcme(char *configDir, UseAcme *useAcme);
    static time_t findRenewal(FILE *fp);
    static char *getDomainFromDomains(const char *vhost, const char **domains, 
                                      char *domain, size_t domain_len);
    static bool processMap(char *configDir, const char *map, const char *pAddr, 
                           UseAcme **firstUseAcme, UseAcme **useAcmeMap);
    static bool processDomains(char *configDir, const char *vhost, bool vhostOk,
                               const char *domains, const char *pAddr,
                               UseAcme **firstUseAcme, UseAcme **useAcmeMap);
    static void failMap(const char *vhost, UseAcme **useAcme,
                        AcmeCert **acmeCert, UseAcme **firstUseAcme,
                        UseAcme **useAcmeMap);
    static bool isWwwAlias(const char *alias, const char *primary);
    static void addWwwAlias(AcmeAliasMap *acmeAliasMap, const char *primary,
                            bool wildcard, const char *pAddr,
                            const char *vhost);

    AutoStr2        m_domain;
    AutoStr2        m_vhost;
    AutoStr2        m_addr;
    AutoStr2        m_key;
    AutoStr2        m_cert;
    AutoStr2        m_certPath;
    AutoStr2        m_CA;
    AutoStr2        m_fullChain;
    AcmeAliasMap    m_acmeAliasMap;
    time_t          m_renewal;
    bool            m_wildcard;
    bool            m_vhostOk;
    bool            m_fileOnly;
    SslContext     *m_sslContext;
    static bool     s_testedInstalled;
    static bool     s_installed;
    static char    *s_server;
};

/* The key is the domain */
class UseAcmeMap : public HashStringMap< UseAcme * >, public TSingleton<UseAcmeMap>
{
public:
    UseAcmeMap()
        :   m_lastRenew(0)  {} 
    ~UseAcmeMap() {}
    void findDeleted();
    bool deleteFromAcme(char *acmeDir, char *configDir, const char *domain,
                        char *domainDir, char *certDir);
    bool deleteDir(char *configDir, char *domainDir);
    void renewCerts();
    void addFailed(const char *domain)
        {   if (!m_failed.find(domain)) m_failed.add(domain);   }
    void removeUseAcme(UseAcme *useAcme);
    void addFileCert(const char *path);
    void beginConfig();
    void endConfig(bool complete);
private:
    time_t m_lastRenew;
    StringList m_failed;    // listed domains that failed the lookup or checks
    StringList m_fileCerts; // cert folders that certificate settings name
    AutoStr2 m_certsDir;    // real path of the certs folder
    TPointerList<UseAcme> m_fileCertUses;   // renew certs only settings use
    StringList m_prevFailed;
    StringList m_prevFileCerts;
    TPointerList<UseAcme> m_prevFileCertUses;
};
LS_SINGLETON_DECL(UseAcmeMap);

class AcmeCertList : public TPointerList<AcmeCert>
{
public:
    AcmeCertList() {}
    ~AcmeCertList() {}
};

class UseAcmeList : public TPointerList<UseAcme>
{
public:
    UseAcmeList() {}
    ~UseAcmeList() {}
};

/* The ACME entries of one vhost.  A queued cert is in the list of every vhost
 * that wants it. */
class AcmeLists
{
public:
    AcmeLists(const char *vhost)
        : m_vhost(vhost) {}
    ~AcmeLists() {}
    // The map key: it must outlive every entry, so it is not theirs.
    const char *getVhost()              {   return m_vhost.c_str();     }
    AcmeCertList *getAcmeCertList()     {   return &m_acmeCertList;     }
    UseAcmeList *getUseAcmeList()       {   return &m_useAcmeList;      }
    AcmeChallenge *getChallenge()       {   return &m_challenge;        }
    /* A domain the vhost shares with a cert it holds no entry for. */
    void addClaim(const char *domain)
        {   if (!m_claims.find(domain)) m_claims.add(domain);   }
    StringList *getClaims()             {   return &m_claims;           }
    bool isEmpty()
        {   return !m_acmeCertList.size() && !m_useAcmeList.size()
                   && !m_claims.size();     }
private:
    AutoStr2        m_vhost;
    AcmeChallenge   m_challenge;
    AcmeCertList    m_acmeCertList;
    UseAcmeList     m_useAcmeList;
    StringList      m_claims;
};

/* The key is the vhost */
class AcmeVHostMap : public HashStringMap<AcmeLists *>, public TSingleton<AcmeVHostMap>
{
public:
    AcmeVHostMap()   {}
    ~AcmeVHostMap();
    int insertAcmeCert(const char *vhost, AcmeCert *acmeCert);
    int insertUseAcme(UseAcme *useAcme);
    int claimDomain(const char *vhost, const char *domain);
    int removeAcmeCert(const char *vhost, AcmeCert *acmeCert);
    void removeAcmeCertAll(AcmeCert *acmeCert);
    AcmeLists *findAcmeCert(AcmeCert *acmeCert);
    int removeUseAcme(UseAcme *useAcme);
};
LS_SINGLETON_DECL(AcmeVHostMap);


#endif
