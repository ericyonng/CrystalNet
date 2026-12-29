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
// Date: 2026-12-29 22:12:35
// Author: Eric Yonng
// Description:


#pragma once

#include <LoginService/LoginServiceNs.h>
#include <service/common/BaseComps/GlobalSys/GlobalSys.h>
#include <kernel/comp/Delegate/IDelegate.h>
#include <kernel/comp/Coroutines/CoTask.h>
#include <OptionComp/Http/HttpRequest.h>
#include <OptionComp/Http/HttpResponse.h>
#include <OptionComp/Http/HttpDefs.h>
#include <concepts>

LOGIN_SERVICE_BEGIN

class IHttpServerProxy : public SERVICE_NS::IGlobalSys
{
    POOL_CREATE_OBJ_DEFAULT_P1(IGlobalSys, IHttpServerProxy);
public:
    IHttpServerProxy(UInt64 objTypeId) : SERVICE_NS::IGlobalSys(objTypeId) {}

    // method:HttpMethodType
    // path: 例如:/hello, 路径
    // handler: 回调
    virtual void Route(Int32 method, const KERNEL_NS::LibString &path, KERNEL_NS::IDelegate<KERNEL_NS::CoTask<void>, KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *> *handler) = 0;

    // method:HttpMethodType
    // path: 例如:/hello, 路径
    // handler: 回调
    template<typename LambdaType>
    requires requires(LambdaType handler, KERNEL_NS::HttpRequest *req, KERNEL_NS::HttpResponse *res)
    {
        {handler(req, res)} -> std::convertible_to<KERNEL_NS::CoTask<void>>;
    }
    void Route(Int32 method, const KERNEL_NS::LibString &path, LambdaType&& handler);

    template<typename LambdaType>
    requires requires(LambdaType handler, KERNEL_NS::HttpRequest *req, KERNEL_NS::HttpResponse *res)
    {
        {handler(req, res)} -> std::convertible_to<KERNEL_NS::CoTask<void>>;
    }
    void GetRoute(const KERNEL_NS::LibString &path, LambdaType &&lambda);

    template<typename LambdaType>
    requires requires(LambdaType handler, KERNEL_NS::HttpRequest *req, KERNEL_NS::HttpResponse *res)
    {
        {handler(req, res)} -> std::convertible_to<KERNEL_NS::CoTask<void>>;
    }
    void PostRoute(const KERNEL_NS::LibString &path, LambdaType &&lambda);
};

template<typename LambdaType>
requires requires(LambdaType handler, KERNEL_NS::HttpRequest *req, KERNEL_NS::HttpResponse *res)
{
    {handler(req, res)} -> std::convertible_to<KERNEL_NS::CoTask<void>>;
}
ALWAYS_INLINE void IHttpServerProxy::Route(Int32 method, const KERNEL_NS::LibString &path, LambdaType&& handler)
{
    auto deleg = KERNEL_CREATE_CLOSURE_DELEGATE(handler, KERNEL_NS::CoTask<void>, KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *);
    Route(method, path, deleg);
}

template<typename LambdaType>
requires requires(LambdaType handler, KERNEL_NS::HttpRequest *req, KERNEL_NS::HttpResponse *res)
{
    {handler(req, res)} -> std::convertible_to<KERNEL_NS::CoTask<void>>;
}
ALWAYS_INLINE void IHttpServerProxy::GetRoute(const KERNEL_NS::LibString &path, LambdaType &&lambda)
{
    Route(KERNEL_NS::HttpMethodType::Get, path, std::forward<LambdaType>(lambda));
}

template<typename LambdaType>
requires requires(LambdaType handler, KERNEL_NS::HttpRequest *req, KERNEL_NS::HttpResponse *res)
{
    {handler(req, res)} -> std::convertible_to<KERNEL_NS::CoTask<void>>;
}
ALWAYS_INLINE void IHttpServerProxy::PostRoute(const KERNEL_NS::LibString &path, LambdaType &&lambda)
{
    Route(KERNEL_NS::HttpMethodType::Post, path, std::forward<LambdaType>(lambda));
}

LOGIN_SERVICE_END