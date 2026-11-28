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
 * Description: HTTP外部网络环境与延迟存活上下文
*/

#ifndef __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_IMPL_HTTP_RUNTIME_H__
#define __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_IMPL_HTTP_RUNTIME_H__

#pragma once

#include <OptionComp/Http/Impl/HttpSessionBridge.h>
#include <OptionComp/Http/Impl/HttpSessionContext.h>
#include <kernel/comp/NetEngine/Poller/interface/IPollerMgr.h>
#include <kernel/comp/NetEngine/Defs/AddrIpConfig.h>
#include <kernel/comp/Poller/Poller.h>
#include <map>
#include <unordered_map>
#include <unordered_set>

KERNEL_BEGIN

class HttpRuntime
{
public:
    using RouteHandler = IDelegate<CoTask<void>, HttpRequest *, HttpResponse *>;

    explicit HttpRuntime(Int32 mode);
    ~HttpRuntime();

    void SetNetworkEnv(Poller *poller, IPollerMgr *pollerMgr);
    bool IsOwnerThread() const;
    bool IsClosing() const;
    HttpSessionBridge *GetBridge() const;
    TcpPollerMgr *GetTcpPollerMgr() const;

    void Retain();
    void Release();
    void ReleaseFromIo();

#ifdef ENABLE_TEST_SERVICE
    static Int32 GetLiveCountForTest();
    void SetGracefulCloseTimingForTest(Int64 checkIntervalMs, Int64 maxWaitMs);
#endif

    void SetBaseUrl(const LibString &url);
    void SetTimeout(const TimeSlice &timeout);
    // 域名解析IP优先级, 取值见KERNEL_NS::AddrIpConfig::IpPreference, 默认Ipv6First
    void SetIpPreference(Int32 preference);
    // true表示域名只解析ipv4, false恢复默认(ipv6优先, 解析不到回退ipv4)
    void SetIpv4Only(bool enable);
    void ConfigureClientTls(bool verifyPeer, const LibString &caFile);
    void ConfigureServerTls(const LibString &certFile, const LibString &keyFile);
    void SetMaxBodyBytes(UInt64 maxBodyBytes);

    CoTask<HttpResult> Request(HttpRequest *req);
    CoTask<HttpListenResult> AddListen(const LibString &url);
    void Route(Int32 method, const LibString &path, RouteHandler *handler);
    void SetNotFoundHandler(RouteHandler *handler);
    void Shutdown();

private:
    Int32 Start();
    Int32 EnsureTlsReady();
    void _EnsureHandlers();
    void _Destroy();

    static CoTask<void> _DriveRequest(HttpRuntime *runtime, HttpPendingRequest *pending);
    void _CompleteRequest(HttpPendingRequest *pending, Int32 errCode, const HttpResponse *response = NULL);
    void _OnClientSessionDestroy(UInt64 sessionId, Int32 closeReason);
    void _OnResponse(UInt64 sessionId, HttpResponse *response);
    void _OnTlsResult(UInt64 sessionId, Int32 errCode);
    void _OnStackClosed(UInt64 sessionId, Int32 errCode);
    Int32 _ResolveRequestUrl(HttpRequest *request, HttpUrl &out);

    static CoTask<void> _DriveListen(HttpRuntime *runtime, HttpPendingListen *pending);
    void _CompleteListen(HttpPendingListen *pending, Int32 errCode, const std::vector<UInt64> &sessionIds);
    CoTask<void> _HandleRequest(HttpSessionContext *context, HttpRequest *request, HttpResponse *response);
    void _OnServiceSessionCreated(SessionCreatedEvent *created);
    void _OnServiceSessionDestroy(UInt64 sessionId, Int32 closeReason);
    void _OnRequest(UInt64 sessionId, HttpRequest *request);
    void _StartNext(HttpSessionContext *context);
    void _FinishRequest(HttpSessionContext *context);
    LibString _MakeRouteKey(Int32 method, const LibString &path) const;

private:
    const Int32 _mode;
    Poller *_ownerPoller = NULL;
    IPollerMgr *_pollerMgr = NULL;
    TcpPollerMgr *_tcpPollerMgr = NULL;
    HttpSessionBridge *_bridge = NULL;
    HttpTlsContext *_tlsContext = NULL;
    bool _started = false;
    bool _closing = false;
    bool _handlersReady = false;
    bool _destroyScheduled = false;
    Int32 _refs = 1;

    UInt64 _maxBodyBytes = HttpDefaultLimit::MAX_BODY_BYTES;
    bool _verifyPeer = true;
    LibString _caFile;
    LibString _certFile;
    LibString _keyFile;
    Int64 _closeCheckIntervalMs = 5000;
    Int64 _closeMaxWaitMs = 120000;

    HttpUrl _baseUrl;
    Int32 _baseUrlErr = Status::Http_BadUrl;
    TimeSlice _timeout = TimeSlice::FromSeconds(30);
    Int32 _ipPreference = AddrIpConfig::Ipv6First;
    std::unordered_set<HttpPendingRequest *> _active;
    std::unordered_map<UInt64, HttpPendingRequest *> _sessionRefPending;

    std::unordered_map<LibString, RouteHandler *> _routes;
    RouteHandler *_notFoundHandler = NULL;
    std::unordered_map<UInt64, HttpSessionContext *> _sessions;
    std::unordered_set<UInt64> _listenSessionIds;
    std::unordered_set<HttpPendingListen *> _pendingListens;
};

KERNEL_END

#endif
