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
 * Description: HTTP外部网络环境与延迟存活上下文实现
*/

#include <pch.h>
#include <OptionComp/Http/Impl/HttpRuntime.h>
#include <kernel/comp/NetEngine/Poller/impl/Tcp/TcpPollerMgr.h>
#include <kernel/comp/Coroutines/Runner.h>
#include <kernel/comp/Utils/TlsUtil.h>
#include <kernel/comp/Log/log.h>
#include <algorithm>

KERNEL_BEGIN

#ifdef ENABLE_TEST_SERVICE
namespace
{
std::atomic<Int32> g_httpRuntimeLiveCount{0};
}
#endif

HttpRuntime::HttpRuntime(Int32 mode)
    :_mode(mode)
{
#ifdef ENABLE_TEST_SERVICE
    g_httpRuntimeLiveCount.fetch_add(1, std::memory_order_acq_rel);
#endif
}

HttpRuntime::~HttpRuntime()
{
    if(_bridge)
    {
        _bridge->ClearHandlers();
        _bridge->CloseProtocolStack();
        _bridge->WillClose();
        _bridge->Close();
        _bridge->Release();
        _bridge = NULL;
    }

    for(auto &iter : _routes)
        iter.second->Release();
    _routes.clear();
    CRYSTAL_RELEASE_SAFE(_notFoundHandler);
    for(auto &iter : _sessions)
        CRYSTAL_DELETE(iter.second);
    _sessions.clear();
    CRYSTAL_DELETE(_tlsContext);
    _tlsContext = NULL;
    _ownerPoller = NULL;
    _pollerMgr = NULL;
    _tcpPollerMgr = NULL;
#ifdef ENABLE_TEST_SERVICE
    g_httpRuntimeLiveCount.fetch_sub(1, std::memory_order_acq_rel);
#endif
}

void HttpRuntime::SetNetworkEnv(Poller *poller, IPollerMgr *pollerMgr)
{
    if(!poller || !pollerMgr)
    {
        CLOG_ERROR_GLOBAL(HttpRuntime, "http network env requires poller and pollerMgr");
        return;
    }
    if(TlsUtil::GetPoller() != poller)
    {
        CLOG_ERROR_GLOBAL(HttpRuntime, "http network env must be set on its owner poller");
        return;
    }
    if(_started || _closing)
    {
        CLOG_ERROR_GLOBAL(HttpRuntime, "http network env must be set before start or shutdown");
        return;
    }
    if(_ownerPoller || _pollerMgr)
    {
        if((_ownerPoller != poller) || (_pollerMgr != pollerMgr))
            CLOG_ERROR_GLOBAL(HttpRuntime, "http network env cannot be replaced");
        return;
    }
    _ownerPoller = poller;
    _pollerMgr = pollerMgr;
}

bool HttpRuntime::IsOwnerThread() const
{
    return !_ownerPoller || (_ownerPoller == TlsUtil::GetPoller());
}

bool HttpRuntime::IsClosing() const { return _closing; }
HttpSessionBridge *HttpRuntime::GetBridge() const { return _bridge; }
TcpPollerMgr *HttpRuntime::GetTcpPollerMgr() const { return _tcpPollerMgr; }

void HttpRuntime::Retain()
{
    ++_refs;
}

void HttpRuntime::Release()
{
    if(--_refs > 0 || _destroyScheduled)
        return;

    _destroyScheduled = true;
    if(!_ownerPoller)
    {
        CRYSTAL_DELETE(this);
        return;
    }

    auto action = [this]()
    {
        CRYSTAL_DELETE(this);
    };
    auto *event = ActionPollerEvent::New_ActionPollerEvent();
    event->_action = KERNEL_CREATE_CLOSURE_DELEGATE(action, void);
    if(!_ownerPoller->Push(event))
        CLOG_ERROR_GLOBAL(HttpRuntime, "post http runtime final release fail; owner poller exited before delayed cleanup completed");
}

void HttpRuntime::ReleaseFromIo()
{
    auto *owner = _ownerPoller;
    if(!owner)
    {
        CLOG_ERROR_GLOBAL(HttpRuntime, "http runtime io release requires an owner poller");
        return;
    }
    auto action = [this]()
    {
        Release();
    };
    auto *event = ActionPollerEvent::New_ActionPollerEvent();
    event->_action = KERNEL_CREATE_CLOSURE_DELEGATE(action, void);
    if(!owner->Push(event))
        CLOG_ERROR_GLOBAL(HttpRuntime, "owner poller exited before http runtime release confirmation");
}

#ifdef ENABLE_TEST_SERVICE
Int32 HttpRuntime::GetLiveCountForTest()
{
    return g_httpRuntimeLiveCount.load(std::memory_order_acquire);
}

void HttpRuntime::SetGracefulCloseTimingForTest(Int64 checkIntervalMs, Int64 maxWaitMs)
{
    _closeCheckIntervalMs = std::max<Int64>(1, checkIntervalMs);
    _closeMaxWaitMs = std::max<Int64>(_closeCheckIntervalMs, maxWaitMs);
}
#endif

Int32 HttpRuntime::Start()
{
    if(_started)
        return _closing ? Status::Error : Status::Success;
    if(!_ownerPoller || !_pollerMgr)
        return Status::ConfigError;
    if(!IsOwnerThread())
        return Status::PollerFail;

    auto *config = _pollerMgr->GetConfig();
    _tcpPollerMgr = _pollerMgr->GetComp<TcpPollerMgr>();
    if(!config || !_tcpPollerMgr)
        return Status::ConfigError;

    _bridge = new HttpSessionBridge(_mode);
    _bridge->SetRuntime(this);
    _bridge->SetPoller(_ownerPoller);
    _bridge->SetNetConfig(*config);
    _bridge->SetTcpPollerMgr(_tcpPollerMgr);
    _bridge->SetMaxBodyBytes(_maxBodyBytes);
    if(_tlsContext)
        _bridge->SetTlsContext(_tlsContext);

    Int32 err = _bridge->OnCreated();
    if(err == Status::Success)
        err = _bridge->Init();
    if(err == Status::Success)
        err = _bridge->Start();
    if(err != Status::Success)
    {
        CLOG_ERROR_GLOBAL(HttpRuntime, "start http bridge fail err:%d", err);
        _bridge->CloseProtocolStack();
        _bridge->WillClose();
        _bridge->Close();
        _bridge->Release();
        _bridge = NULL;
        _tcpPollerMgr = NULL;
        return err;
    }

    _started = true;
    return Status::Success;
}

Int32 HttpRuntime::EnsureTlsReady()
{
    if(!IsOwnerThread())
        return Status::PollerFail;
    if(_closing)
        return Status::Error;
    if(_tlsContext && _tlsContext->IsValid())
    {
        if(_bridge)
            _bridge->SetTlsContext(_tlsContext);
        return Status::Success;
    }

    _tlsContext = new HttpTlsContext();
    const Int32 err = _mode == HttpStackMode::Client
        ? _tlsContext->InitClient(_verifyPeer, _caFile)
        : _tlsContext->InitServer(_certFile, _keyFile);
    if(err != Status::Success)
    {
        CRYSTAL_DELETE(_tlsContext);
        _tlsContext = NULL;
        return err;
    }
    if(_bridge)
        _bridge->SetTlsContext(_tlsContext);
    return Status::Success;
}

void HttpRuntime::SetBaseUrl(const LibString &url)
{
    _baseUrlErr = url.empty() ? Status::Http_BadUrl : HttpUrl::Parse(url, _baseUrl, false);
}

void HttpRuntime::SetTimeout(const TimeSlice &timeout)
{
    if(timeout.GetTotalMilliSeconds() > 0)
        _timeout = timeout;
}

void HttpRuntime::SetIpPreference(Int32 preference)
{
    if((preference < AddrIpConfig::Ipv6First) || (preference > AddrIpConfig::Ipv6Only))
    {
        CLOG_ERROR_GLOBAL(HttpRuntime, "invalid ip preference:%d, keep current:%d", preference, _ipPreference);
        return;
    }

    _ipPreference = preference;
}

void HttpRuntime::SetIpv4Only(bool enable)
{
    _ipPreference = enable ? static_cast<Int32>(AddrIpConfig::Ipv4Only) : static_cast<Int32>(AddrIpConfig::Ipv6First);
}

void HttpRuntime::ConfigureClientTls(bool verifyPeer, const LibString &caFile)
{
    _verifyPeer = verifyPeer;
    _caFile = caFile;
}

void HttpRuntime::ConfigureServerTls(const LibString &certFile, const LibString &keyFile)
{
    _certFile = certFile;
    _keyFile = keyFile;
}

void HttpRuntime::SetMaxBodyBytes(UInt64 maxBodyBytes)
{
    _maxBodyBytes = maxBodyBytes ? maxBodyBytes : HttpDefaultLimit::MAX_BODY_BYTES;
    if(_bridge)
        _bridge->SetMaxBodyBytes(_maxBodyBytes);
}

CoTask<HttpResult> HttpRuntime::Request(HttpRequest *req)
{
    if(!req)
        return MakeHttpResult<HttpResult>(no_wait_at_initial_suspend, Status::ParamError);
    if(!IsOwnerThread())
    {
        req->Release();
        return MakeHttpResult<HttpResult>(no_wait_at_initial_suspend, Status::PollerFail);
    }

    HttpUrl url;
    Int32 err = _closing ? Status::Http_SessionClosed : _ResolveRequestUrl(req, url);
    if(err == Status::Success)
        err = Start();
    if((err == Status::Success) && url._isTls)
        err = EnsureTlsReady();
    if(err == Status::Success)
        _EnsureHandlers();
    if(err != Status::Success)
    {
        req->Release();
        return MakeHttpResult<HttpResult>(no_wait_at_initial_suspend, err);
    }

    auto *pending = new HttpPendingRequest(this);
    pending->_request = req;
    pending->_url = url;
    pending->_timeout = _timeout;
    _active.insert(pending);
    pending->AddRef();
    pending->_timer = LibTimer::NewThreadLocal_LibTimer();
    pending->_timer->SetTimeOutHandler([this, pending](LibTimer *)
    {
        _CompleteRequest(pending, Status::CoTaskTimeout);
    });
    pending->_timer->Schedule(pending->_timeout);

    pending->AddRef();
    auto waitTask = WaitHttpResult<HttpResult>(no_wait_at_initial_suspend, pending, pending->_timeout);
    auto releaseWaiter = [pending]()
    {
        pending->Release();
    };
    waitTask.SetRelease(KERNEL_CREATE_CLOSURE_DELEGATE(releaseWaiter, void));
    waitTask.SetEnableSuspend(true);
    RunRightNow([this, pending]() -> CoTask<void>
    {
        co_await _DriveRequest(this, pending);
    });
    return waitTask;
}

void HttpRuntime::Shutdown()
{
    if(!IsOwnerThread())
    {
        CLOG_ERROR_GLOBAL(HttpRuntime, "http shutdown must run on owner poller");
        return;
    }
    if(_closing)
        return;
    _closing = true;

    if(_mode == HttpStackMode::Client)
    {
        const std::vector<HttpPendingRequest *> pendings(_active.begin(), _active.end());
        for(auto *pending : pendings)
            _CompleteRequest(pending, Status::Http_SessionClosed);
    }
    else
    {
        const std::vector<HttpPendingListen *> pendings(_pendingListens.begin(), _pendingListens.end());
        for(auto *pending : pendings)
            _CompleteListen(pending, Status::Http_SessionClosed, std::vector<UInt64>());
    }

    if(_bridge)
        _bridge->CloseAllSessions(true, _closeCheckIntervalMs, _closeMaxWaitMs);
}

CoTask<void> HttpRuntime::_DriveRequest(HttpRuntime *runtime, HttpPendingRequest *pending)
{
    auto *bridge = runtime->GetBridge();
    do
    {
        if(pending->IsCompleted())
            break;

        const Int64 timeoutMs = std::max<Int64>(1, std::min<Int64>(1000, pending->_timeout.GetTotalMilliSeconds()));
        auto targetAddr = pending->_url.MakeAddrConfig();
        targetAddr._ipPreference = static_cast<AddrIpConfig::IpPreference>(runtime->_ipPreference);
        auto connectResult = co_await bridge->AsyncConnect(targetAddr, pending->_url._port
            , pending->_url._isTls ? HttpProtocolStackType::HTTPS : HttpProtocolStackType::HTTP
            , AddrIpConfig(), 0, PacketOptions(), 0, timeoutMs, NULL);
        if(pending->IsCompleted())
        {
            if(connectResult._errCode == Status::Success)
                bridge->CloseSessionGracefully(connectResult._sessionId, runtime->_closeCheckIntervalMs, runtime->_closeMaxWaitMs);
            break;
        }
        if(connectResult._errCode != Status::Success)
        {
            runtime->_CompleteRequest(pending, connectResult._errCode);
            break;
        }

        pending->_sessionId = connectResult._sessionId;
        HttpSessionInfo info;
        if(!bridge->GetSessionInfo(connectResult._sessionId, info))
        {
            runtime->_CompleteRequest(pending, Status::Http_SessionClosed);
            break;
        }
        pending->_pollerId = info._pollerId;
        runtime->_sessionRefPending[pending->_sessionId] = pending;

        if(pending->_url._isTls)
        {
            pending->_handshakeLocker = CoLocker::NewThreadLocal_CoLocker();
            if(!bridge->StartTlsClient(pending->_sessionId, pending->_url._host))
            {
                runtime->_CompleteRequest(pending, Status::Http_TlsFail);
                break;
            }
            const Int32 waitErr = co_await pending->_handshakeLocker->Wait();
            if((waitErr != Status::Success) && !pending->IsCompleted())
                runtime->_CompleteRequest(pending, waitErr);
            if(pending->IsCompleted())
                break;
            if(pending->_handshakeErr != Status::Success)
            {
                runtime->_CompleteRequest(pending, pending->_handshakeErr);
                break;
            }
        }

        if(pending->IsCompleted())
            break;
        auto *request = pending->_request;
        pending->_request = NULL;
        if(!bridge->SendMessage(pending->_sessionId, request))
        {
            runtime->_CompleteRequest(pending, Status::Http_SessionClosed);
            break;
        }
        pending->_requestSent = true;
    } while(false);

    if(pending->_handshakeLocker)
    {
        pending->_handshakeLocker->Release();
        pending->_handshakeLocker = NULL;
    }
    pending->Release();
    co_return;
}

void HttpRuntime::_EnsureHandlers()
{
    if(_handlersReady)
        return;
    _handlersReady = true;

    auto created = [this](SessionCreatedEvent *event)
    {
        if(_mode == HttpStackMode::Server)
            _OnServiceSessionCreated(event);
    };
    _bridge->SetSessionCreatedHandler(KERNEL_CREATE_CLOSURE_DELEGATE(created, void, SessionCreatedEvent *));
    auto destroyed = [this](UInt64 sessionId, Int32 closeReason)
    {
        if(_mode == HttpStackMode::Client)
            _OnClientSessionDestroy(sessionId, closeReason);
        else
            _OnServiceSessionDestroy(sessionId, closeReason);
    };
    _bridge->SetSessionDestroyHandler(KERNEL_CREATE_CLOSURE_DELEGATE(destroyed, void, UInt64, Int32));

    if(_mode == HttpStackMode::Client)
    {
        auto response = [this](UInt64 sessionId, HttpResponse *res)
        {
            _OnResponse(sessionId, res);
        };
        _bridge->SetResponseHandler(KERNEL_CREATE_CLOSURE_DELEGATE(response, void, UInt64, HttpResponse *));
        auto tlsResult = [this](UInt64 sessionId, Int32 errCode)
        {
            _OnTlsResult(sessionId, errCode);
        };
        _bridge->SetTlsResultHandler(KERNEL_CREATE_CLOSURE_DELEGATE(tlsResult, void, UInt64, Int32));
        auto stackClose = [this](UInt64 sessionId, Int32 errCode)
        {
            _OnStackClosed(sessionId, errCode);
        };
        _bridge->SetStackCloseHandler(KERNEL_CREATE_CLOSURE_DELEGATE(stackClose, void, UInt64, Int32));
    }
    else
    {
        auto request = [this](UInt64 sessionId, HttpRequest *req)
        {
            _OnRequest(sessionId, req);
        };
        _bridge->SetRequestHandler(KERNEL_CREATE_CLOSURE_DELEGATE(request, void, UInt64, HttpRequest *));
    }
}

void HttpRuntime::_CompleteRequest(HttpPendingRequest *pending, Int32 errCode, const HttpResponse *response)
{
    if(!pending->Complete(errCode, response))
        return;
    if(pending->_timer)
    {
        pending->_timer->Cancel();
        LibTimer::DeleteThreadLocal_LibTimer(pending->_timer);
        pending->_timer = NULL;
    }
    if(pending->_handshakeLocker)
        pending->_handshakeLocker->Broadcast();
    if(pending->_sessionId)
    {
        _sessionRefPending.erase(pending->_sessionId);
        if(_closing)
            _bridge->CloseSessionGracefully(pending->_sessionId, _closeCheckIntervalMs, _closeMaxWaitMs);
        else
            _bridge->CloseSession(pending->_sessionId);
    }
    _active.erase(pending);
    pending->Release();
}

void HttpRuntime::_OnClientSessionDestroy(UInt64 sessionId, Int32 closeReason)
{
    auto iter = _sessionRefPending.find(sessionId);
    if(iter == _sessionRefPending.end())
        return;
    auto *pending = iter->second;
    pending->_closeReason = closeReason;
    if(!pending->_requestSent)
    {
        _sessionRefPending.erase(iter);
        pending->_sessionId = 0;
        _CompleteRequest(pending, Status::Http_SessionClosed);
    }
}

void HttpRuntime::_OnResponse(UInt64 sessionId, HttpResponse *response)
{
    auto iter = _sessionRefPending.find(sessionId);
    if(iter != _sessionRefPending.end())
        _CompleteRequest(iter->second, Status::Success, response);
    response->Release();
}

void HttpRuntime::_OnTlsResult(UInt64 sessionId, Int32 errCode)
{
    auto iter = _sessionRefPending.find(sessionId);
    if(iter == _sessionRefPending.end())
        return;
    auto *pending = iter->second;
    pending->_handshakeErr = errCode;
    if(errCode != Status::Success)
        _CompleteRequest(pending, errCode);
    else if(pending->_handshakeLocker)
        pending->_handshakeLocker->Broadcast();
}

void HttpRuntime::_OnStackClosed(UInt64 sessionId, Int32 errCode)
{
    (void)errCode;
    auto iter = _sessionRefPending.find(sessionId);
    if(iter != _sessionRefPending.end())
    {
        auto *pending = iter->second;
        _sessionRefPending.erase(iter);
        pending->_sessionId = 0;
        _CompleteRequest(pending, Status::Http_SessionClosed);
    }
}

Int32 HttpRuntime::_ResolveRequestUrl(HttpRequest *request, HttpUrl &out)
{
    if(!request)
        return Status::ParamError;
    const LibString &requestPath = request->GetPath();
    if(requestPath.find("://") != LibString::npos)
    {
        const Int32 err = HttpUrl::Parse(requestPath, out, false);
        if(err != Status::Success)
            return err;
        request->SetPath(out._path);
        request->SetQuery(out._query);
    }
    else
    {
        if(_baseUrlErr != Status::Success)
            return _baseUrlErr;
        out = _baseUrl;
        if(requestPath.empty())
        {
            request->SetPath(out._path);
            if(request->GetQuery().empty())
                request->SetQuery(out._query);
        }
        else if(requestPath[0] != '/')
        {
            LibString path = out._path;
            if(path.empty() || path.back() != '/')
                path.AppendData("/");
            path.AppendData(requestPath);
            request->SetPath(path);
        }
    }
    request->SetHeader("Host", out.MakeHostHeader());
    request->SetKeepAlive(false);
    return Status::Success;
}

CoTask<HttpListenResult> HttpRuntime::AddListen(const LibString &url)
{
    if(!IsOwnerThread())
        return MakeHttpResult<HttpListenResult>(no_wait_at_initial_suspend, Status::PollerFail);

    HttpUrl listenUrl;
    Int32 err = _closing ? Status::Http_SessionClosed : HttpUrl::Parse(url, listenUrl, true);
    if(err == Status::Success)
        err = Start();
    if((err == Status::Success) && listenUrl._isTls)
        err = EnsureTlsReady();
    if(err == Status::Success)
        _EnsureHandlers();
    if(err != Status::Success)
        return MakeHttpResult<HttpListenResult>(no_wait_at_initial_suspend, err);

    auto *pending = new HttpPendingListen(this);
    pending->_url = listenUrl;
    _pendingListens.insert(pending);
    pending->AddRef();
    pending->AddRef();
    auto waitTask = WaitHttpResult<HttpListenResult>(no_wait_at_initial_suspend, pending, TimeSlice::FromSeconds(30));
    auto releaseWaiter = [pending]()
    {
        pending->Release();
    };
    waitTask.SetRelease(KERNEL_CREATE_CLOSURE_DELEGATE(releaseWaiter, void));
    waitTask.SetEnableSuspend(true);
    RunRightNow([this, pending]() -> CoTask<void>
    {
        co_await _DriveListen(this, pending);
    });
    return waitTask;
}

CoTask<void> HttpRuntime::_DriveListen(HttpRuntime *runtime, HttpPendingListen *pending)
{
    auto result = co_await runtime->GetBridge()->AddTcpListen(pending->_url._isTls ? HttpProtocolStackType::HTTPS : HttpProtocolStackType::HTTP
        , pending->_url._port, pending->_url._host, 1, PacketOptions());
    if(!pending->IsCompleted())
        runtime->_CompleteListen(pending, result._errCode, result._sessionIds);

    if(result._errCode == Status::Success)
    {
        if(!runtime->_closing)
            runtime->_listenSessionIds.insert(result._sessionIds.begin(), result._sessionIds.end());
        else
        {
            for(auto sessionId : result._sessionIds)
                runtime->GetBridge()->CloseSession(sessionId);
        }
    }
    pending->Release();
    co_return;
}

void HttpRuntime::_CompleteListen(HttpPendingListen *pending, Int32 errCode, const std::vector<UInt64> &sessionIds)
{
    if(!pending->Complete(errCode, sessionIds))
        return;
    _pendingListens.erase(pending);
    pending->Release();
}

void HttpRuntime::Route(Int32 method, const LibString &path, RouteHandler *handler)
{
    if(!handler)
        return;
    if(_started && !IsOwnerThread())
    {
        CLOG_ERROR_GLOBAL(HttpRuntime, "http route must be configured on owner poller");
        handler->Release();
        return;
    }
    const LibString key = _MakeRouteKey(method, path);
    auto iter = _routes.find(key);
    if(iter != _routes.end())
    {
        iter->second->Release();
        iter->second = handler;
    }
    else
        _routes[key] = handler;
}

void HttpRuntime::SetNotFoundHandler(RouteHandler *handler)
{
    CRYSTAL_RELEASE_SAFE(_notFoundHandler);
    _notFoundHandler = handler;
}

CoTask<void> HttpRuntime::_HandleRequest(HttpSessionContext *context, HttpRequest *request, HttpResponse *response)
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
    if(!context->_closed)
    {
        _bridge->SendMessage(context->_sessionId, response);
        response = NULL;
    }
    request->Release();
    if(response)
        response->Release();
    if(!keepAlive)
    {
        if(_closing)
            _bridge->CloseSessionGracefully(context->_sessionId, _closeCheckIntervalMs, _closeMaxWaitMs);
        else
            _bridge->CloseSession(context->_sessionId, 100);
    }
    _FinishRequest(context);
    co_return;
}

void HttpRuntime::_OnServiceSessionCreated(SessionCreatedEvent *created)
{
    if(created->_isLinker || created->_isFromConnect)
        return;
    if(_closing)
    {
        _bridge->CloseSession(created->_sessionId);
        return;
    }
    auto *context = new HttpSessionContext(this);
    context->_sessionId = created->_sessionId;
    context->_pollerId = created->_sessionPollerId;
    _sessions[context->_sessionId] = context;
}

void HttpRuntime::_OnServiceSessionDestroy(UInt64 sessionId, Int32 closeReason)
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

void HttpRuntime::_OnRequest(UInt64 sessionId, HttpRequest *request)
{
    if(_closing)
    {
        request->Release();
        return;
    }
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
            _bridge->CloseSession(sessionId);
        return;
    }
    context->_requests.push_back(request);
    _StartNext(context);
}

void HttpRuntime::_StartNext(HttpSessionContext *context)
{
    if(_closing || context->_handling || context->_closed || context->_requests.empty())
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

void HttpRuntime::_FinishRequest(HttpSessionContext *context)
{
    context->_handling = false;
    if(context->_closed)
    {
        CRYSTAL_DELETE(context);
        return;
    }
    _StartNext(context);
}

LibString HttpRuntime::_MakeRouteKey(Int32 method, const LibString &path) const
{
    return LibString().AppendFormat("%d %s", method, path.c_str());
}

KERNEL_END
