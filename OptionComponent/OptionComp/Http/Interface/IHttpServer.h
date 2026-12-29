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
// Date: 2026-11-29 16:11:43
// Author: Eric Yonng
// Description:

#ifndef __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_INTERFACE_IHTTP_SERVER_H__
#define __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_INTERFACE_IHTTP_SERVER_H__

#pragma once

#include <kernel/comp/CompObject/CompHostObject.h>
#include <kernel/comp/Coroutines/CoTask.h>
#include <OptionComp/Http/HttpResult.h>
#include <OptionComp/Http/HttpRequest.h>
#include <kernel/comp/Delegate/IDelegate.h>
#include <OptionComp/Http/HttpDefs.h>

KERNEL_BEGIN

class IPollerMgr;
class Poller;

class IHttpServer : public CompHostObject
{
    POOL_CREATE_OBJ_DEFAULT_P1(CompHostObject, IHttpServer);
    
public:
    explicit IHttpServer(UInt64 objTypeId) : CompHostObject(objTypeId) {}
    ~IHttpServer() override {}

    // 设置网络PollerMgr
    virtual void SetPollerMgr(IPollerMgr *pollerMgr) = 0;
    // 设置处理线程的Poller
    virtual void SetPoller(Poller *poller) = 0;
    virtual CoTask<HttpListenResult> AddListen(const LibString &url) = 0;
    virtual void Route(Int32 method, const LibString &path, IDelegate<CoTask<void>, HttpRequest *, HttpResponse *> *handler) = 0;
    virtual void SetNotFoundHandler(IDelegate<CoTask<void>, HttpRequest *, HttpResponse *> *handler) = 0;
    virtual void SetTlsCert(const LibString &certFile, const LibString &keyFile) = 0;
    virtual void SetMaxBodyBytes(UInt64 maxBodyBytes) = 0;
    // JSON 参数预解析(I/O 线程收包完成时): 关闭或 body 超过 maxJsonBytes 则跳过预解析,
    // 业务首次 GetParam 时惰性解析(语义不变)
    virtual void SetJsonPreParse(bool enabled, UInt64 maxJsonBytes) = 0;
    // 是否自动解压 gzip 请求体(默认 true). 关闭后 handler 可读取原始压缩 body/Content-Encoding
    // 与 Content-Length, 用于对原始报文验签的支付回调
    virtual void SetRequestGzipDecompress(bool enabled) = 0;
    // 单个 Session 的总生命周期(毫秒): 启动时只调度一次, 收包/完整请求/handler 均不暂停或续期;
    // 默认 30 秒, 允许业务按流量与网关情况显式调大. 到期直接关闭当前 Session. 0 表示不限制, 只影响之后建立的会话
    virtual void SetSessionLifetime(Int64 lifetimeMs) = 0;
    // 会话数量上限(0=不限): 超过后新连入的会话直接关闭, 防止连接耗尽
    virtual void SetMaxSessionCount(Int32 maxSessionCount) = 0;
    // 路由handler执行超时(毫秒, 0=不限): 超时回504并关闭会话; handler协程无法被强杀, 其结果会被丢弃
    virtual void SetHandlerTimeout(Int64 handlerTimeoutMs) = 0;
    // 响应体超过该字节数且客户端 Accept-Encoding 允许 gzip 时自动压缩(0=关闭, 默认关)
    virtual void SetResponseGzipMinBytes(UInt64 minBytes) = 0;
    // 外部在即将结束服务时务必调用(必须在owner poller上), 幂等且非阻塞; 调用后不再接受新监听/请求
    virtual void Shutdown() = 0;
    // 完整的shutdown 流程, 优先调用此版本
    virtual KERNEL_NS::CoTask<> ShutdownAsync() = 0;
    
    // 是否准备退出完成: 必须先调用过Shutdown, 且所有会话/监听/未决监听/在跑handler协程都已结束,
    // 并且底层bridge里不再有存活会话时才返回true. 外部应在owner poller上轮询该接口, 等到true后再Release,
    // 否则会话可能仍在I/O线程使用本对象及其tls上下文.
    // 注意: 优雅关闭最长会等待graceful close的max wait时间(默认120秒)
    virtual bool IsReadyExit() const = 0;
    
    virtual  Int32 GetLiveCountForTest() const = 0;
    
    virtual void SetGracefulCloseTimingForTest(Int64 checkIntervalMs, Int64 maxWaitMs) = 0;
    // 测试监听调用超时与底层结果晚到场景; delayMs=0 恢复正常即时处理
    virtual void SetListenTimingForTest(Int64 waitTimeoutMs, Int64 resultDelayMs) = 0;
    
    template<typename LambdaType>
    void Route(Int32 method, const LibString &path, LambdaType &&lambda)
    {
        Route(method, path, KERNEL_CREATE_CLOSURE_DELEGATE(lambda, CoTask<void>, HttpRequest *, HttpResponse *));
    }

    template<typename LambdaType>
    void Get(const LibString &path, LambdaType &&lambda)
    {
        Route(HttpMethodType::Get, path, std::forward<LambdaType>(lambda));
    }

    template<typename LambdaType>
    void Post(const LibString &path, LambdaType &&lambda)
    {
        Route(HttpMethodType::Post, path, std::forward<LambdaType>(lambda));
    }
};

KERNEL_END

#endif
