// MIT License
// 
// Copyright (c) 2020 ericyonng<120453674@qq.com>
// 
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
// 
// The above copyright notice and this permission notice shall be included in all
// copies or substantial portions of the Software.
// 
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.
// 
// Date: 2026-11-29 18:11:45
// Author: Eric Yonng
// Description:

#include <pch.h>
#include <OptionComp/Http/Impl/HttpServer.h>
#include <OptionComp/Http/Impl/HttpServerFactory.h>
#include <OptionComp/Http/Impl/HttpSessionBridgeFactory.h>

#include "OptionComp/Http/Impl/HttpSessionBridge.h"
#include "OptionComp/Http/Impl/HttpUrl.h"
#include <OptionComp/Http/Impl/HttpSessionContext.h>
#include <OptionComp/Http/HttpDefs.h>
#include <kernel/comp/CommonEventParams.h>
#include <kernel/comp/Timer/LibTimer.h>
#include <kernel/comp/Coroutines/CoDelay.h>
#include <kernel/comp/KernelFinally.h>
#include <OptionComp/Http/Impl/HttpGzip.h>

#include "kernel/comp/Coroutines/Runner.h"
#include "kernel/comp/Event/EventManager.h"
#include "kernel/comp/Event/LibEvent.h"
#include "kernel/comp/NetEngine/Poller/interface/IPollerMgr.h"
#include "kernel/comp/Poller/Poller.h"
#include "service/common/BaseComps/Event/Defs/EventEnums.h"
#include <kernel/comp/NetEngine/Poller/impl/Tcp/TcpPollerMgr.h>

KERNEL_BEGIN
    HttpServer::HttpServer()
    :IHttpServer(KERNEL_NS::RttiUtil::GetTypeId<HttpServer>())
    ,_ownerPoller(NULL)
{
    
}

HttpServer::~HttpServer()
{
    // 调用方保证所有 Session 和 I/O 任务均已退出, 析构只负责清理资源
    // 释放后事件管理器仍会把其它会话的事件派发过来, 先摘监听
    if(_ownerPoller && (_sessionCreatedListenerStub || _sessionWillDestroyListenerStub))
    {
        auto *eventMgr = _ownerPoller->GetEventManager();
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

    if (_tlsContext)
    {
        HttpTlsContext::DeleteThreadLocal_HttpTlsContext(_tlsContext);
        _tlsContext = NULL;
    }
    
    for(auto &methodRoutes : _routes)
    {
        for(auto &route : methodRoutes.second)
            CRYSTAL_RELEASE_SAFE(route.second);
        methodRoutes.second.clear();
    }
    _routes.clear();
    for(auto &route : _wildcardRoutes)
        CRYSTAL_RELEASE_SAFE(route._handler);
    _wildcardRoutes.clear();
    CRYSTAL_RELEASE_SAFE(_notFoundHandler);
    _sessions.clear();
    
    _pendingListens.clear();
}

void HttpServer::Release()
{
    HttpServer::DeleteByAdapter_HttpServer(HttpServerFactory::_buildType.V, this);
}

void HttpServer::OnRegisterComps()
{
    // 会话桥接器
    RegisterComp<HttpSessionBridgeFactory>();
}

void HttpServer::SetPollerMgr(IPollerMgr* pollerMgr)
{
    _pollerMgr = pollerMgr;
}

void HttpServer::SetPoller(Poller *poller)
{
    _ownerPoller = poller;
}

CoTask<HttpListenResult> HttpServer::AddListen(const LibString& url)
{
    // 监听超时由组件内部的等待负责, 不接受对返回的 CoTask 再 SetTimeout(任务级超时会靠 ForceAwake 打断本协程)
    if(auto *selfParam = KERNEL_NS::CoTaskParam::GetCurrentCoParam(); (selfParam != NULL) && selfParam->_endTime)
    {
        CLOG_ERROR("do not SetTimeout on http AddListen task, ignore it. url:%s", url.c_str());
        if(selfParam->_timeout)
            selfParam->_timeout->Cancel();
    }

    HttpListenResult result;
    auto curPoller = KERNEL_NS::TlsUtil::GetPoller();
    if (curPoller != _ownerPoller)
    {
        result._errCode = Status::PollerFail;
        CLOG_ERROR("cant add listen at other poller:%p, ownerPoller:%p, url:%s", curPoller, _ownerPoller, url.c_str());
        co_return result;
    }
    
    HttpUrl listenUrl;
    Int32 err = _closing ? Status::Http_SessionClosed : HttpUrl::Parse(url, listenUrl, true);
    if (err != Status::Success)
    {
        result._errCode = err;
        CLOG_ERROR("pase url fail, err:%d, url:%s", err, url.c_str());
        co_return result;
    }

    if (listenUrl._isTls && !_tlsContext)
    {
        CLOG_ERROR("add listen a https url:%s %s:%hu, have no tls context", listenUrl._host.c_str(), listenUrl._path.c_str(), listenUrl._port);
        result._errCode = Status::Http_HaveNoTlsContexts;
        co_return result;
    }
	
    SmartPtr<HttpPendingListen, AutoDelMethods::Release> pending = HttpPendingListen::NewThreadLocal_HttpPendingListen();
    pending->_url = listenUrl;
    _pendingListens.insert(pending);
    
    RunRightNow([this, pending]()->CoTask<>
    {
        ++_inFlightListens;
        KERNEL_NS::FinalAction listenGuard([this]()
        {
            if(_inFlightListens > 0)
                --_inFlightListens;
        });
        co_await _DriveListen(pending);
    });
    
    // 等待监听成功
    err = Status::Success;
    if (!pending->IsCompleted() && pending->_resultLocker)
        err = co_await pending->_resultLocker->TimeWait(TimeSlice::FromMilliSeconds(_listenWaitTimeoutMs));
    
    // 完成返回结果
    if (pending->IsCompleted())
    {
        if(pending->_result._errCode == Status::Success)
            CLOG_INFO("Add listen success url:%s", url.c_str());
        co_return std::move(pending->_result);
    }
    
    // pending没完成即使被唤醒也是超时
    result._errCode = err == Status::Success ? Status::CoTaskTimeout : err;
    // 超时的 pending 必须从集合摘掉, 否则 _DriveListen 后续完成时无法回收, IsReadyExit 会一直为假
    _CompleteListen(pending, result._errCode, std::vector<UInt64>());
    co_return result;
}


CoTask<void> HttpServer::_DriveListen(SmartPtr<HttpPendingListen, AutoDelMethods::Release> pending)
{
    auto bridge = GetComp<HttpSessionBridge>();
    if(_listenResultDelayMsForTest > 0)
        co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(_listenResultDelayMsForTest));
    auto result = co_await bridge->AddTcpListen(pending->_url._isTls ? HttpProtocolStackType::HTTPS : HttpProtocolStackType::HTTP
        , pending->_url._port, pending->_url._host, 1, PacketOptions());
    
    if(pending->IsCompleted() || _closing)
    {
        // AddListen 已超时或 server 正在关闭: 晚到/部分成功的监听必须回收, 不得残留
        for(auto sessionId : result._sessionIds)
            bridge->CloseSession(sessionId);
        co_return;
    }

    if(result._errCode == Status::Success)
    {
        _listenSessionIds.insert(result._sessionIds.begin(), result._sessionIds.end());
    }
    else
    {
        for(auto sessionId : result._sessionIds)
            bridge->CloseSession(sessionId);
    }
    
    _CompleteListen(pending, result._errCode, result._sessionIds);
    
    co_return;
}

void HttpServer::_CompleteListen(SmartPtr<HttpPendingListen, AutoDelMethods::Release> pending, Int32 errCode, const std::vector<UInt64> &sessionIds)
{
    // 可能已被 AddListen 超时分支先完成, 这里保持幂等
    if(!pending->IsCompleted())
        pending->Complete(errCode, sessionIds);

    _pendingListens.erase(pending);
}

void HttpServer::_OnSessionCreatedEv(LibEvent *ev)
{
    auto *ownerBridge = GetComp<HttpSessionBridge>();
    if(!ownerBridge || (ev->GetParam(EventParams::SESSION_BRIDGE).AsPtr<ISessionBridge>() != ownerBridge))
        return;

    auto sessionId = ev->GetParam(EventParams::SESSION_ID).AsUInt64();
    auto pollerId = ev->GetParam(EventParams::SESSION_POLLER_ID).AsUInt64();
    auto isFromConnect = ev->GetParam(EventParams::IS_FROM_CONNECT).AsBool();
    auto isLinker = ev->GetParam(EventParams::IS_LINKER).AsBool();

    if(isLinker || isFromConnect)
        return;
        
    auto bridge = GetComp<HttpSessionBridge>();
    if(_closing || (_maxSessionCount > 0 && static_cast<Int32>(_sessions.size()) >= _maxSessionCount))
    {
        if(_maxSessionCount > 0)
            CLOG_WARN("http server reach max session count:%d, reject session id:%llu", _maxSessionCount, sessionId);
        if(bridge)
            bridge->CloseSession(sessionId);
        return;
    }
    
    SmartPtr<HttpSessionContext, AutoDelMethods::Release> context = HttpSessionContext::NewThreadLocal_HttpSessionContext();
    context->_sessionId = sessionId;
    _sessions[context->_sessionId] = context;
        
    CLOG_DEBUG("http session created session id:%llu, poller id:%llu", sessionId, pollerId);
}

void HttpServer::_OnSessionDestroyEv(LibEvent *ev)
{
    auto *ownerBridge = GetComp<HttpSessionBridge>();
    if(!ownerBridge || (ev->GetParam(EventParams::SESSION_BRIDGE).AsPtr<ISessionBridge>() != ownerBridge))
        return;

    auto sessionId = ev->GetParam(EventParams::SESSION_ID).AsUInt64();
    auto closeReason = ev->GetParam(EventParams::SESSION_CLOSE_REASON).AsInt32();

    _listenSessionIds.erase(sessionId);
    auto iter = _sessions.find(sessionId);
    if(iter == _sessions.end())
        return;
        
    auto context = iter->second;
    _sessions.erase(iter);
    context->_closed = true;
    for(auto *request : context->_requests)
        request->Release();
    context->_requests.clear();
    CLOG_DEBUG("http session destroyed session: sessionId%llu, closeReason:%d", sessionId, closeReason);
}

void HttpServer::Route(Int32 method, const LibString& path,
    IDelegate<CoTask<void>, HttpRequest*, HttpResponse*>* handler)
{
    if(!handler)
        return;
    
    // 以 '*' 结尾的路由做前缀匹配(/static/*)
    if(!path.empty() && (path[path.size() - 1] == '*'))
    {
        const LibString prefix = path.substr(0, path.size() - 1);
        for(auto &route : _wildcardRoutes)
        {
            if((route._method == method) && (route._prefix == prefix))
            {
                CLOG_WARN("route wildcard:%s remove old handler:%s to new handler:%s", path.c_str(), route._handler->GetCallbackRtti().c_str(), handler->GetCallbackRtti().c_str());
                route._handler->Release();
                route._handler = handler;
                return;
            }
        }

        HttpWildcardRoute route;
        route._method = method;
        route._prefix = prefix;
        route._handler = handler;
        _wildcardRoutes.push_back(route);
        return;
    }

    auto &methodRoutes = _routes[method];
    auto iter = methodRoutes.find(path);
    if(iter != methodRoutes.end())
    {
        CLOG_WARN("route method:%d path:%s remove old handler:%s to new handler:%s", method, path.c_str()
            , iter->second->GetCallbackRtti().c_str(), handler->GetCallbackRtti().c_str());
        iter->second->Release();
        iter->second = handler;
    }
    else
        methodRoutes[path] = handler;
}

void HttpServer::SetNotFoundHandler(IDelegate<CoTask<void>, HttpRequest*, HttpResponse*>* handler)
{
    if (_notFoundHandler && handler)
    {
        CLOG_WARN("remove old not found handler:%s to new handler:%s", _notFoundHandler->GetCallbackRtti().c_str(), handler->GetCallbackRtti().c_str());
    }
    
    CRYSTAL_RELEASE_SAFE(_notFoundHandler);
    _notFoundHandler = handler;
}

void HttpServer::SetTlsCert(const LibString& certFile, const LibString& keyFile)
{
    _certFile = certFile;
    _keyFile = keyFile;
}

void HttpServer::SetMaxBodyBytes(UInt64 maxBodyBytes)
{
    _maxBodyBytes = maxBodyBytes ? maxBodyBytes : HttpDefaultLimit::MAX_BODY_BYTES;
    auto bridge = GetComp<HttpSessionBridge>();
    if(LIKELY(bridge))
        bridge->SetMaxBodyBytes(_maxBodyBytes);
}

void HttpServer::SetJsonPreParse(bool enabled, UInt64 maxJsonBytes)
{
    _jsonPreParse = enabled;
    _jsonPreParseMaxBytes = maxJsonBytes;
    auto bridge = GetComp<HttpSessionBridge>();
    if(LIKELY(bridge))
        bridge->SetJsonPreParse(enabled, maxJsonBytes);
}

void HttpServer::SetRequestGzipDecompress(bool enabled)
{
    _requestGzipDecompress = enabled;
    auto bridge = GetComp<HttpSessionBridge>();
    if(LIKELY(bridge))
        bridge->SetRequestGzipDecompress(enabled);
}

void HttpServer::SetSessionLifetime(Int64 lifetimeMs)
{
    _sessionLifetimeMs = lifetimeMs <= 0 ? 0 : lifetimeMs;
    auto bridge = GetComp<HttpSessionBridge>();
    if(LIKELY(bridge))
        bridge->SetSessionLifetime(_sessionLifetimeMs);
}

void HttpServer::SetMaxSessionCount(Int32 maxSessionCount)
{
    _maxSessionCount = (maxSessionCount > 0) ? maxSessionCount : 0;
}

void HttpServer::SetHandlerTimeout(Int64 handlerTimeoutMs)
{
    _handlerTimeoutMs = (handlerTimeoutMs > 0) ? handlerTimeoutMs : 0;
}

void HttpServer::SetResponseGzipMinBytes(UInt64 minBytes)
{
    _responseGzipMinBytes = minBytes;
}

void HttpServer::Shutdown()
{
    if(_closing)
        return;
    _closing = true;

    CLOG_INFO("http server shutdown, sessions:%llu, listen sessions:%llu, pending listens:%llu"
        , static_cast<UInt64>(_sessions.size()), static_cast<UInt64>(_listenSessionIds.size()), static_cast<UInt64>(_pendingListens.size()));

    // 未决监听直接失败返回, 不再等待
    const std::vector<SmartPtr<HttpPendingListen, AutoDelMethods::Release>> pendings(_pendingListens.begin(), _pendingListens.end());
    for(auto &pending : pendings)
        _CompleteListen(pending, Status::Http_SessionClosed, std::vector<UInt64>());

    // 监听与空闲会话直接收尾; 在途 handler 必须先完成响应, 之后由 _HandleRequest 发起优雅关闭
    auto bridge = GetComp<HttpSessionBridge>();
    if(bridge)
    {
        for(auto sessionId : _listenSessionIds)
            bridge->CloseSession(sessionId);
        for(auto &iter : _sessions)
        {
            auto context = iter.second;
            if(!context->_handling && context->_requests.empty())
                bridge->CloseSessionGracefully(context->_sessionId, _closeCheckIntervalMs, _closeMaxWaitMs);
            else if(!context->_handling)
                _StartNext(context);
        }
    }
}

KERNEL_NS::CoTask<> HttpServer::ShutdownAsync()
{
    Shutdown();
    
    // 等待 listen session 关闭
    while (!_listenSessionIds.empty())
    {
        co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromSeconds(1));
        CLOG_INFO("waiting http listen session close %d...", static_cast<Int32>(_listenSessionIds.size()));
    }

    co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromSeconds(5));
    
    CLOG_INFO("force close all http sessions...");
    auto bridge = GetComp<KERNEL_NS::HttpSessionBridge>();
    if(bridge)
        bridge->CloseAllSessions(false);
    
    while(!IsReadyExit())
    {
        co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromSeconds(1));

        Int32 liveSession = (bridge != NULL) ? static_cast<Int32>(bridge->GetLiveSessionCount()) : 0;
        Int32 pendingClose = (bridge != NULL) ? bridge->GetPendingCloseTaskCount() : 0;
        Int32 pendingIoTask = (bridge != NULL) ? bridge->GetPendingIoTaskCount() : 0;
        CLOG_INFO("waiting http ready exit, left session count:%d, _listenSessionIds:%d, _pendingListens:%d, _inFlightHandlers:%d, _inFlightListens:%d, liveSession:%d, pendingClose:%d, pendingIoTask:%d"
            , static_cast<Int32>(_sessions.size()), static_cast<Int32>(_listenSessionIds.size())
            , static_cast<Int32>(_pendingListens.size()), _inFlightHandlers, _inFlightListens, liveSession, pendingClose, pendingIoTask);
    }

    co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromSeconds(5));
}

bool HttpServer::IsReadyExit() const
{
    if(!_closing)
        return false;
    if(!_sessions.empty() || !_listenSessionIds.empty() || !_pendingListens.empty())
        return false;
    if((_inFlightHandlers != 0) || (_inFlightListens != 0))
        return false;

    const auto *bridge = GetComp<HttpSessionBridge>();
    return bridge ? ((bridge->GetLiveSessionCount() == 0) && (bridge->GetPendingCloseTaskCount() == 0)
        && (bridge->GetPendingIoTaskCount() == 0)) : true;
}

Int32 HttpServer::GetLiveCountForTest() const
{
    return static_cast<Int32>(_sessions.size() + _listenSessionIds.size() + _inFlightHandlers + _inFlightListens);
}
void HttpServer::SetGracefulCloseTimingForTest(Int64 checkIntervalMs, Int64 maxWaitMs)
{
    _closeCheckIntervalMs = checkIntervalMs;
    _closeMaxWaitMs = maxWaitMs;
}

void HttpServer::SetListenTimingForTest(Int64 waitTimeoutMs, Int64 resultDelayMs)
{
    _listenWaitTimeoutMs = std::max<Int64>(1, waitTimeoutMs);
    _listenResultDelayMsForTest = std::max<Int64>(0, resultDelayMs);
}

Int32 HttpServer::_OnHostInit()
{
    if (!_pollerMgr || !_ownerPoller)
    {
        CLOG_ERROR("http lack poller mgr or owner poller");
        return Status::ConfigError;
    }
    
    // 有证书才需要初始化tls
    if (!_certFile.empty() && !_keyFile.empty())
    {
        _tlsContext = HttpTlsContext::NewThreadLocal_HttpTlsContext();
        auto err = _tlsContext->InitServer(_certFile, _keyFile);
        if (err != Status::Success)
        {
            CLOG_ERROR("http tls context init server fail");
            return err;
        }
        CLOG_INFO("http server cert file:%s, key file:%s", _certFile.c_str(), _keyFile.c_str());
    }
    
    return Status::Success;
}

Int32 HttpServer::_OnCompsCreated()
{
    auto *config = _pollerMgr->GetConfig();
    auto tcpPollerMgr = _pollerMgr->GetComp<TcpPollerMgr>();
    
    auto bridge = GetComp<HttpSessionBridge>();
    bridge->SetNetConfig(*config);
    bridge->SetTcpPollerMgr(tcpPollerMgr);
    bridge->SetPollerMgr(_pollerMgr);
    bridge->SetPoller(_ownerPoller);
    bridge->SetMaxBodyBytes(_maxBodyBytes);
    bridge->SetJsonPreParse(_jsonPreParse, _jsonPreParseMaxBytes);
    bridge->SetRequestGzipDecompress(_requestGzipDecompress);
    bridge->SetSessionLifetime(_sessionLifetimeMs);
    bridge->SetMode(HttpStackMode::Server);
    
    if (_tlsContext)
    {
        bridge->SetTlsContext(_tlsContext);
    }
    
    // 会话销毁监听可以先注册; 会话创建监听延迟到 _OnHostStart,
    // 保证 bridge 先登记 HttpSessionInfo, server 再判断是否接受会话
    auto eventMgr = _ownerPoller->GetEventManager();
    _sessionWillDestroyListenerStub = eventMgr->AddListener(EventEnums::SESSION_WILL_DESTROY, this, &HttpServer::_OnSessionDestroyEv);

    // 处理请求
    auto request = [this](UInt64 sessionId, HttpRequest *req)
    {
        _OnRequest(sessionId, req);
    };
    bridge->SetRequestHandler(KERNEL_CREATE_CLOSURE_DELEGATE(request, void, UInt64, HttpRequest *));

    auto expectContinue = [this](UInt64 sessionId, UInt64 sequence)
    {
        _OnExpectContinue(sessionId, sequence);
    };
    bridge->SetExpectContinueHandler(KERNEL_CREATE_CLOSURE_DELEGATE(expectContinue, void, UInt64, UInt64));

    // 握手结果/协议栈关闭只做诊断, 失败会由 ParsingPacket 错误关闭会话, 关闭清理由 SESSION_WILL_DESTROY 驱动
    auto tlsResult = [this](UInt64 sessionId, Int32 errCode)
    {
        if(errCode == Status::Success)
            CLOG_DEBUG("http server tls handshake success session id:%llu", sessionId);
        else
            CLOG_WARN("http server tls handshake fail err:%d, session id:%llu", errCode, sessionId);
    };
    bridge->SetTlsResultHandler(KERNEL_CREATE_CLOSURE_DELEGATE(tlsResult, void, UInt64, Int32));

    auto stackClose = [this](UInt64 sessionId, Int32 errCode)
    {
        // 正常关闭(errCode == Success)不打, 半包/解析中断等异常关闭需要能看到
        if(errCode != Status::Success)
            CLOG_WARN("http server session stack closed with err:%d, session id:%llu", errCode, sessionId);
    };
    bridge->SetStackCloseHandler(KERNEL_CREATE_CLOSURE_DELEGATE(stackClose, void, UInt64, Int32));
    
    return Status::Success;
}


void HttpServer::_OnExpectContinue(UInt64 sessionId, UInt64 sequence)
{
    auto iter = _sessions.find(sessionId);
    if(_closing || (iter == _sessions.end()) || iter->second->_closed)
        return;

    auto context = iter->second;
    if(sequence < context->_nextFinalResponseSequence)
        return;
    if(sequence == context->_nextFinalResponseSequence)
    {
        auto bridge = GetComp<HttpSessionBridge>();
        if(bridge)
            bridge->SendContinue(sessionId);
        return;
    }
    context->_pendingContinues.insert(sequence);
}

void HttpServer::_FlushPendingContinues(SmartPtr<HttpSessionContext, AutoDelMethods::Release> context)
{
    if(context->_closed)
        return;
    auto bridge = GetComp<HttpSessionBridge>();
    while(bridge && !context->_pendingContinues.empty())
    {
        auto iter = context->_pendingContinues.begin();
        const UInt64 sequence = *iter;
        if(sequence < context->_nextFinalResponseSequence)
        {
            context->_pendingContinues.erase(iter);
            continue;
        }
        if(sequence != context->_nextFinalResponseSequence)
            break;
        if(!bridge->SendContinue(context->_sessionId))
            return;
        context->_pendingContinues.erase(iter);
    }
}

void HttpServer::_OnRequest(UInt64 sessionId, HttpRequest *request)
{
    if(_closing)
    {
        CLOG_WARN("http server closed will drop request:%s, sessionId:%llu", request->ToJsonString().c_str(), sessionId);
        request->Release();
        return;
    }
    
    auto iter = _sessions.find(sessionId);
    if(iter == _sessions.end())
    {
        CLOG_WARN("http server session not found will drop request:%s, sessionId:%llu", request->ToJsonString().c_str(), sessionId);
        
        request->Release();
        return;
    }
    
    auto bridge = GetComp<HttpSessionBridge>();
    auto context = iter->second;
    if(context->_closed || (context->_requests.size() >= HttpDefaultLimit::MAX_REQUEST_QUEUE_SIZE_PER_SESSION))
    {
        CLOG_WARN("http request queue limit session:%llu queued:%llu"
            , sessionId, static_cast<UInt64>(context->_requests.size()));
        request->Release();
        if(!context->_closed)
        {
            // 队列超限只拒绝新请求: 排队项立即释放, 当前 handler 的最终响应仍须有序交付
            context->_closed = true;
            context->_drainResponseBeforeClose = context->_handling;
            for(auto *queuedRequest : context->_requests)
                queuedRequest->Release();
            context->_requests.clear();
            context->_pendingContinues.clear();
            if(!context->_drainResponseBeforeClose)
                bridge->CloseSession(sessionId);
        }
        return;
    }
    context->_requests.push_back(request);
    _StartNext(context);
}


void HttpServer::_StartNext(SmartPtr<HttpSessionContext, AutoDelMethods::Release> context)
{
    if(context->_handling || context->_closed || context->_requests.empty())
        return;
    
    auto *request = context->_requests.front();
    context->_requests.pop_front();
    context->_handling = true;
    auto *response = HttpResponse::NewThreadLocal_HttpResponse();
    response->SetVersion(request->GetVersion());
    // 记录在跑的处理协程, 供 IsReadyExit 判断是否可以安全释放
    ++_inFlightHandlers;
    context->_timedOut = false;

    // Session 生命周期定时器与 handler 独立, 这里不得暂停或重排它
    // handler 执行超时: 回 504 并关闭会话; handler 协程无法强杀, 其结果丢弃
    const LibString requestVersion = request->GetVersion();
    const Int32 requestMethod = request->GetMethod();
    if(_handlerTimeoutMs > 0)
    {
        auto *timer = LibTimer::NewThreadLocal_LibTimer(_ownerPoller->GetTimerMgr());
        if(LIKELY(timer))
        {
            timer->SetTimeOutHandler([this, context, timer, requestVersion, requestMethod](LibTimer *) mutable
            {
                if(context->_handlerTimer == timer)
                    context->_handlerTimer = NULL;

                auto *ownerPoller = _ownerPoller;
                timer->Cancel();
                // 队列溢出后的 drain 仍需执行 handler 超时和 504, 不能因 _closed 跳过终止路径
                if(context->_timedOut || (context->_closed && !context->_drainResponseBeforeClose) || !context->_handling)
                {
                    auto cleanup = [timer]()
                    {
                        LibTimer::DeleteThreadLocal_LibTimer(timer);
                    };
                    auto *cleanupEvent = ActionPollerEvent::New_ActionPollerEvent();
                    cleanupEvent->_action = KERNEL_CREATE_CLOSURE_DELEGATE(cleanup, void);
                    if(!ownerPoller->Push(cleanupEvent))
                        LibTimer::DeleteThreadLocal_LibTimer(timer);
                    return;
                }

                context->_timedOut = true;
                // 超时是会话终止状态: 504 之后不得再接收或启动后续 pipelined 请求
                context->_closed = true;
                for(auto *queuedRequest : context->_requests)
                    queuedRequest->Release();
                context->_requests.clear();
                context->_pendingContinues.clear();
                CLOG_WARN("http handler timeout session:%llu", context->_sessionId);

                auto *timeoutRes = HttpResponse::NewThreadLocal_HttpResponse();
                timeoutRes->SetVersion(requestVersion);
                timeoutRes->SetStatusCode(HttpStatusCode::GatewayTimeout);
                timeoutRes->SetHeader("Content-Type", "text/plain; charset=utf-8");
                timeoutRes->SetBody("504 Gateway Timeout");
                // HEAD 只保留 Content-Length 等元数据, 不得在线上发送响应内容
                timeoutRes->SetSuppressBody(requestMethod == HttpMethodType::Head);
                timeoutRes->SetKeepAlive(false);

                auto *bridge = GetComp<HttpSessionBridge>();
                if(bridge)
                {
                    bridge->SendHttpMsg(context->_sessionId, timeoutRes);
                    bridge->CloseSession(context->_sessionId, 100);
                }
                else
                {
                    timeoutRes->Release();
                }

                auto cleanup = [timer]()
                {
                    LibTimer::DeleteThreadLocal_LibTimer(timer);
                };
                auto *cleanupEvent = ActionPollerEvent::New_ActionPollerEvent();
                cleanupEvent->_action = KERNEL_CREATE_CLOSURE_DELEGATE(cleanup, void);
                if(!ownerPoller->Push(cleanupEvent))
                    LibTimer::DeleteThreadLocal_LibTimer(timer);
            });

            context->_handlerTimer = timer;
            timer->Schedule(TimeSlice::FromMilliSeconds(_handlerTimeoutMs));
        }
    }

    RunRightNow([this, context, request, response]() -> CoTask<void>
    {
        co_await _HandleRequest(context, request, response);
    });
}


namespace
{
    LibString TrimOws(const LibString &value)
    {
        UInt64 begin = 0;
        UInt64 end = value.size();
        while((begin < end) && ((value[begin] == ' ') || (value[begin] == '\t')))
            ++begin;
        while((end > begin) && ((value[end - 1] == ' ') || (value[end - 1] == '\t')))
            --end;
        return value.substr(begin, end - begin);
    }

    double ParseEncodingQ(const LibString &params)
    {
        UInt64 pos = 0;
        while(pos < params.size())
        {
            const auto semiPos = params.find(';', pos);
            const LibString param = TrimOws(params.substr(pos, semiPos == LibString::npos ? LibString::npos : semiPos - pos));
            if(param.size() >= 2 && (param[0] == 'q') && (param[1] == '='))
            {
                const LibString value = TrimOws(param.substr(2));
                if(value.empty())
                    return 0.0;
                char *end = NULL;
                const double q = std::strtod(value.c_str(), &end);
                if((end == value.c_str()) || !end || (*end != '\0') || (q < 0.0) || (q > 1.0))
                    return 0.0;
                return q;
            }
            if(semiPos == LibString::npos)
                break;
            pos = semiPos + 1;
        }
        return 1.0;
    }

    // 显式 gzip 的优先级高于通配符; q=0 表示拒绝, 未给 q 表示 1
    bool AcceptsGzip(const LibString *acceptEncoding)
    {
        if(!acceptEncoding)
            return false;

        bool hasGzip = false;
        bool hasWildcard = false;
        double gzipQ = 1.0;
        double wildcardQ = 1.0;
        const LibString value = acceptEncoding->tolower();
        UInt64 pos = 0;
        while(pos < value.size())
        {
            const auto commaPos = value.find(',', pos);
            LibString token = (commaPos == LibString::npos) ? value.substr(pos) : value.substr(pos, commaPos - pos);
            pos = (commaPos == LibString::npos) ? value.size() : (commaPos + 1);

            token = TrimOws(token);
            const auto semiPos = token.find(';');
            const LibString coding = TrimOws((semiPos == LibString::npos) ? token : token.substr(0, semiPos));
            const double q = (semiPos == LibString::npos) ? 1.0 : ParseEncodingQ(token.substr(semiPos + 1));
            if(coding == "gzip")
            {
                hasGzip = true;
                gzipQ = q;
            }
            else if(coding == "*")
            {
                hasWildcard = true;
                wildcardQ = q;
            }
        }

        if(hasGzip)
            return gzipQ > 0.0;
        if(hasWildcard)
            return wildcardQ > 0.0;
        return false;
    }

    bool AcceptsGzip(const HttpRequest *request)
    {
        const LibString *primary = request->GetHeader("accept-encoding");
        const auto *additional = request->GetAdditionalHeaderValues("accept-encoding");
        if(!primary && !additional)
            return false;

        // 多个同名头与逗号合并语义相同, 显式 gzip;q=0 必须覆盖其它头里的通配符
        LibString combined;
        const auto appendValue = [&combined](const LibString &value)
        {
            if(!combined.empty())
                combined.AppendData(",");
            combined.AppendData(value);
        };
        if(primary)
            appendValue(*primary);
        if(additional)
        {
            for(const auto &value : *additional)
                appendValue(value);
        }
        return AcceptsGzip(&combined);
    }

    void AddVaryAcceptEncoding(HttpResponse *response)
    {
        const LibString *primaryVary = response->GetHeader("vary");
        const auto *additionalVary = response->GetAdditionalHeaderValues("vary");
        if(!primaryVary && !additionalVary)
        {
            response->SetHeader("Vary", "Accept-Encoding");
            return;
        }

        LibString combined;
        bool hasAcceptEncoding = false;
        const auto appendVaryValue = [&combined, &hasAcceptEncoding](const LibString &value)
        {
            UInt64 pos = 0;
            while(pos <= value.size())
            {
                const auto comma = value.find(',', pos);
                LibString token = (comma == LibString::npos) ? value.substr(pos) : value.substr(pos, comma - pos);
                token = TrimOws(token).tolower();
                if(token == "accept-encoding")
                    hasAcceptEncoding = true;
                if(comma == LibString::npos)
                    break;
                pos = comma + 1;
            }
            if(!combined.empty())
                combined.AppendData(", ");
            combined.AppendData(value);
        };
        if(primaryVary)
            appendVaryValue(*primaryVary);
        if(additionalVary)
        {
            for(const auto &value : *additionalVary)
                appendVaryValue(value);
        }
        if(hasAcceptEncoding)
            return;

        combined.AppendData(", Accept-Encoding");
        response->SetHeader("Vary", combined);
    }
}

CoTask<void> HttpServer::_HandleRequest(SmartPtr<HttpSessionContext, AutoDelMethods::Release> context, HttpRequest *request, HttpResponse *response)
{
    const Int32 method = request->GetMethod();
    const LibString &path = request->GetPath();
    IDelegate<CoTask<void>, HttpRequest *, HttpResponse *> *handler = _FindRoute(method, path);

    if(!handler)
    {
        // 路径存在但方法不匹配 → 405 + Allow
        static const Int32 knownMethods[] =
        {
            HttpMethodType::Get, HttpMethodType::Post, HttpMethodType::Put, HttpMethodType::Patch,
            HttpMethodType::Delete, HttpMethodType::Head, HttpMethodType::Options
        };

        LibString allow;
        for(Int32 knownMethod : knownMethods)
        {
            if(_FindRoute(knownMethod, path) == NULL)
                continue;

            if(!allow.empty())
                allow.AppendData(",");
            allow.AppendData(HttpMethodType::ToString(knownMethod));
        }

        if(!allow.empty())
        {
            response->SetStatusCode(HttpStatusCode::MethodNotAllowed);
            response->SetHeader("Allow", allow);
            response->SetHeader("Content-Type", "text/plain; charset=utf-8");
            response->SetBody("405 Method Not Allowed");
        }
        else if(_notFoundHandler)
        {
            handler = _notFoundHandler;
        }
        else
        {
            response->SetStatusCode(HttpStatusCode::NotFound);
            response->SetHeader("Content-Type", "text/plain; charset=utf-8");
            response->SetBody("404 Not Found");
        }
    }

    if(handler)
        co_await handler->Invoke(request, response);

    if(context->_handlerTimer)
    {
        context->_handlerTimer->Cancel();
        LibTimer::DeleteThreadLocal_LibTimer(context->_handlerTimer);
        context->_handlerTimer = NULL;
    }

    if(context->_timedOut)
    {
        // 会话已由超时逻辑回 504 并关闭, handler 的结果直接丢弃
        context->_drainResponseBeforeClose = false;
        _ReleaseRequest(context, request);
        response->Release();
        context->_handling = false;
        if(_inFlightHandlers > 0)
            --_inFlightHandlers;
        co_return;
    }

    // owner 只快照 Accept-Encoding 与阈值, 压缩和 Vary 修改在 I/O 序列化线程执行
    if((_responseGzipMinBytes > 0) && !context->_closed)
        response->SetAutoGzip(_responseGzipMinBytes, AcceptsGzip(request));

    const bool responseAllowsKeepAlive = response->GetHeader("connection") ? response->IsKeepAlive() : true;
    const bool keepAlive = request->IsKeepAlive() && responseAllowsKeepAlive && !context->_closed && !_closing;
    response->SetKeepAlive(keepAlive);
    response->SetSuppressBody(request->GetMethod() == HttpMethodType::Head);
    
    auto bridge = GetComp<HttpSessionBridge>();
    bool sendOk = true;
    if(!context->_closed || context->_drainResponseBeforeClose)
    {
        // 队列超限不吞掉当前已接受请求的响应; 响应入队后再走既有有序关闭流程
        sendOk = bridge->SendHttpMsg(context->_sessionId, response);
        if(sendOk)
            context->_nextFinalResponseSequence = std::max(context->_nextFinalResponseSequence, request->GetRequestSequence() + 1);
        response = NULL;
    }
    context->_drainResponseBeforeClose = false;
    _ReleaseRequest(context, request);
    if(response)
        response->Release();
    if(!keepAlive || !sendOk)
    {
        // Connection: close 或发送失败都停止后续 pipelined 请求, 不等待异步销毁事件
        context->_closed = true;
        if(_closing)
            bridge->CloseSessionGracefully(context->_sessionId, _closeCheckIntervalMs, _closeMaxWaitMs);
        else if(sendOk)
            // 正常响应先入队, 再由 graceful drain 按实际发送进度关闭; 1ms检查替代固定100ms驻留
            bridge->CloseSessionGracefully(context->_sessionId, 1, _closeMaxWaitMs);
        else
            // 发送失败不能假设响应已入队, 保留独立的延迟兜底关闭路径
            bridge->CloseSession(context->_sessionId, 100);
    }
    else
    {
        _FlushPendingContinues(context);
    }
    _FinishRequest(context);
    if(_inFlightHandlers > 0)
        --_inFlightHandlers;
    co_return;
}


void HttpServer::_ReleaseRequest(SmartPtr<HttpSessionContext, AutoDelMethods::Release> context, HttpRequest *request)
{
    (void)context;
    if(request)
        request->Release();
}

void HttpServer::_FinishRequest(SmartPtr<HttpSessionContext, AutoDelMethods::Release> context)
{
    context->_handling = false;
    if(context->_closed)
        return;
    
    _StartNext(context);
}

IDelegate<CoTask<void>, HttpRequest *, HttpResponse *> *HttpServer::_FindRoute(Int32 method, const LibString &path) const
{
    auto methodIter = _routes.find(method);
    if(methodIter != _routes.end())
    {
        auto iter = methodIter->second.find(path);
        if(iter != methodIter->second.end())
            return iter->second;
    }

    // 前缀路由: 取最长命中
    IDelegate<CoTask<void>, HttpRequest *, HttpResponse *> *handler = NULL;
    UInt64 bestPrefixLen = 0;
    for(const auto &route : _wildcardRoutes)
    {
        if((route._method != method) || (route._prefix.size() < bestPrefixLen))
            continue;
        if(path.compare(0, route._prefix.size(), route._prefix) != 0)
            continue;
        handler = route._handler;
        bestPrefixLen = route._prefix.size();
    }
    return handler;
}

Int32 HttpServer::_OnHostWillStart()
{
    return Status::Success;
}

Int32 HttpServer::_OnHostStart()
{
    // Host 启动时 bridge 已完成 Init 并注册 SESSION_CREATED; EventManager 按注册顺序派发,
    // 因而 server 拒绝超限会话时 CloseSession 一定能查到 bridge 的 HttpSessionInfo
    auto eventMgr = _ownerPoller->GetEventManager();
    _sessionCreatedListenerStub = eventMgr->AddListener(EventEnums::SESSION_CREATED, this, &HttpServer::_OnSessionCreatedEv);
    return Status::Success;
}

void HttpServer::_OnHostBeforeCompsWillClose()
{
}

void HttpServer::_OnHostWillClose()
{
}

void HttpServer::_OnHostBeforeCompsClose()
{
}

void HttpServer::_OnHostClose()
{
}

KERNEL_END
