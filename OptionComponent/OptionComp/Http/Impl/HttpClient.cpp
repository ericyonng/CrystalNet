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
#include <OptionComp/Http/Impl/HttpGzip.h>
#include <cstdlib>
#include <OptionComp/Http/Impl/HttpTlsContext.h>

#include "HttpPendingRequest.h"
#include "OptionComp/Http/Impl/HttpSessionBridge.h"
#include "service/common/EventParams.h"

KERNEL_BEGIN

namespace
{
    // 定义在下方匿名命名空间, 这里前置声明供 Request 使用
    HttpRequest *BuildFollowRequest(Int32 method, const LibString &path, const LibString &query
        , const LibString &body, const std::map<LibString, LibString> &headers, bool keepBody, bool sameHost);
    bool IsSameOriginLocation(const LibString &location, const LibString &curHost, bool curIsTls, UInt16 curPort);
}

namespace
{
}

HttpClient::HttpClient(IPollerMgr *pollerMgr, const LibString &url)
    :_pollerMgr(pollerMgr)
{
    SetBaseUrl(url);
}

HttpClient::~HttpClient()
{
    // 先发起关闭: 完成在途请求、摘掉回调、优雅关闭会话
    Shutdown();

    // 释放后会话仍在 I/O 线程异步关闭, 必须摘掉本对象的会话销毁监听, 否则事件会打到已释放的 client
    if(_ownerPoller && _sessionDestroyListenerStub)
    {
        _ownerPoller->GetEventManager()->RemoveListener(_sessionDestroyListenerStub);
        _sessionDestroyListenerStub = 0;
    }

    if(!_active.empty())
        CLOG_ERROR("release http client with pendings:%llu, network callback may touch released object", static_cast<UInt64>(_active.size()));

    auto *bridge = _sessionBridge;
    auto *tlsContext = _tlsContext;
    _sessionBridge = NULL;
    _tlsContext = NULL;
    if(!bridge && !tlsContext)
        return;

    if(!bridge)
    {
        // 没有 bridge 时 TLS 上下文没有会话在用, 直接释放
        HttpTlsContext::DeleteThreadLocal_HttpTlsContext(tlsContext);
        return;
    }

    // 会话关闭是投递到 I/O poller 异步完成的, 这里 post 一个异步协程轮询等待
    // "会话清空 + 请求驱动协程退出"后再释放 bridge(内含协议栈)与 TLS 上下文, 不阻塞 owner poller
    // 截止时间要比优雅关闭的兜底时间更长, 让优雅关闭先走完
    const Int64 deadLineMs = LibTime::NowMilliTimestamp() + _closeMaxWaitMs + 5000;
    PostCaller([bridge, tlsContext, deadLineMs]() -> CoTask<void>
    {
        while(((bridge->GetLiveSessionCount() != 0) || (bridge->GetInFlightDriverCount() != 0)))
        {
            co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(10));
        }

        if((bridge->GetLiveSessionCount() != 0) || (bridge->GetInFlightDriverCount() != 0))
        {
            CLOG_ERROR_GLOBAL(HttpClient, "release http bridge while sessions:%llu, drivers:%d still alive"
                , bridge->GetLiveSessionCount(), bridge->GetInFlightDriverCount());
        }

        bridge->WillClose();
        bridge->Close();
        bridge->Release();

        if(tlsContext)
            HttpTlsContext::DeleteThreadLocal_HttpTlsContext(tlsContext);

        co_return;
    });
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
    _ipPreference = enable ? static_cast<Int32>(AddrIpConfig::Ipv4Only) : static_cast<Int32>(AddrIpConfig::Ipv4First);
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

    if(_closing)
    {
        CLOG_ERROR("http client is closing, url:%s req:%s", _baseUrl.ToString().c_str(), req->GetPath().c_str());
        res._errCode = Status::Http_SessionClosed;
        co_return res;
    }


    // 超时统一由 HttpClient::SetTimeout 负责(唯一超时源), 不接受对返回的 CoTask 再 SetTimeout:
    // 两个超时源会互相冲突, 且任务级超时是靠 ForceAwake 打断协程, 会与 Http 的等待/回收流程打架.
    // 检测到误用就摘掉它的定时器并告警, 回退到 client 超时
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
    for(;;)
    {
        const Int32 curMethod = req->GetMethod();
        // form/multipart body 在 Serialize 时才生成: 重定向/重试重建请求前必须显式算出来, 否则丢掉 body
        LibString curBody = req->GetBody();
        if(curBody.empty()
            && ((curMethod == HttpMethodType::Post) || (curMethod == HttpMethodType::Put) || (curMethod == HttpMethodType::Patch)))
        {
            curBody = req->BuildFormBody();
        }

        // 有效 body 非空但缺 Content-Type(form 由 Serialize 的副本补, 重定向/重试拿不到): 补到原请求上
        if(!curBody.empty() && (req->GetHeader("content-type") == NULL))
            req->SetHeader("Content-Type", "application/x-www-form-urlencoded");

        HttpUrl url;
        const Int32 resolveErr = _ResolveRequestUrl(req.AsSelf(), url);
        if(resolveErr != Status::Success)
        {
            CLOG_ERROR("_ResolveRequestUrl fail err:%d, url:%s, req:%s", resolveErr, _baseUrl.ToString().c_str(), req->GetPath().c_str());
            res._errCode = resolveErr;
            co_return res;
        }

        // pop() 要求引用计数为 1: 先把重建请求需要的信息拷出来(目标含 query, 头用于重定向/重试)
        const LibString curTarget = req->BuildRequestTarget();
        const auto curHeaders = req->GetHeaders();
        LibString curPath = curTarget;
        LibString curQuery;
        const auto targetQueryPos = curTarget.find('?');
        if(targetQueryPos != LibString::npos)
        {
            curQuery = curTarget.substr(targetQueryPos + 1);
            curPath = curTarget.substr(0, targetQueryPos);
        }

        const Int64 nowTime = LibTime::NowMilliTimestamp();
        SmartPtr<HttpPendingRequest, AutoDelMethods::Release> pending = HttpPendingRequest::NewThreadLocal_HttpPendingRequest();
        pending->_request = req.pop();
        pending->_url = url;
        pending->_timeout = _timeout;
        pending->_deadLineMs = nowTime + _timeout.GetTotalMilliSeconds();
        _active.insert(pending);

        // 异步请求
        PostCaller([this, pending]()-> CoTask<void>
        {
            co_await _DriveRequest(pending);
        });

        // 等待response返回(用剩余预算, 连接/握手/Https 都算在同一次超时里)
        Int32 waitErr = Status::Success;
        if(!pending->IsCompleted())
        {
            const Int64 leftMs = std::max<Int64>(1, pending->_deadLineMs - LibTime::NowMilliTimestamp());
            waitErr = co_await pending->_resultLocker->TimeWait(TimeSlice::FromMilliSeconds(leftMs));
        }

        if(!pending->IsCompleted())
        {
            // 调用方等不到(总超时): 按超时结束请求, 回收 session
            res._errCode = waitErr == Status::Success ? Status::CoTaskTimeout : waitErr;
            _CompleteRequest(pending, Status::CoTaskTimeout);
            co_return res;
        }

        HttpResult result = std::move(pending->_result);

        // 池复用的会话被服务端关闭(常见于 keep-alive 竞态): 换新连接重试一次
        if(!retriedAfterPoolFailure && pending->_reusedSession && (result._errCode == Status::Http_SessionClosed))
        {
            retriedAfterPoolFailure = true;
            CLOG_DEBUG("retry request after pooled session closed url:%s", curPath.c_str());
            SmartPtr<HttpRequest, AutoDelMethods::Release> retryReq = BuildFollowRequest(curMethod, curPath, curQuery, curBody, curHeaders, true, true);
            req = retryReq;
            continue;
        }

        // 重定向: 303 改 GET(HEAD 保持), 301/302 非 GET/HEAD 改 GET, 307/308 保留方法与 body
        if((redirectCount < 5) && result._hasResponse)
        {
            const Int32 status = result.GetStatusCode();
            const bool isRedirect = (status == 301) || (status == 302) || (status == 303) || (status == 307) || (status == 308);
            LibString location;
            if(isRedirect)
            {
                if(auto *loc = result._response.GetHeader("location"))
                    location = *loc;
            }

            // 剥掉 fragment(#...) 后再处理
            const auto fragmentPos = location.find('#');
            if(fragmentPos != LibString::npos)
                location = location.substr(0, fragmentPos);

            if(!location.empty())
            {
                // 默认拦截 https -> http 降级重定向
                if(url._isTls && !_allowHttpsToHttpDowngrade
                    && (location.tolower().find("http://") == 0))
                {
                    CLOG_ERROR("blocked https to http downgrade redirect:%s", location.c_str());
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
                const bool sameHost = IsSameOriginLocation(location, url._host, url._isTls, url._port);

                LibString nextPath = location;
                const bool schemeRelative = (location.size() >= 2) && (location[0] == '/') && (location[1] == '/');
                const bool queryOnly = (location[0] == '?');
                if(queryOnly)
                {
                    // ?query: 保留当前路径, 只替换 query
                    nextPath = curPath + location;
                }
                else if(schemeRelative)
                {
                    // //host/path: 用当前 scheme 补全成绝对 URL
                    nextPath = LibString(url._isTls ? "https:" : "http:").AppendData(location);
                }
                else if((location.find("://") == LibString::npos) && (location[0] != '/'))
                {
                    const auto slashPos = curPath.rfind('/');
                    nextPath = (slashPos == LibString::npos) ? (LibString("/") + location)
                        : (curPath.substr(0, slashPos + 1) + location);
                }

                LibString nextQuery;
                const auto queryPos = nextPath.find('?');
                if(queryPos != LibString::npos)
                {
                    nextQuery = nextPath.substr(queryPos + 1);
                    nextPath = nextPath.substr(0, queryPos);
                }

                SmartPtr<HttpRequest, AutoDelMethods::Release> nextReq = BuildFollowRequest(nextMethod, nextPath, nextQuery, curBody, curHeaders, keepBody, sameHost);
                req = nextReq;
                CLOG_DEBUG("http redirect %d -> %s", status, nextPath.c_str());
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
    // 响应是否允许复用连接: Connection: close / HTTP1.0 无 keep-alive 都不可复用
    // 跟随重定向/池失效重试时重建请求: 复制非逐跳头; 跨主机不携带鉴权头
    HttpRequest *BuildFollowRequest(Int32 method, const LibString &path, const LibString &query
        , const LibString &body, const std::map<LibString, LibString> &headers, bool keepBody, bool sameHost)
    {
        auto *nextReq = HttpRequest::NewThreadLocal_HttpRequest(method, path);
        if(!query.empty())
            nextReq->SetQuery(query);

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

            if(skip || (!hasBody && (name == "content-type")))
                continue;

            if(!sameHost && ((name == "authorization") || (name == "cookie") || (name == "proxy-authorization")))
                continue;

            nextReq->SetHeader(name, header.second);
        }

        if(hasBody)
            nextReq->SetBody(body);

        return nextReq;
    }

    struct UrlOrigin
    {
        LibString _scheme;
        LibString _host;
        UInt16 _port = 0;
    };

    // 解析绝对 URL 的 scheme/host/port(缺省端口按 scheme 补全); 非绝对 URL 返回 false
    bool ParseUrlOrigin(const LibString &location, UrlOrigin &origin)
    {
        const auto schemePos = location.find("://");
        if(schemePos == LibString::npos)
            return false;

        origin._scheme = LibString(location.substr(0, schemePos)).tolower();
        const auto hostStart = schemePos + 3;
        auto hostEnd = location.find_first_of(":/?#", hostStart);
        if(hostEnd == LibString::npos)
            hostEnd = location.size();

        origin._host = LibString(location.substr(hostStart, hostEnd - hostStart)).tolower();
        const bool isHttps = (origin._scheme == "https");
        origin._port = isHttps ? 443 : 80;

        if((hostEnd < location.size()) && (location[hostEnd] == ':'))
        {
            const auto portStart = hostEnd + 1;
            auto portEnd = location.find_first_of("/?#", portStart);
            if(portEnd == LibString::npos)
                portEnd = location.size();

            const LibString portText = location.substr(portStart, portEnd - portStart);
            const auto portValue = std::strtoul(portText.c_str(), NULL, 10);
            if((portValue > 0) && (portValue <= 65535))
                origin._port = static_cast<UInt16>(portValue);
        }

        return true;
    }

    // 同源 = scheme + host + port 全部相同; 相对 URL 视为同源
    bool IsSameOriginLocation(const LibString &location, const LibString &curHost, bool curIsTls, UInt16 curPort)
    {
        const LibString curScheme = curIsTls ? "https" : "http";
        LibString normalized = location;
        // 协议相对 //host/path: 按当前 scheme 补全后再比较
        if((normalized.size() >= 2) && (normalized[0] == '/') && (normalized[1] == '/'))
            normalized = LibString(curScheme).AppendData(":").AppendData(location);

        UrlOrigin origin;
        if(!ParseUrlOrigin(normalized, origin))
            return true;

        return (origin._scheme == curScheme) && (origin._host == curHost.tolower()) && (origin._port == curPort);
    }

    bool IsReusableResponse(const HttpResponse *response)
    {
        if(!response)
            return false;

        const auto *connection = response->GetHeader("connection");
        const LibString connectionValue = connection ? connection->tolower() : LibString();
        if(connectionValue.find("close") != LibString::npos)
            return false;

        if((response->GetVersion() == "HTTP/1.0") && (connectionValue.find("keep-alive") == LibString::npos))
            return false;

        return true;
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

    if(!_isInited || !_keepAlivePool || (_poolIdleTimeoutMs <= 0) || !_ownerPoller)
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
    return LibString().AppendFormat("%s://%s:%hu", url._isTls ? "https" : "http"
        , url._host.tolower().c_str(), url._port);
}

bool HttpClient::_TakeIdleSession(const LibString &key, UInt64 &sessionId, UInt64 &pollerId)
{
    auto iter = _idleSessions.find(key);
    if(iter == _idleSessions.end())
        return false;

    auto &sessions = iter->second;
    while(!sessions.empty())
    {
        auto item = sessions.back();
        sessions.pop_back();

        if(!_sessionBridge || !_sessionBridge->GetSessionInfo(item._sessionId))
            continue;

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

    if(!_keepAlivePool || _closing || (_poolMaxIdlePerHost <= 0))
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
}

void HttpClient::_RemoveIdleSession(UInt64 sessionId)
{
    for(auto &iter : _idleSessions)
    {
        auto &sessions = iter.second;
        for(auto sessionIter = sessions.begin(); sessionIter != sessions.end();)
        {
            if(sessionIter->_sessionId == sessionId)
                sessionIter = sessions.erase(sessionIter);
            else
                ++sessionIter;
        }
    }
}

void HttpClient::_CleanupIdleSessions()
{
    if(!_sessionBridge || (_poolIdleTimeoutMs <= 0))
        return;

    const Int64 now = LibTime::NowMilliTimestamp();
    for(auto &iter : _idleSessions)
    {
        auto &sessions = iter.second;
        for(auto sessionIter = sessions.begin(); sessionIter != sessions.end();)
        {
            if((now - sessionIter->_lastUsedMs) > _poolIdleTimeoutMs)
            {
                _sessionBridge->CloseSession(sessionIter->_sessionId);
                sessionIter = sessions.erase(sessionIter);
                continue;
            }

            ++sessionIter;
        }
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
}

void HttpClient::_CompleteRequest(SmartPtr<HttpPendingRequest, AutoDelMethods::Release> pending, Int32 errCode, HttpResponse *response)
{
    if(!pending->Complete(errCode, response))
    {
        return;
    }
    
    if(pending->_handshakeLocker)
        pending->_handshakeLocker->Broadcast();
    if(pending->_sessionId)
    {
        _sessionRefPending.erase(pending->_sessionId);
        if(pending->_reusable && !_closing && _keepAlivePool)
        {
            // 可复用: 放回连接池, 省掉下次的 TCP/TLS 握手
            _ReturnIdleSession(_MakePoolKey(pending->_url), pending->_sessionId, pending->_pollerId);
        }
        // 关闭中走优雅关闭: 请求不一定已经全部发出, 要等可发送数据排空再关
        else if(_closing)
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

    _CloseAllIdleSessions();
    if(_poolSweepTimer)
    {
        _poolSweepTimer->Cancel();
        LibTimer::DeleteThreadLocal_LibTimer(_poolSweepTimer);
        _poolSweepTimer = NULL;
    }
    
    const std::vector<SmartPtr<HttpPendingRequest, AutoDelMethods::Release>> pendings(_active.begin(), _active.end());
    for(auto pending : pendings)
        _CompleteRequest(pending, Status::Http_SessionClosed);

    if(_sessionBridge)
    {
        // 先摘掉所有回调(其中都捕获了 this), 保证释放后网络线程不会再回调本对象
        _sessionBridge->ClearHandlers();
        // 客户端必须优雅关闭: 请求不一定已经全部发出, 要等可发送数据排空再真正关会话
        _sessionBridge->CloseAllSessions(true, _closeCheckIntervalMs, _closeMaxWaitMs);
    }
}

Int32 HttpClient::Init()
{
    // 重复 Init 会重建 tls 上下文/session bridge 并重复注册监听, 这里保持幂等
    if(_isInited)
        return Status::Success;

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
    _sessionBridge = HttpSessionBridge::NewThreadLocal_HttpSessionBridge(HttpStackMode::Client);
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

    // 会话创建
    auto eventMgr = _ownerPoller->GetEventManager();
    _sessionDestroyListenerStub = eventMgr->AddListener(EventEnums::SESSION_WILL_DESTROY, this, &HttpClient::_OnSessionDestroyEv);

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

    // keep-alive 池清理定时器(运行时可被 SetPoolIdleTimeout 重建)
    _StartPoolSweeper();

    CLOG_INFO("url:%s", _baseUrl.ToString().c_str());
    return Status::Success;
}

void HttpClient::_OnSessionDestroyEv(LibEvent *ev)
{
    auto sessionId = ev->GetParam(EventParams::SESSION_ID).AsUInt64();
    auto closeReason = ev->GetParam(EventParams::SESSION_CLOSE_REASON).AsInt32();
    _RemoveIdleSession(sessionId);

    auto iter = _sessionRefPending.find(sessionId);
    if(iter == _sessionRefPending.end())
        return;

    // 会话被销毁时一并完成 pending: 已发出的请求不应让调用方等满总超时
    auto pending = iter->second;
    _sessionRefPending.erase(iter);
    pending->_sessionId = 0;

    const Int32 errCode = (closeReason != Status::Success) ? closeReason : Status::Http_SessionClosed;
    _CompleteRequest(pending, errCode);
}

void HttpClient::_OnResponse(UInt64 sessionId, HttpResponse *response)
{
    // gzip 响应体解压(只处理 gzip, brotli 未引入依赖)
    if(auto *encoding = response->GetHeader("content-encoding");
        (encoding != NULL) && (encoding->tolower().find("gzip") != LibString::npos))
    {
        LibString inflated;
        const auto gzipResult = HttpGzip::Decompress(response->GetBody(), inflated, _maxBodyBytes);
        if(gzipResult == HttpGzip::Ok)
        {
            response->SetBody(inflated);
            response->RemoveHeader("content-encoding");
            response->RemoveHeader("content-length");
        }
        else
        {
            // 解压失败(格式/CRC)或超过上限(防 zip bomb): 按错误结束请求
            CLOG_WARN("gunzip response fail result:%d, session:%llu", gzipResult, sessionId);
            auto failIter = _sessionRefPending.find(sessionId);
            if(failIter != _sessionRefPending.end())
            {
                _CompleteRequest(failIter->second
                    , gzipResult == HttpGzip::TooLarge ? Status::Http_BodyTooLarge : Status::Http_BadMessage);
            }
            response->Release();
            return;
        }
    }

    auto iter = _sessionRefPending.find(sessionId);
    if(iter != _sessionRefPending.end())
    {
        auto pending = iter->second;
        pending->_reusable = _keepAlivePool && IsReusableResponse(response);
        _CompleteRequest(pending, Status::Success, response);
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
    auto iter = _sessionRefPending.find(sessionId);
    if(iter != _sessionRefPending.end())
    {
        auto pending = iter->second;
        _sessionRefPending.erase(iter);
        pending->_sessionId = 0;

        // 透传具体解析/传输错误(如超出 maxBodyBytes), 不要一律改成 SessionClosed
        _CompleteRequest(pending, (errCode != Status::Success) ? errCode : Status::Http_SessionClosed);
    }
}


Int32 HttpClient::_EnsureTlsContext()
{
    if(_tlsContext)
        return Status::Success;

    _tlsContext = HttpTlsContext::NewThreadLocal_HttpTlsContext();
    const Int32 err = _tlsContext->InitClient(_verifyPeer, _caFile);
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


CoTask<void> HttpClient::_DriveRequest(SmartPtr<HttpPendingRequest, AutoDelMethods::Release> pending)
{
    // 捕获 bridge 而不是每次走 this->_sessionBridge: client 析构后 bridge 由延迟释放保证活到
    // 所有会话关闭与驱动协程退出, 本协程恢复时只碰 bridge/pending 就不会踩到已释放的 client
    auto *bridge = _sessionBridge;
    bridge->AddDriver();

    do
    {
        if(pending->IsCompleted())
            break;

        // keep-alive 池: 命中空闲会话直接复用, 省掉 TCP/TLS 握手
        if(_keepAlivePool)
        {
            UInt64 pooledSessionId = 0;
            UInt64 pooledPollerId = 0;
            const LibString poolKey = _MakePoolKey(pending->_url);
            if(_TakeIdleSession(poolKey, pooledSessionId, pooledPollerId))
            {
                pending->_sessionId = pooledSessionId;
                pending->_pollerId = pooledPollerId;
                pending->_reusedSession = true;
                _sessionRefPending[pooledSessionId] = pending;
                if(!bridge->SendHttpMsg(pooledSessionId, pending->_request.pop()))
                {
                    _CompleteRequest(pending, Status::Http_SessionClosed);
                    break;
                }

                pending->_requestSent = true;
                CLOG_DEBUG("http request reuse pooled session:%llu url:%s", pooledSessionId, pending->_url.ToString().c_str());
                break;
            }
        }

        // 发起连接(用剩余预算, 不再固定截断到 1 秒)
        const Int64 timeoutMs = std::max<Int64>(1, pending->_deadLineMs - LibTime::NowMilliTimestamp());
        auto targetAddr = pending->_url.MakeAddrConfig();
        targetAddr._ipPreference = static_cast<AddrIpConfig::IpPreference>(_ipPreference);
        auto connectResult = co_await bridge->AsyncConnect(targetAddr, pending->_url._port
            , pending->_url._isTls ? HttpProtocolStackType::HTTPS : HttpProtocolStackType::HTTP
            , AddrIpConfig(), 0, PacketOptions(), 1, timeoutMs, NULL);

        // 请求完成
        if(pending->IsCompleted())
        {
            // 请求可能还有数据没发完, 走优雅关闭
            if(connectResult._errCode == Status::Success)
                bridge->CloseSessionGracefully(connectResult._sessionId, _closeCheckIntervalMs, _closeMaxWaitMs);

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
        if(!bridge->SendHttpMsg(pending->_sessionId, pending->_request.pop()))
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

    bridge->RemoveDriver();
    co_return;
}


KERNEL_END
