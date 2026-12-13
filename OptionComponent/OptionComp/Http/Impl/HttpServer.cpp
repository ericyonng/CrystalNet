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

#include "service/common/EventParams.h"

KERNEL_BEGIN
    HttpServer::HttpServer()
    :IHttpServer(KERNEL_NS::RttiUtil::GetTypeId<HttpServer>())
    ,_ownerPoller(NULL)
{
    
}

HttpServer::~HttpServer()
{
    if (_tlsContext)
    {
        HttpTlsContext::DeleteThreadLocal_HttpTlsContext(_tlsContext);
        _tlsContext = NULL;
    }
    
    ContainerUtil::DelContainer2(_routes);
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

    if (listenUrl._isTls)
    {
        if (!_tlsContext)
        {
            CLOG_ERROR("add listen a https url:%s %s:%hu, have no tls context", listenUrl._host.c_str(), listenUrl._path.c_str(), listenUrl._port);
            result._errCode = Status::Http_HaveNoTlsContexts;
            co_return result;
        }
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
        CLOG_INFO("Add listen success url:%s", url.c_str());
        co_return std::move(pending->_result);
    }
    
    // pending没完成即使被唤醒也是超时
    result._errCode = err == Status::Success ? Status::CoTaskTimeout : err;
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
    _pendingListens.erase(pending);
    
    pending->Complete(errCode, sessionIds);
}

void HttpServer::_OnSessionCreatedEv(LibEvent *ev)
{
    auto sessionId = ev->GetParam(EventParams::SESSION_ID).AsUInt64();
    auto pollerId = ev->GetParam(EventParams::SESSION_POLLER_ID).AsUInt64();
    auto protocolType = ev->GetParam(EventParams::PROTOCOL_TYPE).AsInt32();
    auto isFromConnect = ev->GetParam(EventParams::IS_FROM_CONNECT).AsBool();
    auto isLinker = ev->GetParam(EventParams::IS_LINKER).AsBool();

    if(isLinker || isFromConnect)
        return;
        
    if(_closing)
    {
        auto bridge = GetComp<HttpSessionBridge>();
        bridge->CloseSession(sessionId);
        return;
    }
    
    SmartPtr<HttpSessionContext, AutoDelMethods::Release> context = HttpSessionContext::NewThreadLocal_HttpSessionContext();
    context->_sessionId = sessionId;
    context->_pollerId = pollerId;
    _sessions[context->_sessionId] = context;
        
    CLOG_INFO("http session created session id:%llu, poller id:%llu");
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
    if (_notFoundHandler)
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

void HttpServer::Shutdown()
{
    if(_closing)
        return;
    _closing = true;

    const std::vector<SmartPtr<HttpPendingListen, AutoDelMethods::Release>> pendings(_pendingListens.begin(), _pendingListens.end());
    for(auto &pending : pendings)
        _CompleteListen(pending, Status::Http_SessionClosed, std::vector<UInt64>());

    auto bridge = GetComp<HttpSessionBridge>();
    if(bridge)
        bridge->CloseAllSessions(true, _closeCheckIntervalMs, _closeMaxWaitMs);
}

bool HttpServer::IsReadyExit() const
{
    return _sessions.empty() && _pendingListens.empty() && _listenSessionIds.empty();
}

Int32 HttpServer::GetLiveCountForTest() const
{
    return static_cast<Int32>(_sessions.size() + _listenSessionIds.size());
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
    
    if (_certFile.empty() || _keyFile.empty())
    {
        CLOG_ERROR("http lack cert/key file");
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
    bridge->SetPoller(_ownerPoller);
    bridge->SetMaxBodyBytes(_maxBodyBytes);
    bridge->SetMode(HttpStackMode::Server);
    
    if (_tlsContext)
    {
        bridge->SetTlsContext(_tlsContext);
    }
    
    // 会话创建
    auto eventMgr = _ownerPoller->GetEventManager();
    eventMgr->AddListener(EventEnums::SESSION_CREATED, this, &HttpServer::_OnSessionCreatedEv);
    eventMgr->AddListener(EventEnums::SESSION_WILL_DESTROY, this, &HttpServer::_OnSessionDestroyEv);

    // 处理请求
    auto request = [this](UInt64 sessionId, HttpRequest *req)
    {
        _OnRequest(sessionId, req);
    };
    bridge->SetRequestHandler(KERNEL_CREATE_CLOSURE_DELEGATE(request, void, UInt64, HttpRequest *));
    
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
    RunRightNow([this, context, request, response]() -> CoTask<void>
    {
        co_await _HandleRequest(context, request, response);
    });
}


CoTask<void> HttpServer::_HandleRequest(SmartPtr<HttpSessionContext, AutoDelMethods::Release> context, HttpRequest *request, HttpResponse *response)
{
    auto iter = _routes.find(_MakeRouteKey(request->GetMethod(), request->GetPath()));
    auto *handler = iter == _routes.end() ? _notFoundHandler : iter->second;
    if(handler)
        co_await handler->Invoke(request, response);
    else
    {
        response->SetStatusCode(HttpStatusCode::NotFound);
        response->SetHeader("Content-Type", "text/plain; charset=utf-8");
        response->SetBody("404 Not Found");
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
    co_return;
}


void HttpServer::_FinishRequest(SmartPtr<HttpSessionContext, AutoDelMethods::Release> context)
{
    context->_handling = false;
    if(context->_closed)
        return;
    
    _StartNext(context);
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
