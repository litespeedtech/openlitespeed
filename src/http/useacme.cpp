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
#include "useacme.h"

#include "adns/adns.h"
#include <http/httpserverconfig.h>
#include "http/httpvhost.h"
#include "http/vhostmap.h"
#include "log4cxx/logger.h"
#include "main/configctx.h"
#include "main/httpserver.h"
#include "main/mainserverconfig.h"
#include "socket/gsockaddr.h"
#include "sslpp/sslcontext.h"
#include "util/autobuf.h"
#include "util/ni_fio.h"
#include "util/xmlnode.h"

#include <dirent.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <limits.h>
#include <netdb.h>
#include <openssl/bio.h>
#include <openssl/bn.h>
#include <openssl/ec.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/rsa.h>
#include <openssl/sha.h>
#include <poll.h>
#include <pwd.h>
#include <stdlib.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <udns.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

/* Cert child exit code: a conditional renewal had nothing to change */
#define ACME_CERT_UNCHANGED     2
#define ACME_DNS_TRIES          3
#define ACME_PROBE_TIMEOUT_MS   10000
#define ACME_CHALLENGE_PREFIX   "/.well-known/acme-challenge/"
/* Cert key type: ECDSA P-384, as NSA CNSA requires. */
#define ACME_KEY_LENGTH         "ec-384"
#define ACME_KEY_PREV_SUFFIX    ".ols-prev"
#define ACME_RUN_LOCK           "ols-acme.lock"

LS_SINGLETON(AcmeCertMap);
LS_SINGLETON(UseAcmeMap);
LS_SINGLETON(AcmeVHostMap);

char *UseAcme::s_server = NULL;

AcmeAlias *AcmeAliasMap::addAlias(const char *primary, const char *alias,
                                  bool optional, const char *vhost)
{
    class AcmeAliasMap::iterator it;
    LS_DBG("[ACME] addAlias: %s to %s%s\n", alias, primary,
           optional ? " (optional)" : "");
    if ((it = find(alias)) != end())
    {
        if (vhost)
            it.second()->addVhost(vhost);
        return it.second();
    }
    const char *wildcard = strchr(alias, '*');
    if (wildcard)
    {
        if (wildcard != alias)
        {
            LS_NOTICE("[ACME] Certs: It is unsupported to use a wildcard in any other place than the first character, %s ignored\n", primary);
            return NULL;
        }
        if (alias[1] != '.' || !alias[2])
        {
            LS_NOTICE("[ACME] Certs: A wildcard must be the line high level qualifier, %s ignored\n", primary);
            return NULL;
        }
        if (strcmp(&alias[2], primary))
        {
            LS_NOTICE("[ACME] Certs: It is unsupported to have a wildcard domain be anything but the wildcard of the primary, %s ignored\n", primary);
            return NULL;
        }
    }
    
    AcmeAlias *acmeAlias = new AcmeAlias;
    if (!acmeAlias)
    {
        LS_ERROR("[ACME] Error creating alias entry for %s\n", alias);
        return NULL;
    }
    acmeAlias->setAlias(alias);
    acmeAlias->setOptional(optional);
    if (vhost)
        acmeAlias->addVhost(vhost);
    insert(acmeAlias->getAlias(), acmeAlias);
    return acmeAlias;
}


/* Drops what vhost asked for: the aliases no other vhost asked for go.
 * Returns whether a wildcard alias is left. */
bool AcmeAliasMap::releaseVhost(const char *vhost)
{
    bool wildcard = false;
    TPointerList<AcmeAlias> dropped;
    for (iterator it = begin(); it != end(); it = next(it))
    {
        AcmeAlias *acmeAlias = it.second();
        StringList *vhosts = acmeAlias->getVhosts();
        const AutoStr2 *owner = vhosts->find(vhost);
        if (owner)
        {
            // remove() matches the stored string's own pointer.
            vhosts->remove(owner->c_str());
            if (!vhosts->size())
            {
                dropped.push_back(acmeAlias);
                continue;
            }
        }
        if (*acmeAlias->getAlias() == '*')
            wildcard = true;
    }
    // Removed after the walk, which removing would disturb.
    for (TPointerList<AcmeAlias>::iterator it = dropped.begin();
         it != dropped.end(); ++it)
    {
        LS_DBG("[ACME] Drop alias %s, only vhost %s asked for it\n",
               (*it)->getAlias(), vhost);
        remove((*it)->getAlias());
    }
    dropped.release_objects();
    return wildcard;
}


/* For dns-01, which needs no reachable name: a www.<primary> only added for
 * http-01 is dropped, one the settings list is required, and one the cert
 * already has stays optional. */
void AcmeAliasMap::dnsOnly()
{
    TPointerList<AcmeAlias> dropped;
    for (iterator it = begin(); it != end(); it = next(it))
    {
        AcmeAlias *acmeAlias = it.second();
        if (acmeAlias->getExplicit())
            acmeAlias->setOptional(false);
        else if (acmeAlias->getOptional() && !acmeAlias->getInCert())
            dropped.push_back(acmeAlias);
    }
    // Removed after the walk, which removing would disturb.
    for (TPointerList<AcmeAlias>::iterator it = dropped.begin();
         it != dropped.end(); ++it)
    {
        LS_DBG("[ACME] dns-01 does not add %s\n", (*it)->getAlias());
        remove((*it)->getAlias());
    }
    dropped.release_objects();
}


AcmeCertMap::~AcmeCertMap()
{
    finished();
}


void AcmeCertMap::finished()
{
    release_objects();
    if (m_ifaddrs)
    {
        freeifaddrs(m_ifaddrs);
        m_ifaddrs = NULL;
    }
}


struct ifaddrs *AcmeCertMap::getIfAddrs()
{
    if (m_ifaddrs)
        return m_ifaddrs;
    if (getifaddrs(&m_ifaddrs)) 
    {
        LS_ERROR("[ACME] Unable to enumerate addresses: %s\n", strerror(errno));
        return NULL;
    }
    return m_ifaddrs;
}


struct ifaddrs *AcmeCertMap::isMatch(GSockAddr *sockAddr, void *addr)
{
    struct ifaddrs *addrs = NULL;
    if (!(addrs = getIfAddrs()))
        return NULL;
    LS_DBG("[ACME] isMatch Compare family : %d, %s\n", sockAddr->family(), sockAddr->toString());
    while (addrs)
    {
        if (!addrs->ifa_addr)
        {
            addrs = addrs->ifa_next;
            continue;
        }
        if (addrs->ifa_addr->sa_family == sockAddr->family())
        {
            GSockAddr glocaladdr(addrs->ifa_addr);

            void *localaddr = sockAddr->family() == AF_INET6 ? 
                                (void *)&((struct sockaddr_in6 *)addrs->ifa_addr)->sin6_addr :
                                (void *)&((struct sockaddr_in *)addrs->ifa_addr)->sin_addr;
            if (!memcmp(localaddr, addr, 
                        (sockAddr->family() == AF_INET6) ? 
                            sizeof(struct in6_addr) : 
                            sizeof(struct in_addr)))
            {
                LS_DBG("[ACME] isMatch compare worked for local %s\n", glocaladdr.toString());
                break;
            }
        }
        addrs = addrs->ifa_next;
    }
    if (!addrs)
        return NULL;
    if (sockAddr->family() == AF_INET)
    {
        if (((struct sockaddr_in *)sockAddr->get())->sin_addr.s_addr == INADDR_ANY ||
            ((struct sockaddr_in *)sockAddr->get())->sin_addr.s_addr == *(in_addr_t *)addr)
        {
            LS_DBG("[ACME] Final IPv4 match\n");
            return addrs;
        }
    }
    else
    {
        if (!memcmp(&in6addr_any, &((struct sockaddr_in6 *)sockAddr->get())->sin6_addr, sizeof(struct in6_addr)) ||
            !memcmp(&((struct sockaddr_in6 *)sockAddr->get())->sin6_addr, (struct in6_addr *)addr, sizeof(struct in6_addr)))
        {
            LS_DBG("[ACME] Final IPv6 match\n");
            return addrs;
        }
    }
    return NULL;
}


bool AcmeCertMap::validateDomain(const char *domain, const char *pAddr)
{
    GSockAddr sockAddr;
    if (sockAddr.set(pAddr, 0) == -1)
    {
        LS_ERROR("[ACME] Unexpected error using passed in address: %s\n", pAddr);
        return false;
    }
    if (domain[0] == '*')
        domain = &domain[2]; // skip wildcard, previously validated
    int family = sockAddr.family();
    if (family != AF_INET6 && family != AF_INET)
        return false;
    /* Adns sends each lookup once, so a lost reply or a SERVFAIL fails it
     * like a name that does not exist.  Only that kind of failure is tried
     * again: a www alias or a cert would otherwise be skipped by chance. */
    for (int tries = 1; ; ++tries)
    {
        int ret;
        if (family == AF_INET6)
        {
            in6_addr in6addr;
            ret = Adns::getInstance().getHostByNameV6Sync(domain, &in6addr);
        }
        else
        {
            in_addr_t inaddr;
            ret = Adns::getInstance().getHostByNameSync(domain, &inaddr);
        }
        if (!ret)
            return true;
        if (dns_status(NULL) != DNS_E_TEMPFAIL)
        {
            LS_DBG("[ACME] %s not found in IPv%c\n", domain,
                   family == AF_INET6 ? '6' : '4');
            return false;
        }
        if (tries >= ACME_DNS_TRIES)
        {
            LS_NOTICE("[ACME] Lookup of %s failed temporarily %d times, "
                      "treat it as not found\n", domain, tries);
            return false;
        }
        LS_DBG("[ACME] Lookup of %s failed temporarily, try again\n", domain);
    }
}


/* For a name validateDomain() rejected: true if it resolves in the other
 * address family, as an IPv4-only name does on an IPv6 listener. */
bool AcmeCertMap::resolvesInOtherFamily(const char *domain, const char *pAddr)
{
    GSockAddr sockAddr;
    if (sockAddr.set(pAddr, 0) == -1)
        return false;
    if (domain[0] == '*')
        domain = &domain[2];
    if (sockAddr.family() == AF_INET6)
    {
        in_addr_t inaddr;
        return !Adns::getInstance().getHostByNameSync(domain, &inaddr);
    }
    if (sockAddr.family() == AF_INET)
    {
        in6_addr in6addr;
        return !Adns::getInstance().getHostByNameV6Sync(domain, &in6addr);
    }
    return false;
}


AcmeCert *AcmeCertMap::doQueue(const char *vhost, const char *domain, bool vhostOk,
                               const char *pAddr)
{
    LS_DBG("[ACME] doQueue? %s, %s: %s\n", vhost, pAddr, domain);
    iterator it = find(domain);
    if (it != end())
    {
        // Each vhost that wants the cert lists it, so one dropping it does
        // not drop it for the others.
        LS_DBG("[ACME] Domain is already in the queue\n");
        AcmeVHostMap::getInstance().insertAcmeCert(vhost, it.second());
        return it.second();
    }

    AcmeCert *acmeCert = new AcmeCert();
    LS_DBG("[ACME] Create new cert entry %p\n", acmeCert);
    if (!acmeCert)
    {
        LS_ERROR("[ACME] Insufficient memory allocating cert entry\n");
        return NULL;
    }
    acmeCert->setDomainAddr(domain, pAddr);
    acmeCert->setVhost(vhost);
    acmeCert->setVhostOk(vhostOk);
    AcmeCertMap::getInstance().insert(acmeCert->getDomain(), acmeCert);
    AcmeVHostMap::getInstance().insertAcmeCert(vhost, acmeCert);
    return acmeCert;
}


/* Called once vhost no longer lists the cert: keeps it queued for another
 * vhost that still lists it, deletes it otherwise. */
void AcmeCertMap::releaseCert(const char *vhost, AcmeCert *acmeCert)
{
    AcmeLists *holder = AcmeVHostMap::getInstance().findAcmeCert(acmeCert);
    if (holder)
    {
        LS_NOTICE("[ACME] VHost %s no longer uses ACME for %s, VHost %s still does\n",
                  vhost, acmeCert->getDomain(), holder->getVhost());
        acmeCert->setVhost(holder->getVhost());
        // The names only the departed vhost listed leave with it.
        bool wildcard = acmeCert->getAcmeAliasMap()->releaseVhost(vhost);
        if (acmeCert->getWildcard() && !wildcard)
        {
            acmeCert->setWildcard(false);
            acmeCert->setDnsApi(NULL);
            acmeCert->setDnsEnv(NULL);
        }
        return;
    }
    deleteCert(acmeCert);
}


/* Drops the cert from the queue and from every vhost, and deletes it. */
void AcmeCertMap::deleteCert(AcmeCert *acmeCert)
{
    LS_DBG("[ACME] Delete AcmeCert %p: %s\n", acmeCert, acmeCert->getDomain());
    iterator it = find(acmeCert->getDomain());
    if (it != end() && it.second() == acmeCert)
        remove(acmeCert->getDomain());
    AcmeVHostMap::getInstance().removeAcmeCertAll(acmeCert);
    delete acmeCert;
}


/* What the vhosts that use a domain ask for. */
struct AcmePolicy
{
    AutoStr2        m_domain;
    AutoStr2        m_vhost;
    AutoStr2        m_other;
    AcmeChallenge   m_challenge;
    bool            m_bad;
};


typedef HashStringMap<AcmePolicy *> AcmePolicyMap;


static void merge_policy(AcmePolicyMap *policies, AcmeLists *lists,
                         const char *domain)
{
    if (AcmeCertMap::getInstance().find(domain)
        == AcmeCertMap::getInstance().end())
        return;
    AcmeChallenge *challenge = lists->getChallenge();
    AcmePolicyMap::iterator it = policies->find(domain);
    if (it == policies->end())
    {
        AcmePolicy *policy = new AcmePolicy;
        policy->m_domain = domain;
        policy->m_vhost = lists->getVhost();
        policy->m_challenge.set(challenge->getType(), challenge->getApi(),
                                challenge->getEnv());
        policy->m_bad = policy->m_challenge.getType()
                        == AcmeChallenge::CH_INVALID;
        policies->insert(policy->m_domain.c_str(), policy);
        return;
    }
    AcmePolicy *policy = it.second();
    if (policy->m_bad)
        return;
    if (challenge->getType() == AcmeChallenge::CH_INVALID
        || !policy->m_challenge.sameAs(challenge))
    {
        policy->m_bad = true;
        policy->m_other = lists->getVhost();
    }
}


/* One pass over the vhosts settles how each queued cert is validated.  A
 * cert whose vhosts disagree, or whose challenge setting is invalid, is not
 * requested and nothing falls back to http-01: the cert served now, or saved
 * for the domain, stays as it is. */
void AcmeCertMap::reconcileChallenges()
{
    if (!size())
        return;
    AcmePolicyMap policies;
    AcmeVHostMap &vhostMap = AcmeVHostMap::getInstance();
    for (AcmeVHostMap::iterator itv = vhostMap.begin(); itv != vhostMap.end();
         itv = vhostMap.next(itv))
    {
        AcmeLists *lists = itv.second();
        UseAcmeList *useList = lists->getUseAcmeList();
        for (UseAcmeList::iterator it = useList->begin(); it != useList->end();
             ++it)
            merge_policy(&policies, lists, (*it)->getDomain());
        AcmeCertList *certList = lists->getAcmeCertList();
        for (AcmeCertList::iterator it = certList->begin();
             it != certList->end(); ++it)
            merge_policy(&policies, lists, (*it)->getDomain());
        StringList *claims = lists->getClaims();
        for (StringList::iterator it = claims->begin(); it != claims->end();
             ++it)
            merge_policy(&policies, lists, (*it)->c_str());
    }
    // deleteCert() changes the map, so it waits until the walk is over.
    TPointerList<AcmeCert> rejected;
    for (iterator it = begin(); it != end(); it = next(it))
    {
        AcmeCert *acmeCert = it.second();
        AcmePolicyMap::iterator itp = policies.find(acmeCert->getDomain());
        if (itp == policies.end())
            continue;
        AcmePolicy *policy = itp.second();
        if (policy->m_bad)
        {
            if (policy->m_other.len())
                LS_NOTICE("[ACME] VHosts %s and %s ask for different validation of %s, no cert will be requested\n",
                          policy->m_vhost.c_str(), policy->m_other.c_str(),
                          acmeCert->getDomain());
            else
                LS_NOTICE("[ACME] VHost %s has an invalid ACME challenge setting, no cert will be requested for %s\n",
                          policy->m_vhost.c_str(), acmeCert->getDomain());
            rejected.push_back(acmeCert);
            continue;
        }
        bool dns = policy->m_challenge.getType() == AcmeChallenge::CH_DNS;
        acmeCert->setDnsChallenge(dns);
        if (dns)
        {
            acmeCert->setDnsApi(policy->m_challenge.getApi());
            acmeCert->setDnsEnv(policy->m_challenge.getEnv());
            acmeCert->getAcmeAliasMap()->dnsOnly();
        }
    }
    for (TPointerList<AcmeCert>::iterator it = rejected.begin();
         it != rejected.end(); ++it)
    {
        UseAcmeMap::getInstance().addFailed((*it)->getDomain());
        deleteCert(*it);
    }
    policies.release_objects();
}


/* Closes inherited TCP, UDP and Unix socket listeners in a child that does
 * not exec. */
static void closeListeners()
{
    DIR *dir = opendir("/proc/self/fd");
    if (!dir)
        return;
    struct dirent *ent;
    while ((ent = readdir(dir)))
    {
        if (ent->d_name[0] == '.')
            continue;
        int fd = atoi(ent->d_name), type, val = 0;
        struct sockaddr_storage addr;
        socklen_t len = sizeof(type), addrLen = sizeof(addr);
        if (fd == dirfd(dir)
            || getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &len)
            || getsockname(fd, (struct sockaddr *)&addr, &addrLen)
            || (addr.ss_family != AF_INET && addr.ss_family != AF_INET6
                && addr.ss_family != AF_UNIX))
            continue;
        // UDP listeners are bound with SO_REUSEADDR, resolver sockets are
        // not.  A Unix socket is a listener only if it accepts connections.
        len = sizeof(val);
        if (getsockopt(fd, SOL_SOCKET,
                       type == SOCK_DGRAM && addr.ss_family != AF_UNIX
                       ? SO_REUSEADDR : SO_ACCEPTCONN,
                       &val, &len) == 0 && val)
            close(fd);
    }
    closedir(dir);
}


bool AcmeCertMap::beginCerts()
{
    char acmeDir[MAX_PATH_LEN], configDir[MAX_PATH_LEN];
    if (!UseAcme::acmeInstalled(acmeDir, configDir, sizeof(configDir)))
        return true;
    if (m_ifaddrs)
    {
        freeifaddrs(m_ifaddrs);
        m_ifaddrs = NULL;
    }
    reconcileChallenges();
    bool rekey = accountNeedsRekey(configDir);
    if (!size() && !rekey)
    {
        LS_DBG("[ACME] beginCerts None queued\n");
        return true;
    }
    LS_DBG("[ACME] There are %ld certs to process!\n", size());
    m_pidRunning = fork();
    if (m_pidRunning == -1)
    {
        LS_ERROR("[ACME] Unable to fork to process certs %s\n", strerror(errno));
        return false;
    }
    if (m_pidRunning)
    {
        LS_DBG("[ACME] Pid %d will process certs\n", m_pidRunning);
        return true;
    }
    closeListeners();
    /* The restart that follows a new account key gives mod_acme its
     * thumbprint; the certs queued now are requested again after it. */
    if (rekey && rekeyAccount(acmeDir, configDir))
    {
        restartServer("to serve the new account key's thumbprint");
        exit(0);
    }
    if (!size())
        exit(rekey ? 1 : 0);
    processCerts(acmeDir, configDir);
    return true;
}


/* An account key that is not P-384 is replaced, as is one a switch that
 * stopped midway set aside without putting back. */
bool AcmeCertMap::accountNeedsRekey(const char *configDir)
{
    char keyFile[MAX_PATH_LEN], prevFile[MAX_PATH_LEN + 16], thumb[64];
    UseAcme::accountKeyPath(configDir, keyFile, sizeof(keyFile));
    snprintf(prevFile, sizeof(prevFile), "%s" ACME_KEY_PREV_SUFFIX, keyFile);
    int nid;
    if (UseAcme::accountThumbprint(keyFile, thumb, sizeof(thumb), &nid))
        return nid != NID_secp384r1;
    return access(keyFile, F_OK) == -1 && errno == ENOENT
           && access(prevFile, F_OK) == 0;
}


/* Registers a new ACME account with a P-384 key in place of the current key,
 * which is set aside as <key>.ols-prev and put back if that fails.  The whole
 * switch holds the run lock alone, so no order signs with a key in between.
 * The old account is not deactivated.  Returns true if the key changed. */
bool AcmeCertMap::rekeyAccount(char *acmeDir, char *configDir)
{
    char keyFile[MAX_PATH_LEN], prevFile[MAX_PATH_LEN + 16], thumb[64],
         acmeFile[MAX_PATH_LEN], desc[] = "Register a P-384 ACME account";
    UseAcme::accountKeyPath(configDir, keyFile, sizeof(keyFile));
    snprintf(prevFile, sizeof(prevFile), "%s" ACME_KEY_PREV_SUFFIX, keyFile);
    snprintf(acmeFile, sizeof(acmeFile), "%s/acme.sh", acmeDir);
    int lockFd = lockRuns(configDir, true);
    if (lockFd == -1)
        return false;
    m_runsLocked = true;
    bool changed = false;
    int nid = NID_undef;
    if (access(keyFile, F_OK) == -1 && errno == ENOENT
        && access(prevFile, F_OK) == 0)
    {
        LS_NOTICE("[ACME] Put back the account key %s an unfinished switch "
                  "set aside\n", prevFile);
        if (rename(prevFile, keyFile) == -1)
            LS_ERROR("[ACME] Unable to rename %s to %s: %s\n", prevFile,
                     keyFile, strerror(errno));
    }
    // A missing or unreadable key is logged, and left to acme.sh.
    if (!UseAcme::accountThumbprint(keyFile, thumb, sizeof(thumb), &nid))
        ;
    else if (nid == NID_secp384r1)
        LS_NOTICE("[ACME] The account key %s is P-384 already\n", keyFile);
    else if (rename(keyFile, prevFile) == -1)
        LS_ERROR("[ACME] Unable to rename %s to %s: %s\n", keyFile, prevFile,
                 strerror(errno));
    else
    {
        LS_NOTICE("[ACME] Moving the ACME account to a P-384 key, the old "
                  "key is kept as %s\n", prevFile);
        // acme.sh creates the missing key, then registers it.
        const char *argv[] = { acmeFile, "--register-account", "--server",
                               UseAcme::getServer(), NULL };
        nid = NID_undef;
        if (acmeRequest(acmeFile, desc, (char * const *)argv, NULL) == 0
            && UseAcme::accountThumbprint(keyFile, thumb, sizeof(thumb), &nid)
            && nid == NID_secp384r1)
        {
            LS_NOTICE("[ACME] The ACME account now has a P-384 key, "
                      "thumbprint %s\n", thumb);
            changed = true;
        }
        else
        {
            LS_ERROR("[ACME] Keep the account key %s: no P-384 account was "
                     "registered\n", keyFile);
            // Replaces whatever key acme.sh left.
            if (rename(prevFile, keyFile) == -1)
                LS_ERROR("[ACME] Unable to rename %s to %s: %s\n", prevFile,
                         keyFile, strerror(errno));
        }
    }
    m_runsLocked = false;
    close(lockFd);
    return changed;
}


int AcmeCertMap::envCount(char *p)
{
    if (!p)
        return 0;
    int count = 0;
    while (*p)
    {
        const char *equals = strchr(p + 1, '=');
        if (!equals)
            break;
        if (*(equals + 1) != '"' || !*(equals + 2))
            break;
        const char *closeQuote = strchr(equals + 2, '"');
        if (!closeQuote)
            break;
        p = (char *)(closeQuote + 1);
        count++;
        if (*p)
        {
            p += strspn(p, " \t\n");
            *((char *)closeQuote + 1) = 0;
        }
    }
    return count;
}


#define STD_SIZE    2048
int AcmeCertMap::reportStd(AutoBuf *autoBuf, const char *fdname, int fd, 
                           char *msg, int *pos, int *closed)
{
    char *line = msg, *nl;
    ssize_t sz;
    //LS_DBG("ReportStd: %s, pid: %d\n", fdname, getpid());
    char title[40];
    int titleLen = snprintf(title, sizeof(title), "%s: ", fdname);
    sz = read(fd, &msg[*pos], STD_SIZE - *pos - 1);
    if (sz > 0)
    {
        //LS_DBG("ReportStd: read %ld bytes\n", sz);
        msg[*pos + sz] = 0;
        while ((nl = strchr(line, '\n')))
        {
            autoBuf->append(title, titleLen);
            autoBuf->append(line, (nl + 1) - line);
            line = nl + 1;
        }
        *pos = strlen(line);
        if (*pos == STD_SIZE - 1)
        {
            // Line is longer than our buffer
            autoBuf->append(title, titleLen);
            autoBuf->append(line);
            autoBuf->append("\n", 1);
            *pos = 0;
            line = msg;
        }
        else
        {
            memmove(msg, line, *pos);
            msg[*pos] = 0;
            line = msg;
        }
    }
    else if (sz == 0)
    {
        //LS_DBG("ReportStd %s, closed!\n", fdname);
        *closed = 1;
    }
    else if (sz < 0)
    {
        if (errno == EAGAIN || errno == EWOULDBLOCK)
        {
            //LS_DBG("ReportStd, %s: %s\n", strerror(errno), fdname);
            return 0;
        }
        int msgLen = snprintf(msg, STD_SIZE - 1, "ERROR READING FROM %s: %s\n", fdname, strerror(errno));
        autoBuf->append(msg, msgLen);
    }
    //LS_DBG("ReportStd: %s rc: %d\n", fdname, (sz < 0 ? -1 : 0));
    return (sz < 0 ? -1 : 0);
}


static int fd_set_blocking(int fd, int blocking) {
    /* Save the current flags */
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags == -1)
        return 0;

    if (blocking)
        /* Clear the O_NONBLOCK flag using bitwise AND with NOT O_NONBLOCK */
        flags &= ~O_NONBLOCK;
    else
        /* Set the O_NONBLOCK flag using bitwise OR */
        flags |= O_NONBLOCK;

    return fcntl(fd, F_SETFL, flags) != -1;
}


void AcmeCertMap::reportStds(AutoBuf *autoBuf, int outfd, int errfd)
{
    struct pollfd pfd[2];
    char outmsg[STD_SIZE], errmsg[STD_SIZE];
    int outpos = 0, errpos = 0, numfds = 2, outclosed = 0, errclosed = 0;

    fd_set_blocking(outfd, 0);
    fd_set_blocking(errfd, 0);
    memset(pfd, 0, sizeof(pfd));
    LS_DBG("ReportStds %d %d\n", outfd, errfd);
    pfd[0].fd = outfd;
    pfd[0].events = POLLIN | POLLHUP;
    pfd[0].revents = 0;
    pfd[1].fd = errfd;
    pfd[1].events = POLLIN | POLLHUP;
    pfd[1].revents = 0;

    int pollrc;
    while (numfds && (pollrc = poll(pfd, numfds, -1)) > 0)
    {
        for (int i = 0; i < numfds; i++)
        {
            if (pfd[i].revents)
            {
                if (pfd[i].fd == outfd)
                {
                    int outerr = 0;
                    if (reportStd(autoBuf, "STDOUT", outfd, outmsg, &outpos, &outclosed))
                        outerr = 1;
                    if (outclosed || outerr)
                    {
                        pfd[0].fd = errfd;
                        numfds--;
                    }
                }
                else 
                {
                    int errerr = 0;
                    if (reportStd(autoBuf, "STDERR", errfd, errmsg, &errpos, &errclosed))
                        errerr = 1;
                    if (errclosed || errerr)
                    {
                        numfds--;
                    }
                }
            }
        }
    }
    LS_DBG("ReportStds done\n");
}


void AcmeCertMap::reportAutoBuf(const char *desc, AutoBuf *autoBuf, int err)
{
    char *pos = autoBuf->begin();
    while (pos < autoBuf->end())
    {
        char *nl = strchr(pos, '\n');
        if (!nl)
            break;
        int msgsz = (nl + 1) - pos;
        char msg[msgsz + 1];
        memcpy(msg, pos, msgsz);
        msg[msgsz] = 0;
        if (err)
            LS_ERROR("[ACME] %s: %s", desc, msg);
        else 
            LS_DBG("[ACME] %s: %s", desc, msg);
        pos = nl + 1;
    }
}


/* acme.sh rewrites its account conf in place (truncate, then write), so a run
 * that reads it while another saves to it can find it empty.  That run then
 * loses the account key and cert home it names, and registers a new account
 * whose thumbprint mod_acme does not serve.  A run that may save to it, as a
 * DNS hook does with its credentials, holds the lock alone; others share it.
 * Returns the locked descriptor, which acme.sh inherits, or -1. */
int AcmeCertMap::lockRuns(const char *configDir, bool exclusive)
{
    char lockFile[MAX_PATH_LEN];
    snprintf(lockFile, sizeof(lockFile), "%s/" ACME_RUN_LOCK, configDir);
    int fd = open(lockFile, O_RDWR | O_CREAT, 0600);
    if (fd == -1)
    {
        LS_ERROR("[ACME] Unable to open %s: %s\n", lockFile, strerror(errno));
        return -1;
    }
    while (flock(fd, exclusive ? LOCK_EX : LOCK_SH) == -1)
    {
        if (errno == EINTR)
            continue;
        LS_ERROR("[ACME] Unable to lock %s: %s\n", lockFile, strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}


int AcmeCertMap::acmeRequest(char *acmeFile, char *desc, char * const *argv,
                                const char *env, bool sensitive)
{
    int pipesErr[2], pipesOut[2];
    LS_DBG("[ACME] AcmeRequest %s\n", acmeFile);
    // A dns-01 order carries provider credentials, in its environment or
    // saved by acme.sh, and acme.sh may echo them: its output stays unread.
    if (env)
        sensitive = true;
    for (int i = 0; argv[i]; i++)
    {
        LS_DBG("[ACME]    %s\n", argv[i]);
        if (!strcmp(argv[i], "--dns"))
            sensitive = true;
    }
    if (pipe(pipesErr) == -1 || pipe(pipesOut))
    {
        LS_ERROR("[ACME] %s pipes failed: %s\n", desc, strerror(errno));
        return -1;
    }
    pid_t pid = fork();
    if (pid == -1)
    {
        LS_ERROR("[ACME] %s fork2 failed %s\n", desc, strerror(errno));
        return -1;
    }
    if (pid == 0)
    {
        char acmeDir[MAX_PATH_LEN / 2], configDir[MAX_PATH_LEN / 2], 
             configEnv[MAX_PATH_LEN], acmeEnv[MAX_PATH_LEN], serverEnv[MAX_PATH_LEN];
        UseAcme::acmeInstalled(acmeDir, configDir, sizeof(configDir));
        snprintf(configEnv, MAX_PATH_LEN, "LE_CONFIG_HOME=%s/data", configDir);
        snprintf(acmeEnv, sizeof(acmeEnv), "LE_WORKING_DIR=%s", acmeDir);
        snprintf(serverEnv, sizeof(serverEnv), "ACME_DIRECTORY=%s", UseAcme::getServer());
        char *p = env ? strdup(env) : NULL;
        int count = envCount(p);
        /* Initializing a variable-length array is a g++ extension that clang
         * rejects; the loop below fills everything past the third slot. */
        const char *envp[4 + count];
        envp[0] = configEnv;
        envp[1] = acmeEnv;
        envp[2] = serverEnv;
        int index = 3;
        for (int i = 0; i < count; i++)
        {
            envp[index++] = p;
            if (i < count - 1)
            {
                int plen = strlen(p);
                p += plen + 1 + strspn(p + plen + 1, " \t\n");
            }
        }
        envp[index] = NULL;
        for (int i = 0; i < index; i++)
        {
            // The values of the provider variables are credentials.
            const char *equals = i >= 3 ? strchr(envp[i], '=') : NULL;
            if (equals)
                LS_DBG("[ACME]   Env[%d]: %.*s=...\n", i,
                       (int)(equals - envp[i]), envp[i]);
            else
                LS_DBG("[ACME]   Env[%d]: %s\n", i, envp[i]);
        }
        /* The install saved both paths in the account conf, which wins when
         * it still names them; these apply when a lost save dropped them. */
        int argc = 0;
        while (argv[argc])
            ++argc;
        const char *runArgv[argc + 7];
        memcpy(runArgv, argv, argc * sizeof(argv[0]));
        char accountKey[MAX_PATH_LEN], certHome[MAX_PATH_LEN];
        snprintf(accountKey, sizeof(accountKey), "%s/account.key", configDir);
        snprintf(certHome, sizeof(certHome), "%s/certs", configDir);
        // Used only when acme.sh creates the account key.
        runArgv[argc++] = "--accountkeylength";
        runArgv[argc++] = ACME_KEY_LENGTH;
        runArgv[argc++] = "--accountkey";
        runArgv[argc++] = accountKey;
        runArgv[argc++] = "--cert-home";
        runArgv[argc++] = certHome;
        runArgv[argc] = NULL;
        /* Without the lock the run goes ahead, as it did before there was
         * one.  A run inside an account switch inherits the switch's lock. */
        if (!m_runsLocked)
            lockRuns(configDir, sensitive);
        struct passwd *pw = getpwnam("lsadm");
        if (pw)
            setuid(pw->pw_uid);
        else
            LS_DBG("[ACME] Unable to find user lsadm: %s\n", strerror(errno));
        LS_DBG("[ACME] Running as user: %u\n", getuid());
        dup2(pipesErr[1], STDERR_FILENO);
        close(pipesErr[0]);
        close(pipesErr[1]);
        dup2(pipesOut[1], STDOUT_FILENO);
        close(pipesOut[0]);
        close(pipesOut[1]);
        execve(acmeFile, (char * const *)runArgv, (char * const *)envp);
        LS_ERROR("[ACME] %s exec failed: %s\n", desc, strerror(errno));
        exit(1);
    }
    close(pipesErr[1]);
    close(pipesOut[1]);
    int status;
    AutoBuf autoBuf;
    reportStds(&autoBuf, pipesOut[0], pipesErr[0]);
    waitpid(pid, &status, 0);
    close(pipesOut[0]);
    close(pipesErr[0]);
    int err = 0;
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
        LS_NOTICE("[ACME] %s was successful\n", desc);  
    else
    {
        if (sensitive)
            LS_ERROR("[ACME] %s failed (%s %d), its output is not logged as it may hold credentials\n",
                     desc, WIFEXITED(status) ? "exit status" : "signal",
                     WIFEXITED(status) ? WEXITSTATUS(status) : WTERMSIG(status));
        else
            LS_ERROR("[ACME] %s failed: \n", desc);
        err = 1;
    }
    if (!sensitive && (err || log4cxx::Level::isEnabled( log4cxx::Level::DEBUG)))
        reportAutoBuf(desc, &autoBuf, err);
    return err ? -1 : 0;
}


static long probe_now_ms()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000;
}


/* Returns 0 once fd is ready for events, -1 on error or at the deadline. */
static int probe_wait(int fd, short events, long deadline)
{
    struct pollfd pfd;
    pfd.fd = fd;
    pfd.events = events;
    long ms;
    while ((ms = deadline - probe_now_ms()) > 0)
    {
        pfd.revents = 0;
        int rc = poll(&pfd, 1, (int)ms);
        if (rc > 0)
            return 0;
        if (rc == -1 && errno != EINTR)
            return -1;
    }
    errno = ETIMEDOUT;
    return -1;
}


/* mod_acme replies "200" with a "<token>.<thumbprint>" body. */
static bool probe_matches(const char *resp, const char *token)
{
    if (strlen(resp) < 12 || strncmp(resp, "HTTP/1.", 7)
        || strncmp(&resp[8], " 200", 4))
        return false;
    const char *body = strstr(resp, "\r\n\r\n");
    if (!body)
        return false;
    body += 4;
    size_t tokenLen = strlen(token);
    return !strncmp(body, token, tokenLen) && body[tokenLen] == '.'
           && body[tokenLen + 1];
}


/* Returns 1 if mod_acme answered, 0 if something else answered and -1 if
 * nothing answered, so the next address should be tried. */
static int probe_addr(const struct addrinfo *ai, const char *alias,
                      const char *token)
{
    char req[MAX_PATH_LEN], resp[4096];
    int reqLen = snprintf(req, sizeof(req),
                          "GET " ACME_CHALLENGE_PREFIX "%s HTTP/1.0\r\n"
                          "Host: %s\r\n"
                          "User-Agent: OpenLiteSpeed ACME probe\r\n"
                          "Connection: close\r\n\r\n", token, alias);
    if (reqLen < 0 || reqLen >= (int)sizeof(req))
        return 0;
    int fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
    if (fd == -1)
    {
        LS_DBG("[ACME] Probe socket failed: %s\n", strerror(errno));
        return -1;
    }
    fd_set_blocking(fd, 0);
    long deadline = probe_now_ms() + ACME_PROBE_TIMEOUT_MS;
    int err = 0;
    socklen_t errLen = sizeof(err);
    if ((connect(fd, ai->ai_addr, ai->ai_addrlen) == -1 && errno != EINPROGRESS)
        || probe_wait(fd, POLLOUT, deadline)
        || getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &errLen) || err)
    {
        LS_DBG("[ACME] Probe connect failed: %s\n",
               strerror(err ? err : errno));
        close(fd);
        return -1;
    }
    const char *p = req, *pEnd = req + reqLen;
    while (p < pEnd)
    {
        ssize_t sz = send(fd, p, pEnd - p, MSG_NOSIGNAL);
        if (sz > 0)
            p += sz;
        else if (sz == -1 && errno == EINTR)
            continue;
        else if (sz == -1 && (errno == EAGAIN || errno == EWOULDBLOCK)
                 && !probe_wait(fd, POLLOUT, deadline))
            continue;
        else
            break;
    }
    char *r = resp, *rEnd = resp + sizeof(resp) - 1;
    while (p == pEnd && r < rEnd)
    {
        ssize_t sz = recv(fd, r, rEnd - r, 0);
        if (sz > 0)
            r += sz;
        else if (sz == 0)
            break;
        else if (errno == EINTR)
            continue;
        else if ((errno == EAGAIN || errno == EWOULDBLOCK)
                 && !probe_wait(fd, POLLIN, deadline))
            continue;
        else
            break;
    }
    close(fd);
    *r = 0;
    if (r == resp)
    {
        LS_DBG("[ACME] Probe received no reply\n");
        return -1;
    }
    if (probe_matches(resp, token))
        return 1;
    LS_DBG("[ACME] Probe reply did not come from mod_acme: %.*s\n",
           (int)strcspn(resp, "\r\n"), resp);
    return 0;
}


/* Checks alias the way an HTTP-01 validation would: port 80, the challenge
 * path, and mod_acme's reply.  Addresses are tried in getaddrinfo() order and
 * the next one is only used when nothing answers, like Let's Encrypt does. */
static bool probe_alias(const char *alias)
{
    static const char hex[] = "0123456789abcdef";
    unsigned char rnd[16];
    char token[sizeof(rnd) * 2 + 1], *t = token;
    if (RAND_bytes(rnd, sizeof(rnd)) != 1)
    {
        LS_ERROR("[ACME] Unable to generate a probe token for %s\n", alias);
        return false;
    }
    for (const unsigned char *pr = rnd, *prEnd = rnd + sizeof(rnd);
         pr < prEnd; ++pr)
    {
        *t++ = hex[*pr >> 4];
        *t++ = hex[*pr & 0xf];
    }
    *t = 0;
    struct addrinfo hints, *res;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_ADDRCONFIG;
    int rc = getaddrinfo(alias, "80", &hints, &res);
    if (rc)
    {
        LS_NOTICE("[ACME] Unable to resolve %s to probe it: %s\n", alias,
                  gai_strerror(rc));
        return false;
    }
    int result = -1;
    for (struct addrinfo *ai = res; ai && result == -1; ai = ai->ai_next)
    {
        GSockAddr sockAddr(ai->ai_addr);
        LS_DBG("[ACME] Probe %s at %s\n", alias, sockAddr.toString());
        result = probe_addr(ai, alias, token);
    }
    freeaddrinfo(res);
    return result == 1;
}


/* Joins aliases into a Le_Alt value, "no" when there are none. */
static bool build_alts(const char **aliases, int numAliases, char *alts,
                       size_t altsLen)
{
    if (!numAliases)
        return snprintf(alts, altsLen, "no") < (int)altsLen;
    char *pos = alts, *altsEnd = alts + altsLen;
    for (const char **alias = aliases, **aliasEnd = aliases + numAliases;
         alias < aliasEnd; ++alias)
    {
        size_t len = strlen(*alias);
        if (pos + len + 2 > altsEnd)
            return false;
        if (pos != alts)
            *pos++ = ',';
        memcpy(pos, *alias, len);
        pos += len;
    }
    *pos = 0;
    return true;
}


/* Returns true if every entry of the Le_Alt value alts is also in other. */
static bool alts_subset(const char *alts, const char *other)
{
    const char *p = alts, *altsEnd = alts + strlen(alts);
    const char *otherEnd = other + strlen(other);
    while (p < altsEnd)
    {
        const char *comma = (const char *)memchr(p, ',', altsEnd - p);
        const char *entryEnd = comma ? comma : altsEnd;
        size_t len = entryEnd - p;
        bool found = !len;
        const char *o = other;
        while (!found && o < otherEnd)
        {
            const char *oComma = (const char *)memchr(o, ',', otherEnd - o);
            const char *oEnd = oComma ? oComma : otherEnd;
            found = ((size_t)(oEnd - o) == len && !strncasecmp(o, p, len));
            o = oEnd + 1;
        }
        if (!found)
            return false;
        p = entryEnd + 1;
    }
    return true;
}


/* Compares two Le_Alt values as sets, ignoring order and case. */
static bool same_alts(const char *alts1, const char *alts2)
{
    if (!strcmp(alts1, "no"))
        alts1 = "";
    if (!strcmp(alts2, "no"))
        alts2 = "";
    return alts_subset(alts1, alts2) && alts_subset(alts2, alts1);
}


int AcmeCertMap::runAcme(char *acmeFile, AcmeCert *cert, const char **aliases,
                         int numAliases)
{
    const char *argv[14 + 2 * numAliases];
    argv[0] = acmeFile;
    argv[1] = cert->getRenew() ? "--renew" : "--issue";
    argv[2] = "-d";
    argv[3] = cert->getDomain();
    int index = 4;
    if (cert->getDns())
    {
        // A renewal with no vhost API uses the one acme.sh saved.
        if (cert->getDnsApi())
        {
            argv[index++] = "--dns";
            argv[index++] = cert->getDnsApi();
        }
    }
    else if (!cert->getSaved())
    {
        argv[index++] = "--stateless";
    }
    // A cert only a certificate setting uses is renewed as acme.sh saved it,
    // which may be through a stored DNS hook: no validation flag is sent.
    for (const char **alias = aliases, **aliasEnd = aliases + numAliases;
         alias < aliasEnd; ++alias)
    {
        argv[index++] = "-d";
        argv[index++] = *alias;
    }
    // Only a renewal, or a renewal issued again, sets force.
    if (cert->getForce())
        argv[index++] = "--force";
    // acme.sh --renew keeps the saved Le_Keylength: requestCert() rewrites it.
    if (!cert->getRenew())
    {
        argv[index++] = "--keylength";
        argv[index++] = ACME_KEY_LENGTH;
    }
    argv[index++] = "--server";
    argv[index++] = UseAcme::getServer();
    // acme.sh --debug prints the provider settings.
    bool sensitive = cert->getDns() || cert->getSaved();
    if (!sensitive && log4cxx::Level::isEnabled( log4cxx::Level::DEBUG ))
        argv[index++] = "--debug";
    argv[index] = NULL;
    char desc[MAX_PATH_LEN];
    snprintf(desc, sizeof(desc), "%s certificate for %s",
             cert->getRenew() ? "Renew" : "Create", cert->getDomain());
    return acmeRequest(acmeFile, desc, (char *const*)argv, cert->getDnsEnv(),
                       sensitive);
}


/* acme.sh writes a new domain key, and a CSR for it, before the CA validates
 * the names, and the server loads the key and cert from its cert dir.  A
 * failed run that changes the key would leave the old cert with a key that
 * does not match it, so the current key and CSR are set aside first and put
 * back if the run fails. */
enum KeyFilesOp
{
    KEY_FILES_ASIDE,
    KEY_FILES_RESTORE,
    KEY_FILES_DISCARD
};


static bool key_files(char *configDir, const char *domain, KeyFilesOp op)
{
    static const char *const s_exts[] = { "key", "csr" };
    char domainDir[MAX_PATH_LEN / 2], file[MAX_PATH_LEN], prev[MAX_PATH_LEN];
    UseAcme::getDomainDirName(configDir, domain, domainDir, sizeof(domainDir));
    bool ok = true;
    for (const char *const *ext = s_exts,
         *const *extEnd = s_exts + sizeof(s_exts) / sizeof(s_exts[0]);
         ext < extEnd; ++ext)
    {
        snprintf(file, sizeof(file), "%s/%s.%s", domainDir,
                 UseAcme::getFileDomain(domain), *ext);
        snprintf(prev, sizeof(prev), "%s%s", file, ACME_KEY_PREV_SUFFIX);
        int ret;
        if (op == KEY_FILES_ASIDE)
            ret = rename(file, prev);
        else if (op == KEY_FILES_RESTORE)
            ret = rename(prev, file);
        else
            ret = unlink(prev);
        // A cert dir may have no CSR.
        if (ret && errno != ENOENT)
        {
            LS_ERROR("[ACME] Unable to %s %s: %s\n",
                     op == KEY_FILES_ASIDE ? "set aside"
                     : op == KEY_FILES_RESTORE ? "restore" : "remove",
                     op == KEY_FILES_ASIDE ? file : prev, strerror(errno));
            ok = false;
        }
    }
    return ok;
}


/* Runs in the per-cert child, after the listeners are up, so optional aliases
 * can be probed.  Returns 0 on success, ACME_CERT_UNCHANGED when a conditional
 * renewal has nothing to add, or 1 on failure. */
int AcmeCertMap::requestCert(char *acmeFile, char *configDir, AcmeCert *cert)
{
    AcmeAliasMap *aliasMap = cert->getAcmeAliasMap();
    const char *aliases[aliasMap->size() + 1];
    int numAliases = 0, numOptional = 0;
    // Required aliases go first so the optional ones can be dropped off the end.
    for (AcmeAliasMap::iterator it = aliasMap->begin(); it != aliasMap->end();
         it = aliasMap->next(it))
    {
        if (!it.second()->getOptional() || cert->getWildcard())
            aliases[numAliases++] = it.first();
    }
    for (AcmeAliasMap::iterator it = aliasMap->begin();
         !cert->getWildcard() && it != aliasMap->end(); it = aliasMap->next(it))
    {
        if (!it.second()->getOptional())
            continue;
        // dns-01 needs no reachable name: the optional names left are the
        // ones the cert has, which stay.
        if (cert->getDns() || probe_alias(it.first()))
        {
            if (!cert->getDns())
                LS_NOTICE("[ACME] Optional domain %s is reachable, it will be included in the cert for %s\n",
                          it.first(), cert->getDomain());
            aliases[numAliases++] = it.first();
            numOptional++;
        }
        else
            LS_NOTICE("[ACME] Optional domain %s is not reachable, it will be left out of the cert for %s\n",
                      it.first(), cert->getDomain());
    }
    // acme.sh --renew takes the aliases from Le_Alt and ignores -d.
    char confFile[MAX_PATH_LEN], alts[MAX_PATH_LEN], newAlts[MAX_PATH_LEN],
         webroot[MAX_PATH_LEN], keylength[MAX_PATH_LEN];
    bool haveAlts = false, migrated = false, rekey = false, keyAside = false;
    if (cert->getRenew())
    {
        FILE *fp = UseAcme::openConfFile(configDir, cert->getDomain(), confFile);
        if (!fp)
            return 1;
        if (!(haveAlts = UseAcme::getAlt(fp, alts, sizeof(alts))))
            alts[0] = 0;
        rewind(fp);
        if (!UseAcme::getWebroot(fp, webroot, sizeof(webroot)))
            webroot[0] = 0;
        rewind(fp);
        UseAcme::getKeylength(fp, keylength, sizeof(keylength));
        fclose(fp);
        // acme.sh --renew keeps the saved key type: an older one is replaced.
        rekey = strcmp(keylength, ACME_KEY_LENGTH) != 0;
        if (!build_alts(aliases, numAliases, newAlts, sizeof(newAlts)))
        {
            LS_ERROR("[ACME] Exceeded string length in alias entries for %s\n", cert->getDomain());
            return 1;
        }
        if (same_alts(alts, newAlts))
        {
            if (cert->getIfChanged() && !rekey)
            {
                LS_NOTICE("[ACME] Domains for %s are unchanged, the cert will not be renewed\n",
                          cert->getDomain());
                return ACME_CERT_UNCHANGED;
            }
        }
        else if (!UseAcme::writeAlt(confFile, newAlts))
            return 1;
        /* acme.sh --renew also keeps the validation saved in Le_Webroot and
         * ignores --dns and --stateless, so a cert that changes how it is
         * validated (a wildcard added to an HTTP-01 cert, or removed from a
         * DNS-01 one) must be issued again.  A wildcard with no vhost API
         * keeps what acme.sh saved, as does a cert only a certificate
         * setting uses. */
        const char *validation = cert->getDns() ? cert->getDnsApi()
                                                : "stateless";
        if (!cert->getSaved() && validation && webroot[0]
            && strcmp(webroot, validation))
        {
            LS_NOTICE("[ACME] Cert for %s changes validation from %s to %s, issue it again\n",
                      cert->getDomain(), webroot, validation);
            cert->setRenew(false);
            cert->setForce(true);
            migrated = true;
        }
        if (rekey)
        {
            LS_NOTICE("[ACME] Cert for %s has key type %s, renew it with %s\n",
                      cert->getDomain(), keylength[0] ? keylength : "2048",
                      ACME_KEY_LENGTH);
            cert->setForce(true);
        }
        // --issue --force writes a new key, as --renew does for a new type.
        if (rekey || migrated)
        {
            keyAside = key_files(configDir, cert->getDomain(), KEY_FILES_ASIDE);
            if (!keyAside)
                key_files(configDir, cert->getDomain(), KEY_FILES_RESTORE);
            // An --issue saves the new type itself.
            else if (rekey && cert->getRenew()
                     && !UseAcme::writeKeylength(confFile, ACME_KEY_LENGTH))
            {
                key_files(configDir, cert->getDomain(), KEY_FILES_RESTORE);
                keyAside = false;
            }
        }
    }
    if ((!(rekey || migrated) || keyAside)
        && runAcme(acmeFile, cert, aliases, numAliases) == 0)
    {
        if (keyAside)
            key_files(configDir, cert->getDomain(), KEY_FILES_DISCARD);
        return 0;
    }
    // A still valid cert keeps serving; its optional names wait for next time.
    if (numOptional && !cert->getIfChanged() && (!(rekey || migrated) || keyAside))
    {
        numAliases -= numOptional;
        LS_NOTICE("[ACME] Retry the cert for %s without the optional domains\n",
                  cert->getDomain());
        if ((!cert->getRenew()
             || (build_alts(aliases, numAliases, newAlts, sizeof(newAlts))
                 && UseAcme::writeAlt(confFile, newAlts)))
            && runAcme(acmeFile, cert, aliases, numAliases) == 0)
        {
            if (keyAside)
                key_files(configDir, cert->getDomain(), KEY_FILES_DISCARD);
            return 0;
        }
    }
    /* Le_Alt was rewritten above, and acme.sh saves the new names before it
     * validates them.  Left that way, the next start would find the names
     * unchanged and not try again until the scheduled renewal, so put back
     * the names the current cert has. */
    if (haveAlts)
    {
        LS_NOTICE("[ACME] Cert for %s failed, keep its previous domains: %s\n",
                  cert->getDomain(), alts);
        if (!UseAcme::writeAlt(confFile, alts))
            LS_ERROR("[ACME] Unable to restore the previous domains of %s\n",
                     cert->getDomain());
    }
    // acme.sh saves the new validation before it tries it, too.
    if (migrated)
    {
        LS_NOTICE("[ACME] Cert for %s failed, keep its previous validation: %s\n",
                  cert->getDomain(), webroot);
        if (!UseAcme::writeWebroot(confFile, webroot))
            LS_ERROR("[ACME] Unable to restore the previous validation of %s\n",
                     cert->getDomain());
    }
    // The cert left in place needs the key it was issued for.
    if (keyAside)
    {
        LS_NOTICE("[ACME] Cert for %s failed, keep its previous key: %s\n",
                  cert->getDomain(), keylength[0] ? keylength : "2048");
        if (!key_files(configDir, cert->getDomain(), KEY_FILES_RESTORE)
            || !UseAcme::writeKeylength(confFile, keylength))
            LS_ERROR("[ACME] Unable to restore the previous key of %s\n",
                     cert->getDomain());
    }
    return 1;
}


void AcmeCertMap::processCerts(char *acmeDir, char *configDir)
{
    char acmeFile[MAX_PATH_LEN];
    snprintf(acmeFile, sizeof(acmeFile), "%s/acme.sh", acmeDir);
    for (AcmeCertMap::iterator it = begin(); it != end(); it = next(it))
    {
        AcmeCert *cert = it.second();
        LS_DBG("[ACME] Process cert %s, %ld aliases\n", cert->getDomain(), cert->getAcmeAliasMap()->size());
        pid_t pid = fork();
        if (pid == -1)
        {
            LS_ERROR("[ACME] Cert fork1 failed %s\n", strerror(errno));
            exit(1);
        }
        if (pid == 0)
            exit(requestCert(acmeFile, configDir, cert)); // Result reported
    }
    int ok = 0, failed = 0, unchanged = 0, status;
    pid_t pid;
    while ((pid = waitpid(-1, &status, 0)))
    {
        if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
            ok++;
        else if (WIFEXITED(status) && WEXITSTATUS(status) == ACME_CERT_UNCHANGED)
            unchanged++;
        else
            failed++;
        if (ok + failed + unchanged >= (int)size())
            break;
    }
    if (unchanged)
        LS_NOTICE("[ACME] %d certs succeeded, %d certs failed and %d certs were unchanged\n",
                  ok, failed, unchanged);
    else
        LS_NOTICE("[ACME] %d certs succeeded and %d certs failed\n", ok, failed);
    /* The startup run and the daily renewal both fork from the watchdog,
     * which loads a cert's files only when it reads the configuration. */
    if (ok)
        restartServer("to apply new certs");
    exit(ok ? 0 : 1);
}


void AcmeCertMap::restartServer(const char *why)
{
    int mainPid = MainServerConfig::getInstance().getWatchDogPid();
    // Once the server has stopped, its pid may belong to another process.
    if (getppid() != mainPid)
        LS_NOTICE("[ACME] The server that started this run (pid %d) is gone, "
                  "skip the graceful restart\n", mainPid);
    else
    {
        LS_NOTICE("[ACME] Doing graceful restart %s\n", why);
        kill(mainPid, SIGUSR1);
    }
}


bool AcmeCertMap::isRunning(char *configDir)
{
    if (m_pidRunning > 0)
    {
        LS_DBG("[ACME] AcmeCertMap::isRunning %d\n", m_pidRunning);
        int status = 0;
        pid_t pid = waitpid(m_pidRunning, &status, WNOHANG);
        if (pid == -1)
            LS_DBG("[ACME] Error in waitpid: %s\n", strerror(errno));
        else if (pid == 0)
        {
            LS_DBG("[ACME] Process %d still running?\n", m_pidRunning);
            return true;
        }
        m_pidRunning = -1;
        for (AcmeCertMap::iterator it = begin(); it != end(); it = next(it))
        {
            LS_DBG("[ACME] Finishing up read using domain: %s\n", it.first());
            UseAcmeMap::iterator useAcmeIt = UseAcmeMap::getInstance().find(it.first());
            if (useAcmeIt == UseAcmeMap::getInstance().end())
                LS_DBG("[ACME] Not able to find domain!\n");
            else
            {
                UseAcme *useAcme = useAcmeIt.second();
                useAcme->rereadRenewal(configDir);
            }
            AcmeVHostMap::getInstance().removeAcmeCertAll(it.second());
        }
        finished();
    }
    return false;
}


const char *UseAcme::getFileDomain(const char *domain)
{
    return domain;
}


char *UseAcme::getDomainDirNameOnly(const char *domain, char dir[], 
                                    size_t dirlen)
{
    snprintf(dir, dirlen, "%s_ecc", getFileDomain(domain));
    return dir;
}


char *UseAcme::getDomainDir(char *configDir, char dir[], size_t dirlen)
{
    snprintf(dir, dirlen, "%s/certs", configDir);
    return dir;
}


char *UseAcme::getDomainDirName(char *configDir, const char *domain, char dir[], 
                                size_t dirlen)
{
    char dironly[dirlen / 2];
    snprintf(dir, dirlen, "%s/certs/%s", configDir, 
             getDomainDirNameOnly(domain, dironly, sizeof(dironly)));
    return dir;
}


UseAcme *UseAcme::addDomain(char *configDir, const char *domain, const char *vhostName, 
                            bool vhostOk, const char *pAddr, AcmeAliasMap **acmeAliasMap, 
                            AcmeCert **ppAcmeCert)
{
    LS_DBG("[ACME] addDomain: %s, vhost: %s\n", domain, vhostName);
    const char *wildcard = strchr(domain, '*');
    *ppAcmeCert = NULL;
    if (wildcard)
    {
        LS_NOTICE("[ACME] Certs: It is unsupported to have the primary domain be a wildcard domain, specify the non-wildcard entry as the primary\n");
        return NULL;
    }
    char domainDir[MAX_PATH_LEN];
    getDomainDirName(configDir, getFileDomain(domain), domainDir, MAX_PATH_LEN);
    char acmeKey[MAX_PATH_LEN * 2], acmeCert[MAX_PATH_LEN * 2], ca[MAX_PATH_LEN];
    snprintf(acmeKey, sizeof(acmeKey), "%s/%s.key", domainDir, getFileDomain(domain));
    snprintf(acmeCert, sizeof(acmeCert), "%s/%s.cer", domainDir, getFileDomain(domain));
    if (access(acmeKey, 0) || access(acmeCert, 0))
    {
        LS_DBG("[ACME] Issue finding %s or %s dir: %d, key: %d cert: %d\n", acmeKey, acmeCert,
               access(domainDir, 0), access(acmeKey, 0), access(acmeCert, 0));
        AcmeCert *acmeCert = AcmeCertMap::getInstance().doQueue(vhostName, domain, vhostOk, pAddr);
        if (acmeCert)
        { 
            *acmeAliasMap = acmeCert->getAcmeAliasMap();
            *ppAcmeCert = acmeCert;
            return NULL;
        }
    }
    LS_DBG("[ACME] Found domain %s in acme dir, addr: %s\n", domain, pAddr);
    UseAcme *useAcme = new UseAcme();
    if (!useAcme)
    {
        LS_ERROR("[ACME] Unable to allocate Acme class");
        return NULL;
    }
    useAcme->setDomain(domain);
    useAcme->m_certPath = domainDir;
    useAcme->m_key = acmeKey;
    // Prefer the full chain (leaf + intermediates) when acme.sh has written
    // one, since the ACME path does not load a separate CA chain file.
    // Serving the bare leaf "<domain>.cer" otherwise makes clients fail with
    // "unable to get local issuer certificate".  Fall back to the leaf when no
    // fullchain.cer is present so existing setups keep working.
    char fullchain[MAX_PATH_LEN * 2];
    snprintf(fullchain, sizeof(fullchain), "%s/fullchain.cer", domainDir);
    if (access(fullchain, 0) == 0)
        useAcme->m_cert = fullchain;
    else
        useAcme->m_cert = acmeCert;
    useAcme->m_vhost = vhostName;
    useAcme->m_addr = pAddr;
    useAcme->m_vhostOk = vhostOk;
    snprintf(ca, sizeof(ca), "%s/ca.cer", domainDir);
    useAcme->m_CA = ca;
    *acmeAliasMap = useAcme->getAcmeAliasMap();
    return useAcme;
}


bool UseAcme::acmeInstalled(char acmeDir[], char configDir[], int dirlen)
{
    static bool s_testedInstalled = false;
    static bool s_installed = false;
    char lacmeDir[MAX_PATH_LEN];

    if (!acmeDir)
        acmeDir = lacmeDir;
    else
        snprintf(configDir, dirlen, "%s/conf/cert/acme", MainServerConfig::getInstance().getServerRoot());
    snprintf(acmeDir, dirlen, "%s/acme", MainServerConfig::getInstance().getServerRoot());
    if (s_testedInstalled)
        return s_installed;
    s_testedInstalled = true;
    if (access(acmeDir, 0))
        return false;
    char serverFile[MAX_PATH_LEN];
    snprintf(serverFile, sizeof(serverFile), "%s/server.conf", configDir);
    FILE *fp = nio_fopen_for_read(serverFile);
    if (!fp)
    {
        LS_DBG("[ACME] Cert server file %s: %s\n", serverFile, strerror(errno));
        return false;
    }
    char line[MAX_PATH_LEN];
    if (fgets(line, sizeof(line) - 1, fp))
    {
        s_server = strdup(line);
        int len = strlen(line);
        if (!s_server || !len)
        {
            LS_DBG("[ACME] Cert server can't be found\n");
            fclose(fp);
            return false;
        }
        if (s_server[len - 1] == '\n')
            s_server[len - 1] = 0;
        LS_DBG("[ACME] Set server to be: %s\n", getServer());
    }
    else 
    {
        LS_DBG("[ACME] Unable to read cert server: %s\n", strerror(errno));
        fclose(fp);
        return false;
    }
    fclose(fp);
    s_installed = true;
    return true;
}


void UseAcme::failMap(const char *vhost, UseAcme **useAcme,
                      AcmeCert **acmeCert, UseAcme **firstUseAcme,
                      UseAcme **useAcmeMap)
{
    if (*acmeCert)
    {
        // Another vhost may have queued the same cert.
        AcmeVHostMap::getInstance().removeAcmeCert(vhost, *acmeCert);
        AcmeCertMap::getInstance().releaseCert(vhost, *acmeCert);
        *acmeCert = NULL;
    }
    else if (*useAcme)
    {
        UseAcmeMap::getInstance().removeUseAcme(*useAcme);
        AcmeVHostMap::getInstance().removeUseAcme(*useAcme);
        delete *useAcme;
        if (*useAcme == *useAcmeMap)
            *useAcmeMap = NULL;
        if (*useAcme == *firstUseAcme)
            *firstUseAcme = NULL;
        *useAcme = NULL;
    }
}


bool UseAcme::isWwwAlias(const char *alias, const char *primary)
{
    return !strncasecmp(alias, "www.", 4) && !strcasecmp(&alias[4], primary);
}


/* Like the ols-docker-env acme.sh script, also cover www.<primary> when it
 * resolves.  The cert child probes it and leaves it out if it is unreachable. */
void UseAcme::addWwwAlias(AcmeAliasMap *acmeAliasMap, const char *primary,
                          bool wildcard, const char *pAddr, const char *vhost)
{
    if (wildcard || !strncasecmp(primary, "www.", 4))
        return;
    for (AcmeAliasMap::iterator it = acmeAliasMap->begin();
         it != acmeAliasMap->end(); it = acmeAliasMap->next(it))
    {
        if (it.second()->getOptional())
        {
            // www.<primary> is already listed
            if (vhost)
                it.second()->addVhost(vhost);
            return;
        }
    }
    char www[MAX_PATH_LEN];
    if (snprintf(www, sizeof(www), "www.%s", primary) >= (int)sizeof(www))
        return;
    if (!AcmeCertMap::getInstance().validateDomain(getFileDomain(www), pAddr))
    {
        LS_DBG("[ACME] %s does not resolve, it will not be added to the cert for %s\n",
               www, primary);
        return;
    }
    acmeAliasMap->addAlias(primary, www, true, vhost);
}


char *UseAcme::getDomainFromDomains(const char *vhost, const char **domains, 
                                    char *domain, size_t domain_len)
{
    LS_DBG("[ACME] Look for domains in %s\n", *domains);
    size_t sz = strspn(*domains, " \t,");
    (*domains) += sz;
    if (!**domains)
        return NULL;
    const char *sep = strpbrk(*domains, " \t,");
    if (sep)
    {
        memcpy(domain, *domains, sep - *domains);
        domain[sep - *domains] = 0;
        *domains = sep;
    }
    else 
    {
        int len = strlen(*domains);
        strncpy(domain, *domains, domain_len - 1);
        *domains += len;
    }
    if (domain[0] == '*' && domain[1] == 0)
    {
        LS_DBG("[ACME] For the purposes of certs, a '*' domain is the vhost name\n");
        strncpy(domain, vhost, domain_len);
    }
    LS_DBG("[ACME] Domain: %s\n", domain);
    return domain;
}


bool UseAcme::processDomains(char *configDir, const char *vhost, bool vhostOk,
                             const char *domains, const char *pAddr,
                             UseAcme **firstUseAcme, UseAcme **useAcmeMap)
{
    UseAcme *useAcme = NULL;
    AcmeAliasMap *acmeAliasMap = NULL;
    AcmeCert *acmeCert = NULL;
    LS_DBG("processDomains: vhost: %s\n", vhost);
    while (*domains)
    {
        char domain[MAX_PATH_LEN];
        if (!getDomainFromDomains(vhost, &domains, domain, sizeof(domain)))
            break;
        const char *primary = useAcme ? useAcme->getDomain()
                            : acmeCert ? acmeCert->getDomain() : NULL;
        bool optional = acmeAliasMap && primary && isWwwAlias(domain, primary);
        if (!AcmeCertMap::getInstance().validateDomain(UseAcme::getFileDomain(domain), pAddr))
        {
            /* A name with no address of this listener's family is left to a
             * listener of the other family.  Only say so quietly where this
             * listener had nothing of it to drop. */
            bool quiet = (optional || (!useAcme && !acmeCert))
                && AcmeCertMap::getInstance().resolvesInOtherFamily(
                       UseAcme::getFileDomain(domain), pAddr);
            if (quiet)
                LS_DBG("[ACME] %s has no address of the family of listener %s\n",
                       domain, pAddr);
            if (optional)
            {
                if (!quiet)
                    LS_NOTICE("[ACME] Could not validate optional domain: %s, it will be left out of the cert for %s\n",
                              domain, primary);
                continue;
            }
            // A failed lookup may be temporary: keep any cert issued before.
            UseAcmeMap::getInstance().addFailed(primary ? primary : domain);
            if (!quiet && !acmeAliasMap)
                LS_NOTICE("[ACME] Could not validate domain: %s a cert will not be generated.\n", domain);
            else if (!quiet)
                LS_NOTICE("[ACME] Could not validate domain: %s. None of the certs %s will be generated\n", domain, vhost);
            failMap(vhost, &useAcme, &acmeCert, firstUseAcme, useAcmeMap);
            break;
        }
        if (!acmeAliasMap)
        {
            useAcme = addDomain(configDir, domain, vhost, vhostOk, pAddr, 
                                &acmeAliasMap, &acmeCert);
            if (useAcme)
            {
                LS_DBG("processDomains:addDomain, useAcme found: %s\n", useAcme->getVhost());
                if (!*firstUseAcme)
                    *firstUseAcme = useAcme;
                if (!*useAcmeMap) 
                    *useAcmeMap = useAcme;
            }
            else if (!acmeCert)
            {
                LS_DBG("processDomains:addDomain, no acmeCert");
                break;
            }
            else
                LS_DBG("processDomains:addDomain, HAVE acmeCert vhost: %s, acmeCert: %s, domain: %s\n", vhost, acmeCert->getVhost(), acmeCert->getDomain());
        }
        else 
        {   
            if ((useAcme && useAcme->getWildcard()) ||
                (acmeCert && acmeCert->getWildcard()))
            {
                LS_NOTICE("[ACME] It is invalid to use a wildcard domain and some other domain other than the primary: %s\n", 
                          useAcme ? useAcme->getDomain() : acmeCert->getDomain());
                // A settings mistake must not revoke the cert issued before.
                UseAcmeMap::getInstance().addFailed(primary);
                failMap(vhost, &useAcme, &acmeCert, firstUseAcme, useAcmeMap);
                break;
            }
            // A queued cert records who asked, in case that vhost lets go.
            AcmeAlias *acmeAlias = acmeAliasMap->addAlias(primary, domain,
                                    optional, acmeCert ? vhost : NULL);
            if (!acmeAlias)
            {
                UseAcmeMap::getInstance().addFailed(primary);
                failMap(vhost, &useAcme, &acmeCert, firstUseAcme, useAcmeMap);
                break;
            }
            acmeAlias->setExplicit(true);
            if (*domain == '*')
            {
                if (useAcme)
                    useAcme->setWildcard(true);
                else if (acmeCert)
                    acmeCert->setWildcard(true);
            }
        }
    }
    // acmeAliasMap is only valid while useAcme or acmeCert is.
    if (useAcme)
        addWwwAlias(acmeAliasMap, useAcme->getDomain(), useAcme->getWildcard(),
                    pAddr, NULL);
    else if (acmeCert)
        addWwwAlias(acmeAliasMap, acmeCert->getDomain(), acmeCert->getWildcard(),
                    pAddr, vhost);
    if (useAcme)
    {
        UseAcme *lastUseAcme = useAcme;
        useAcme = validateAcme(configDir, useAcme);
        if (!useAcme)
        {
            if (*firstUseAcme == lastUseAcme)
                *firstUseAcme = NULL;
            if (*useAcmeMap == lastUseAcme)
                *useAcmeMap = NULL;
        }
    }
    return true;
}


bool UseAcme::processMap(char *configDir, const char *map, const char *pAddr, 
                         UseAcme **firstUseAcme, UseAcme **useAcmeMap)
{
    LS_DBG("  -> %s\n", map);
    char vhostName[MAX_PATH_LEN];
    const char *vhost = strchr(map, ' ');
    if (vhost)
    {
        memcpy(vhostName, map, vhost - map);
        vhostName[vhost - map] = 0;
        const char *domains = vhost;
        processDomains(configDir, vhostName, false, domains, pAddr, 
                       firstUseAcme, useAcmeMap);
    }
    return true;
}


UseAcme *UseAcme::acmeFound(const XmlNode *pNode, const char *pAddr)
{
    char acmeDir[MAX_PATH_LEN], configDir[MAX_PATH_LEN];
    if (!acmeInstalled(acmeDir, configDir, sizeof(configDir)))
        return NULL;
    XmlNodeList list;
    pNode->getAllChildren(list);
    LS_DBG("[ACME] Check all maps for %s\n", pNode->getValue());
    UseAcme *firstUseAcme = NULL;

    for (XmlNodeList::iterator it = list.begin(); it != list.end(); it++)
    {
        LS_DBG("[ACME] Is %p map: %s\n", *it, (*it)->getName());
        UseAcme *useAcmeMap = NULL;
        if ((*it)->getName() && strcasecmp((*it)->getName(), "map") == 0)
        {
            const char *map = (*it)->getValue();
            if (!processMap(configDir, map, pAddr, &firstUseAcme, &useAcmeMap))
                return NULL;
        }
        if (useAcmeMap)
        {
            LS_DBG("[ACME] acmeFound found domain %s for vhost: %s, addr: %s\n", 
                   useAcmeMap->getDomain(), useAcmeMap->getVhost(), pAddr);
            UseAcmeMap::getInstance().insert(useAcmeMap->getDomain(), useAcmeMap);
            AcmeVHostMap::getInstance().insertUseAcme(useAcmeMap);
        }
    }
    return firstUseAcme;
}


UseAcme *UseAcme::vhostActivate(HttpVHost *vhost)
{
    // m_acme: 0 = unset, 1 = on, 2 = explicit off. An explicit off must win
    // even when global AutoCert is ON, so never activate when getAcme()==2.
    bool activate = HttpServerConfig::getInstance().getAcme() != HttpServerConfig::ACME_DISABLED &&
                    vhost && vhost->getAcme() != 2 &&
                    (HttpServerConfig::getInstance().getAcme() == HttpServerConfig::ACME_ON ||
                     vhost->getAcme() == 1);
    if (activate && vhost && vhost->getFileSsl())
    {
        LS_DBG("[ACME] vhost using file Ssl!\n");
        activate = false;
    }
    else if (activate && !vhost->isEnabled())
    {
        LS_INFO("[ACME] %s not enabled; don't activate", vhost->getName());
        activate = false;
    }
    LS_DBG("[ACME] UseAcme::vhostActivate: %s %s activate\n", vhost->getName(), 
           activate ? "DO" : "DO NOT");
    UseAcme *useAcme = NULL;
    AcmeVHostMap::iterator it = AcmeVHostMap::getInstance().find(vhost->getName());
    if (it == AcmeVHostMap::getInstance().end())
    {
        if (activate)
            LS_INFO("[ACME] VHost: %s will not have a certificate created for it.  Make sure it has no cert files defined for it and VHost ACME enabled", vhost->getName());
        else
            LS_DBG("[ACME] Don't activate VHost %s not enabled\n", vhost->getName());
        return NULL;
    }
    AcmeLists *acmeLists = it.second();
    if (!activate)
    {
        LS_DBG("[ACME] Deep delete, remove %s\n", vhost->getName());
        AcmeVHostMap::getInstance().remove(vhost->getName());
        LS_DBG("[ACME] Deep delete, delete UseAcme\n");
        while (acmeLists->getUseAcmeList()->size())
        {
            UseAcme *useAcme = acmeLists->getUseAcmeList()->pop_back();
            LS_DBG("[ACME] Deleting UseAcme: vhost: %s, domain: %s\n", useAcme->getVhost(), useAcme->getDomain());
            UseAcmeMap::getInstance().removeUseAcme(useAcme);
            delete useAcme;
        }
        LS_DBG("[ACME] Deep delete, delete AcmeCert\n");
        while (acmeLists->getAcmeCertList()->size())
        {
            AcmeCert *acmeCert = acmeLists->getAcmeCertList()->pop_back();
            LS_DBG("[ACME] Release AcmeCert %p: vhost: %s, domain: %s\n", acmeCert, vhost->getName(), acmeCert->getDomain());
            AcmeCertMap::getInstance().releaseCert(vhost->getName(), acmeCert);
        }
        LS_DBG("[ACME] Deep delete, remove acmeLists\n");
        delete acmeLists;
        LS_DBG("[ACME] Deep delete, Done\n");
    }
    else
    {
        // Kept so the certs of every vhost are reconciled once all are known.
        acmeLists->getChallenge()->set(vhost->getAcmeChallenge(),
                                       vhost->getAcmeApi(), vhost->getAcmeEnv());
        for (UseAcmeList::iterator itl = acmeLists->getUseAcmeList()->begin();
             itl != acmeLists->getUseAcmeList()->end(); itl++)
        {
            useAcme = *itl;
            if (useAcme->getSslContext())
            {
                LS_DBG("[ACME] Activate SSL cert %p from %s\n", 
                       useAcme->getSslContext(), useAcme->getDomain());
                vhost->setParentSsl(1);
                vhost->setSslContext(useAcme->getSslContext());
                break;
            }
            else
            {
                LS_DBG("[ACME] No SSL cert found, try to create one!\n");
                vhost->setSslContext(ConfigCtx::getCurConfigCtx()->justSSLContext(
                    NULL, useAcme->getAddr(), NULL, useAcme));
            }
        }
        for (AcmeCertList::iterator ita = acmeLists->getAcmeCertList()->begin();
             ita != acmeLists->getAcmeCertList()->end();)
        {
            AcmeCert *acmeCert = *ita;
            if (!acmeCert)
                break;
            if (acmeCert->getWildcard())
            {
                if (!vhost->getAcmeApi() || !vhost->getAcmeEnv())
                {
                    LS_NOTICE("[ACME] Certs: You must specify a VHost api to use a wildcard cert, %s for %s ignored\n", 
                              vhost->getName(), acmeCert->getDomain());
                    // erase() moves the last entry into this slot, so the
                    // loop checks the slot again.
                    ita = acmeLists->getAcmeCertList()->erase(ita);
                    AcmeCertMap::getInstance().releaseCert(vhost->getName(),
                                                           acmeCert);
                }
                else
                {
                    LS_DBG("[ACME] Activate vhost %s wildcard cert\n", vhost->getName());
                    acmeCert->setDnsApi(vhost->getAcmeApi());
                    acmeCert->setDnsEnv(vhost->getAcmeEnv());
                    ita++;
                }
            }
            else
                ita++;
        }
    }
    return useAcme;
}


void UseAcme::setSslContext(SslContext *sslContext)
{   
    m_sslContext = sslContext; 
}


UseAcme *UseAcme::acmeVhost(HttpVHost *vhost, const char *domain, 
                            const char *aliases, const char *pAddr)
{
    char acmeDir[MAX_PATH_LEN], configDir[MAX_PATH_LEN];
    if (!acmeInstalled(acmeDir, configDir, sizeof(configDir)))
        return NULL;
    UseAcmeMap::iterator itu = UseAcmeMap::getInstance().find(domain);
    LS_DBG("[ACME] acmeVhost For domain %s found vhost %s\n", domain, vhost->getName());
    if (itu != UseAcmeMap::getInstance().end())
    {
        LS_NOTICE("[ACME] Specified ACME for domain %s in VH %s, use that entry\n",
                  domain, vhost->getName());
        // The vhost uses a cert it holds no entry for: its validation
        // setting still has to agree with the other vhosts'.
        AcmeVHostMap::getInstance().claimDomain(vhost->getName(), domain);
        return itu.second();
    }
    AcmeCertMap::iterator itc = AcmeCertMap::getInstance().find(domain);
    if (itc != AcmeCertMap::getInstance().end()) 
    {
        LS_NOTICE("[ACME] Specified ACME for domain %s in VH %s create from that entry\n",
                  domain, vhost->getName());
        // The vhosts that listed the queued cert keep a claim to it, so the
        // new one is still reconciled with what they ask for.
        AcmeVHostMap &vhostMap = AcmeVHostMap::getInstance();
        StringList holders;
        for (AcmeVHostMap::iterator itv = vhostMap.begin();
             itv != vhostMap.end(); itv = vhostMap.next(itv))
        {
            AcmeCertList *list = itv.second()->getAcmeCertList();
            for (AcmeCertList::iterator it = list->begin(); it != list->end();
                 ++it)
            {
                if (*it == itc.second()
                    && strcmp(itv.second()->getVhost(), vhost->getName()))
                {
                    holders.add(itv.second()->getVhost());
                    break;
                }
            }
        }
        for (StringList::iterator it = holders.begin(); it != holders.end();
             ++it)
            vhostMap.claimDomain((*it)->c_str(), domain);
        AcmeCertMap::getInstance().deleteCert(itc.second());
    }

    char domains[MAX_PATH_LEN];
    snprintf(domains, sizeof(domains), "%s%s%s", domain, aliases ? "," : "",
             aliases ? aliases : "");
    UseAcme *firstUseAcme = NULL, *useAcmeMap = NULL;
    processDomains(configDir, vhost->getName(), true, domains, pAddr,
                   &firstUseAcme, &useAcmeMap);

    if (useAcmeMap)
    {
        LS_DBG("[ACME] acmeFound found domain %s for vhost: %s, addr: %s (vhost)\n", 
               useAcmeMap->getDomain(), useAcmeMap->getVhost(), pAddr);
        UseAcmeMap::getInstance().insert(useAcmeMap->getDomain(), useAcmeMap);
        AcmeVHostMap::getInstance().insertUseAcme(useAcmeMap);
        if (!useAcmeMap->getSslContext() && HttpServerConfig::getInstance().getAcme() == HttpServerConfig::ACME_OFF)
        {
            LS_DBG("[ACME] No existing SSL context, create it\n");
            ConfigCtx::getCurConfigCtx()->justSSLContext(NULL, pAddr, NULL, useAcmeMap);
        }
    }
    return firstUseAcme;
}


FILE *UseAcme::openConfFile(char *configDir, const char *domain, char *confFile)
{
    char domainDir[MAX_PATH_LEN / 2];
    LS_DBG("[ACME] openConfFile for %s\n", domain);
    snprintf(confFile, MAX_PATH_LEN, "%s/%s.conf", 
             getDomainDirName(configDir, domain, domainDir, sizeof(domainDir)),
             getFileDomain(domain));
    FILE *fp = nio_fopen_for_read(confFile);
    if (!fp)
        LS_ERROR("[ACME] Error opening domain configuration file: %s, %s\n", confFile, strerror(errno));
    return fp;
}


time_t UseAcme::findRenewal(FILE *fp)
{
    time_t renewal;
    char line[MAX_PATH_LEN];
    while (fgets(line, sizeof(line) - 1, fp))
    {
        if (!strncmp(line, "Le_NextRenewTime='", 18))
        {
            char *renewStr = &line[18];
            char *quote = strchr(renewStr, '\'');
            if (quote)
                *quote = 0;
            renewal = atol(renewStr);
            LS_DBG("Found Le_NextRenewTime: %lu\n", renewal);
            return renewal;
        }
    }
    LS_DBG("[ACME] Did not find Le_NextRenewTime\n");
    return 0;
}


/* Reads the quoted value of the domain conf entry that starts with prefix
 * (e.g. "Le_Alt='") from the current position of fp. */
static bool get_conf_value(FILE *fp, const char *prefix, char *value,
                           size_t valueLen)
{
    char line[MAX_PATH_LEN];
    size_t prefixLen = strlen(prefix);
    while (fgets(line, sizeof(line) - 1, fp))
    {
        if (strncmp(line, prefix, prefixLen))
            continue;
        size_t len = strcspn(&line[prefixLen], "'\n");
        if (len >= valueLen)
            len = valueLen - 1;
        memcpy(value, &line[prefixLen], len);
        value[len] = 0;
        LS_DBG("[ACME] Found %s%s'\n", prefix, value);
        return true;
    }
    return false;
}


bool UseAcme::getAlt(FILE *fp, char *alts, size_t altsLen)
{
    return get_conf_value(fp, "Le_Alt='", alts, altsLen);
}


bool UseAcme::getWebroot(FILE *fp, char *webroot, size_t webrootLen)
{
    return get_conf_value(fp, "Le_Webroot='", webroot, webrootLen);
}


/* Reads Le_Keylength; an empty value, or none, is acme.sh's RSA 2048. */
bool UseAcme::getKeylength(FILE *fp, char *keylength, size_t keylengthLen)
{
    if (get_conf_value(fp, "Le_Keylength='", keylength, keylengthLen))
        return true;
    keylength[0] = 0;
    return false;
}


/* Replaces the domain conf entry that starts with prefix (e.g. "Le_Alt='")
 * by prefix, value and a closing quote. */
static bool write_conf_value(const char *confFile, const char *prefix,
                             const char *value)
{
    size_t prefixLen = strlen(prefix);
    char line[MAX_PATH_LEN], confFile2[MAX_PATH_LEN];
    snprintf(confFile2, sizeof(confFile2), "%s.new", confFile);
    FILE *fpread = nio_fopen_for_read(confFile), *fpwrite = NULL;
    struct stat st;
    int copying = 0;
    if (!fpread)
        LS_ERROR("[ACME] Error reopening domain configuration file: %s, %s\n", confFile, strerror(errno));
    else if (!(fpwrite = fopen(confFile2, "w")))
        LS_ERROR("[ACME] Error opening alternate configuration file: %s: %s\n", confFile2, strerror(errno));
    else
    {
        // Keep the file writable by acme.sh, which runs as lsadm.
        if (!fstat(fileno(fpread), &st)
            && (fchmod(fileno(fpwrite), st.st_mode & 07777)
                || fchown(fileno(fpwrite), st.st_uid, st.st_gid)))
            LS_DBG("[ACME] Unable to keep the owner and mode of %s: %s\n",
                   confFile, strerror(errno));
        bool replaced = false, endsLine = true;
        while (fgets(line, sizeof(line) - 1, fpread))
        {
            if (!strncmp(line, prefix, prefixLen))
            {
                fprintf(fpwrite, "%s%s'\n", prefix, value);
                replaced = true;
                endsLine = true;
            }
            else
            {
                fputs(line, fpwrite);
                endsLine = line[strlen(line) - 1] == '\n';
            }
            copying = 1;
        }
        // A short read must not replace the file with a truncated copy.
        if (ferror(fpread))
        {
            LS_ERROR("[ACME] Error reading domain configuration file: %s\n", confFile);
            copying = 0;
        }
        // The entry may be missing: add it so the value is really saved.
        else if (copying && !replaced)
            fprintf(fpwrite, "%s%s%s'\n", endsLine ? "" : "\n", prefix, value);
    }
    if (fpwrite)
    {
        bool failed = ferror(fpwrite) != 0;
        if (fclose(fpwrite) || failed)
        {
            LS_ERROR("[ACME] Error writing alternate configuration file: %s: %s\n", confFile2, strerror(errno));
            copying = 0;
        }
    }
    if (fpread)
        fclose(fpread);
    if (copying && !rename(confFile2, confFile))
        return true;
    if (copying)
        LS_ERROR("[ACME] Error replacing domain configuration file: %s: %s\n", confFile, strerror(errno));
    if (fpwrite)
        unlink(confFile2);
    return false;
}


bool UseAcme::writeAlt(const char *confFile, const char *alts)
{
    LS_DBG("[ACME] New Le_Alt string: %s\n", alts);
    return write_conf_value(confFile, "Le_Alt='", alts);
}


bool UseAcme::writeWebroot(const char *confFile, const char *webroot)
{
    LS_DBG("[ACME] New Le_Webroot string: %s\n", webroot);
    return write_conf_value(confFile, "Le_Webroot='", webroot);
}


bool UseAcme::writeKeylength(const char *confFile, const char *keylength)
{
    LS_DBG("[ACME] New Le_Keylength string: %s\n", keylength);
    return write_conf_value(confFile, "Le_Keylength='", keylength);
}


UseAcme *UseAcme::validateAcme(char *configDir, UseAcme *useAcme)
{
    LS_DBG("[ACME] ValidateAcme for %s\n", useAcme->getDomain());
    FILE *fp;
    char confFile[MAX_PATH_LEN], alts[MAX_PATH_LEN];
    bool valid = false;
    if ((fp = openConfFile(configDir, useAcme->getDomain(), confFile)))
    {
        if (!(valid = getAlt(fp, alts, sizeof(alts))))
        {
            LS_NOTICE("[ACME] Missing Le_Alt entry in %s configuration file, invalid\n", useAcme->getDomain());
            fclose(fp);
        }
    }
    if (!valid)
    {
        // Keep the cert: only removing its domain from the settings revokes it.
        UseAcmeMap::getInstance().addFailed(useAcme->getDomain());
        UseAcmeMap::getInstance().removeUseAcme(useAcme);
        AcmeVHostMap::getInstance().removeUseAcme(useAcme);
        delete useAcme;
        return NULL;
    }
    AcmeAliasMap *aliasMap = useAcme->getAcmeAliasMap();
    AcmeAliasMap certAliases;   // Keys point into alts
    bool renew_cert = false, optional_missing = false;
    char *domain = alts, *altsEnd = alts + strlen(alts);
    if (!strcmp(alts, "no"))
        domain = altsEnd;
    while (domain < altsEnd)
    {
        char *comma = strchr(domain, ',');
        if (comma)
            *comma = 0;
        AcmeAliasMap::iterator itAlias = *domain ? aliasMap->find(domain)
                                                 : aliasMap->end();
        if (itAlias != aliasMap->end())
            itAlias.second()->setInCert(true);
        else if (*domain)
        {
            // A www alias the cert has is kept until a renewal probe fails.
            if (!useAcme->getWildcard() && isWwwAlias(domain, useAcme->getDomain()))
            {
                AcmeAlias *acmeAlias = aliasMap->addAlias(
                    useAcme->getDomain(), domain, true);
                if (acmeAlias)
                    acmeAlias->setInCert(true);
            }
            else if (!renew_cert)
            {
                LS_NOTICE("[ACME] Change of automatic cert aliases for %s (removed %s).  Regenerate\n",
                          useAcme->getDomain(), domain);
                renew_cert = true;
            }
        }
        if (*domain)
            certAliases.insert(domain, NULL);
        domain += strlen(domain) + 1;
    }
    for (AcmeAliasMap::iterator it = aliasMap->begin();
         !renew_cert && it != aliasMap->end(); it = aliasMap->next(it))
    {
        if (certAliases.find(it.first()) != certAliases.end())
            continue;
        if (it.second()->getOptional() && !useAcme->getWildcard())
            optional_missing = true;
        else
        {
            LS_NOTICE("[ACME] Change of automatic cert aliases for %s (added %s).  Regenerate\n",
                      useAcme->getDomain(), it.first());
            renew_cert = true;
        }
    }
    char keylength[MAX_PATH_LEN];
    rewind(fp);
    getKeylength(fp, keylength, sizeof(keylength));
    if (!renew_cert && strcmp(keylength, ACME_KEY_LENGTH))
    {
        LS_NOTICE("[ACME] Cert for %s has key type %s, not %s.  Regenerate\n",
                  useAcme->getDomain(), keylength[0] ? keylength : "2048",
                  ACME_KEY_LENGTH);
        renew_cert = true;
    }
    if (renew_cert)
    {
        fclose(fp);
        return setupRenew(useAcme, true, false);
    }
    rewind(fp);
    useAcme->m_renewal = findRenewal(fp);
    fclose(fp);
    if (!optional_missing)
    {
        LS_DBG("[ACME] Aliases matched (%ld)!\n", aliasMap->size());
        return useAcme;
    }
    LS_NOTICE("[ACME] Optional domains are not in the cert for %s, add them if they are reachable\n",
              useAcme->getDomain());
    return setupRenew(useAcme, true, true);
}


UseAcme *UseAcme::setupRenew(UseAcme *useAcme, bool force, bool ifChanged)
{
    LS_DBG("[ACME] Renew: use the cert, but also generate a AcmeCertMap entry.\n");
    AcmeCert *acmeCert = AcmeCertMap::getInstance().doQueue(useAcme->getVhost(), 
                                                            useAcme->getDomain(), 
                                                            useAcme->getVhostOk(),
                                                            useAcme->getAddr());
    if (!acmeCert)
        return useAcme;
    // An unconditional renewal wins over a conditional one.
    if (!acmeCert->getRenew() || !ifChanged)
        acmeCert->setIfChanged(ifChanged);
    acmeCert->setRenew(true);
    acmeCert->setSaved(useAcme->getFileOnly());
    if (force)
        acmeCert->setForce(true);
    for (AcmeAliasMap::iterator it = useAcme->getAcmeAliasMap()->begin(); 
         it != useAcme->getAcmeAliasMap()->end(); 
         it = useAcme->getAcmeAliasMap()->next(it))
    {
        if (strchr(it.first(), '*'))
            acmeCert->setWildcard(true);
        AcmeAlias *acmeAlias = acmeCert->getAcmeAliasMap()->addAlias(
            useAcme->getDomain(), it.first(), it.second()->getOptional());
        if (!acmeAlias)
        {
            AcmeCertMap::getInstance().deleteCert(acmeCert);
            return useAcme;
        }
        if (it.second()->getExplicit())
            acmeAlias->setExplicit(true);
        if (it.second()->getInCert())
            acmeAlias->setInCert(true);
    }
    return useAcme;
}


/* Builds the entry that renews a cert only a certificate setting uses, from
 * the names acme.sh saved for it.  Returns NULL if they can not be used. */
UseAcme *UseAcme::fileCertUse(char *configDir, const char *domain)
{
    char domainDir[MAX_PATH_LEN / 2], confFile[MAX_PATH_LEN],
         alts[MAX_PATH_LEN];
    // Checked first: openConfFile() logs an error for a missing file.
    snprintf(confFile, sizeof(confFile), "%s/%s.conf",
             getDomainDirName(configDir, domain, domainDir, sizeof(domainDir)),
             getFileDomain(domain));
    if (access(confFile, F_OK))
        return NULL;
    FILE *fp = openConfFile(configDir, domain, confFile);
    if (!fp)
        return NULL;
    bool haveAlt = getAlt(fp, alts, sizeof(alts));
    rewind(fp);
    time_t renewal = findRenewal(fp);
    char keylength[MAX_PATH_LEN];
    rewind(fp);
    getKeylength(fp, keylength, sizeof(keylength));
    fclose(fp);
    if (!haveAlt)
        return NULL;
    // Renewed at once, and with an ACME_KEY_LENGTH key.
    if (strcmp(keylength, ACME_KEY_LENGTH))
    {
        LS_NOTICE("[ACME] Cert for %s has key type %s, not %s.  Regenerate\n",
                  domain, keylength[0] ? keylength : "2048", ACME_KEY_LENGTH);
        renewal = 0;
    }
    UseAcme *useAcme = new UseAcme();
    useAcme->setDomain(domain);
    useAcme->m_vhost = "";
    useAcme->m_addr = "";
    useAcme->setFileOnly(true);
    useAcme->m_renewal = renewal;
    // Every saved name is required: a renewal writes them back to Le_Alt.
    if (strcmp(alts, "no"))
    {
        char *alias = alts, *altsEnd = alts + strlen(alts);
        while (alias < altsEnd)
        {
            char *comma = strchr(alias, ',');
            if (!comma)
                comma = altsEnd;
            *comma = 0;
            if (*alias && strcasecmp(alias, domain))
            {
                if (!useAcme->getAcmeAliasMap()->addAlias(domain, alias))
                {
                    delete useAcme;
                    return NULL;
                }
                if (*alias == '*')
                    useAcme->setWildcard(true);
            }
            alias = comma + 1;
        }
    }
    return useAcme;
}


bool UseAcme::rereadRenewal(char *configDir)
{
    char confFile[MAX_PATH_LEN];
    FILE *fp;
    if ((fp = openConfFile(configDir, getDomain(), confFile)))
    {
        time_t renew;
        renew = findRenewal(fp);
        if (renew)
            m_renewal = renew;
        fclose(fp);
        return m_renewal != 0;
    }
    return false;
}


/* The value of NAME=value in a conf acme.sh sources, unquoted.  The last
 * assignment counts, as it does for the shell. */
static bool get_shell_value(const char *file, const char *name, char *value,
                            size_t valueLen)
{
    FILE *fp = nio_fopen_for_read(file);
    if (!fp)
        return false;
    char line[MAX_PATH_LEN];
    size_t nameLen = strlen(name);
    bool found = false;
    while (fgets(line, sizeof(line), fp))
    {
        if (strncmp(line, name, nameLen) || line[nameLen] != '=')
            continue;
        const char *p = &line[nameLen + 1];
        size_t len = strcspn(p, "\r\n");
        if (len >= 2 && (*p == '\'' || *p == '"') && p[len - 1] == *p)
        {
            ++p;
            len -= 2;
        }
        if (len >= valueLen)
            continue;
        memcpy(value, p, len);
        value[len] = 0;
        found = len > 0;
    }
    fclose(fp);
    return found;
}


/* The account key acme.sh signs with: the one its account conf names, or else
 * the one every run passes (acmeRequest). */
void UseAcme::accountKeyPath(const char *configDir, char *path,
                             size_t pathLen)
{
    char dataConf[MAX_PATH_LEN], accountConf[MAX_PATH_LEN];
    snprintf(dataConf, sizeof(dataConf), "%s/data/account.conf", configDir);
    if (!get_shell_value(dataConf, "ACCOUNT_CONF_PATH", accountConf,
                         sizeof(accountConf)))
        snprintf(accountConf, sizeof(accountConf), "%s", dataConf);
    if (!get_shell_value(accountConf, "ACCOUNT_KEY_PATH", path, pathLen))
        snprintf(path, pathLen, "%s/account.key", configDir);
}


// out holds at least 4 * ((len + 2) / 3) + 1 bytes.
static void base64url(const unsigned char *in, size_t len, char *out)
{
    EVP_EncodeBlock((uint8_t *)out, in, len);
    for (char *p = out; *p; ++p)
    {
        if (*p == '+')
            *p = '-';
        else if (*p == '/')
            *p = '_';
        else if (*p == '=')
        {
            *p = 0;
            break;
        }
    }
}


/* RFC 7638: the base64url SHA-256 of the public JWK, with its required members
 * in lexical order.  acme.sh computes the same, and the HTTP-01 key
 * authorization mod_acme serves ends with it.  *nid is the curve, or
 * NID_undef for an RSA key. */
bool UseAcme::accountThumbprint(const char *keyFile, char *thumb,
                                size_t thumbLen, int *nid)
{
    *nid = NID_undef;
    BIO *bio = BIO_new_file(keyFile, "r");
    if (!bio)
    {
        LS_DBG("[ACME] Unable to open the account key %s\n", keyFile);
        return false;
    }
    EVP_PKEY *pkey = PEM_read_bio_PrivateKey(bio, NULL, NULL, NULL);
    BIO_free(bio);
    if (!pkey)
    {
        LS_ERROR("[ACME] Unable to read the account key %s\n", keyFile);
        return false;
    }
    char jwk[1600];
    int jwkLen = -1;
    if (EVP_PKEY_id(pkey) == EVP_PKEY_EC)
    {
        const EC_KEY *ec = EVP_PKEY_get0_EC_KEY(pkey);
        const EC_GROUP *group = EC_KEY_get0_group(ec);
        *nid = EC_GROUP_get_curve_name(group);
        const char *crv = *nid == NID_X9_62_prime256v1 ? "P-256"
                          : *nid == NID_secp384r1 ? "P-384"
                          : *nid == NID_secp521r1 ? "P-521" : NULL;
        unsigned char point[1 + 2 * 66];
        size_t len = crv ? EC_POINT_point2oct(group,
                                              EC_KEY_get0_public_key(ec),
                                              POINT_CONVERSION_UNCOMPRESSED,
                                              point, sizeof(point), NULL)
                         : 0;
        if (len > 1 && point[0] == POINT_CONVERSION_UNCOMPRESSED)
        {
            // Both coordinates keep the full field size (RFC 7518 6.2.1.2).
            size_t coord = (len - 1) / 2;
            char x[96], y[96];
            base64url(point + 1, coord, x);
            base64url(point + 1 + coord, coord, y);
            jwkLen = snprintf(jwk, sizeof(jwk),
                              "{\"crv\":\"%s\",\"kty\":\"EC\",\"x\":\"%s\","
                              "\"y\":\"%s\"}", crv, x, y);
        }
    }
    else if (EVP_PKEY_id(pkey) == EVP_PKEY_RSA)
    {
        const BIGNUM *n, *e;
        RSA_get0_key(EVP_PKEY_get0_RSA(pkey), &n, &e, NULL);
        unsigned char nBin[1024], eBin[16];     // Up to 8192 bits
        size_t nLen = BN_num_bytes(n), eLen = BN_num_bytes(e);
        if (nLen <= sizeof(nBin) && eLen <= sizeof(eBin))
        {
            char nB64[1372], eB64[24];
            BN_bn2bin(n, nBin);
            BN_bn2bin(e, eBin);
            base64url(nBin, nLen, nB64);
            base64url(eBin, eLen, eB64);
            jwkLen = snprintf(jwk, sizeof(jwk),
                              "{\"e\":\"%s\",\"kty\":\"RSA\",\"n\":\"%s\"}",
                              eB64, nB64);
        }
    }
    EVP_PKEY_free(pkey);
    if (jwkLen <= 0 || jwkLen >= (int)sizeof(jwk))
    {
        LS_ERROR("[ACME] The account key %s is of an unsupported type\n",
                 keyFile);
        return false;
    }
    unsigned char digest[SHA256_DIGEST_LENGTH];
    char b64[48];
    SHA256((const unsigned char *)jwk, jwkLen, digest);
    base64url(digest, sizeof(digest), b64);
    return (size_t)snprintf(thumb, thumbLen, "%s", b64) < thumbLen;
}


/* The value of the first "key value" line in [p, end), the key matched as
 * mod_acme matches it; *valEnd is set past the value. */
static const char *find_param_value(const char *p, const char *end,
                                    const char *key, const char **valEnd)
{
    size_t keyLen = strlen(key);
    while (p < end)
    {
        const char *eol = (const char *)memchr(p, '\n', end - p);
        if (!eol)
            eol = end;
        while (p < eol && (*p == ' ' || *p == '\t'))
            ++p;
        if ((size_t)(eol - p) > keyLen && !strncasecmp(p, key, keyLen)
            && (p[keyLen] == ' ' || p[keyLen] == '\t'))
        {
            const char *val = p + keyLen + 1;
            while (val < eol && (*val == ' ' || *val == '\t'))
                ++val;
            const char *e = val;
            while (e < eol && *e != ' ' && *e != '\t' && *e != '\r')
                ++e;
            if (e > val)
            {
                *valEnd = e;
                return val;
            }
        }
        p = eol < end ? eol + 1 : end;
    }
    return NULL;
}


static bool write_all(int fd, const char *buf, size_t len)
{
    while (len > 0)
    {
        ssize_t ret = write(fd, buf, len);
        if (ret == -1 && errno == EINTR)
            continue;
        if (ret <= 0)
            return false;
        buf += ret;
        len -= ret;
    }
    return true;
}


/* Puts thumb in place of oldThumb on the server config's acmeThumbPrint line.
 * Only a lone line that holds oldThumb is changed: one in an included file,
 * or more than one, is left to the administrator. */
static bool save_thumbprint(const char *confFile, const char *oldThumb,
                            const char *thumb)
{
    // Renaming over a symlink would replace it with a copy.
    int fd = open(confFile, O_RDONLY | O_NOFOLLOW);
    struct stat st;
    char *text = NULL;
    size_t got = 0;
    if (fd != -1 && !fstat(fd, &st)
        && (text = (char *)malloc(st.st_size + 1)))
    {
        while (got < (size_t)st.st_size)
        {
            ssize_t ret = read(fd, text + got, st.st_size - got);
            if (ret == -1 && errno == EINTR)
                continue;
            if (ret <= 0)
                break;
            got += ret;
        }
    }
    if (fd != -1)
        close(fd);
    if (!text || got != (size_t)st.st_size)
    {
        LS_ERROR("[ACME] Unable to read %s to save acmeThumbPrint: %s\n",
                 confFile, strerror(errno));
        free(text);
        return false;
    }
    const char *end = text + got, *val = NULL, *valEnd = NULL, *e, *p = text;
    int lines = 0;
    while ((p = find_param_value(p, end, "acmeThumbPrint", &e)))
    {
        ++lines;
        val = p;
        valEnd = e;
        p = e;
    }
    if (lines != 1 || (size_t)(valEnd - val) != strlen(oldThumb)
        || memcmp(val, oldThumb, valEnd - val))
    {
        LS_NOTICE("[ACME] %s does not hold acmeThumbPrint %s on one line; "
                  "set it to %s there\n", confFile, oldThumb, thumb);
        free(text);
        return false;
    }
    char newFile[MAX_PATH_LEN];
    snprintf(newFile, sizeof(newFile), "%s.ols-new", confFile);
    unlink(newFile);
    fd = open(newFile, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    // WebAdmin, running as lsadm, must still be able to save the file.
    bool ok = fd != -1
              && !fchown(fd, st.st_uid, st.st_gid)
              && !fchmod(fd, st.st_mode & 07777)
              && write_all(fd, text, val - text)
              && write_all(fd, thumb, strlen(thumb))
              && write_all(fd, valEnd, end - valEnd)
              && !fsync(fd);
    if (fd != -1 && close(fd))
        ok = false;
    if (ok && rename(newFile, confFile))
        ok = false;
    if (!ok)
    {
        LS_ERROR("[ACME] Unable to save acmeThumbPrint %s in %s: %s\n",
                 thumb, confFile, strerror(errno));
        if (fd != -1)
            unlink(newFile);
    }
    free(text);
    return ok;
}


/* mod_acme answers HTTP-01 challenges with the acmeThumbPrint it was given,
 * so that must be the account key's.  It is replaced in the parsed config
 * before the modules read it, and saved when save is set. */
bool UseAcme::applyThumbprint(XmlNode *pRoot, const char *thumb,
                              const char *confFile, bool save)
{
    // As configModules() finds them: in a modulelist, or else at the top.
    const XmlNode *pList = pRoot->getChild("modulelist", 1);
    const XmlNodeList *pModules = pList ? pList->getChildren("module") : NULL;
    if (!pModules)
        return false;
    for (XmlNodeList::const_iterator it = pModules->begin();
         it != pModules->end(); ++it)
    {
        const char *name = (*it)->getChildValue("name", 1);
        XmlNode *pParam = (*it)->getChild("param");
        if (!name || strcasecmp(name, "mod_acme") || !pParam
            || !pParam->getValue())
            continue;
        const char *text = pParam->getValue(), *val = NULL, *valEnd, *p, *e;
        const char *end = text + pParam->getValueLen();
        // mod_acme keeps the last one.
        for (p = text; (p = find_param_value(p, end, "acmeThumbPrint", &e));
             p = e)
        {
            val = p;
            valEnd = e;
        }
        if (!val)
            return false;
        size_t thumbLen = strlen(thumb);
        if ((size_t)(valEnd - val) == thumbLen && !memcmp(val, thumb, thumbLen))
            return false;
        AutoStr2 oldThumb(val, valEnd - val), newText(text, val - text);
        newText.append(thumb, thumbLen);
        newText.append(valEnd, end - valEnd);
        LS_NOTICE("[ACME] acmeThumbPrint %s is not the account key's, use %s\n",
                  oldThumb.c_str(), thumb);
        pParam->setValue(newText.c_str(), newText.len());
        if (save)
            save_thumbprint(confFile, oldThumb.c_str(), thumb);
        return true;
    }
    return false;
}


void UseAcme::syncThumbprint(XmlNode *pRoot, bool save)
{
    char acmeDir[MAX_PATH_LEN], configDir[MAX_PATH_LEN],
         keyFile[MAX_PATH_LEN], confFile[MAX_PATH_LEN], thumb[64];
    int nid;
    if (!acmeInstalled(acmeDir, configDir, sizeof(configDir)))
        return;
    accountKeyPath(configDir, keyFile, sizeof(keyFile));
    if (!accountThumbprint(keyFile, thumb, sizeof(thumb), &nid))
        return;
    const char *root = MainServerConfig::getInstance().getServerRoot();
    size_t rootLen = strlen(root);
    snprintf(confFile, sizeof(confFile), "%s%sconf/httpd_config.conf", root,
             rootLen && root[rootLen - 1] == '/' ? "" : "/");
    applyThumbprint(pRoot, thumb, confFile, save);
}


/* The map holds one UseAcme per domain, though each vhost that maps the
 * domain has its own.  Removes useAcme only when it is the one held, and then
 * hands the domain to another vhost's UseAcme so the cert stays in use. */
void UseAcmeMap::removeUseAcme(UseAcme *useAcme)
{
    const char *domain = useAcme->getDomain();
    iterator it = find(domain);
    if (it == end() || it.second() != useAcme)
        return;
    remove(domain);
    AcmeVHostMap &vhostMap = AcmeVHostMap::getInstance();
    for (AcmeVHostMap::iterator itv = vhostMap.begin(); itv != vhostMap.end();
         itv = vhostMap.next(itv))
    {
        UseAcmeList *list = itv.second()->getUseAcmeList();
        for (UseAcmeList::iterator itl = list->begin(); itl != list->end(); ++itl)
        {
            if (*itl == useAcme || strcmp((*itl)->getDomain(), domain))
                continue;
            LS_NOTICE("[ACME] VHost %s no longer uses ACME for %s, VHost %s "
                      "still does\n", useAcme->getVhost(), domain,
                      (*itl)->getVhost());
            insert((*itl)->getDomain(), *itl);
            return;
        }
    }
}


/* Records the certs folder entry a certificate, key or CA setting resolves
 * into, so findDeleted() never revokes a cert a configured context loads. */
void UseAcmeMap::addFileCert(const char *path)
{
    char acmeDir[MAX_PATH_LEN], configDir[MAX_PATH_LEN], real[PATH_MAX];
    if (!UseAcme::acmeInstalled(acmeDir, configDir, sizeof(configDir)))
        return;
    if (!m_certsDir.len())
    {
        char certsDir[MAX_PATH_LEN];
        UseAcme::getDomainDir(configDir, certsDir, sizeof(certsDir));
        if (!realpath(certsDir, real))
            return;
        m_certsDir = real;
    }
    if (!realpath(path, real))
    {
        // With multiple certs the setting is a base name: use its folder.
        char parent[PATH_MAX];
        const char *slash = strrchr(path, '/');
        if (!slash || slash == path || slash - path >= (int)sizeof(parent))
            return;
        memcpy(parent, path, slash - path);
        parent[slash - path] = 0;
        if (!realpath(parent, real))
            return;
    }
    int len = m_certsDir.len();
    if (strncmp(real, m_certsDir.c_str(), len) || real[len] != '/')
        return;
    const char *name = &real[len + 1];
    const char *slash = strchr(name, '/');
    int nameLen = slash ? slash - name : strlen(name);
    if (!nameLen || m_fileCerts.find(name, nameLen))
        return;
    LS_DBG("[ACME] %s is in the cert folder %.*s\n", path, nameLen, name);
    m_fileCerts.add(name, nameLen);
}


/* Set aside the previous protections until the new config is complete.
 * Detach file-only uses so they cannot mask ACME mappings in the new config. */
void UseAcmeMap::beginConfig()
{
    m_failed.swap(m_prevFailed);
    m_fileCerts.swap(m_prevFileCerts);
    m_certsDir.release();
    for (TPointerList<UseAcme>::iterator it = m_fileCertUses.begin();
         it != m_fileCertUses.end(); ++it)
    {
        iterator itMap = find((*it)->getDomain());
        if (itMap != end() && itMap.second() == *it)
            remove((*it)->getDomain());
    }
    m_fileCertUses.swap(m_prevFileCertUses);
}


void UseAcmeMap::endConfig(bool complete)
{
    if (!complete)
    {
        m_failed.swap(m_prevFailed);
        m_fileCerts.swap(m_prevFileCerts);
        m_certsDir.release();
        m_fileCertUses.swap(m_prevFileCertUses);
        for (TPointerList<UseAcme>::iterator it = m_fileCertUses.begin();
             it != m_fileCertUses.end(); ++it)
        {
            const char *domain = (*it)->getDomain();
            if (find(domain) == end())
                insert(domain, *it);
        }
    }
    m_prevFailed.clear();
    m_prevFileCerts.clear();
    m_prevFileCertUses.release_objects();
}


void UseAcmeMap::findDeleted()
{
    char acmeDir[MAX_PATH_LEN], domainDir[MAX_PATH_LEN], configDir[MAX_PATH_LEN];
    LS_DBG("[ACME] UseAcmeMap::findDeleted()\n");
    if (!UseAcme::acmeInstalled(acmeDir, configDir, sizeof(configDir)))
    {
        LS_DBG("[ACME] NOT INSTALLED!\n");
        return;
    }
    AcmeCertMap::getInstance().reconcileChallenges();
    UseAcme::getDomainDir(configDir, domainDir, sizeof(domainDir));
    DIR *dir;
    struct dirent *ent;
    if (!(dir = opendir(domainDir)))
    {
        LS_DBG("[ACME] Unable to open certs dir: %s\n", strerror(errno));
        return;
    }
    while ((ent = readdir(dir))) 
    {
        if (!strstr(ent->d_name, "_ecc"))
            continue;
        char domain[256];
        memcpy(domain, ent->d_name, strlen(ent->d_name) - 4);
        domain[strlen(ent->d_name) - 4] = 0;
        LS_DBG("[ACME] Domain: %s\n", domain);
        if (find(domain) != end())
        {
            LS_DBG("[ACME]   IN USE!\n");
            continue;
        }
        if (AcmeCertMap::getInstance().find(domain) != AcmeCertMap::getInstance().end())
        {
            LS_DBG("[ACME]    IN QUEUE TO BE CREATED\n");
            continue;
        }
        if (m_failed.find(domain))
        {
            LS_NOTICE("[ACME] Keep the cert for %s, its domains could not be validated\n", domain);
            continue;
        }
        if (m_fileCerts.find(ent->d_name))
        {
            UseAcme *useAcme = UseAcme::fileCertUse(configDir, domain);
            if (!useAcme)
            {
                LS_NOTICE("[ACME] Keep the cert for %s, a certificate setting "
                          "uses its files. Its acme.sh settings can not be "
                          "used, so it is not renewed\n", domain);
                continue;
            }
            LS_NOTICE("[ACME] Keep the cert for %s, a certificate setting uses "
                      "its files. It is renewed though no vhost uses ACME for "
                      "it\n", domain);
            // renewCerts() renews what the map holds.
            insert(useAcme->getDomain(), useAcme);
            m_fileCertUses.push_back(useAcme);
            continue;
        }
        LS_DBG("[ACME]    NOT IN USE: DELETE!\n");
        // The child removes the directory once acme.sh is done with it;
        // removing it here races the revoke, which then finds no certificate.
        deleteFromAcme(acmeDir, configDir, domain, domainDir, ent->d_name);
        remove(domain);
    }
    closedir(dir);
}


bool UseAcmeMap::deleteFromAcme(char *acmeDir, char *configDir, const char *domain,
                                char *domainDir, char *certDir)
{
    char acmeFile[MAX_PATH_LEN];
    snprintf(acmeFile, sizeof(acmeFile), "%s/acme.sh", acmeDir);
    const char *argv1[] = { acmeFile, "--revoke", "-d", domain, "--server", 
                            UseAcme::getServer(), NULL};
    char desc[MAX_PATH_LEN];
    snprintf(desc, sizeof(desc), "Revoke certificate for %s", domain);
    int pid = fork();
    if (pid == -1)
    {
        LS_ERROR("[ACME] Unable to fork to delete cert: %s, %s\n", domain, strerror(errno));
        return false;
    }
    if (pid)
    {
        LS_DBG("[ACME] Pid %d will delete cert %s\n", pid, domain);
        return true;
    }
    closeListeners();
    AcmeCertMap::getInstance().acmeRequest(acmeFile, desc, 
                                           (char *const*)argv1, NULL);

    const char *argv2[] = { acmeFile, "--remove", "-d", domain, "--server", 
                            UseAcme::getServer(), NULL};
    snprintf(desc, sizeof(desc), "Remove certificate for %s", domain);
    AcmeCertMap::getInstance().acmeRequest(acmeFile, desc, 
                                           (char *const*)argv2, NULL);
    deleteDir(domainDir, certDir);
    exit(0);
}


bool UseAcmeMap::deleteDir(char *domainDir, char *certDir)
{
    char fullDir[MAX_PATH_LEN];
    snprintf(fullDir, sizeof(fullDir), "%s/%s", domainDir, certDir);
    DIR *dir;
    struct dirent *ent;
    if (!(dir = opendir(fullDir)))
    {
        LS_ERROR("[ACME] Unable to open certs dir %s: %s\n", fullDir, strerror(errno));
        return false;
    }
    while ((ent = readdir(dir))) 
    {
        if (ent->d_name[0] == '.')
            continue;
        char fileName[MAX_PATH_LEN];
        snprintf(fileName, sizeof(fileName), "%s/%s", fullDir, ent->d_name);
        if (unlink(fileName)) 
        {
            LS_ERROR("[ACME] Unable to delete cert file %s: %s\n", fileName, strerror(errno));
            closedir(dir);
            return false;
        }
    }
    closedir(dir);
    if (rmdir(fullDir))
    {
        LS_ERROR("[ACME] Unable to delete cert dir: %s: %s\n", fullDir, strerror(errno));
        return false;
    }
    LS_DBG("[ACME] Deleted dir: %s\n", fullDir);
    return true;
}


void UseAcmeMap::renewCerts()
{
    char acmeDir[MAX_PATH_LEN], configDir[MAX_PATH_LEN];
    if (!UseAcme::acmeInstalled(acmeDir, configDir, sizeof(configDir)))
        return;
    time_t now;
    time(&now);
    if (now - m_lastRenew < 86400)
        return;
    m_lastRenew = now;
    LS_DBG("[ACME] UseAcmeMap::renewCerts(), I am %d\n", geteuid());
    if (AcmeCertMap::getInstance().isRunning(configDir))
    {
        LS_DBG("[ACME] Can't do cert renewal, running\n");
        return;
    }
    bool renewalQueued = false;
    for (UseAcmeMap::iterator it = begin(); it != end(); it = next(it))
    {
        UseAcme *useAcme = it.second();
        LS_DBG("[ACME] UseAcmeMap check renewal for domain: %s\n", useAcme->getDomain());
        if (now >= useAcme->getRenewal())
        {
            LS_DBG("[ACME] Do renewal!\n");
            if (UseAcme::setupRenew(useAcme, false, false))
                renewalQueued = true;
        }
    }
    if (renewalQueued)
        AcmeCertMap::getInstance().beginCerts();
}


AcmeVHostMap::~AcmeVHostMap()
{ 
    LS_DBG("[ACME] ~AcmeVHostMap() release_objects()");
    release_objects();  
}

  
static AcmeLists *newAcmeLists(AcmeVHostMap *map, const char *vhost)
{
    AcmeLists *acmeLists = new AcmeLists(vhost);
    if (!acmeLists)
    {
        LS_ERROR("[ACME] Insufficient memory allocating acmeLists\n");
        return NULL;
    }
    // The key points into the lists, so it lives as long as the entry.
    if (map->insert(acmeLists->getVhost(), acmeLists) == map->end())
    {
        LS_ERROR("[ACME] Inserting the lists of vhost %s failed!\n", vhost);
        delete acmeLists;
        return NULL;
    }
    return acmeLists;
}


int AcmeVHostMap::insertAcmeCert(const char *vhost, AcmeCert *acmeCert)
{
    if (!vhost || !*vhost)
        return 0;
    AcmeLists *acmeLists;
    iterator it = find(vhost);
    if (it == end())
    {
        LS_DBG("[ACME] insertAcmeCert, inserting %s\n", vhost);
        if (!(acmeLists = newAcmeLists(this, vhost)))
            return -1;
    }
    else
    {
        acmeLists = it.second();
        AcmeCertList *list = acmeLists->getAcmeCertList();
        for (AcmeCertList::iterator iter = list->begin(); iter != list->end();
             ++iter)
            if (*iter == acmeCert)
                return 0;
        LS_DBG("[ACME] insertAcmeCert, appending %s\n", vhost);
    }
    acmeLists->getAcmeCertList()->push_back(acmeCert);
    return 0;
}


int AcmeVHostMap::removeAcmeCert(const char *vhost, AcmeCert *acmeCert)
{
    if (!vhost || !*vhost)
        return 0;
    iterator it = find(vhost);
    if (it == end())
    {
        LS_DBG("[ACME] removeAcmeCert: %s not found\n", vhost);
        return 0;
    }
    LS_DBG("[ACME] removeAcmeCert: %s\n", vhost);
    AcmeLists *acmeLists = it.second();
    AcmeCertList *list = acmeLists->getAcmeCertList();
    for (AcmeCertList::iterator iter = list->begin(); iter != list->end();
         ++iter)
    {
        if (acmeCert == (*iter))
        {
            list->erase(iter);
            break;
        }
    }
    if (acmeLists->isEmpty())
    {
        LS_DBG("[ACME] removeAcmeCert: delete lists\n");
        remove(acmeLists->getVhost());
        delete acmeLists;
    }
    return 0;
}


/* Returns the lists of a vhost that holds the cert, NULL if none does. */
AcmeLists *AcmeVHostMap::findAcmeCert(AcmeCert *acmeCert)
{
    for (iterator it = begin(); it != end(); it = next(it))
    {
        AcmeCertList *list = it.second()->getAcmeCertList();
        for (AcmeCertList::iterator iter = list->begin(); iter != list->end();
             ++iter)
            if (*iter == acmeCert)
                return it.second();
    }
    return NULL;
}


void AcmeVHostMap::removeAcmeCertAll(AcmeCert *acmeCert)
{
    AcmeLists *acmeLists;
    while ((acmeLists = findAcmeCert(acmeCert)))
        removeAcmeCert(acmeLists->getVhost(), acmeCert);
}


int AcmeVHostMap::insertUseAcme(UseAcme *useAcme)
{
    AcmeLists *acmeLists;
    iterator it = find(useAcme->getVhost());
    if (it == end())
    {
        LS_DBG("[ACME] insertUseAcme, inserting %s\n", useAcme->getVhost());
        if (!(acmeLists = newAcmeLists(this, useAcme->getVhost())))
            return -1;
    }
    else
    {
        LS_DBG("[ACME] insertUseAcme, appending %s\n", useAcme->getVhost());
        acmeLists = it.second();
    }
    acmeLists->getUseAcmeList()->push_back(useAcme);
    return 0;
}


/* Records that vhost uses domain, a cert it holds no entry for. */
int AcmeVHostMap::claimDomain(const char *vhost, const char *domain)
{
    AcmeLists *acmeLists;
    iterator it = find(vhost);
    if (it != end())
        acmeLists = it.second();
    else if (!(acmeLists = newAcmeLists(this, vhost)))
        return -1;
    acmeLists->addClaim(domain);
    return 0;
}


int AcmeVHostMap::removeUseAcme(UseAcme *useAcme)
{
    iterator it = find(useAcme->getVhost());
    if (it == end())
    {
        LS_DBG("[ACME] removeUseAcme: %s not found\n", useAcme->getVhost());
        return 0;
    }
    AcmeLists *acmeLists = it.second();
    for (UseAcmeList::iterator iter = acmeLists->getUseAcmeList()->begin(); 
         iter != acmeLists->getUseAcmeList()->end(); ++iter)
    {
        if (useAcme == (*iter))
        {
            acmeLists->getUseAcmeList()->erase(iter);
            break;
        }
    }
    if (acmeLists->isEmpty())
    {
        LS_DBG("[ACME] removeUseAcme: delete lists\n");
        remove(acmeLists->getVhost());
        delete acmeLists;
    }
    return 0;
}
