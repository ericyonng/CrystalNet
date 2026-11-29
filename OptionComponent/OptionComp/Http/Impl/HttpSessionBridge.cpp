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
#include <OptionComp/Http/Impl/HttpRuntime.h>
#include <kernel/comp/NetEngine/Poller/impl/Tcp/TcpPollerMgr.h>
#include <kernel/comp/NetEngine/Poller/impl/Tcp/IocpTcpPoller.h>
#include <kernel/comp/NetEngine/Poller/impl/Tcp/EpollTcpPoller.h>
#include <kernel/comp/NetEngine/Poller/impl/Tcp/IocpTcpSession.h>
#include <kernel/comp/NetEngine/Poller/impl/Tcp/EpollTcpSession.h>
#include <kernel/comp/Poller/Poller.h>
#include <kernel/comp/Log/log.h>
#include <kernel/comp/Utils/RttiUtil.h>
#include <algorithm>

KERNEL_BEGIN

namespace
{
#ifdef ENABLE_TEST_SERVICE
std::atomic<Int32> g_httpForceCloseCount{0};
#endif

struct HttpGracefulCloseContext
{
    HttpRuntime *_runtime;
    HttpSessionBridge *_bridge;
    TcpPollerMgr *_tcpPollerMgr;
    UInt64 _pollerId;
    UInt64 _sessionId;
    Int64 _checkIntervalMs;
    Int64 _deadlineMs;
};

void ReleaseHttpGracefulCloseTimer(LibTimer *timer)
{
    auto *context = timer->GetParams().BecomeDict()[1].AsPtr<HttpGracefulCloseContext>();
    auto *runtime = context ? context->_runtime : NULL;
    LibTimer::DeleteThreadLocal_LibTimer(timer);
    CRYSTAL_DELETE(context);
    if(runtime)
        runtime->ReleaseFromIo();
}

void OnHttpGracefulCloseTimeout(LibTimer *timer)
{
    auto *context = timer->GetParams().BecomeDict()[1].AsPtr<HttpGracefulCloseContext>();
    if(!context)
    {
        LibTimer::DeleteThreadLocal_LibTimer(timer);
        return;
    }

    auto *tcpPoller = context->_tcpPollerMgr->GetPoller(context->_pollerId);
    auto *session = tcpPoller ? tcpPoller->GetSession(context->_sessionId) : NULL;
    const bool expired = LibTime::NowMilliTimestamp() >= context->_deadlineMs;
    if(!session || session->WillSessionClose())
    {
        ReleaseHttpGracefulCloseTimer(timer);
        return;
    }
    if(!expired && session->HasDataToSend())
    {
        timer->Schedule(context->_checkIntervalMs);
        return;
    }

#ifdef ENABLE_TEST_SERVICE
    if(expired)
        g_httpForceCloseCount.fetch_add(1, std::memory_order_acq_rel);
#endif
    context->_tcpPollerMgr->PostCloseSession(context->_pollerId, 0, context->_bridge
        , context->_sessionId, 0, true, expired);
    ReleaseHttpGracefulCloseTimer(timer);
}
}

HttpSessionBridge::HttpSessionBridge()
    : ISessionBridge(KERNEL_NS::RttiUtil::GetTypeId<HttpSessionBridge>())
, _mode(0), _runtime(nullptr),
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
    ,_runtime(NULL)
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
    CloseProtocolStack();
    ClearHandlers();
}

void HttpSessionBridge::Release()
{
    CRYSTAL_DELETE(this);
}

void HttpSessionBridge::SetRuntime(HttpRuntime *runtime)
{
    _runtime = runtime;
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
    std::vector<UInt64> pollerIds;
    const auto &pollers = _tcpPollerMgr->GetAllPollers();
    pollerIds.reserve(pollers.size());
    for(const auto &iter : pollers)
        pollerIds.push_back(iter.first);
    _protocolStack->Init(pollerIds);
    _protocolStack->SetTlsContext(_tlsContext);
    _protocolStack->SetMaxBodyBytes(_maxBodyBytes);

    auto rawSend = [this](UInt64 pollerId, UInt64 sessionId, LibPacket *packet)
    {
        if(_tcpPollerMgr)
            _tcpPollerMgr->PostSend(pollerId, sessionId, packet);
        else
            packet->Release();
    };
    _protocolStack->SetRawSendHandler(KERNEL_CREATE_CLOSURE_DELEGATE(rawSend, void, UInt64, UInt64, LibPacket *));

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
    return Status::Success;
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

bool HttpSessionBridge::GetSessionInfo(UInt64 sessionId, HttpSessionInfo &out) const
{
    auto iter = _sessions.find(sessionId);
    if(iter == _sessions.end())
        return false;
    out = iter->second;
    return true;
}

bool HttpSessionBridge::SendMessage(UInt64 sessionId, HttpMessage *message)
{
    if(!message)
        return false;
    HttpSessionInfo info;
    if(!GetSessionInfo(sessionId, info))
    {
        message->Release();
        return false;
    }
    auto *packet = LibPacket::New_LibPacket();
    packet->SetSessionId(sessionId);
    packet->SetOpcode(HttpOpcode::Message);
    packet->SetCoder(message);
    _tcpPollerMgr->PostSend(info._pollerId, sessionId, packet);
    return true;
}

bool HttpSessionBridge::StartTlsClient(UInt64 sessionId, const LibString &host)
{
    if(!_protocolStack)
        return false;

    HttpSessionInfo info;
    if(!GetSessionInfo(sessionId, info))
        return false;
    auto *stack = _protocolStack;
    const UInt64 pollerId = info._pollerId;
    auto action = [stack, pollerId, sessionId, host]() mutable
    {
        stack->StartTlsClient(pollerId, sessionId, host);
    };
    return _PostToIo(pollerId, KERNEL_CREATE_CLOSURE_DELEGATE(action, void));
}

void HttpSessionBridge::CloseSession(UInt64 sessionId, Int64 delayMs)
{
    HttpSessionInfo info;
    if(!GetSessionInfo(sessionId, info))
        return;
    _tcpPollerMgr->PostCloseSession(info._pollerId, 0, this, sessionId, delayMs, true, false);
}

void HttpSessionBridge::CloseSessionGracefully(UInt64 sessionId, Int64 checkIntervalMs, Int64 maxWaitMs)
{
    HttpSessionInfo info;
    if(!GetSessionInfo(sessionId, info) || !_runtime || !_tcpPollerMgr)
        return;
    if(!_closingSessions.insert(sessionId).second)
        return;

    checkIntervalMs = std::max<Int64>(1, checkIntervalMs);
    maxWaitMs = std::max<Int64>(checkIntervalMs, maxWaitMs);
    auto *tcpPollerMgr = _tcpPollerMgr;
    auto *runtime = _runtime;
    runtime->Retain();
    auto action = [this, tcpPollerMgr, runtime, sessionId, pollerId = info._pollerId, checkIntervalMs, maxWaitMs]() mutable
    {
        auto *tcpPoller = tcpPollerMgr->GetPoller(pollerId);
        auto *poller = tcpPoller ? tcpPoller->GetPoller() : NULL;
        auto *session = tcpPoller ? tcpPoller->GetSession(sessionId) : NULL;
        if(!poller || !session)
        {
            runtime->ReleaseFromIo();
            return;
        }

        auto *timer = LibTimer::NewThreadLocal_LibTimer(poller->GetTimerMgr());
        auto *context = new HttpGracefulCloseContext{runtime, this, tcpPollerMgr, pollerId, sessionId
            , checkIntervalMs, LibTime::NowMilliTimestamp() + maxWaitMs};
        timer->GetParams().BecomeDict()[1] = context;
        timer->SetTimeOutHandler(&OnHttpGracefulCloseTimeout);
        poller->GetTimerMgr()->TakeOverLifeTime(timer, [](LibTimer *timer)
        {
            ReleaseHttpGracefulCloseTimer(timer);
        });
        timer->Schedule(checkIntervalMs);
    };
    if(!_PostToIo(info._pollerId, KERNEL_CREATE_CLOSURE_DELEGATE(action, void)))
    {
        _closingSessions.erase(sessionId);
        runtime->Release();
    }
}

void HttpSessionBridge::CloseAllSessions(bool graceful, Int64 checkIntervalMs, Int64 maxWaitMs)
{
    const std::vector<HttpSessionInfo> sessions = [this]()
    {
        std::vector<HttpSessionInfo> result;
        result.reserve(_sessions.size());
        for(const auto &iter : _sessions)
            result.push_back(iter.second);
        return result;
    }();
    for(const auto &info : sessions)
    {
        if(graceful && !info._isLinker)
            CloseSessionGracefully(info._sessionId, checkIntervalMs, maxWaitMs);
        else
            CloseSession(info._sessionId);
    }
}

void HttpSessionBridge::CloseProtocolStack()
{
    if(!_protocolStack)
        return;
    _protocolStack->CloseAllSessions();
    CRYSTAL_RELEASE_SAFE(_protocolStack);
}

void HttpSessionBridge::ClearHandlers()
{
    CRYSTAL_RELEASE_SAFE(_sessionCreatedHandler);
    CRYSTAL_RELEASE_SAFE(_sessionDestroyHandler);
    CRYSTAL_RELEASE_SAFE(_requestHandler);
    CRYSTAL_RELEASE_SAFE(_responseHandler);
    CRYSTAL_RELEASE_SAFE(_tlsResultHandler);
    CRYSTAL_RELEASE_SAFE(_stackCloseHandler);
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

void HttpSessionBridge::SetResponseHandler(ResponseHandler *handler)
{
    CRYSTAL_RELEASE_SAFE(_responseHandler);
    _responseHandler = handler;
}

void HttpSessionBridge::SetTlsResultHandler(TlsResultHandler *handler)
{
    CRYSTAL_RELEASE_SAFE(_tlsResultHandler);
    _tlsResultHandler = handler;
}

void HttpSessionBridge::SetStackCloseHandler(StackCloseHandler *handler)
{
    CRYSTAL_RELEASE_SAFE(_stackCloseHandler);
    _stackCloseHandler = handler;
}

void HttpSessionBridge::_OnSessionCreated(PollerEvent *&ev)
{
    ISessionBridge::_OnSessionCreated(ev);
    auto *created = ev->CastTo<SessionCreatedEvent>();
    HttpSessionInfo info;
    info._sessionId = created->_sessionId;
    info._pollerId = created->_sessionPollerId;
    info._protocolStackType = created->_protocolStackType;
    info._isFromConnect = created->_isFromConnect;
    info._isLinker = created->_isLinker;
    if(_sessions.find(info._sessionId) == _sessions.end())
    {
        if(_runtime)
            _runtime->Retain();
        _sessions[info._sessionId] = info;
    }
    if(_sessionCreatedHandler)
        _sessionCreatedHandler->Invoke(created);
}

void HttpSessionBridge::_OnSessionDestroy(PollerEvent *&ev)
{
    auto *destroyed = ev->CastTo<SessionDestroyEvent>();
    HttpSessionInfo info;
    const bool exists = GetSessionInfo(destroyed->_sessionId, info);
    _closingSessions.erase(destroyed->_sessionId);
    if(_sessionDestroyHandler)
        _sessionDestroyHandler->Invoke(destroyed->_sessionId, destroyed->_closeReason);
    if(exists)
    {
        _DestroySessionState(destroyed->_sessionId, info._pollerId, destroyed->_closeReason);
        _sessions.erase(destroyed->_sessionId);
    }

    if(exists && _runtime)
        _runtime->Release();
    ISessionBridge::_OnSessionDestroy(ev);
}

void HttpSessionBridge::_OnPacketHandle(Int32 opcode, UInt64 sessionId, LibPacket *&packet)
{
    if(!packet)
        return;
    if(opcode != HttpOpcode::Message)
    {
        packet->Release();
        packet = NULL;
        return;
    }

    auto *message = packet->PopCoder();
    packet->Release();
    packet = NULL;
    if(_mode == HttpStackMode::Client)
    {
        auto *response = dynamic_cast<HttpResponse *>(message);
        if(response && (response->GetStatusCode() >= 100) && (response->GetStatusCode() < 200))
        {
            response->Release();
            return;
        }
        if(response && _responseHandler)
        {
            _responseHandler->Invoke(sessionId, response);
            return;
        }
    }
    else
    {
        auto *request = dynamic_cast<HttpRequest *>(message);
        if(request && _requestHandler)
        {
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
    auto action = [this, sessionId, errCode]()
    {
        if(_tlsResultHandler)
            _tlsResultHandler->Invoke(sessionId, errCode);
    };
    auto *actionEvent = ActionPollerEvent::New_ActionPollerEvent();
    actionEvent->_action = KERNEL_CREATE_CLOSURE_DELEGATE(action, void);
    if(!_bridgePoller->Push(actionEvent))
        CLOG_WARN("drop tls result because bridge poller is closing, session:%llu", sessionId);
}

void HttpSessionBridge::_OnStackClosed(UInt64 sessionId, Int32 errCode)
{
    auto action = [this, sessionId, errCode]()
    {
        if(_stackCloseHandler)
            _stackCloseHandler->Invoke(sessionId, errCode);
    };
    auto *actionEvent = ActionPollerEvent::New_ActionPollerEvent();
    actionEvent->_action = KERNEL_CREATE_CLOSURE_DELEGATE(action, void);
    if(!_bridgePoller->Push(actionEvent))
        CLOG_WARN("drop stack close because bridge poller is closing, session:%llu", sessionId);
}

void HttpSessionBridge::_DestroySessionState(UInt64 sessionId, UInt64 pollerId, Int32 closeReason)
{
    auto *stack = _protocolStack;
    if(!stack || !_runtime)
        return;
    auto *runtime = _runtime;
    runtime->Retain();
    auto action = [stack, runtime, pollerId, sessionId, closeReason]() mutable
    {
        stack->FinishEof(pollerId, sessionId, closeReason);
        runtime->ReleaseFromIo();
    };
    if(!_PostToIo(pollerId, KERNEL_CREATE_CLOSURE_DELEGATE(action, void)))
    {
        _OnStackClosed(sessionId, closeReason);
        runtime->Release();
    }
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
