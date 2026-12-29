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
// Date: 2026-12-29 22:12:08
// Author: Eric Yonng
// Description:

#pragma once

#include <LoginService/Comps/Http/Interface/IHttpServerProxy.h>
#include <kernel/comp/Event/event_inc.h>
#include <LoginService/Comps/Http/Impl/HttpOptions.h>
#include <kernel/comp/FileMonitor/FileMonitor.h>
#include <kernel/comp/FileMonitor/YamlDeserializer.h>

KERNEL_BEGIN

KERNEL_END

LOGIN_SERVICE_BEGIN

class LoginService;

class HttpServerProxy : public IHttpServerProxy
{
    POOL_CREATE_OBJ_DEFAULT_P1(IHttpServerProxy, HttpServerProxy);
    
public:
    HttpServerProxy();
    ~HttpServerProxy() override;

    void Release() override;
    void OnRegisterComps() override;

    void Route(Int32 method, const KERNEL_NS::LibString &path, KERNEL_NS::IDelegate<KERNEL_NS::CoTask<void>, KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *> *handler) override;

private:
    Int32 _OnGlobalSysInit() override;
    Int32 _OnGlobalSysCompsCreated() override;
    Int32 _OnGlobalSysWillStart() override;
    Int32 _OnHostStart() override;
    void _OnGlobalSysClose() override;

    void _OnQuitServiceEventDefault(KERNEL_NS::LibEvent *ev) override;

    void _Clear();

    LoginService *_service;
    KERNEL_NS::FileMonitor<HttpOptions, KERNEL_NS::YamlDeserializer> *_httpOptions;
};

LOGIN_SERVICE_END