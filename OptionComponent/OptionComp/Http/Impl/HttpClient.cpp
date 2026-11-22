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
 * Description: 协程与即发即弃HTTP客户端实现
*/

#include <pch.h>
#include <OptionComp/Http/Impl/HttpClient.h>
#include <kernel/comp/Coroutines/Runner.h>
#include <kernel/comp/Utils/RttiUtil.h>
#include <kernel/comp/Utils/TlsUtil.h>
#include <kernel/comp/Log/log.h>
#include <algorithm>

KERNEL_BEGIN

HttpClient::HttpClient(const LibString &url)
    :IHttpClient(KERNEL_NS::RttiUtil::GetTypeId<HttpClient>())
    ,_runtime(new HttpRuntime(HttpStackMode::Client))
    ,_baseUrlErr(Status::Http_BadUrl)
    ,_timeout(TimeSlice::FromSeconds(30))
    ,_verifyPeer(true)
    ,_maxBodyBytes(HttpDefaultLimit::MAX_BODY_BYTES)
    ,_closing(false)
    ,_handlersReady(false)
{
    SetBaseUrl(url);
}

HttpClient::~HttpClient()
{
    Shutdown();
    CRYSTAL_DELETE(_runtime);
    _runtime = NULL;
}

void HttpClient::Release()
{
    Shutdown();
    CRYSTAL_DELETE(this);
}

void HttpClient::SetBaseUrl(const LibString &url)
{
    _baseUrlErr = url.empty() ? Status::Http_BadUrl : HttpUrl::Parse(url, _baseUrl, false);
}

void HttpClient::SetTimeout(const TimeSlice &timeout)
{
    if(timeout.GetTotalMilliSeconds() > 0)
        _timeout = timeout;
}

void HttpClient::SetTlsVerifyPeer(bool verifyPeer, const LibString &caFile)
{
    _verifyPeer = verifyPeer;
    _caFile = caFile;
    _runtime->ConfigureClientTls(verifyPeer, caFile);
}

void HttpClient::SetMaxBodyBytes(UInt64 maxBodyBytes)
{
    _maxBodyBytes = maxBodyBytes ? maxBodyBytes : HttpDefaultLimit::MAX_BODY_BYTES;
    _runtime->SetMaxBodyBytes(_maxBodyBytes);
}

CoTask<HttpResult> HttpClient::Request(HttpRequest *req)
{
    auto *pending = new HttpPendingRequest();
    HttpPendingRef pendingRef(pending);
    pending->_owner = this;
    pending->_request = req;
    pending->_timeout = _timeout;

    Int32 err = _closing.load(std::memory_order_acquire) ? Status::Http_SessionClosed : Status::Success;
    if(!req)
        err = Status::ParamError;
    if(err == Status::Success)
        err = _ResolveRequestUrl(req, pending->_url);
    if(err == Status::Success)
        err = _runtime->Start();
    if((err == Status::Success) && pending->_url._isTls)
        err = _runtime->EnsureTlsReady();
    if(err == Status::Success)
        _EnsureHandlers();

    if(err != Status::Success)
    {
        pending->Complete(err);
        pending->Release();
        return _WaitRequest(std::move(pendingRef));
    }

    const bool posted = _runtime->Post([this, pending]() mutable
    {
        _active.insert(pending);
        _driving.insert(pending);
        pending->AddRef();
        pending->_timer = LibTimer::NewThreadLocal_LibTimer();
        pending->_timer->SetTimeOutHandler([this, pending](LibTimer *timer)
        {
            (void)timer;
            _CompleteOnRuntime(pending, Status::CoTaskTimeout);
        });
        pending->_timer->Schedule(pending->_timeout);
        RunRightNow([runtime = _runtime, pending]() -> CoTask<void>
        {
            co_await _DriveRequest(runtime, pending);
        });
    });
    if(!posted)
    {
        pending->Complete(Status::PollerFail);
        pending->Release();
    }
    return _WaitRequest(std::move(pendingRef));
}

void HttpClient::Shutdown()
{
    if(_closing.exchange(true, std::memory_order_acq_rel))
        return;
    if(_runtime && _runtime->GetBridgePoller())
    {
        _runtime->InvokeSync([this]()
        {
            _CloseAllOnRuntime();
        });
        for(Int32 idx = 0; idx < 400; ++idx)
        {
            bool drivingEmpty = true;
            _runtime->InvokeSync([this, &drivingEmpty]()
            {
                drivingEmpty = _driving.empty();
            });
            if(drivingEmpty)
                break;
            SystemUtil::ThreadSleep(5);
        }
    }
    if(_runtime)
        _runtime->Close();
}

CoTask<HttpResult> HttpClient::_WaitRequest(HttpPendingRef pendingRef)
{
    auto *pending = pendingRef.Get();
    if(!pending)
    {
        HttpResult result;
        result._errCode = Status::ParamError;
        co_return result;
    }

    if(pending->IsCompleted())
        co_return std::move(pending->_result);

    auto *poller = TlsUtil::GetPoller();
    if(!poller)
    {
        HttpResult result;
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
        const Int32 waitErr = co_await locker->TimeWait(pending->_timeout);
        if((waitErr != Status::Success) && !pending->IsCompleted())
        {
            pending->_waitLck.Lock();
            pending->_waitLocker = NULL;
            pending->_waitLck.Unlock();
            locker->Release();
            HttpResult result;
            result._errCode = waitErr == Status::Success ? Status::CoTaskTimeout : waitErr;
            co_return result;
        }
    }

    pending->_waitLck.Lock();
    pending->_waitLocker = NULL;
    pending->_waitLck.Unlock();
    locker->Release();
    co_return std::move(pending->_result);
}

CoTask<void> HttpClient::_DriveRequest(HttpRuntime *runtime, HttpPendingRequest *pending)
{
    auto *bridge = runtime->GetBridge();
    do
    {
        if(pending->IsCompleted())
            break;

        const Int64 timeoutMs = std::max<Int64>(1, std::min<Int64>(1000, pending->_timeout.GetTotalMilliSeconds()));
        auto connectResult = co_await bridge->AsyncConnect(pending->_url.MakeAddrConfig(), pending->_url._port
            , pending->_url._isTls ? HttpProtocolStackType::HTTPS : HttpProtocolStackType::HTTP
            , AddrIpConfig(), 0, PacketOptions(), 0, timeoutMs, NULL);
        if(pending->IsCompleted())
            break;
        if(connectResult._errCode != Status::Success)
        {
            pending->_owner->_CompleteOnRuntime(pending, connectResult._errCode == Status::Success ? Status::Http_ConnectFail : connectResult._errCode);
            break;
        }

        pending->_sessionId = connectResult._sessionId;
        HttpSessionInfo info;
        if(!bridge->GetSessionInfo(connectResult._sessionId, info))
        {
            pending->_owner->_CompleteOnRuntime(pending, Status::Http_SessionClosed);
            break;
        }
        pending->_pollerId = info._pollerId;
        pending->_owner->_sessionRefPending[pending->_sessionId] = pending;

        if(pending->_url._isTls)
        {
            pending->_handshakeLocker = CoLocker::NewThreadLocal_CoLocker();
            if(!bridge->StartTlsClient(pending->_sessionId, pending->_url._host))
            {
                pending->_owner->_CompleteOnRuntime(pending, Status::Http_TlsFail);
                break;
            }
            const Int32 waitErr = co_await pending->_handshakeLocker->Wait();
            if((waitErr != Status::Success) && !pending->IsCompleted())
                pending->_owner->_CompleteOnRuntime(pending, waitErr);
            if(pending->IsCompleted())
                break;
            if(pending->_handshakeErr != Status::Success)
            {
                pending->_owner->_CompleteOnRuntime(pending, pending->_handshakeErr);
                break;
            }
        }

        if(pending->IsCompleted())
            break;
        auto *request = pending->_request;
        pending->_request = NULL;
        if(!bridge->SendMessage(pending->_sessionId, request))
        {
            pending->_owner->_CompleteOnRuntime(pending, Status::Http_SessionClosed);
            break;
        }
        pending->_requestSent = true;
    } while(false);

    if(pending->_handshakeLocker)
    {
        pending->_handshakeLocker->Release();
        pending->_handshakeLocker = NULL;
    }
    pending->_owner->_OnDriveEnd(pending);
    pending->Release();
    co_return;
}

void HttpClient::_EnsureHandlers()
{
    if(_handlersReady)
        return;
    _handlersReady = true;
    auto *bridge = _runtime->GetBridge();

    auto destroy = [this](UInt64 sessionId, Int32 closeReason)
    {
        _OnSessionDestroy(sessionId, closeReason);
    };
    bridge->SetSessionDestroyHandler(KERNEL_CREATE_CLOSURE_DELEGATE(destroy, void, UInt64, Int32));

    auto response = [this](UInt64 sessionId, HttpResponse *res)
    {
        _OnResponse(sessionId, res);
    };
    bridge->SetResponseHandler(KERNEL_CREATE_CLOSURE_DELEGATE(response, void, UInt64, HttpResponse *));

    auto tlsResult = [this](UInt64 sessionId, Int32 errCode)
    {
        _OnTlsResult(sessionId, errCode);
    };
    bridge->SetTlsResultHandler(KERNEL_CREATE_CLOSURE_DELEGATE(tlsResult, void, UInt64, Int32));

    auto stackClose = [this](UInt64 sessionId, Int32 errCode)
    {
        _OnStackClosed(sessionId, errCode);
    };
    bridge->SetStackCloseHandler(KERNEL_CREATE_CLOSURE_DELEGATE(stackClose, void, UInt64, Int32));
}

void HttpClient::_CompleteOnRuntime(HttpPendingRequest *pending, Int32 errCode, const HttpResponse *response)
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
        _runtime->GetBridge()->CloseSession(pending->_sessionId);
    }
    _active.erase(pending);
    pending->Release();
}

void HttpClient::_OnDriveEnd(HttpPendingRequest *pending)
{
    _driving.erase(pending);
}

void HttpClient::_CloseAllOnRuntime()
{
    const std::vector<HttpPendingRequest *> pendings(_active.begin(), _active.end());
    for(auto *pending : pendings)
        _CompleteOnRuntime(pending, Status::Http_SessionClosed);
}

void HttpClient::_OnSessionDestroy(UInt64 sessionId, Int32 closeReason)
{
    auto iter = _sessionRefPending.find(sessionId);
    if(iter == _sessionRefPending.end())
        return;
    auto *pending = iter->second;
    pending->_closeReason = closeReason;
    if(!pending->_requestSent)
        _CompleteOnRuntime(pending, Status::Http_SessionClosed);
}

void HttpClient::_OnResponse(UInt64 sessionId, HttpResponse *response)
{
    auto iter = _sessionRefPending.find(sessionId);
    if(iter != _sessionRefPending.end())
        _CompleteOnRuntime(iter->second, Status::Success, response);
    response->Release();
}

void HttpClient::_OnTlsResult(UInt64 sessionId, Int32 errCode)
{
    auto iter = _sessionRefPending.find(sessionId);
    if(iter == _sessionRefPending.end())
        return;
    auto *pending = iter->second;
    pending->_handshakeErr = errCode;
    if(errCode != Status::Success)
        _CompleteOnRuntime(pending, errCode);
    else if(pending->_handshakeLocker)
        pending->_handshakeLocker->Broadcast();
}

void HttpClient::_OnStackClosed(UInt64 sessionId, Int32 errCode)
{
    (void)errCode;
    auto iter = _sessionRefPending.find(sessionId);
    if(iter != _sessionRefPending.end())
        _CompleteOnRuntime(iter->second, Status::Http_SessionClosed);
}

Int32 HttpClient::_ResolveRequestUrl(HttpRequest *request, HttpUrl &out)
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

KERNEL_END
