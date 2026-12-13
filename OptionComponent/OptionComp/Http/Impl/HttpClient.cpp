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
 * Description: 外部网络环境驱动的协程与即发即弃HTTP客户端实现
*/

#include <pch.h>
#include <OptionComp/Http/Impl/HttpClient.h>
#include <kernel/comp/Utils/RttiUtil.h>
#include <OptionComp/Http/Impl/HttpTlsContext.h>

#include "HttpPendingRequest.h"
#include "OptionComp/Http/Impl/HttpSessionBridge.h"
#include "service/common/EventParams.h"

KERNEL_BEGIN
    HttpClient::HttpClient(IPollerMgr *pollerMgr, const LibString &url)
    :_pollerMgr(pollerMgr)
{
    SetBaseUrl(url);
}

HttpClient::~HttpClient()
{
    //TODO:
    Shutdown();
}

void HttpClient::Release()
{
    Shutdown();

    HttpClient::DeleteThreadLocal_HttpClient(this);
}

void HttpClient::SetBaseUrl(const LibString &url)
{
    _baseUrlErr = url.empty() ? Status::Http_BadUrl : HttpUrl::Parse(url, _baseUrl, false);

    if(_baseUrlErr != Status::Success)
    {
        CLOG_ERROR("url is bad err:%d, url:%s", _baseUrlErr, url.c_str());
    }
}

void HttpClient::SetTimeout(const TimeSlice &timeout)
{
    if(timeout.GetTotalMilliSeconds() > 0)
        _timeout = timeout;
}

void HttpClient::SetIpPreference(Int32 preference)
{
    if((preference < AddrIpConfig::Ipv6First) || (preference > AddrIpConfig::Ipv6Only))
    {
        CLOG_ERROR("invalid ip preference:%d, keep current:%d", preference, _ipPreference);
        return;
    }

    _ipPreference = preference;
}

void HttpClient::SetIpv4Only(bool enable)
{
    _ipPreference = enable ? static_cast<Int32>(AddrIpConfig::Ipv4Only) : static_cast<Int32>(AddrIpConfig::Ipv6First);
}

void HttpClient::SetTlsVerifyPeer(bool verifyPeer, const LibString &caFile)
{
    _verifyPeer = verifyPeer;
    _caFile = caFile;
}

void HttpClient::SetMaxBodyBytes(UInt64 maxBodyBytes)
{
    _maxBodyBytes = maxBodyBytes ? maxBodyBytes : HttpDefaultLimit::MAX_BODY_BYTES;
    if(_sessionBridge)
        _sessionBridge->SetMaxBodyBytes(_maxBodyBytes);
}

#ifdef ENABLE_TEST_SERVICE
void HttpClient::SetGracefulCloseTimingForTest(Int64 checkIntervalMs, Int64 maxWaitMs)
{
    _closeCheckIntervalMs = std::max<Int64>(1, checkIntervalMs);
    _closeMaxWaitMs = std::max<Int64>(_closeCheckIntervalMs, maxWaitMs);
}
#endif

CoTask<HttpResult> HttpClient::Request(SmartPtr<HttpRequest, AutoDelMethods::Release> req)
{
    HttpResult res;
    if(!req)
    {
        res._errCode = Status::ParamError;
        CLOG_ERROR("request a null http req");
        co_return res;
    }

    if(!_isInited)
    {
        CLOG_ERROR("http client is not inited");
        res._errCode = Status::ConfigError;
        co_return res;
    }
    
    if(!IsOwnerThread())
    {
        CLOG_ERROR("post a request not in owner thread url:%s req:%s", _baseUrl.ToString().c_str(), req->GetPath().c_str());
        res._errCode = Status::PollerFail;
        co_return res;
    }

    // 解析url
    HttpUrl url;
    Int32 err = _closing ? Status::Http_SessionClosed : _ResolveRequestUrl(req.AsSelf(), url);
    if(err != Status::Success)
    {
        CLOG_ERROR("_ResolveRequestUrl fail err:%d or is closing:%d, url:%s, req:%s", err, _closing, _baseUrl.ToString().c_str(), req->GetPath().c_str());
        res._errCode = err;
        co_return res;
    }

    // 未决请求
    SmartPtr<HttpPendingRequest, AutoDelMethods::Release> pending = HttpPendingRequest::NewThreadLocal_HttpPendingRequest();
    pending->_request = req.pop();
    pending->_url = url;
    pending->_timeout = _timeout;
    _active.insert(pending);

    // 异步请求
    PostCaller([this, pending]()-> CoTask<void>
    {
        co_await _DriveRequest(pending);
    });

    // 等待response返回
    Int32 waitErr = Status::Success;
    if(!pending->IsCompleted())
        waitErr = co_await pending->_resultLocker->TimeWait(_timeout);

    // request完成
    if(pending->IsCompleted())
    {
        co_return std::move(pending->_result);
    }

    // 没完成就是超时
    res._errCode = waitErr == Status::Success ? Status::CoTaskTimeout : waitErr;
    _CompleteRequest(pending, Status::CoTaskTimeout);

    co_return res;
}

bool HttpClient::IsOwnerThread() const
{
    return !_ownerPoller || (_ownerPoller == TlsUtil::GetPoller());
}


void HttpClient::_CompleteRequest(SmartPtr<HttpPendingRequest, AutoDelMethods::Release> pending, Int32 errCode, const HttpResponse *response)
{
    if(!pending->Complete(errCode, response))
        return;
    
    if(pending->_handshakeLocker)
        pending->_handshakeLocker->Broadcast();
    if(pending->_sessionId)
    {
        _sessionRefPending.erase(pending->_sessionId);
        if(_closing)
            _sessionBridge->CloseSessionGracefully(pending->_sessionId, _closeCheckIntervalMs, _closeMaxWaitMs);
        else
            _sessionBridge->CloseSession(pending->_sessionId);
    }
    _active.erase(pending);
}

void HttpClient::Shutdown()
{
    if(!IsOwnerThread())
    {
        CLOG_ERROR("http shutdown must run on owner poller");
        return;
    }
    
    if(_closing)
        return;
    
    _closing = true;

    CLOG_INFO("client shutdown");
    
    const std::vector<SmartPtr<HttpPendingRequest, AutoDelMethods::Release>> pendings(_active.begin(), _active.end());
    for(auto pending : pendings)
        _CompleteRequest(pending, Status::Http_SessionClosed);

    if(_sessionBridge)
        _sessionBridge->CloseAllSessions(true, _closeCheckIntervalMs, _closeMaxWaitMs);
}

Int32 HttpClient::Init()
{
    if(UNLIKELY(!_pollerMgr))
    {
        CLOG_ERROR("have no owner poller, poller mgr");
        return Status::ParamError;
    }

    if(_baseUrl._host.empty())
    {
        CLOG_ERROR("url is empty");
        return Status::ParamError;
    }

    if(_baseUrlErr != Status::Success)
    {
        CLOG_ERROR("url is bad err:%d, baseUrl:%s", _baseUrlErr);
        return _baseUrlErr;
    }
    
    if(_baseUrl._isTls)
    {
        _tlsContext = HttpTlsContext::NewThreadLocal_HttpTlsContext();
        const Int32 err = _tlsContext->InitClient(_verifyPeer, _caFile);
        if(err != Status::Success)
        {
            CLOG_ERROR("init http tls context fail err:%d, _verifyPeer:%d, _caFile:%s", err, _verifyPeer, _caFile.c_str());

            HttpTlsContext::DeleteThreadLocal_HttpTlsContext(_tlsContext);
            _tlsContext = NULL;
            return err;
        }
    }

    // 工作线程事件循环
    _ownerPoller = TlsUtil::GetPoller();

    // 初始化session bridge
    _sessionBridge = HttpSessionBridge::NewThreadLocal_HttpSessionBridge(HttpStackMode::Client);
    _sessionBridge->SetInterfaceTypeId(KERNEL_NS::RttiUtil::GetTypeId<KERNEL_NS::ISessionBridge>());
    auto *config = _pollerMgr->GetConfig();
    auto tcpPollerMgr = _pollerMgr->GetComp<TcpPollerMgr>();
    if(_baseUrl._isTls)
        _sessionBridge->SetTlsContext(_tlsContext);
    _sessionBridge->SetNetConfig(*config);
    _sessionBridge->SetTcpPollerMgr(tcpPollerMgr);
    _sessionBridge->SetPoller(_ownerPoller);
    _sessionBridge->SetMaxBodyBytes(_maxBodyBytes);

    // 会话创建
    auto eventMgr = _ownerPoller->GetEventManager();
    eventMgr->AddListener(EventEnums::SESSION_WILL_DESTROY, this, &HttpClient::_OnSessionDestroyEv);

    // sessio bridge 回调
    auto response = [this](UInt64 sessionId, HttpResponse *res)
    {
        _OnResponse(sessionId, res);
    };
    _sessionBridge->SetResponseHandler(KERNEL_CREATE_CLOSURE_DELEGATE(response, void, UInt64, HttpResponse *));
    auto tlsResult = [this](UInt64 sessionId, Int32 errCode)
    {
        _OnTlsResult(sessionId, errCode);
    };
    _sessionBridge->SetTlsResultHandler(KERNEL_CREATE_CLOSURE_DELEGATE(tlsResult, void, UInt64, Int32));
    auto stackClose = [this](UInt64 sessionId, Int32 errCode)
    {
        _OnStackClosed(sessionId, errCode);
    };
    _sessionBridge->SetStackCloseHandler(KERNEL_CREATE_CLOSURE_DELEGATE(stackClose, void, UInt64, Int32));

    // 启动session bridge
    auto err = _sessionBridge->Init();
    if(err != Status::Success)
    {
        CLOG_ERROR("init session bridge fail err:%d, url:%s", err, _baseUrl.ToString().c_str());
        return err;
    }
    err = _sessionBridge->Start();
    if(err != Status::Success)
    {
        CLOG_ERROR("start session bridge fail err:%d, url:%s", err, _baseUrl.ToString().c_str());
        return err;
    }
    
    _isInited = true;

    CLOG_INFO("url:%s", _baseUrl.ToString().c_str());
    return Status::Success;
}

void HttpClient::_OnSessionDestroyEv(LibEvent *ev)
{
    auto sessionId = ev->GetParam(EventParams::SESSION_ID).AsUInt64();
    auto closeReason = ev->GetParam(EventParams::SESSION_CLOSE_REASON).AsInt32();

    auto iter = _sessionRefPending.find(sessionId);
    if(iter == _sessionRefPending.end())
        return;
    
    auto pending = iter->second;
    pending->_closeReason = closeReason;
    if(!pending->_requestSent)
    {
        _sessionRefPending.erase(iter);
        pending->_sessionId = 0;
        _CompleteRequest(pending, Status::Http_SessionClosed);
    }
}

void HttpClient::_OnResponse(UInt64 sessionId, HttpResponse *response)
{
    auto iter = _sessionRefPending.find(sessionId);
    if(iter != _sessionRefPending.end())
        _CompleteRequest(iter->second, Status::Success, response);
    response->Release();
}

void HttpClient::_OnTlsResult(UInt64 sessionId, Int32 errCode)
{
    auto iter = _sessionRefPending.find(sessionId);
    if(iter == _sessionRefPending.end())
        return;
    auto pending = iter->second;
    pending->_handshakeErr = errCode;
    if(errCode != Status::Success)
        _CompleteRequest(pending, errCode);
    else if(pending->_handshakeLocker)
        pending->_handshakeLocker->Broadcast();
}

void HttpClient::_OnStackClosed(UInt64 sessionId, Int32 errCode)
{
    (void)errCode;
    auto iter = _sessionRefPending.find(sessionId);
    if(iter != _sessionRefPending.end())
    {
        auto pending = iter->second;
        _sessionRefPending.erase(iter);
        pending->_sessionId = 0;
        _CompleteRequest(pending, Status::Http_SessionClosed);
    }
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


CoTask<void> HttpClient::_DriveRequest(SmartPtr<HttpPendingRequest, AutoDelMethods::Release> pending)
{
    do
    {
        if(pending->IsCompleted())
            break;

        // 发起连接
        const Int64 timeoutMs = std::max<Int64>(1, std::min<Int64>(1000, pending->_timeout.GetTotalMilliSeconds()));
        auto targetAddr = pending->_url.MakeAddrConfig();
        targetAddr._ipPreference = static_cast<AddrIpConfig::IpPreference>(_ipPreference);
        auto connectResult = co_await _sessionBridge->AsyncConnect(targetAddr, pending->_url._port
            , pending->_url._isTls ? HttpProtocolStackType::HTTPS : HttpProtocolStackType::HTTP
            , AddrIpConfig(), 0, PacketOptions(), 1, timeoutMs, NULL);

        // 请求完成
        if(pending->IsCompleted())
        {
            // 优雅关闭连接
            if(connectResult._errCode == Status::Success)
                _sessionBridge->CloseSessionGracefully(connectResult._sessionId, _closeCheckIntervalMs, _closeMaxWaitMs);

            CLOG_DEBUG("http pending request is completed url:%s", pending->_url.ToString().c_str());
            break;
        }

        // 未完成, 有错误, 提前结束request
        if(connectResult._errCode != Status::Success)
        {
            CLOG_DEBUG("http pending request is connectResult err:%d url:%s", connectResult._errCode, pending->_url.ToString().c_str());

            _CompleteRequest(pending, connectResult._errCode);
            break;
        }

        // 连接请求完成获取session信息
        pending->_sessionId = connectResult._sessionId;
        auto sessionInfo = _sessionBridge->GetSessionInfo(connectResult._sessionId);
        if(!sessionInfo)
        {
            CLOG_DEBUG("http pending request session not exists session id:%llu, connectResult err:%d url:%s", connectResult._sessionId, connectResult._errCode, pending->_url.ToString().c_str());

            // 获取不到session info
            _CompleteRequest(pending, Status::Http_SessionClosed);
            break;
        }

        // 连接建立成功, 建立pending映射
        pending->_pollerId = sessionInfo->_pollerId;
        _sessionRefPending[pending->_sessionId] = pending;

        // 如果是tls, 那么需要 tls握手
        if(pending->_url._isTls)
        {
            pending->_handshakeLocker = CoLocker::NewThreadLocal_CoLocker();
            // 初始化tls 客户端
            if(!_sessionBridge->StartTlsClient(pending->_sessionId, pending->_url._host))
            {
                CLOG_DEBUG("http pending request StartTlsClient fail session id:%llu, connectResult err:%d url:%s", connectResult._sessionId, connectResult._errCode, pending->_url.ToString().c_str());

                _CompleteRequest(pending, Status::Http_TlsFail);
                break;
            }

            // 等待握手完成
            const Int32 waitErr = co_await pending->_handshakeLocker->Wait();
            if((waitErr != Status::Success) && !pending->IsCompleted())
                _CompleteRequest(pending, waitErr);
            if(pending->IsCompleted())
                break;
            if(pending->_handshakeErr != Status::Success)
            {
                _CompleteRequest(pending, pending->_handshakeErr);
                break;
            }
        }

        if(pending->IsCompleted())
            break;
        if(!_sessionBridge->SendHttpMsg(pending->_sessionId, pending->_request.pop()))
        {
            _CompleteRequest(pending, Status::Http_SessionClosed);
            break;
        }
        pending->_requestSent = true;
    } while(false);

    if(pending->_handshakeLocker)
    {
        pending->_handshakeLocker->Release();
        pending->_handshakeLocker = NULL;
    }
    co_return;
}


KERNEL_END
