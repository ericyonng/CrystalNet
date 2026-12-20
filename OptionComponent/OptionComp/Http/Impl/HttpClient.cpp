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
#include <kernel/comp/LibTime.h>
#include <kernel/comp/Coroutines/CoDelay.h>
#include <kernel/comp/KernelFinally.h>
#include <kernel/comp/CommonEventParams.h>
#include <cstdlib>
#ifdef ENABLE_TEST_SERVICE
#include <chrono>
#include <thread>
#endif
#include <OptionComp/Http/Impl/HttpTlsContext.h>

#include "HttpPendingRequest.h"
#include "kernel/comp/Coroutines/Runner.h"
#include "kernel/comp/Event/EventManager.h"
#include "kernel/comp/Event/LibEvent.h"
#include "kernel/comp/Log/LogMacro.h"
#include "kernel/comp/NetEngine/Poller/interface/IPollerMgr.h"
#include "kernel/comp/Poller/Poller.h"
#include "OptionComp/Http/Impl/HttpSessionBridge.h"
#include "service/common/BaseComps/Event/Defs/EventEnums.h"
#include <kernel/comp/NetEngine/Poller/impl/Tcp/TcpPollerMgr.h>

KERNEL_BEGIN
    namespace
{
    using HttpHeaderSnapshot = std::vector<std::pair<LibString, LibString>>;

    // 定义在下方匿名命名空间, 这里前置声明供 Request 使用
    HttpRequest *BuildFollowRequest(Int32 method, const HttpUrl &url
        , LibString &body, const HttpHeaderSnapshot &headers, bool keepBody, bool sameOrigin);
    Int32 ResolveRedirectUrl(const HttpUrl &current, const LibString &location, HttpUrl &out);
    bool IsRetryableMethod(Int32 method);
#ifdef ENABLE_TEST_SERVICE
    // 一次性快照延迟, 仅测试发送前 deadline 准入, 默认零开销且不改变正式构建行为
    std::atomic<Int32> g_httpReplaySnapshotDelayMsForTest{0};
#endif
}

HttpClient::HttpClient(IPollerMgr *pollerMgr, const LibString &url)
    :_pollerMgr(pollerMgr)
{
    SetBaseUrl(url);
}

HttpClient::~HttpClient()
{
    if(!IsOwnerThread())
    {
        CLOG_ERROR("http client destructor must run on owner poller, skip unsafe release");
        return;
    }
    if(!_shutdownComplete && (_isInited || _sessionBridge || _tlsContext))
    {
        // 支持路径由 Release 拦截; 直接 Delete 属于违反生命周期约定, 不能再启动隐藏清理协程
        CLOG_ERROR("http client must co_await Shutdown before destruction");
        return;
    }

    if(_ownerPoller && _sessionDestroyListenerStub)
    {
        _ownerPoller->GetEventManager()->RemoveListener(_sessionDestroyListenerStub);
        _sessionDestroyListenerStub = 0;
    }

    auto *bridge = _sessionBridge;
    auto *tlsContext = _tlsContext;
    _sessionBridge = NULL;
    _tlsContext = NULL;
    if(bridge)
    {
        // Shutdown 已等待所有 Session、driver 和协议栈任务退出, 此处只做最终释放
        bridge->WillClose();
        bridge->Close();
        bridge->Release();
    }
    if(tlsContext)
        HttpTlsContext::DeleteThreadLocal_HttpTlsContext(tlsContext);
}

void HttpClient::Release()
{
    if(!IsOwnerThread())
    {
        CLOG_ERROR("http client release must run on owner poller, skip unsafe release");
        return;
    }
    if(!_shutdownComplete && (_isInited || _sessionBridge || _tlsContext))
    {
        CLOG_ERROR("http client Release requires co_await Shutdown first");
        return;
    }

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

void HttpClient::SetMaxInFlightRequests(Int32 maxInFlightRequests)
{
    if(maxInFlightRequests > 0)
        _maxInFlightRequests = maxInFlightRequests;
}

void HttpClient::SetMaxActiveConnectionsPerOrigin(Int32 maxActiveConnections)
{
    bool hasOriginTraffic = false;
    for(const auto &iter : _originStates)
    {
        if((iter.second._activeConnections != 0) || !iter.second._waiters.empty())
        {
            hasOriginTraffic = true;
            break;
        }
    }
    if(hasOriginTraffic || !_active.empty())
    {
        CLOG_WARN("active origin connection limit only changes before requests start");
        return;
    }
    if(maxActiveConnections >= 0)
        _maxActiveConnectionsPerOrigin = maxActiveConnections;
}

Int32 HttpClient::GetActiveOriginConnectionCountForTest() const
{
    Int32 count = 0;
    for(const auto &iter : _originStates)
        count += iter.second._activeConnections;
    return count;
}

Int32 HttpClient::GetQueuedOriginRequestCountForTest() const
{
    Int32 count = 0;
    for(const auto &iter : _originStates)
        count += static_cast<Int32>(iter.second._waiters.size());
    return count;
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
    _ipPreference = enable ? static_cast<Int32>(AddrIpConfig::Ipv4Only) : static_cast<Int32>(AddrIpConfig::Ipv4First);
}

Int32 HttpClient::SetTlsVerifyPeer(bool verifyPeer, const LibString &caFile)
{
    return _RebuildTlsContext(verifyPeer, caFile, _clientCertFile, _clientKeyFile);
}

Int32 HttpClient::SetTlsClientCert(const LibString &certFile, const LibString &keyFile)
{
    return _RebuildTlsContext(_verifyPeer, _caFile, certFile, keyFile);
}

void HttpClient::SetFollowRedirects(bool enable)
{
    _followRedirects = enable;
}

Int32 HttpClient::_RebuildTlsContext(bool verifyPeer, const LibString &caFile
    , const LibString &clientCertFile, const LibString &clientKeyFile)
{
    if(!IsOwnerThread())
    {
        CLOG_ERROR("SetTls config must run on owner poller");
        return Status::PollerFail;
    }
    if(clientCertFile.empty() != clientKeyFile.empty())
    {
        CLOG_ERROR("tls client cert/key must be configured together");
        return Status::ParamError;
    }
    if((_verifyPeer == verifyPeer) && (_caFile == caFile)
        && (_clientCertFile == clientCertFile) && (_clientKeyFile == clientKeyFile))
        return Status::Success;

    if(_tlsContext && (!_active.empty() || (_sessionBridge && ((_sessionBridge->GetLiveSessionCount() != 0)
        || (_sessionBridge->GetInFlightDriverCount() != 0) || (_sessionBridge->GetPendingIoTaskCount() != 0)))))
    {
        CLOG_ERROR("cannot update tls config with active requests or sessions");
        return Status::Error;
    }

    if(_tlsContext)
    {
        auto *newContext = HttpTlsContext::NewThreadLocal_HttpTlsContext();
        if(!newContext)
            return Status::Error;
        const Int32 err = newContext->InitClient(verifyPeer, caFile, clientCertFile, clientKeyFile);
        if(err != Status::Success)
        {
            HttpTlsContext::DeleteThreadLocal_HttpTlsContext(newContext);
            return err;
        }
        if(_sessionBridge)
            _sessionBridge->SetTlsContext(newContext);
        HttpTlsContext::DeleteThreadLocal_HttpTlsContext(_tlsContext);
        _tlsContext = newContext;
    }

    _verifyPeer = verifyPeer;
    _caFile = caFile;
    _clientCertFile = clientCertFile;
    _clientKeyFile = clientKeyFile;
    return Status::Success;
}

void HttpClient::SetJsonPreParse(bool enabled, UInt64 maxJsonBytes)
{
    _jsonPreParse = enabled;
    _jsonPreParseMaxBytes = maxJsonBytes;
    if(_sessionBridge)
        _sessionBridge->SetJsonPreParse(enabled, maxJsonBytes);
}

void HttpClient::SetMaxBodyBytes(UInt64 maxBodyBytes)
{
    _maxBodyBytes = maxBodyBytes ? maxBodyBytes : HttpDefaultLimit::MAX_BODY_BYTES;
    if(_sessionBridge)
        _sessionBridge->SetMaxBodyBytes(_maxBodyBytes);
}

void HttpClient::SetGracefulCloseTimingForTest(Int64 checkIntervalMs, Int64 maxWaitMs)
{
    _closeCheckIntervalMs = std::max<Int64>(1, checkIntervalMs);
    _closeMaxWaitMs = std::max<Int64>(_closeCheckIntervalMs, maxWaitMs);
}

CoTask<HttpResult> HttpClient::Request(HttpRequest *rawReq)
{
    // 调用方必须 co_await; 协程启动时立即接管裸指针, 所有提前返回由 SmartPtr 负责释放
    SmartPtr<HttpRequest, AutoDelMethods::Release> req(rawReq);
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

    if(_closing)
    {
        CLOG_ERROR("http client is closing, url:%s req:%s", _baseUrl.ToString().c_str(), req->GetPath().c_str());
        res._errCode = Status::Http_SessionClosed;
        co_return res;
    }

    const Int32 formErr = req->ValidatePendingFormPayload();
    if(formErr != Status::Success)
    {
        res._errCode = formErr;
        co_return res;
    }

    // 上限覆盖完整 Request 协程(含重定向/重试及完成后的恢复窗口), 不能只统计当前网络 pending
    if(_inFlightRequests >= _maxInFlightRequests)
    {
        res._errCode = Status::Http_Overload;
        CLOG_WARN("http client in-flight request limit:%d", _maxInFlightRequests);
        co_return res;
    }

    // 超时统一由 HttpClient::SetTimeout 负责(唯一超时源), 不接受对返回的 CoTask 再 SetTimeout:
    // 两个超时源会互相冲突, 且任务级超时是靠 ForceAwake 打断协程, 会与 Http 的等待/回收流程打架.
    // 检测到误用就摘掉它的定时器并告警, 回退到 client 超时
    // Shutdown 必须等待完整 Request 协程退出, 防止 pending 完成后、协程恢复前 Release 造成 UAF
    ++_inFlightRequests;
    KERNEL_NS::FinalAction requestGuard([this]()
    {
        if(_inFlightRequests > 0)
            --_inFlightRequests;
    });

    if(auto *selfParam = KERNEL_NS::CoTaskParam::GetCurrentCoParam(); (selfParam != NULL) && selfParam->_endTime)
    {
        CLOG_ERROR("do not SetTimeout on http request task, timeout is managed by HttpClient::SetTimeout, ignore it. url:%s"
            , _baseUrl.ToString().c_str());
        if(selfParam->_timeout)
            selfParam->_timeout->Cancel();
    }

    // 未决请求: 最多跟随 5 次重定向; 池会话失效时换新连接重试一次
    Int32 redirectCount = 0;
    bool retriedAfterPoolFailure = false;
    // 未发送失败的请求保留原始对象与已解析 URL, 重试时无需复制 body/header 或重复物化表单
    bool reusePreparedRequest = false;
    HttpUrl preparedUrl;
    const Int64 requestTimeoutMs = (req->GetTimeoutMs() > 0) ? req->GetTimeoutMs() : _timeout.GetTotalMilliSeconds();
    const Int64 requestDeadlineMs = LibTime::NowMilliTimestamp() + requestTimeoutMs;
    for(;;)
    {
        if(LibTime::NowMilliTimestamp() >= requestDeadlineMs)
        {
            res._errCode = Status::CoTaskTimeout;
            co_return res;
        }

        const Int32 curMethod = req->GetMethod();
        HttpUrl url;
        if(reusePreparedRequest)
        {
            url = preparedUrl;
            reusePreparedRequest = false;
        }
        else
        {
            const bool buildFormBody = req->GetBody().empty()
                && ((curMethod == HttpMethodType::Post) || (curMethod == HttpMethodType::Put) || (curMethod == HttpMethodType::Patch));
            if(buildFormBody)
            {
                LibString generatedBody = req->BuildFormBody();
                if(!generatedBody.empty() && (req->GetHeader("content-type") == NULL))
                    req->SetHeader("Content-Type", "application/x-www-form-urlencoded");
                req->SetBody(std::move(generatedBody));
            }

            const Int32 resolveErr = _ResolveRequestUrl(req.AsSelf(), url);
            if(resolveErr != Status::Success)
            {
                CLOG_ERROR("_ResolveRequestUrl fail err:%d, url:%s, req:%s", resolveErr, _baseUrl.ToString().c_str(), req->GetPath().c_str());
                res._errCode = resolveErr;
                co_return res;
            }
        }

        SmartPtr<HttpPendingRequest, AutoDelMethods::Release> pending = HttpPendingRequest::NewThreadLocal_HttpPendingRequest();
        pending->_request = req.pop();
        pending->_url = url;
        pending->_poolKey = _MakePoolKey(url);
        pending->_timeout = _timeout;
        pending->_deadLineMs = requestDeadlineMs;
        pending->_allowPoolRetry = !retriedAfterPoolFailure;
        _active.insert(pending);

        // 立即启动并用 RAII 管理计数, 消除已投递未开始及协程帧提前销毁的窗口
        auto *driverBridge = _sessionBridge;
        pending->_driverRunning = true;
        RunRightNow([this, pending, driverBridge]()-> CoTask<void>
        {
            driverBridge->AddDriver();
            KERNEL_NS::FinalAction driverGuard([this, pending, driverBridge]() mutable
            {
                pending->_driverRunning = false;
                _TryReleaseOriginSlot(pending);
                driverBridge->RemoveDriver();
            });
            if(!pending->IsCompleted())
                co_await _DriveRequest(pending);
        });

        // 等待response返回(重定向/重试共享同一个总预算)
        Int32 waitErr = Status::Success;
        if(!pending->IsCompleted())
        {
            const Int64 leftMs = std::max<Int64>(1, pending->_deadLineMs - LibTime::NowMilliTimestamp());
            waitErr = co_await pending->_resultLocker->TimeWait(TimeSlice::FromMilliSeconds(leftMs));
        }

        if(!pending->IsCompleted())
        {
            res._errCode = waitErr == Status::Success ? Status::CoTaskTimeout : waitErr;
            _CompleteRequest(pending, Status::CoTaskTimeout);
            co_return res;
        }

        HttpResult result = std::move(pending->_result);
        if(_closing || !pending->_allowFollow)
            co_return result; // Shutdown 会等待本协程退出; 关闭后不得再重试、重定向或创建新 pending

        // I/O 明确确认零字节未发时, 任意方法都可使用已捕获快照换连接重试一次;
        // 该证据只来自发送前闸门, 不包含任何已经写出或结果未知的失败
        if(!retriedAfterPoolFailure && pending->_reusedSession && (result._errCode == Status::Http_RequestNotSent))
        {
            if(!pending->_replayCaptured)
            {
                CLOG_ERROR("request-not-sent retry missing replay snapshot path:%s, method:%d", url._path.c_str(), curMethod);
                res._errCode = Status::Error;
                co_return res;
            }
            _CloseIdleSessionsForOrigin(pending->_poolKey);
            retriedAfterPoolFailure = true;
            CLOG_DEBUG("retry request-not-sent after pooled session rejected path:%s", url._path.c_str());
            req = BuildFollowRequest(curMethod, url, pending->_replayBody, pending->_replayHeaders, true, true);
            continue;
        }

        // 同步未入队失败直接保留并重试原请求; 已入队普通关闭仍只重试可安全重放的方法
        if(!retriedAfterPoolFailure && pending->_reusedSession && (result._errCode == Status::Http_SessionClosed))
        {
            if(!pending->_requestSent && pending->_request)
            {
                // 清理同批可能已过期但销毁事件尚未到达的空闲会话, 本次重试必须新建连接
                _CloseIdleSessionsForOrigin(pending->_poolKey);
                retriedAfterPoolFailure = true;
                CLOG_DEBUG("retry unsent request after pooled session closed path:%s", url._path.c_str());
                req = std::move(pending->_request);
                preparedUrl = pending->_url;
                reusePreparedRequest = true;
                continue;
            }

            if(pending->_requestSent && IsRetryableMethod(curMethod))
            {
                if(!pending->_replayCaptured)
                {
                    CLOG_ERROR("pooled request retry missing replay snapshot path:%s, method:%d", url._path.c_str(), curMethod);
                    res._errCode = Status::Error;
                    co_return res;
                }

                // 已发送的可重放请求同样不得从同批可疑空闲会话重试, 直接新建连接
                _CloseIdleSessionsForOrigin(pending->_poolKey);
                retriedAfterPoolFailure = true;
                CLOG_DEBUG("retry sent request after pooled session closed path:%s", url._path.c_str());
                req = BuildFollowRequest(curMethod, url, pending->_replayBody, pending->_replayHeaders, true, true);
                continue;
            }
        }

        // 重定向: 303 改 GET(HEAD 保持), 301/302 非 GET/HEAD 改 GET, 307/308 保留方法与 body
        if(_followRedirects && (redirectCount < 5) && result._hasResponse)
        {
            const Int32 status = result.GetStatusCode();
            const bool isRedirect = (status == 301) || (status == 302) || (status == 303) || (status == 307) || (status == 308);
            LibString location;
            if(isRedirect)
            {
                if(auto *loc = result._response.GetHeader("location"))
                    location = *loc;
            }

            const auto fragmentPos = location.find('#');
            if(fragmentPos != LibString::npos)
                location = location.substr(0, fragmentPos);

            if(!location.empty())
            {
                if(!pending->_replayCaptured)
                {
                    CLOG_ERROR("redirect missing replay snapshot path:%s, status:%d", url._path.c_str(), status);
                    res._errCode = Status::Error;
                    co_return res;
                }

                HttpUrl nextUrl;
                const Int32 redirectErr = ResolveRedirectUrl(url, location, nextUrl);
                if(redirectErr != Status::Success)
                {
                    res._errCode = redirectErr;
                    co_return res;
                }

                const bool sameOrigin = (nextUrl._isTls == url._isTls) && (nextUrl._port == url._port)
                    && (nextUrl._host.tolower() == url._host.tolower());
                if(url._isTls && !nextUrl._isTls && !_allowHttpsToHttpDowngrade)
                {
                    CLOG_ERROR("blocked https to http downgrade redirect path:%s", nextUrl._path.c_str());
                    res._errCode = Status::Http_BadUrl;
                    co_return res;
                }

                ++redirectCount;
                Int32 nextMethod = curMethod;
                if(status == 303)
                {
                    nextMethod = (curMethod == HttpMethodType::Head) ? HttpMethodType::Head : HttpMethodType::Get;
                }
                else if(((status == 301) || (status == 302))
                    && (curMethod != HttpMethodType::Get) && (curMethod != HttpMethodType::Head))
                {
                    nextMethod = HttpMethodType::Get;
                }

                const bool keepBody = (status == 307) || (status == 308);
                if(!sameOrigin && keepBody && !pending->_replayBody.empty())
                {
                    CLOG_ERROR("blocked cross-origin redirect with request body path:%s", nextUrl._path.c_str());
                    res._errCode = Status::Http_BadUrl;
                    co_return res;
                }

                req = BuildFollowRequest(nextMethod, nextUrl, pending->_replayBody, pending->_replayHeaders, keepBody, sameOrigin);
                req->SetTimeoutMs(requestTimeoutMs);
                CLOG_DEBUG("http redirect %d -> path:%s", status, nextUrl._path.c_str());
                continue;
            }
        }

        co_return result;
    }
}

bool HttpClient::IsOwnerThread() const
{
    return !_ownerPoller || (_ownerPoller == TlsUtil::GetPoller());
}


namespace
{
    bool IsRetryableMethod(Int32 method)
    {
        return (method == HttpMethodType::Get) || (method == HttpMethodType::Head)
            || (method == HttpMethodType::Options) || (method == HttpMethodType::Put)
            || (method == HttpMethodType::Delete);
    }

    LibString MakeAbsoluteUrl(const HttpUrl &url)
    {
        LibString absolute;
        absolute.AppendFormat("%s://%s", url._scheme.c_str(), url.MakeHostHeader().c_str());
        absolute.AppendData(url._path.empty() ? "/" : url._path);
        if(!url._query.empty())
            absolute.AppendData("?").AppendData(url._query);
        return absolute;
    }

    Int32 ResolveRedirectUrl(const HttpUrl &current, const LibString &location, HttpUrl &out)
    {
        const auto schemePos = location.find("://");
        const auto firstDelimiter = location.find_first_of("/?#");
        if((schemePos != LibString::npos)
            && ((firstDelimiter == LibString::npos) || (firstDelimiter > schemePos)))
        {
            const LibString scheme = LibString(location.substr(0, schemePos)).tolower();
            if((scheme == "http") || (scheme == "https"))
                return HttpUrl::Parse(location, out, false);
            return Status::Http_BadUrl;
        }

        const auto colonPos = location.find(':');
        if((colonPos != LibString::npos) && (colonPos > 0)
            && ((firstDelimiter == LibString::npos) || (firstDelimiter > colonPos)))
            return Status::Http_BadUrl; // mailto: 等当前不支持的绝对 URI scheme

        if((location.size() >= 2) && (location[0] == '/') && (location[1] == '/'))
        {
            return HttpUrl::Parse(LibString(current._scheme).AppendData(":").AppendData(location), out, false);
        }

        out = current;
        const auto queryPos = location.find('?');
        LibString reference(location);
        if(queryPos != LibString::npos)
            reference = location.substr(0, queryPos);
        if(queryPos != LibString::npos)
            out._query = location.substr(queryPos + 1);
        else
            out._query.clear();

        if(reference.empty())
        {
            // query-only 引用保留当前 path
            if(queryPos == LibString::npos)
                return Status::Http_BadUrl;
        }
        else if(reference[0] == '/')
        {
            out._path = reference;
        }
        else
        {
            const auto slashPos = current._path.rfind('/');
            out._path = (slashPos == LibString::npos) ? (LibString("/") + reference)
                : (current._path.substr(0, slashPos + 1) + reference);
        }

        if(out._path.empty())
            out._path = "/";
        return Status::Success;
    }

    // 跨源重定向只保留明确表示安全的请求头, 防止自定义鉴权/签名头外泄
    bool IsCrossOriginHeaderAllowed(const LibString &name)
    {
        return (name == "accept") || (name == "accept-language") || (name == "user-agent");
    }

    // 无内容的新请求不得携带描述旧内容的表示/摘要头, 避免对端按旧 body 解码或校验
    bool IsBodyDependentHeader(const LibString &name)
    {
        static const char *s_bodyHeaders[] =
        {
            "content-type", "content-encoding", "content-language", "content-location",
            "content-range", "content-disposition", "content-md5", "digest", "content-digest", "repr-digest"
        };
        for(const char *bodyHeader : s_bodyHeaders)
        {
            if(name == bodyHeader)
                return true;
        }
        return false;
    }

    // 跟随重定向/池失效重试时重建请求
    HttpRequest *BuildFollowRequest(Int32 method, const HttpUrl &url
        , LibString &body, const HttpHeaderSnapshot &headers, bool keepBody, bool sameOrigin)
    {
        auto *nextReq = HttpRequest::NewThreadLocal_HttpRequest(method, MakeAbsoluteUrl(url));

        static const char *s_skipHeaders[] =
        {
            "host", "content-length", "transfer-encoding", "connection",
            "keep-alive", "proxy-connection", "te", "trailer", "upgrade", "expect"
        };

        const bool hasBody = keepBody && !body.empty();
        for(const auto &header : headers)
        {
            const LibString &name = header.first;
            bool skip = false;
            for(const char *skipName : s_skipHeaders)
            {
                if(name == skipName)
                {
                    skip = true;
                    break;
                }
            }

            if(skip || (!hasBody && IsBodyDependentHeader(name)) || (!sameOrigin && !IsCrossOriginHeaderAllowed(name)))
                continue;

            nextReq->AddHeader(name, header.second);
        }

        if(hasBody)
            // 当前 hop 的重放数据不会再使用, 移交给下一跳, 避免快照之后再次复制完整 body
            nextReq->SetBody(std::move(body));

        return nextReq;
    }
    bool IsReusableResponse(const HttpResponse *response)
    {
        if(!response || !response->IsKeepAlive())
            return false;

        // EOF 定界由 parser 在解压/参数处理前标记, 不受 Content-Length 被移除影响
        return !response->IsEofDelimited();
    }
}

void HttpClient::SetKeepAlivePool(bool enable)
{
    if(_keepAlivePool == enable)
        return;

    _keepAlivePool = enable;
    if(!enable)
        _CloseAllIdleSessions();

    _StartPoolSweeper();
}

void HttpClient::SetPoolIdleTimeout(Int64 idleTimeoutMs)
{
    _poolIdleTimeoutMs = (idleTimeoutMs > 0) ? idleTimeoutMs : 0;
    _StartPoolSweeper();
}

void HttpClient::SetAllowHttpsToHttpDowngrade(bool allow)
{
    _allowHttpsToHttpDowngrade = allow;
}

void HttpClient::_StartPoolSweeper()
{
    if(_poolSweepTimer)
    {
        _poolSweepTimer->Cancel();
        LibTimer::DeleteThreadLocal_LibTimer(_poolSweepTimer);
        _poolSweepTimer = NULL;
    }

    if(!_isInited || _closing || !_keepAlivePool || (_poolIdleTimeoutMs <= 0) || !_ownerPoller)
        return;

    auto *timer = LibTimer::NewThreadLocal_LibTimer(_ownerPoller->GetTimerMgr());
    if(!timer)
        return;

    timer->SetTimeOutHandler([this](LibTimer *)
    {
        _CleanupIdleSessions();
    });
    _poolSweepTimer = timer;
    const Int64 interval = std::max<Int64>(50, std::min<Int64>(5000, _poolIdleTimeoutMs / 2));
    timer->Schedule(interval);
}

void HttpClient::SetPoolMaxIdlePerHost(Int32 maxIdlePerHost)
{
    _poolMaxIdlePerHost = (maxIdlePerHost > 0) ? maxIdlePerHost : 0;
    if(_poolMaxIdlePerHost == 0)
        _CloseAllIdleSessions();
}

Int32 HttpClient::GetPooledSessionCountForTest() const
{
    Int32 count = 0;
    for(const auto &iter : _idleSessions)
        count += static_cast<Int32>(iter.second.size());
    return count;
}

Int32 HttpClient::GetReusedSessionCountForTest() const
{
    return _reusedSessionCount;
}

LibString HttpClient::_MakePoolKey(const HttpUrl &url) const
{
    LibString key;
    key.reserve(8 + url._host.size() + 8);
    key.AppendData(url._isTls ? "https://" : "http://");
    const UInt64 hostBegin = key.size();
    key.AppendData(url._host);
    for(UInt64 idx = hostBegin; idx < key.size(); ++idx)
    {
        if((key[idx] >= 'A') && (key[idx] <= 'Z'))
            key[idx] = static_cast<Byte8>(key[idx] + 0x20);
    }
    key.AppendFormat(":%hu", url._port);
    return key;
}

bool HttpClient::_TakeIdleSession(const LibString &key, UInt64 &sessionId, UInt64 &pollerId)
{
    if(_poolMaxIdlePerHost <= 0)
        return false;

    auto iter = _idleSessions.find(key);
    if(iter == _idleSessions.end())
        return false;

    auto &sessions = iter->second;
    while(!sessions.empty())
    {
        auto item = sessions.back();
        sessions.pop_back();
        _idleSessionKeys.erase(item._sessionId);

        const auto *sessionInfo = _sessionBridge ? _sessionBridge->GetSessionInfo(item._sessionId) : NULL;
        if(!sessionInfo)
            continue;
        if(sessionInfo->_reuseForbidden)
        {
            _sessionBridge->CloseSession(item._sessionId);
            continue;
        }

        if((_poolIdleTimeoutMs > 0) && ((LibTime::NowMilliTimestamp() - item._lastUsedMs) > _poolIdleTimeoutMs))
        {
            _sessionBridge->CloseSession(item._sessionId);
            continue;
        }

        sessionId = item._sessionId;
        pollerId = item._pollerId;
        ++_reusedSessionCount;
        return true;
    }

    return false;
}

void HttpClient::_ReturnIdleSession(const LibString &key, UInt64 sessionId, UInt64 pollerId)
{
    if(!_sessionBridge)
        return;

    const auto *sessionInfo = _sessionBridge->GetSessionInfo(sessionId);
    if(!_keepAlivePool || _closing || (_poolMaxIdlePerHost <= 0) || !sessionInfo || sessionInfo->_reuseForbidden)
    {
        _sessionBridge->CloseSession(sessionId);
        return;
    }

    auto &sessions = _idleSessions[key];
    if(static_cast<Int32>(sessions.size()) >= _poolMaxIdlePerHost)
    {
        _sessionBridge->CloseSession(sessionId);
        return;
    }

    HttpIdleSession item;
    item._sessionId = sessionId;
    item._pollerId = pollerId;
    item._lastUsedMs = LibTime::NowMilliTimestamp();
    sessions.push_back(item);
    _idleSessionKeys[sessionId] = key;
}

void HttpClient::_RemoveIdleSession(UInt64 sessionId)
{
    auto keyIter = _idleSessionKeys.find(sessionId);
    if(keyIter != _idleSessionKeys.end())
    {
        auto hostIter = _idleSessions.find(keyIter->second);
        if(hostIter != _idleSessions.end())
        {
            auto &sessions = hostIter->second;
            for(auto sessionIter = sessions.begin(); sessionIter != sessions.end(); ++sessionIter)
            {
                if(sessionIter->_sessionId == sessionId)
                {
                    sessions.erase(sessionIter);
                    break;
                }
            }
            if(sessions.empty())
                _idleSessions.erase(hostIter);
        }
        _idleSessionKeys.erase(keyIter);
        return;
    }

    // 兼容未建索引的旧条目, 正常路径由上面的 O(1) 索引处理
    for(auto iter = _idleSessions.begin(); iter != _idleSessions.end();)
    {
        auto &sessions = iter->second;
        for(auto sessionIter = sessions.begin(); sessionIter != sessions.end();)
        {
            if(sessionIter->_sessionId == sessionId)
                sessionIter = sessions.erase(sessionIter);
            else
                ++sessionIter;
        }
        if(sessions.empty())
            iter = _idleSessions.erase(iter);
        else
            ++iter;
    }
}

void HttpClient::_CleanupIdleSessions()
{
    if(!_sessionBridge || (_poolIdleTimeoutMs <= 0))
        return;

    const Int64 now = LibTime::NowMilliTimestamp();
    for(auto iter = _idleSessions.begin(); iter != _idleSessions.end();)
    {
        auto &sessions = iter->second;
        for(auto sessionIter = sessions.begin(); sessionIter != sessions.end();)
        {
            if((now - sessionIter->_lastUsedMs) > _poolIdleTimeoutMs)
            {
                _sessionBridge->CloseSession(sessionIter->_sessionId);
                _idleSessionKeys.erase(sessionIter->_sessionId);
                sessionIter = sessions.erase(sessionIter);
                continue;
            }

            ++sessionIter;
        }
        if(sessions.empty())
            iter = _idleSessions.erase(iter);
        else
            ++iter;
    }
}

void HttpClient::_CloseAllIdleSessions()
{
    for(auto &iter : _idleSessions)
    {
        for(auto &item : iter.second)
        {
            if(_sessionBridge)
                _sessionBridge->CloseSession(item._sessionId);
        }
    }
    _idleSessions.clear();
    _idleSessionKeys.clear();
}

/*
 * 关闭并删除同origin的全部空闲会话, 让池失效后的重试直接建立新连接
 * @param originKey _MakePoolKey生成的scheme://host:port键, 仅影响该origin且不影响正在使用的会话
*/
void HttpClient::_CloseIdleSessionsForOrigin(const LibString &originKey)
{
    // 1. 只处理当前origin; 同批Session可能有相同固定生命周期, 其余空闲连接也可能已失效但事件尚未到达
    auto iter = _idleSessions.find(originKey);
    if(iter == _idleSessions.end())
        return;

    // 2. 先对bridge发起关闭, 再同步删除二级索引和主容器, 后续Take/重试不会再取出这些会话
    for(const auto &item : iter->second)
    {
        if(_sessionBridge)
            _sessionBridge->CloseSession(item._sessionId);
        _idleSessionKeys.erase(item._sessionId);
    }
    _idleSessions.erase(iter);
}

bool HttpClient::_TryAcquireOriginSlot(SmartPtr<HttpPendingRequest, AutoDelMethods::Release> pending)
{
    if(_maxActiveConnectionsPerOrigin <= 0)
        return true;

    auto &state = _originStates[pending->_poolKey];
    if(state._activeConnections < _maxActiveConnectionsPerOrigin)
    {
        ++state._activeConnections;
        pending->_originSlotHeld = true;
        return true;
    }

    if(!pending->_originWaitLocker)
        pending->_originWaitLocker = CoLocker::NewThreadLocal_CoLocker();
    if(!pending->_originWaitLocker)
        return false;

    pending->_originQueued = true;
    state._waiters.push_back(pending);
    return false;
}

void HttpClient::_RemoveOriginWaiter(HttpPendingRequest *pending)
{
    auto iter = _originStates.find(pending->_poolKey);
    if(iter == _originStates.end())
        return;

    auto &waiters = iter->second._waiters;
    for(auto waiter = waiters.begin(); waiter != waiters.end(); ++waiter)
    {
        if(waiter->AsSelf() == pending)
        {
            waiters.erase(waiter);
            break;
        }
    }
    // 保留空的 origin 条目, 避免每请求重建 map 节点; 容量受 origin 数量约束
}

void HttpClient::_ReleaseOriginSlot(const LibString &originKey)
{
    auto iter = _originStates.find(originKey);
    if(iter == _originStates.end())
        return;

    auto &state = iter->second;
    if(state._activeConnections > 0)
        --state._activeConnections;

    if(!_closing)
    {
        while(!state._waiters.empty())
        {
            auto waiter = state._waiters.front();
            state._waiters.pop_front();
            if(waiter->IsCompleted() || waiter->_originSlotHeld)
                continue;

            waiter->_originQueued = false;
            waiter->_originSlotHeld = true;
            ++state._activeConnections;
            if(waiter->_originWaitLocker)
                waiter->_originWaitLocker->Sinal();
            break;
        }
    }

    // 保留空 origin 条目供后续请求复用, 是否可退出由 active/waiters 判断
}

void HttpClient::_CompleteRequest(SmartPtr<HttpPendingRequest, AutoDelMethods::Release> pending, Int32 errCode, HttpResponse *response)
{
    if(!pending->Complete(errCode, response))
    {
        return;
    }

    const bool wasQueued = pending->_originQueued;
    if(wasQueued)
    {
        _RemoveOriginWaiter(pending.AsSelf());
        pending->_originQueued = false;
    }

    if(pending->_handshakeLocker)
        pending->_handshakeLocker->Broadcast();
    if(pending->_sessionId)
    {
        _sessionRefPending.erase(pending->_sessionId);
        if(pending->_reusable && !_closing && _keepAlivePool)
        {
            // 可复用: 放回连接池, 省掉下次的 TCP/TLS 握手
            _ReturnIdleSession(pending->_poolKey, pending->_sessionId, pending->_pollerId);
        }
        // 关闭中走优雅关闭: 请求不一定已经全部发出, 要等可发送数据排空再真正关会话
        else if(_closing)
            _sessionBridge->CloseSessionGracefully(pending->_sessionId, _closeCheckIntervalMs, _closeMaxWaitMs);
        else
            _sessionBridge->CloseSession(pending->_sessionId);
    }
    _active.erase(pending);
    if(wasQueued && pending->_originWaitLocker)
        pending->_originWaitLocker->Sinal();

    // 调用方完成不等于底层建连/握手已经退出; slot 由统一入口按 driver 状态释放
    _TryReleaseOriginSlot(pending);
}

void HttpClient::_TryReleaseOriginSlot(SmartPtr<HttpPendingRequest, AutoDelMethods::Release> pending)
{
    if(!pending || !pending->IsCompleted() || pending->_driverRunning || !pending->_originSlotHeld)
        return;

    pending->_originSlotHeld = false;
    _ReleaseOriginSlot(pending->_poolKey);
}

bool HttpClient::_IsReadyToRelease() const
{
    if((_inFlightRequests != 0) || !_active.empty() || !_sessionRefPending.empty())
        return false;
    for(const auto &iter : _originStates)
    {
        if((iter.second._activeConnections != 0) || !iter.second._waiters.empty())
            return false;
    }
    if(!_sessionBridge)
        return true;

    return (_sessionBridge->GetLiveSessionCount() == 0)
        && (_sessionBridge->GetInFlightDriverCount() == 0)
        && (_sessionBridge->GetPendingCloseTaskCount() == 0)
        && (_sessionBridge->GetPendingIoTaskCount() == 0);
}

CoTask<void> HttpClient::Shutdown()
{
    if(!IsOwnerThread())
    {
        CLOG_ERROR("http shutdown must run on owner poller");
        co_return;
    }
    if(_shutdownComplete)
        co_return;
    if(_closing)
    {
        // 重入调用不再挂起第二个协程, 避免首次调用返回并 Release 后其他关闭协程访问已释放对象
        CLOG_WARN("http client shutdown is already in progress, duplicate call returns before completion");
        co_return;
    }

    _closing = true;
    CLOG_INFO("client shutdown");

    _CloseAllIdleSessions();
    if(_poolSweepTimer)
    {
        _poolSweepTimer->Cancel();
        LibTimer::DeleteThreadLocal_LibTimer(_poolSweepTimer);
        _poolSweepTimer = NULL;
    }

    const std::vector<SmartPtr<HttpPendingRequest, AutoDelMethods::Release>> pendings(_active.begin(), _active.end());
    for(auto pending : pendings)
    {
        pending->_allowFollow = false;
        _CompleteRequest(pending, Status::Http_SessionClosed);
    }

    if(_sessionBridge)
    {
        _sessionCloseErrors.clear();
        _sessionBridge->ClearHandlers();
        _sessionBridge->CloseAllSessions(true, _closeCheckIntervalMs, _closeMaxWaitMs);
    }

    // 只有全部协程和网络任务退出后才允许返回; 到期强关也不能提前放行 Release
    const Int64 forceCloseDeadlineMs = LibTime::NowMilliTimestamp() + _closeMaxWaitMs;
    bool forcedClose = false;
    while(!_IsReadyToRelease())
    {
        if(!forcedClose && (LibTime::NowMilliTimestamp() >= forceCloseDeadlineMs))
        {
            forcedClose = true;
            CLOG_ERROR("http shutdown wait exceeded deadline, force close sessions, requests:%d, drivers:%d, active:%d, queued:%d, sessionRefs:%llu"
                , _inFlightRequests, _sessionBridge ? _sessionBridge->GetInFlightDriverCount() : 0
                , GetActiveOriginConnectionCountForTest(), GetQueuedOriginRequestCountForTest()
                , static_cast<UInt64>(_sessionRefPending.size()));
            if(_sessionBridge)
                _sessionBridge->CloseAllSessions(false);
        }
        co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromSeconds(1));
    }

    _shutdownComplete = true;
    CLOG_INFO("client shutdown complete");
    co_return;
}

void HttpClient::_CleanupFailedInit(bool bridgeInited)
{
    if(_ownerPoller && _sessionDestroyListenerStub)
    {
        _ownerPoller->GetEventManager()->RemoveListener(_sessionDestroyListenerStub);
        _sessionDestroyListenerStub = 0;
    }
    if(_poolSweepTimer)
    {
        _poolSweepTimer->Cancel();
        LibTimer::DeleteThreadLocal_LibTimer(_poolSweepTimer);
        _poolSweepTimer = NULL;
    }
    if(_sessionBridge)
    {
        auto *bridge = _sessionBridge;
        _sessionBridge = NULL;
        if(bridgeInited)
        {
            bridge->WillClose();
            bridge->Close();
        }
        bridge->Release();
    }
    if(_tlsContext)
    {
        HttpTlsContext::DeleteThreadLocal_HttpTlsContext(_tlsContext);
        _tlsContext = NULL;
    }
    _ownerPoller = NULL;
    _isInited = false;
}

Int32 HttpClient::Init()
{
    if(_closing)
        return Status::Http_SessionClosed;

    // 重复 Init 会重建 tls 上下文/session bridge 并重复注册监听, 这里保持幂等
    if(_isInited)
        return Status::Success;

    if(UNLIKELY(!_pollerMgr))
    {
        CLOG_ERROR("have no owner poller, poller mgr");
        return Status::ParamError;
    }

    if(_baseUrlErr != Status::Success)
    {
        CLOG_ERROR("url is bad err:%d, baseUrl:%s", _baseUrlErr, _baseUrl.ToString().c_str());
        return _baseUrlErr;
    }

    if(_baseUrl._host.empty())
    {
        CLOG_ERROR("url is empty");
        return Status::Http_BadUrl;
    }
    
    if(_baseUrl._isTls)
    {
        const Int32 err = _EnsureTlsContext();
        if(err != Status::Success)
        {
            CLOG_ERROR("init http tls context fail err:%d, _verifyPeer:%d, _caFile:%s", err, _verifyPeer, _caFile.c_str());
            return err;
        }
    }

    // 工作线程事件循环
    _ownerPoller = TlsUtil::GetPoller();

    // 初始化session bridge
    _sessionRefPending.reserve(64);
    _originStates.reserve(16);
    _idleSessionKeys.reserve(64);
    _sessionBridge = HttpSessionBridge::NewThreadLocal_HttpSessionBridge(HttpStackMode::Client);
    if(!_sessionBridge)
        return Status::Error;
    _sessionBridge->SetInterfaceTypeId(KERNEL_NS::RttiUtil::GetTypeId<KERNEL_NS::ISessionBridge>());
    auto *config = _pollerMgr->GetConfig();
    auto tcpPollerMgr = _pollerMgr->GetComp<TcpPollerMgr>();
    if(_baseUrl._isTls)
        _sessionBridge->SetTlsContext(_tlsContext);
    _sessionBridge->SetNetConfig(*config);
    _sessionBridge->SetTcpPollerMgr(tcpPollerMgr);
    _sessionBridge->SetPollerMgr(_pollerMgr);
    _sessionBridge->SetPoller(_ownerPoller);
    _sessionBridge->SetMaxBodyBytes(_maxBodyBytes);
    _sessionBridge->SetJsonPreParse(_jsonPreParse, _jsonPreParseMaxBytes);

    // 会话创建
    auto eventMgr = _ownerPoller->GetEventManager();
    _sessionDestroyListenerStub = eventMgr->AddListener(EventEnums::SESSION_WILL_DESTROY, this, &HttpClient::_OnSessionDestroyEv);

    // sessio bridge 回调
    auto response = [this](UInt64 sessionId, HttpResponse *res, bool reuseAllowed)
    {
        _OnResponse(sessionId, res, reuseAllowed);
    };
    _sessionBridge->SetResponseHandler(KERNEL_CREATE_CLOSURE_DELEGATE(response, void, UInt64, HttpResponse *, bool));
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
        _CleanupFailedInit(false);
        return err;
    }
    err = _sessionBridge->Start();
    if(err != Status::Success)
    {
        CLOG_ERROR("start session bridge fail err:%d, url:%s", err, _baseUrl.ToString().c_str());
        _CleanupFailedInit(true);
        return err;
    }
    
    _isInited = true;

    // keep-alive 池清理定时器(运行时可被 SetPoolIdleTimeout 重建)
    _StartPoolSweeper();

    CLOG_INFO("url:%s", _baseUrl.ToString().c_str());
    return Status::Success;
}

void HttpClient::_OnSessionDestroyEv(LibEvent *ev)
{
    if(ev->GetParam(EventParams::SESSION_BRIDGE).AsPtr<ISessionBridge>() != _sessionBridge)
        return;

    auto sessionId = ev->GetParam(EventParams::SESSION_ID).AsUInt64();
    auto closeReason = ev->GetParam(EventParams::SESSION_CLOSE_REASON).AsInt32();
    _RemoveIdleSession(sessionId);

    auto iter = _sessionRefPending.find(sessionId);
    if(iter == _sessionRefPending.end())
    {
        _sessionCloseErrors.erase(sessionId);
        return;
    }

    // 会话被销毁时一并完成 pending: 已发出的请求不应让调用方等满总超时
    auto pending = iter->second;
    _sessionRefPending.erase(iter);
    pending->_sessionId = 0;

    Int32 errCode = Status::Http_SessionClosed;
    auto errorIter = _sessionCloseErrors.find(sessionId);
    if(errorIter != _sessionCloseErrors.end())
    {
        errCode = errorIter->second;
        _sessionCloseErrors.erase(errorIter);
    }

    // SESSION_CLOSE_REASON 是 CloseSessionInfo 枚举/位图, 不是 Status; 对外统一为会话关闭
    CLOG_DEBUG("http session destroyed session:%llu close reason:%d", sessionId, closeReason);
    _CompleteRequest(pending, errCode);
}

void HttpClient::_OnResponse(UInt64 sessionId, HttpResponse *response, bool reuseAllowed)
{
    auto iter = _sessionRefPending.find(sessionId);
    if(iter != _sessionRefPending.end())
    {
        auto pending = iter->second;
        pending->_reusable = _keepAlivePool && reuseAllowed && IsReusableResponse(response);
        _CompleteRequest(pending, Status::Success, response);
    }
    else
    {
        // 没有 pending 的最终响应不能分配给未来请求; 立即剔除空闲连接并关闭, 防止响应错配
        CLOG_WARN("unexpected response without pending request, session id:%llu", sessionId);
        _RemoveIdleSession(sessionId);
        if(_sessionBridge)
            _sessionBridge->CloseSession(sessionId);
    }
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
    // 关闭通知可能早于 Session 销毁事件, 先同步剔除空闲池项, 避免窗口内再次取出
    _RemoveIdleSession(sessionId);
    auto iter = _sessionRefPending.find(sessionId);
    if(iter != _sessionRefPending.end())
    {
        auto pending = iter->second;
        _sessionRefPending.erase(iter);
        pending->_sessionId = 0;

        // 仅透传 HTTP 协议栈明确产生的 Status; 小型 close reason/位图统一映射为 SessionClosed
        const bool isHttpError = (errCode >= Status::Http_HeaderTooLarge) && (errCode <= Status::Http_RequestNotSent);
        const Int32 mappedErr = isHttpError ? errCode : Status::Http_SessionClosed;
        _sessionCloseErrors[sessionId] = mappedErr;
        _CompleteRequest(pending, mappedErr);
    }
}


Int32 HttpClient::_EnsureTlsContext()
{
    if(_tlsContext)
        return Status::Success;

    _tlsContext = HttpTlsContext::NewThreadLocal_HttpTlsContext();
    if(!_tlsContext)
        return Status::Error;
    const Int32 err = _tlsContext->InitClient(_verifyPeer, _caFile, _clientCertFile, _clientKeyFile);
    if(err != Status::Success)
    {
        HttpTlsContext::DeleteThreadLocal_HttpTlsContext(_tlsContext);
        _tlsContext = NULL;
        return err;
    }

    if(_sessionBridge)
        _sessionBridge->SetTlsContext(_tlsContext);

    CLOG_INFO("http client tls context created on demand, verifyPeer:%d, caFile:%s", _verifyPeer, _caFile.c_str());
    return Status::Success;
}

Int32 HttpClient::_ResolveRequestUrl(HttpRequest *request, HttpUrl &out)
{
    if(!request)
        return Status::ParamError;
    LibString requestPath = request->GetPath();
    const auto schemePos = requestPath.find("://");
    const LibString requestScheme = (schemePos == LibString::npos) ? LibString()
        : LibString(requestPath.substr(0, schemePos)).tolower();
    if((requestScheme == "http") || (requestScheme == "https"))
    {
        const Int32 err = HttpUrl::Parse(requestPath, out, false);
        if(err != Status::Success)
            return err;
        LibString mergedQuery = out._query;
        if(!request->GetQuery().empty())
        {
            if(!mergedQuery.empty())
                mergedQuery.AppendData("&");
            mergedQuery.AppendData(request->GetQuery());
        }
        request->SetPath(out._path);
        request->SetQuery(mergedQuery);
    }
    else
    {
        const auto inlineQueryPos = requestPath.find('?');
        if(inlineQueryPos != LibString::npos)
        {
            LibString mergedQuery = requestPath.substr(inlineQueryPos + 1);
            requestPath = requestPath.substr(0, inlineQueryPos);
            request->SetPath(requestPath);
            if(!request->GetQuery().empty())
            {
                if(!mergedQuery.empty())
                    mergedQuery.AppendData("&");
                mergedQuery.AppendData(request->GetQuery());
            }
            request->SetQuery(mergedQuery);
        }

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
    // out 必须表示实际 request-target(含 GET AddParam 编码), 后续重定向/重试都以此为当前 hop
    const LibString &actualTarget = request->GetRequestTarget();
    const auto actualQueryPos = actualTarget.find('?');
    out._path = actualTarget;
    out._query.clear();
    if(actualQueryPos != LibString::npos)
    {
        out._path = actualTarget.substr(0, actualQueryPos);
        out._query = actualTarget.substr(actualQueryPos + 1);
    }

    const auto hasControlCharacter = [](const LibString &value)
    {
        for(UInt64 idx = 0; idx < value.size(); ++idx)
        {
            const unsigned char ch = static_cast<unsigned char>(value[idx]);
            if((ch <= 0x20) || (ch == 0x7f))
                return true;
        }
        return false;
    };
    if(hasControlCharacter(request->GetPath()) || hasControlCharacter(request->GetQuery()))
        return Status::Http_BadUrl;

    // 单请求可以用完整 url 覆盖基础 url, 但 TLS 上下文只在 Init 时按基础 url 创建
    if(out._isTls && !_tlsContext)
    {
        // http base 跟随 https 重定向/直接请求: 按需创建 TLS 上下文
        const Int32 tlsErr = _EnsureTlsContext();
        if(tlsErr != Status::Success)
        {
            CLOG_ERROR("create tls context for https request fail err:%d, url:%s", tlsErr, out.ToString().c_str());
            return tlsErr;
        }
    }
    if(!request->GetHeader("accept-encoding"))
        request->SetHeader("Accept-Encoding", "gzip");

    request->SetHeader("Host", out.MakeHostHeader());
    request->SetKeepAlive(_keepAlivePool);
    return Status::Success;
}

#ifdef ENABLE_TEST_SERVICE
void HttpClient::SetReplaySnapshotDelayForTest(Int32 delayMs)
{
    g_httpReplaySnapshotDelayMsForTest.store(delayMs > 0 ? delayMs : 0, std::memory_order_release);
}
#endif

void HttpClient::_CaptureReplaySnapshot(SmartPtr<HttpPendingRequest, AutoDelMethods::Release> &pending)
{
    if(pending->_replayCaptured || (pending->_request.AsSelf() == NULL))
        return;

    const auto *request = pending->_request.AsSelf();
    // 池复用请求需要覆盖所有方法: I/O 若能明确证明零字节未发, POST/PATCH 也可安全重放一次
    const bool needPoolRetrySnapshot = pending->_reusedSession && pending->_allowPoolRetry;
    if(!_followRedirects && !needPoolRetrySnapshot)
        return;

    // 快照只在 owner 线程、SendRequest 转移所有权前生成. 新建连接且未启用重定向时,
    // 不会发生池会话失效重试, 不再仅因开启连接池就复制完整 body/header.
    request->GetAllHeaderPairs(pending->_replayHeaders);
    if(!request->GetBody().empty())
        pending->_replayBody = request->GetBody();
#ifdef ENABLE_TEST_SERVICE
    const Int32 snapshotDelayMs = g_httpReplaySnapshotDelayMsForTest.exchange(0, std::memory_order_acq_rel);
    if(snapshotDelayMs > 0)
        std::this_thread::sleep_for(std::chrono::milliseconds(snapshotDelayMs));
#endif
    pending->_replayCaptured = true;
    ++_replaySnapshotCountForTest;
}


CoTask<void> HttpClient::_DriveRequest(SmartPtr<HttpPendingRequest, AutoDelMethods::Release> pending)
{
    // driver 计数由投递方登记/反登记; 协程恢复后若 pending 已完成, 只允许访问 bridge/pending
    auto *bridge = _sessionBridge;
    const Int64 closeCheckIntervalMs = _closeCheckIntervalMs;
    const Int64 closeMaxWaitMs = _closeMaxWaitMs;

    if(!pending->IsCompleted() && !_TryAcquireOriginSlot(pending))
    {
        if(!pending->_originWaitLocker)
        {
            _CompleteRequest(pending, Status::Error);
            co_return;
        }

        const Int32 waitErr = co_await pending->_originWaitLocker->Wait();
        if(pending->IsCompleted())
            co_return;
        if((waitErr != Status::Success) || !pending->_originSlotHeld)
        {
            _CompleteRequest(pending, waitErr == Status::Success ? Status::Error : waitErr);
            co_return;
        }
    }

    do
    {
        if(pending->IsCompleted())
            break;
        // origin 排队恢复后、取池前统一复查总预算, 超时请求不得再进入任何发送分支
        if(LibTime::NowMilliTimestamp() >= pending->_deadLineMs)
        {
            _CompleteRequest(pending, Status::CoTaskTimeout);
            break;
        }

        // keep-alive 池: 命中空闲会话直接复用, 省掉 TCP/TLS 握手
        if(_keepAlivePool)
        {
            UInt64 pooledSessionId = 0;
            UInt64 pooledPollerId = 0;
            if(_TakeIdleSession(pending->_poolKey, pooledSessionId, pooledPollerId))
            {
                pending->_sessionId = pooledSessionId;
                pending->_pollerId = pooledPollerId;
                pending->_reusedSession = true;
                _sessionRefPending[pooledSessionId] = pending;
                _CaptureReplaySnapshot(pending);
                // 大 body 快照也可能耗时, 实际取请求发送前再做最终准入
                if(LibTime::NowMilliTimestamp() >= pending->_deadLineMs)
                {
                    _CompleteRequest(pending, Status::CoTaskTimeout);
                    break;
                }
                auto *request = pending->_request.pop();
                if(!bridge->TrySendRequest(pooledSessionId, request))
                {
                    // 未投递成功时所有权仍属于当前 hop, 上层可原样重试任意方法
                    pending->_request = request;
                    _CompleteRequest(pending, Status::Http_SessionClosed);
                    break;
                }

                pending->_requestSent = true;
                CLOG_DEBUG("http request reuse pooled session:%llu url:%s", pooledSessionId, pending->_url.ToString().c_str());
                break;
            }
        }

        auto targetAddr = pending->_url.MakeAddrConfig();
        targetAddr._ipPreference = static_cast<AddrIpConfig::IpPreference>(_ipPreference);
        const Int64 remainingMs = pending->_deadLineMs - LibTime::NowMilliTimestamp();
        if(remainingMs <= 0)
        {
            _CompleteRequest(pending, Status::CoTaskTimeout);
            break;
        }

        // 总预算覆盖所有候选IP; 单次周期按"候选数 × 每IP重试数"切分,
        // 既能在一轮内尝试全部候选, 又由底层绝对截止点阻止任何后续重试越过总预算
        targetAddr._totalTimeoutMs = remainingMs;
        const Int64 retriesPerIp = 4;
        const Int64 maxAttempts = retriesPerIp * std::max<Int64>(1, static_cast<Int64>(targetAddr._mostSwitchIpCount) + 1);
        const Int64 timeoutMs = std::max<Int64>(1, remainingMs / maxAttempts);
        auto connectResult = co_await bridge->AsyncConnect(targetAddr, pending->_url._port
            , pending->_url._isTls ? HttpProtocolStackType::HTTPS : HttpProtocolStackType::HTTP
            , AddrIpConfig(), 0, PacketOptions(), 3, timeoutMs, NULL);

        // 连接结果晚于总 deadline 时不再进入握手/发送; 晚到成功由下方统一关闭
        if(!pending->IsCompleted() && (LibTime::NowMilliTimestamp() >= pending->_deadLineMs))
            _CompleteRequest(pending, Status::CoTaskTimeout);

        // 请求完成
        if(pending->IsCompleted())
        {
            // 请求可能还有数据没发完, 走优雅关闭
            if(connectResult._errCode == Status::Success)
                bridge->CloseSessionGracefully(connectResult._sessionId, closeCheckIntervalMs, closeMaxWaitMs);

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
        auto sessionInfo = bridge->GetSessionInfo(connectResult._sessionId);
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
            if(!bridge->StartTlsClient(pending->_sessionId, pending->_url._host))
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
        _CaptureReplaySnapshot(pending);
        // TLS 握手与快照完成后统一执行发送前最终 deadline 检查
        if(LibTime::NowMilliTimestamp() >= pending->_deadLineMs)
        {
            _CompleteRequest(pending, Status::CoTaskTimeout);
            break;
        }
        auto *request = pending->_request.pop();
        if(!bridge->TrySendRequest(pending->_sessionId, request))
        {
            pending->_request = request;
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
