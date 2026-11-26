/*****************************************************************************
*    Open LiteSpeed is an open source HTTP server.                           *
*    Copyright (C) 2013 - 2015  LiteSpeed Technologies, Inc.                 *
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
#include "h2connection.h"
#include <http/clientinfo.h>
#include <http/hiohandlerfactory.h>
#include <http/httpheader.h>
#include <http/httprespheaders.h>
#include <http/httpstatuscode.h>
#include <http/httpserverconfig.h>
#include <http/ls_http_header.h>
#include <h2/h2stream.h>
#include <h2/h2streampool.h>
#include <h2/unpackedheaders.h>
#include <log4cxx/logger.h>
#include <util/accessdef.h>
#include <util/iovec.h>
#include <util/datetime.h>
#include <lsdef.h>

#include <ctype.h>
#include "h2streambase.h"

static const char s_h2sUpgradeResponse[] =
    "HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\nUpgrade: h2c\r\n\r\n";

#define MAX_CONTROL_FRAMES_RATE 1000
#define MAX_OUT_BUF_SIZE        65536


static inline void appendNbo4Bytes(char *pBuf, uint32_t val)
{
    *pBuf++ = val >> 24;
    *pBuf++ = ((val >> 16) & 0xff);
    *pBuf++ = ((val >> 8) & 0xff);
    *pBuf++ = (val & 0xff);
}


static uint32_t readNbo4Bytes(const unsigned char *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16)
           | ((uint32_t)p[2] << 8) | p[3];
}


static bool isValidH2cSettings(const unsigned char *settings, int len)
{
    if (len == 0 || len % 6 != 0)
        return false;
    const unsigned char *end = settings + len;
    for (; settings < end; settings += 6)
    {
        uint16_t id = ((uint16_t)settings[0] << 8) | settings[1];
        uint32_t value = readNbo4Bytes(settings + 2);
        switch (id)
        {
        case H2_SETTINGS_HEADER_TABLE_SIZE:
            break;
        case H2_SETTINGS_ENABLE_PUSH:
            if (value > 1)
                return false;
            break;
        case H2_SETTINGS_INITIAL_WINDOW_SIZE:
            if (value > H2_FCW_MAX_SIZE)
                return false;
            break;
        case H2_SETTINGS_MAX_FRAME_SIZE:
            if (value < H2_DEFAULT_DATAFRAME_SIZE
                || value > H2_MAX_DATAFRAM_SIZE)
                return false;
            break;
        default:
            break;
        }
    }
    return true;
}


int H2Connection::decodeH2cSettings(const char *encoded, int encodedLen,
                                    AutoBuf &decoded)
{
    if (encoded == NULL || encodedLen <= 0
        || encodedLen > ((H2_DEFAULT_DATAFRAME_SIZE + 2) / 3) * 4
        || encodedLen % 4 == 1)
        return LS_FAIL;

    int decodedLen = encodedLen * 6 / 8;
    if (decodedLen == 0 || decodedLen % 6 != 0)
        return LS_FAIL;
    decoded.clear();
    if (decoded.guarantee(decodedLen) == -1)
        return LS_FAIL;

    uint32_t bits = 0;
    int bitCount = 0;
    char *output = decoded.end();
    char *pOutput = output;
    const char *end = encoded + encodedLen;
    for (; encoded < end; ++encoded)
    {
        unsigned char ch = *encoded;
        unsigned value;
        if (ch >= 'A' && ch <= 'Z')
            value = ch - 'A';
        else if (ch >= 'a' && ch <= 'z')
            value = ch - 'a' + 26;
        else if (ch >= '0' && ch <= '9')
            value = ch - '0' + 52;
        else if (ch == '-')
            value = 62;
        else if (ch == '_')
            value = 63;
        else
            return LS_FAIL;

        bits = (bits << 6) | value;
        bitCount += 6;
        if (bitCount >= 8)
        {
            bitCount -= 8;
            *pOutput++ = bits >> bitCount;
            if (bitCount == 0)
                bits = 0;
            else
                bits &= (1u << bitCount) - 1;
        }
    }
    if (bitCount != 0 && bits != 0)
        return LS_FAIL;
    if (pOutput - output != decodedLen)
        return LS_FAIL;
    decoded.used(decodedLen);
    return isValidH2cSettings((const unsigned char *)decoded.begin(),
                              decoded.size()) ? LS_OK : LS_FAIL;
}


// TODO: compiler warning: unused function
// static inline void append4Bytes(LoopBuf *pBuf, const char *val)
// {
//     pBuf->append(*val++);
//     pBuf->append(*val++);
//     pBuf->append(*val++);
//     pBuf->append(*val);
// }


H2Connection::H2Connection()
{
#ifdef RUN_TEST
    m_testDecodedHeaderFlags = 0;
#endif
}


HioHandler *H2Connection::get()
{
    H2Connection *pConn = new H2Connection();
    if (NULL == pConn->m_hpack_enc.hpe_buckets)
    {
        delete pConn;
        return NULL;
    }
    return pConn;
}


int H2Connection::onInitConnected()
{
    if (getStream()->isWriteBuffer())
        set_h2flag(H2_CONN_FLAG_DIRECT_BUF);
    setOS(getStream());
    getStream()->continueRead();
    return 0;
}


H2Connection::~H2Connection()
{
}


int H2Connection::onReadEx()
{
    int ret;
    clr_h2flag(H2_CONN_FLAG_WAIT_PROCESS | H2_CONN_FLAG_PENDING_STREAM);
    set_h2flag(H2_CONN_FLAG_IN_EVENT);
    ret = onReadEx2();
    if (isPauseWrite() && (m_h2flag & H2_CONN_FLAG_PENDING_STREAM))
        processPendingStreams();
    if ((m_h2flag & (H2_CONN_FLAG_WAIT_PROCESS | H2_CONN_FLAG_DROP))
                == H2_CONN_FLAG_WAIT_PROCESS)
        onWriteEx2();
    clr_h2flag(H2_CONN_FLAG_IN_EVENT);
    if (m_h2flag & H2_CONN_FLAG_DROP)
    {
        LS_DBG_H(log_s(),
                 "onReadEx() connection abort, GOAWAY");
        doGoAway(H2_ERROR_ENHANCE_YOUR_CALM);
    }
    //if (getBuf()->size() > 0)
    if (m_h2flag & H2_CONN_FLAG_WANT_FLUSH)
        flush();
    return ret;
}


int H2Connection::decodeHeaders(uint32_t id, unsigned char *pSrc, int length,
                                unsigned char iHeaderFlag)
{
#ifdef RUN_TEST
    m_testDecodedHeaderFlags = iHeaderFlag;
#endif
    H2Stream *pStream = (H2Stream *)findStream(id);
    bool isTrailer = pStream != NULL
                     || (m_h2flag & H2_CONN_FLAG_TRAILER_HEADERS);
    bool canReceiveTrailer = pStream && !pStream->isPeerShutdown()
                             && pStream->getState() != HIOS_RESET
                             && pStream->getState() != HIOS_DISCONNECTED;
    UnpackedHeaders *headers = new UnpackedHeaders();
    UpkdHdrBuilder builder(headers, false, NULL, 0, isTrailer);
    unsigned char *bufEnd = pSrc + length;
    int rc = decodeReqHdrData(getLogSession(), pSrc, bufEnd, &builder);
    if (rc != LSXPACK_OK)
    {
        LS_DBG_L(log_s(), "decodeData() failure, return %d", rc);
        if (rc < LSXPACK_OK)
        {
            doGoAway(H2_ERROR_COMPRESSION_ERROR);
            return LS_FAIL;
        }
        return resetStream(id, NULL, H2_ERROR_PROTOCOL_ERROR);
    }

    if (isTrailer)
    {
        if (!canReceiveTrailer)
            return resetStream(id, pStream, H2_ERROR_STREAM_CLOSED);
        if (!(iHeaderFlag & H2_FLAG_END_STREAM))
            return resetStream(id, pStream, H2_ERROR_PROTOCOL_ERROR);
        if (pStream->onPeerShutdown() == LS_FAIL)
            return resetStream(id, pStream, H2_ERROR_PROTOCOL_ERROR);
        if (pStream->isWantRead())
            pStream->onRead();
        return 0;
    }

    pStream = (H2Stream *)getNewStream(iHeaderFlag);
    if (!pStream)
    {
        /* HPACK state is connection-wide, so the header block above must be
         * decoded even when this stream cannot be admitted. */
        return resetStream(id, NULL, H2_ERROR_REFUSED_STREAM);
    }
    pStream->setReqHeaders(builder.retrieveHeaders());

    // if ( log4cxx::Level::isEnabled( log4cxx::Level::DBG_HIGH ) )
    // {
    //     LS_DBG_H(log_s(), "decodeHeaders():\r\n%.*s",
    //              headers->getBuf()->size() - 4,
    //              headers->getBuf()->begin() + 4);
    // }

    pStream->setFlag(HIO_FLAG_INIT_SESS, 1);
    if (pStream->getFlag(HIO_FLAG_PEER_SHUTDOWN))
    {
        add2PriorityQue(pStream);
        set_h2flag(H2_CONN_FLAG_PENDING_STREAM);
    }
    else
    {
        assignStreamHandler(pStream);
        if (pStream->isWantWrite() && (pStream->getWindowOut() > 0))
        {
            if (!pStream->next())
                m_priQue[pStream->getPriority()].append(pStream);
        }
        if (pStream->getState() != HIOS_CONNECTED)
            recycleStream(pStream);
    }
    return 0;
}


int H2Connection::decodeReqHdrData(LogSession *logSession,
            const unsigned char *pSrc, const unsigned char *bufEnd,
            UpkdHdrBuilder *builder)
{
    int rc;
    int headerError = LSXPACK_OK;
    lsxpack_err_code lsxpack_rc;
    lsxpack_header_t *hdr = NULL;
    size_t mini_space = 0;

    while (pSrc < bufEnd)
    {
        hdr = builder->prepareDecode(hdr, mini_space);
        if (!hdr)
            return LS_FAIL;
        rc = lshpack_dec_decode(&m_hpack_dec, &pSrc, bufEnd, hdr);
        if (rc < 0)
        {
            if (rc == LSHPACK_ERR_MORE_BUF)
            {
                mini_space = hdr->val_len;
                LS_DBG_L(logSession, "HPACK decoder need more buffer: %zd.",
                         mini_space);
                continue;
            }
            return LS_FAIL;
        }
        DUMP_LSXPACK(logSession, hdr, "HPACK decode");
        if (headerError == LSXPACK_OK)
        {
            lsxpack_rc = builder->process(hdr);
            if (lsxpack_rc != LSXPACK_OK)
            {
                headerError = lsxpack_rc;
                builder->discardDecodedHeader(hdr);
            }
        }
        else
            builder->discardDecodedHeader(hdr);
        hdr = NULL;
    }

    return headerError == LSXPACK_OK ? builder->end() : headerError;
}


H2StreamBase *H2Connection::getNewStream(uint8_t ubH2_Flags)
{
    H2Stream *pStream;
    ClientInfo *pClientInfo = getStream()->getClientInfo();
    LS_DBG_H(log_s()->getLogger(),
             "[%s-%u] getNewStream(), stream map size: %u, shutdown streams: "
             "%d, reset streams: %d, flag: %d",
             log_s()->getLogId(), m_uiLastStreamId, m_mapStream.size(),
             m_uiShutdownStreams, m_uiPeerResetStreams, (int)ubH2_Flags);

    if (getActiveStreamCount() >= m_iServerMaxStreams)
        return NULL;
    if (pClientInfo && pClientInfo->checkStreamLimit(1) == -1)
        return NULL;


    //pStream = new H2Stream();
    pStream = H2StreamPool::getH2Stream();
    ++m_uiStreams;
    pStream->set_key(m_uiLastStreamId);
    m_mapStream.insert(pStream);
    if (m_tmIdleBegin)
        m_tmIdleBegin = 0;
    enum stream_flag flag = (enum stream_flag)
            HIO_FLAG_FLOWCTRL | HIO_FLAG_SENDFILE | HIO_FLAG_WRITE_BUFFER;
    if (getStream()->getFlag(HIO_FLAG_ALTSVC_SENT))
        flag = flag | HIO_FLAG_ALTSVC_SENT;
    if (ubH2_Flags & H2_CTRL_FLAG_FIN)
        flag = flag | (enum stream_flag)(HIO_FLAG_PEER_SHUTDOWN | SS_FLAG_READ_EOS);
    pStream->setFlag(flag, 1);
    pStream->init(this, &m_priority);
    pStream->setConnInfo(getStream()->getConnInfo());
    pClientInfo = pStream->getClientInfo();
    assert(pClientInfo);
    if (pClientInfo)
        pClientInfo->incH2Streams();
    return pStream;
}


int H2Connection::h2cUpgrade(HioHandler *pSession, const char * pBuf, int size)
{
    if (pSession == NULL)
    {
        if (pBuf == NULL || size <= 0
            || m_bufInput.append(pBuf, size) == -1)
            return LS_FAIL;
        onInitConnected();
        return processInput();
    }
    else
    {
        onInitConnected();
        if (pBuf != NULL)
        {
            if (size <= 0 || m_bufInput.append(pBuf, size) == -1)
                return LS_FAIL;
            m_iCurrentFrameRemain = size;
            H2FrameHeader settings(size, H2_FRAME_SETTINGS, 0, 0);
            if (processSettingFrame(&settings, false) != LS_OK)
                return LS_FAIL;
            m_iCurrentFrameRemain = -H2_FRAME_HEADER_SIZE;
        }
        else if (size != 0)
            return LS_FAIL;

        H2Stream *pStream;
        //pStream = new H2Stream();
        pStream = H2StreamPool::getH2Stream();

        pStream->set_key(1); //Through upgrade h2c, it is 1.
        m_uiLastStreamId = 1;
        ++m_uiStreams;
        m_mapStream.insert(pStream);
        enum stream_flag flag = (enum stream_flag)
                (HIO_FLAG_FLOWCTRL | HIO_FLAG_WRITE_BUFFER
                 | HIO_FLAG_PEER_SHUTDOWN | SS_FLAG_READ_EOS);
        flag = flag | (enum stream_flag)(getStream()->getFlag()
                        & (HIO_FLAG_ALTSVC_SENT | HIO_FLAG_FROM_LOCAL));
        pStream->setFlag(flag, 1);
        pStream->init(this, NULL);
        pStream->setConnInfo(getStream()->getConnInfo());
        ClientInfo *pClientInfo = pStream->getClientInfo();
        assert(pClientInfo);
        if (pClientInfo)
            pClientInfo->incH2Streams();
        guaranteeOutput(s_h2sUpgradeResponse, sizeof(s_h2sUpgradeResponse) - 1);
        sendSettingsFrame();
        if (pBuf != NULL)
            sendFrame0Bytes(H2_FRAME_SETTINGS, H2_FLAG_ACK, 0);
        pStream->setFlag(HIO_FLAG_INIT_SESS, 0);
        pSession->attachStream(pStream);
        return pStream->onInitConnected();
    }
}


void H2Connection::recycleStream(H2StreamBase *stream)
{
    if (m_current == stream)
        m_current = NULL;

    discardStreamInput(stream);
    m_mapStream.erase(stream);
    stream->closeEx();
    untrackPeerResetStream(stream);
    m_priQue[stream->getPriority()].remove(stream);
    if (((H2Stream *)stream)->getHandler())
        ((H2Stream *)stream)->getHandler()->recycle();
    ClientInfo *pClientInfo = ((H2Stream *)stream)->getClientInfo();
    assert(pClientInfo);
    if (pClientInfo)
    {
        int32_t streams = pClientInfo->decH2Streams();
        assert(streams >= 0);
    }

    if (stream->getFlag(SS_FLAG_DROP))
    {
        LS_INFO(stream, "recycleStream(), stream marked drop connection");
        drop("drop connection requested by a stream.");
    }

    LS_DBG_H(stream, "recycleStream(), stream map size: %u "
             , m_mapStream.size());
    H2StreamPool::recycle( (H2Stream *)stream );
    //delete stream;
}


int H2Connection::flush()
{
    closePendingOut();
    BufferedOS::flush();
    if (!isEmpty())
    {
        getStream()->continueWrite();
        getStream()->setFlag(HIO_FLAG_PAUSE_WRITE, 1);
    }
    else
        clr_h2flag(H2_CONN_FLAG_WANT_FLUSH);
    return getStream()->flush();
}


int H2Connection::onCloseEx()
{
    if (getStream()->isReadyToRelease())
        return 0;
    LS_DBG_L(log_s(), "H2Connection::onCloseEx() ");
    if (getStream()->getFlag(SS_FLAG_DROP))
        set_h2flag(H2_CONN_FLAG_DROP);
    getStream()->tobeClosed();
    releaseAllStream();
    getStream()->handlerReadyToRelease();
    return 0;
};


int H2Connection::onTimerEx()
{
    int result = 0;
    if (m_h2flag & H2_CONN_FLAG_GOAWAY)
    {
        result = releaseAllStream();
        getStream()->handlerReadyToRelease();
    }
    else
    {
        result = timerRoutine();
        int idle = DateTime::s_curTime - getStream()->getActiveTime();
        if (!isEmpty() && idle > 20)
        {
            LS_DBG_L(log_s(), "write() timeout.");
            doGoAway(H2_ERROR_PROTOCOL_ERROR);
        }
        else if (idle > 10 && m_mapStream.size() == 0)
        {
            m_uiStreams = 0;
            m_uiRstStreams = 0;
        }
    }
    return result;
}


int H2Connection::doGoAway(H2ErrorCode status)
{
    if (m_h2flag & H2_CONN_FLAG_GOAWAY)
        return 0;
    set_h2flag(H2_CONN_FLAG_GOAWAY);
    LS_DBG_L(log_s(), "H2Connection::doGoAway(), status = %d ",
             status);
    releaseAllStream();
    sendGoAwayFrame(status);
    getStream()->handlerReadyToRelease();
    getStream()->tobeClosed();
    if ((m_h2flag & H2_CONN_FLAG_IN_EVENT) == 0)
        getStream()->continueWrite();
    return 0;
}


void H2Connection::disableHttp2ByIp()
{
    getStream()->getClientInfo()->setFlag(CIF_DISABLE_HTTP2);
}


#define H2_TMP_HDR_BUFF_SIZE 65536

int H2Connection::encodeRespHeaders(H2Stream* stream, HttpRespHeaders* hdrs,
                                    unsigned char* buf, int maxSize)
{
    int updateLen = appendHpackTableSizeUpdate(buf, buf + maxSize);
    if (updateLen == LS_FAIL)
        return LS_FAIL;
    unsigned char *pCur = buf + updateLen;
    unsigned char *pBufEnd = buf + maxSize;

    lsxpack_header_t *hdr;

    hdrs->prepareSendHpack();
    for(hdr = hdrs->begin(); hdr < hdrs->end(); ++hdr)
    {
        if (hdr->buf)
        {
            DUMP_LSXPACK(stream, hdr, "HPACK encode");
            unsigned char *pNext = lshpack_enc_encode(&m_hpack_enc, pCur,
                                                       pBufEnd, hdr);
            if (pNext == pCur)
                return LS_FAIL;
            pCur = pNext;
        }
    }

    return pCur - buf;
}


int H2Connection::sendRespHeaders(H2Stream *stream, HttpRespHeaders *hdrs,
                                  uint8_t flag)
{
    LS_DBG_H(stream, "sendRespHeaders()");

    unsigned char achHdrBuf[16 + H2_TMP_HDR_BUFF_SIZE];
    int rc = encodeRespHeaders(stream, hdrs, &achHdrBuf[16], H2_TMP_HDR_BUFF_SIZE);
    if (rc < 0)
    {
        // Encoding may already have changed connection-wide HPACK state.
        // Do not allow another response to reuse that state.
        drop("response HPACK encoding failed");
        return LS_FAIL;
    }
    rc = sendHeaderContFrame(stream->getStreamID(), flag, H2_FRAME_HEADERS,
                             (char *)&achHdrBuf[16], rc);
    if (rc == LS_FAIL)
    {
        /* Encoding already advanced connection-wide HPACK state.  A peer
         * cannot safely decode later responses if this block was not fully
         * queued. */
        drop("response HPACK output failed");
    }
    return rc;
}



int H2Connection::assignStreamHandler(H2StreamBase *s)
{
    H2Stream *stream = (H2Stream *)s;
    assert(stream->getHandler() == NULL);
    HioHandler *pHandler = HioHandlerFactory::getHandler(HIOS_PROTO_HTTP);
    if (!pHandler)
    {
        resetStream(0, stream, H2_ERROR_INTERNAL_ERROR);
        return LS_FAIL;
    }
    pHandler->attachStream(stream);
    return stream->onInitConnected();
}


int H2Connection::onWriteEx2()
{
    int buffered;

    LS_DBG_H(log_s(),
             "onWriteEx2() output buffer size=%d, Data Out Window: %d",
             getBuf()->size(), m_iCurDataOutWindow);
    if ((buffered = getBuf()->size()) > 0)
    {
        if (buffered >= 1369)
        {
            flush();
            if (!isEmpty())
                return 1;
        }
        else
            set_h2flag(H2_CONN_FLAG_WANT_FLUSH);
    }
    if (getStream()->isPauseWrite())
    {
        if (!getStream()->isWantWrite() && m_iCurDataOutWindow > 0)
            getStream()->continueWrite();
        return 1;
    }
    int wantWrite = processQueue();
    if (wantWrite && !getStream()->isWantWrite() && m_iCurDataOutWindow > 0)
        getStream()->continueWrite();

    return wantWrite;
}


int H2Connection::onWriteEx()
{
    set_h2flag(H2_CONN_FLAG_IN_EVENT);
    int wantWrite = onWriteEx2();
    clr_h2flag(H2_CONN_FLAG_IN_EVENT);

    if (m_h2flag & H2_CONN_FLAG_DROP)
    {
        LS_DBG_H(log_s(),
                 "onWriteEx() connection abort, GOAWAY");
        doGoAway(H2_ERROR_ENHANCE_YOUR_CALM);
    }

    if ((wantWrite == 0 || m_iCurDataOutWindow <= 0) && isEmpty())
    {
        getStream()->suspendWrite();
        if (m_h2flag & H2_CONN_FLAG_PAUSE_READ)
        {
            clr_h2flag(H2_CONN_FLAG_PAUSE_READ);
            getStream()->continueRead();
        }
    }
    return 0;
}



void H2Connection::recycle()
{
    LS_DBG_H(log_s(), "H2Connection::recycle()");
    if (m_mapStream.size() > 0)
    {
        releaseAllStream();
        getStream()->handlerReadyToRelease();
    }
    detachStream();
    delete this;
}


ssize_t H2Connection::directBuffer(const char *data, size_t size)
{
    return getStream()->bufferedWrite(data, size);
}


int H2Connection::appendSendfileOutput(int fd, off_t off, int size)
{
    int ret;
    int remain = size;
    if (getBuf()->size() == 0 && getStream()->isSendfileAvail())
    {
        ret = getStream()->sendfile(fd, off, size, 0);
        LS_DBG_H(log_s(), "stream->sendfile(%d, %lld, %d) return %d",
                fd, (long long)off, size, ret);
        if (ret >= size)
            return size;
        if (ret > 0)
        {
            off += ret;
            remain = size - ret;
        }
    }

    getBuf()->guarantee(remain);
    int avail = getBuf()->contiguous();
    if (avail > remain)
        avail = remain;
    ret = pread(fd, getBuf()->end(), avail, off);
    if (ret > 0)
    {
        getBuf()->used(ret);
        remain -= ret;
        if (remain > 0)
        {
            if (ret != avail)
                return -1;
            off += ret;
            ret = pread(fd, getBuf()->end(), remain, off);
            if (ret > 0)
            {
                getBuf()->used(ret);
                remain -= ret;
            }
        }
    }
    if (remain > 0)
    {
        return -1;
    }

    LS_DBG_H(log_s(), "[H2] buffer %d, total buffer size = %d", remain,
             getBuf()->size());
    if (getBuf()->size() >= 16384)
        BufferedOS::flush();
    return size;
}


int H2Connection::verifyStreamId(uint32_t id)
{
    if (id == 0)
    {
        LS_INFO(log_s(), "Protocol error, HEADER frame STREAM ID is 0");
        return LS_FAIL;
    }

    if ((id & 1) == 0)
    {
        LS_DBG_L(log_s(), "invalid HEADER frame id %d ",
                    id);
        return LS_FAIL;
    }

    if (id <= m_uiLastStreamId)
    {
        set_h2flag(H2_CONN_FLAG_TRAILER_HEADERS);
        return LS_OK;
    }
    clr_h2flag(H2_CONN_FLAG_TRAILER_HEADERS);
    m_uiLastStreamId = id;
    return LS_OK;
}
