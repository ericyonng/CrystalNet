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
 * Description: HTTP Session桥接器实现
*/

#include <pch.h>
#include <OptionComp/Http/Impl/HttpSessionBridge.h>
#include <kernel/comp/NetEngine/Poller/impl/Tcp/TcpPollerMgr.h>
#include <kernel/comp/NetEngine/Poller/impl/Tcp/IocpTcpPoller.h>
#include <kernel/comp/NetEngine/Poller/impl/Tcp/EpollTcpPoller.h>
#include <kernel/comp/NetEngine/Poller/impl/Tcp/IocpTcpSession.h>
#include <kernel/comp/NetEngine/Poller/impl/Tcp/EpollTcpSession.h>
#include <kernel/comp/NetEngine/LibPacket.h>
#include <kernel/comp/Poller/Poller.h>
#include <kernel/comp/Log/log.h>
#include <kernel/comp/Utils/RttiUtil.h>
#include <kernel/comp/Utils/ContainerUtil.h>
#include <kernel/comp/Timer/LibTimer.h>
#include <kernel/comp/KernelFinally.h>
#include <OptionComp/Http/Impl/HttpSessionStateComp.h>
#include <OptionComp/Http/HttpRawCoder.h>
#include <OptionComp/Http/HttpResponse.h>
#include <OptionComp/Http/Impl/SessionStateImpl.h>
#include <algorithm>

#include "service/common/EventParams.h"

KERNEL_BEGIN
    namespace
{
#ifdef ENABLE_TEST_SERVICE
std::atomic<Int32> g_httpForceCloseCount{0};
#endif

}

HttpSessionBridge::HttpSessionBridge()
    : ISessionBridge(KERNEL_NS::RttiUtil::GetTypeId<HttpSessionBridge>())
, _mode(0), 
      _tlsContext(nullptr),
      _maxBodyBytes(0),
      _protocolStack(nullptr),
      _sessionCreatedHandler(nullptr),
      _sessionDestroyHandler(nullptr),
      _requestHandler(nullptr),
      _responseHandler(nullptr),
      _tlsResultHandler(nullptr),
      _stackCloseHandler(nullptr)

{
}

HttpSessionBridge::HttpSessionBridge(Int32 mode)
    :ISessionBridge(KERNEL_NS::RttiUtil::GetTypeId<HttpSessionBridge>())
    ,_mode(mode)
    ,_tlsContext(NULL)
    ,_maxBodyBytes(HttpDefaultLimit::MAX_BODY_BYTES)
    ,_protocolStack(NULL)
    ,_sessionCreatedHandler(NULL)
    ,_sessionDestroyHandler(NULL)
    ,_requestHandler(NULL)
    ,_responseHandler(NULL)
    ,_tlsResultHandler(NULL)
    ,_stackCloseHandler(NULL)
{
}

HttpSessionBridge::~HttpSessionBridge()
{
    _Clear();
}

void HttpSessionBridge::Release()
{
    HttpSessionBridge::DeleteThreadLocal_HttpSessionBridge(this);
}

#ifdef ENABLE_TEST_SERVICE
Int32 HttpSessionBridge::GetForceCloseCountForTest()
{
    return g_httpForceCloseCount.load(std::memory_order_acquire);
}
#endif

Int32 HttpSessionBridge::_OnInit()
{
    const Int32 err = ISessionBridge::_OnInit();
    if(err != Status::Success)
        return err;

    _protocolStack = new HttpProtocolStack(_mode);
    if(!_protocolStack)
        return Status::Error;

    _protocolStack->SetTlsContext(_tlsContext);
    _protocolStack->SetMaxBodyBytes(_maxBodyBytes);
    _protocolStack->SetJsonPreParse(_jsonPreParse, _jsonPreParseMaxBytes);
    _protocolStack->SetReadTimeout(_readHeaderTimeoutMs, _readBodyTimeoutMs);
    _protocolStack->SetPollerMgr(_pollerMgr);

    const Int32 stackErr = _protocolStack->Init();
    if(stackErr != Status::Success)
    {
        CloseProtocolStack();
        return stackErr;
    }
    auto rawSend = [this](UInt64 pollerId, UInt64 sessionId, LibPacket *packet) -> Int32
    {
        if(_tcpPollerMgr)
        {
            _tcpPollerMgr->PostSend(pollerId, sessionId, packet);
            return Status::Success;
        }
        packet->Release();
        return Status::Error;
    };
    _protocolStack->SetRawSendHandler(KERNEL_CREATE_CLOSURE_DELEGATE(rawSend, Int32, UInt64, UInt64, LibPacket *));

    auto tlsResult = [this](UInt64 sessionId, Int32 errCode)
    {
        _OnStackTlsResult(sessionId, errCode);
    };
    _protocolStack->SetTlsHandshakeHandler(KERNEL_CREATE_CLOSURE_DELEGATE(tlsResult, void, UInt64, Int32));

    auto packetHandler = [this](LibPacket *packet)
    {
        _OnStackPacket(packet);
    };
    _protocolStack->SetPacketHandler(KERNEL_CREATE_CLOSURE_DELEGATE(packetHandler, void, LibPacket *));

    auto closeHandler = [this](UInt64 sessionId, Int32 errCode)
    {
        _OnStackClosed(sessionId, errCode);
    };
    _protocolStack->SetCloseHandler(KERNEL_CREATE_CLOSURE_DELEGATE(closeHandler, void, UInt64, Int32));

    auto eventMgr = _bridgePoller->GetEventManager();
    _sessionCreatedListenerStub = eventMgr->AddListener(EventEnums::SESSION_CREATED, this, &HttpSessionBridge::_OnSessionCreatedEv);
    _sessionWillDestroyListenerStub = eventMgr->AddListener(EventEnums::SESSION_WILL_DESTROY, this, &HttpSessionBridge::_OnSessionDestroyEv);
    return Status::Success;
}

void HttpSessionBridge::_OnWillClose()
{
    _Clear();
}

void HttpSessionBridge::_Clear()
{
    // 先摘事件监听: bridge 释放后事件管理器仍会把会话事件派发过来
    if(_bridgePoller && (_sessionCreatedListenerStub || _sessionWillDestroyListenerStub))
    {
        auto *eventMgr = _bridgePoller->GetEventManager();
        if(_sessionCreatedListenerStub)
        {
            eventMgr->RemoveListener(_sessionCreatedListenerStub);
            _sessionCreatedListenerStub = 0;
        }
        if(_sessionWillDestroyListenerStub)
        {
            eventMgr->RemoveListener(_sessionWillDestroyListenerStub);
            _sessionWillDestroyListenerStub = 0;
        }
    }

    CloseProtocolStack();
    ClearHandlers();
    
    ContainerUtil::DelContainer2(_sessions);
}


IProtocolStack *HttpSessionBridge::GetProtocolStack(LibSession *session)
{
    return (session && !session->IsLinker()) ? _protocolStack : NULL;
}

void HttpSessionBridge::SetTlsContext(HttpTlsContext *tlsContext)
{
    if(_tlsContext == tlsContext)
        return;
    _tlsContext = tlsContext;
    if(_protocolStack)
        _protocolStack->SetTlsContext(tlsContext);
}

void HttpSessionBridge::SetMaxBodyBytes(UInt64 maxBodyBytes)
{
    _maxBodyBytes = maxBodyBytes;
    if(_protocolStack)
        _protocolStack->SetMaxBodyBytes(maxBodyBytes);
}

void HttpSessionBridge::SetJsonPreParse(bool enabled, UInt64 maxJsonBytes)
{
    _jsonPreParse = enabled;
    _jsonPreParseMaxBytes = maxJsonBytes;
    if(_protocolStack)
        _protocolStack->SetJsonPreParse(enabled, maxJsonBytes);
}

void HttpSessionBridge::SetReadTimeout(Int64 headerTimeoutMs, Int64 bodyTimeoutMs)
{
    _readHeaderTimeoutMs = headerTimeoutMs;
    _readBodyTimeoutMs = bodyTimeoutMs;
    if(_protocolStack)
        _protocolStack->SetReadTimeout(headerTimeoutMs, bodyTimeoutMs);
}

void HttpSessionBridge::SetIdleTimeout(Int64 idleTimeoutMs)
{
    _idleTimeoutMs = idleTimeoutMs;
    if(_protocolStack)
        _protocolStack->SetIdleTimeout(idleTimeoutMs);
}

void HttpSessionBridge::PauseSessionReadTimeout(UInt64 sessionId)
{
    auto *sessionInfo = GetSessionInfo(sessionId);
    if(!sessionInfo || !_tcpPollerMgr)
        return;

    auto *tcpPollerMgr = _tcpPollerMgr;
    const UInt64 pollerId = sessionInfo->_pollerId;
    auto action = [tcpPollerMgr, pollerId, sessionId]()
    {
        auto *tcpPoller = tcpPollerMgr->GetPoller(pollerId);
        auto *session = tcpPoller ? tcpPoller->GetSession(sessionId) : NULL;
        if(!session)
            return;

        auto *comp = session->GetExtensionComp()->CastTo<HttpSessionStateComp>();
        auto *state = comp ? comp->GetStateImpl() : NULL;
        if(state && state->_readTimer)
            state->_readTimer->Cancel();
    };

    if(!_PostToIo(pollerId, KERNEL_CREATE_CLOSURE_DELEGATE(action, void)))
        CLOG_DEBUG("post pause read timeout fail session:%llu", sessionId);
}

void HttpSessionBridge::ResumeSessionIdleTimeout(UInt64 sessionId)
{
    auto *sessionInfo = GetSessionInfo(sessionId);
    if(!sessionInfo || !_tcpPollerMgr)
        return;

    auto *tcpPollerMgr = _tcpPollerMgr;
    const UInt64 pollerId = sessionInfo->_pollerId;
    auto action = [tcpPollerMgr, pollerId, sessionId]()
    {
        auto *tcpPoller = tcpPollerMgr->GetPoller(pollerId);
        auto *session = tcpPoller ? tcpPoller->GetSession(sessionId) : NULL;
        if(!session)
            return;

        auto *comp = session->GetExtensionComp()->CastTo<HttpSessionStateComp>();
        auto *state = comp ? comp->GetStateImpl() : NULL;
        if(state && state->_readTimer && (state->_idleTimeoutMs > 0))
            state->_readTimer->Schedule(TimeSlice::FromMilliSeconds(state->_idleTimeoutMs));
    };

    if(!_PostToIo(pollerId, KERNEL_CREATE_CLOSURE_DELEGATE(action, void)))
        CLOG_DEBUG("post resume idle timeout fail session:%llu", sessionId);
}

const HttpSessionInfo *HttpSessionBridge::GetSessionInfo(UInt64 sessionId) const
{
    auto iter = _sessions.find(sessionId);
    return iter == _sessions.end() ? NULL : iter->second;
}

HttpSessionInfo *HttpSessionBridge::GetSessionInfo(UInt64 sessionId)
{
    auto iter = _sessions.find(sessionId);
    return iter == _sessions.end() ? NULL : iter->second;
}

UInt64 HttpSessionBridge::GetLiveSessionCount() const
{
    return static_cast<UInt64>(_sessions.size());
}

Int32 HttpSessionBridge::GetPendingCloseTaskCount() const
{
    return _pendingCloseTasks.load(std::memory_order_acquire);
}

Int32 HttpSessionBridge::GetPendingIoTaskCount() const
{
    const Int32 protocolTasks = _protocolStack ? _protocolStack->GetPendingIoTaskCount() : 0;
    return protocolTasks + _pendingOwnerCallbacks.load(std::memory_order_acquire);
}


bool HttpSessionBridge::SendHttpMsg(UInt64 sessionId, HttpMessage *message)
{
    if(!message)
    {
        CLOG_ERROR("send a null http message session id:%llu", sessionId);
        return false;
    }

    if(UNLIKELY(!_tcpPollerMgr))
    {
        CLOG_ERROR("have no tcp poller mgr, session id:%llu, message:%p", sessionId, message);
        message->Release();
        return false;
    }
    
    auto sessionInfo = GetSessionInfo(sessionId);
    if(!sessionInfo)
    {
        CLOG_DEBUG("session is not exists, session id:%llu, message:%p", sessionId, message);
        message->Release();
        return false;
    }
    
    // 流式响应: 先发 head(chunked, 无 body), 再逐块发送, 最后发结束块
    auto *response = dynamic_cast<HttpResponse *>(message);
    auto *bodyStream = response ? response->GetBodyStream() : NULL;
    if(response && bodyStream && (response->GetVersion() != "HTTP/1.1"))
    {
        CLOG_ERROR("http/1.0 does not support chunked body stream, session:%llu", sessionId);
        response->SetBodyStream(NULL);
        message->Release();
        CloseSession(sessionId);
        return false;
    }
    if(response && bodyStream)
    {
        const Int32 status = response->GetStatusCode();
        const bool statusAllowsBody = !(((status >= 100) && (status < 200))
            || (status == HttpStatusCode::NoContent) || (status == HttpStatusCode::NotModified));
        if(!statusAllowsBody || response->IsSuppressBody())
        {
            // HEAD 保留与 GET 一致的 chunked 元数据, 但不产出任何 chunk
            if(statusAllowsBody && response->IsSuppressBody())
                response->SetChunked(true);
            response->SetBodyStream(NULL);
            bodyStream = NULL;
        }
    }

    if(bodyStream)
    {
        response->SetChunked(true);
        LibString head = response->SerializeHead();
        _SendRawPacket(sessionInfo->_pollerId, sessionId, head.c_str(), head.size());

        bool streamOk = true;
        LibString chunk;
        Int32 chunkCount = 0;
        for(;;)
        {
            chunk.clear();
            const Int32 sizeOrErr = bodyStream->Invoke(chunk);
            if(sizeOrErr != Status::Success)
            {
                CLOG_ERROR("http response body stream failed err:%d, session:%llu", sizeOrErr, sessionId);
                streamOk = false;
                break;
            }
            if(chunk.empty())
                break;

            LibString framed;
            framed.AppendFormat("%llx\r\n", static_cast<UInt64>(chunk.size()));
            framed.AppendData(chunk).AppendData("\r\n");
            _SendRawPacket(sessionInfo->_pollerId, sessionId, framed.c_str(), framed.size());

            if(++chunkCount >= 1000000)
            {
                CLOG_ERROR("http response body stream too many chunks, session:%llu", sessionId);
                streamOk = false;
                break;
            }
        }

        response->SetBodyStream(NULL);
        message->Release();
        if(!streamOk)
        {
            // 没有合法终止块时只能断连, 不能让客户端把截断内容当成完整响应
            CloseSession(sessionId);
            return false;
        }

        static const Byte8 endChunkBytes[] = "0\r\n\r\n";
        _SendRawPacket(sessionInfo->_pollerId, sessionId, endChunkBytes, sizeof(endChunkBytes) - 1);
        return true;
    }

    auto *packet = LibPacket::New_LibPacket();
    packet->SetSessionId(sessionId);
    packet->SetOpcode(HttpOpcode::Message);
    packet->SetCoder(message);
    _tcpPollerMgr->PostSend(sessionInfo->_pollerId, sessionId, packet);
    return true;
}

bool HttpSessionBridge::SendContinue(UInt64 sessionId)
{
    auto sessionInfo = GetSessionInfo(sessionId);
    if(!sessionInfo || !_tcpPollerMgr)
        return false;
    static const Byte8 continueData[] = "HTTP/1.1 100 Continue\r\n\r\n";
    _SendRawPacket(sessionInfo->_pollerId, sessionId, continueData, sizeof(continueData) - 1);
    return true;
}

bool HttpSessionBridge::StartTlsClient(UInt64 sessionId, const LibString &host)
{
    if(!_protocolStack)
        return false;

    auto sessionInfo = GetSessionInfo(sessionId);
    if(!sessionInfo)
        return false;

    auto st = _protocolStack->StartTlsClient(sessionInfo->_pollerId, sessionId, host);
    if(st != Status::Success)
    {
        CLOG_WARN("StartTlsClient fail session id:%llu, host:%s", sessionId, host.c_str());
    }

    return st == Status::Success;
}

void HttpSessionBridge::CloseSession(UInt64 sessionId, Int64 delayMs)
{
    if(UNLIKELY(!_tcpPollerMgr))
    {
        CLOG_ERROR("have no tcp poller mgr, session id:%llu", sessionId);
        return;
    }

    auto sessionInfo = GetSessionInfo(sessionId);
    if(!sessionInfo)
        return;
    
    if(sessionInfo->_isLinker)
    {
        _tcpPollerMgr->PostCloseSession(sessionInfo->_pollerId, 0, this, sessionId, delayMs, true, true);
        return;
    }

    auto *closePacket = LibPacket::New_LibPacket();
    closePacket->SetSessionId(sessionId);
    closePacket->SetOpcode(delayMs == 0 ? HttpOpcode::CloseAfterFlush : HttpOpcode::TlsCloseNotify);
    _tcpPollerMgr->PostSend(sessionInfo->_pollerId, sessionId, closePacket);
    if(delayMs > 0)
        _tcpPollerMgr->PostCloseSession(sessionInfo->_pollerId, 0, this, sessionId, delayMs, true, false);
}

void HttpSessionBridge::ForceCloseSession(UInt64 sessionId)
{
    auto sessionInfo = GetSessionInfo(sessionId);
    if(sessionInfo && _tcpPollerMgr)
        _tcpPollerMgr->PostCloseSession(sessionInfo->_pollerId, 0, this, sessionId, 0, true, true);
}

void HttpSessionBridge::CloseSessionGracefully(UInt64 sessionId, Int64 checkIntervalMs, Int64 maxWaitMs)
{
    auto sessionInfo = GetSessionInfo(sessionId);
    if(!sessionInfo || !_tcpPollerMgr)
        return;
    if(!_closingSessions.insert(sessionId).second)
        return;

    checkIntervalMs = std::max<Int64>(1, checkIntervalMs);
    maxWaitMs = std::max<Int64>(checkIntervalMs, maxWaitMs);
    auto *tcpPollerMgr = _tcpPollerMgr;
    _pendingCloseTasks.fetch_add(1, std::memory_order_acq_rel);
    auto action = [this, tcpPollerMgr, sessionId, pollerId = sessionInfo->_pollerId, checkIntervalMs, maxWaitMs]() mutable
    {
        bool deferredToTimer = false;
        KERNEL_NS::FinalAction actionGuard([this, &deferredToTimer]()
        {
            if(!deferredToTimer)
                _pendingCloseTasks.fetch_sub(1, std::memory_order_acq_rel);
        });

        auto *tcpPoller = tcpPollerMgr->GetPoller(pollerId);
        auto *poller = tcpPoller ? tcpPoller->GetPoller() : NULL;
        auto *session = tcpPoller ? tcpPoller->GetSession(sessionId) : NULL;
        if(!poller || !session)
            return;

        auto *timer = LibTimer::NewThreadLocal_LibTimer(poller->GetTimerMgr());
        if(!timer)
            return;
        auto deadLineMs = LibTime::NowMilliTimestamp() + maxWaitMs;
        timer->SetTimeOutHandler([this, tcpPollerMgr, poller, pollerId, sessionId, checkIntervalMs, deadLineMs](LibTimer *timer)
        {
            auto *tcpPoller = tcpPollerMgr->GetPoller(pollerId);
            auto *session = tcpPoller ? tcpPoller->GetSession(sessionId) : NULL;

            do
            {
                if(!session)
                    break;

                const bool expired = LibTime::NowMilliTimestamp() >= deadLineMs;

                // 还没发完且未到兜底时间: 周期定时器继续等; 到期允许升级成强制关闭
                if(!expired && session->HasDataToSend())
                    return;
                if(!expired && session->WillSessionClose())
                    break;

                if(!expired)
                {
                    auto *closeNotifyPacket = LibPacket::New_LibPacket();
                    closeNotifyPacket->SetSessionId(sessionId);
                    closeNotifyPacket->SetOpcode(HttpOpcode::TlsCloseNotify);
                    tcpPollerMgr->PostSend(pollerId, sessionId, closeNotifyPacket);
                }
            #ifdef ENABLE_TEST_SERVICE
                if(expired)
                    g_httpForceCloseCount.fetch_add(1, std::memory_order_acq_rel);
            #endif
                tcpPollerMgr->PostCloseSession(pollerId, 0, this
                    , sessionId, 0, true, expired);
            } while(false);

            // 不能在超时 delegate 尚未返回时析构自身, 延后到下一次 poller 循环释放
            timer->Cancel();
            poller->Push([this, timer]()
            {
                LibTimer::DeleteThreadLocal_LibTimer(timer);
                _pendingCloseTasks.fetch_sub(1, std::memory_order_acq_rel);
            });
        });

        timer->Schedule(checkIntervalMs);
        deferredToTimer = true;
    };
    
    if(!_PostToIo(sessionInfo->_pollerId, KERNEL_CREATE_CLOSURE_DELEGATE(action, void)))
    {
        _closingSessions.erase(sessionId);
        _pendingCloseTasks.fetch_sub(1, std::memory_order_acq_rel);
    }
}

void HttpSessionBridge::CloseAllSessions(bool graceful, Int64 checkIntervalMs, Int64 maxWaitMs)
{
    const std::vector<HttpSessionInfo> sessions = [this]()
    {
        std::vector<HttpSessionInfo> result;
        result.reserve(_sessions.size());
        for(const auto &iter : _sessions)
            result.push_back(*iter.second);
        return result;
    }();
    for(const auto &info : sessions)
    {
        if(graceful && !info._isLinker)
            CloseSessionGracefully(info._sessionId, checkIntervalMs, maxWaitMs);
        else
            ForceCloseSession(info._sessionId);
    }
}

void HttpSessionBridge::CloseProtocolStack()
{
    if(!_protocolStack)
        return;
    
    CRYSTAL_RELEASE_SAFE(_protocolStack);
}

void HttpSessionBridge::ClearHandlers()
{
    CRYSTAL_RELEASE_SAFE(_sessionCreatedHandler);
    CRYSTAL_RELEASE_SAFE(_sessionDestroyHandler);
    CRYSTAL_RELEASE_SAFE(_requestHandler);
    CRYSTAL_RELEASE_SAFE(_expectContinueHandler);
    CRYSTAL_RELEASE_SAFE(_responseHandler);
    auto *tlsResultHandler = _tlsResultHandler.exchange(NULL, std::memory_order_acq_rel);
    auto *stackCloseHandler = _stackCloseHandler.exchange(NULL, std::memory_order_acq_rel);
    CRYSTAL_RELEASE_SAFE(tlsResultHandler);
    CRYSTAL_RELEASE_SAFE(stackCloseHandler);
}

void HttpSessionBridge::SetSessionCreatedHandler(SessionCreatedHandler *handler)
{
    CRYSTAL_RELEASE_SAFE(_sessionCreatedHandler);
    _sessionCreatedHandler = handler;
}

void HttpSessionBridge::SetSessionDestroyHandler(SessionDestroyHandler *handler)
{
    CRYSTAL_RELEASE_SAFE(_sessionDestroyHandler);
    _sessionDestroyHandler = handler;
}

void HttpSessionBridge::SetRequestHandler(RequestHandler *handler)
{
    CRYSTAL_RELEASE_SAFE(_requestHandler);
    _requestHandler = handler;
}

void HttpSessionBridge::SetExpectContinueHandler(ExpectContinueHandler *handler)
{
    CRYSTAL_RELEASE_SAFE(_expectContinueHandler);
    _expectContinueHandler = handler;
}

void HttpSessionBridge::SetResponseHandler(ResponseHandler *handler)
{
    CRYSTAL_RELEASE_SAFE(_responseHandler);
    _responseHandler = handler;
}

void HttpSessionBridge::SetTlsResultHandler(TlsResultHandler *handler)
{
    auto *old = _tlsResultHandler.exchange(handler, std::memory_order_acq_rel);
    CRYSTAL_RELEASE_SAFE(old);
}

void HttpSessionBridge::SetStackCloseHandler(StackCloseHandler *handler)
{
    auto *old = _stackCloseHandler.exchange(handler, std::memory_order_acq_rel);
    CRYSTAL_RELEASE_SAFE(old);
}

void HttpSessionBridge::_OnSessionCreatedEv(LibEvent *ev)
{
    if(ev->GetParam(EventParams::SESSION_BRIDGE).AsPtr<ISessionBridge>() != this)
        return;

    auto sessionId = ev->GetParam(EventParams::SESSION_ID).AsUInt64();
    auto pollerId = ev->GetParam(EventParams::SESSION_POLLER_ID).AsUInt64();
    auto protocolType = ev->GetParam(EventParams::PROTOCOL_TYPE).AsInt32();
    auto isFromConnect = ev->GetParam(EventParams::IS_FROM_CONNECT).AsBool();
    auto isLinker = ev->GetParam(EventParams::IS_LINKER).AsBool();
    auto remote = ev->GetParam(EventParams::REMOTE_ADDR).AsPtr<BriefSockAddr>();
    
    if(_sessions.find(sessionId) == _sessions.end())
    {
         auto info = HttpSessionInfo::NewThreadLocal_HttpSessionInfo();
        info->_sessionId = sessionId;
        info->_pollerId = pollerId;
        info->_protocolStackType = protocolType;
        info->_isFromConnect = isFromConnect;
        info->_isLinker = isLinker;
        
        _sessions[info->_sessionId] = info;
    }

    CLOG_INFO("session created session id:%llu, remote:[%s]", sessionId, remote ? remote->_ipAndPort.c_str() : "");
}

void HttpSessionBridge::_OnSessionDestroyEv(LibEvent *ev)
{
    if(ev->GetParam(EventParams::SESSION_BRIDGE).AsPtr<ISessionBridge>() != this)
        return;

    auto sessionId = ev->GetParam(EventParams::SESSION_ID).AsUInt64();

    _closingSessions.erase(sessionId);
    
    if(auto sessionInfo = GetSessionInfo(sessionId))
    {
        // TODO:已在SessionComp中实现
        // _DestroySessionState(destroyed->_sessionId, sessionInfo->_pollerId, destroyed->_closeReason);

        sessionInfo->Release();
        _sessions.erase(sessionId);
    }

    CLOG_INFO("session destroy session id:%llu", sessionId);
}

void HttpSessionBridge::_OnPacketHandle(Int32 opcode, UInt64 sessionId, LibPacket *&packet)
{
    if(!packet)
    {
        CLOG_ERROR("packet is null");
        return;
    }

    if(opcode == HttpOpcode::ExpectContinue)
    {
        if((_mode == HttpStackMode::Server) && _expectContinueHandler)
            _expectContinueHandler->Invoke(sessionId, static_cast<UInt64>(packet->GetPacketId()));
        packet->Release();
        packet = NULL;
        return;
    }

    // http协议
    if(opcode != HttpOpcode::Message)
    {
        CLOG_ERROR("_OnPacketHandle not http message opcode:%d, session id:%llu, packet:%s", opcode, sessionId, packet->ToString().c_str());
        packet->Release();
        packet = NULL;
        return;
    }

    auto *message = packet->PopCoder();
    packet->Release();
    packet = NULL;
    if(_mode == HttpStackMode::Client)
    {
        auto *response = KERNEL_NS::KernelCastTo<HttpResponse>(message);
        // 100 200之间的包忽略
        if(response && (response->GetStatusCode() >= 100) && (response->GetStatusCode() < 200))
        {
            CLOG_DEBUG("status code in [100, 200), opcode:%d response:%p", opcode, response);
            response->Release();
            return;
        }
        if(response && _responseHandler)
        {
            // 内部释放response
            _responseHandler->Invoke(sessionId, response);
            return;
        }
    }
    else
    {
        auto *request = KERNEL_NS::KernelCastTo<HttpRequest>(message);
        if(request && _requestHandler)
        {
            // 内部释放request
            _requestHandler->Invoke(sessionId, request);
            return;
        }
    }
    if(message)
        message->Release();
}

void HttpSessionBridge::_OnStackPacket(LibPacket *packet)
{
    auto *event = RecvMsgEvent::New_RecvMsgEvent();
    event->_sessionId = packet->GetSessionId();
    event->_packets = LibList<LibPacket *>::New_LibList();
    event->_packets->PushBack(packet);
    PostMsg(event, 1);
}

void HttpSessionBridge::_OnStackTlsResult(UInt64 sessionId, Int32 errCode)
{
    _pendingOwnerCallbacks.fetch_add(1, std::memory_order_acq_rel);
    if(!_tlsResultHandler.load(std::memory_order_acquire))
    {
        _pendingOwnerCallbacks.fetch_sub(1, std::memory_order_acq_rel);
        return;
    }

    auto action = [this, sessionId, errCode]()
    {
        KERNEL_NS::FinalAction callbackGuard([this]()
        {
            _pendingOwnerCallbacks.fetch_sub(1, std::memory_order_acq_rel);
        });
        if(auto *handler = _tlsResultHandler.load(std::memory_order_acquire))
            handler->Invoke(sessionId, errCode);
    };
    auto *actionEvent = ActionPollerEvent::New_ActionPollerEvent();
    actionEvent->_action = KERNEL_CREATE_CLOSURE_DELEGATE(action, void);
    if(!_bridgePoller->Push(actionEvent))
    {
        _pendingOwnerCallbacks.fetch_sub(1, std::memory_order_acq_rel);
        CLOG_WARN("drop tls result because bridge poller is closing, session:%llu", sessionId);
    }
}

void HttpSessionBridge::_OnStackClosed(UInt64 sessionId, Int32 errCode)
{
    _pendingOwnerCallbacks.fetch_add(1, std::memory_order_acq_rel);
    if(!_stackCloseHandler.load(std::memory_order_acquire))
    {
        _pendingOwnerCallbacks.fetch_sub(1, std::memory_order_acq_rel);
        return;
    }

    auto action = [this, sessionId, errCode]()
    {
        KERNEL_NS::FinalAction callbackGuard([this]()
        {
            _pendingOwnerCallbacks.fetch_sub(1, std::memory_order_acq_rel);
        });
        if(auto *handler = _stackCloseHandler.load(std::memory_order_acquire))
            handler->Invoke(sessionId, errCode);
    };
    auto *actionEvent = ActionPollerEvent::New_ActionPollerEvent();
    actionEvent->_action = KERNEL_CREATE_CLOSURE_DELEGATE(action, void);
    if(!_bridgePoller->Push(actionEvent))
    {
        _pendingOwnerCallbacks.fetch_sub(1, std::memory_order_acq_rel);
        CLOG_WARN("drop stack close because bridge poller is closing, session:%llu", sessionId);
    }
}

void HttpSessionBridge::_SendRawPacket(UInt64 pollerId, UInt64 sessionId, const Byte8 *data, UInt64 len)
{
    if(!_tcpPollerMgr || !data || (len == 0))
        return;

    auto *packet = LibPacket::New_LibPacket();
    packet->SetSessionId(sessionId);
    packet->SetOpcode(HttpOpcode::HttpLayerData);
    packet->SetCoder(HttpRawCoder::Create(data, len));
    _tcpPollerMgr->PostSend(pollerId, sessionId, packet);
}

bool HttpSessionBridge::_PostToIo(UInt64 pollerId, IDelegate<void> *action)
{
    if(!_tcpPollerMgr || !action)
    {
        if(action)
            action->Release();
        return false;
    }
    auto *tcpPoller = _tcpPollerMgr->GetPoller(pollerId);
    auto *poller = tcpPoller ? tcpPoller->GetPoller() : NULL;
    if(!poller)
    {
        action->Release();
        return false;
    }
    auto *event = ActionPollerEvent::New_ActionPollerEvent();
    event->_action = action;
    return poller->Push(event);
}

KERNEL_END
