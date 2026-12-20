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
#include <kernel/comp/Poller/Poller.h>
#include <kernel/comp/Delegate/LibDelegate.h>
#include <kernel/comp/Log/log.h>
#include <openssl/err.h>

#include "HttpSessionStateComp.h"
#include "OptionComp/Http/Impl/SessionStateImpl.h"
#include "HttpParser.h"
#include "kernel/comp/NetEngine/Poller/impl/Tcp/IocpTcpPoller.h"
#include "kernel/comp/NetEngine/Poller/impl/Tcp/IocpTcpSession.h"
#include <kernel/comp/NetEngine/Poller/impl/Tcp/EpollTcpPoller.h>
#include <kernel/comp/NetEngine/Poller/impl/Tcp/EpollTcpSession.h>
#include <OptionComp/Http/Impl/HttpGzip.h>

#include "kernel/comp/NetEngine/Poller/impl/Tcp/TcpPollerMgr.h"
#include "kernel/comp/NetEngine/Poller/interface/IPollerMgr.h"

KERNEL_BEGIN
    namespace
{
#ifdef ENABLE_TEST_SERVICE
    // 仅测试使用的一次性 I/O 拒绝标记; 只影响下一条没有在途响应的客户端请求
    std::atomic_bool g_httpRejectNextClientRequestBeforeWrite{false};
#endif
}

    HttpProtocolStack::HttpProtocolStack(Int32 mode)
    :_mode(mode)
    ,_tlsContext(NULL)
    ,_maxBodyBytes(HttpDefaultLimit::MAX_BODY_BYTES)
    ,_sessionLifetimeMs(static_cast<Int64>(HttpDefaultLimit::SESSION_LIFETIME_MS))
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
    HttpProtocolStack::DeleteThreadLocal_HttpProtocolStack(this);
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
    httpComp->SetSessionLifetime(_sessionLifetimeMs.load(std::memory_order_acquire));
    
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

void HttpProtocolStack::SetSessionLifetime(Int64 lifetimeMs)
{
    _sessionLifetimeMs.store(lifetimeMs, std::memory_order_release);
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

    // Keep-Alive 空闲期即使只到达半条 TLS 记录, 也不能允许新请求抢先写出;
    // 在 SSL_read 产生明文前拦截, 避免剩余密文在下一请求发出后补全旧响应;
    // 此处不提前区分 TLS 控制记录与应用记录, 宁可停止复用也不能让潜在旧响应进入下一请求
    if((_mode == HttpStackMode::Client) && state->_clientResponseCompleted)
    {
        if(state->_clientReuseForbidden)
        {
            session->ForbidRecv();
            return Status::Success;
        }
        if(!state->_clientRequestInFlight)
        {
            _ForbidClientReuse(*state, session, packetCount, recvPacketsBatch);
            return Status::Success;
        }
    }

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

            // 同一批密文中若还留有下一条 TLS 记录的前缀, 即使尚无新明文也不能回池;
            // 否则新请求发出后, 剩余密文会把旧响应补全并误交给新 pending
            if((_mode == HttpStackMode::Client) && state->_clientResponseCompleted && !state->_clientRequestInFlight)
            {
                if(state->_clientReuseForbidden)
                {
                    session->ForbidRecv();
                    break;
                }
                if(BIO_ctrl_pending(state->_rbio) > 0)
                {
                    _ForbidClientReuse(*state, session, packetCount, recvPacketsBatch);
                    break;
                }
            }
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
    if(!session || !packet || !stream)
        return Status::ParamError;

    // IOCP 在同一帧内跨 packet 累计 handledBytes 并据此限制发送工作量, 本函数只能累加当前包,
    // 失败时也只能回滚当前包新增的计数, 不能清空前序已成功编码的包.
    const UInt64 entryHandledBytes = handledBytes;
    auto *raw = packet->GetCoder<HttpRawCoder>();
    if(packet->GetOpcode() == HttpOpcode::RawData)
    {
        if(!raw)
            return Status::ParamError;
        const LibString &data = raw->GetData();
        if(!data.empty() && !stream->Write(data.data(), static_cast<Int64>(data.size())))
            return Status::Error;
        handledBytes += data.size();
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
            {
                // 最终发送闸门: owner 已取池后, I/O 仍可能先发现空闲期污染; 必须在写出任何字节前拒绝
                bool rejectBeforeWrite = false;
#ifdef ENABLE_TEST_SERVICE
                rejectBeforeWrite = g_httpRejectNextClientRequestBeforeWrite.exchange(false, std::memory_order_acq_rel)
                    && !state->_clientRequestInFlight;
#endif
                if(rejectBeforeWrite || state->_clientReuseForbidden || state->_clientRequestInFlight)
                {
                    // 只有"已有污染且当前没有在途请求"才能证明被拒绝报文零字节未发;
                    // 已在途的请求可能已写出, 必须保持普通 SessionClosed, 绝不能误判并重放
                    const bool requestNotSent = (rejectBeforeWrite || state->_clientReuseForbidden) && !state->_clientRequestInFlight;
                    const Int32 rejectErr = requestNotSent ? Status::Http_RequestNotSent : Status::Http_SessionClosed;
                    CLOG_NET_WARN("reject request on non-reusable or busy client session:%llu, err:%d", state->_sessionId, rejectErr);
                    state->_clientReuseForbidden = true;
                    state->_lastProtocolError = rejectErr;
                    session->ForbidRecv();
                    if(auto *tcpPollerMgr = _pollerMgr ? _pollerMgr->GetComp<TcpPollerMgr>() : NULL)
                    {
                        tcpPollerMgr->PostCloseSession(state->_pollerId, 0, session->GetBridge()
                            , state->_sessionId, 0, true, true);
                    }
                    return rejectErr;
                }

                state->_clientRequestInFlight = true;
                state->_parser->SetHeadResponse(request->GetMethod() == HttpMethodType::Head);
            }
        }

        auto *response = (_mode == HttpStackMode::Server) ? dynamic_cast<HttpResponse *>(message) : NULL;
        if(!response)
        {
            auto *request = (_mode == HttpStackMode::Client) ? dynamic_cast<HttpRequest *>(message) : NULL;
            const bool canSegment = request
                && !(request->GetBody().empty()
                    && ((request->GetMethod() == HttpMethodType::Post) || (request->GetMethod() == HttpMethodType::Put)
                    || (request->GetMethod() == HttpMethodType::Patch))
                    && request->HasPendingFormPayload());
            if(!canSegment)
            {
                const LibString data = message->Serialize();
                err = writeData(reinterpret_cast<const Byte8 *>(data.data()), data.size());
            }
            else
            {
                bool chunkedRequest = request->IsChunked();
                if(!chunkedRequest && (request->GetVersion() == "HTTP/1.1"))
                {
                    if(auto *te = request->GetHeader("transfer-encoding"))
                        chunkedRequest = (te->tolower() == "chunked");
                    if(!chunkedRequest)
                    {
                        if(auto *additionalTe = request->GetAdditionalHeaderValues("transfer-encoding"))
                        {
                            for(const auto &value : *additionalTe)
                            {
                                if(value.tolower() == "chunked")
                                {
                                    chunkedRequest = true;
                                    break;
                                }
                            }
                        }
                    }
                }
                if(chunkedRequest && (request->GetVersion() == "HTTP/1.1"))
                    request->SetChunked(true);
                const LibString head = request->SerializeHead();
                err = writeData(reinterpret_cast<const Byte8 *>(head.data()), head.size());
                const LibString &body = request->GetBody();
                if((err == Status::Success) && chunkedRequest && (request->GetVersion() == "HTTP/1.1"))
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
                    // 空 body 也必须发送终止块, 否则对端会一直等待请求结束
                    if(err == Status::Success)
                        err = writeData(reinterpret_cast<const Byte8 *>("0\r\n\r\n"), 5);
                }
                else if((err == Status::Success) && !body.empty())
                {
                    err = writeData(reinterpret_cast<const Byte8 *>(body.data()), body.size());
                }
            }
        }
        else
        {
            if(!response->IsChunked() && (response->GetVersion() == "HTTP/1.1"))
            {
                bool chunkedResponse = false;
                if(auto *te = response->GetHeader("transfer-encoding"))
                    chunkedResponse = (te->tolower() == "chunked");
                if(!chunkedResponse)
                {
                    if(auto *additionalTe = response->GetAdditionalHeaderValues("transfer-encoding"))
                    {
                        for(const auto &value : *additionalTe)
                        {
                            if(value.tolower() == "chunked")
                            {
                                chunkedResponse = true;
                                break;
                            }
                        }
                    }
                }
                if(chunkedResponse)
                    response->SetChunked(true);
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
        if(_mode == HttpStackMode::Client)
            state->_clientReuseForbidden = true;
        if(stream->GetWriteBytes() != originalWritePos)
            stream->SetWritePos(originalWritePos);
        handledBytes = entryHandledBytes;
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

#ifdef ENABLE_TEST_SERVICE
void HttpProtocolStack::RejectNextClientRequestBeforeWriteForTest()
{
    g_httpRejectNextClientRequestBeforeWrite.store(true, std::memory_order_release);
}
#endif

Int32 HttpProtocolStack::StartTlsClient(UInt64 pollerId, UInt64 sessionId, const LibString &host)
{
    auto poller = _pollerMgr->GetComp<TcpPollerMgr>()->GetPoller(pollerId);
    if (UNLIKELY(!poller))
    {
        // 交给调用方按错误返回处理(StartTlsClient 返回失败, 请求直接结束)
        CLOG_NET_WARN("have no poller, poller id:%llu, sessionId:%llu, host:%s", pollerId, sessionId, host.c_str());
        return Status::Http_TlsFail;
    }

    // 1. 投递与计数使用同一事件生命周期, Poller 拒绝时事件和 action 由 Push 释放
    auto action = [this, poller, pollerId, sessionId, host]()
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
        if(!state || (_mode != HttpStackMode::Client))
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
    };
    auto *actionEvent = ActionPollerEvent::New_ActionPollerEvent();
    actionEvent->_action = KERNEL_CREATE_CLOSURE_DELEGATE(action, void);

    // 2. 只有确认入队后才保留计数; Push 失败不会执行 lambda, 必须立即回滚并返回错误
    _pendingIoTasks.fetch_add(1, std::memory_order_acq_rel);
    if(!poller->GetPoller()->Push(actionEvent))
    {
        _pendingIoTasks.fetch_sub(1, std::memory_order_acq_rel);
        CLOG_NET_WARN("post tls client task fail, poller id:%llu, sessionId:%llu, host:%s", pollerId, sessionId, host.c_str());
        return Status::Http_TlsFail;
    }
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

void HttpProtocolStack::SetRequestGzipDecompress(bool enabled)
{
    _requestGzipDecompress.store(enabled, std::memory_order_release);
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

    const LibString *primaryEncoding = message->GetHeader("content-encoding");
    const auto *additionalEncodings = message->GetAdditionalHeaderValues("content-encoding");
    const bool hasContentEncoding = primaryEncoding || additionalEncodings;
    const bool shouldDecompress = (_mode != HttpStackMode::Server)
        || _requestGzipDecompress.load(std::memory_order_acquire);
    if(bodyAllowed && hasContentEncoding && shouldDecompress)
    {
        // 仅支持明确的 identity 或单层 gzip; 多值/多编码不支持时拒绝, 不得静默交付错误 body
        if(!primaryEncoding || additionalEncodings)
            return Status::Http_UnsupportedBody;

        const LibString normalizedEncoding = primaryEncoding->tolower();
        if(normalizedEncoding != "identity")
        {
            if(normalizedEncoding != "gzip")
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
        // identity 表示未编码: body/Content-Length 原样保留, 后续仍可按 Content-Type 做参数解析
    }
    // 服务端保留原始压缩 body 验签时, 不对二进制压缩体做 query/form/JSON 参数预解析
    if(hasContentEncoding && !shouldDecompress)
        return Status::Success;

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
    if(len == 0)
        return Status::Success;

    // 客户端同一 Session 只允许一个在途请求; 空闲期收到任何明文都说明响应边界已不可信
    if(_mode == HttpStackMode::Client)
    {
        if(state._clientReuseForbidden)
        {
            if(session)
                session->ForbidRecv();
            return Status::Success;
        }
        if(!state._clientRequestInFlight)
        {
            _ForbidClientReuse(state, session, packetCount, recvPacketsBatch);
            return Status::Success;
        }
    }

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
                _SendErrorResponse(state, err, &message->GetVersion());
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
                _SendErrorResponse(state, Status::Http_BodyTooLarge, &message->GetVersion());
                message->Release();
                return Status::Http_BodyTooLarge;
            }
        }
        if(state._peerCloseNotifyReceived)
            message->SetKeepAlive(false);

        // 客户端收到最终响应后立即划定本请求边界; 缓冲区中若已有下一条完整/半包响应,
        // 当前响应仍可交付, 但 Session 必须退出连接池, 防止残留被后续请求接管
        bool clientFinalResponse = false;
        bool clientHasTrailingData = false;
        if(_mode == HttpStackMode::Client)
        {
            const auto *response = dynamic_cast<const HttpResponse *>(message);
            const Int32 status = response ? response->GetStatusCode() : 0;
            const bool isInterimResponse = (status >= 100) && (status < 200);
            if(!isInterimResponse)
            {
                clientFinalResponse = true;
                state._clientRequestInFlight = false;
                state._clientResponseCompleted = true;
                clientHasTrailingData = state._parser->HasPendingData();
                if(clientHasTrailingData)
                    state._clientReuseForbidden = true;
            }
        }

        _PushMessage(state, message, session, packetCount, recvPacketsBatch);
        if(clientHasTrailingData)
        {
            _ForbidClientReuse(state, session, packetCount, recvPacketsBatch);
            break;
        }
        if(clientFinalResponse)
            break;
    }

    // Session 生命周期定时器与解析进度无关, 收包路径不得 Cancel/Schedule 它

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
        // 关闭事件由Poller异步执行, 当前输出流会先由调用方提交发送; CLOSE脏事件只有在发送队列、
        // 剩余流和待确认字节全部排空后才禁止发送并销毁Session. 明文的ShutdownWrite必须延迟到
        // HttpSessionStateComp::_OnWillClose, 否则同流响应尚未提交就会被写方向关闭截断.
        state._shutdownWriteAfterFlush = !state._useTls;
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

    const auto queueRange = [&state](const Byte8 *src, UInt64 totalLen)
    {
        UInt64 appended = 0;
        while(appended < totalLen)
        {
            const UInt64 partBytes = std::min<UInt64>(totalLen - appended, 16 * 1024);
            LibString part;
            part.AppendData(src + appended, static_cast<Int64>(partBytes));
            state._pendingTlsPlain.push_back(std::move(part));
            appended += partBytes;
        }
    };

    bool writeFailed = false;
    bool inputQueued = false;

    // 正常路径: 队列为空且没有被 WANT_READ 阻塞时直接 SSL_write, 避免为成功写出的明文额外拷贝到队列
    if(!state._tlsWriteNeedRead && state._pendingTlsPlain.empty())
    {
        state._tlsPlainOffset = 0;
        state._tlsRetryBytes = 0;
        UInt64 written = 0;
        Int32 wantWriteRetries = 0;
        while(written < len)
        {
            const UInt64 remain = len - written;
            const Int32 requestBytes = static_cast<Int32>(std::min<UInt64>(remain, 16 * 1024));
            const Int32 ret = SSL_write(state._ssl, data + written, requestBytes);
            if(ret > 0)
            {
                written += static_cast<UInt64>(ret);
                wantWriteRetries = 0;
                if(_FlushWbio(state, stream) != Status::Success)
                {
                    writeFailed = true;
                    break;
                }
                continue;
            }

            const Int32 sslErr = SSL_get_error(state._ssl, ret);
            if(sslErr == SSL_ERROR_WANT_WRITE)
            {
                if((_FlushWbio(state, stream) == Status::Success) && (++wantWriteRetries < 8))
                    continue;
                state._tlsRetryBytes = static_cast<UInt64>(requestBytes);
                queueRange(data + written, len - written);
                inputQueued = true;
                break;
            }
            if(sslErr == SSL_ERROR_WANT_READ)
            {
                if(_FlushWbio(state, stream) == Status::Success)
                {
                    state._tlsRetryBytes = static_cast<UInt64>(requestBytes);
                    queueRange(data + written, len - written);
                    inputQueued = true;
                    state._tlsWriteNeedRead = true;
                    handledBytes = len;
                    return Status::Success;
                }
                writeFailed = true;
                break;
            }
            writeFailed = true;
            break;
        }

        if(writeFailed)
        {
            state._pendingTlsPlain.clear();
            state._tlsPlainOffset = 0;
            state._tlsRetryBytes = 0;
            state._tlsWriteNeedRead = false;
            if(state._wbio)
                BIO_reset(state._wbio);
            return Status::Http_TlsFail;
        }

        if(!inputQueued)
        {
            const Int32 closeErr = _DriveTlsClose(state, stream);
            if(closeErr == Status::Success)
            {
                handledBytes = len;
                return Status::Success;
            }
            if(state._wbio)
                BIO_reset(state._wbio);
            return Status::Http_TlsFail;
        }
    }
    else
    {
        queueRange(data, len);
        inputQueued = true;
    }

    if(inputQueued && state._tlsWriteNeedRead)
    {
        handledBytes = len;
        return Status::Success;
    }
    state._tlsWriteNeedRead = false;

    Int32 wantWriteRetries = 0;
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

        state._tlsRetryBytes = static_cast<UInt64>(requestBytes);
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
    if(_mode == HttpStackMode::Client)
        // PacketId 仅在客户端响应收包通道承载内部复用资格, 不改变响应头或业务 body
        packet->SetPacketId(state._clientReuseForbidden ? 0 : 1);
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

void HttpProtocolStack::_ForbidClientReuse(SessionStateImpl &state, LibSession *session, UInt64 &packetCount, LibList<LibList<LibPacket *> *, _Build::TL> *&recvPacketsBatch)
{
    if(_mode != HttpStackMode::Client)
        return;

    // 1. 污染状态只留在当前 Session; 已入批的响应统一禁止回池, 避免控制包到达前被 owner 复用
    state._clientReuseForbidden = true;
    state._clientRequestInFlight = false;
    for(auto *batch = recvPacketsBatch ? recvPacketsBatch->Begin() : NULL; batch; batch = batch->_next)
    {
        auto *packets = batch->_data;
        for(auto *node = packets ? packets->Begin() : NULL; node; node = node->_next)
        {
            if(node->_data->GetOpcode() == HttpOpcode::Message)
                node->_data->SetPacketId(0);
        }
    }
    if(session)
        session->ForbidRecv();

    // 2. 控制包与响应共用有序收包通道, owner 先交付有效响应, 再执行幂等关闭
    if(!recvPacketsBatch)
    {
        recvPacketsBatch = LibList<LibList<LibPacket *> *, _Build::TL>::New_LibList();
        if(!recvPacketsBatch)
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
    packet->SetOpcode(HttpOpcode::ClientReuseForbidden);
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

void HttpProtocolStack::_SendErrorResponse(SessionStateImpl &state, Int32 errCode, const LibString *completedVersion)
{
    if((_mode != HttpStackMode::Server) || state._errorResponseQueued)
        return;
    if(state._useTls && !state._handshaked)
        return;

    const LibString version = completedVersion ? *completedVersion : state._parser->GetCurrentVersion();
    LibString data;
    if(errCode == Status::Http_BodyTooLarge)
        data.AppendFormat("%s 413 Payload Too Large\r\nContent-Length: 0\r\nConnection: close\r\n\r\n", version.c_str());
    else if(errCode == Status::Http_UnsupportedBody)
        data.AppendFormat("%s 415 Unsupported Media Type\r\nContent-Length: 0\r\nConnection: close\r\n\r\n", version.c_str());
    else if(errCode == Status::Http_HeaderTooLarge)
        data.AppendFormat("%s 431 Request Header Fields Too Large\r\nContent-Length: 0\r\nConnection: close\r\n\r\n", version.c_str());
    else
        data.AppendFormat("%s 400 Bad Request\r\nContent-Length: 0\r\nConnection: close\r\n\r\n", version.c_str());

    auto forceClose = [this, &state]()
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
