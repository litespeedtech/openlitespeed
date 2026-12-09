/*****************************************************************************
*    Open LiteSpeed is an open source HTTP server.                           *
*    Copyright (C) 2013 - 2026  LiteSpeed Technologies, Inc.                 *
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
#ifdef RUN_TEST

#include <http/httpserverconfig.h>
#include <http/httpvhost.h>
#include <http/useacme.h>
#include <lsdef.h>
#include <main/configctx.h>
#include <main/httpserver.h>
#include <main/mainserverconfig.h>
#include <main/plainconf.h>
#include <sslpp/sslcontext.h>
#include <util/autostr.h>
#include <util/xmlnode.h>
#include "unittest-cpp/UnitTest++.h"

#include <errno.h>
#include <fcntl.h>
#include <openssl/ec.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define SHARED_DOMAIN   "useacme-shared.example.com"


/* Adds a UseAcme the way acmeFound() does for a listener map line: the first
 * one in holds the domain in UseAcmeMap. */
static UseAcme *addUseAcme(HttpVHost *vhost, const char *domain)
{
    UseAcme *useAcme = new UseAcme();
    useAcme->setVhost(vhost->getName());
    useAcme->setDomain(domain);
    UseAcmeMap::getInstance().insert(useAcme->getDomain(), useAcme);
    AcmeVHostMap::getInstance().insertUseAcme(useAcme);
    return useAcme;
}


static UseAcme *mappedUseAcme(const char *domain)
{
    UseAcmeMap::iterator it = UseAcmeMap::getInstance().find(domain);
    return it == UseAcmeMap::getInstance().end() ? NULL : it.second();
}


/* Issue 556: two vhosts map one domain on different listeners.  When one of
 * them does not use ACME (here it has its own cert files), the domain must
 * stay in use for the other, whichever listener was read first. */
TEST(UseAcme_SharedDomainStaysInUse)
{
    HttpServerConfig &config = HttpServerConfig::getInstance();
    HttpServerConfig::AcmeConfigValues oldAcme = config.getAcme();
    config.setAcme(HttpServerConfig::ACME_OFF);
    for (int fileFirst = 0; fileFirst < 2; ++fileFirst)
    {
        HttpVHost *pAcme = new HttpVHost("useacme-acme");
        HttpVHost *pFile = new HttpVHost("useacme-file");
        pAcme->setAcme(1);
        pFile->setAcme(1);
        pFile->setFileSsl(1);
        UseAcme *acmeUse;
        if (fileFirst)
        {
            addUseAcme(pFile, SHARED_DOMAIN);
            acmeUse = addUseAcme(pAcme, SHARED_DOMAIN);
        }
        else
        {
            acmeUse = addUseAcme(pAcme, SHARED_DOMAIN);
            addUseAcme(pFile, SHARED_DOMAIN);
        }

        UseAcme::vhostActivate(pFile);
        CHECK(mappedUseAcme(SHARED_DOMAIN) == acmeUse);

        // Once no vhost uses ACME for it, the domain is no longer in use.
        pAcme->setAcme(2);
        UseAcme::vhostActivate(pAcme);
        CHECK(mappedUseAcme(SHARED_DOMAIN) == NULL);
        delete pAcme;
        delete pFile;
    }
    config.setAcme(oldAcme);
}


static AcmeLists *vhostLists(const char *vhost)
{
    AcmeVHostMap::iterator it = AcmeVHostMap::getInstance().find(vhost);
    return it == AcmeVHostMap::getInstance().end() ? NULL : it.second();
}


/* Removing one cert keeps the lists of a vhost that still has another, and
 * the map key stays valid after the caller's name buffer is reused. */
TEST(UseAcme_RemoveAcmeCertKeepsLists)
{
    AcmeVHostMap &vhostMap = AcmeVHostMap::getInstance();
    AcmeCert *cert1 = new AcmeCert();
    AcmeCert *cert2 = new AcmeCert();
    char name[64];
    strcpy(name, "useacme-lists");
    CHECK(vhostMap.insertAcmeCert(name, cert1) == 0);
    CHECK(vhostMap.insertAcmeCert(name, cert2) == 0);
    strcpy(name, "useacme-other");
    AcmeLists *lists = vhostLists("useacme-lists");
    CHECK(lists != NULL);
    CHECK(vhostLists("useacme-other") == NULL);
    if (lists)
        CHECK(lists->getAcmeCertList()->size() == 2);

    CHECK(vhostMap.removeAcmeCert("useacme-lists", cert1) == 0);
    lists = vhostLists("useacme-lists");
    CHECK(lists != NULL);
    if (lists)
    {
        CHECK(lists->getAcmeCertList()->size() == 1);
        CHECK(*lists->getAcmeCertList()->begin() == cert2);
    }
    CHECK(vhostMap.removeAcmeCert("useacme-lists", cert2) == 0);
    CHECK(vhostLists("useacme-lists") == NULL);
    delete cert1;
    delete cert2;
}


static AcmeCert *queuedCert(const char *domain)
{
    AcmeCertMap::iterator it = AcmeCertMap::getInstance().find(domain);
    return it == AcmeCertMap::getInstance().end() ? NULL : it.second();
}


/* A cert queued for a domain that a vhost without ACME maps too stays queued
 * when that vhost is activated, whichever map line was read first. */
TEST(UseAcme_SharedQueuedCertStays)
{
    HttpServerConfig &config = HttpServerConfig::getInstance();
    HttpServerConfig::AcmeConfigValues oldAcme = config.getAcme();
    config.setAcme(HttpServerConfig::ACME_OFF);
    AcmeCertMap &certMap = AcmeCertMap::getInstance();
    for (int fileFirst = 0; fileFirst < 2; ++fileFirst)
    {
        HttpVHost *pAcme = new HttpVHost("useacme-acme");
        HttpVHost *pFile = new HttpVHost("useacme-file");
        pAcme->setAcme(1);
        pFile->setAcme(1);
        pFile->setFileSsl(1);
        AcmeCert *cert;
        if (fileFirst)
        {
            cert = certMap.doQueue(pFile->getName(), SHARED_DOMAIN, true, "*:443");
            CHECK(certMap.doQueue(pAcme->getName(), SHARED_DOMAIN, true,
                                  "*:443") == cert);
        }
        else
        {
            cert = certMap.doQueue(pAcme->getName(), SHARED_DOMAIN, true, "*:443");
            CHECK(certMap.doQueue(pFile->getName(), SHARED_DOMAIN, true,
                                  "*:443") == cert);
        }
        CHECK(cert != NULL);

        UseAcme::vhostActivate(pFile);
        CHECK(queuedCert(SHARED_DOMAIN) == cert);
        CHECK(vhostLists(pFile->getName()) == NULL);
        CHECK(AcmeVHostMap::getInstance().findAcmeCert(cert)
              == vhostLists(pAcme->getName()));

        // Once no vhost uses ACME for it, it is no longer queued.
        pAcme->setAcme(2);
        UseAcme::vhostActivate(pAcme);
        CHECK(queuedCert(SHARED_DOMAIN) == NULL);
        CHECK(vhostLists(pAcme->getName()) == NULL);
        delete pAcme;
        delete pFile;
    }
    config.setAcme(oldAcme);
}


/* When a vhost lets go of a cert another vhost still wants, the names only it
 * listed leave the cert, and with its wildcard, the DNS API settings.  Those
 * are copies, so they outlive the vhost that set them. */
TEST(UseAcme_ReleasedCertDropsVhostNames)
{
    AcmeCertMap &certMap = AcmeCertMap::getInstance();
    AcmeCert *cert = certMap.doQueue("useacme-stay", SHARED_DOMAIN, true,
                                     "*:443");
    CHECK(cert != NULL);
    if (!cert)
        return;
    CHECK(certMap.doQueue("useacme-go", SHARED_DOMAIN, true, "*:443") == cert);
    AcmeAliasMap *aliases = cert->getAcmeAliasMap();
    CHECK(aliases->addAlias(SHARED_DOMAIN, "a." SHARED_DOMAIN, false,
                            "useacme-stay") != NULL);
    CHECK(aliases->addAlias(SHARED_DOMAIN, "www." SHARED_DOMAIN, true,
                            "useacme-stay") != NULL);
    CHECK(aliases->addAlias(SHARED_DOMAIN, "www." SHARED_DOMAIN, true,
                            "useacme-go") != NULL);
    CHECK(aliases->addAlias(SHARED_DOMAIN, "a." SHARED_DOMAIN, false,
                            "useacme-go") != NULL);
    CHECK(aliases->addAlias(SHARED_DOMAIN, "b." SHARED_DOMAIN, false,
                            "useacme-go") != NULL);
    CHECK(aliases->addAlias(SHARED_DOMAIN, "*." SHARED_DOMAIN, false,
                            "useacme-go") != NULL);
    cert->setWildcard(true);
    char api[32];
    strcpy(api, "dns_test");
    cert->setDnsApi(api);
    cert->setDnsEnv("TEST_KEY=\"x\"");
    strcpy(api, "overwritten");
    CHECK(cert->getDnsApi() && !strcmp(cert->getDnsApi(), "dns_test"));

    CHECK(AcmeVHostMap::getInstance().removeAcmeCert("useacme-go", cert) == 0);
    certMap.releaseCert("useacme-go", cert);
    CHECK(queuedCert(SHARED_DOMAIN) == cert);
    CHECK(!strcmp(cert->getVhost(), "useacme-stay"));
    CHECK(aliases->size() == 2);
    CHECK(aliases->find("a." SHARED_DOMAIN) != aliases->end());
    CHECK(aliases->find("www." SHARED_DOMAIN) != aliases->end());
    CHECK(!cert->getWildcard());
    CHECK(cert->getDnsApi() == NULL);
    CHECK(cert->getDnsEnv() == NULL);

    CHECK(AcmeVHostMap::getInstance().removeAcmeCert("useacme-stay", cert) == 0);
    certMap.releaseCert("useacme-stay", cert);
    CHECK(queuedCert(SHARED_DOMAIN) == NULL);
}


/* A vhost without a DNS API drops every wildcard cert it queued, including
 * the one erase() moves into the slot of the one before. */
TEST(UseAcme_WildcardWithoutApiIsDropped)
{
    HttpServerConfig &config = HttpServerConfig::getInstance();
    HttpServerConfig::AcmeConfigValues oldAcme = config.getAcme();
    config.setAcme(HttpServerConfig::ACME_OFF);
    AcmeCertMap &certMap = AcmeCertMap::getInstance();
    HttpVHost *pVHost = new HttpVHost("useacme-wild");
    pVHost->setAcme(1);
    const char *domains[] = { "useacme-wild1.example.com",
                              "useacme-plain.example.com",
                              "useacme-wild2.example.com" };
    for (int i = 0; i < 3; ++i)
    {
        AcmeCert *cert = certMap.doQueue(pVHost->getName(), domains[i], true,
                                         "*:443");
        CHECK(cert != NULL);
        if (cert && i != 1)
            cert->setWildcard(true);
    }

    UseAcme::vhostActivate(pVHost);
    CHECK(queuedCert(domains[0]) == NULL);
    CHECK(queuedCert(domains[1]) != NULL);
    CHECK(queuedCert(domains[2]) == NULL);

    pVHost->setAcme(2);
    UseAcme::vhostActivate(pVHost);
    CHECK(queuedCert(domains[1]) == NULL);
    CHECK(vhostLists(pVHost->getName()) == NULL);
    delete pVHost;
    config.setAcme(oldAcme);
}


static int writeFile(const char *path, const char *content, int mode)
{
    FILE *fp = fopen(path, "w");
    if (!fp)
        return -1;
    fputs(content, fp);
    fclose(fp);
    return chmod(path, mode);
}


static bool setupAcmeRoot(char *root, char *certs, size_t certsLen)
{
    if (!mkdtemp(root))
        return false;
    char path[512];
    const char *dirs[] = {"acme", "conf", "conf/cert", "conf/cert/acme"};
    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); ++i)
    {
        snprintf(path, sizeof(path), "%s/%s", root, dirs[i]);
        if (mkdir(path, 0700) != 0)
            return false;
    }
    snprintf(path, sizeof(path), "%s/acme/acme.sh", root);
    // The stub logs its arguments to acme/acme.sh.ran.
    if (writeFile(path, "#!/bin/sh\necho \"$@\" >> \"$0.ran\"\n", 0700) != 0)
        return false;
    snprintf(path, sizeof(path), "%s/conf/cert/acme/server.conf", root);
    if (writeFile(path, "https://acme.invalid/directory\n", 0600) != 0)
        return false;
    snprintf(certs, certsLen, "%s/conf/cert/acme/certs", root);
    return mkdir(certs, 0700) == 0;
}


static int removeAcmeRoot(const char *root)
{
    char cmd[600];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", root);
    return system(cmd);
}


static bool noAcmeChildren()
{
    int status;
    pid_t pid;
    bool ranChild = false;
    do
    {
        pid = waitpid(-1, &status, 0);
        if (pid > 0)
            ranChild = true;
    }
    while (pid > 0 || (pid == -1 && errno == EINTR));
    return !ranChild && pid == -1 && errno == ECHILD;
}


/* Waits for every child and returns how many there were. */
static int acmeChildren()
{
    int status, children = 0;
    pid_t pid;
    while ((pid = waitpid(-1, &status, 0)) > 0 || (pid == -1 && errno == EINTR))
        if (pid > 0)
            ++children;
    return children;
}


/* Returns the number of acme.sh runs whose arguments contain each of args. */
static int stubRuns(const char *root, const char *arg1, const char *arg2)
{
    char path[512], line[1024];
    snprintf(path, sizeof(path), "%s/acme/acme.sh.ran", root);
    FILE *fp = fopen(path, "r");
    if (!fp)
        return 0;
    int runs = 0;
    while (fgets(line, sizeof(line), fp))
        if (strstr(line, arg1) && (!arg2 || strstr(line, arg2)))
            ++runs;
    fclose(fp);
    return runs;
}


static void resetAcmeConfig()
{
    UseAcmeMap &useMap = UseAcmeMap::getInstance();
    useMap.beginConfig();
    useMap.endConfig(true);
}


/* A cert that no vhost uses ACME for is kept while a certificate setting
 * names a file in its folder, through a symlink or as a multiple-cert base
 * name.  A stub acme.sh stands in, so a revoke would never leave the host. */
TEST(UseAcme_FileCertIsKept)
{
    char root[] = "/tmp/useacmetestXXXXXX";
    char path[512], linkPath[512], certs[512], linkDir[512], baseDir[512];
    bool ready = setupAcmeRoot(root, certs, sizeof(certs));
    CHECK(ready);
    if (!ready)
    {
        CHECK(removeAcmeRoot(root) == 0);
        return;
    }
    snprintf(linkDir, sizeof(linkDir), "%s/useacme-link.example.com_ecc", certs);
    CHECK(mkdir(linkDir, 0700) == 0);
    snprintf(path, sizeof(path), "%s/fullchain.cer", linkDir);
    CHECK(writeFile(path, "cert\n", 0600) == 0);
    snprintf(linkPath, sizeof(linkPath), "%s/site.crt", root);
    CHECK(symlink(path, linkPath) == 0);
    snprintf(baseDir, sizeof(baseDir), "%s/useacme-base.example.com_ecc", certs);
    CHECK(mkdir(baseDir, 0700) == 0);

    MainServerConfig &mainConfig = MainServerConfig::getInstance();
    // The runner never sets a server root, so it may still be NULL.
    const char *pOldRoot = mainConfig.getServerRoot();
    AutoStr2 oldRoot(pOldRoot ? pOldRoot : "");
    mainConfig.setServerRoot(root);
    char acmeDir[MAX_PATH_LEN], configDir[MAX_PATH_LEN];
    // Fails if an earlier test cached the ACME install check for another root.
    CHECK(UseAcme::acmeInstalled(acmeDir, configDir, sizeof(configDir)));

    UseAcmeMap::getInstance().addFileCert(linkPath);
    snprintf(path, sizeof(path), "%s/site", baseDir);
    UseAcmeMap::getInstance().addFileCert(path);
    UseAcmeMap::getInstance().findDeleted();
    CHECK(noAcmeChildren());
    CHECK(access(linkDir, F_OK) == 0);
    CHECK(access(baseDir, F_OK) == 0);
    CHECK(stubRuns(root, "", NULL) == 0);

    // A new config load starts without the certs the last one kept.  The
    // revoke children exit(), so flush what they would write again.
    fflush(NULL);
    resetAcmeConfig();
    UseAcmeMap::getInstance().addFailed("useacme-base.example.com");
    UseAcmeMap::getInstance().findDeleted();
    CHECK(acmeChildren() == 1);
    CHECK(access(linkDir, F_OK) != 0);
    CHECK(access(baseDir, F_OK) == 0);
    CHECK(stubRuns(root, "--revoke -d useacme-link.example.com", NULL) == 1);

    resetAcmeConfig();
    UseAcmeMap::getInstance().findDeleted();
    CHECK(acmeChildren() == 1);
    CHECK(access(baseDir, F_OK) != 0);
    CHECK(stubRuns(root, "--revoke -d useacme-base.example.com", NULL) == 1);

    mainConfig.setServerRoot(oldRoot.c_str());
    CHECK(removeAcmeRoot(root) == 0);
}


TEST(UseAcme_ConfigTestSkipsCleanup)
{
    char root[] = "/tmp/useacmetestXXXXXX";
    char certs[512], domainDir[512];
    bool ready = setupAcmeRoot(root, certs, sizeof(certs));
    CHECK(ready);
    if (!ready)
    {
        CHECK(removeAcmeRoot(root) == 0);
        return;
    }
    snprintf(domainDir, sizeof(domainDir), "%s/useacme-untouched.example.com_ecc", certs);
    CHECK(mkdir(domainDir, 0700) == 0);

    MainServerConfig &config = MainServerConfig::getInstance();
    const char *pOldRoot = config.getServerRoot();
    AutoStr2 oldRoot(pOldRoot ? pOldRoot : "");
    int oldConfTestMode = config.getConfTestMode();
    config.setServerRoot(root);
    config.setConfTestMode(1);
    char acmeDir[MAX_PATH_LEN], configDir[MAX_PATH_LEN];
    CHECK(UseAcme::acmeInstalled(acmeDir, configDir, sizeof(configDir)));

    HttpServer &server = HttpServer::getInstance();
    server.beginConfig();
    server.endConfig(0);
    CHECK(noAcmeChildren());
    CHECK(access(domainDir, F_OK) == 0);

    config.setConfTestMode(oldConfTestMode);
    config.setServerRoot(oldRoot.c_str());
    CHECK(removeAcmeRoot(root) == 0);
}


/* Writes an acme.sh domain conf.  One that names no key type gets the one
 * the server issues, so it is not renewed for its key. */
static void writeConf(const char *path, const char *conf)
{
    char full[2048];
    snprintf(full, sizeof(full), "%s%s", conf,
             strstr(conf, "Le_Keylength=") ? "" : "Le_Keylength='ec-384'\n");
    CHECK(writeFile(path, full, 0600) == 0);
}


static void makeCertDir(const char *certs, const char *domain, const char *conf,
                        char *dir, int dirLen)
{
    char path[512];
    snprintf(dir, dirLen, "%s/%s_ecc", certs, domain);
    CHECK(mkdir(dir, 0700) == 0);
    snprintf(path, sizeof(path), "%s/fullchain.cer", dir);
    CHECK(writeFile(path, "cert\n", 0600) == 0);
    UseAcmeMap::getInstance().addFileCert(path);
    if (!conf)
        return;
    snprintf(path, sizeof(path), "%s/%s.conf", dir, domain);
    writeConf(path, conf);
}


/* A failed reload keeps file-only renewal entries and the last complete
 * config's protections. Daily renewal must not sweep the cert directory.
 * This must be the first caller of renewCerts(), which runs once a day. */
TEST(UseAcme_FailedReloadKeepsRenewalsAndProtections)
{
    char root[] = "/tmp/useacmetestXXXXXX";
    char certs[512], dir[512], fileOnly[512], failed[512], orphan[512];
    bool ready = setupAcmeRoot(root, certs, sizeof(certs));
    CHECK(ready);
    if (!ready)
    {
        CHECK(removeAcmeRoot(root) == 0);
        return;
    }
    MainServerConfig &mainConfig = MainServerConfig::getInstance();
    const char *pOldRoot = mainConfig.getServerRoot();
    AutoStr2 oldRoot(pOldRoot ? pOldRoot : "");
    mainConfig.setServerRoot(root);
    char acmeDir[MAX_PATH_LEN], configDir[MAX_PATH_LEN];
    CHECK(UseAcme::acmeInstalled(acmeDir, configDir, sizeof(configDir)));
    UseAcmeMap &useMap = UseAcmeMap::getInstance();
    HttpServer &server = HttpServer::getInstance();
    server.beginConfig();
    makeCertDir(certs, "useacme-renew.example.com",
                "Le_Domain='useacme-renew.example.com'\n"
                "Le_Alt='www.useacme-renew.example.com'\n"
                "Le_NextRenewTime='1'\n", dir, sizeof(dir));
    makeCertDir(certs, "useacme-wild.example.com",
                "Le_NextRenewTime='1'\n"
                "Le_Alt='*.useacme-wild.example.com'\n", dir, sizeof(dir));
    makeCertDir(certs, "useacme-noconf.example.com", NULL, fileOnly,
                sizeof(fileOnly));
    snprintf(failed, sizeof(failed), "%s/useacme-failed.example.com_ecc", certs);
    CHECK(mkdir(failed, 0700) == 0);
    useMap.addFailed("useacme-failed.example.com");
    server.endConfig(0);
    CHECK(noAcmeChildren());
    CHECK(mappedUseAcme("useacme-renew.example.com") != NULL);
    CHECK(mappedUseAcme("useacme-wild.example.com") != NULL);
    CHECK(mappedUseAcme("useacme-noconf.example.com") == NULL);

    snprintf(orphan, sizeof(orphan), "%s/useacme-orphan.example.com_ecc", certs);
    CHECK(mkdir(orphan, 0700) == 0);
    server.beginConfig();
    CHECK(mappedUseAcme("useacme-renew.example.com") == NULL);
    useMap.addFailed("useacme-orphan.example.com");
    fflush(NULL);
    server.endConfig(LS_FAIL);
    CHECK(noAcmeChildren());
    CHECK(mappedUseAcme("useacme-renew.example.com") != NULL);

    // The cert children exit(), so flush what they would write again.
    fflush(NULL);
    useMap.renewCerts();
    for (int i = 0; i < 500
         && AcmeCertMap::getInstance().isRunning(configDir); ++i)
        usleep(20000);
    CHECK(!AcmeCertMap::getInstance().isRunning(configDir));
    CHECK(AcmeCertMap::getInstance().size() == 0);
    CHECK(AcmeVHostMap::getInstance().find("") == AcmeVHostMap::getInstance().end());
    CHECK(stubRuns(root, "--renew -d useacme-renew.example.com",
                   "-d www.useacme-renew.example.com") == 1);
    CHECK(stubRuns(root, "--renew -d useacme-wild.example.com",
                   "-d *.useacme-wild.example.com") == 1);
    CHECK(stubRuns(root, "--dns", NULL) == 0);
    CHECK(stubRuns(root, "useacme-noconf", NULL) == 0);
    CHECK(stubRuns(root, "--revoke", NULL) == 0);
    CHECK(access(orphan, F_OK) == 0);

    // Inspect the restored protections: only the orphan is unprotected.
    useMap.findDeleted();
    CHECK(acmeChildren() == 1);
    CHECK(access(orphan, F_OK) != 0);
    CHECK(access(fileOnly, F_OK) == 0);
    CHECK(access(failed, F_OK) == 0);

    resetAcmeConfig();
    CHECK(mappedUseAcme("useacme-renew.example.com") == NULL);
    CHECK(mappedUseAcme("useacme-wild.example.com") == NULL);
    mainConfig.setServerRoot(oldRoot.c_str());
    CHECK(removeAcmeRoot(root) == 0);
}


/* Queues a renewal of domain for the useacme-switch vhost, a wildcard one
 * validated with a DNS API when wildcard is set. */
static AcmeCert *queueRenewal(const char *domain, bool wildcard, bool force)
{
    AcmeCert *cert = AcmeCertMap::getInstance().doQueue("useacme-switch",
                                                        domain, true, "*:443");
    CHECK(cert != NULL);
    if (!cert)
        return NULL;
    cert->setRenew(true);
    cert->setForce(force);
    if (!wildcard)
        return cert;
    char alias[128];
    snprintf(alias, sizeof(alias), "*.%s", domain);
    cert->setWildcard(true);
    cert->setDnsApi("dns_test");
    cert->getAcmeAliasMap()->addAlias(domain, alias);
    return cert;
}


/* acme.sh --renew keeps the validation it saved in Le_Webroot, so a cert that
 * changes between HTTP-01 and a DNS API is issued again, while one that keeps
 * its validation is renewed. */
TEST(UseAcme_ValidationChangeIssuesAgain)
{
    char root[] = "/tmp/useacmetestXXXXXX";
    char certs[512], dir[512];
    bool ready = setupAcmeRoot(root, certs, sizeof(certs));
    CHECK(ready);
    if (!ready)
    {
        CHECK(removeAcmeRoot(root) == 0);
        return;
    }
    MainServerConfig &mainConfig = MainServerConfig::getInstance();
    const char *pOldRoot = mainConfig.getServerRoot();
    AutoStr2 oldRoot(pOldRoot ? pOldRoot : "");
    mainConfig.setServerRoot(root);
    char acmeDir[MAX_PATH_LEN], configDir[MAX_PATH_LEN];
    CHECK(UseAcme::acmeInstalled(acmeDir, configDir, sizeof(configDir)));
    resetAcmeConfig();
    makeCertDir(certs, "useacme-towild.example.com",
                "Le_Domain='useacme-towild.example.com'\n"
                "Le_Alt='no'\n"
                "Le_Webroot='stateless'\n", dir, sizeof(dir));
    makeCertDir(certs, "useacme-keepwild.example.com",
                "Le_Domain='useacme-keepwild.example.com'\n"
                "Le_Alt='*.useacme-keepwild.example.com'\n"
                "Le_Webroot='dns_test'\n", dir, sizeof(dir));
    makeCertDir(certs, "useacme-unwild.example.com",
                "Le_Domain='useacme-unwild.example.com'\n"
                "Le_Webroot='dns_test'\n"
                "Le_Alt='*.useacme-unwild.example.com'\n", dir, sizeof(dir));
    queueRenewal("useacme-towild.example.com", true, true);
    queueRenewal("useacme-keepwild.example.com", true, false);
    queueRenewal("useacme-unwild.example.com", false, true);

    // The cert children exit(), so flush what they would write again.
    fflush(NULL);
    AcmeCertMap &certMap = AcmeCertMap::getInstance();
    CHECK(certMap.beginCerts());
    for (int i = 0; i < 500 && certMap.isRunning(configDir); ++i)
        usleep(20000);
    CHECK(!certMap.isRunning(configDir));
    CHECK(certMap.size() == 0);
    CHECK(stubRuns(root, "--issue -d useacme-towild.example.com --dns dns_test "
                   "-d *.useacme-towild.example.com --force", NULL) == 1);
    CHECK(stubRuns(root, "--renew -d useacme-keepwild.example.com --dns dns_test "
                   "-d *.useacme-keepwild.example.com --server", NULL) == 1);
    CHECK(stubRuns(root, "--issue -d useacme-unwild.example.com --stateless "
                   "--force", NULL) == 1);
    CHECK(stubRuns(root, "--renew", "towild") == 0);
    CHECK(stubRuns(root, "--renew", "unwild") == 0);
    CHECK(stubRuns(root, "--revoke", NULL) == 0);

    resetAcmeConfig();
    mainConfig.setServerRoot(oldRoot.c_str());
    CHECK(removeAcmeRoot(root) == 0);
}


/* Returns true if the domain's conf in certs has the line wanted. */
static bool confHas(const char *certs, const char *domain, const char *wanted)
{
    char path[512], line[1024];
    snprintf(path, sizeof(path), "%s/%s_ecc/%s.conf", certs, domain, domain);
    FILE *fp = fopen(path, "r");
    if (!fp)
        return false;
    bool found = false;
    while (!found && fgets(line, sizeof(line), fp))
        found = !strcmp(line, wanted);
    fclose(fp);
    return found;
}


/* acme.sh saves the new names in Le_Alt before it validates them, so a failed
 * renewal or issue puts back the names the cert has: the next start then sees
 * the change and tries again. */
TEST(UseAcme_FailedCertKeepsAlts)
{
    char root[] = "/tmp/useacmetestXXXXXX";
    char certs[512], dir[512], path[512];
    bool ready = setupAcmeRoot(root, certs, sizeof(certs));
    if (ready)
    {
        // Fails like acme.sh does after saving Le_Alt, for the domain after -d.
        snprintf(path, sizeof(path), "%s/acme/acme.sh", root);
        ready = writeFile(path, "#!/bin/sh\necho \"$@\" >> \"$0.ran\"\n"
                          "for f in \"${0%/*}\"/../conf/cert/acme/certs/$3_ecc/$3.conf; do\n"
                          "  sed -i \"s/^Le_Alt=.*/Le_Alt='saved'/\" \"$f\"\n"
                          "done\nexit 1\n", 0700) == 0;
    }
    CHECK(ready);
    if (!ready)
    {
        CHECK(removeAcmeRoot(root) == 0);
        return;
    }
    MainServerConfig &mainConfig = MainServerConfig::getInstance();
    const char *pOldRoot = mainConfig.getServerRoot();
    AutoStr2 oldRoot(pOldRoot ? pOldRoot : "");
    mainConfig.setServerRoot(root);
    char acmeDir[MAX_PATH_LEN], configDir[MAX_PATH_LEN];
    CHECK(UseAcme::acmeInstalled(acmeDir, configDir, sizeof(configDir)));
    resetAcmeConfig();
    makeCertDir(certs, "useacme-failadd.example.com",
                "Le_Domain='useacme-failadd.example.com'\n"
                "Le_Alt='no'\n"
                "Le_Webroot='stateless'\n", dir, sizeof(dir));
    makeCertDir(certs, "useacme-failwild.example.com",
                "Le_Domain='useacme-failwild.example.com'\n"
                "Le_Alt='no'\n"
                "Le_Webroot='stateless'\n", dir, sizeof(dir));
    AcmeCert *cert = queueRenewal("useacme-failadd.example.com", false, true);
    if (cert)
        cert->getAcmeAliasMap()->addAlias("useacme-failadd.example.com",
                                          "a.useacme-failadd.example.com");
    queueRenewal("useacme-failwild.example.com", true, true);

    // The cert children exit(), so flush what they would write again.
    fflush(NULL);
    AcmeCertMap &certMap = AcmeCertMap::getInstance();
    CHECK(certMap.beginCerts());
    for (int i = 0; i < 500 && certMap.isRunning(configDir); ++i)
        usleep(20000);
    CHECK(!certMap.isRunning(configDir));
    CHECK(certMap.size() == 0);
    CHECK(stubRuns(root, "--renew -d useacme-failadd.example.com --stateless "
                   "-d a.useacme-failadd.example.com", NULL) == 1);
    CHECK(stubRuns(root, "--issue -d useacme-failwild.example.com --dns dns_test",
                   NULL) == 1);
    CHECK(confHas(certs, "useacme-failadd.example.com", "Le_Alt='no'\n"));
    CHECK(confHas(certs, "useacme-failwild.example.com", "Le_Alt='no'\n"));

    resetAcmeConfig();
    mainConfig.setServerRoot(oldRoot.c_str());
    CHECK(removeAcmeRoot(root) == 0);
}


/* Makes the folder of a cert acme.sh issued, with its key and cert. */
static void makeIssuedCert(const char *certs, const char *domain,
                           const char *conf, char *dir, int dirLen)
{
    char path[512];
    snprintf(dir, dirLen, "%s/%s_ecc", certs, domain);
    CHECK(mkdir(dir, 0700) == 0);
    snprintf(path, sizeof(path), "%s/%s.key", dir, domain);
    CHECK(writeFile(path, "key\n", 0600) == 0);
    snprintf(path, sizeof(path), "%s/%s.cer", dir, domain);
    CHECK(writeFile(path, "cert\n", 0600) == 0);
    snprintf(path, sizeof(path), "%s/%s.conf", dir, domain);
    writeConf(path, conf);
}


/* A cert whose vhost settings are wrong, or whose acme.sh settings have no
 * Le_Alt, is kept like one whose lookup failed: only removing its domain from
 * the settings revokes it.  The domains must resolve, so it needs DNS. */
TEST(UseAcme_SettingsMistakeKeepsCert)
{
    char root[] = "/tmp/useacmetestXXXXXX";
    char certs[512], wildDir[512], noAltDir[512];
    bool ready = setupAcmeRoot(root, certs, sizeof(certs));
    CHECK(ready);
    if (!ready)
    {
        CHECK(removeAcmeRoot(root) == 0);
        return;
    }
    MainServerConfig &mainConfig = MainServerConfig::getInstance();
    const char *pOldRoot = mainConfig.getServerRoot();
    AutoStr2 oldRoot(pOldRoot ? pOldRoot : "");
    mainConfig.setServerRoot(root);
    char acmeDir[MAX_PATH_LEN], configDir[MAX_PATH_LEN];
    CHECK(UseAcme::acmeInstalled(acmeDir, configDir, sizeof(configDir)));
    UseAcmeMap &useMap = UseAcmeMap::getInstance();
    resetAcmeConfig();
    if (!AcmeCertMap::getInstance().validateDomain("example.org", "*:443"))
    {
        printf("UseAcme_SettingsMistakeKeepsCert skipped: no DNS\n");
        mainConfig.setServerRoot(oldRoot.c_str());
        CHECK(removeAcmeRoot(root) == 0);
        return;
    }
    makeIssuedCert(certs, "example.com",
                   "Le_Domain='example.com'\n"
                   "Le_Alt='*.example.com'\n", wildDir, sizeof(wildDir));
    makeIssuedCert(certs, "example.net",
                   "Le_Domain='example.net'\n", noAltDir, sizeof(noAltDir));

    HttpVHost *pVHost = new HttpVHost("useacme-mistake");
    // A wildcard cert can't have another name besides its primary.
    CHECK(UseAcme::acmeVhost(pVHost, "example.com",
                             "*.example.com,example.org", "*:443") == NULL);
    CHECK(UseAcme::acmeVhost(pVHost, "example.net", NULL, "*:443") == NULL);
    CHECK(mappedUseAcme("example.com") == NULL);
    CHECK(mappedUseAcme("example.net") == NULL);

    // The revoke children exit(), so flush what they would write again.
    fflush(NULL);
    useMap.findDeleted();
    int status;
    CHECK(waitpid(-1, &status, 0) == -1 && errno == ECHILD);
    CHECK(access(wildDir, F_OK) == 0);
    CHECK(access(noAltDir, F_OK) == 0);
    CHECK(stubRuns(root, "", NULL) == 0);

    // Once no vhost lists them, they are revoked.
    pVHost->setAcme(2);
    UseAcme::vhostActivate(pVHost);
    delete pVHost;
    resetAcmeConfig();
    useMap.findDeleted();
    CHECK(waitpid(-1, &status, 0) > 0);
    CHECK(waitpid(-1, &status, 0) > 0);
    CHECK(access(wildDir, F_OK) != 0);
    CHECK(access(noAltDir, F_OK) != 0);
    CHECK(stubRuns(root, "--revoke -d example.com ", NULL) == 1);
    CHECK(stubRuns(root, "--revoke -d example.net ", NULL) == 1);

    mainConfig.setServerRoot(oldRoot.c_str());
    CHECK(removeAcmeRoot(root) == 0);
}


/* Explicit dns-01 (challenge dns-01 with an api and env) for ordinary names.
 * The vhosts are configured from real plain-config text, and the certs are
 * queued or built directly, so no DNS or HTTP is needed: the names end in
 * .invalid and a stub acme.sh records what would be run. */
#define DNS_ENV         "    env TEST=\"value\"\n"
#define DNS_PROVIDER    "    api dns_test\n" DNS_ENV
#define DNS_EXPLICIT    "    challenge dns-01\n" DNS_PROVIDER
/* The same opt-in as WebAdmin can save it: a suffix on the api. */
#define DNS_SUFFIX      "    api dns_test:all\n" DNS_ENV

/* Logs the arguments and the vhost's TEST variable. */
#define STUB_LOG        "#!/bin/sh\necho \"$@ TEST=$TEST\" >> \"$0.ran\"\n"
/* Fails like a rejected --issue --force: acme.sh has already saved the new
 * validation and names in the domain conf, for the domain after -d. */
#define STUB_FAIL       STUB_LOG \
    "f=\"${0%/*}/../conf/cert/acme/certs/$3_ecc/$3.conf\"\n" \
    "sed -i -e \"s/^Le_Webroot=.*/Le_Webroot='dns_test'/\" " \
    "-e \"s/^Le_Alt=.*/Le_Alt='saved'/\" \"$f\"\nexit 1\n"


class DnsFixture
{
public:
    /* The names a queued cert gets besides a.<domain>: no www, an inferred
     * www (what the listener map adds on its own) or a mapped one (listed in
     * the settings).  PRIMARY_ONLY has no other name at all, not even
     * a.<domain>. */
    enum { NO_WWW, INFERRED_WWW, MAPPED_WWW, PRIMARY_ONLY };

    DnsFixture()
        : m_ready(false)
        , m_parses(0)
        , m_numCtxs(0)
    {
        HttpServerConfig &config = HttpServerConfig::getInstance();
        m_oldAcme = config.getAcme();
        strcpy(m_root, "/tmp/useacmetestXXXXXX");
        m_ready = setupAcmeRoot(m_root, m_certs, sizeof(m_certs));
        CHECK(m_ready);
        if (!m_ready)
            return;
        MainServerConfig &mainConfig = MainServerConfig::getInstance();
        const char *pOldRoot = mainConfig.getServerRoot();
        m_oldRoot = pOldRoot ? pOldRoot : "";
        mainConfig.setServerRoot(m_root);
        char acmeDir[MAX_PATH_LEN];
        CHECK(UseAcme::acmeInstalled(acmeDir, m_configDir, sizeof(m_configDir)));
        config.setAcme(HttpServerConfig::ACME_OFF);
        resetAcmeConfig();
        plainconf::init();
        stub(STUB_LOG);
    }

    ~DnsFixture()
    {
        if (m_ready)
        {
            resetAcmeConfig();
            MainServerConfig::getInstance().setServerRoot(m_oldRoot.c_str());
        }
        HttpServerConfig::getInstance().setAcme(m_oldAcme);
        CHECK(removeAcmeRoot(m_root) == 0);
    }

    bool ready() const              {   return m_ready;     }
    const char *certs() const       {   return m_certs;     }
    const char *root() const        {   return m_root;      }

    void stub(const char *script)
    {
        char path[512];
        snprintf(path, sizeof(path), "%s/acme/acme.sh", m_root);
        CHECK(writeFile(path, script, 0700) == 0);
    }

    /* The number of acme.sh runs whose arguments contain both strings. */
    int runs(const char *arg1, const char *arg2 = NULL)
    {
        return stubRuns(m_root, arg1, arg2);
    }

    /* A vhost configured by parsing "vhssl { acme { enabled 2 <body> } }" the
     * way a plain config file is, one directive per line. */
    HttpVHost *vhost(const char *name, const char *body)
    {
        char path[512], text[1024];
        snprintf(path, sizeof(path), "%s/%s-%d.conf", m_root, name, ++m_parses);
        snprintf(text, sizeof(text),
                 "vhssl {\n  acme {\n    enabled 2\n%s  }\n}\n", body);
        CHECK(writeFile(path, text, 0600) == 0);
        HttpVHost *vh = new HttpVHost(name);
        XmlNode *root = plainconf::parseFile(path, "virtualHostConfig");
        CHECK(root != NULL);
        if (!root)
            return vh;
        const XmlNode *ssl = root->getChild("vhssl");
        const XmlNode *acme = ssl ? ssl->getChild("acme") : NULL;
        CHECK(acme != NULL);
        if (acme)
            vh->configAcme(acme);
        plainconf::release(root);
        return vh;
    }

    /* Queues a first issue of domain for vh the way a listener map does: the
     * required a.<domain> plus the www.<domain> asked for. */
    AcmeCert *queue(HttpVHost *vh, const char *domain, int www)
    {
        AcmeCert *cert = AcmeCertMap::getInstance().doQueue(vh->getName(),
                                                            domain, true,
                                                            "*:443");
        CHECK(cert != NULL);
        if (!cert || www == PRIMARY_ONLY)
            return cert;
        char alias[256];
        AcmeAliasMap *aliasMap = cert->getAcmeAliasMap();
        snprintf(alias, sizeof(alias), "a.%s", domain);
        AcmeAlias *acmeAlias = aliasMap->addAlias(domain, alias, false,
                                                  vh->getName());
        CHECK(acmeAlias != NULL);
        if (acmeAlias)
            acmeAlias->setExplicit(true);
        if (www == NO_WWW)
            return cert;
        snprintf(alias, sizeof(alias), "www.%s", domain);
        acmeAlias = aliasMap->addAlias(domain, alias, www == INFERRED_WWW,
                                       vh->getName());
        CHECK(acmeAlias != NULL);
        if (acmeAlias && www == MAPPED_WWW)
            acmeAlias->setExplicit(true);
        return cert;
    }

    /* An issued cert acme.sh saved with webroot, nextRenew and alts, in use
     * by vh with a placeholder SSL context so vhostActivate() needs no
     * listener config.  Its names are added with alias(). */
    UseAcme *existing(HttpVHost *vh, const char *domain, const char *webroot,
                      const char *nextRenew, const char *alts)
    {
        char conf[512], dir[512];
        snprintf(conf, sizeof(conf), "Le_Domain='%s'\nLe_Alt='%s'\n"
                 "Le_Webroot='%s'\nLe_NextRenewTime='%s'\n", domain, alts,
                 webroot, nextRenew);
        makeIssuedCert(m_certs, domain, conf, dir, sizeof(dir));
        UseAcme *useAcme = addUseAcme(vh, domain);
        // A blank address is NULL, which doQueue() copies with strlen().
        useAcme->setAddr("*:443");
        useAcme->setVhostOk(true);
        SslContext *ctx = new SslContext();
        CHECK(m_numCtxs < MAX_CTXS);
        if (m_numCtxs < MAX_CTXS)
        {
            m_ctxs[m_numCtxs].vh = vh;
            m_ctxs[m_numCtxs++].ctx = ctx;
        }
        useAcme->setSslContext(ctx);
        useAcme->rereadRenewal(m_configDir);
        return useAcme;
    }

    /* A name of useAcme: listed in the settings (explicit), the www the map
     * adds (optional), and/or one the cert already has (inCert). */
    void alias(UseAcme *useAcme, const char *name, bool optional,
               bool explicitName, bool inCert)
    {
        if (!useAcme)
            return;
        AcmeAlias *acmeAlias = useAcme->getAcmeAliasMap()->addAlias(
            useAcme->getDomain(), name, optional);
        CHECK(acmeAlias != NULL);
        if (!acmeAlias)
            return;
        acmeAlias->setExplicit(explicitName);
        acmeAlias->setInCert(inCert);
    }

    /* Forks the queued certs and waits for them. */
    bool run()
    {
        // The cert children exit(), so flush what they would write again.
        fflush(NULL);
        AcmeCertMap &certMap = AcmeCertMap::getInstance();
        bool ok = certMap.beginCerts();
        for (int i = 0; i < 500 && certMap.isRunning(m_configDir); ++i)
            usleep(20000);
        return ok && !certMap.isRunning(m_configDir);
    }

    /* What UseAcmeMap::renewCerts() does, which runs once a day per process
     * and is already used by the failed-reload test.  Only the .invalid
     * domains of these tests are renewed. */
    bool renewDue()
    {
        time_t now = time(NULL);
        UseAcmeMap &useMap = UseAcmeMap::getInstance();
        for (UseAcmeMap::iterator it = useMap.begin(); it != useMap.end();
             it = useMap.next(it))
        {
            UseAcme *useAcme = it.second();
            const char *domain = useAcme->getDomain();
            size_t len = strlen(domain);
            if (len > 8 && !strcmp(domain + len - 8, ".invalid")
                && now >= useAcme->getRenewal())
                UseAcme::setupRenew(useAcme, false, false);
        }
        return run();
    }

    /* Deep-deletes the vhost's ACME entries, then the vhost and the
     * placeholder SSL context it took over. */
    void drop(HttpVHost *vh)
    {
        vh->setAcme(2);
        UseAcme::vhostActivate(vh);
        vh->setParentSsl(0);
        // vh frees the one it was given; nothing owns the others.
        SslContext *owned = vh->getSslContext();
        int kept = 0;
        for (int i = 0; i < m_numCtxs; ++i)
        {
            if (m_ctxs[i].vh != vh)
                m_ctxs[kept++] = m_ctxs[i];
            else if (m_ctxs[i].ctx != owned)
                delete m_ctxs[i].ctx;
        }
        m_numCtxs = kept;
        delete vh;
    }

    /* True if the domain's Le_Alt lists name. */
    bool altHas(const char *domain, const char *name)
    {
        char path[512], line[1024], want[300];
        snprintf(path, sizeof(path), "%s/%s_ecc/%s.conf", m_certs, domain,
                 domain);
        FILE *fp = fopen(path, "r");
        if (!fp)
            return false;
        snprintf(want, sizeof(want), ",%s,", name);
        bool found = false;
        while (!found && fgets(line, sizeof(line), fp))
        {
            if (strncmp(line, "Le_Alt='", 8))
                continue;
            char alts[1100];
            snprintf(alts, sizeof(alts), ",%.*s,", (int)strcspn(&line[8], "'\n"),
                     &line[8]);
            found = strstr(alts, want) != NULL;
        }
        fclose(fp);
        return found;
    }

private:
    enum { MAX_CTXS = 8 };
    struct VhostCtx
    {
        HttpVHost  *vh;
        SslContext *ctx;
    };

    bool        m_ready;
    int         m_parses;
    int         m_numCtxs;
    VhostCtx    m_ctxs[MAX_CTXS];
    char        m_root[64];
    char        m_certs[512];
    char        m_configDir[MAX_PATH_LEN];
    AutoStr2    m_oldRoot;
    HttpServerConfig::AcmeConfigValues m_oldAcme;
};


/* challenge is dns-01 only when asked for with a usable api and env.  The
 * provider settings alone keep the default, and an explicit dns-01 that can
 * not work is marked invalid (2), never left to fall back to HTTP-01. */
TEST(UseAcme_DnsChallengeConfig)
{
    struct Case
    {
        const char *body;
        int         challenge;
    };
    static const Case cases[] = {
        { DNS_EXPLICIT, 1 },
        { DNS_PROVIDER, 0 },
        { "    challenge auto\n" DNS_PROVIDER, 0 },
        { "    challenge dns-01\n    api bogus\n" DNS_ENV, 2 },
        { "    challenge dns-01\n    api dns_test\n", 2 },
        { "    challenge dns-01\n    api dns_test\n    env TEST=value\n", 2 },
        { "    challenge dns-01\n", 2 },
        { "    challenge http-01\n" DNS_PROVIDER, 2 },
        // WebAdmin's opt-in: the ":all" suffix on api, kept as the plain hook.
        { DNS_SUFFIX, 1 },
        { "    api dns_test:ALL\n" DNS_ENV, 1 },
        { "    challenge dns-01\n" DNS_SUFFIX, 1 },
        { "    challenge auto\n" DNS_SUFFIX, 1 },
        { "    api dns_test:bogus\n" DNS_ENV, 2 },
        { "    api dns_test:\n" DNS_ENV, 2 },
        { "    api dns_te-st:all\n" DNS_ENV, 2 },
        { "    api dns_test:all\n", 2 },
        { "    api dns_test:all\n    env TEST=value\n", 2 },
        { "    challenge http-01\n" DNS_SUFFIX, 2 },
    };
    DnsFixture fx;
    if (!fx.ready())
        return;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i)
    {
        HttpVHost *vh = fx.vhost("useacme-dnscfg", cases[i].body);
        CHECK_EQUAL(1, vh->getAcme());
        CHECK_EQUAL(cases[i].challenge, vh->getAcmeChallenge());
        if (i < 3 || cases[i].challenge == 1)
        {
            CHECK(vh->getAcmeApi() && !strcmp(vh->getAcmeApi(), "dns_test"));
            CHECK(vh->getAcmeEnv()
                  && !strcmp(vh->getAcmeEnv(), "TEST=\"value\""));
        }
        delete vh;
    }
}


/* Explicit dns-01 validates ordinary names with the selected provider and the
 * vhost env.  The www.<domain> only the map inferred is left out (it would
 * need a port 80 probe), while one the settings list is required, so no
 * mapped name goes missing. */
TEST(UseAcme_ExplicitDnsIssuesOrdinaryNames)
{
    DnsFixture fx;
    if (!fx.ready())
        return;
    HttpVHost *vh = fx.vhost("useacme-dnsissue", DNS_EXPLICIT);
    CHECK(fx.queue(vh, "useacme-dnsinfer.invalid", DnsFixture::INFERRED_WWW));
    CHECK(fx.queue(vh, "useacme-dnsmapped.invalid", DnsFixture::MAPPED_WWW));
    CHECK(fx.queue(vh, "useacme-dnsplain.invalid", DnsFixture::NO_WWW));
    CHECK(fx.queue(vh, "useacme-dnsonly.invalid", DnsFixture::PRIMARY_ONLY));
    UseAcme::vhostActivate(vh);
    CHECK(fx.run());
    CHECK_EQUAL(1, fx.runs("--issue -d useacme-dnsinfer.invalid --dns dns_test",
                           "-d a.useacme-dnsinfer.invalid"));
    CHECK_EQUAL(0, fx.runs("www.useacme-dnsinfer.invalid"));
    CHECK_EQUAL(1, fx.runs("--issue -d useacme-dnsmapped.invalid --dns dns_test",
                           "-d a.useacme-dnsmapped.invalid"));
    CHECK_EQUAL(1, fx.runs("--issue -d useacme-dnsmapped.invalid --dns dns_test",
                           "-d www.useacme-dnsmapped.invalid"));
    CHECK_EQUAL(1, fx.runs("--issue -d useacme-dnsplain.invalid --dns dns_test "
                           "-d a.useacme-dnsplain.invalid --keylength ec-384 --server"));
    // A single name: the primary alone, with no -d for any other.
    CHECK_EQUAL(1, fx.runs("--issue -d useacme-dnsonly.invalid --dns dns_test "
                           "--keylength ec-384 --server"));
    CHECK_EQUAL(4, fx.runs("--issue", "TEST=\"value\""));
    CHECK_EQUAL(4, fx.runs("--dns dns_test"));
    CHECK_EQUAL(0, fx.runs("--stateless"));
    CHECK_EQUAL(0, fx.runs("--force"));
    CHECK_EQUAL(0, fx.runs("--renew"));
    fx.drop(vh);
}


/* The default is unchanged: api and env without "challenge dns-01" only serve
 * wildcard certs, and an ordinary name stays on stateless HTTP-01. */
TEST(UseAcme_ProviderConfigAloneStaysStateless)
{
    DnsFixture fx;
    if (!fx.ready())
        return;
    HttpVHost *vh = fx.vhost("useacme-dnsdefault", DNS_PROVIDER);
    CHECK(fx.queue(vh, "useacme-dnsdefault.invalid", DnsFixture::NO_WWW));
    AcmeCert *wild = AcmeCertMap::getInstance().doQueue(
        vh->getName(), "useacme-dnswild.invalid", true, "*:443");
    CHECK(wild != NULL);
    if (wild)
    {
        wild->setWildcard(true);
        wild->getAcmeAliasMap()->addAlias("useacme-dnswild.invalid",
                                          "*.useacme-dnswild.invalid", false,
                                          vh->getName());
    }
    UseAcme::vhostActivate(vh);
    CHECK(fx.run());
    CHECK_EQUAL(1, fx.runs("--issue -d useacme-dnsdefault.invalid --stateless "
                           "-d a.useacme-dnsdefault.invalid"));
    CHECK_EQUAL(1, fx.runs("--issue -d useacme-dnswild.invalid --dns dns_test "
                           "-d *.useacme-dnswild.invalid"));
    CHECK_EQUAL(1, fx.runs("--dns"));
    CHECK_EQUAL(1, fx.runs("--stateless"));
    fx.drop(vh);
}


/* Logs the arguments and how the run holds the lock: a run's own lock also
 * blocks a new lock on the file, so "exclusive" fails a shared try. */
#define STUB_LOCK   "#!/bin/sh\nl=\"${0%/*}/../conf/cert/acme/ols-acme.lock\"\n" \
    "if ! flock -n -s \"$l\" true; then m=exclusive\n" \
    "elif ! flock -n -x \"$l\" true; then m=shared\nelse m=none\nfi\n" \
    "echo \"$@ LOCK=$m\" >> \"$0.ran\"\n"


/* A DNS hook saves its credentials in the account conf acme.sh shares, so a
 * DNS run holds the lock alone while a stateless one shares it.  Both name
 * the account key and cert home in case a lost save dropped them. */
TEST(UseAcme_RunsLockAndPinAccountPaths)
{
    DnsFixture fx;
    if (!fx.ready())
        return;
    fx.stub(STUB_LOCK);
    HttpVHost *vh = fx.vhost("useacme-lockdns", DNS_EXPLICIT);
    HttpVHost *web = fx.vhost("useacme-lockweb", "");
    CHECK(fx.queue(vh, "useacme-lockdns.invalid", DnsFixture::PRIMARY_ONLY));
    CHECK(fx.queue(web, "useacme-lockweb.invalid", DnsFixture::PRIMARY_ONLY));
    UseAcme::vhostActivate(vh);
    UseAcme::vhostActivate(web);
    CHECK(fx.run());
    CHECK_EQUAL(1, fx.runs("-d useacme-lockdns.invalid --dns dns_test",
                           "LOCK=exclusive"));
    CHECK_EQUAL(1, fx.runs("-d useacme-lockweb.invalid --stateless",
                           "LOCK=shared"));
    char paths[1024];
    int configLen = (int)strlen(fx.certs()) - (int)strlen("/certs");
    snprintf(paths, sizeof(paths), "--accountkey %.*s/account.key "
             "--cert-home %s LOCK=", configLen, fx.certs(), fx.certs());
    CHECK_EQUAL(2, fx.runs(paths));
    fx.drop(vh);
    fx.drop(web);
}


TEST(UseAcme_LockRunsSharesOrExcludes)
{
    char dir[] = "/tmp/useacmelockXXXXXX", lockFile[64];
    CHECK(mkdtemp(dir) != NULL);
    snprintf(lockFile, sizeof(lockFile), "%s/ols-acme.lock", dir);
    int shared = AcmeCertMap::lockRuns(dir, false);
    CHECK(shared != -1);
    // flock() locks of two opens of the file conflict, even in one process.
    int other = open(lockFile, O_RDWR);
    CHECK(other != -1);
    CHECK_EQUAL(0, flock(other, LOCK_SH | LOCK_NB));
    CHECK_EQUAL(-1, flock(other, LOCK_EX | LOCK_NB));
    flock(other, LOCK_UN);
    close(shared);
    int exclusive = AcmeCertMap::lockRuns(dir, true);
    CHECK(exclusive != -1);
    CHECK_EQUAL(-1, flock(other, LOCK_SH | LOCK_NB));
    close(exclusive);
    CHECK_EQUAL(0, flock(other, LOCK_EX | LOCK_NB));
    close(other);
    unlink(lockFile);
    CHECK_EQUAL(0, rmdir(dir));
}


/* Throwaway keys; each thumbprint is what acme.sh 3.1's _calcjwk and
 * __calc_account_thumbprint give for it. */
static const struct
{
    const char *pem;
    int         nid;
    const char *thumb;
} s_accountKeys[] =
{
    {
        "-----BEGIN EC PRIVATE KEY-----\n"
        "MHcCAQEEIEYmceYg3zUqfkzOl44WwCk/odvylyy/2qG4wI0y63tXoAoGCCqGSM49\n"
        "AwEHoUQDQgAEaRwXLj6ow2hV4KGEWoe4BQXAjkx5s+WzhQkcChZHKjpHOUqoio0p\n"
        "ywur9EntO1IHNFWOvJXAz6pDaL9f5lkQTg==\n"
        "-----END EC PRIVATE KEY-----\n",
        NID_X9_62_prime256v1, "nA_ECUj6pOnKzDgT5lujKEFfzforJHwpi70cAiArTRU"
    },
    {
        "-----BEGIN EC PRIVATE KEY-----\n"
        "MIGkAgEBBDAg3McD5VRO/q/HuCfvEDI+pZKkCtQFTYCSusoZGZpT9aE1YnEbxDAn\n"
        "70/xnkIEXnqgBwYFK4EEACKhZANiAATiccsHngZWsLu85upDJdtfxJi6zx1k9XQE\n"
        "TPgXSHhyMF0Qt2Kb/uC1XAwQGtSKaSVbM2Uz5aZKo2Vgz5gL65XJtHA2VTF+ibGK\n"
        "hnUQegNgixt1dTs1KIz0Exo58/0yx94=\n"
        "-----END EC PRIVATE KEY-----\n",
        NID_secp384r1, "pBZR1ZRH3EAGmslPaKL_7WGZqnmLNKkKPSYCOHEVnwA"
    },
    {
        "-----BEGIN RSA PRIVATE KEY-----\n"
        "MIICWwIBAAKBgQCzteT98M2FmEkImVykiWZGsOCnQRC0aDlAmqgB2it3o7BCfjSC\n"
        "d2IMJ79ItQZ/qSRV9jzvUSUpKtk8tnmn8qMkJYdWvSiExX9lWx39xFZP/+dZK6EK\n"
        "ps70TFTUybBnlDLPBcGUVUbA4FatSbU6jy1PPxPEnKr8mX9l66kSMtfdqQIDAQAB\n"
        "AoGAc9lmbW22j9DEBA8ZcdhBXoDX0fpX0nT9s2//rnH+Y3naPoMtRo2/XyagYTaR\n"
        "oepfyiqazYv58Lf2ovTfKC16jNY5geFna8F9fXC1qsCDW5LvoZuWxWgM/VAAFKZw\n"
        "n9FRu1mNsfrdKpIVo8TCYR+XzRxWtJF1/PTmm0vmMSs1lCECQQDWjtE+M0jwePXP\n"
        "7IQm5TufNxBj0cyJllPXWCV9EztBkTteKHA545rc6FmEEsC4QY0Pqs4pFCwR+2Au\n"
        "3jTct5AbAkEA1mv9aDcITAZ9nNHPxG13tvS0VBiIJMTVmsPwp0esMJeDlt4mI7r0\n"
        "FodzXRV5Gbb9DtwWQCQVDnNMD3uf6MXNiwJAICOqkk+qWGM2Jxw9u3nREYt1CA7Q\n"
        "Pbfn/TT2AKNV1/+CThtunC1M8FRZvF/2wGMJV1R1p0+fPl5STRL6Bin1CwJAX6dF\n"
        "IJyMQv4SQ0cF3KbI5QE9ANcAxQZaE/SdAsLiebrdpQvtD7ty8Cn0uO2/XE1Zjqt3\n"
        "8Z0nF48vuyh3Kaw0CQJAY6YoeTd0zwZw7YXFICHSzhIC+hZ7TMJaUKKXqN/zeLDO\n"
        "7uLtsnHr2UCKhY7qNgiJH175lNY/NuHOc+ly+9T5sw==\n"
        "-----END RSA PRIVATE KEY-----\n",
        NID_undef, "x-h_POlNAMlWU9GZqfdr-mFaftkXYsvsyC5szsLcPNg"
    },
};


TEST(UseAcme_AccountThumbprintMatchesAcmeSh)
{
    char dir[] = "/tmp/useacmethumbXXXXXX", keyFile[64], thumb[64];
    CHECK(mkdtemp(dir) != NULL);
    snprintf(keyFile, sizeof(keyFile), "%s/account.key", dir);
    int nid;
    for (size_t i = 0; i < sizeof(s_accountKeys) / sizeof(s_accountKeys[0]);
         ++i)
    {
        CHECK_EQUAL(0, writeFile(keyFile, s_accountKeys[i].pem, 0600));
        CHECK(UseAcme::accountThumbprint(keyFile, thumb, sizeof(thumb), &nid));
        CHECK_EQUAL(s_accountKeys[i].thumb, thumb);
        CHECK_EQUAL(s_accountKeys[i].nid, nid);
    }
    // Neither a missing key nor one that is not a key gives a thumbprint.
    CHECK_EQUAL(0, writeFile(keyFile, "not a key\n", 0600));
    CHECK(!UseAcme::accountThumbprint(keyFile, thumb, sizeof(thumb), &nid));
    unlink(keyFile);
    CHECK(!UseAcme::accountThumbprint(keyFile, thumb, sizeof(thumb), &nid));
    CHECK_EQUAL(0, rmdir(dir));
}


/* acme.sh signs with the key its account conf names, which data/account.conf
 * points to; without one it is the key every run passes. */
TEST(UseAcme_AccountKeyPathFollowsAccountConf)
{
    char dir[] = "/tmp/useacmekeypathXXXXXX", path[256], file[128],
         expected[128];
    CHECK(mkdtemp(dir) != NULL);
    UseAcme::accountKeyPath(dir, path, sizeof(path));
    snprintf(expected, sizeof(expected), "%s/account.key", dir);
    CHECK_EQUAL(expected, path);

    snprintf(file, sizeof(file), "%s/data", dir);
    CHECK_EQUAL(0, mkdir(file, 0700));
    snprintf(file, sizeof(file), "%s/data/account.conf", dir);
    char text[256];
    snprintf(text, sizeof(text), "ACCOUNT_CONF_PATH=\"%s/account.conf\"\n",
             dir);
    CHECK_EQUAL(0, writeFile(file, text, 0600));
    snprintf(file, sizeof(file), "%s/account.conf", dir);
    CHECK_EQUAL(0, writeFile(file, "CERT_HOME='/x/certs'\n"
                             "ACCOUNT_KEY_PATH='/x/old.key'\n"
                             "ACCOUNT_KEY_PATH='/x/account.key'\n"
                             "SAVED_ACCOUNT_KEY_PATH='/x/no.key'\n", 0600));
    UseAcme::accountKeyPath(dir, path, sizeof(path));
    CHECK_EQUAL("/x/account.key", path);

    // A conf that lost the path: acme.sh uses the one passed to it.
    CHECK_EQUAL(0, writeFile(file, "SAVED_QC_X='y'\n", 0600));
    UseAcme::accountKeyPath(dir, path, sizeof(path));
    CHECK_EQUAL(expected, path);

    char cmd[128];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", dir);
    CHECK_EQUAL(0, system(cmd));
}


static AutoStr2 readAll(const char *path)
{
    AutoStr2 text;
    char buf[1024];
    FILE *fp = fopen(path, "r");
    size_t got;
    while (fp && (got = fread(buf, 1, sizeof(buf), fp)) > 0)
        text.append(buf, got);
    if (fp)
        fclose(fp);
    return text;
}


static const char *acmeParam(XmlNode *root)
{
    const XmlNode *list = root->getChild("modulelist", 1);
    const XmlNodeList *modules = list ? list->getChildren("module") : NULL;
    if (!modules)
        return NULL;
    for (XmlNodeList::const_iterator it = modules->begin();
         it != modules->end(); ++it)
        if (!strcasecmp((*it)->getChildValue("name", 1), "mod_acme"))
            return (*it)->getChildValue("param");
    return NULL;
}


#define CONF_HEAD   "serverName x\n\nmodule cache {\nenableCache 0\n}\n\n" \
                    "module mod_acme {\nacmeEnable 1\n"
#define CONF_TAIL   "}\n\nlistener Default {\naddress *:8080\n}\n"

/* A thumbprint that is not the account key's is replaced before mod_acme
 * reads it, and on the config file's one line, which keeps its mode. */
TEST(UseAcme_ThumbprintFollowsAccountKey)
{
    char dir[] = "/tmp/useacmethumbconfXXXXXX", conf[128];
    CHECK(mkdtemp(dir) != NULL);
    snprintf(conf, sizeof(conf), "%s/httpd_config.conf", dir);
    const char *newThumb = s_accountKeys[1].thumb;
    CHECK_EQUAL(0, writeFile(conf, CONF_HEAD "acmeThumbPrint   oldThumb  \n"
                             CONF_TAIL, 0640));
    plainconf::init();
    XmlNode *root = plainconf::parseFile(conf, "httpServerConfig");
    CHECK(root != NULL);
    if (root)
    {
        CHECK(UseAcme::applyThumbprint(root, newThumb, conf, true));
        AutoStr2 param(acmeParam(root));
        CHECK(param.c_str() && strstr(param.c_str(), newThumb));
        CHECK(param.c_str() && !strstr(param.c_str(), "oldThumb"));
        AutoStr2 expected(CONF_HEAD "acmeThumbPrint   ");
        expected.append(newThumb, strlen(newThumb));
        expected.append("  \n" CONF_TAIL, sizeof("  \n" CONF_TAIL) - 1);
        CHECK_EQUAL(expected.c_str(), readAll(conf).c_str());
        struct stat st;
        CHECK(stat(conf, &st) == 0 && (st.st_mode & 07777) == 0640);
        // Once it matches, nothing changes.
        CHECK(!UseAcme::applyThumbprint(root, newThumb, conf, true));
        plainconf::release(root);
    }

    // A config test replaces it in memory only.
    CHECK_EQUAL(0, writeFile(conf, CONF_HEAD "acmeThumbPrint oldThumb\n"
                             CONF_TAIL, 0600));
    root = plainconf::parseFile(conf, "httpServerConfig");
    CHECK(root != NULL);
    if (root)
    {
        CHECK(UseAcme::applyThumbprint(root, newThumb, conf, false));
        CHECK(strstr(readAll(conf).c_str(), "acmeThumbPrint oldThumb\n"));
        plainconf::release(root);
    }

    /* The config keeps the last of two lines, which is replaced in memory;
     * in the file, which one counts is left to the admin. */
    const char *twoLines = CONF_HEAD "acmeThumbPrint first\n"
                           "acmeThumbPrint oldThumb\n" CONF_TAIL;
    CHECK_EQUAL(0, writeFile(conf, twoLines, 0600));
    root = plainconf::parseFile(conf, "httpServerConfig");
    CHECK(root != NULL);
    if (root)
    {
        CHECK(UseAcme::applyThumbprint(root, newThumb, conf, true));
        AutoStr2 param(acmeParam(root));
        CHECK(param.c_str() && strstr(param.c_str(), newThumb));
        CHECK(param.c_str() && !strstr(param.c_str(), "oldThumb"));
        CHECK_EQUAL(twoLines, readAll(conf).c_str());
        plainconf::release(root);
    }

    char newFile[160];
    snprintf(newFile, sizeof(newFile), "%s.ols-new", conf);
    CHECK(access(newFile, F_OK) != 0);
    // plainconf leaves copies of what it parsed next to the file.
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", dir);
    CHECK_EQUAL(0, system(cmd));
}


/* Logs like STUB_LOCK.  A --register-account run copies acme/<file> to the
 * --accountkey path, as acme.sh creates a missing key, and exits with rc. */
#define STUB_REKEY(file, rc)    STUB_LOCK \
    "k=; p=; for a; do [ \"$p\" = --accountkey ] && k=\"$a\"; p=\"$a\"; done\n" \
    "case \" $* \" in *\" --register-account \"*) " \
    "cp \"${0%/*}/" file "\" \"$k\" || exit 1;; esac\nexit " #rc "\n"

/* Writes the account key (s_accountKeys[key], or none for -1), the old key
 * set aside (prev, or none for -1) and the keys a stub may copy. */
static void rekeySetup(const char *root, int key, int prev, char *keyFile,
                       char *prevFile, size_t len)
{
    char path[512];
    snprintf(keyFile, len, "%s/conf/cert/acme/account.key", root);
    snprintf(prevFile, len, "%s/conf/cert/acme/account.key.ols-prev", root);
    if (key >= 0)
        CHECK_EQUAL(0, writeFile(keyFile, s_accountKeys[key].pem, 0600));
    if (prev >= 0)
        CHECK_EQUAL(0, writeFile(prevFile, s_accountKeys[prev].pem, 0600));
    const char *names[] = { "p256.pem", "p384.pem", "rsa.pem" };
    for (int i = 0; i < 3; ++i)
    {
        snprintf(path, sizeof(path), "%s/acme/%s", root, names[i]);
        CHECK_EQUAL(0, writeFile(path, s_accountKeys[i].pem, 0600));
    }
}


/* A P-256 account key is replaced by a P-384 one that acme.sh creates and
 * registers, under the exclusive run lock, even with no cert queued.  The
 * old key is kept aside; a cert queued then waits for the restart. */
TEST(UseAcme_AccountRekeysToP384)
{
    DnsFixture fx;
    if (!fx.ready())
        return;
    char keyFile[512], prevFile[512];
    rekeySetup(fx.root(), 0, -1, keyFile, prevFile, sizeof(keyFile));
    fx.stub(STUB_REKEY("p384.pem", 0));
    CHECK(fx.run());
    CHECK_EQUAL(1, fx.runs("--register-account --server "
                           "https://acme.invalid/directory --accountkeylength "
                           "ec-384 --accountkey", "LOCK=exclusive"));
    CHECK_EQUAL(1, fx.runs(""));
    CHECK_EQUAL(s_accountKeys[1].pem, readAll(keyFile).c_str());
    CHECK_EQUAL(s_accountKeys[0].pem, readAll(prevFile).c_str());

    // P-384 now: nothing more to do.
    CHECK(fx.run());
    CHECK_EQUAL(1, fx.runs(""));

    rekeySetup(fx.root(), 2, -1, keyFile, prevFile, sizeof(keyFile));
    HttpVHost *vh = fx.vhost("useacme-rekeyq", "");
    CHECK(fx.queue(vh, "useacme-rekeyq.invalid", DnsFixture::PRIMARY_ONLY));
    UseAcme::vhostActivate(vh);
    CHECK(fx.run());
    CHECK_EQUAL(2, fx.runs("--register-account"));
    CHECK_EQUAL(0, fx.runs("useacme-rekeyq.invalid"));
    CHECK_EQUAL(s_accountKeys[1].pem, readAll(keyFile).c_str());
    CHECK_EQUAL(s_accountKeys[2].pem, readAll(prevFile).c_str());
    fx.drop(vh);
}


/* A failed registration, or one that leaves a key of another type, puts the
 * old key back; the queued cert is then requested with it. */
TEST(UseAcme_AccountRekeyFailureKeepsKey)
{
    DnsFixture fx;
    if (!fx.ready())
        return;
    char keyFile[512], prevFile[512];
    rekeySetup(fx.root(), 0, -1, keyFile, prevFile, sizeof(keyFile));
    fx.stub(STUB_REKEY("p384.pem", 1));
    HttpVHost *vh = fx.vhost("useacme-rekeyfail", "");
    CHECK(fx.queue(vh, "useacme-rekeyfail.invalid", DnsFixture::PRIMARY_ONLY));
    UseAcme::vhostActivate(vh);
    CHECK(fx.run());
    CHECK_EQUAL(1, fx.runs("--register-account", "LOCK=exclusive"));
    CHECK_EQUAL(1, fx.runs("-d useacme-rekeyfail.invalid", "LOCK=shared"));
    CHECK_EQUAL(s_accountKeys[0].pem, readAll(keyFile).c_str());
    CHECK(access(prevFile, F_OK) == -1);

    fx.stub(STUB_REKEY("rsa.pem", 0));
    CHECK(fx.run());
    CHECK_EQUAL(2, fx.runs("--register-account"));
    CHECK_EQUAL(s_accountKeys[0].pem, readAll(keyFile).c_str());
    CHECK(access(prevFile, F_OK) == -1);
    fx.drop(vh);
}


/* A key set aside by a switch that stopped midway is put back and switched;
 * no key at all is left for acme.sh to create. */
TEST(UseAcme_AccountRekeyRecoversSetAsideKey)
{
    DnsFixture fx;
    if (!fx.ready())
        return;
    char keyFile[512], prevFile[512];
    rekeySetup(fx.root(), -1, -1, keyFile, prevFile, sizeof(keyFile));
    fx.stub(STUB_REKEY("p384.pem", 0));
    CHECK(fx.run());
    CHECK_EQUAL(0, fx.runs(""));
    CHECK(access(keyFile, F_OK) == -1);

    rekeySetup(fx.root(), -1, 0, keyFile, prevFile, sizeof(keyFile));
    CHECK(fx.run());
    CHECK_EQUAL(1, fx.runs("--register-account", "LOCK=exclusive"));
    CHECK_EQUAL(s_accountKeys[1].pem, readAll(keyFile).c_str());
    CHECK_EQUAL(s_accountKeys[0].pem, readAll(prevFile).c_str());
}


/* WebAdmin's "<hook>:all" opt-in orders ordinary names and wildcards with
 * the plain hook: acme.sh never sees the suffix. */
TEST(UseAcme_ApiSuffixIssuesWithPlainHook)
{
    DnsFixture fx;
    if (!fx.ready())
        return;
    HttpVHost *vh = fx.vhost("useacme-dnssuffix", DNS_SUFFIX);
    CHECK(fx.queue(vh, "useacme-dnssuffix.invalid", DnsFixture::NO_WWW));
    AcmeCert *wild = AcmeCertMap::getInstance().doQueue(
        vh->getName(), "useacme-dnssufwild.invalid", true, "*:443");
    CHECK(wild != NULL);
    if (wild)
    {
        wild->setWildcard(true);
        wild->getAcmeAliasMap()->addAlias("useacme-dnssufwild.invalid",
                                          "*.useacme-dnssufwild.invalid", false,
                                          vh->getName());
    }
    UseAcme::vhostActivate(vh);
    CHECK(fx.run());
    CHECK_EQUAL(1, fx.runs("--issue -d useacme-dnssuffix.invalid --dns dns_test "
                           "-d a.useacme-dnssuffix.invalid"));
    CHECK_EQUAL(1, fx.runs("--issue -d useacme-dnssufwild.invalid --dns dns_test "
                           "-d *.useacme-dnssufwild.invalid"));
    CHECK_EQUAL(2, fx.runs("--issue", "TEST=\"value\""));
    CHECK_EQUAL(0, fx.runs(":all"));
    CHECK_EQUAL(0, fx.runs("--stateless"));
    fx.drop(vh);
}


/* An explicit dns-01 that can not work (a provider without the dns_ prefix, no
 * env, an env that is not NAME="value", a challenge that is not understood)
 * orders nothing at all, not even with --stateless: neither a first issue nor
 * the renewal of a cert issued before.  That cert and its saved settings are
 * not removed, revoked or changed. */
TEST(UseAcme_InvalidExplicitDnsOrdersNothing)
{
    static const char *bodies[] = {
        "    challenge dns-01\n    api bogus\n" DNS_ENV,
        "    challenge dns-01\n    api dns_test\n",
        "    challenge dns-01\n    api dns_test\n    env TEST=value\n",
        "    challenge http-01\n" DNS_PROVIDER,
        "    api dns_test:bogus\n" DNS_ENV,
    };
    DnsFixture fx;
    if (!fx.ready())
        return;
    for (int i = 0; i < (int)(sizeof(bodies) / sizeof(bodies[0])); ++i)
    {
        char name[64], old[64], fresh[64], dir[512];
        snprintf(name, sizeof(name), "useacme-baddns%d", i);
        snprintf(old, sizeof(old), "useacme-baddnsold%d.invalid", i);
        snprintf(fresh, sizeof(fresh), "useacme-baddnsnew%d.invalid", i);
        snprintf(dir, sizeof(dir), "%s/%s_ecc", fx.certs(), old);
        HttpVHost *vh = fx.vhost(name, bodies[i]);
        CHECK_EQUAL(2, vh->getAcmeChallenge());
        fx.existing(vh, old, "stateless", "1", "no");
        CHECK(fx.queue(vh, fresh, DnsFixture::NO_WWW));
        UseAcme::vhostActivate(vh);
        CHECK(fx.renewDue());
        CHECK_EQUAL(0, fx.runs(""));
        CHECK(queuedCert(old) == NULL);
        CHECK(queuedCert(fresh) == NULL);
        CHECK(confHas(fx.certs(), old, "Le_Webroot='stateless'\n"));
        CHECK(confHas(fx.certs(), old, "Le_Alt='no'\n"));
        fflush(NULL);
        UseAcmeMap::getInstance().findDeleted();
        CHECK(noAcmeChildren());
        CHECK(access(dir, F_OK) == 0);
        CHECK_EQUAL(0, fx.runs(""));
        fx.drop(vh);
    }
}


/* A cert saved as stateless moves to the explicit provider only when it is
 * due, issued again with --force: --renew would keep the saved Le_Webroot.
 * One that is not due is left alone. */
TEST(UseAcme_ExplicitDnsMigratesStatelessWhenDue)
{
    DnsFixture fx;
    if (!fx.ready())
        return;
    HttpVHost *due = fx.vhost("useacme-migdue", DNS_EXPLICIT);
    HttpVHost *later = fx.vhost("useacme-miglater", DNS_EXPLICIT);
    fx.existing(due, "useacme-migdue.invalid", "stateless", "1", "no");
    fx.existing(later, "useacme-miglater.invalid", "stateless", "4102444800",
                "no");
    UseAcme::vhostActivate(due);
    UseAcme::vhostActivate(later);
    CHECK(fx.renewDue());
    CHECK_EQUAL(1, fx.runs("--issue -d useacme-migdue.invalid --dns dns_test "
                           "--force --keylength ec-384 --server"));
    CHECK_EQUAL(0, fx.runs("--renew"));
    CHECK_EQUAL(0, fx.runs("--stateless"));
    CHECK_EQUAL(0, fx.runs("useacme-miglater"));
    fx.drop(due);
    fx.drop(later);
}


/* acme.sh saves the new validation and names before it validates them.  When
 * the migration fails the cert gets back the Le_Webroot and Le_Alt it had, so
 * it is still due and the next scheduled run migrates it again. */
TEST(UseAcme_FailedMigrationRestoresMetadataAndRetries)
{
    DnsFixture fx;
    if (!fx.ready())
        return;
    fx.stub(STUB_FAIL);
    HttpVHost *vh = fx.vhost("useacme-migfail", DNS_EXPLICIT);
    fx.existing(vh, "useacme-migfail.invalid", "stateless", "1", "no");
    UseAcme::vhostActivate(vh);
    for (int attempt = 1; attempt <= 2; ++attempt)
    {
        CHECK(fx.renewDue());
        CHECK_EQUAL(attempt, fx.runs("--issue -d useacme-migfail.invalid "
                                     "--dns dns_test --force --keylength ec-384 --server"));
        CHECK(confHas(fx.certs(), "useacme-migfail.invalid",
                      "Le_Webroot='stateless'\n"));
        CHECK(confHas(fx.certs(), "useacme-migfail.invalid", "Le_Alt='no'\n"));
        CHECK(confHas(fx.certs(), "useacme-migfail.invalid",
                      "Le_NextRenewTime='1'\n"));
    }
    CHECK_EQUAL(0, fx.runs("--renew"));
    fx.drop(vh);
}


/* A scheduled renewal selects the explicit provider too.  The saved method
 * already matches, so it is renewed, not issued again.  A mapped name stays in
 * the run and Le_Alt, and so does a www the cert already has, while a www only
 * the map inferred, which the cert does not have, is not added. */
TEST(UseAcme_ScheduledRenewalUsesExplicitDnsAndMappedNames)
{
    DnsFixture fx;
    if (!fx.ready())
        return;
    HttpVHost *vh = fx.vhost("useacme-dnsrenew", DNS_EXPLICIT);
    UseAcme *kept = fx.existing(vh, "useacme-renewkeep.invalid", "dns_test",
                                "1", "a.useacme-renewkeep.invalid,"
                                "www.useacme-renewkeep.invalid");
    fx.alias(kept, "a.useacme-renewkeep.invalid", false, true, true);
    fx.alias(kept, "www.useacme-renewkeep.invalid", true, false, true);
    UseAcme *inferred = fx.existing(vh, "useacme-renewnew.invalid", "dns_test",
                                    "1", "a.useacme-renewnew.invalid");
    fx.alias(inferred, "a.useacme-renewnew.invalid", false, true, true);
    fx.alias(inferred, "www.useacme-renewnew.invalid", true, false, false);
    UseAcme::vhostActivate(vh);
    CHECK(fx.renewDue());
    CHECK_EQUAL(1, fx.runs("--renew -d useacme-renewkeep.invalid --dns dns_test",
                           "-d a.useacme-renewkeep.invalid"));
    CHECK_EQUAL(1, fx.runs("--renew -d useacme-renewkeep.invalid --dns dns_test",
                           "-d www.useacme-renewkeep.invalid"));
    CHECK_EQUAL(1, fx.runs("--renew -d useacme-renewnew.invalid --dns dns_test "
                           "-d a.useacme-renewnew.invalid --server"));
    CHECK_EQUAL(0, fx.runs("www.useacme-renewnew.invalid"));
    CHECK_EQUAL(2, fx.runs("--renew", "TEST=\"value\""));
    CHECK_EQUAL(0, fx.runs("--issue"));
    CHECK_EQUAL(0, fx.runs("--force"));
    CHECK_EQUAL(0, fx.runs("--stateless"));
    CHECK(fx.altHas("useacme-renewkeep.invalid",
                    "a.useacme-renewkeep.invalid"));
    CHECK(fx.altHas("useacme-renewkeep.invalid",
                    "www.useacme-renewkeep.invalid"));
    CHECK(!fx.altHas("useacme-renewnew.invalid",
                     "www.useacme-renewnew.invalid"));
    fx.drop(vh);
}


/* A cert only a certificate setting uses has no vhost to pick a method, so it
 * is renewed as acme.sh saved it with a plain --renew: no --dns, no
 * --stateless, not issued again or forced, whichever method it was saved
 * with. */
TEST(UseAcme_FileOnlyRenewalStaysSaved)
{
    DnsFixture fx;
    if (!fx.ready())
        return;
    char dir[512];
    HttpServer &server = HttpServer::getInstance();
    server.beginConfig();
    makeCertDir(fx.certs(), "useacme-filedns.invalid",
                "Le_Domain='useacme-filedns.invalid'\n"
                "Le_Alt='www.useacme-filedns.invalid'\n"
                "Le_Webroot='dns_test'\n"
                "Le_NextRenewTime='1'\n", dir, sizeof(dir));
    makeCertDir(fx.certs(), "useacme-filestateless.invalid",
                "Le_Domain='useacme-filestateless.invalid'\n"
                "Le_Alt='no'\n"
                "Le_Webroot='stateless'\n"
                "Le_NextRenewTime='1'\n", dir, sizeof(dir));
    server.endConfig(0);
    CHECK(noAcmeChildren());
    CHECK(fx.renewDue());
    CHECK_EQUAL(1, fx.runs("--renew -d useacme-filedns.invalid "
                           "-d www.useacme-filedns.invalid --server"));
    CHECK_EQUAL(1, fx.runs("--renew -d useacme-filestateless.invalid "
                           "--server"));
    CHECK_EQUAL(2, fx.runs("--renew"));
    CHECK_EQUAL(0, fx.runs("--issue"));
    CHECK_EQUAL(0, fx.runs("--force"));
    CHECK_EQUAL(0, fx.runs("--dns"));
    CHECK_EQUAL(0, fx.runs("--stateless"));
    CHECK_EQUAL(0, fx.runs("--revoke"));
}


/* Fails after acme.sh has replaced the key and CSR and saved the new key
 * type, as it does before the CA validates the names. */
#define STUB_REKEY_FAIL STUB_LOG \
    "d=\"${0%/*}/../conf/cert/acme/certs/$3_ecc\"\n" \
    "echo new > \"$d/$3.key\"\necho new > \"$d/$3.csr\"\n" \
    "sed -i \"s/^Le_Keylength=.*/Le_Keylength='ec-384'/\" \"$d/$3.conf\"\n" \
    "exit 1\n"


/* True if the cert dir file <domain>.<ext><suffix> holds content, or with a
 * NULL content, if it does not exist. */
static bool certFileIs(const char *certs, const char *domain, const char *ext,
                       const char *suffix, const char *content)
{
    char path[512], text[64];
    snprintf(path, sizeof(path), "%s/%s_ecc/%s.%s%s", certs, domain, domain,
             ext, suffix);
    FILE *fp = fopen(path, "r");
    if (!fp)
        return !content;
    size_t len = fread(text, 1, sizeof(text) - 1, fp);
    fclose(fp);
    text[len] = 0;
    return content && !strcmp(text, content);
}


/* Writes the key type of an issued cert's acme.sh conf, and gives it a CSR. */
static void oldKey(const char *certs, const char *domain, const char *keylength)
{
    char path[512];
    snprintf(path, sizeof(path), "%s/%s_ecc/%s.conf", certs, domain, domain);
    CHECK(UseAcme::writeKeylength(path, keylength));
    snprintf(path, sizeof(path), "%s/%s_ecc/%s.csr", certs, domain, domain);
    CHECK(writeFile(path, "csr\n", 0600) == 0);
}


/* acme.sh --renew keeps the key type it saved, so a due cert with an older
 * one is forced, with Le_Keylength set to the new type first.  The previous
 * key and CSR, set aside for the run, are dropped once it succeeds. */
TEST(UseAcme_OldKeyTypeRenewsWithNewKey)
{
    DnsFixture fx;
    if (!fx.ready())
        return;
    HttpVHost *vh = fx.vhost("useacme-rekey", DNS_EXPLICIT);
    fx.existing(vh, "useacme-rekey.invalid", "dns_test", "1", "no");
    oldKey(fx.certs(), "useacme-rekey.invalid", "ec-256");
    UseAcme::vhostActivate(vh);
    CHECK(fx.renewDue());
    CHECK_EQUAL(1, fx.runs("--renew -d useacme-rekey.invalid --dns dns_test",
                           "--force"));
    CHECK_EQUAL(0, fx.runs("--issue"));
    CHECK(confHas(fx.certs(), "useacme-rekey.invalid",
                  "Le_Keylength='ec-384'\n"));
    CHECK(certFileIs(fx.certs(), "useacme-rekey.invalid", "key",
                     ".ols-prev", NULL));
    CHECK(certFileIs(fx.certs(), "useacme-rekey.invalid", "csr",
                     ".ols-prev", NULL));
    fx.drop(vh);
}


/* acme.sh replaces the key before the CA validates the names, and the cert
 * left in place must keep the key it was issued for: a failed run puts back
 * the previous key, CSR and key type, so the next run tries again. */
TEST(UseAcme_FailedRekeyRestoresKey)
{
    DnsFixture fx;
    if (!fx.ready())
        return;
    fx.stub(STUB_REKEY_FAIL);
    HttpVHost *vh = fx.vhost("useacme-rekeyfail", DNS_EXPLICIT);
    fx.existing(vh, "useacme-rekeyfail.invalid", "dns_test", "1", "no");
    oldKey(fx.certs(), "useacme-rekeyfail.invalid", "ec-256");
    UseAcme::vhostActivate(vh);
    for (int attempt = 1; attempt <= 2; ++attempt)
    {
        CHECK(fx.renewDue());
        CHECK_EQUAL(attempt, fx.runs("--renew -d useacme-rekeyfail.invalid",
                                     "--force"));
        CHECK(confHas(fx.certs(), "useacme-rekeyfail.invalid",
                      "Le_Keylength='ec-256'\n"));
        CHECK(certFileIs(fx.certs(), "useacme-rekeyfail.invalid", "key", "",
                         "key\n"));
        CHECK(certFileIs(fx.certs(), "useacme-rekeyfail.invalid", "csr", "",
                         "csr\n"));
        CHECK(certFileIs(fx.certs(), "useacme-rekeyfail.invalid", "key",
                         ".ols-prev", NULL));
    }
    fx.drop(vh);
}


/* A cert only a certificate setting uses is renewed at once when its key
 * type is older, even long before its renewal time, and forced so acme.sh
 * does not skip it.  One with the current type waits. */
TEST(UseAcme_FileOnlyOldKeyTypeRenewsNow)
{
    DnsFixture fx;
    if (!fx.ready())
        return;
    char dir[512];
    HttpServer &server = HttpServer::getInstance();
    server.beginConfig();
    makeCertDir(fx.certs(), "useacme-fileold.invalid",
                "Le_Domain='useacme-fileold.invalid'\n"
                "Le_Alt='no'\n"
                "Le_Webroot='dns_test'\n"
                "Le_Keylength='ec-256'\n"
                "Le_NextRenewTime='4102444800'\n", dir, sizeof(dir));
    makeCertDir(fx.certs(), "useacme-filenew.invalid",
                "Le_Domain='useacme-filenew.invalid'\n"
                "Le_Alt='no'\n"
                "Le_Webroot='dns_test'\n"
                "Le_NextRenewTime='4102444800'\n", dir, sizeof(dir));
    server.endConfig(0);
    CHECK(noAcmeChildren());
    CHECK(fx.renewDue());
    CHECK_EQUAL(1, fx.runs("--renew -d useacme-fileold.invalid --force "
                           "--server"));
    CHECK_EQUAL(0, fx.runs("useacme-filenew"));
    CHECK(confHas(fx.certs(), "useacme-fileold.invalid",
                  "Le_Keylength='ec-384'\n"));
}


/* Vhosts that share a cert but disagree on how to validate it (explicit dns-01
 * against the default, two providers, or an invalid dns-01) order nothing,
 * whichever vhost is activated first.  Two vhosts that agree order it once. */
TEST(UseAcme_SharedCertConflictSuppressesOrder)
{
    struct Case
    {
        const char *bodyA;
        const char *bodyB;
        int         orders;
    };
    static const Case cases[] = {
        { DNS_EXPLICIT, "", 0 },
        { DNS_EXPLICIT, DNS_PROVIDER, 0 },
        { DNS_EXPLICIT, "    challenge dns-01\n    api dns_other\n" DNS_ENV, 0 },
        { DNS_EXPLICIT, "    challenge dns-01\n    api bogus\n" DNS_ENV, 0 },
        { DNS_EXPLICIT, DNS_EXPLICIT, 1 },
    };
    DnsFixture fx;
    if (!fx.ready())
        return;
    int n = 0;
    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); ++c)
    {
        for (int reversed = 0; reversed < 2; ++reversed, ++n)
        {
            char domain[64], issue[160];
            snprintf(domain, sizeof(domain), "useacme-shared%d.invalid", n);
            snprintf(issue, sizeof(issue), "--issue -d %s --dns dns_test",
                     domain);
            HttpVHost *a = fx.vhost("useacme-sharea", cases[c].bodyA);
            HttpVHost *b = fx.vhost("useacme-shareb", cases[c].bodyB);
            AcmeCert *cert = fx.queue(a, domain, DnsFixture::NO_WWW);
            CHECK(cert != NULL);
            CHECK(fx.queue(b, domain, DnsFixture::NO_WWW) == cert);
            UseAcme::vhostActivate(reversed ? b : a);
            UseAcme::vhostActivate(reversed ? a : b);
            CHECK(fx.run());
            if (cases[c].orders)
                CHECK_EQUAL(1, fx.runs(issue));
            else
                CHECK_EQUAL(0, fx.runs(domain));
            fx.drop(a);
            fx.drop(b);
            CHECK(queuedCert(domain) == NULL);
        }
    }
}


/* An IPv4-only name on an IPv6 listener is left to the IPv4 listener, so its
 * failed lookup there is only logged at debug level.  Needs DNS, and
 * github.com to have no IPv6 address. */
TEST(UseAcme_ResolvesInOtherFamily)
{
    AcmeCertMap &certMap = AcmeCertMap::getInstance();
    if (!certMap.validateDomain("github.com", "*:443")
        || certMap.validateDomain("github.com", "[ANY]:443"))
    {
        printf("UseAcme_ResolvesInOtherFamily skipped: no DNS, or github.com "
               "has an IPv6 address\n");
        return;
    }
    CHECK(certMap.resolvesInOtherFamily("github.com", "[ANY]:443"));
    CHECK(certMap.resolvesInOtherFamily("*.github.com", "[ANY]:443"));
    CHECK(!certMap.resolvesInOtherFamily("github.com", "*:443"));
    CHECK(!certMap.resolvesInOtherFamily("nonexistent.invalid", "[ANY]:443"));
    CHECK(!certMap.resolvesInOtherFamily("nonexistent.invalid", "*:443"));
}

#endif
