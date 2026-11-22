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
 * Author: CrystalNet
 * Description: 多监听协程HTTP服务器实现
*/

#include <pch.h>
#include <OptionComp/Http/Impl/HttpService.h>
#include <kernel/comp/Coroutines/Runner.h>
#include <kernel/comp/Utils/RttiUtil.h>
#include <kernel/comp/Log/log.h>

KERNEL_BEGIN

HttpService::HttpService()
    :IHttpService(KERNEL_NS::RttiUtil::GetTypeId<HttpService>())
    ,_runtime(new HttpRuntime(HttpStackMode::Server))
    ,_handlersReady(false)
    ,_closing(false)
    ,_notFoundHandler(NULL)
{
}

HttpService::~HttpService()
{
    Shutdown();
    for(auto &iter : _routes)
        iter.second->Release();
    _routes.clear();
    CRYSTAL_RELEASE_SAFE(_notFoundHandler);
    for(auto &iter : _sessions)
        CRYSTAL_DELETE(iter.second);
    _sessions.clear();
    CRYSTAL_DELETE(_runtime);
    _runtime = NULL;
}

void HttpService::Release()
{
    Shutdown();
    CRYSTAL_DELETE(this);
}

CoTask<HttpListenResult> HttpService::AddListen(const LibString &url)
{
    auto *pending = new HttpPendingListen();
    HttpListenRef pendingRef(pending);
    pending->_owner = this;
    Int32 err = _closing.load(std::memory_order_acquire) ? Status::Http_SessionClosed : HttpUrl::Parse(url, pending->_url, true);
    if(err == Status::Success)
        err = _runtime->Start();
    if((err == Status::Success) && pending->_url._isTls)
        err = _runtime->EnsureTlsReady();
    if(err == Status::Success)
        _EnsureHandlers();

    if(err != Status::Success)
    {
        pending->Complete(err, std::vector<UInt64>());
        pending->Release();
        return _WaitListen(std::move(pendingRef));
    }

    const bool posted = _runtime->Post([this, pending]() mutable
    {
        _pendingListens.insert(pending);
        RunRightNow([runtime = _runtime, pending]() -> CoTask<void>
        {
            co_await _DriveListen(runtime, pending);
        });
    });
    if(!posted)
    {
        pending->Complete(Status::PollerFail, std::vector<UInt64>());
        pending->Release();
    }
    return _WaitListen(std::move(pendingRef));
}

void HttpService::Route(Int32 method, const LibString &path, Handler *handler)
{
    if(!handler)
        return;
    const LibString key = _MakeRouteKey(method, path);
    auto iter = _routes.find(key);
    if(iter != _routes.end())
    {
        iter->second->Release();
        iter->second = handler;
    }
    else
    {
        _routes[key] = handler;
    }
}

void HttpService::SetNotFoundHandler(Handler *handler)
{
    CRYSTAL_RELEASE_SAFE(_notFoundHandler);
    _notFoundHandler = handler;
}

void HttpService::SetTlsCert(const LibString &certFile, const LibString &keyFile)
{
    _runtime->ConfigureServerTls(certFile, keyFile);
}

void HttpService::SetMaxBodyBytes(UInt64 maxBodyBytes)
{
    _runtime->SetMaxBodyBytes(maxBodyBytes);
}

void HttpService::Shutdown()
{
    if(_closing.exchange(true, std::memory_order_acq_rel))
        return;
    if(_runtime && _runtime->GetBridgePoller())
    {
        _runtime->InvokeSync([this]()
        {
            for(auto *pending : _pendingListens)
                pending->Complete(Status::Http_SessionClosed, std::vector<UInt64>());
            auto *bridge = _runtime->GetBridge();
            for(auto sessionId : _listenSessionIds)
                bridge->CloseSession(sessionId);
            for(auto &iter : _sessions)
            {
                auto *context = iter.second;
                context->_closed = true;
                bridge->CloseSession(context->_sessionId);
            }
        });
    }
    if(_runtime)
        _runtime->Close();
}

CoTask<HttpListenResult> HttpService::_WaitListen(HttpListenRef pendingRef)
{
    auto *pending = pendingRef.Get();
    if(!pending)
    {
        HttpListenResult result;
        result._errCode = Status::ParamError;
        co_return result;
    }
    if(pending->IsCompleted())
        co_return std::move(pending->_result);
    auto *poller = TlsUtil::GetPoller();
    if(!poller)
    {
        HttpListenResult result;
        result._errCode = Status::PollerFail;
        co_return result;
    }

    auto *locker = CoLocker::NewThreadLocal_CoLocker();
    pending->_waitLck.Lock();
    if(pending->IsCompleted())
    {
        pending->_waitLck.Unlock();
        locker->Release();
        co_return std::move(pending->_result);
    }
    pending->_waitLocker = locker;
    pending->_waitLck.Unlock();

    if(!pending->IsCompleted())
    {
        const Int32 waitErr = co_await locker->TimeWait(TimeSlice::FromSeconds(30));
        if((waitErr != Status::Success) && !pending->IsCompleted())
        {
            pending->_waitLck.Lock();
            pending->_waitLocker = NULL;
            pending->_waitLck.Unlock();
            locker->Release();
            HttpListenResult result;
            result._errCode = waitErr;
            co_return result;
        }
    }
    pending->_waitLck.Lock();
    pending->_waitLocker = NULL;
    pending->_waitLck.Unlock();
    locker->Release();
    co_return std::move(pending->_result);
}

CoTask<void> HttpService::_DriveListen(HttpRuntime *runtime, HttpPendingListen *pending)
{
    auto result = co_await runtime->GetBridge()->AddTcpListen(pending->_url._isTls ? HttpProtocolStackType::HTTPS : HttpProtocolStackType::HTTP
        , pending->_url._port, pending->_url._host, 1, PacketOptions());
    if(!pending->IsCompleted())
        pending->Complete(result._errCode, result._sessionIds);

    auto *service = pending->_owner;
    if(result._errCode == Status::Success)
    {
        if(!service->_closing.load(std::memory_order_acquire))
        {
            service->_listenSessionIds.insert(result._sessionIds.begin(), result._sessionIds.end());
        }
        else
        {
            for(auto sessionId : result._sessionIds)
                runtime->GetBridge()->CloseSession(sessionId);
        }
    }
    service->_pendingListens.erase(pending);
    pending->Release();
    co_return;
}

CoTask<void> HttpService::_HandleRequest(HttpSessionContext *context, HttpRequest *request, HttpResponse *response)
{
    auto iter = _routes.find(_MakeRouteKey(request->GetMethod(), request->GetPath()));
    auto *handler = iter == _routes.end() ? _notFoundHandler : iter->second;
    if(handler)
    {
        co_await handler->Invoke(request, response);
    }
    else
    {
        response->SetStatusCode(HttpStatusCode::NotFound);
        response->SetHeader("Content-Type", "text/plain; charset=utf-8");
        response->SetBody("404 Not Found");
    }

    const bool keepAlive = request->IsKeepAlive() && response->IsKeepAlive() && !context->_closed;
    response->SetKeepAlive(keepAlive);
    response->SetSuppressBody(request->GetMethod() == HttpMethodType::Head);
    if(!context->_closed)
    {
        _runtime->GetBridge()->SendMessage(context->_sessionId, response);
        response = NULL;
    }
    request->Release();
    if(response)
        response->Release();
    if(!keepAlive)
        _runtime->GetBridge()->CloseSession(context->_sessionId, 100);
    _FinishRequest(context);
    co_return;
}

void HttpService::_EnsureHandlers()
{
    if(_handlersReady)
        return;
    _handlersReady = true;
    auto *bridge = _runtime->GetBridge();
    auto created = [this](SessionCreatedEvent *event)
    {
        _OnSessionCreated(event);
    };
    bridge->SetSessionCreatedHandler(KERNEL_CREATE_CLOSURE_DELEGATE(created, void, SessionCreatedEvent *));
    auto destroyed = [this](UInt64 sessionId, Int32 closeReason)
    {
        _OnSessionDestroy(sessionId, closeReason);
    };
    bridge->SetSessionDestroyHandler(KERNEL_CREATE_CLOSURE_DELEGATE(destroyed, void, UInt64, Int32));
    auto request = [this](UInt64 sessionId, HttpRequest *req)
    {
        _OnRequest(sessionId, req);
    };
    bridge->SetRequestHandler(KERNEL_CREATE_CLOSURE_DELEGATE(request, void, UInt64, HttpRequest *));
}

void HttpService::_OnSessionCreated(SessionCreatedEvent *created)
{
    if(created->_isLinker || created->_isFromConnect)
        return;
    auto *context = new HttpSessionContext();
    context->_sessionId = created->_sessionId;
    context->_pollerId = created->_sessionPollerId;
    _sessions[context->_sessionId] = context;
}

void HttpService::_OnSessionDestroy(UInt64 sessionId, Int32 closeReason)
{
    (void)closeReason;
    _listenSessionIds.erase(sessionId);
    auto iter = _sessions.find(sessionId);
    if(iter == _sessions.end())
        return;
    auto *context = iter->second;
    _sessions.erase(iter);
    context->_closed = true;
    if(!context->_handling)
        CRYSTAL_DELETE(context);
}

void HttpService::_OnRequest(UInt64 sessionId, HttpRequest *request)
{
    auto iter = _sessions.find(sessionId);
    if(iter == _sessions.end())
    {
        request->Release();
        return;
    }
    auto *context = iter->second;
    if(context->_closed || (context->_requests.size() >= 128))
    {
        request->Release();
        if(!context->_closed)
            _runtime->GetBridge()->CloseSession(sessionId);
        return;
    }
    context->_requests.push_back(request);
    _StartNext(context);
}

void HttpService::_StartNext(HttpSessionContext *context)
{
    if(context->_handling || context->_closed || context->_requests.empty())
        return;
    auto *request = context->_requests.front();
    context->_requests.pop_front();
    context->_handling = true;
    auto *response = new HttpResponse();
    RunRightNow([this, context, request, response]() -> CoTask<void>
    {
        co_await _HandleRequest(context, request, response);
    });
}

void HttpService::_FinishRequest(HttpSessionContext *context)
{
    context->_handling = false;
    if(context->_closed)
    {
        CRYSTAL_DELETE(context);
        return;
    }
    _StartNext(context);
}

LibString HttpService::_MakeRouteKey(Int32 method, const LibString &path) const
{
    return LibString().AppendFormat("%d %s", method, path.c_str());
}

KERNEL_END
