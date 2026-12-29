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
// Date: 2026-11-29 16:11:01
// Author: Eric Yonng
// Description:


#ifndef __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_IMPL_HTTP_SERVER_H__
#define __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_IMPL_HTTP_SERVER_H__

#pragma once

#include <vector>

#include <OptionComp/Http/Interface/IHttpServer.h>

KERNEL_BEGIN

class HttpTlsContext;
struct HttpUrl;
struct HttpSessionContext;
class HttpPendingListen;
class LibEvent;

class HttpServer : public IHttpServer
{
    POOL_CREATE_OBJ_DEFAULT_P1(IHttpServer, HttpServer);

public:
    HttpServer();
    ~HttpServer() override;
    
    virtual void Release() override;
    void OnRegisterComps() override;

    virtual void SetPollerMgr(IPollerMgr *pollerMgr) override;
    virtual void SetPoller(Poller *poller) override;
    CoTask<HttpListenResult> AddListen(const LibString &url) override;
    void Route(Int32 method, const LibString &path, IDelegate<CoTask<void>, HttpRequest *, HttpResponse *> *handler) override;
    void SetNotFoundHandler(IDelegate<CoTask<void>, HttpRequest *, HttpResponse *> *handler) override;
    void SetTlsCert(const LibString &certFile, const LibString &keyFile) override;
    void SetMaxBodyBytes(UInt64 maxBodyBytes) override;
    void SetJsonPreParse(bool enabled, UInt64 maxJsonBytes) override;
    void SetRequestGzipDecompress(bool enabled) override;
    void SetSessionLifetime(Int64 lifetimeMs) override;
    void SetMaxSessionCount(Int32 maxSessionCount) override;
    void SetHandlerTimeout(Int64 handlerTimeoutMs) override;
    void SetResponseGzipMinBytes(UInt64 minBytes) override;

    // 外部在即将结束服务时务必调用Shutdown
    void Shutdown() override;
    // 完整的shutdown 流程, 优先调用此版本
    virtual KERNEL_NS::CoTask<> ShutdownAsync() override;

    // 外部等待server完全退出
    virtual bool IsReadyExit() const override;
    
    Int32 GetLiveCountForTest() const override;
    void SetGracefulCloseTimingForTest(Int64 checkIntervalMs, Int64 maxWaitMs) override;
    void SetListenTimingForTest(Int64 waitTimeoutMs, Int64 resultDelayMs) override;
    
private:
    virtual Int32 _OnHostInit() override;
    // 所有组件创建完成
    virtual Int32 _OnCompsCreated() override;

    // 在组件启动之前 请勿在WillStart及之前的接口启动线程，此时都是线程不安全的状态
    virtual Int32 _OnHostWillStart() override;
    // 组件启动之后 此时可以启动线程 必须重写
    virtual Int32 _OnHostStart() override;

    // 在组件willclose之前 host若内部有多线程,应该要在组件的willclose之前结束掉线程,避免资源的竞争
    virtual void _OnHostBeforeCompsWillClose() override;
    // 在组件willclose之后
    virtual void _OnHostWillClose()override;
    // 在组件close之前
    virtual void _OnHostBeforeCompsClose() override;
    // 在组件Close之后 必须重写
    virtual void _OnHostClose() override;
    
    void _OnRequest(UInt64 sessionId, HttpRequest *request);
    void _OnExpectContinue(UInt64 sessionId, UInt64 sequence);
    void _FlushPendingContinues(SmartPtr<HttpSessionContext, AutoDelMethods::Release> context);
    void _StartNext(SmartPtr<HttpSessionContext, AutoDelMethods::Release> context);
    CoTask<void> _HandleRequest(SmartPtr<HttpSessionContext, AutoDelMethods::Release> context, HttpRequest *request, HttpResponse *response);
    IDelegate<CoTask<void>, HttpRequest *, HttpResponse *> *_FindRoute(Int32 method, const LibString &path) const;
    void _FinishRequest(SmartPtr<HttpSessionContext, AutoDelMethods::Release> context);
    void _ReleaseRequest(SmartPtr<HttpSessionContext, AutoDelMethods::Release> context, HttpRequest *request);
    CoTask<void> _DriveListen(SmartPtr<HttpPendingListen, AutoDelMethods::Release> pending);
    void _CompleteListen(SmartPtr<HttpPendingListen, AutoDelMethods::Release> pending, Int32 errCode, const std::vector<UInt64> &sessionIds);

    void _OnSessionCreatedEv(LibEvent *ev);
    void _OnSessionDestroyEv(LibEvent *ev);

private:
    Poller *_ownerPoller;
    IPollerMgr *_pollerMgr = NULL;
    // 有证书才需要初始化https
    HttpTlsContext *_tlsContext = NULL;

    UInt64 _maxBodyBytes = HttpDefaultLimit::MAX_BODY_BYTES;
    bool _jsonPreParse = true;
    UInt64 _jsonPreParseMaxBytes = 256 * 1024;
    bool _requestGzipDecompress = true;
    // 单个 Session 的总生命周期(毫秒), 0 表示不限; 默认 30 秒, 业务可按需显式调大
    Int64 _sessionLifetimeMs = HttpDefaultLimit::SESSION_LIFETIME_MS;
    // 会话数量上限, 0 表示不限
    Int32 _maxSessionCount = 0;
    // 路由 handler 执行超时(毫秒), 0 表示不限
    Int64 _handlerTimeoutMs = 0;
    // 响应体 >= 该字节数且 Accept-Encoding 允许时自动 gzip(0=关闭)
    UInt64 _responseGzipMinBytes = 0;
    // 证书等
    LibString _certFile;
    LibString _keyFile;
    
    Int64 _closeCheckIntervalMs = 5000;
    Int64 _closeMaxWaitMs = 120000;
    Int64 _listenWaitTimeoutMs = 30000;
    Int64 _listenResultDelayMsForTest = 0;
    bool _closing = false;
    // owner poller 上的会话事件监听; 释放前必须摘除, 否则事件会打到已释放的 server
    UInt64 _sessionCreatedListenerStub = 0;
    UInt64 _sessionWillDestroyListenerStub = 0;
    // 正在跑的路由 handler 协程数量, IsReadyExit 需要等它归零
    Int32 _inFlightHandlers = 0;
    // 已投递但尚未完全返回的监听协程, Shutdown 清空 pending 后仍必须等待
    Int32 _inFlightListens = 0;

    struct HttpWildcardRoute
    {
        Int32 _method = 0;
        LibString _prefix;
        IDelegate<CoTask<void>, HttpRequest *, HttpResponse *> *_handler = NULL;
    };

    // method -> path -> handler, 避免每请求拼接 "method path" 路由 key
    std::unordered_map<Int32, std::unordered_map<LibString, IDelegate<CoTask<void>, HttpRequest *, HttpResponse *> *>> _routes;
    // 以 '*' 结尾的路由(前缀匹配, 取最长命中)
    std::vector<HttpWildcardRoute> _wildcardRoutes;
    IDelegate<CoTask<void>, HttpRequest *, HttpResponse *> *_notFoundHandler = NULL;
    std::unordered_map<UInt64, SmartPtr<HttpSessionContext, AutoDelMethods::Release>> _sessions;
    std::unordered_set<UInt64> _listenSessionIds;
    std::set<SmartPtr<HttpPendingListen, AutoDelMethods::Release>> _pendingListens;
};

KERNEL_END

#endif
