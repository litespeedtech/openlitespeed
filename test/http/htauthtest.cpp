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

#include <http/authuser.h>
#include <http/htauth.h>
#include <http/httpstatuscode.h>
#include <http/httpvhost.h>
#include <http/userdir.h>
#include <lsr/ls_odc.h>
#include <main/configctx.h>
#include <util/datetime.h>
#include <util/hashdatacache.h>

#include <limits.h>
#include <util/xmlnode.h>
#include "unittest-cpp/UnitTest++.h"

#include <bcrypt.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <unistd.h>
#include <utime.h>

TEST(HTAuthSelfReferentialName)
{
    HTAuth auth;

    auth.setName("private-area");
    auth.setName(auth.getName());
    CHECK(0 == strcmp(auth.getName(), "private-area"));
}


// Authenticate pUser/pPasswd against a password file holding only pLine.
static int authPasswdLine(const char *pLine, const char *pUser,
                          const char *pPasswd)
{
    const char *pPath = "htauthtest_line.passwd";
    FILE *fp = fopen(pPath, "w");
    CHECK(fp != NULL);
    if (!fp)
        return LS_FAIL;
    fprintf(fp, "%s\n", pLine);
    fclose(fp);

    int ret = LS_FAIL;
    PlainFileUserDir dir;
    if (dir.setDataStore(pPath, NULL) == 0)
        ret = dir.authenticate(NULL, pUser, strlen(pUser), pPasswd,
                               ENCRYPT_PLAIN, NULL);
    unlink(pPath);
    return ret;
}


// openssl passwd -6 -salt saltsalt secret
static const char *s_pSha512CryptHash =
    "$6$saltsalt$TVLlQcbpFVof5W3Yz4DTP6gRstiNuHwwTt6GLc1E5n0U0aDehy0S5knV8"
    "wiOQSpT0Y77vwPZN.Pq.H91p5hVO1";

TEST(UserDirRejectsCryptHashAsPasswd)
{
    char achLine[256];
    snprintf(achLine, sizeof(achLine), "alice:%s", s_pSha512CryptHash);
    CHECK(authPasswdLine(achLine, "alice", "secret") == 0);
    CHECK(authPasswdLine(achLine, "alice", s_pSha512CryptHash) == SC_401);
    CHECK(authPasswdLine(achLine, "alice", "wrong") == SC_401);

    // perl -e 'print crypt("secret", "ab")'
    CHECK(authPasswdLine("dave:abNANd1rDfiNc", "dave", "secret") == 0);
    CHECK(authPasswdLine("dave:abNANd1rDfiNc", "dave", "abNANd1rDfiNc")
          == SC_401);
}


TEST(UserDirRejectsPlainTextPasswd)
{
    CHECK(authPasswdLine("bob:plainpass", "bob", "plainpass") == SC_401);
    CHECK(authPasswdLine("bob:plainpass", "bob", "wrong") == SC_401);
    CHECK(authPasswdLine("carol:!secret", "carol", "!secret") == SC_401);
    CHECK(authPasswdLine("erin:", "erin", "x") == SC_401);
}


// crypt() returns NULL for a setting it does not support on some libcs
// (glibc without libxcrypt, FIPS mode); libxcrypt returns "*0" instead.
TEST(UserDirCryptNullResult)
{
    CHECK(authPasswdLine("carol:$x$salt$hash", "carol", "wrong") == SC_401);
    CHECK(authPasswdLine("carol:$x$salt$hash", "carol", "$x$salt$hash")
          == SC_401);
}


TEST(AuthUserPasswdResultSlots)
{
    unsigned char achA[AUTH_PASSWD_DIGEST_LEN];
    unsigned char achB[AUTH_PASSWD_DIGEST_LEN];
    unsigned char achC[AUTH_PASSWD_DIGEST_LEN];
    memset(achA, 'a', sizeof(achA));
    memset(achB, 'b', sizeof(achB));
    memset(achC, 'c', sizeof(achC));

    AuthUser user;
    user.setPasswd("stored");
    CHECK(user.getCachedPasswdResult(achA) == AuthUser::PASSWD_UNKNOWN);

    user.setCachedPasswdResult(achA, 1);
    user.setCachedPasswdResult(achB, 0);
    CHECK(user.getCachedPasswdResult(achA) == AuthUser::PASSWD_MATCH);
    CHECK(user.getCachedPasswdResult(achB) == AuthUser::PASSWD_MISMATCH);
    CHECK(user.getCachedPasswdResult(achC) == AuthUser::PASSWD_UNKNOWN);

    // A new bad result replaces the old one and keeps the good one.
    user.setCachedPasswdResult(achC, 0);
    CHECK(user.getCachedPasswdResult(achA) == AuthUser::PASSWD_MATCH);
    CHECK(user.getCachedPasswdResult(achB) == AuthUser::PASSWD_UNKNOWN);
    CHECK(user.getCachedPasswdResult(achC) == AuthUser::PASSWD_MISMATCH);

    // Changing the stored password drops both results.
    user.setPasswd("changed", 7);
    CHECK(user.getCachedPasswdResult(achA) == AuthUser::PASSWD_UNKNOWN);
    CHECK(user.getCachedPasswdResult(achC) == AuthUser::PASSWD_UNKNOWN);
}


// htpasswd -nbB -C 4 alice secret / alice newsecret
static const char *s_pAliceSecret =
    "alice:$2y$04$5v1gIk9D/zUQHwM0YbZu/efQZqYxeB/1wNVG9nIOCycOQF3JF0FxG";
static const char *s_pAliceNewSecret =
    "alice:$2y$04$1U7wJ7xh53fIPJDh4tysmOCm3qmDHST.MNOFyHn6ANfxVGJPCIrIS";


static void writePasswdFile(const char *pPath, const char *pLine,
                            time_t mtime)
{
    FILE *fp = fopen(pPath, "w");
    CHECK(fp != NULL);
    if (!fp)
        return;
    fprintf(fp, "%s\n", pLine);
    fclose(fp);
    struct utimbuf tb;
    tb.actime = tb.modtime = mtime;
    CHECK(utime(pPath, &tb) == 0);
}


static int authAlice(PlainFileUserDir &dir, const char *pPasswd)
{
    return dir.authenticate(NULL, "alice", 5, pPasswd, ENCRYPT_PLAIN, NULL);
}


TEST(UserDirCachesPasswdResult)
{
    const char *pPath = "htauthtest_cache.passwd";
    time_t savedTime = DateTime::s_curTime;
    DateTime::s_curTime = time(NULL);
    writePasswdFile(pPath, s_pAliceSecret, DateTime::s_curTime - 10);

    PlainFileUserDir dir;
    CHECK(dir.setDataStore(pPath, NULL) == 0);

    CHECK(authAlice(dir, "secret") == 0);
    CHECK(authAlice(dir, "wrong") == SC_401);
    CHECK(authAlice(dir, "wrong") == SC_401);
    CHECK(authAlice(dir, "secret") == 0);
    CHECK(authAlice(dir, "") == SC_401);
    CHECK(dir.authenticate(NULL, "bob", 3, "secret", ENCRYPT_PLAIN, NULL)
          == SC_401);

    // A cached result must not re-run the hash check; with the method
    // broken, only the cache can still accept the right password.
    int ready = 0;
    AuthUser *pUser = (AuthUser *)dir.getUser(NULL, "alice", 5, &ready);
    CHECK(pUser != NULL);
    if (pUser)
    {
        pUser->setEncMethod(ENCRYPT_SHA);
        CHECK(authAlice(dir, "secret") == 0);
        CHECK(authAlice(dir, "wrong") == SC_401);
        CHECK(authAlice(dir, "other") == SC_401);
        pUser->setEncMethod(ENCRYPT_BCRYPT);
    }

    // A changed password file replaces the user and its cached results.
    DateTime::s_curTime += 20;
    writePasswdFile(pPath, s_pAliceNewSecret, DateTime::s_curTime);
    CHECK(authAlice(dir, "secret") == SC_401);
    CHECK(authAlice(dir, "newsecret") == 0);
    CHECK(authAlice(dir, "secret") == SC_401);
    CHECK(authAlice(dir, "newsecret") == 0);

    unlink(pPath);
    DateTime::s_curTime = savedTime;
}


static int authUser(PlainFileUserDir &dir, const char *pUser,
                    const char *pPasswd)
{
    return dir.authenticate(NULL, pUser, strlen(pUser), pPasswd,
                            ENCRYPT_PLAIN, NULL);
}


// Lines for alice, bob and carol, all with the hash from pLine.
static void threeUsers(char *pBuf, int size, const char *pLine)
{
    const char *pHash = strchr(pLine, ':') + 1;
    snprintf(pBuf, size, "alice:%s\nbob:%s\ncarol:%s", pHash, pHash, pHash);
}


TEST(UserDirReloadsAllUsersAfterChange)
{
    const char *pPath = "htauthtest_reload.passwd";
    char achOld[512];
    char achNew[512];
    threeUsers(achOld, sizeof(achOld), s_pAliceSecret);
    threeUsers(achNew, sizeof(achNew), s_pAliceNewSecret);
    time_t savedTime = DateTime::s_curTime;
    time_t start = DateTime::s_curTime = time(NULL);
    writePasswdFile(pPath, achOld, start - 10);

    PlainFileUserDir dir;
    CHECK(dir.setDataStore(pPath, NULL) == 0);
    CHECK(authUser(dir, "alice", "secret") == 0);
    CHECK(authUser(dir, "bob", "secret") == 0);
    DateTime::s_curTime = start + 5;
    CHECK(authUser(dir, "carol", "secret") == 0);

    // The new file's mtime equals bob's cache timestamp. With the 10 s
    // timeout, alice and bob have expired and carol has not.
    writePasswdFile(pPath, achNew, start);
    DateTime::s_curTime = start + 12;
    CHECK(authUser(dir, "alice", "newsecret") == 0);
    CHECK(authUser(dir, "bob", "secret") == SC_401);
    CHECK(authUser(dir, "bob", "newsecret") == 0);
    CHECK(authUser(dir, "carol", "secret") == SC_401);
    CHECK(authUser(dir, "carol", "newsecret") == 0);

    unlink(pPath);
    DateTime::s_curTime = savedTime;
}


TEST(UserDirDetectsReplacedFile)
{
    const char *pPath = "htauthtest_rename.passwd";
    const char *pTmp = "htauthtest_rename.passwd.tmp";
    time_t savedTime = DateTime::s_curTime;
    time_t start = DateTime::s_curTime = time(NULL);
    writePasswdFile(pPath, s_pAliceSecret, start - 10);

    PlainFileUserDir dir;
    CHECK(dir.setDataStore(pPath, NULL) == 0);
    CHECK(authAlice(dir, "secret") == 0);

    // An unchanged file keeps the expired entry and its cached result.
    int ready = 0;
    const AuthUser *pUser = dir.getUser(NULL, "alice", 5, &ready);
    DateTime::s_curTime = start + 12;
    CHECK(dir.getUser(NULL, "alice", 5, &ready) == pUser);

    // Replace the file by rename, as editors do, with the same size and
    // mtime; only the inode tells it apart.
    writePasswdFile(pTmp, s_pAliceNewSecret, start - 10);
    CHECK(rename(pTmp, pPath) == 0);
    DateTime::s_curTime = start + 24;
    CHECK(authAlice(dir, "secret") == SC_401);
    CHECK(authAlice(dir, "newsecret") == 0);

    unlink(pPath);
    DateTime::s_curTime = savedTime;
}


TEST(UserDirReadsThroughSameOwnerLink)
{
    char cwd[PATH_MAX], file[PATH_MAX + 32], link[PATH_MAX + 32];
    CHECK(getcwd(cwd, sizeof(cwd)) != NULL);
    snprintf(file, sizeof(file), "%s/htauthtest_link.passwd", cwd);
    snprintf(link, sizeof(link), "%s/htauthtest_link.lnk", cwd);
    time_t savedTime = DateTime::s_curTime;
    DateTime::s_curTime = time(NULL);
    writePasswdFile(file, s_pAliceSecret, DateTime::s_curTime - 10);
    unlink(link);
    CHECK(symlink("htauthtest_link.passwd", link) == 0);

    PlainFileUserDir dir;
    CHECK(dir.setDataStore(link, NULL) == 0);
    CHECK(authAlice(dir, "secret") == 0);
    CHECK(authAlice(dir, "wrong") == SC_401);

    //Once the link's owner no longer matches, an expired entry is not
    //renewed. Only root can change a link's owner.
    if (ls_odc_can_check_links() && geteuid() == 0 && lchown(link, 1, 1) == 0)
    {
        DateTime::s_curTime += 12;
        CHECK(authAlice(dir, "secret") == SC_401);
    }

    unlink(link);
    unlink(file);
    DateTime::s_curTime = savedTime;
}


TEST(UserDirRecoversMissingFile)
{
    const char *pPath = "htauthtest_missing.passwd";
    time_t savedTime = DateTime::s_curTime;
    time_t start = DateTime::s_curTime = time(NULL);
    writePasswdFile(pPath, s_pAliceSecret, start - 10);

    PlainFileUserDir dir;
    CHECK(dir.setDataStore(pPath, NULL) == 0);
    CHECK(authAlice(dir, "secret") == 0);

    // A missing file fails closed, and a copy restored with the original
    // mtime is picked up again.
    unlink(pPath);
    DateTime::s_curTime = start + 12;
    CHECK(authAlice(dir, "secret") == SC_401);
    writePasswdFile(pPath, s_pAliceSecret, start - 10);
    DateTime::s_curTime = start + 24;
    CHECK(authAlice(dir, "secret") == 0);

    unlink(pPath);
    DateTime::s_curTime = savedTime;
}


static void checkTransientAuthOpenFailure(int group)
{
    const char *pPath = "htauthtest_open_failure.passwd";
    const char *pGroupPath = "htauthtest_open_failure.group";
    time_t savedTime = DateTime::s_curTime;
    DateTime::s_curTime = time(NULL);
    writePasswdFile(pPath, s_pAliceSecret, DateTime::s_curTime - 10);
    writePasswdFile(pGroupPath, "team:alice", DateTime::s_curTime - 10);

    PlainFileUserDir dir;
    CHECK_EQUAL(0, dir.setDataStore(pPath, pGroupPath));
    AuthRequired required;
    CHECK_EQUAL(0, required.parse("group team"));
    if (group)
        CHECK_EQUAL(0, authAlice(dir, "secret"));

    // stat() still succeeds, but fopen() fails with EMFILE. Restore the
    // soft limit before assertions or any later tests need descriptors.
    struct rlimit savedLimit;
    int ret = getrlimit(RLIMIT_NOFILE, &savedLimit);
    CHECK_EQUAL(0, ret);
    if (ret == 0)
    {
        struct rlimit limit = savedLimit;
        limit.rlim_cur = 0;
        ret = setrlimit(RLIMIT_NOFILE, &limit);
        CHECK_EQUAL(0, ret);
        if (ret == 0)
        {
            int authResult = dir.authenticate(NULL, "alice", 5, "secret",
                                               ENCRYPT_PLAIN,
                                               group ? &required : NULL);
            int restoreResult = setrlimit(RLIMIT_NOFILE, &savedLimit);
            CHECK_EQUAL(0, restoreResult);
            CHECK_EQUAL(SC_401, authResult);

            // No file metadata changes: expiry alone must retry the read.
            DateTime::s_curTime += 20;
            CHECK_EQUAL(0, dir.authenticate(NULL, "alice", 5, "secret",
                                            ENCRYPT_PLAIN,
                                            group ? &required : NULL));
            DateTime::s_curTime += 100;
            CHECK_EQUAL(0, dir.authenticate(NULL, "alice", 5, "secret",
                                            ENCRYPT_PLAIN,
                                            group ? &required : NULL));
        }
    }

    unlink(pPath);
    unlink(pGroupPath);
    DateTime::s_curTime = savedTime;
}


TEST(UserDirRecoversTransientUserOpenFailure)
{
    checkTransientAuthOpenFailure(0);
}


TEST(UserDirRecoversTransientGroupOpenFailure)
{
    checkTransientAuthOpenFailure(1);
}


TEST(UserDirBoundsUnknownUsers)
{
    const char *pPath = "htauthtest_unknown.passwd";
    char achLines[512];
    char achName[32];
    threeUsers(achLines, sizeof(achLines), s_pAliceSecret);
    time_t savedTime = DateTime::s_curTime;
    time_t start = DateTime::s_curTime = time(NULL);
    writePasswdFile(pPath, achLines, start - 10);

    PlainFileUserDir dir;
    CHECK(dir.setDataStore(pPath, NULL) == 0);
    HashDataCache *pCache = dir.getUserCache();
    pCache->setMaxSize(2);
    CHECK(authAlice(dir, "secret") == 0);

    // One unknown name fits beside alice; the rest are rejected uncached.
    for (int i = 0; i < 100; ++i)
    {
        snprintf(achName, sizeof(achName), "nobody%d", i);
        CHECK(authUser(dir, achName, "secret") == SC_401);
    }
    CHECK_EQUAL(2, (int)pCache->size());
    CHECK(pCache->find("nobody0") != pCache->end());

    // Once nobody0 expires, a purge makes room for another unknown name.
    DateTime::s_curTime = start + 12;
    CHECK(authUser(dir, "nobody100", "secret") == SC_401);
    CHECK_EQUAL(2, (int)pCache->size());
    CHECK(pCache->find("nobody0") == pCache->end());
    CHECK(pCache->find("nobody100") != pCache->end());

    // Users that exist are still cached past the limit.
    CHECK(authUser(dir, "bob", "secret") == 0);
    CHECK_EQUAL(3, (int)pCache->size());
    CHECK(pCache->find("alice") != pCache->end());

    unlink(pPath);
    DateTime::s_curTime = savedTime;
}


static const char *s_pNoAttrs[] = { NULL };

static void addChildValue(XmlNode *pNode, const char *pTag,
                          const char *pValue)
{
    XmlNode *pChild = new XmlNode();
    pChild->init(pTag, s_pNoAttrs);
    pChild->setValue(pValue, strlen(pValue));
    pNode->addChild(pTag, pChild);
}


static int configuredCacheTimeout(const XmlNode *pNode)
{
    ConfigCtx ctx("realm-cache-test");
    HttpVHost vhost("realm-cache-test");
    HashDataCache cache;
    vhost.setAuthCache(pNode, &cache);
    return cache.getExpire();
}


TEST(RealmCacheTimeoutKey)
{
    XmlNode newKey, oldKey, both, neither;
    newKey.init("userDB", s_pNoAttrs);
    addChildValue(&newKey, "cacheTimeout", "30");
    oldKey.init("userDB", s_pNoAttrs);
    addChildValue(&oldKey, "expire", "45");
    both.init("userDB", s_pNoAttrs);
    addChildValue(&both, "cacheTimeout", "30");
    addChildValue(&both, "expire", "45");
    neither.init("userDB", s_pNoAttrs);
    addChildValue(&neither, "maxCacheSize", "200");

    CHECK_EQUAL(30, configuredCacheTimeout(&newKey));
    CHECK_EQUAL(45, configuredCacheTimeout(&oldKey));
    CHECK_EQUAL(30, configuredCacheTimeout(&both));
    CHECK_EQUAL(60, configuredCacheTimeout(&neither));
}


extern "C" char *_crypt_blowfish_rn(const char *key, const char *setting,
                                    char *output, int size);

namespace
{

struct MaxBcryptCostGuard
{
    int saved;
    MaxBcryptCostGuard() : saved(UserDir::getMaxBcryptCost()) {}
    ~MaxBcryptCostGuard()   {   UserDir::setMaxBcryptCost(saved);   }
};

}


TEST(UserDirBcryptCostLimit)
{
    MaxBcryptCostGuard guard;
    CHECK_EQUAL(12, UserDir::getMaxBcryptCost());

    char achHash[BCRYPT_HASHSIZE];
    CHECK(_crypt_blowfish_rn("secret", "$2y$05$abcdefghijklmnopqrstuu",
                             achHash, sizeof(achHash)) != NULL);
    char achLine[128];
    snprintf(achLine, sizeof(achLine), "alice:%s", achHash);

    CHECK(authPasswdLine(achLine, "alice", "secret") == 0);
    CHECK(authPasswdLine(achLine, "alice", "wrong") == SC_401);

    // A hash costlier than the limit is rejected even with the right password.
    UserDir::setMaxBcryptCost(4);
    CHECK(authPasswdLine(achLine, "alice", "secret") == SC_401);

    UserDir::setMaxBcryptCost(5);
    CHECK(authPasswdLine(achLine, "alice", "secret") == 0);
}

#endif
