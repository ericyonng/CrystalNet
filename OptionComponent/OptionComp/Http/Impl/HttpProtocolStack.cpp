/*!
 * MIT License
 *
 * Copyright (c) 2020 ericyonng<120453674@qq.com>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 *
 * Date: 2026-11-22
 * Author: Eric Yonng
 * Description: HTTP/1.1与TLS共享协议栈实现
*/

#include <pch.h>
#include <OptionComp/Http/Impl/HttpProtocolStack.h>
#include <OptionComp/Http/HttpRequest.h>
#include <OptionComp/Http/HttpResponse.h>
#include <kernel/comp/NetEngine/Poller/impl/Session/LibSession.h>
#include <kernel/comp/NetEngine/LibSocket.h>
#include <kernel/comp/LibStream.h>
#include <kernel/comp/LibTime.h>
#include <kernel/comp/KernelFinally.h>
#include <kernel/common/macro.h>
#include <kernel/comp/Log/log.h>
#include <openssl/err.h>

#include "HttpSessionStateComp.h"
#include "OptionComp/Http/Impl/SessionStateImpl.h"
#include "HttpParser.h"
#include "kernel/comp/NetEngine/Poller/impl/Tcp/IocpTcpPoller.h"
#include "kernel/comp/NetEngine/Poller/impl/Tcp/IocpTcpSession.h"
#include <OptionComp/Http/Impl/HttpGzip.h>

KERNEL_BEGIN

namespace
{
}

    HttpProtocolStack::HttpProtocolStack(Int32 mode)
    :_mode(mode)
    ,_tlsContext(NULL)
    ,_maxBodyBytes(HttpDefaultLimit::MAX_BODY_BYTES)
    ,_readHeaderTimeoutMs(static_cast<Int64>(HttpDefaultLimit::READ_HEADER_TIMEOUT_MS))
    ,_readBodyTimeoutMs(static_cast<Int64>(HttpDefaultLimit::READ_BODY_TIMEOUT_MS))
    ,_idleTimeoutMs(static_cast<Int64>(HttpDefaultLimit::IDLE_TIMEOUT_MS))
    ,_rawSendHandler(NULL)
    ,_tlsHandshakeHandler(NULL)
    ,_packetHandler(NULL)
    ,_closeHandler(NULL)
    ,_pollerMgr(NULL)
{
}

HttpProtocolStack::~HttpProtocolStack()
{
    CRYSTAL_RELEASE_SAFE(_rawSendHandler);
    CRYSTAL_RELEASE_SAFE(_tlsHandshakeHandler);
    CRYSTAL_RELEASE_SAFE(_packetHandler);
    CRYSTAL_RELEASE_SAFE(_closeHandler);
    if(_inboundBudget)
    {
        _inboundBudget->Release();
        _inboundBudget = NULL;
    }
}

void HttpProtocolStack::Release()
{
    CRYSTAL_DELETE(this);
}

Int32 HttpProtocolStack::InitSession(LibSession *session)
{
    // 接收连接的session不需要 session state
    if(session->IsLinker())
    {
        CLOG_INFO("linker session have no session state comp session:%s", session->ToString().c_str());
        return Status::Success;
    }
    
    const UInt64 maxBodyBytes = _maxBodyBytes.load(std::memory_order_acquire);
    HttpInboundSessionBudget *inboundAccount = NULL;
    if(_mode == HttpStackMode::Server)
    {
        inboundAccount = HttpInboundSessionBudget::Create(_inboundBudget
            , std::max<UInt64>(HttpDefaultLimit::MAX_BUFFERED_BODY_BYTES_PER_SESSION, maxBodyBytes));
        if(!inboundAccount)
            return Status::Error;
    }

    KERNEL_NS::SmartPtr<HttpSessionStateComp, KERNEL_NS::AutoDelMethods::Release> httpComp = HttpSessionStateComp::Create(_mode, session->GetProtocolStackType() == HttpProtocolStackType::HTTPS
        , session->GetId(), session->GetPollerId()
        , _tlsContext.load(std::memory_order_acquire), maxBodyBytes, inboundAccount);

    httpComp->GetStateImpl()->_session = session;
    httpComp->SetSession(session);
    httpComp->SetTcpPollerMgr(_pollerMgr ? _pollerMgr->GetComp<TcpPollerMgr>() : NULL);
    httpComp->SetReadTimeout(_readHeaderTimeoutMs.load(std::memory_order_acquire), _readBodyTimeoutMs.load(std::memory_order_acquire));
    httpComp->SetIdleTimeout(_idleTimeoutMs.load(std::memory_order_acquire));
    
    auto st = httpComp->Init();
    if (st != Status::Success)
    {
        CLOG_ERROR("HttpSessionStateComp init fail st:%d, session:%s", st, session->ToString().c_str());
        return st;
    }
    
    st = httpComp->Start();
    if (st != Status::Success)
    {
        CLOG_ERROR("HttpSessionStateComp start fail st:%d, session:%s", st, session->ToString().c_str());
        return st;
    }
    
    session->SetExtensionComp(httpComp.pop());
    
    return Status::Success;
}


Int32 HttpProtocolStack::Init()
{
    if (!_pollerMgr)
    {
        CLOG_ERROR("have no poller mgr");
        return Status::ParamError;
    }
    if((_mode == HttpStackMode::Server) && !_inboundBudget)
        _inboundBudget = HttpInboundBudget::Create();
    if((_mode == HttpStackMode::Server) && !_inboundBudget)
        return Status::Error;
    
    return Status::Success;
}

void HttpProtocolStack::SetTlsContext(HttpTlsContext *tlsContext)
{
    if(_tlsContext.load(std::memory_order_acquire) != tlsContext)
        _tlsContext.store(tlsContext, std::memory_order_release);
}

void HttpProtocolStack::SetMaxBodyBytes(UInt64 maxBodyBytes)
{
    _maxBodyBytes.store(maxBodyBytes ? maxBodyBytes : HttpDefaultLimit::MAX_BODY_BYTES, std::memory_order_release);
}

void HttpProtocolStack::SetReadTimeout(Int64 headerTimeoutMs, Int64 bodyTimeoutMs)
{
    _readHeaderTimeoutMs.store(headerTimeoutMs, std::memory_order_release);
    _readBodyTimeoutMs.store(bodyTimeoutMs, std::memory_order_release);
}

void HttpProtocolStack::SetIdleTimeout(Int64 idleTimeoutMs)
{
    _idleTimeoutMs.store(idleTimeoutMs, std::memory_order_release);
}

Int32 HttpProtocolStack::ParsingPacket(LibSession *session, LibStream<_Build::TL> &stream, UInt64 &handledBytes, UInt64 &packetCount, LibList<LibList<LibPacket *> *, _Build::TL> *&recvPacketsBatch)
{
    handledBytes = 0;
    const UInt64 bytes = static_cast<UInt64>(stream.GetReadableSize());
    if(bytes == 0)
        return Status::Success;

    auto state = session->GetExtensionComp()->CastTo<HttpSessionStateComp>()->GetStateImpl();
    if(!state)
        return Status::Http_TlsFail;
    if(state->_closeAfterFlushQueued)
    {
        stream.ShiftReadPos(bytes);
        handledBytes = bytes;
        session->ForbidRecv();
        return Status::Success;
    }

    const Byte8 *data = stream.GetReadBegin();
    if(!state->_useTls)
    {
        stream.ShiftReadPos(bytes);
        handledBytes = bytes;
        const Int32 err = _ConsumePlain(*state, data, bytes, session, packetCount, recvPacketsBatch);
        if(err != Status::Success)
        {
            state->_lastProtocolError = err;
            CLOG_ERROR_GLOBAL(HttpProtocolStack, "consume plain http fail err:%d, session:%llu", err, state->_sessionId);
            if((_mode == HttpStackMode::Server) && state->_closeAfterFlushQueued)
            {
                session->ForbidRecv();
                return Status::Success;
            }
        }
        return err;
    }

    if(BIO_write(state->_rbio, data, static_cast<Int32>(bytes)) != static_cast<Int32>(bytes))
    {
        CLOG_NET_WARN("BIO_write fail session :%s", session->ToString().c_str());

        return Status::Http_TlsFail;
    }
    
    stream.ShiftReadPos(bytes);
    handledBytes = bytes;

    Int32 err = _DriveHandshake(*state);
    if(err != Status::Success)
    {
        state->_lastProtocolError = err;
        return err;
    }
    if(!state->_handshaked)
        return Status::Success;

    KERNEL_NS::SmartPtr<LibStream<_Build::TL>, KERNEL_NS::AutoDelMethods::Release> buffer = LibStream<_Build::TL>::NewThreadLocal_LibStream();
    buffer->Init(16384);
    for(;;)
    {
        const Int32 readBytes = SSL_read(state->_ssl, buffer->GetWriteBegin(), static_cast<Int32>(buffer->GetWritableSize()));
        if(readBytes > 0)
        {
            buffer->ShiftWritePos(readBytes);
            auto len = buffer->GetReadableSize();
            err = _ConsumePlain(*state, reinterpret_cast<const Byte8 *>(buffer->GetReadBegin()), static_cast<UInt64>(len), session, packetCount, recvPacketsBatch);
            if(err != Status::Success)
            {
                state->_lastProtocolError = err;
                if((_mode == HttpStackMode::Server) && state->_closeAfterFlushQueued)
                {
                    session->ForbidRecv();
                    return Status::Success;
                }
                return err;
            }
            
            buffer->ShiftReadPos(len);
            buffer->Reset(); // 明文已全部消费, 回卷写位置以支持单次解析超过 16KB
            continue;
        }

        const Int32 sslErr = SSL_get_error(state->_ssl, readBytes);
        if(sslErr == SSL_ERROR_ZERO_RETURN)
        {
            state->_peerCloseNotifyReceived = true;

            // 同一批明文可能先于 close_notify 入队, 必须统一禁止复用
            for(auto *batch = recvPacketsBatch ? recvPacketsBatch->Begin() : NULL; batch; batch = batch->_next)
            {
                auto *packets = batch->_data;
                for(auto *node = packets ? packets->Begin() : NULL; node; node = node->_next)
                {
                    if(auto *message = node->_data->GetCoder<HttpMessage>())
                        message->SetKeepAlive(false);
                }
            }

            // close_notify 本身也是合法 EOF, 不依赖随后的 TCP FIN
            HttpMessage *eofMessage = NULL;
            const Int32 eofErr = state->_parser->FinishEof(eofMessage);
            if(eofMessage)
            {
                state->AdoptCompletedMessageBudget(eofMessage);
                bool bodyAllowed = !state->_parser->IsHeadResponse();
                if(bodyAllowed)
                {
                    if(auto *response = dynamic_cast<HttpResponse *>(eofMessage))
                    {
                        const Int32 status = response->GetStatusCode();
                        bodyAllowed = !(((status >= 100) && (status < 200)) || (status == HttpStatusCode::NoContent)
                            || (status == HttpStatusCode::NotModified));
                    }
                }
                const Int32 processErr = PostProcessMessage(eofMessage, bodyAllowed);
                if(processErr != Status::Success)
                {
                    state->_lastProtocolError = processErr;
                    eofMessage->Release();
                    return processErr;
                }
                eofMessage->SetKeepAlive(false);
                _PushMessage(*state, eofMessage, session, packetCount, recvPacketsBatch);
            }
            if(eofErr != Status::Success)
            {
                state->_lastProtocolError = eofErr;
                return eofErr;
            }

            session->ForbidRecv();
            if((_mode == HttpStackMode::Client) && _pollerMgr)
            {
                if(auto *tcpPollerMgr = _pollerMgr->GetComp<TcpPollerMgr>())
                    tcpPollerMgr->PostCloseSession(state->_pollerId, 0, session->GetBridge(), state->_sessionId, 0, true, false);
            }
            break;
        }
        if((sslErr == SSL_ERROR_WANT_READ) || (sslErr == SSL_ERROR_WANT_WRITE))
            break;
        state->_lastProtocolError = Status::Http_TlsFail;
        return Status::Http_TlsFail;
    }
    if(state->_tlsWriteNeedRead)
    {
        state->_tlsWriteNeedRead = false;
        UInt64 pumpedBytes = 0;
        const Int32 writeErr = _WriteApplicationData(*state, NULL, 0, NULL, pumpedBytes);
        if(writeErr != Status::Success)
            return writeErr;
    }
    return _FlushWbio(*state, NULL);
}

Int32 HttpProtocolStack::PacketsToBin(LibSession *session, LibPacket *packet, LibStream<_Build::TL> *stream, UInt64 &handledBytes)
{
    handledBytes = 0;
    if(!session || !packet || !stream)
        return Status::ParamError;
    auto *raw = packet->GetCoder<HttpRawCoder>();
    if(packet->GetOpcode() == HttpOpcode::RawData)
    {
        if(!raw)
            return Status::ParamError;
        const LibString &data = raw->GetData();
        if(!data.empty() && !stream->Write(data.data(), static_cast<Int64>(data.size())))
            return Status::Error;
        handledBytes = data.size();
        return Status::Success;
    }

    auto *state = session->GetExtensionComp()->CastTo<HttpSessionStateComp>()->GetStateImpl();
    if(!state)
        return Status::Http_TlsFail;

    const Int32 opcode = packet->GetOpcode();
    if((opcode == HttpOpcode::TlsCloseNotify) || (opcode == HttpOpcode::CloseAfterFlush))
    {
        state->_tlsCloseNotifyPending = true;
        state->_tlsCloseAfterFlushPending = state->_tlsCloseAfterFlushPending
            || (opcode == HttpOpcode::CloseAfterFlush);
        return _DriveTlsClose(*state, stream);
    }

    if(state->_closeNotifySent || state->_tlsCloseNotifyPending)
        return Status::Http_TlsFail;

    const Int64 originalWritePos = stream->GetWriteBytes();
    auto writeData = [this, state, stream, &handledBytes](const Byte8 *data, UInt64 len) -> Int32
    {
        UInt64 written = 0;
        const Int32 err = _WriteApplicationData(*state, data, len, stream, written);
        handledBytes += written;
        return err;
    };

    Int32 err = Status::Success;
    if(opcode == HttpOpcode::HttpLayerData)
    {
        if(!raw)
            return Status::ParamError;
        const LibString &data = raw->GetData();
        err = writeData(reinterpret_cast<const Byte8 *>(data.data()), data.size());
    }
    else
    {
        auto *message = packet->GetCoder<HttpMessage>();
        if(!message)
            return Status::ParamError;
        if(_mode == HttpStackMode::Client)
        {
            auto *request = KERNEL_NS::KernelCastTo<HttpRequest>(message);
            if(request)
                state->_parser->SetHeadResponse(request->GetMethod() == HttpMethodType::Head);
        }

        auto *response = (_mode == HttpStackMode::Server) ? dynamic_cast<HttpResponse *>(message) : NULL;
        if(!response)
        {
            const LibString data = message->Serialize();
            err = writeData(reinterpret_cast<const Byte8 *>(data.data()), data.size());
        }
        else
        {
            if(!response->IsChunked() && (response->GetVersion() == "HTTP/1.1"))
            {
                const auto transferEncodings = response->GetHeaderAll("transfer-encoding");
                for(const auto &value : transferEncodings)
                {
                    if(value.tolower() == "chunked")
                    {
                        response->SetChunked(true);
                        break;
                    }
                }
            }
            response->ApplyAutoGzip();
            const LibString head = response->SerializeHead();
            err = writeData(reinterpret_cast<const Byte8 *>(head.data()), head.size());
            const Int32 status = response->GetStatusCode();
            const bool statusAllowsBody = !(((status >= 100) && (status < 200))
                || (status == HttpStatusCode::NoContent) || (status == HttpStatusCode::NotModified));
            const LibString &body = response->GetBody();
            if((err == Status::Success) && statusAllowsBody && !response->IsSuppressBody())
            {
                if(response->IsChunked() && (response->GetVersion() == "HTTP/1.1"))
                {
                    if(!body.empty())
                    {
                        LibString chunkHead;
                        chunkHead.AppendFormat("%llx\r\n", static_cast<UInt64>(body.size()));
                        err = writeData(reinterpret_cast<const Byte8 *>(chunkHead.data()), chunkHead.size());
                        if(err == Status::Success)
                            err = writeData(reinterpret_cast<const Byte8 *>(body.data()), body.size());
                        if(err == Status::Success)
                            err = writeData(reinterpret_cast<const Byte8 *>("\r\n"), 2);
                    }
                    if(err == Status::Success)
                        err = writeData(reinterpret_cast<const Byte8 *>("0\r\n\r\n"), 5);
                }
                else if(!body.empty())
                {
                    err = writeData(reinterpret_cast<const Byte8 *>(body.data()), body.size());
                }
            }
        }
    }

    if(err != Status::Success)
    {
        if(stream->GetWriteBytes() != originalWritePos)
            stream->SetWritePos(originalWritePos);
        handledBytes = 0;
    }
    return err;
}

ICoderFactory *HttpProtocolStack::GetCoderFactory(Int32 opcode)
{
    (void)opcode;
    return NULL;
}

void HttpProtocolStack::RegisterCoderFactory(Int32 opcode, ICoderFactory *factory)
{
    (void)opcode;
    if(factory)
        factory->Release();
}

Int32 HttpProtocolStack::StartTlsClient(UInt64 pollerId, UInt64 sessionId, const LibString &host)
{
    auto poller = _pollerMgr->GetComp<TcpPollerMgr>()->GetPoller(pollerId);
    if (UNLIKELY(!poller))
    {
        // 交给调用方按错误返回处理(StartTlsClient 返回失败, 请求直接结束)
        CLOG_NET_WARN("have no poller, poller id:%llu, sessionId:%llu, host:%s", pollerId, sessionId, host.c_str());
        return Status::Http_TlsFail;
    }
    
    auto mode = _mode;
    _pendingIoTasks.fetch_add(1, std::memory_order_acq_rel);
    poller->GetPoller()->Push([this, mode, poller, pollerId, sessionId, host]()
    {
        KERNEL_NS::FinalAction taskGuard([this]()
        {
            _pendingIoTasks.fetch_sub(1, std::memory_order_acq_rel);
        });

        // AsyncConnect 成功返回后 session 必然已建立, 这里只处理"正在关闭"的极端情况
        auto session = poller->GetSession(sessionId);
        if (UNLIKELY(!session))
        {
            CLOG_NET_WARN("have no session, poller id:%llu, sessionId:%llu, host:%s", pollerId, sessionId, host.c_str());
            return ;
        }
        auto *state = session->GetExtensionComp()->CastTo<HttpSessionStateComp>()->GetStateImpl();
        if(!state || (mode != HttpStackMode::Client))
        {
            CLOG_NET_WARN("session state not found, poller id:%llu, sessionId:%llu, host:%s, session:%s", pollerId, sessionId, host.c_str(), session->ToString().c_str());
            _NotifyHandshake(sessionId, Status::Http_TlsFail);
            return;
        }

        if(!state->_tlsContext || !state->_ssl)
        {
            CLOG_NET_WARN("tls context or ssl is null, poller id:%llu, sessionId:%llu, host:%s, session:%s", pollerId, sessionId, host.c_str(), session->ToString().c_str());
            _NotifyHandshake(*state, Status::Http_TlsFail);
            return;
        }
            
        Int32 err = state->_tlsContext->ConfigureClient(state->_ssl, host);
        if(err != Status::Success)
        {
            CLOG_NET_WARN("ConfigureClient fail err:%d,  poller id:%llu, sessionId:%llu, host:%s, session:%s", err, pollerId, sessionId, host.c_str(), session->ToString().c_str());
            _NotifyHandshake(*state, err);
            return;
        }
        state->_handshakeStarted = true;
        _DriveHandshake(*state);
    });
    return Status::Success;
}

void HttpProtocolStack::SetRawSendHandler(RawSendHandler *handler)
{
    CRYSTAL_RELEASE_SAFE(_rawSendHandler);
    _rawSendHandler = handler;
}

void HttpProtocolStack::SetTlsHandshakeHandler(TlsHandshakeHandler *handler)
{
    CRYSTAL_RELEASE_SAFE(_tlsHandshakeHandler);
    _tlsHandshakeHandler = handler;
}

void HttpProtocolStack::SetPacketHandler(PacketHandler *handler)
{
    CRYSTAL_RELEASE_SAFE(_packetHandler);
    _packetHandler = handler;
}

void HttpProtocolStack::SetCloseHandler(CloseHandler *handler)
{
    CRYSTAL_RELEASE_SAFE(_closeHandler);
    _closeHandler = handler;
}

void HttpProtocolStack::SetPollerMgr(IPollerMgr *pollerMgr)
{
    _pollerMgr = pollerMgr;
}

Int32 HttpProtocolStack::_DriveHandshake(SessionStateImpl &state)
{
    if(!state._useTls || state._handshaked)
        return Status::Success;
    if(!state._ssl)
        return Status::Http_TlsFail;
    state._handshakeStarted = true;
    const Int32 ret = _mode == HttpStackMode::Client ? SSL_connect(state._ssl) : SSL_accept(state._ssl);
    if(ret == 1)
    {
        state._handshaked = true;
        HttpTlsContext::SetLastNegotiatedVersionForTest(SSL_version(state._ssl));
        if(_FlushWbio(state, NULL) != Status::Success)
        {
            _NotifyHandshake(state, Status::Http_TlsFail);
            return Status::Http_TlsFail;
        }
        _NotifyHandshake(state, Status::Success);
        return Status::Success;
    }

    const Int32 sslErr = SSL_get_error(state._ssl, ret);
    if(_FlushWbio(state, NULL) != Status::Success)
    {
        _NotifyHandshake(state, Status::Http_TlsFail);
        return Status::Http_TlsFail;
    }
    if((sslErr == SSL_ERROR_WANT_READ) || (sslErr == SSL_ERROR_WANT_WRITE))
        return Status::Success;

    CLOG_NET_WARN("connect or accept error, err:%d, session id:%llu", sslErr, state._sessionId);
    _NotifyHandshake(state, Status::Http_TlsFail);
    return Status::Http_TlsFail;
}

void HttpProtocolStack::SetJsonPreParse(bool enabled, UInt64 maxJsonBytes)
{
    _jsonPreParse.store(enabled, std::memory_order_release);
    _jsonPreParseMaxBytes.store(maxJsonBytes, std::memory_order_release);
}

bool HttpProtocolStack::_ShouldPreParse(HttpMessage *message) const
{
    if(!message)
        return false;

    // 仅 JSON body 受开关/阈值约束; 表单/query/multipart 仍照常预解析
    bool jsonLike = false;
    if(auto *contentType = message->GetHeader("content-type"))
    {
        jsonLike = (contentType->tolower().find("json") != LibString::npos);
    }
    else
    {
        const LibString &body = message->GetBody();
        for(UInt64 idx = 0; idx < body.size(); ++idx)
        {
            const char ch = body[idx];
            if((ch == ' ') || (ch == '\t') || (ch == '\r') || (ch == '\n'))
                continue;
            jsonLike = (ch == '{') || (ch == '[');
            break;
        }
    }

    if(!jsonLike)
        return true;

    if(!_jsonPreParse.load(std::memory_order_acquire))
        return false;

    return message->GetBody().size() <= _jsonPreParseMaxBytes.load(std::memory_order_acquire);
}

Int32 HttpProtocolStack::PostProcessMessage(HttpMessage *message, bool bodyAllowed)
{
    if(!message)
        return Status::ParamError;

    const auto contentEncodings = message->GetHeaderAll("content-encoding");
    if(bodyAllowed && !contentEncodings.empty())
    {
        // 仅支持明确的单层 gzip; 多值/多编码不支持时拒绝, 不得静默交付错误 body
        if((contentEncodings.size() != 1) || (contentEncodings[0].tolower() != "gzip"))
            return Status::Http_UnsupportedBody;

        LibString inflated;
        const auto gzipResult = HttpGzip::Decompress(message->GetBody(), inflated
            , _maxBodyBytes.load(std::memory_order_acquire));
        if(gzipResult != HttpGzip::Ok)
            return (gzipResult == HttpGzip::TooLarge) ? Status::Http_BodyTooLarge : Status::Http_BadMessage;

        message->SetBody(std::move(inflated));
        message->RemoveHeader("content-encoding");
        message->RemoveHeader("content-length");
    }

    if(!_ShouldPreParse(message))
        return Status::Success;

    if(_mode == HttpStackMode::Server)
    {
        if(auto *request = dynamic_cast<HttpRequest *>(message))
            (void)request->GetParams();
    }
    else
    {
        if(auto *response = dynamic_cast<HttpResponse *>(message))
            (void)response->GetParams();
    }
    return Status::Success;
}

Int32 HttpProtocolStack::_ConsumePlain(SessionStateImpl &state, const Byte8 *data, UInt64 len, LibSession *session, UInt64 &packetCount, LibList<LibList<LibPacket *> *, _Build::TL> *&recvPacketsBatch)
{
    if((_mode == HttpStackMode::Server) && !state.ReserveInbound(len))
    {
        _SendErrorResponse(state, Status::Http_BodyTooLarge);
        state.ReleasePendingInbound();
        return Status::Http_BodyTooLarge;
    }

    Int32 err = state._parser->Append(data, len);
    if(err != Status::Success)
    {
        state.RollbackInbound(len);
        state.ReleasePendingInbound();
        _SendErrorResponse(state, err);
        return err;
    }

    for(;;)
    {
        HttpMessage *message = NULL;
        err = state._parser->ParseNext(message);
        if(err != Status::Success)
        {
            state.ReleasePendingInbound();
            _SendErrorResponse(state, err);
            return err;
        }
        if(!message)
            break;
        state.AdoptCompletedMessageBudget(message);
        // 完整消息统一后处理(gzip 解压/参数预解析)
        bool bodyAllowed = true;
        if((_mode == HttpStackMode::Client) && !state._parser->IsHeadResponse())
        {
            const auto *response = dynamic_cast<HttpResponse *>(message);
            const Int32 status = response ? response->GetStatusCode() : 0;
            bodyAllowed = !(((status >= 100) && (status < 200)) || (status == HttpStatusCode::NoContent)
                || (status == HttpStatusCode::NotModified));
        }
        else if(_mode == HttpStackMode::Client)
        {
            bodyAllowed = false;
        }

        const UInt64 compressedBodyBytes = message->GetBody().size();
        err = PostProcessMessage(message, bodyAllowed);
        if(err != Status::Success)
        {
            state.ReleasePendingInbound();
            if(_mode == HttpStackMode::Server)
                _SendErrorResponse(state, err);
            message->Release();
            return err;
        }
        if(_mode == HttpStackMode::Server)
        {
            auto *request = dynamic_cast<HttpRequest *>(message);
            const UInt64 inflatedBytes = request ? request->GetBody().size() : 0;
            const UInt64 additionalBytes = (inflatedBytes > compressedBodyBytes) ? (inflatedBytes - compressedBodyBytes) : 0;
            if(request && !request->AddInboundBudgetBytes(additionalBytes))
            {
                state.ReleasePendingInbound();
                _SendErrorResponse(state, Status::Http_BodyTooLarge);
                message->Release();
                return Status::Http_BodyTooLarge;
            }
        }
        if(state._peerCloseNotifyReceived)
            message->SetKeepAlive(false);

        _PushMessage(state, message, session, packetCount, recvPacketsBatch);
    }

    // 读超时: 报文还没收全就继续计时, 收全后停止(不打断业务处理);
    // header 阶段给较短的空闲时间, body 阶段放宽(大文件慢速上传反复重新计时)
    if(state._readTimer)
    {
        if(state._parser->HasPendingData())
        {
            const Int64 timeoutMs = state._parser->IsReceivingHeader() ? state._readHeaderTimeoutMs : state._readBodyTimeoutMs;
            if(timeoutMs > 0)
            {
                // 续期节流: 同档位下最多每 timeoutMs/4(且 >=10ms) 重排一次, 避免每包都 Cancel+Schedule
                const Int64 now = LibTime::NowMilliTimestamp();
                const Int64 minInterval = std::max<Int64>(10, timeoutMs / 4);
                if((timeoutMs != state._lastReadTimerTimeoutMs)
                    || (state._lastReadTimerArmMs == 0)
                    || ((now - state._lastReadTimerArmMs) >= minInterval))
                {
                    state._readTimer->Cancel();
                    state._readTimer->Schedule(TimeSlice::FromMilliSeconds(timeoutMs));
                    state._lastReadTimerArmMs = now;
                    state._lastReadTimerTimeoutMs = timeoutMs;
                }
            }
            else
            {
                // 当前阶段明确关闭超时, 取消上一阶段遗留的定时器
                state._readTimer->Cancel();
                state._lastReadTimerArmMs = 0;
                state._lastReadTimerTimeoutMs = -1;
            }
        }
        else
        {
            state._readTimer->Cancel();
            state._lastReadTimerArmMs = 0;
            state._lastReadTimerTimeoutMs = -1;
        }
    }

    // 只通知 owner 等待 100, 由 owner 按请求序号排在前序最终响应之后发送
    UInt64 expectSequence = 0;
    if((_mode == HttpStackMode::Server) && state._parser->ConsumeExpect100Continue(&expectSequence))
    {
        auto *expectPacket = LibPacket::New_LibPacket();
        expectPacket->SetSessionId(state._sessionId);
        expectPacket->SetOpcode(HttpOpcode::ExpectContinue);
        expectPacket->SetPacketId(static_cast<Int64>(expectSequence));
        if(_packetHandler)
            _packetHandler->Invoke(expectPacket);
        else
            expectPacket->Release();
    }
    return Status::Success;
}

Int32 HttpProtocolStack::_DriveTlsClose(SessionStateImpl &state, LibStream<_Build::TL> *stream)
{
    if(!state._tlsCloseNotifyPending)
        return Status::Success;
    if(state._useTls && (!state._pendingTlsPlain.empty() || state._tlsWriteNeedRead))
        return Status::Success;

    Int32 err = Status::Success;
    if(state._useTls && state._handshaked && !state._tlsShutdownCalled)
    {
        state._tlsShutdownCalled = true;
        const Int32 ret = SSL_shutdown(state._ssl);
        if(ret < 0)
        {
            const Int32 sslErr = SSL_get_error(state._ssl, ret);
            if((sslErr != SSL_ERROR_WANT_READ) && (sslErr != SSL_ERROR_WANT_WRITE))
                err = Status::Http_TlsFail;
        }
        if(err == Status::Success)
            err = _FlushWbio(state, stream);
    }
    if(err != Status::Success)
        return err;

    state._closeNotifySent = true;
    state._tlsCloseNotifyPending = false;
    if(state._tlsCloseAfterFlushPending)
    {
        state._tlsCloseAfterFlushPending = false;
        if(auto *tcpPollerMgr = _pollerMgr ? _pollerMgr->GetComp<TcpPollerMgr>() : NULL)
        {
            tcpPollerMgr->PostCloseSession(state._pollerId, 0, state._session ? state._session->GetBridge() : NULL
                , state._sessionId, 0, true, false);
        }
    }
    return Status::Success;
}

Int32 HttpProtocolStack::_WriteApplicationData(SessionStateImpl &state, const Byte8 *data, UInt64 len, LibStream<_Build::TL> *stream, UInt64 &handledBytes)
{
    handledBytes = 0;
    if(!state._useTls)
    {
        if(len && !stream->Write(data, static_cast<Int64>(len)))
            return Status::Error;
        handledBytes = len;
        return Status::Success;
    }
    if(!state._handshaked)
        return Status::Http_TlsFail;

    UInt64 appended = 0;
    while(appended < len)
    {
        const UInt64 partBytes = std::min<UInt64>(len - appended, 16 * 1024);
        LibString part;
        part.AppendData(data + appended, static_cast<Int64>(partBytes));
        state._pendingTlsPlain.push_back(std::move(part));
        appended += partBytes;
    }
    if(state._session && !state._pendingTlsPlain.empty())
    if(state._tlsWriteNeedRead)
    {
        handledBytes = len;
        return Status::Success;
    }

    Int32 wantWriteRetries = 0;
    bool writeFailed = false;
    while(!state._pendingTlsPlain.empty())
    {
        auto &current = state._pendingTlsPlain.front();
        if(state._tlsPlainOffset >= current.size())
        {
            state._pendingTlsPlain.pop_front();
            state._tlsPlainOffset = 0;
            state._tlsRetryBytes = 0;
            continue;
        }

        const UInt64 left = current.size() - state._tlsPlainOffset;
        const Int32 requestBytes = static_cast<Int32>(state._tlsRetryBytes ? state._tlsRetryBytes : std::min<UInt64>(left, 16 * 1024));
        const Int32 ret = SSL_write(state._ssl, current.data() + state._tlsPlainOffset, requestBytes);
        if(ret > 0)
        {
            state._tlsPlainOffset += static_cast<UInt64>(ret);
            state._tlsRetryBytes = 0;
            wantWriteRetries = 0;
            if(_FlushWbio(state, stream) != Status::Success)
            {
                writeFailed = true;
                break;
            }
            continue;
        }

        state._tlsRetryBytes = requestBytes;
        const Int32 sslErr = SSL_get_error(state._ssl, ret);
        if(sslErr == SSL_ERROR_WANT_WRITE)
        {
            if((_FlushWbio(state, stream) == Status::Success) && (++wantWriteRetries < 8))
                continue;
        }
        else if(sslErr == SSL_ERROR_WANT_READ)
        {
            if(_FlushWbio(state, stream) == Status::Success)
            {
                state._tlsWriteNeedRead = true;
                handledBytes = len;
                return Status::Success;
            }
            writeFailed = true;
        }
        break;
    }

    if(!writeFailed && state._pendingTlsPlain.empty())
    {
        state._tlsPlainOffset = 0;
        state._tlsRetryBytes = 0;
        state._tlsWriteNeedRead = false;
        const Int32 closeErr = _DriveTlsClose(state, stream);
        if(closeErr == Status::Success)
        {
            handledBytes = len;
            return Status::Success;
        }
    }

    state._pendingTlsPlain.clear();
    state._tlsPlainOffset = 0;
    state._tlsRetryBytes = 0;
    state._tlsWriteNeedRead = false;
    if(state._wbio)
        BIO_reset(state._wbio);
    return Status::Http_TlsFail;
}

void HttpProtocolStack::_PushMessage(SessionStateImpl &state, HttpMessage *message, LibSession *session, UInt64 &packetCount, LibList<LibList<LibPacket *> *, _Build::TL> *&recvPacketsBatch)
{
    if(!recvPacketsBatch)
    {
        if(message)
            message->Release();
        return;
    }
    auto *parsedPacket = recvPacketsBatch->End() ? recvPacketsBatch->End()->_data : NULL;
    if(!parsedPacket)
    {
        parsedPacket = LibList<LibPacket *>::New_LibList();
        recvPacketsBatch->PushBack(parsedPacket);
    }
    auto *packet = LibPacket::New_LibPacket();
    packet->SetSessionId(state._sessionId);
    packet->SetOpcode(HttpOpcode::Message);
    packet->SetCoder(message);
    if(session && session->GetSock() && session->GetSock()->GetAddr())
    {
        auto addr = session->GetSock()->GetAddr();
        packet->SetLocalAddr(addr->GetLocalBriefAddr());
        packet->SetRemoteAddr(addr->GetRemoteBriefAddr());
    }
    parsedPacket->PushBack(packet);
    ++packetCount;
}

Int32 HttpProtocolStack::_FlushWbio(SessionStateImpl &state, LibStream<_Build::TL> *stream)
{
    if(!state._wbio)
        return Status::Success;
    
    SmartPtr<LibStream<_Build::TL>, AutoDelMethods::Release> buffer = LibStream<_Build::TL>::NewThreadLocal_LibStream();
    buffer->Init(16384);
    for(;;)
    {
        const Int32 bytes = BIO_read(state._wbio, buffer->GetWriteBegin(), static_cast<Int32>(buffer->GetWritableSize()));
        if(bytes <= 0)
            break;
        
        buffer->ShiftWritePos(static_cast<Int64>(bytes));
        auto len = buffer->GetReadableSize();
        Int32 err = Status::Success;
        if(stream)
        {
            if(!stream->Write(buffer->GetReadBegin(), len))
                err = Status::Error;
        }
        else
        {
            err = _SendRaw(state, reinterpret_cast<const Byte8 *>(buffer->GetReadBegin()), static_cast<UInt64>(len), HttpOpcode::RawData);
        }
        if(err != Status::Success)
            return err;
        
        buffer->ShiftReadPos(len);
        buffer->Reset(); // 已写出/投递的数据立即消费, 避免 16KB 后停止排空 WBIO
    }
    return Status::Success;
}

Int32 HttpProtocolStack::_SendRaw(SessionStateImpl &state, const Byte8 *data, UInt64 len, Int32 opcode)
{
    auto *packet = LibPacket::New_LibPacket();
    packet->SetSessionId(state._sessionId);
    packet->SetOpcode(opcode);
    packet->SetCoder(HttpRawCoder::Create(data, len));
    if(_rawSendHandler)
        return _rawSendHandler->Invoke(state._pollerId, state._sessionId, packet);
    packet->Release();
    return Status::Error;
}

void HttpProtocolStack::_SendErrorResponse(SessionStateImpl &state, Int32 errCode)
{
    if((_mode != HttpStackMode::Server) || state._errorResponseQueued)
        return;
    if(state._useTls && !state._handshaked)
        return;

    const LibString version = state._parser->GetCurrentVersion();
    LibString data;
    if(errCode == Status::Http_BodyTooLarge)
        data.AppendFormat("%s 413 Payload Too Large\r\nContent-Length: 0\r\nConnection: close\r\n\r\n", version.c_str());
    else if(errCode == Status::Http_HeaderTooLarge)
        data.AppendFormat("%s 431 Request Header Fields Too Large\r\nContent-Length: 0\r\nConnection: close\r\n\r\n", version.c_str());
    else
        data.AppendFormat("%s 400 Bad Request\r\nContent-Length: 0\r\nConnection: close\r\n\r\n", version.c_str());

    auto forceClose = [&]()
    {
        if(auto *tcpPollerMgr = _pollerMgr ? _pollerMgr->GetComp<TcpPollerMgr>() : NULL)
            tcpPollerMgr->PostCloseSession(state._pollerId, 0, state._session ? state._session->GetBridge() : NULL
                , state._sessionId, 0, true, true);
    };
    if(_SendRaw(state, data.data(), data.size(), HttpOpcode::HttpLayerData) != Status::Success)
    {
        forceClose();
        return;
    }
    state._errorResponseQueued = true;
    state._closeAfterFlushQueued = true;

    auto *closePacket = LibPacket::New_LibPacket();
    closePacket->SetSessionId(state._sessionId);
    closePacket->SetOpcode(HttpOpcode::CloseAfterFlush);
    Int32 closeErr = Status::Error;
    if(_rawSendHandler)
        closeErr = _rawSendHandler->Invoke(state._pollerId, state._sessionId, closePacket);
    else
        closePacket->Release();
    if(closeErr != Status::Success)
        forceClose();
}

void HttpProtocolStack::_NotifyHandshake(SessionStateImpl &state, Int32 errCode)
{
    if(state._handshakeNotified)
        return;
    
    state._handshakeNotified = true;
    if(_tlsHandshakeHandler)
        _tlsHandshakeHandler->Invoke(state._sessionId, errCode);
}

// session state 还没建立时只能按 session id 通知, 避免等待方一直等到超时
void HttpProtocolStack::_NotifyHandshake(UInt64 sessionId, Int32 errCode)
{
    if(_tlsHandshakeHandler)
        _tlsHandshakeHandler->Invoke(sessionId, errCode);
}

KERNEL_END
