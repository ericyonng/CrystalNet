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

    virtual void SetPollerMgr(IPollerMgr *pollerMgr) = 0;
    virtual void SetPoller(Poller *poller) = 0;
    virtual CoTask<HttpListenResult> AddListen(const LibString &url) = 0;
    virtual void Route(Int32 method, const LibString &path, IDelegate<CoTask<void>, HttpRequest *, HttpResponse *> *handler) = 0;
    virtual void SetNotFoundHandler(IDelegate<CoTask<void>, HttpRequest *, HttpResponse *> *handler) = 0;
    virtual void SetTlsCert(const LibString &certFile, const LibString &keyFile) = 0;
    virtual void SetMaxBodyBytes(UInt64 maxBodyBytes) = 0;
    virtual void Shutdown() = 0;
    
    // 是否准备退出完成
    virtual bool IsReadyExit() const = 0;
    
    virtual  Int32 GetLiveCountForTest() const = 0;
    
    virtual void SetGracefulCloseTimingForTest(Int64 checkIntervalMs, Int64 maxWaitMs) = 0;
    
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
