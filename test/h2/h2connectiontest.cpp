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

#include <h2/h2connection.h>
#include <h2/h2stream.h>
#include <http/clientinfo.h>

#include "unittest-cpp/UnitTest++.h"

#include <string.h>


class TestHioStream : public HioStream
{
public:
    int read(char *, int)                         {   return 0;   }
    int write(const char *, int size)             {   return size;   }
    int writev(const struct iovec *, int)          {   return 0;   }
    int flush()                                    {   return 0;   }
    int close()                                    {   return 0;   }
    void suspendRead()                             {}
    void continueRead()                            {}
    void suspendWrite()                            {}
    void continueWrite()                           {}
    int sendRespHeaders(HttpRespHeaders *, send_hdr_flag)
    {   return 0;   }
    void switchWriteToRead()                       {}

private:
    const char *buildLogId()
    {
        appendLogId("h2-test", true);
        return "h2-test";
    }
};


class TestPassiveH2Connection : public H2Connection
{
public:
    int assignStreamHandler(H2StreamBase *stream)
    {
        stream->setFlag(HIO_FLAG_INIT_SESS, 0);
        return 0;
    }
};


class TestFailingOutputH2Connection : public H2Connection
{
public:
    ssize_t directBuffer(const char *, size_t)
    {   return LS_FAIL;   }

    int appendSendfileOutput(int, off_t, int)
    {   return LS_FAIL;   }

    bool isDropped() const
    {   return m_h2flag & H2_CONN_FLAG_DROP;   }

    int receiveHeaderTableSetting(uint32_t capacity)
    {
        unsigned char setting[6] =
        {
            0, H2_SETTINGS_HEADER_TABLE_SIZE,
            (unsigned char)(capacity >> 24),
            (unsigned char)(capacity >> 16),
            (unsigned char)(capacity >> 8),
            (unsigned char)capacity
        };
        m_bufInput.append((const char *)setting, sizeof(setting));
        m_iCurrentFrameRemain = sizeof(setting);
        H2FrameHeader header(sizeof(setting), H2_FRAME_SETTINGS, 0, 0);
        return processSettingFrame(&header, false);
    }

    unsigned getEncoderTableCapacity() const
    {   return m_hpack_enc.hpe_max_capacity;   }

    unsigned getDecoderTableCapacity() const
    {   return m_hpack_dec.hpd_max_capacity;   }

    int emitTableSizeUpdate(unsigned char *buf, int len)
    {   return appendHpackTableSizeUpdate(buf, buf + len);   }
};


static unsigned char *encodeHeader(lshpack_enc *encoder, unsigned char *dst,
                                   unsigned char *end, const char *name,
                                   const char *value)
{
    char storage[256];
    size_t nameLen = strlen(name);
    size_t valueLen = strlen(value);
    CHECK(nameLen + valueLen <= sizeof(storage));
    if (nameLen + valueLen > sizeof(storage))
        return dst;
    memcpy(storage, name, nameLen);
    memcpy(storage + nameLen, value, valueLen);

    lsxpack_header header;
    lsxpack_header_set_offset2(&header, storage, 0, nameLen, nameLen,
                               valueLen);
    return lshpack_enc_encode(encoder, dst, end, &header);
}


static int encodeRequest(lshpack_enc *encoder, unsigned char *block,
                         size_t capacity)
{
    unsigned char *cur = block;
    unsigned char *end = block + capacity;
    cur = encodeHeader(encoder, cur, end, ":method", "GET");
    cur = encodeHeader(encoder, cur, end, ":scheme", "https");
    cur = encodeHeader(encoder, cur, end, ":authority", "example.test");
    cur = encodeHeader(encoder, cur, end, ":path", "/private");
    cur = encodeHeader(encoder, cur, end, "authorization", "Bearer secret");
    CHECK(cur > block);
    return cur - block;
}


static int appendSplitRequest(char *wire, const unsigned char *block,
                              int blockLen, unsigned char headersFlags,
                              unsigned char continuationFlags)
{
    char *p = wire;
    memcpy(p, H2_CLIENT_PREFACE, H2_CLIENT_PREFACE_LEN);
    p += H2_CLIENT_PREFACE_LEN;

    H2FrameHeader settings(0, H2_FRAME_SETTINGS, 0, 0);
    memcpy(p, &settings, H2_FRAME_HEADER_SIZE);
    p += H2_FRAME_HEADER_SIZE;

    int firstLen = blockLen - 1;
    H2FrameHeader headers(firstLen, H2_FRAME_HEADERS, headersFlags, 1);
    memcpy(p, &headers, H2_FRAME_HEADER_SIZE);
    p += H2_FRAME_HEADER_SIZE;
    memcpy(p, block, firstLen);
    p += firstLen;

    H2FrameHeader continuation(1, H2_FRAME_CONTINUATION,
                               continuationFlags, 1);
    memcpy(p, &continuation, H2_FRAME_HEADER_SIZE);
    p += H2_FRAME_HEADER_SIZE;
    *p++ = block[blockLen - 1];
    return p - wire;
}


static int encodeInvalidRequest(lshpack_enc *encoder, unsigned char *block,
                                size_t capacity)
{
    unsigned char *cur = block;
    unsigned char *end = block + capacity;
    cur = encodeHeader(encoder, cur, end, ":method", "GET");
    cur = encodeHeader(encoder, cur, end, ":scheme", "https");
    cur = encodeHeader(encoder, cur, end, ":authority", "example.test");
    cur = encodeHeader(encoder, cur, end, ":path", "/private");
    cur = encodeHeader(encoder, cur, end, "connection", "close");
    cur = encodeHeader(encoder, cur, end, "authorization", "Bearer secret");
    CHECK(cur > block);
    return cur - block;
}


static bool decodesWithoutHistory(const unsigned char *block, int length)
{
    lshpack_dec decoder;
    lshpack_dec_init(&decoder);
    const unsigned char *src = block;
    const unsigned char *end = block + length;
    char output[512];
    lsxpack_header header;
    int rc = 0;
    while (src < end && rc == 0)
    {
        lsxpack_header_prepare_decode(&header, output, 0, sizeof(output));
        rc = lshpack_dec_decode(&decoder, &src, end, &header);
    }
    lshpack_dec_cleanup(&decoder);
    return rc == 0;
}


TEST(H2ConnectionTest_refusedStreamStillAdvancesHpackDecoder)
{
    lshpack_enc encoder;
    lshpack_enc_init(&encoder);

    unsigned char first[512];
    unsigned char second[512];
    int firstLen = encodeRequest(&encoder, first, sizeof(first));
    CHECK(encoder.hpe_nelem > 0);
    int secondLen = encodeRequest(&encoder, second, sizeof(second));
    CHECK(!decodesWithoutHistory(second, secondLen));

    TestHioStream transport;
    H2Connection connection;
    connection.attachStream(&transport);
    connection.testSetServerMaxStreams(0);

    CHECK_EQUAL(0, connection.testDecodeHeaders(1, first, firstLen,
                                                H2_FLAG_END_HEADERS));
    CHECK_EQUAL(0, connection.testDecodeHeaders(3, second, secondLen,
                                                H2_FLAG_END_HEADERS));
    CHECK_EQUAL(26, connection.getBuf()->size());

    char frames[26];
    CHECK_EQUAL(26, connection.getBuf()->moveTo(frames, sizeof(frames)));
    const H2FrameHeader *firstRst = (const H2FrameHeader *)frames;
    const H2FrameHeader *secondRst = (const H2FrameHeader *)(frames + 13);
    CHECK_EQUAL(H2_FRAME_RST_STREAM, firstRst->getType());
    CHECK_EQUAL((uint32_t)1, firstRst->getStreamId());
    CHECK_EQUAL(H2_FRAME_RST_STREAM, secondRst->getType());
    CHECK_EQUAL((uint32_t)3, secondRst->getStreamId());
    CHECK_EQUAL((unsigned char)H2_ERROR_REFUSED_STREAM,
                (unsigned char)frames[12]);
    CHECK_EQUAL((unsigned char)H2_ERROR_REFUSED_STREAM,
                (unsigned char)frames[25]);

    connection.detachStream();
    lshpack_enc_cleanup(&encoder);
}

TEST(H2ConnectionTest_requestTrailersPreserveHpackState)
{
    lshpack_enc encoder;
    lshpack_enc_init(&encoder);

    unsigned char initial[512];
    unsigned char trailer[512];
    unsigned char next[512];
    int initialLen = encodeRequest(&encoder, initial, sizeof(initial));
    unsigned char *trailerEnd = encodeHeader(&encoder, trailer,
                                              trailer + sizeof(trailer),
                                              "x-request-trailer", "value");
    int trailerLen = trailerEnd - trailer;
    int nextLen = encodeRequest(&encoder, next, sizeof(next));
    CHECK(!decodesWithoutHistory(next, nextLen));

    ClientInfo client;
    TestHioStream transport;
    transport.setClientInfo(&client);
    TestPassiveH2Connection connection;
    connection.attachStream(&transport);

    CHECK_EQUAL(LS_OK, connection.testVerifyStreamId(1));
    CHECK_EQUAL(0, connection.testDecodeHeaders(1, initial, initialLen,
                                                H2_FLAG_END_HEADERS));
    CHECK_EQUAL(LS_OK, connection.testVerifyStreamId(1));
    CHECK_EQUAL(0, connection.testDecodeHeaders(
                       1, trailer, trailerLen,
                       H2_FLAG_END_HEADERS | H2_FLAG_END_STREAM));

    connection.testSetServerMaxStreams(0);
    CHECK_EQUAL(LS_OK, connection.testVerifyStreamId(3));
    CHECK_EQUAL(0, connection.testDecodeHeaders(3, next, nextLen,
                                                H2_FLAG_END_HEADERS));
    CHECK_EQUAL(13, connection.getBuf()->size());
    char rstFrame[13];
    CHECK_EQUAL(13, connection.getBuf()->moveTo(rstFrame, sizeof(rstFrame)));
    CHECK_EQUAL(H2_FRAME_RST_STREAM,
                ((H2FrameHeader *)rstFrame)->getType());
    CHECK_EQUAL((unsigned char)H2_ERROR_REFUSED_STREAM,
                (unsigned char)rstFrame[12]);

    connection.onCloseEx();
    connection.detachStream();
    lshpack_enc_cleanup(&encoder);
}


TEST(H2ConnectionTest_closedStreamHeadersPreserveHpackState)
{
    lshpack_enc encoder;
    lshpack_enc_init(&encoder);

    unsigned char first[512];
    unsigned char trailer[512];
    unsigned char next[512];
    int firstLen = encodeRequest(&encoder, first, sizeof(first));
    unsigned char *trailerEnd = encodeHeader(&encoder, trailer,
                                              trailer + sizeof(trailer),
                                              "x-late-trailer", "value");
    int trailerLen = trailerEnd - trailer;
    int nextLen = encodeRequest(&encoder, next, sizeof(next));
    CHECK(!decodesWithoutHistory(next, nextLen));

    TestHioStream transport;
    H2Connection connection;
    connection.attachStream(&transport);
    connection.testSetServerMaxStreams(0);

    CHECK_EQUAL(LS_OK, connection.testVerifyStreamId(1));
    CHECK_EQUAL(0, connection.testDecodeHeaders(1, first, firstLen,
                                                H2_FLAG_END_HEADERS));
    CHECK_EQUAL(LS_OK, connection.testVerifyStreamId(1));
    CHECK_EQUAL(0, connection.testDecodeHeaders(
                       1, trailer, trailerLen,
                       H2_FLAG_END_HEADERS | H2_FLAG_END_STREAM));
    CHECK_EQUAL(LS_OK, connection.testVerifyStreamId(3));
    CHECK_EQUAL(0, connection.testDecodeHeaders(3, next, nextLen,
                                                H2_FLAG_END_HEADERS));

    CHECK_EQUAL(39, connection.getBuf()->size());
    char frames[39];
    CHECK_EQUAL(39, connection.getBuf()->moveTo(frames, sizeof(frames)));
    CHECK_EQUAL((unsigned char)H2_ERROR_REFUSED_STREAM,
                (unsigned char)frames[12]);
    CHECK_EQUAL((unsigned char)H2_ERROR_STREAM_CLOSED,
                (unsigned char)frames[25]);
    CHECK_EQUAL((unsigned char)H2_ERROR_REFUSED_STREAM,
                (unsigned char)frames[38]);

    connection.detachStream();
    lshpack_enc_cleanup(&encoder);
}


TEST(H2ConnectionTest_paddedHeadersDoNotTrimContinuation)
{
    lshpack_enc encoder;
    lshpack_enc_init(&encoder);
    unsigned char block[512];
    int blockLen = encodeRequest(&encoder, block, sizeof(block));
    CHECK(blockLen > 1);

    char wire[H2_CLIENT_PREFACE_LEN + H2_FRAME_HEADER_SIZE * 3
              + sizeof(block) + 8];
    char *p = wire;
    memcpy(p, H2_CLIENT_PREFACE, H2_CLIENT_PREFACE_LEN);
    p += H2_CLIENT_PREFACE_LEN;

    H2FrameHeader settings(0, H2_FRAME_SETTINGS, 0, 0);
    memcpy(p, &settings, H2_FRAME_HEADER_SIZE);
    p += H2_FRAME_HEADER_SIZE;

    const unsigned padding = 5;
    int firstLen = blockLen - 1;
    H2FrameHeader headers(1 + firstLen + padding, H2_FRAME_HEADERS,
                          H2_FLAG_PADDED, 1);
    memcpy(p, &headers, H2_FRAME_HEADER_SIZE);
    p += H2_FRAME_HEADER_SIZE;
    *p++ = padding;
    memcpy(p, block, firstLen);
    p += firstLen;
    memset(p, 0, padding);
    p += padding;

    H2FrameHeader continuation(1, H2_FRAME_CONTINUATION,
                               H2_FLAG_END_HEADERS, 1);
    memcpy(p, &continuation, H2_FRAME_HEADER_SIZE);
    p += H2_FRAME_HEADER_SIZE;
    *p++ = block[blockLen - 1];

    TestHioStream transport;
    H2Connection connection;
    connection.attachStream(&transport);
    connection.testSetServerMaxStreams(0);

    CHECK_EQUAL(0, connection.h2cUpgrade(NULL, wire, p - wire));
    CHECK(connection.getBuf()->size() >= 13);

    connection.detachStream();
    lshpack_enc_cleanup(&encoder);
}


TEST(H2ConnectionTest_badRequestResetsStreamAndPreservesHpackState)
{
    lshpack_enc encoder;
    lshpack_enc_init(&encoder);

    unsigned char first[512];
    unsigned char second[512];
    int firstLen = encodeInvalidRequest(&encoder, first, sizeof(first));
    int secondLen = encodeRequest(&encoder, second, sizeof(second));
    CHECK(!decodesWithoutHistory(second, secondLen));

    TestHioStream transport;
    H2Connection connection;
    connection.attachStream(&transport);

    CHECK_EQUAL(0, connection.testDecodeHeaders(1, first, firstLen,
                                                H2_FLAG_END_HEADERS));
    connection.testSetServerMaxStreams(0);
    CHECK_EQUAL(0, connection.testDecodeHeaders(3, second, secondLen,
                                                H2_FLAG_END_HEADERS));
    CHECK_EQUAL(26, connection.getBuf()->size());

    char frames[26];
    CHECK_EQUAL(26, connection.getBuf()->moveTo(frames, sizeof(frames)));
    const H2FrameHeader *firstRst = (const H2FrameHeader *)frames;
    const H2FrameHeader *secondRst = (const H2FrameHeader *)(frames + 13);
    CHECK_EQUAL(H2_FRAME_RST_STREAM, firstRst->getType());
    CHECK_EQUAL((unsigned char)H2_ERROR_PROTOCOL_ERROR,
                (unsigned char)frames[12]);
    CHECK_EQUAL(H2_FRAME_RST_STREAM, secondRst->getType());
    CHECK_EQUAL((unsigned char)H2_ERROR_REFUSED_STREAM,
                (unsigned char)frames[25]);

    connection.detachStream();
    lshpack_enc_cleanup(&encoder);
}


TEST(H2ConnectionTest_refusesStreamAtPerClientLimit)
{
    lshpack_enc encoder;
    lshpack_enc_init(&encoder);
    unsigned char block[512];
    int blockLen = encodeRequest(&encoder, block, sizeof(block));

    int oldLimit = ClientInfo::getMaxStreamsPerClient();
    ClientInfo::setMaxStreamsPerClient(0);
    ClientInfo client;
    TestHioStream transport;
    transport.setClientInfo(&client);
    H2Connection connection;
    connection.attachStream(&transport);

    CHECK_EQUAL(0, connection.testDecodeHeaders(1, block, blockLen,
                                                H2_FLAG_END_HEADERS));
    CHECK_EQUAL(0, client.getH2Streams());
    CHECK_EQUAL(13, connection.getBuf()->size());
    char frame[13];
    CHECK_EQUAL(13, connection.getBuf()->moveTo(frame, sizeof(frame)));
    CHECK_EQUAL(H2_FRAME_RST_STREAM, ((H2FrameHeader *)frame)->getType());
    CHECK_EQUAL((unsigned char)H2_ERROR_REFUSED_STREAM,
                (unsigned char)frame[12]);

    connection.detachStream();
    ClientInfo::setMaxStreamsPerClient(oldLimit);
    lshpack_enc_cleanup(&encoder);
}


TEST(H2ConnectionTest_preserveInitialEndStreamAcrossContinuation)
{
    const unsigned char initialFlags[] = { H2_FLAG_END_STREAM, 0 };
    const unsigned char continuationFlags[] =
    {
        H2_FLAG_END_HEADERS,
        (unsigned char)(H2_FLAG_END_HEADERS | H2_FLAG_END_STREAM)
    };
    const unsigned char expectedEndStream[] = { H2_FLAG_END_STREAM, 0 };

    for (unsigned i = 0; i < sizeof(initialFlags); ++i)
    {
        lshpack_enc encoder;
        lshpack_enc_init(&encoder);
        unsigned char block[512];
        int blockLen = encodeRequest(&encoder, block, sizeof(block));
        CHECK(blockLen > 1);
        char wire[H2_CLIENT_PREFACE_LEN + H2_FRAME_HEADER_SIZE * 3
                  + sizeof(block)];
        int wireLen = appendSplitRequest(wire, block, blockLen,
                                         initialFlags[i],
                                         continuationFlags[i]);

        TestHioStream transport;
        H2Connection connection;
        connection.attachStream(&transport);
        connection.testSetServerMaxStreams(0);
        CHECK_EQUAL(0, connection.h2cUpgrade(NULL, wire, wireLen));
        CHECK_EQUAL(expectedEndStream[i],
                    (unsigned char)(connection.testGetDecodedHeaderFlags()
                                   & H2_FLAG_END_STREAM));

        connection.detachStream();
        lshpack_enc_cleanup(&encoder);
    }
}


TEST(H2ConnectionTest_doGoAwayEntersTerminalState)
{
    TestHioStream transport;
    H2Connection connection;
    connection.attachStream(&transport);
    CHECK_EQUAL(0, connection.onInitConnected());

    CHECK(!connection.testIsGoingAway());
    CHECK_EQUAL(0, connection.testDoGoAway(H2_ERROR_PROTOCOL_ERROR));
    CHECK(connection.testIsGoingAway());
    CHECK_EQUAL(0, connection.testDoGoAway(H2_ERROR_INTERNAL_ERROR));

    connection.detachStream();
}


TEST(H2ConnectionTest_vectorOutputFallsBackAfterDirectFailure)
{
    TestHioStream transport;
    TestFailingOutputH2Connection connection;
    connection.attachStream(&transport);
    connection.set_h2flag(H2_CONN_FLAG_DIRECT_BUF);

    IOVec iov;
    iov.append("", 0);
    iov.append("data", 4);
    CHECK_EQUAL(4, connection.appendOutput(&iov, 4));
    CHECK_EQUAL(4, connection.getBuf()->size());

    connection.detachStream();
}


TEST(H2ConnectionTest_dataPayloadFailureDropsConnection)
{
    TestHioStream transport;
    TestFailingOutputH2Connection connection;
    connection.attachStream(&transport);

    CHECK_EQUAL(LS_FAIL, connection.sendfileDataFrame(1, 0, -1, 0, 4));
    CHECK(connection.isDropped());

    connection.detachStream();
}


TEST(H2ConnectionTest_acceptLargeH2cHeaderTableMaximum)
{
    AutoBuf decoded;
    CHECK_EQUAL(LS_OK, H2Connection::decodeH2cSettings("AAH_____", 8,
                                                       decoded));
}


TEST(H2ConnectionTest_peerHeaderTableSettingUpdatesEncoder)
{
    TestFailingOutputH2Connection connection;
    CHECK_EQUAL(4096u, connection.getEncoderTableCapacity());
    CHECK_EQUAL(4096u, connection.getDecoderTableCapacity());
    CHECK_EQUAL(0, connection.receiveHeaderTableSetting(1024));
    CHECK_EQUAL(1024u, connection.getEncoderTableCapacity());
    CHECK_EQUAL(4096u, connection.getDecoderTableCapacity());

    unsigned char update[16];
    CHECK_EQUAL(3, connection.emitTableSizeUpdate(update, sizeof(update)));
    CHECK_EQUAL(0x3f, update[0]);
    CHECK_EQUAL(0xe1, update[1]);
    CHECK_EQUAL(0x07, update[2]);
    CHECK_EQUAL(0, connection.emitTableSizeUpdate(update, sizeof(update)));
}


TEST(H2ConnectionTest_headerTableUpdatesPreserveMinimum)
{
    TestFailingOutputH2Connection connection;
    CHECK_EQUAL(0, connection.receiveHeaderTableSetting(1024));
    CHECK_EQUAL(0, connection.receiveHeaderTableSetting(2048));
    CHECK_EQUAL(2048u, connection.getEncoderTableCapacity());

    unsigned char update[16];
    int len = connection.emitTableSizeUpdate(update, sizeof(update));
    CHECK_EQUAL(6, len);
    const unsigned char expected[] =
        { 0x3f, 0xe1, 0x07, 0x3f, 0xe1, 0x0f };
    CHECK_EQUAL(0, memcmp(expected, update, sizeof(expected)));
}


TEST(H2ConnectionTest_largePeerHeaderTableSettingIsClamped)
{
    TestFailingOutputH2Connection connection;
    CHECK_EQUAL(0, connection.receiveHeaderTableSetting(UINT32_MAX));
    CHECK_EQUAL(4096u, connection.getEncoderTableCapacity());
    CHECK_EQUAL(4096u, connection.getDecoderTableCapacity());
}

#endif
