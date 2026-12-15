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
#include <kernel/comp/Timer/LibTimer.h>
#include <OptionComp/Http/Impl/HttpGzip.h>

#include "service/common/EventParams.h"

KERNEL_BEGIN
    HttpServer::HttpServer()
    :IHttpServer(KERNEL_NS::RttiUtil::GetTypeId<HttpServer>())
    ,_ownerPoller(NULL)
{
    
}

HttpServer::~HttpServer()
{
    // 契约要求先 Shutdown 再 Release; 漏调时这里兜底发起关闭(不等会话结束)
    if(!_closing)
    {
        CLOG_WARN("http server release without shutdown, will shutdown now");
        Shutdown();
    }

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
    
    ContainerUtil::DelContainer2(_routes);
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
    
    PostCaller([this, pending]()->CoTask<>
    {
        co_await _DriveListen(pending);
    });
    
    // 等待监听成功
    err = Status::Success;
    if (!pending->IsCompleted() && pending->_resultLocker)
        err = co_await pending->_resultLocker->TimeWait(TimeSlice::FromSeconds(30));
    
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
    auto result = co_await bridge->AddTcpListen(pending->_url._isTls ? HttpProtocolStackType::HTTPS : HttpProtocolStackType::HTTP
        , pending->_url._port, pending->_url._host, 1, PacketOptions());
    
    if(result._errCode == Status::Success)
    {
        if(!_closing)
            _listenSessionIds.insert(result._sessionIds.begin(), result._sessionIds.end());
        else
        {
            for(auto sessionId : result._sessionIds)
                bridge->CloseSession(sessionId);
        }
    }
    
    if(!pending->IsCompleted())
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
        
    CLOG_INFO("http session created session id:%llu, poller id:%llu", sessionId, pollerId);
}

void HttpServer::_OnSessionDestroyEv(LibEvent *ev)
{
    auto sessionId = ev->GetParam(EventParams::SESSION_ID).AsUInt64();
    auto closeReason = ev->GetParam(EventParams::SESSION_CLOSE_REASON).AsInt32();

    _listenSessionIds.erase(sessionId);
    auto iter = _sessions.find(sessionId);
    if(iter == _sessions.end())
        return;
        
    auto context = iter->second;
    _sessions.erase(iter);
    context->_closed = true;
    CLOG_INFO("http session destroyed session: sessionId%llu, closeReason:%d", sessionId, closeReason);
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

    const LibString key = _MakeRouteKey(method, path);
    auto iter = _routes.find(key);
    if(iter != _routes.end())
    {
        CLOG_WARN("route key:%s remove old handler:%s to new handler:%s", key.c_str(), iter->second->GetCallbackRtti().c_str(), handler->GetCallbackRtti().c_str());
        iter->second->Release();
        iter->second = handler;
    }
    else
        _routes[key] = handler;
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

void HttpServer::SetReadTimeout(Int64 headerTimeoutMs, Int64 bodyTimeoutMs)
{
    _readHeaderTimeoutMs = headerTimeoutMs;
    _readBodyTimeoutMs = bodyTimeoutMs;
    auto bridge = GetComp<HttpSessionBridge>();
    if(LIKELY(bridge))
        bridge->SetReadTimeout(_readHeaderTimeoutMs, _readBodyTimeoutMs);
}

void HttpServer::SetMaxSessionCount(Int32 maxSessionCount)
{
    _maxSessionCount = (maxSessionCount > 0) ? maxSessionCount : 0;
}

void HttpServer::SetIdleTimeout(Int64 idleTimeoutMs)
{
    _idleTimeoutMs = (idleTimeoutMs > 0) ? idleTimeoutMs : 0;
    auto bridge = GetComp<HttpSessionBridge>();
    if(LIKELY(bridge))
        bridge->SetIdleTimeout(_idleTimeoutMs);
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

    // 只发起关闭, _sessions 由 SESSION_WILL_DESTROY 事件摘除, IsReadyExit 负责拖住外部
    auto bridge = GetComp<HttpSessionBridge>();
    if(bridge)
        bridge->CloseAllSessions(true, _closeCheckIntervalMs, _closeMaxWaitMs);
}

bool HttpServer::IsReadyExit() const
{
    // 严格口径: 必须先 Shutdown, 且所有会话/监听/未决监听/在跑 handler 都结束, bridge 里也不再有存活会话
    if(!_closing)
        return false;

    if(!_sessions.empty() || !_listenSessionIds.empty() || !_pendingListens.empty())
        return false;

    if(_inFlightHandlers != 0)
        return false;

    const auto *bridge = GetComp<HttpSessionBridge>();
    return bridge ? (bridge->GetLiveSessionCount() == 0) : true;
}

Int32 HttpServer::GetLiveCountForTest() const
{
    return static_cast<Int32>(_sessions.size() + _listenSessionIds.size() + _inFlightHandlers);
}
void HttpServer::SetGracefulCloseTimingForTest(Int64 checkIntervalMs, Int64 maxWaitMs)
{
    _closeCheckIntervalMs = checkIntervalMs;
    _closeMaxWaitMs = maxWaitMs;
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
    bridge->SetReadTimeout(_readHeaderTimeoutMs, _readBodyTimeoutMs);
    bridge->SetIdleTimeout(_idleTimeoutMs);
    bridge->SetMode(HttpStackMode::Server);
    
    if (_tlsContext)
    {
        bridge->SetTlsContext(_tlsContext);
    }
    
    // 会话创建
    auto eventMgr = _ownerPoller->GetEventManager();
    _sessionCreatedListenerStub = eventMgr->AddListener(EventEnums::SESSION_CREATED, this, &HttpServer::_OnSessionCreatedEv);
    _sessionWillDestroyListenerStub = eventMgr->AddListener(EventEnums::SESSION_WILL_DESTROY, this, &HttpServer::_OnSessionDestroyEv);

    // 处理请求
    auto request = [this](UInt64 sessionId, HttpRequest *req)
    {
        _OnRequest(sessionId, req);
    };
    bridge->SetRequestHandler(KERNEL_CREATE_CLOSURE_DELEGATE(request, void, UInt64, HttpRequest *));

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
        // 队列数量超量了, 认定为异常连接, 直接close
        request->Release();
        if(!context->_closed)
            bridge->CloseSession(sessionId);
        return;
    }
    context->_requests.push_back(request);
    _StartNext(context);
}


void HttpServer::_StartNext(SmartPtr<HttpSessionContext, AutoDelMethods::Release> context)
{
    if(_closing || context->_handling || context->_closed || 
        context->_requests.empty())
        return;
    
    auto *request = context->_requests.front();
    context->_requests.pop_front();
    context->_handling = true;
    auto *response = HttpResponse::NewThreadLocal_HttpResponse();
    // 记录在跑的处理协程, 供 IsReadyExit 判断是否可以安全释放
    ++_inFlightHandlers;
    context->_timedOut = false;

    auto *bridge = GetComp<HttpSessionBridge>();
    // 请求处理期间暂停读/空闲计时, 避免慢 handler 被会话超时提前关掉
    if(bridge)
        bridge->PauseSessionReadTimeout(context->_sessionId);

    // handler 执行超时: 回 504 并关闭会话; handler 协程无法强杀, 其结果丢弃
    if(_handlerTimeoutMs > 0)
    {
        auto *timer = LibTimer::NewThreadLocal_LibTimer(_ownerPoller->GetTimerMgr());
        if(LIKELY(timer))
        {
            timer->SetTimeOutHandler([this, context, timer](LibTimer *) mutable
            {
                if(context->_handlerTimer == timer)
                    context->_handlerTimer = NULL;

                if(context->_timedOut || context->_closed || !context->_handling)
                {
                    LibTimer::DeleteThreadLocal_LibTimer(timer);
                    return;
                }

                context->_timedOut = true;
                CLOG_WARN("http handler timeout session:%llu", context->_sessionId);

                auto *timeoutRes = HttpResponse::NewThreadLocal_HttpResponse();
                timeoutRes->SetStatusCode(HttpStatusCode::GatewayTimeout);
                timeoutRes->SetHeader("Content-Type", "text/plain; charset=utf-8");
                timeoutRes->SetBody("504 Gateway Timeout");
                timeoutRes->SetKeepAlive(false);

                auto *bridge = GetComp<HttpSessionBridge>();
                if(bridge)
                {
                    bridge->SendHttpMsg(context->_sessionId, timeoutRes);
                    bridge->CloseSession(context->_sessionId);
                }
                else
                {
                    timeoutRes->Release();
                }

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

    // 解析 Accept-Encoding, 判断是否允许 gzip(q=0 视为拒绝; * 视为允许)
    bool AcceptsGzip(const LibString *acceptEncoding)
    {
        if(!acceptEncoding)
            return false;

        const LibString value = acceptEncoding->tolower();
        UInt64 pos = 0;
        while(pos < value.size())
        {
            const auto commaPos = value.find(',', pos);
            LibString token = (commaPos == LibString::npos) ? value.substr(pos) : value.substr(pos, commaPos - pos);
            pos = (commaPos == LibString::npos) ? value.size() : (commaPos + 1);

            token = TrimOws(token);
            const auto semiPos = token.find(';');
            const LibString coding = (semiPos == LibString::npos) ? token : TrimOws(token.substr(0, semiPos));
            if((coding != "gzip") && (coding != "*"))
                continue;

            if(semiPos == LibString::npos)
                return true;

            const LibString param = token.substr(semiPos + 1);
            const auto qPos = param.find("q=");
            if(qPos == LibString::npos)
                return true;

            const LibString qValue = TrimOws(param.substr(qPos + 2));
            bool qZero = !qValue.empty();
            for(UInt64 idx = 0; idx < qValue.size(); ++idx)
            {
                const char ch = qValue[idx];
                if((ch == '.') || (ch == ' '))
                    continue;
                if(ch != '0')
                {
                    qZero = false;
                    break;
                }
            }
            return !qZero;
        }
        return false;
    }

    void AddVaryAcceptEncoding(HttpResponse *response)
    {
        if(auto *vary = response->GetHeader("vary"))
        {
            if(vary->tolower().find("accept-encoding") != LibString::npos)
                return;
            response->SetHeader("Vary", LibString().AppendFormat("%s, Accept-Encoding", vary->c_str()));
            return;
        }
        response->SetHeader("Vary", "Accept-Encoding");
    }
}

CoTask<void> HttpServer::_HandleRequest(SmartPtr<HttpSessionContext, AutoDelMethods::Release> context, HttpRequest *request, HttpResponse *response)
{
    const Int32 method = request->GetMethod();
    const LibString &path = request->GetPath();
    IDelegate<CoTask<void>, HttpRequest *, HttpResponse *> *handler = NULL;

    auto iter = _routes.find(_MakeRouteKey(method, path));
    if(iter != _routes.end())
    {
        handler = iter->second;
    }
    else
    {
        // 前缀路由: 取最长命中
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
    }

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
            if(_routes.find(_MakeRouteKey(knownMethod, path)) == _routes.end())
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
        request->Release();
        response->Release();
        context->_handling = false;
        if(_inFlightHandlers > 0)
            --_inFlightHandlers;
        co_return;
    }

    // 自动 gzip: 业务未设 Content-Encoding、非 chunked/流式、状态允许 body、超过阈值且客户端接受 gzip
    if((_responseGzipMinBytes > 0) && !context->_closed && !context->_timedOut
        && (response->GetBodyStream() == NULL) && !response->IsChunked()
        && (response->GetHeader("content-encoding") == NULL)
        && (response->GetStatusCode() == HttpStatusCode::Ok)
        && (response->GetBody().size() >= _responseGzipMinBytes))
    {
        if(AcceptsGzip(request->GetHeader("accept-encoding")))
        {
            LibString compressed;
            if(HttpGzip::Compress(response->GetBody(), compressed))
            {
                response->SetBody(compressed);
                response->SetHeader("Content-Encoding", "gzip");
                response->RemoveHeader("content-length");
                AddVaryAcceptEncoding(response);
            }
            else
            {
                CLOG_WARN("auto gzip response fail session:%llu", context->_sessionId);
            }
        }
    }

    const bool keepAlive = request->IsKeepAlive() && response->IsKeepAlive() && !context->_closed && !_closing;
    response->SetKeepAlive(keepAlive);
    response->SetSuppressBody(request->GetMethod() == HttpMethodType::Head);
    
    auto bridge = GetComp<HttpSessionBridge>();
    if(!context->_closed)
    {
        bridge->SendHttpMsg(context->_sessionId, response);
        response = NULL;
    }
    request->Release();
    if(response)
        response->Release();
    if(!keepAlive)
    {
        if(_closing)
            bridge->CloseSessionGracefully(context->_sessionId, _closeCheckIntervalMs, _closeMaxWaitMs);
        else
            bridge->CloseSession(context->_sessionId, 100);
    }
    _FinishRequest(context);
    if(_inFlightHandlers > 0)
        --_inFlightHandlers;
    co_return;
}


void HttpServer::_FinishRequest(SmartPtr<HttpSessionContext, AutoDelMethods::Release> context)
{
    context->_handling = false;
    if(context->_closed)
        return;
    
    _StartNext(context);

    // 没有待处理请求时开始 keep-alive 空闲计时
    if(!context->_handling && !context->_closed)
    {
        auto bridge = GetComp<HttpSessionBridge>();
        if(bridge)
            bridge->ResumeSessionIdleTimeout(context->_sessionId);
    }
}

LibString HttpServer::_MakeRouteKey(Int32 method, const LibString &path) const
{
    return LibString().AppendFormat("%d %s", method, path.c_str());
}

Int32 HttpServer::_OnHostWillStart()
{
    return Status::Success;
}

Int32 HttpServer::_OnHostStart()
{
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
