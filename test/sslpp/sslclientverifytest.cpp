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

#include <sslpp/sslcontext.h>
#include <sslpp/sslcontextconfig.h>
#include "unittest-cpp/UnitTest++.h"

#include <openssl/ec_key.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/*
 * Two vhosts on one listener share a certificate. "plain.test" does not
 * verify clients, "auth.test" requires a client certificate. A client with
 * no certificate gets a session from plain.test and offers it to auth.test.
 */

#define PLAIN_HOST  "plain.test"
#define AUTH_HOST   "auth.test"

static SslContext *s_pPlainCtx = NULL;
static SslContext *s_pAuthCtx = NULL;
static SSL_SESSION *s_pLastSession = NULL;


static int saveClientSession(SSL *ssl, SSL_SESSION *pSession)
{
    if (s_pLastSession)
        SSL_SESSION_free(s_pLastSession);
    s_pLastSession = pSession;
    return 1;
}


static SslContext *lookupVHostCtx(void *arg, const char *pName)
{
    if (strcmp(pName, AUTH_HOST) == 0)
        return s_pAuthCtx;
    if (strcmp(pName, PLAIN_HOST) == 0)
        return s_pPlainCtx;
    return NULL;
}


static EVP_PKEY *newKey()
{
    EC_KEY *ec = EC_KEY_new_by_curve_name(NID_X9_62_prime256v1);
    if (!ec || !EC_KEY_generate_key(ec))
    {
        EC_KEY_free(ec);
        return NULL;
    }
    EVP_PKEY *pkey = EVP_PKEY_new();
    EVP_PKEY_assign_EC_KEY(pkey, ec);
    return pkey;
}


static X509 *newSelfSignedCert(EVP_PKEY *pkey, const char *cn)
{
    X509 *cert = X509_new();
    X509_set_version(cert, 2);
    ASN1_INTEGER_set(X509_get_serialNumber(cert), 1);
    X509_gmtime_adj(X509_getm_notBefore(cert), -3600);
    X509_gmtime_adj(X509_getm_notAfter(cert), 86400);
    X509_NAME *name = X509_get_subject_name(cert);
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
                               (const unsigned char *)cn, -1, -1, 0);
    X509_set_issuer_name(cert, name);
    X509_set_pubkey(cert, pkey);
    X509_sign(cert, pkey, EVP_sha256());
    return cert;
}


static bool writePem(const char *pPath, EVP_PKEY *pkey, X509 *cert)
{
    FILE *fp = fopen(pPath, "w");
    if (!fp)
        return false;
    bool ok = pkey ? PEM_write_PrivateKey(fp, pkey, NULL, NULL, 0, NULL, NULL)
                   : PEM_write_X509(fp, cert);
    fclose(fp);
    return ok;
}


struct ResumeFixture
{
    char        m_achDir[256];
    char        m_achKey[300];
    char        m_achCert[300];
    char        m_achCA[300];
    SslSniLookupCb m_oldLookup;

    ResumeFixture()
        : m_oldLookup(NULL)
    {
        snprintf(m_achDir, sizeof(m_achDir), "/tmp/ols_sslcvtest.XXXXXX");
        m_achKey[0] = m_achCert[0] = m_achCA[0] = 0;
        if (!mkdtemp(m_achDir))
            return;
        snprintf(m_achKey, sizeof(m_achKey), "%s/server.key", m_achDir);
        snprintf(m_achCert, sizeof(m_achCert), "%s/server.crt", m_achDir);
        snprintf(m_achCA, sizeof(m_achCA), "%s/ca.crt", m_achDir);

        EVP_PKEY *pkey = newKey();
        X509 *cert = newSelfSignedCert(pkey, "*.test");
        writePem(m_achKey, pkey, NULL);
        writePem(m_achCert, NULL, cert);
        X509_free(cert);
        EVP_PKEY_free(pkey);

        pkey = newKey();
        cert = newSelfSignedCert(pkey, "Test Client CA");
        writePem(m_achCA, NULL, cert);
        X509_free(cert);
        EVP_PKEY_free(pkey);

        m_oldLookup = SslContext::setSniLookupCb(lookupVHostCtx);
    }

    ~ResumeFixture()
    {
        SslContext::setSniLookupCb(m_oldLookup);
        delete s_pPlainCtx;
        delete s_pAuthCtx;
        s_pPlainCtx = s_pAuthCtx = NULL;
        unlink(m_achKey);
        unlink(m_achCert);
        unlink(m_achCA);
        rmdir(m_achDir);
    }

    SslContext *newVHostCtx(int iClientVerify, int iEnableTicket)
    {
        SslContextConfig config;
        config.m_sName.setStr(iClientVerify ? AUTH_HOST : PLAIN_HOST);
        config.m_sKeyFile[0].setStr(m_achKey);
        config.m_sCertFile[0].setStr(m_achCert);
        config.m_iEnableTicket = iEnableTicket;
        config.m_iClientVerify = iClientVerify;
        config.m_iVerifyDepth = 1;
        if (iClientVerify)
            config.m_sCAFile.setStr(m_achCA);
        return SslContext::config(NULL, &config);
    }

    bool setup(int iEnableTicket)
    {
        s_pPlainCtx = newVHostCtx(0, iEnableTicket);
        s_pAuthCtx = newVHostCtx(2, iEnableTicket);
        if (!s_pPlainCtx || !s_pAuthCtx)
            return false;
        s_pPlainCtx->initSNI(NULL);
        return true;
    }
};


/*
 * Runs a handshake between a client and a server that starts on the
 * listener's context (plain.test) and switches by SNI. Returns true if the
 * handshake completed; *pReused tells whether the session was resumed.
 */
static bool handshake(SSL_CTX *pClientCtx, const char *pHost,
                      SSL_SESSION *pSession, int *pReused)
{
    SSL *client = SSL_new(pClientCtx);
    SSL *server = SSL_new(s_pPlainCtx->get());
    BIO *bioClient, *bioServer;
    BIO_new_bio_pair(&bioClient, 0, &bioServer, 0);
    SSL_set_bio(client, bioClient, bioClient);
    SSL_set_bio(server, bioServer, bioServer);
    SSL_set_connect_state(client);
    SSL_set_accept_state(server);
    SSL_set_tlsext_host_name(client, pHost);
    if (pSession)
        SSL_set_session(client, pSession);

    bool clientDone = false, serverDone = false, failed = false;
    for (int i = 0; i < 20 && !(clientDone && serverDone) && !failed; ++i)
    {
        if (!clientDone)
        {
            int ret = SSL_do_handshake(client);
            if (ret == 1)
                clientDone = true;
            else if (SSL_get_error(client, ret) != SSL_ERROR_WANT_READ)
                failed = true;
        }
        if (!serverDone && !failed)
        {
            int ret = SSL_do_handshake(server);
            if (ret == 1)
                serverDone = true;
            else if (SSL_get_error(server, ret) != SSL_ERROR_WANT_READ)
                failed = true;
        }
    }
    bool ok = clientDone && serverDone && !failed;
    if (ok)
    {
        /* Deliver any TLS 1.3 NewSessionTicket along with one byte. */
        char ch = 'x';
        SSL_write(server, &ch, 1);
        SSL_read(client, &ch, 1);
        *pReused = SSL_session_reused(server);
    }
    SSL_free(client);
    SSL_free(server);
    ERR_clear_error();
    return ok;
}


static void checkResume(uint16_t maxVersion, int iEnableTicket)
{
    ResumeFixture fixture;
    CHECK(fixture.setup(iEnableTicket));
    if (!s_pPlainCtx || !s_pAuthCtx)
        return;

    SSL_CTX *pClientCtx = SSL_CTX_new(TLS_method());
    SSL_CTX_set_max_proto_version(pClientCtx, maxVersion);
    SSL_CTX_set_verify(pClientCtx, SSL_VERIFY_NONE, NULL);
    SSL_CTX_set_session_cache_mode(pClientCtx, SSL_SESS_CACHE_CLIENT
                                               | SSL_SESS_CACHE_NO_INTERNAL);
    SSL_CTX_sess_set_new_cb(pClientCtx, saveClientSession);
    if (!iEnableTicket)
        SSL_CTX_set_options(pClientCtx, SSL_OP_NO_TICKET);

    int reused = -1;
    CHECK(handshake(pClientCtx, PLAIN_HOST, NULL, &reused));
    CHECK_EQUAL(0, reused);
    SSL_SESSION *pSession = s_pLastSession;
    s_pLastSession = NULL;
    CHECK(pSession != NULL);

    /* The session resumes on the vhost it came from. */
    reused = -1;
    CHECK(handshake(pClientCtx, PLAIN_HOST, pSession, &reused));
    CHECK_EQUAL(1, reused);
    if (s_pLastSession)
    {
        SSL_SESSION_free(pSession);
        pSession = s_pLastSession;
        s_pLastSession = NULL;
    }

    /* A client without a certificate cannot get through to auth.test. */
    reused = -1;
    bool ok = handshake(pClientCtx, AUTH_HOST, pSession, &reused);
    CHECK(!ok);

    if (s_pLastSession)
    {
        SSL_SESSION_free(s_pLastSession);
        s_pLastSession = NULL;
    }
    SSL_SESSION_free(pSession);
    SSL_CTX_free(pClientCtx);
}


TEST(SslClientVerifyResumeTls13Ticket)
{
    checkResume(TLS1_3_VERSION, 1);
}


TEST(SslClientVerifyResumeTls12Ticket)
{
    checkResume(TLS1_2_VERSION, 1);
}


TEST(SslClientVerifyResumeTls12SessionId)
{
    checkResume(TLS1_2_VERSION, 0);
}


#endif
