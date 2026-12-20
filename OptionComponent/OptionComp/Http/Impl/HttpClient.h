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
 * Description: 外部网络环境驱动的协程与即发即弃HTTP客户端
*/

#ifndef __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_IMPL_HTTP_CLIENT_H__
#define __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_IMPL_HTTP_CLIENT_H__

#pragma once

#include <vector>
#include <deque>

#include <OptionComp/Http/Interface/IHttpClient.h>
#include <OptionComp/Http/Impl/HttpUrl.h>

KERNEL_BEGIN

class HttpSessionBridge;
class HttpTlsContext;
class HttpPendingRequest;
struct HttpUrl;
class LibEvent;

class HttpClient : public IHttpClient
{
    POOL_CREATE_OBJ_DEFAULT_P1(IHttpClient, HttpClient);

public:
    HttpClient(IPollerMgr *pollerMgr, const LibString &url);
    ~HttpClient();
    void Release() override;

    // 不对外提供切url, 简化
    void SetBaseUrl(const LibString &url);
    void SetTimeout(const TimeSlice &timeout) override;
    void SetMaxInFlightRequests(Int32 maxInFlightRequests) override;
    void SetMaxActiveConnectionsPerOrigin(Int32 maxActiveConnections) override;
    Int32 GetActiveOriginConnectionCountForTest() const override;
    Int32 GetQueuedOriginRequestCountForTest() const override;
    void SetIpPreference(Int32 preference) override;
    void SetIpv4Only(bool enable) override;
    Int32 SetTlsVerifyPeer(bool verifyPeer, const LibString &caFile = "") override;
    void SetMaxBodyBytes(UInt64 maxBodyBytes) override;
    void SetJsonPreParse(bool enabled, UInt64 maxJsonBytes) override;
    
    void SetGracefulCloseTimingForTest(Int64 checkIntervalMs, Int64 maxWaitMs) override;

    void SetKeepAlivePool(bool enable) override;
    void SetPoolIdleTimeout(Int64 idleTimeoutMs) override;
    void SetAllowHttpsToHttpDowngrade(bool allow) override;
    void SetPoolMaxIdlePerHost(Int32 maxIdlePerHost) override;
    Int32 GetPooledSessionCountForTest() const override;
    Int32 GetReusedSessionCountForTest() const override;
    // 具体实现测试观测, 不扩大 IHttpClient 的虚函数表
    Int32 GetReplaySnapshotCountForTest() const { return _replaySnapshotCountForTest; }
#ifdef ENABLE_TEST_SERVICE
    // 在下一次重放快照完成后延迟指定毫秒, 用于确定性验证发送前 deadline 检查; 0 表示不延迟
    static void SetReplaySnapshotDelayForTest(Int32 delayMs);
#endif
    Int32 SetTlsClientCert(const LibString &certFile, const LibString &keyFile) override;
    void SetFollowRedirects(bool enable) override;

    
    CoTask<HttpResult> Request(HttpRequest *req) override;
    CoTask<HttpResult> Request(SmartPtr<HttpRequest, AutoDelMethods::Release> req) = delete;

    bool IsOwnerThread() const;

    // 关闭client并等待请求协程、driver、Session及协议栈任务全部退出; 必须 co_await
    // 只有首次 Shutdown 返回才代表关闭完成并允许 Release; 关闭中的重复调用立即返回且不代表完成
    CoTask<void> Shutdown() override;

    Int32 Init() override;

private:
    void _CompleteRequest(SmartPtr<HttpPendingRequest, AutoDelMethods::Release> pending, Int32 errCode, HttpResponse *response = NULL);
    void _OnSessionDestroyEv(LibEvent *ev);
    void _OnResponse(UInt64 sessionId, HttpResponse *response, bool reuseAllowed);
    void _OnTlsResult(UInt64 sessionId, Int32 errCode);
    void _OnStackClosed(UInt64 sessionId, Int32 errCode);
    Int32 _ResolveRequestUrl(HttpRequest *request, HttpUrl &out);
    // 按需创建客户端 TLS 上下文(http base 跟随 https 重定向时用), 必须在 owner poller 上调用
    Int32 _EnsureTlsContext();
    // TLS 配置变更统一入口: 有活动会话时拒绝, 空闲时重建并切换上下文
    Int32 _RebuildTlsContext(bool verifyPeer, const LibString &caFile
        , const LibString &clientCertFile, const LibString &clientKeyFile);
    void _CleanupFailedInit(bool bridgeInited);
    CoTask<void> _DriveRequest(SmartPtr<HttpPendingRequest, AutoDelMethods::Release> pending);
    // 只在当前 hop 可能需要重试/重定向时捕获重放数据, 必须在 owner 线程且请求所有权尚未转移时调用
    void _CaptureReplaySnapshot(SmartPtr<HttpPendingRequest, AutoDelMethods::Release> &pending);
    LibString _MakePoolKey(const HttpUrl &url) const;
    bool _TakeIdleSession(const LibString &key, UInt64 &sessionId, UInt64 &pollerId);
    void _ReturnIdleSession(const LibString &key, UInt64 sessionId, UInt64 pollerId);
    void _RemoveIdleSession(UInt64 sessionId);
    void _CleanupIdleSessions();
    void _CloseAllIdleSessions();
    // 池复用连接失效时清理同origin的其他空闲连接, 防止重试命中同批过期会话; 仅owner线程调用
    void _CloseIdleSessionsForOrigin(const LibString &originKey);
    void _StartPoolSweeper();
    bool _TryAcquireOriginSlot(SmartPtr<HttpPendingRequest, AutoDelMethods::Release> pending);
    void _ReleaseOriginSlot(const LibString &originKey);
    void _TryReleaseOriginSlot(SmartPtr<HttpPendingRequest, AutoDelMethods::Release> pending);
    void _RemoveOriginWaiter(HttpPendingRequest *pending);
    bool _IsReadyToRelease() const;

private:
    Poller *_ownerPoller = NULL;
    IPollerMgr *_pollerMgr;
    HttpTlsContext *_tlsContext = NULL;
    bool _isInited = false;
    HttpSessionBridge *_sessionBridge = NULL;
    // SESSION_WILL_DESTROY 监听(释放时必须摘除: 释放后会话仍在异步关闭, 事件不能再打到本对象)
    UInt64 _sessionDestroyListenerStub = 0;

    bool _closing = false;
    bool _shutdownComplete = false;
    // 覆盖完整 Request 协程, 而不只是 pending/driver; owner 线程独占, 无需原子
    Int32 _inFlightRequests = 0;
    UInt64 _maxBodyBytes = HttpDefaultLimit::MAX_BODY_BYTES;
    bool _jsonPreParse = true;
    UInt64 _jsonPreParseMaxBytes = 256 * 1024;
    bool _verifyPeer = true;
    LibString _caFile;
    LibString _clientCertFile;
    LibString _clientKeyFile;
    bool _followRedirects = false;
    Int64 _closeCheckIntervalMs = 5000;
    Int64 _closeMaxWaitMs = 120000;

    HttpUrl _baseUrl;
    Int32 _baseUrlErr = Status::Http_BadUrl;
    TimeSlice _timeout = TimeSlice::FromSeconds(30);
    Int32 _maxInFlightRequests = 1024;
    // 优先解析ipv4
    Int32 _ipPreference = AddrIpConfig::Ipv4First;
    struct HttpIdleSession
    {
        UInt64 _sessionId = 0;
        UInt64 _pollerId = 0;
        Int64 _lastUsedMs = 0;
    };

    // keep-alive 连接池: key = scheme://host:port; 默认关闭, 一请求一连接隔离响应
    bool _keepAlivePool = false;
    // 默认拦截 https -> http 降级重定向
    bool _allowHttpsToHttpDowngrade = false;
    Int64 _poolIdleTimeoutMs = 55000;
    Int32 _poolMaxIdlePerHost = 8;
    Int32 _reusedSessionCount = 0;
    Int32 _replaySnapshotCountForTest = 0;
    LibTimer *_poolSweepTimer = NULL;
    std::unordered_map<LibString, std::vector<HttpIdleSession>> _idleSessions;
    std::unordered_map<UInt64, LibString> _idleSessionKeys;

    struct HttpOriginState
    {
        Int32 _activeConnections = 0;
        std::deque<SmartPtr<HttpPendingRequest, AutoDelMethods::Release>> _waiters;
    };
    Int32 _maxActiveConnectionsPerOrigin = 8;
    std::unordered_map<LibString, HttpOriginState> _originStates;

    std::set<SmartPtr<HttpPendingRequest, AutoDelMethods::Release>> _active;
    std::unordered_map<UInt64, SmartPtr<HttpPendingRequest, AutoDelMethods::Release>> _sessionRefPending;
    // 协议栈明确错误在 SessionDestroy 事件前到达时保留, 防止被普通 SessionClosed 覆盖
    std::unordered_map<UInt64, Int32> _sessionCloseErrors;
};

KERNEL_END

#endif
