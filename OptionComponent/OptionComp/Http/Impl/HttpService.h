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
 * Description: 多监听协程HTTP服务器
*/

#ifndef __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_IMPL_HTTP_SERVICE_H__
#define __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_IMPL_HTTP_SERVICE_H__

#pragma once

#include <OptionComp/Http/Interface/IHttpService.h>
#include <OptionComp/Http/Impl/HttpRuntime.h>
#include <OptionComp/Http/Impl/HttpSessionContext.h>
#include <map>
#include <unordered_map>
#include <unordered_set>

KERNEL_BEGIN

class HttpService : public IHttpService
{
public:
    HttpService();
    ~HttpService() override;
    void Release() override;

    CoTask<HttpListenResult> AddListen(const LibString &url) override;
    void Route(Int32 method, const LibString &path, Handler *handler) override;
    void SetNotFoundHandler(Handler *handler) override;
    void SetTlsCert(const LibString &certFile, const LibString &keyFile) override;
    void SetMaxBodyBytes(UInt64 maxBodyBytes) override;
    void Shutdown() override;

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

private:
    CoTask<HttpListenResult> _WaitListen(HttpListenRef pendingRef);
    static CoTask<void> _DriveListen(HttpRuntime *runtime, HttpPendingListen *pending);
    CoTask<void> _HandleRequest(HttpSessionContext *context, HttpRequest *request, HttpResponse *response);
    void _EnsureHandlers();
    void _OnSessionCreated(SessionCreatedEvent *created);
    void _OnSessionDestroy(UInt64 sessionId, Int32 closeReason);
    void _OnRequest(UInt64 sessionId, HttpRequest *request);
    void _StartNext(HttpSessionContext *context);
    void _FinishRequest(HttpSessionContext *context);
    LibString _MakeRouteKey(Int32 method, const LibString &path) const;

private:
    HttpRuntime *_runtime;
    bool _handlersReady;
    std::atomic_bool _closing;
    std::unordered_map<LibString, Handler *> _routes;
    Handler *_notFoundHandler;
    std::unordered_map<UInt64, HttpSessionContext *> _sessions;
    std::unordered_set<UInt64> _listenSessionIds;
    std::unordered_set<HttpPendingListen *> _pendingListens;
};

KERNEL_END

#endif
