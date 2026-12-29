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
// Date: 2026-12-29 22:12:32
// Author: Eric Yonng
// Description:

#include <pch.h>
#include <LoginService/Comps/Http/Impl/HttpServerProxy.h>
#include <LoginService/Comps/Http/Impl/HttpServerProxyFactory.h>
#include <OptionComp/Http/Http.h>
#include <LoginService/LoginService.h>

#include "GateService/Common/EventEnums.h"
#include "kernel/comp/Utils/StringUtil.h"
#include <kernel/comp/NetEngine/Poller/interface/IPollerMgr.h>

LOGIN_SERVICE_BEGIN

HttpServerProxy::HttpServerProxy()
    :IHttpServerProxy(KERNEL_NS::RttiUtil::GetTypeId<HttpServerProxy>())
    ,_service(NULL)
    ,_httpOptions(KERNEL_NS::FileMonitor<HttpOptions, KERNEL_NS::YamlDeserializer>::NewThreadLocal_FileMonitor())
{
    
}

HttpServerProxy::~HttpServerProxy()
{
    _Clear();
}

void HttpServerProxy::Release()
{
    HttpServerProxy::DeleteByAdapter_HttpServerProxy(HttpServerProxyFactory::_buildType.V, this);
}

void HttpServerProxy::OnRegisterComps()
{
    RegisterComp<KERNEL_NS::HttpServerFactory>();
}

void HttpServerProxy::Route(Int32 method, const KERNEL_NS::LibString &path, KERNEL_NS::IDelegate<KERNEL_NS::CoTask<void>, KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *> *handler)
{
    auto httpServer = GetComp<KERNEL_NS::IHttpServer>();
    httpServer->Route(method, path, handler);
}

Int32 HttpServerProxy::_OnGlobalSysInit()
{
    _service = GetOwner()->CastTo<LoginService>();

    if(!_httpOptions->Init(_service->GetApp()->GetSourceWrap()))
    {
        CLOG_ERROR("http options init fail");
        return Status::ConfigError;
    }
    
    return Status::Success;
}

Int32 HttpServerProxy::_OnGlobalSysCompsCreated()
{
    auto pollerMgr = _service->GetApp()->GetComp<KERNEL_NS::IPollerMgr>();

    // 设置http server参数
    auto httpServer = GetComp<KERNEL_NS::IHttpServer>();
    httpServer->SetPollerMgr(pollerMgr);
    httpServer->SetPoller(KERNEL_NS::TlsUtil::GetPoller());

    return Status::Success;
}

Int32 HttpServerProxy::_OnGlobalSysWillStart()
{
    return Status::Success;
}

Int32 HttpServerProxy::_OnHostStart()
{
    KERNEL_NS::PostCaller([this]()->KERNEL_NS::CoTask<>
    {
        auto httpServer = GetComp<KERNEL_NS::IHttpServer>();
        auto option = _httpOptions->Current();
        auto res = co_await httpServer->AddListen(option->Url);
        if(!res.IsSuccess())
        {
            CLOG_ERROR("http add listen:%s, fail, err:%d", option->Url.c_str(), res._errCode);
            _service->QuitService(Status::ConfigError);
            co_return;
        }

        CLOG_INFO("http add listen url:%s success session ids:%s.", option->Url.c_str(), KERNEL_NS::StringUtil::ToString(res._sessionIds, ',').c_str());
    });

    return Status::Success;
}


void HttpServerProxy::_OnGlobalSysClose()
{
    _Clear();
}

void HttpServerProxy::_OnQuitServiceEventDefault(KERNEL_NS::LibEvent* ev)
{
    KERNEL_NS::PostCaller([this]()->KERNEL_NS::CoTask<>
    {
        CLOG_INFO("waiting httpserver shutdown...");
        auto httpSever = GetComp<KERNEL_NS::IHttpServer>();
        co_await httpSever->ShutdownAsync();
        CLOG_INFO("httpserver shutdown success.");
        _service->MaskServiceModuleQuitFlag(this);
    });
}

void HttpServerProxy::_Clear()
{
    if(_httpOptions)
    {
        KERNEL_NS::FileMonitor<HttpOptions, KERNEL_NS::YamlDeserializer>::DeleteThreadLocal_FileMonitor(_httpOptions);
        _httpOptions = NULL;
    }
}

LOGIN_SERVICE_END
