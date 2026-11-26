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
#ifdef RUN_TEST

#include <http/httpextconnector.h>
#include <http/httpcgitool.h>
#include <http/httpdefs.h>
#include <http/handlertype.h>
#include <http/httpmethod.h>
#include <http/hiostream.h>
#include <http/httprespheaders.h>
#include <http/httpserverconfig.h>
#include <http/httpsession.h>
#include <http/httpvhost.h>
#include "unittest-cpp/UnitTest++.h"

#include <stdio.h>
#include <errno.h>
#include <string.h>
#include <string>


TEST(HttpCgiToolTest_retryOnlyIdempotentDispatchedRequests)
{
    HttpSession session;
    HttpExtConnector connector;
    connector.setHttpSession(&session);

    session.getReq()->setMethod(HttpMethod::HTTP_POST);
    connector.setState(HEC_BEGIN_REQUEST);
    CHECK(connector.isRecoverable());

    connector.setState(HEC_FWD_RESP_HEADER);
    CHECK(!connector.isRecoverable());
    session.getReq()->setMethod(HttpMethod::HTTP_PATCH);
    CHECK(!connector.isRecoverable());

    session.getReq()->setMethod(HttpMethod::HTTP_GET);
    CHECK(connector.isRecoverable());
    session.getReq()->setMethod(HttpMethod::HTTP_PUT);
    CHECK(connector.isRecoverable());

    connector.setState(HEC_FWD_RESP_BODY);
    CHECK(!connector.isRecoverable());
}


TEST(HttpCgiToolTest_retryPostOnPooledConnectionClosedBeforeResponse)
{
    HttpSession session;
    HttpExtConnector connector;
    connector.setHttpSession(&session);
    session.getReq()->setMethod(HttpMethod::HTTP_POST);
    connector.setState(HEC_FWD_RESP_HEADER);

    //e.g. an lsphp child exited at its request limit while idle.
    connector.setClosedBeforeResponse(true);
    CHECK(connector.isRecoverable());
    connector.setClosedBeforeResponse(false);
    CHECK(!connector.isRecoverable());

    //A retry starts clean, and a started response body is never replayed.
    connector.setClosedBeforeResponse(true);
    connector.resetConnector();
    connector.setState(HEC_FWD_RESP_HEADER);
    CHECK(!connector.isRecoverable());
    connector.setClosedBeforeResponse(true);
    connector.setState(HEC_FWD_RESP_BODY);
    CHECK(!connector.isRecoverable());
}


class CgiToolTestStream : public HioStream
{
public:
    int read(char *, int)                         { return 0; }
    int write(const char *, int size)              { return size; }
    int writev(const struct iovec *, int)           { return 0; }
    int flush()                                     { return 0; }
    int close()                                     { return 0; }
    void suspendRead()                              {}
    void continueRead()                             {}
    void suspendWrite()                             {}
    void continueWrite()                            {}
    int sendRespHeaders(HttpRespHeaders *, send_hdr_flag) { return 0; }
    void switchWriteToRead()                        {}

protected:
    const char *buildLogId()                        { return "cgi-tool-test"; }
};


static int processTestHeader(HttpExtConnector *connector,
                             const std::string &value)
{
    return HttpCgiTool::processHeaderLine(
        connector, HttpRespHeaders::H_HEADER_END, "X-Large", 7,
        value.data(), value.size());
}


TEST(HttpCgiToolTest_dynamicResponseFieldHardLimit)
{
    HttpServerConfig &config = HttpServerConfig::getInstance();
    uint32_t savedLimit = config.getMaxDynRespHeaderLen();
    const int rejected = HttpCgiTool::RESP_HEADER_ERR_SET;
    config.setMaxDynRespHeaderLen(MAX_DYN_RESP_HEADER_LEN);
    std::string accepted(HRH_MAX_LEN - 7 - 4, 'a');

    HttpSession acceptedSession;
    HttpExtConnector acceptedConnector;
    acceptedConnector.setHttpSession(&acceptedSession);
    CHECK_EQUAL(LS_OK, processTestHeader(&acceptedConnector, accepted));

    CgiToolTestStream rejectedStream;
    HttpSession rejectedSession;
    rejectedSession.attachStream(&rejectedStream);
    HttpExtConnector rejectedConnector;
    rejectedConnector.setHttpSession(&rejectedSession);
    accepted.push_back('a');
    CHECK_EQUAL(rejected, processTestHeader(&rejectedConnector, accepted));
    CHECK_EQUAL(SC_500, rejectedSession.getReq()->getStatusCode());
    CHECK((rejectedConnector.getState()
           & (HEC_ABORT_REQUEST | HEC_ERROR))
          == (HEC_ABORT_REQUEST | HEC_ERROR));
    CHECK(!rejectedConnector.isRecoverable());
    config.setMaxDynRespHeaderLen(savedLimit);
}


TEST(HttpCgiToolTest_dynamicResponseFieldUsesConfiguredLimit)
{
    HttpServerConfig &config = HttpServerConfig::getInstance();
    uint32_t savedLimit = config.getMaxDynRespHeaderLen();
    const int rejected = HttpCgiTool::RESP_HEADER_ERR_SET;
    const uint32_t configuredLimit = 4096;
    config.setMaxDynRespHeaderLen(configuredLimit);
    std::string accepted(configuredLimit - 7 - 4, 'a');

    HttpSession acceptedSession;
    HttpExtConnector acceptedConnector;
    acceptedConnector.setHttpSession(&acceptedSession);
    CHECK_EQUAL(LS_OK, processTestHeader(&acceptedConnector, accepted));

    CgiToolTestStream rejectedStream;
    HttpSession rejectedSession;
    rejectedSession.attachStream(&rejectedStream);
    HttpExtConnector rejectedConnector;
    rejectedConnector.setHttpSession(&rejectedSession);
    accepted.push_back('a');
    CHECK_EQUAL(rejected, processTestHeader(&rejectedConnector, accepted));
    CHECK_EQUAL(SC_500, rejectedSession.getReq()->getStatusCode());
    CHECK(!rejectedConnector.isRecoverable());
    config.setMaxDynRespHeaderLen(savedLimit);
}


//LSAPI-style call: a complete header line passed directly to the parser.
static int processTestLine(HttpExtConnector *connector, const char *line)
{
    return HttpCgiTool::processHeaderLine(connector, line,
                                          line + strlen(line));
}


TEST(HttpCgiToolTest_directHeaderFailureIsNotRecoverable)
{
    CgiToolTestStream stream;
    HttpSession session;
    session.attachStream(&stream);
    session.getResp()->setContentLen(LSI_BODY_SIZE_UNKNOWN);
    HttpExtConnector connector;
    connector.setHttpSession(&session);

    int ret = processTestLine(&connector, "Content-Length: abc");
    CHECK_EQUAL(LS_FAIL, ret);
    CHECK(connector.isRecoverable());
    errno = 0;
    CHECK_EQUAL(LS_FAIL, connector.respHeaderError(ret));
    CHECK_EQUAL(EPROTO, errno);
    CHECK_EQUAL(SC_500, session.getReq()->getStatusCode());
    CHECK((connector.getState() & (HEC_ABORT_REQUEST | HEC_ERROR))
          == (HEC_ABORT_REQUEST | HEC_ERROR));
    CHECK(!connector.isRecoverable());
}


TEST(HttpCgiToolTest_directHeaderStatus444KeepsDrop)
{
    CgiToolTestStream stream;
    HttpSession session;
    session.attachStream(&stream);
    HttpExtConnector connector;
    connector.setHttpSession(&session);

    int ret = processTestLine(&connector, "Status: 444");
    CHECK_EQUAL(LS_FAIL, ret);
    CHECK_EQUAL(HSS_DROP, session.getState());
    errno = 0;
    CHECK_EQUAL(LS_FAIL, connector.respHeaderError(ret));
    CHECK_EQUAL(EPROTO, errno);
    CHECK_EQUAL(HSS_DROP, session.getState());
    CHECK(connector.getState() & HEC_ABORT_REQUEST);
    CHECK(!(connector.getState() & HEC_ERROR));
    CHECK(!connector.isRecoverable());
}


TEST(HttpCgiToolTest_streamHeaderStatus444KeepsDrop)
{
    CgiToolTestStream stream;
    HttpSession session;
    session.attachStream(&stream);
    HttpExtConnector connector;
    connector.setHttpSession(&session);
    const char response[] = "Status: 444\r\n\r\n";
    const char *p = response;
    int len = sizeof(response) - 1;

    errno = 0;
    CHECK_EQUAL(LS_FAIL, connector.parseHeader(p, len));
    CHECK_EQUAL(EPROTO, errno);
    CHECK_EQUAL(HSS_DROP, session.getState());
    CHECK(connector.getState() & HEC_ABORT_REQUEST);
    CHECK(!(connector.getState() & HEC_ERROR));
    CHECK(!connector.isRecoverable());
}


TEST(HttpCgiToolTest_redirectIsNotRecoverable)
{
    HttpExtConnector connector;
    connector.setState(HEC_REDIRECT);
    CHECK(!connector.isRecoverable());
}


TEST(HttpCgiToolTest_directHeaderKeepsSelectedResponse)
{
    HttpServerConfig &config = HttpServerConfig::getInstance();
    int64_t savedLimit = config.getMaxDynRespLen();
    const int rejected = HttpCgiTool::RESP_HEADER_ERR_SET;
    config.setMaxDynRespLen(4096);
    CgiToolTestStream stream;
    HttpSession session;
    session.attachStream(&stream);
    session.getResp()->setContentLen(LSI_BODY_SIZE_UNKNOWN);
    HttpExtConnector connector;
    connector.setHttpSession(&session);

    int ret = processTestLine(&connector, "Content-Length: 4097");
    CHECK_EQUAL(rejected, ret);
    CHECK_EQUAL(LS_FAIL, connector.respHeaderError(ret));
    CHECK_EQUAL(SC_413, session.getReq()->getStatusCode());
    CHECK(!connector.isRecoverable());
    config.setMaxDynRespLen(savedLimit);
}


TEST(HttpCgiToolTest_doNotHonorProxyInternalLocation)
{
    HttpVHost vhost("proxy-internal-location-test");
    CHECK(vhost.addContext("/private/", HandlerType::HT_NULL,
                           "/htdocs_private/", NULL, 1) != NULL);
    HttpSession session;
    session.getReq()->setVHost(&vhost);
    session.getReq()->setStatusCode(SC_200);
    HttpExtConnector connector;
    connector.setHttpSession(&session);
    connector.setRespState(HEC_RESP_PROXY);
    const char location[] = "/htdocs_private/secret";

    CHECK_EQUAL(0, HttpCgiTool::processHeaderLine(
                    &connector, HttpRespHeaders::H_LITESPEED_LOCATION,
                    "X-LiteSpeed-Location", 20, location,
                    sizeof(location) - 1));
    CHECK(session.getReq()->getLocation() == NULL);
    const char *value;
    int valueLen;
    CHECK_EQUAL(-1, session.getResp()->getRespHeaders().getHeader(
                    "X-LiteSpeed-Location", 20, &value, valueLen));
}

TEST(HttpCgiToolTest_doNotHonorProxyStatusControls)
{
    HttpSession session;
    HttpExtConnector connector;
    connector.setHttpSession(&session);
    connector.setRespState(HEC_RESP_PROXY);
    const char response[] =
        "HTTP/1.1 200 OK\r\n"
        "Status: 444 BLOCK\r\n"
        "Content-Length: 0\r\n"
        "\r\n";

    CHECK_EQUAL((int)strlen(response), HttpCgiTool::parseRespHeader(
                    &connector, response, strlen(response)));
    CHECK_EQUAL(SC_200, session.getReq()->getStatusCode());

    HttpSession statusSession;
    HttpExtConnector statusConnector;
    statusConnector.setHttpSession(&statusSession);
    statusConnector.setRespState(HEC_RESP_PROXY);
    const char statusResponse[] = "HTTP/1.1 444 BLOCK\r\n\r\n";
    CHECK_EQUAL(LS_FAIL, HttpCgiTool::parseRespHeader(
                    &statusConnector, statusResponse,
                    strlen(statusResponse)));
}

static int processEncodingHeader(HttpSession &session, const char *pValue)
{
    HttpExtConnector connector;
    connector.setHttpSession(&session);
    session.getReq()->orGzip(GZIP_REQUIRED);
    session.getReq()->orBr(BR_REQUIRED);
    return HttpCgiTool::processHeaderLine(
        &connector, HttpRespHeaders::H_CONTENT_ENCODING, "Content-Encoding",
        16, pValue, strlen(pValue));
}

TEST(HttpCgiToolTest_upstreamContentEncoding)
{
    int len;

    //an encoding OLS cannot decode is passed through, not compressed again
    HttpSession zstdSession;
    CHECK_EQUAL(0, processEncodingHeader(zstdSession, "zstd"));
    CHECK_EQUAL(REQ_GZIP_ACCEPT, zstdSession.getReq()->gzipAcceptable());
    CHECK_EQUAL(REQ_BR_ACCEPT, zstdSession.getReq()->brAcceptable());
    const char *pValue = zstdSession.getResp()->getRespHeaders().getHeader(
                             HttpRespHeaders::H_CONTENT_ENCODING, &len);
    CHECK(pValue != NULL && len == 4 && memcmp(pValue, "zstd", 4) == 0);

    HttpSession listSession;
    CHECK_EQUAL(0, processEncodingHeader(listSession, "br, zstd"));
    CHECK_EQUAL(REQ_BR_ACCEPT, listSession.getReq()->brAcceptable());
    CHECK_EQUAL(REQ_GZIP_ACCEPT, listSession.getReq()->gzipAcceptable());

    HttpSession brSession;
    CHECK_EQUAL(0, processEncodingHeader(brSession, "br"));
    CHECK_EQUAL(BR_REQUIRED | UPSTREAM_BR, brSession.getReq()->brAcceptable());
    CHECK_EQUAL(GZIP_REQUIRED, brSession.getReq()->gzipAcceptable());

    HttpSession gzipSession;
    CHECK_EQUAL(0, processEncodingHeader(gzipSession, "gzip"));
    CHECK_EQUAL(GZIP_REQUIRED | UPSTREAM_GZIP,
                gzipSession.getReq()->gzipAcceptable());

    //"identity" means no encoding; the header is dropped
    HttpSession identitySession;
    CHECK_EQUAL(0, processEncodingHeader(identitySession, "identity"));
    CHECK_EQUAL(GZIP_REQUIRED, identitySession.getReq()->gzipAcceptable());
    CHECK(identitySession.getResp()->getRespHeaders().getHeader(
              HttpRespHeaders::H_CONTENT_ENCODING, &len) == NULL);

    //repeated fields form one coding list, so "gzip" then "zstd" is the
    //stack "gzip, zstd" and passes through with both fields kept
    struct iovec iov[2];
    HttpSession splitSession;
    CHECK_EQUAL(0, processEncodingHeader(splitSession, "gzip"));
    CHECK_EQUAL(0, processEncodingHeader(splitSession, "zstd"));
    CHECK_EQUAL(REQ_GZIP_ACCEPT, splitSession.getReq()->gzipAcceptable());
    CHECK_EQUAL(REQ_BR_ACCEPT, splitSession.getReq()->brAcceptable());
    CHECK_EQUAL(2, splitSession.getResp()->getRespHeaders().getHeader(
                    HttpRespHeaders::H_CONTENT_ENCODING, iov, 2));
    //header finalization must see the whole stack, not only "gzip"
    CHECK_EQUAL(UPSTREAM_ENCODING_OTHER, HttpCgiTool::getContentEncoding(
                    splitSession.getResp()->getRespHeaders()));
    CHECK_EQUAL(UPSTREAM_ENCODING_GZIP, HttpCgiTool::getContentEncoding(
                    gzipSession.getResp()->getRespHeaders()));
    CHECK_EQUAL(UPSTREAM_ENCODING_NONE, HttpCgiTool::getContentEncoding(
                    identitySession.getResp()->getRespHeaders()));

    HttpSession splitDeflateSession;
    CHECK_EQUAL(0, processEncodingHeader(splitDeflateSession, "deflate"));
    CHECK_EQUAL(0, processEncodingHeader(splitDeflateSession, "zstd"));
    CHECK_EQUAL(UPSTREAM_ENCODING_OTHER, HttpCgiTool::getContentEncoding(
                    splitDeflateSession.getResp()->getRespHeaders()));

    //two supported codings still stack, and the body is not marked Brotli
    HttpSession splitBrSession;
    CHECK_EQUAL(0, processEncodingHeader(splitBrSession, "br"));
    CHECK_EQUAL(0, processEncodingHeader(splitBrSession, "gzip"));
    CHECK_EQUAL(REQ_BR_ACCEPT, splitBrSession.getReq()->brAcceptable());
    CHECK_EQUAL(REQ_GZIP_ACCEPT, splitBrSession.getReq()->gzipAcceptable());
    CHECK_EQUAL(0, splitBrSession.setupGzipFilter());
    CHECK(!splitBrSession.getFlag(HSF_RESP_BODY_BRCOMPRESSED));

    //a repeated "identity" field adds nothing to the list
    HttpSession gzipIdentitySession;
    CHECK_EQUAL(0, processEncodingHeader(gzipIdentitySession, "gzip"));
    CHECK_EQUAL(0, processEncodingHeader(gzipIdentitySession, "identity"));
    CHECK_EQUAL(GZIP_REQUIRED | UPSTREAM_GZIP,
                gzipIdentitySession.getReq()->gzipAcceptable());
}

TEST(HttpCgiToolTest_doNotHonorProxyRecaptchaControl)
{
    HttpSession session;
    HttpExtConnector connector;
    connector.setHttpSession(&session);
    connector.setRespState(HEC_RESP_PROXY);
    const char response[] =
        "HTTP/1.1 200 OK\r\n"
        "Lsrecaptcha: 1\r\n"
        "Content-Length: 0\r\n"
        "\r\n";

    CHECK_EQUAL((int)strlen(response), HttpCgiTool::parseRespHeader(
                    &connector, response, strlen(response)));
    const char *value;
    int valueLen;
    CHECK_EQUAL(-1, session.getResp()->getRespHeaders().getHeader(
                    "Lsrecaptcha", 11, &value, valueLen));
}


TEST(HttpCgiToolTest_rejectNonOwsBackendHeaderWhitespace)
{
    const char *invalid[] =
    {
        "HTTP/1.1 200 OK\r\nContent-Length\v: 0\r\n\r\n",
        "HTTP/1.1 200 OK\r\nContent-Length: \v0\r\n\r\n",
        "HTTP/1.1 200 OK\r\nContent-Length: 0\v\r\n\r\n"
    };
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i)
    {
        HttpSession session;
        HttpExtConnector connector;
        connector.setHttpSession(&session);
        connector.setRespState(HEC_RESP_PROXY);
        CHECK_EQUAL(LS_FAIL, HttpCgiTool::parseRespHeader(
                        &connector, invalid[i], strlen(invalid[i])));
    }
}

TEST(HttpCgiToolTest_requireExactBackendContentEncoding)
{
    const char *values[] = { "gzip-extra", "deflate, gzip", "none-other" };
    for (unsigned i = 0; i < sizeof(values) / sizeof(values[0]); ++i)
    {
        HttpSession session;
        HttpExtConnector connector;
        connector.setHttpSession(&session);
        CHECK_EQUAL(1, HttpCgiTool::processHeaderLine2(
                        &connector, HttpRespHeaders::H_CONTENT_ENCODING,
                        "Content-Encoding", 16, values[i], strlen(values[i])));
        CHECK(!(session.getReq()->gzipAcceptable()
                & (UPSTREAM_GZIP | UPSTREAM_DEFLATE)));
    }

    HttpSession session;
    HttpExtConnector connector;
    connector.setHttpSession(&session);
    CHECK_EQUAL(1, HttpCgiTool::processHeaderLine2(
                    &connector, HttpRespHeaders::H_CONTENT_ENCODING,
                    "Content-Encoding", 16, "gzip", 4));
    CHECK(session.getReq()->gzipAcceptable() & UPSTREAM_GZIP);
}

TEST(HttpCgiToolTest_doNotDecodeCompoundBackendContentEncoding)
{
    HttpSession session;
    HttpExtConnector connector;
    connector.setHttpSession(&session);
    connector.setRespState(HEC_RESP_PROXY);
    const char response[] =
        "HTTP/1.1 200 OK\r\n"
        "Content-Encoding: gzip\r\n"
        "Content-Encoding: gzip\r\n"
        "Content-Length: 0\r\n"
        "\r\n";

    CHECK_EQUAL((int)strlen(response), HttpCgiTool::parseRespHeader(
                    &connector, response, strlen(response)));
    CHECK(!(session.getReq()->gzipAcceptable()
            & (UPSTREAM_GZIP | UPSTREAM_DEFLATE)));
}

TEST(HttpCgiToolTest_preserveUnknownBackendContentEncoding)
{
    HttpSession session;
    HttpRespHeaders &headers = session.getResp()->getRespHeaders();
    CHECK_EQUAL(0, headers.add(HttpRespHeaders::H_CONTENT_ENCODING,
                               "zstd", 4));

    CHECK_EQUAL(0, session.testContentEncodingFixup());
    int len;
    const char *value = headers.getHeader(
                            HttpRespHeaders::H_CONTENT_ENCODING, &len);
    CHECK(value != NULL);
    CHECK_EQUAL(4, len);
    CHECK(memcmp(value, "zstd", 4) == 0);
}

TEST(HttpCgiToolTest_rejectUnsafeInternalLocation)
{
    HttpVHost vhost("internal-location-test");
    CHECK(vhost.addContext("/errors/", HandlerType::HT_NULL,
                           "/htdocs_error/", NULL, 1) != NULL);
    HttpSession session;
    session.getReq()->setVHost(&vhost);
    HttpExtConnector connector;
    connector.setHttpSession(&session);
    const char location[] =
        "/htdocs_error/../../../../../home/phpmyadmin/public_html/../../hacking/url";

    CHECK_EQUAL(LS_FAIL, HttpCgiTool::processHeaderLine2(
                    &connector, HttpRespHeaders::H_LITESPEED_LOCATION,
                    "X-LiteSpeed-Location", 20, location,
                    sizeof(location) - 1));
}


TEST(HttpCgiToolTest_parseContentEncoding)
{
    CHECK(UPSTREAM_ENCODING_GZIP
          == HttpCgiTool::parseContentEncoding("gzip", 4));
    CHECK(UPSTREAM_ENCODING_GZIP
          == HttpCgiTool::parseContentEncoding("GZip", 4));
    CHECK(UPSTREAM_ENCODING_DEFLATE
          == HttpCgiTool::parseContentEncoding("deflate", 7));
    CHECK(UPSTREAM_ENCODING_NONE
          == HttpCgiTool::parseContentEncoding("none", 4));
    CHECK(UPSTREAM_ENCODING_NONE
          == HttpCgiTool::parseContentEncoding("identity", 8));

    CHECK(UPSTREAM_ENCODING_BR
          == HttpCgiTool::parseContentEncoding("br", 2));
    CHECK(UPSTREAM_ENCODING_BR
          == HttpCgiTool::parseContentEncoding("BR", 2));
    CHECK(UPSTREAM_ENCODING_BR
          == HttpCgiTool::parseContentEncoding(" br\t", 4));
    CHECK(UPSTREAM_ENCODING_GZIP
          == HttpCgiTool::parseContentEncoding("x-gzip", 6));

    //a list of codings cannot be undone or labelled as one
    CHECK(UPSTREAM_ENCODING_OTHER
          == HttpCgiTool::parseContentEncoding("br, zstd", 8));
    CHECK(UPSTREAM_ENCODING_OTHER
          == HttpCgiTool::parseContentEncoding("gzip,br", 7));
    CHECK(UPSTREAM_ENCODING_OTHER
          == HttpCgiTool::parseContentEncoding("brotli", 6));
    CHECK(UPSTREAM_ENCODING_OTHER
          == HttpCgiTool::parseContentEncoding("gzipx", 5));

    //anything the response filters cannot decode must not be mistaken
    //for gzip or deflate
    CHECK(UPSTREAM_ENCODING_OTHER
          == HttpCgiTool::parseContentEncoding("zstd", 4));
    CHECK(UPSTREAM_ENCODING_OTHER
          == HttpCgiTool::parseContentEncoding("", 0));
    CHECK(UPSTREAM_ENCODING_OTHER
          == HttpCgiTool::parseContentEncoding(NULL, 4));

    //a truncated value must not match a longer token
    CHECK(UPSTREAM_ENCODING_OTHER
          == HttpCgiTool::parseContentEncoding("gzi", 3));
    CHECK(UPSTREAM_ENCODING_OTHER
          == HttpCgiTool::parseContentEncoding("b", 1));
}


TEST(HttpCgiToolTest_rejectInvalidProxyHeaderBytes)
{
    HttpExtConnector connector;
    connector.setRespState(HEC_RESP_PROXY);
    const char badName[] = { 'X', '\r', 'Y' };
    const char badValue[] = { 'a', '\0', 'b' };

    CHECK_EQUAL(LS_FAIL, HttpCgiTool::processHeaderLine(
                    &connector, badName, sizeof(badName), "value", 5));
    CHECK_EQUAL(LS_FAIL, HttpCgiTool::processHeaderLine(
                    &connector, "X-Test", 6, badValue, sizeof(badValue)));
}


TEST(HttpCgiToolTest_dropMalformedApplicationHeaders)
{
    CgiToolTestStream stream;
    HttpSession session;
    session.attachStream(&stream);
    HttpExtConnector connector;
    connector.setHttpSession(&session);
    const char *badNames[] = { "X Foo", "X\rY", "X(Test)", "" };
    for (unsigned i = 0; i < sizeof(badNames) / sizeof(badNames[0]); ++i)
    {
        // AJP supplies name/value pairs; LSAPI supplies complete lines.
        CHECK_EQUAL(LS_OK, HttpCgiTool::processHeaderLine(
                        &connector, badNames[i], strlen(badNames[i]), "1", 1));
        std::string line = std::string(badNames[i]) + ": 1";
        CHECK_EQUAL(LS_OK, HttpCgiTool::processHeaderLine(
                        &connector, line.data(), line.data() + line.size()));
    }
    const char controls[] = { '\0', '\1', '\r', '\n', '\177' };
    for (unsigned i = 0; i < sizeof(controls); ++i)
    {
        char value[] = { 'a', controls[i], 'b' };
        CHECK_EQUAL(LS_OK, HttpCgiTool::processHeaderLine(
                        &connector, "X-Test", 6, value, sizeof(value)));
        std::string line("X-Test: ");
        line.append(value, sizeof(value));
        CHECK_EQUAL(LS_OK, HttpCgiTool::processHeaderLine(
                        &connector, line.data(), line.data() + line.size()));
    }
    // Invalid fields must not reach special handling or response storage.
    CHECK_EQUAL(LS_OK, processTestLine(&connector, "Location: /\1target"));
    CHECK_EQUAL(LS_OK, processTestLine(&connector, "Status: 444\1"));
    CHECK(session.getReq()->getLocation() == NULL);
    CHECK(session.getState() != HSS_DROP);
    CHECK_EQUAL(0, session.getResp()->getRespHeaders().getCount());
    CHECK_EQUAL(HEC_BEGIN_REQUEST, connector.getState());

    const char validValue[] = "one\t\200two";
    CHECK_EQUAL(LS_OK, HttpCgiTool::processHeaderLine(
                    &connector, "X-Good", 6, validValue,
                    sizeof(validValue) - 1));
    const char *value;
    int valueLen;
    CHECK_EQUAL(0, session.getResp()->getRespHeaders().getHeader(
                    "X-Good", 6, &value, valueLen));
    CHECK_EQUAL((int)sizeof(validValue) - 1, valueLen);
    CHECK(memcmp(value, validValue, valueLen) == 0);
}


TEST(HttpCgiToolTest_streamDropsMalformedApplicationHeaders)
{
    const char response[] =
        "Status: 200\r\n"
        "X Foo: 1\r\n"
        "X-Test: a\0b\r\n"
        "X-Good: kept\r\n"
        "Content-Length: 5\r\n\r\nhello";
    CgiToolTestStream stream;
    HttpSession session;
    session.attachStream(&stream);
    session.getResp()->setContentLen(LSI_BODY_SIZE_UNKNOWN);
    HttpExtConnector connector;
    connector.setHttpSession(&session);
    CHECK_EQUAL((int)sizeof(response) - 1 - 5,
                HttpCgiTool::parseRespHeader(&connector, response,
                                             sizeof(response) - 1));
    CHECK(connector.getRespState() & HttpReq::HEADER_OK);
    CHECK_EQUAL(SC_200, session.getReq()->getStatusCode());
    CHECK_EQUAL((int64_t)5, connector.getRespContentLen());
    CHECK_EQUAL(1, session.getResp()->getRespHeaders().getCount());
    const char *value;
    int valueLen;
    CHECK_EQUAL(0, session.getResp()->getRespHeaders().getHeader(
                    "X-Good", 6, &value, valueLen));
    CHECK_EQUAL(4, valueLen);
    CHECK(memcmp(value, "kept", 4) == 0);

    HttpExtConnector proxyConnector;
    proxyConnector.setHttpSession(&session);
    proxyConnector.setRespState(HEC_RESP_PROXY);
    const char proxyResponse[] =
        "HTTP/1.1 200 OK\r\nX Foo: 1\r\nContent-Length: 5\r\n\r\nhello";
    CHECK_EQUAL(LS_FAIL, HttpCgiTool::parseRespHeader(
                    &proxyConnector, proxyResponse, sizeof(proxyResponse) - 1));
}


TEST(HttpCgiToolTest_malformedApplicationHeadersKeepSafetyLimits)
{
    CgiToolTestStream stream;
    HttpSession session;
    session.attachStream(&stream);
    HttpExtConnector connector;
    connector.setHttpSession(&session);
    CHECK_EQUAL(LS_FAIL, processTestLine(&connector, "Content-Length: 5\1"));
    CHECK_EQUAL(LS_FAIL, processTestLine(&connector, "Transfer-Encoding: chunked\1"));
    CHECK_EQUAL(LS_FAIL, HttpCgiTool::processHeaderLine(
                    &connector, "Content-Length", 14, "5\1", 2));

    std::string oversized("X Bad: ");
    oversized.append(HRH_MAX_LEN, 'a');
    const int rejected = HttpCgiTool::RESP_HEADER_ERR_SET;
    CHECK_EQUAL(rejected, HttpCgiTool::processHeaderLine(
                    &connector, oversized.data(),
                    oversized.data() + oversized.size()));
    CHECK_EQUAL(SC_500, session.getReq()->getStatusCode());
    CHECK(!connector.isRecoverable());
}

TEST(HttpCgiToolTest_stripBackendHopByHopResponseFields)
{
    HttpSession session;
    HttpExtConnector connector;
    connector.setHttpSession(&session);
    connector.setRespState(HEC_RESP_PROXY);
    const char *names[] = { "TE", "Trailer", "Upgrade" };
    const char *values[] = { "trailers", "Digest", "other" };
    for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); ++i)
    {
        CHECK_EQUAL(0, HttpCgiTool::processHeaderLine(
                        &connector, names[i], strlen(names[i]), values[i],
                        strlen(values[i])));
        const char *value;
        int valueLen;
        CHECK_EQUAL(-1, session.getResp()->getRespHeaders().getHeader(
                        names[i], strlen(names[i]), &value, valueLen));
    }
}

TEST(HttpCgiToolTest_stripBackendProxyAuthenticationFields)
{
    HttpSession session;
    HttpExtConnector connector;
    connector.setHttpSession(&session);
    connector.setRespState(HEC_RESP_PROXY);
    const char *names[] =
    {
        "Proxy-Authenticate", "Proxy-Authentication-Info"
    };
    const char *values[] =
    {
        "Basic realm=backend", "nextnonce=secret"
    };
    for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); ++i)
    {
        CHECK_EQUAL(0, HttpCgiTool::processHeaderLine(
                        &connector, names[i], strlen(names[i]), values[i],
                        strlen(values[i])));
        const char *value;
        int valueLen;
        CHECK_EQUAL(-1, session.getResp()->getRespHeaders().getHeader(
                        names[i], strlen(names[i]), &value, valueLen));
    }

    CHECK_EQUAL(0, HttpCgiTool::processHeaderLine(
                    &connector, "WWW-Authenticate", 16,
                    "Basic realm=origin", 18));
    int valueLen;
    CHECK(session.getResp()->getRespHeaders().getHeader(
              HttpRespHeaders::H_WWW_AUTHENTICATE, &valueLen) != NULL);

    const char response[] =
        "HTTP/1.1 407 Proxy Authentication Required\r\n"
        "Proxy-Authenticate: Basic realm=backend\r\n"
        "Proxy-Authentication-Info: nextnonce=secret\r\n"
        "Content-Length: 0\r\n\r\n";
    HttpSession parsedSession;
    HttpExtConnector parsedConnector;
    parsedConnector.setHttpSession(&parsedSession);
    parsedConnector.setRespState(HEC_RESP_PROXY);
    CHECK_EQUAL((int)strlen(response), HttpCgiTool::parseRespHeader(
                    &parsedConnector, response, strlen(response)));
    HttpRespHeaders &parsedHeaders = parsedSession.getResp()->getRespHeaders();
    const char *parsedValue;
    CHECK_EQUAL(-1, parsedHeaders.getHeader("Proxy-Authenticate", 18,
                                            &parsedValue, valueLen));
    CHECK_EQUAL(-1, parsedHeaders.getHeader("Proxy-Authentication-Info", 25,
                                            &parsedValue, valueLen));
}

TEST(HttpCgiToolTest_stripBackendConnectionNominatedFields)
{
    const char response[] =
        "HTTP/1.1 200 OK\r\n"
        "X-Before: secret\r\n"
        "Content-Type: text/plain\r\n"
        "Connection: x-before, X-After, content-type\r\n"
        "X-After: secret\r\n"
        "Content-Length: 0\r\n"
        "\r\n";
    HttpSession session;
    HttpExtConnector connector;
    connector.setHttpSession(&session);
    connector.setRespState(HEC_RESP_PROXY);

    CHECK_EQUAL((int)strlen(response), HttpCgiTool::parseRespHeader(
                    &connector, response, strlen(response)));
    const char *value;
    int valueLen;
    HttpRespHeaders &headers = session.getResp()->getRespHeaders();
    CHECK_EQUAL(-1, headers.getHeader("X-Before", 8, &value, valueLen));
    CHECK_EQUAL(-1, headers.getHeader("X-After", 7, &value, valueLen));
    CHECK(headers.getHeader(HttpRespHeaders::H_CONTENT_TYPE,
                            &valueLen) == NULL);
    CHECK_EQUAL(0, headers.getUniqueCnt());
    CHECK_EQUAL((int64_t)0, connector.getRespContentLen());
}

TEST(HttpCgiToolTest_parseConnectionNominatedFramingFields)
{
    const char *responses[] =
    {
        "HTTP/1.1 200 OK\r\n"
        "Connection: Content-Length\r\n"
        "Content-Length: 0\r\n\r\n",
        "HTTP/1.1 200 OK\r\n"
        "Connection: Transfer-Encoding\r\n"
        "Transfer-Encoding: chunked\r\n\r\n"
    };
    const int64_t lengths[] = { 0, LSI_BODY_SIZE_CHUNK };

    for (unsigned i = 0; i < sizeof(responses) / sizeof(responses[0]); ++i)
    {
        HttpSession session;
        HttpExtConnector connector;
        connector.setHttpSession(&session);
        connector.setRespState(HEC_RESP_PROXY);
        CHECK_EQUAL((int)strlen(responses[i]), HttpCgiTool::parseRespHeader(
                        &connector, responses[i], strlen(responses[i])));
        CHECK_EQUAL(lengths[i], connector.getRespContentLen());
    }
}

TEST(HttpCgiToolTest_rejectInvalidBackendConnectionOption)
{
    HttpSession session;
    HttpExtConnector connector;
    connector.setHttpSession(&session);
    connector.setRespState(HEC_RESP_PROXY);
    const char response[] =
        "HTTP/1.1 200 OK\r\n"
        "Connection: invalid option\r\n"
        "Content-Length: 0\r\n"
        "\r\n";

    CHECK_EQUAL(LS_FAIL, HttpCgiTool::parseRespHeader(
                    &connector, response, strlen(response)));
}

TEST(HttpCgiToolTest_closeUnframedBackendResponse)
{
    HttpSession session;
    HttpExtConnector connector;
    connector.setHttpSession(&session);
    connector.setRespState(HEC_RESP_PROXY);
    const char response[] =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/plain\r\n"
        "\r\n";

    CHECK_EQUAL((int)strlen(response), HttpCgiTool::parseRespHeader(
                    &connector, response, strlen(response)));
    CHECK(connector.getRespState() & HEC_RESP_CONN_CLOSE);
    CHECK_EQUAL((int64_t)LSI_BODY_SIZE_UNKNOWN,
                connector.getRespContentLen());
}

TEST(HttpCgiToolTest_rejectMalformedBackendStatusLines)
{
    const char *invalid[] =
    {
        "HTTP/1.x 200 OK\r\n\r\n",
        "HTTP/1.1X200 OK\r\n\r\n",
        "HTTP/1.1 20x Bad\r\n\r\n",
        "HTTP/1.1 200OK\r\n\r\n",
        "HTTP/1.1 200 Bad\vReason\r\n\r\n",
        "Header: value\r\n\r\n",
        "\r\n"
    };
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i)
    {
        HttpSession session;
        HttpExtConnector connector;
        connector.setHttpSession(&session);
        connector.setRespState(HEC_RESP_PROXY);
        CHECK_EQUAL(LS_FAIL, HttpCgiTool::parseRespHeader(
                        &connector, invalid[i], strlen(invalid[i])));
    }

    HttpSession session;
    HttpExtConnector connector;
    connector.setHttpSession(&session);
    connector.setRespState(HEC_RESP_PROXY);
    const char duplicate[] =
        "HTTP/1.1 200 OK\r\n"
        "HTTP/1.1 404 Not Found\r\n"
        "\r\n";
    CHECK_EQUAL(LS_FAIL, HttpCgiTool::parseRespHeader(
                    &connector, duplicate, strlen(duplicate)));
}

TEST(HttpCgiToolTest_rejectUnsolicitedBackendUpgrade)
{
    const char *informational[] =
    {
        "HTTP/1.1 101 Switching Protocols\r\n\r\n"
    };
    for (unsigned i = 0;
         i < sizeof(informational) / sizeof(informational[0]); ++i)
    {
        HttpSession session;
        HttpExtConnector connector;
        connector.setHttpSession(&session);
        connector.setRespState(HEC_RESP_PROXY);
        CHECK_EQUAL(LS_FAIL, HttpCgiTool::parseRespHeader(
                        &connector, informational[i],
                        strlen(informational[i])));
    }
}

TEST(HttpCgiToolTest_consumeInformationalBlocksBeforeFinalResponse)
{
    const std::string response =
        "HTTP/1.1 100 Continue\r\n\r\n"
        "HTTP/1.1 103 Early Hints\r\nLink: </style.css>; rel=preload\r\n\r\n"
        "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhello";
    for (size_t split = 0; split <= response.size() - 5; ++split)
    {
        HttpSession session;
        HttpExtConnector connector;
        connector.setHttpSession(&session);
        connector.setRespState(HEC_RESP_PROXY);
        std::string pending = response.substr(0, split);
        int used = HttpCgiTool::parseRespHeader(&connector, pending.data(),
                                               pending.size());
        CHECK(used >= 0);
        if (used < 0)
            continue;
        pending.erase(0, used);
        pending.append(response, split, std::string::npos);
        if (!(connector.getRespState() & HttpReq::HEADER_OK))
        {
            used = HttpCgiTool::parseRespHeader(&connector, pending.data(),
                                               pending.size());
            CHECK(used >= 0);
            if (used < 0)
                continue;
            pending.erase(0, used);
        }
        CHECK_EQUAL(std::string("hello"), pending);
        CHECK_EQUAL(SC_200, session.getReq()->getStatusCode());
        CHECK(!session.getReq()->noRespBody());
        CHECK_EQUAL((int64_t)5, connector.getRespContentLen());
        CHECK(!session.getResp()->getRespHeaders().isHeaderSet(
                                                    HttpRespHeaders::H_LINK));
    }
}

TEST(HttpCgiToolTest_rejectUnlistedProxyStatus)
{
    const unsigned codes[] = { 226, 299, 499, 511, 520, 599 };
    for (const unsigned *p = codes;
         p < codes + sizeof(codes) / sizeof(codes[0]); ++p)
    {
        HttpSession session;
        HttpExtConnector connector;
        connector.setHttpSession(&session);
        connector.setRespState(HEC_RESP_PROXY);
        char response[128];
        int len = snprintf(response, sizeof(response),
            "HTTP/1.1 %u Extension\r\nContent-Length: 0\r\n\r\n", *p);
        CHECK_EQUAL(LS_FAIL, HttpCgiTool::parseRespHeader(&connector,
                                                       response, len));
    }
}

TEST(HttpCgiToolTest_rejectFramingOnBodylessBackendResponses)
{
    const char *invalid[] =
    {
        "HTTP/1.1 204 No Content\r\nContent-Length: 1\r\n\r\n",
        "HTTP/1.1 204 No Content\r\nTransfer-Encoding: chunked\r\n\r\n",
        "HTTP/1.1 205 Reset Content\r\nContent-Length: 1\r\n\r\n",
        "HTTP/1.1 205 Reset Content\r\nTransfer-Encoding: chunked\r\n\r\n"
    };
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i)
    {
        HttpSession session;
        HttpExtConnector connector;
        connector.setHttpSession(&session);
        connector.setRespState(HEC_RESP_PROXY);
        CHECK_EQUAL(LS_FAIL, HttpCgiTool::parseRespHeader(
                        &connector, invalid[i], strlen(invalid[i])));
    }

    const char *valid[] =
    {
        "HTTP/1.1 204 No Content\r\nContent-Length: 0\r\n\r\n",
        "HTTP/1.1 205 Reset Content\r\nContent-Length: 0\r\n\r\n",
        "HTTP/1.1 304 Not Modified\r\nContent-Length: 123\r\n\r\n"
    };
    for (unsigned i = 0; i < sizeof(valid) / sizeof(valid[0]); ++i)
    {
        HttpSession session;
        HttpExtConnector connector;
        connector.setHttpSession(&session);
        connector.setRespState(HEC_RESP_PROXY);
        CHECK_EQUAL((int)strlen(valid[i]), HttpCgiTool::parseRespHeader(
                        &connector, valid[i], strlen(valid[i])));
        if (i == 0)
            CHECK_EQUAL((off_t)LSI_BODY_SIZE_UNKNOWN,
                        connector.getRespContentLen());
    }
}

TEST(HttpCgiToolTest_allowReuseOfBodylessBackendResponses)
{
    const char *responses[] =
    {
        "HTTP/1.1 200 OK\r\nContent-Length: 12\r\n\r\n",
        "HTTP/1.1 204 No Content\r\n\r\n",
        "HTTP/1.1 205 Reset Content\r\nContent-Length: 0\r\n\r\n",
        "HTTP/1.1 304 Not Modified\r\nContent-Length: 12\r\n\r\n"
    };
    for (unsigned i = 0; i < sizeof(responses) / sizeof(responses[0]); ++i)
    {
        HttpSession session;
        HttpExtConnector connector;
        connector.setHttpSession(&session);
        connector.setRespState(HEC_RESP_PROXY);
        if (i == 0)
        {
            session.getReq()->setMethod(HttpMethod::HTTP_HEAD);
            session.getReq()->setNoRespBody();
        }
        CHECK_EQUAL((int)strlen(responses[i]), HttpCgiTool::parseRespHeader(
                        &connector, responses[i], strlen(responses[i])));
        CHECK(!(connector.getRespState() & HEC_RESP_CONN_CLOSE));
    }
}

TEST(HttpCgiToolTest_unsupportedTransferCodingOnlyFailsProxyResponses)
{
    const char *codings[] = { "identity", "gzip, chunked", "chunked, gzip" };
    for (unsigned i = 0; i < sizeof(codings) / sizeof(codings[0]); ++i)
    {
        char response[128];
        int len = snprintf(response, sizeof(response),
            "HTTP/1.1 200 OK\r\nTransfer-Encoding: %s\r\n\r\n", codings[i]);
        HttpSession proxySession;
        HttpExtConnector proxyConnector;
        proxyConnector.setHttpSession(&proxySession);
        proxyConnector.setRespState(HEC_RESP_PROXY);
        CHECK_EQUAL(LS_FAIL, HttpCgiTool::parseRespHeader(
                        &proxyConnector, response, len));

        // CGI, FastCGI, and LSAPI frame the body outside these fields.
        len = snprintf(response, sizeof(response),
            "Status: 200\r\nTransfer-Encoding: %s\r\n\r\n", codings[i]);
        HttpSession session;
        HttpExtConnector connector;
        connector.setHttpSession(&session);
        CHECK_EQUAL(len, HttpCgiTool::parseRespHeader(&connector, response,
                                                      len));
        CHECK_EQUAL((int64_t)LSI_BODY_SIZE_UNKNOWN,
                    connector.getRespContentLen());
        const char *value;
        int valueLen;
        CHECK_EQUAL(-1, session.getResp()->getRespHeaders().getHeader(
                        "Transfer-Encoding", 17, &value, valueLen));
    }
}

TEST(HttpCgiToolTest_chunkedOverridesBackendContentLength)
{
    const char *responses[] =
    {
        "HTTP/1.1 200 OK\r\n"
        "Content-Length: 4\r\n"
        "Transfer-Encoding: chunked\r\n\r\n",
        "HTTP/1.1 200 OK\r\n"
        "Transfer-Encoding: chunked\r\n"
        "Content-Length: 4\r\n\r\n",
        "HTTP/1.1 200 OK\r\n"
        "Transfer-Encoding: chunked\r\n"
        "Content-Length: bogus\r\n\r\n",
        "HTTP/1.1 200 OK\r\n"
        "Connection: Content-Length\r\n"
        "Content-Length: 4\r\n"
        "Transfer-Encoding: chunked\r\n\r\n",
        "HTTP/1.1 200 OK\r\n"
        "Connection: Transfer-Encoding\r\n"
        "Transfer-Encoding: chunked\r\n"
        "Content-Length: 4\r\n\r\n"
    };
    for (unsigned i = 0; i < sizeof(responses) / sizeof(responses[0]); ++i)
    {
        HttpSession session;
        HttpExtConnector connector;
        connector.setHttpSession(&session);
        connector.setRespState(HEC_RESP_PROXY);
        CHECK_EQUAL((int)strlen(responses[i]), HttpCgiTool::parseRespHeader(
                        &connector, responses[i], strlen(responses[i])));
        CHECK_EQUAL((int64_t)LSI_BODY_SIZE_CHUNK, connector.getRespContentLen());
        CHECK_EQUAL((int64_t)LSI_BODY_SIZE_CHUNK,
                    session.getResp()->getContentLen());
        CHECK(!(connector.getRespState() & HEC_RESP_CONT_LEN));
        CHECK(!session.getReq()->getContextState(RESP_CONT_LEN_SET));
    }
}

TEST(HttpCgiToolTest_rejectAmbiguousBackendResponseFraming)
{
    const char *invalid[] =
    {
        "HTTP/1.1 200 OK\r\n"
        "Content-Length: 4\r\n"
        "Transfer-Encoding: gzip, chunked\r\n\r\n",
        "HTTP/1.1 200 OK\r\n"
        "Transfer-Encoding: chunked\r\n"
        "Transfer-Encoding: chunked\r\n\r\n"
    };
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i)
    {
        HttpSession session;
        HttpExtConnector connector;
        connector.setHttpSession(&session);
        connector.setRespState(HEC_RESP_PROXY);
        CHECK_EQUAL(LS_FAIL, HttpCgiTool::parseRespHeader(
                        &connector, invalid[i], strlen(invalid[i])));
    }
}

TEST(HttpCgiToolTest_rejectMalformedBackendLines)
{
    const char *invalid[] =
    {
        "HTTP/1.1 200 OK\r\r\nContent-Length: 0\r\n\r\n",
        "HTTP/1.1 200 OK\r\nX-Test: one\r\n two\r\n\r\n",
        "HTTP/1.1 200 OK\r\nX-Test\r\n\r\n",
        "HTTP/1.1 200 OK\r\n: value\r\n\r\n"
    };
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i)
    {
        HttpSession session;
        HttpExtConnector connector;
        connector.setHttpSession(&session);
        connector.setRespState(HEC_RESP_PROXY);
        CHECK_EQUAL(LS_FAIL, HttpCgiTool::parseRespHeader(
                        &connector, invalid[i], strlen(invalid[i])));
    }
}

TEST(HttpCgiToolTest_normalizeBackendLfDelimiters)
{
    const char response[] = "HTTP/1.1 200 OK\nContent-Length: 0\n\n";
    HttpSession session;
    HttpExtConnector connector;
    connector.setHttpSession(&session);
    connector.setRespState(HEC_RESP_PROXY);
    CHECK_EQUAL((int)strlen(response), HttpCgiTool::parseRespHeader(
                    &connector, response, strlen(response)));
    CHECK_EQUAL((int64_t)0, connector.getRespContentLen());
    CHECK(connector.getRespState() & HEC_RESP_CONN_CLOSE);
}

TEST(HttpCgiToolTest_stripBackendWhitespaceBeforeColon)
{
    const char response[] =
        "HTTP/1.1 200 OK\r\nContent-Length \t: 0\r\n\r\n";
    HttpSession session;
    HttpExtConnector connector;
    connector.setHttpSession(&session);
    connector.setRespState(HEC_RESP_PROXY);
    CHECK_EQUAL((int)strlen(response), HttpCgiTool::parseRespHeader(
                    &connector, response, strlen(response)));
    CHECK_EQUAL((off_t)0, connector.getRespContentLen());
}

// #include "httpcgitooltest.h"
// #include <http/httpsession.h>
// #include <http/httpextconnector.h>
// #include <http/httpcgitool.h>
// #include "unittest-cpp/UnitTest++.h"
//
// TEST( HttpCgiToolTest_test)
// {
//     HttpSession session;
//     HttpExtConnector connector;
//     connector.setHttpSession( &session );
//     session.getReq()->reset();
//     char test1[] =
//     "staTus: 404 not found   \t \r \n"
//     "Content-Type: \tapplication/x-testcgi \n"
//     "Script-Control: no-abort \n"
//     "Http-eXtended:my-extension\n"
//     "MultiLineHeader: line1\n"
//     " line2\r\n"
//     "\n"
//     "this is the resp body";
//     char * pEnd = test1 + strlen( test1 );
//     char * pCur = test1;
//     char * pBuf = test1;
//     int status = 0;
//     while( pCur < pEnd )
//     {
//         pCur++;
//         int ret = HttpCgiTool::parseRespHeader( &connector, pBuf, pCur - pBuf, status );
//         if ( ret > 0 )
//             pBuf += ret;
//         if ( status == HttpReq::HEADER_OK )
//             break;
//     }
//
//     CHECK( strncmp( pBuf, "this is the resp body", 21 ) == 0 );
//     CHECK( session.getReq()->getStatusCode() == SC_404 );
//     session.getResp()->getOutputBuf().append( '\0' );
//     const char * pOutput = session.getResp()->getOutputBuf().begin();
//     CHECK( strstr( pOutput,
//                     "Content-Type: \tapplication/x-testcgi\r\n" ) != NULL );
//     CHECK( strstr( pOutput,
//                     "Http-eXtended:my-extension\r\n" ) != NULL );
//     CHECK( strstr( pOutput,     "MultiLineHeader: line1\r\n"
//                                          " line2\r\n" ) != NULL );
//     CHECK( *session.getReq()->getLocation() == 0 );
//
//     char test2[] = "Location: http://www.somewhere.com/\n\n";
//     status = 0;
//     session.getResp()->reset();
//     session.getReq()->setStatusCode( SC_200 );
//     int ret = HttpCgiTool::parseRespHeader( &connector, test2, strlen( test2 ), status );
//     CHECK( ret == (int)strlen( test2 ) );
//     CHECK( status == HttpReq::HEADER_OK );
//     CHECK( session.getReq()->getStatusCode() == SC_302 );
//     session.getResp()->getOutputBuf().append( '\0' );
//     pOutput = session.getResp()->getOutputBuf().begin();
//
//     CHECK( strstr( pOutput,
//                     "Location: http://www.somewhere.com/\r\n" ) != NULL );
//     CHECK( *session.getReq()->getLocation() == 0 );
//
//     char test3[] = "Location: /internal/redirect/url\n\n";
//     status = 0;
//     session.getResp()->reset();
//     session.getReq()->setStatusCode( SC_200 );
//     ret = HttpCgiTool::parseRespHeader( &connector, test3, strlen( test3 ), status );
//     CHECK( ret == (int)strlen( test3 ) );
//     CHECK( status == HttpReq::HEADER_OK );
//     CHECK( session.getReq()->getStatusCode() == SC_200 );
//     session.getResp()->getOutputBuf().append( '\0' );
//     pOutput = session.getResp()->getOutputBuf().begin();
//
//     CHECK( strstr( pOutput,
//                     "/internal/redirect/url" ) == NULL );
//     CHECK( strcmp( "/internal/redirect/url",
//                             session.getReq()->getLocation()) == 0 );
//
//
// }

#endif
