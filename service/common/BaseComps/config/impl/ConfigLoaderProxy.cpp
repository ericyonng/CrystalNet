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
// Date: 2026-08-23 15:08:53
// Author: Eric Yonng
// Description:
#include <pch.h>
#include <service/common/BaseComps/config/Impl/ConfigLoaderProxy.h>
#include <service/common/BaseComps/config/Impl/ConfigLoaderFactory.h>
#include <service/common/BaseComps/config/Impl/ConfigLoader.h>
#include <service/common/BaseComps/config/Impl/ConfigLoaderProxyFactory.h>

#include "OptionComp/Command/Interface/ICommandMgr.h"
#include <kernel/comp/thread/thread.h>

#include "kernel/common/statics.h"

#include <service_common/service/IService.h>

#include "service_common/application/Application.h"

SERVICE_BEGIN
    ConfigLoaderProxy::ConfigLoaderProxy()
:KERNEL_NS::CompHostObject(KERNEL_NS::RttiUtil::GetTypeId<ConfigLoaderProxy>())
{
    _configLoader = ConfigLoaderFactory().Create()->CastTo<ConfigLoader>();
}

ConfigLoaderProxy::~ConfigLoaderProxy()
{

}

void ConfigLoaderProxy::Release()
{
    ConfigLoaderProxy::DeleteByAdapter_ConfigLoaderProxy(ConfigLoaderProxyFactory::_buildType.V, this);
}

void ConfigLoaderProxy::OnRegisterComps()
{
    
}

KERNEL_NS::SmartPtr<ConfigLoader, KERNEL_NS::AutoDelMethods::Release> ConfigLoaderProxy::GetConfigLoader() const
{
    return _configLoader;
}

Int32 ConfigLoaderProxy::_OnHostInit()
{
    if(UNLIKELY(!_configLoader))
    {
        auto owner = GetOwner();
        g_Log->Error(LOGFMT_OBJ_TAG("create ConfigLoader fail, owner:%s"), owner ? owner->GetObjName().c_str():"");
        return Status::ConfigError;
    }
    
    _basePath = _configLoader->GetBasePath();

    auto st = _configLoader->Init();
    if(st!= Status::Success)
    {
        CLOG_ERROR("config loader init fail st:%d", st);
        return st;
    }

    auto service = GetOwner()->CastTo<SERVICE_COMMON_NS::IService>();
    KERNEL_NS::LibString cmd;

#if CRYSTAL_TARGET_PLATFORM_WINDOWS
    cmd.AppendFormat("reload");
#else
    const auto pid = KERNEL_NS::SystemUtil::GetCurProcessId();
    cmd.AppendFormat("reload_%d\\.cmd.*", pid);
#endif
    
    // 配置重加载
    auto basePath = _basePath;
    service->GetApp()->GetComp<KERNEL_NS::ICommandMgr>()->AddRegularCommand(cmd, [service, basePath](const KERNEL_NS::LibString &cmd)
    {
        CLOG_INFO_GLOBAL(ConfigLoaderProxy, "will start command cmd:%s", cmd.c_str());

        g_EventLoopHeavyTaskThreadPool->Send([service, basePath]()
        {
            KERNEL_NS::SmartPtr<SERVICE_NS::ConfigLoader, KERNEL_NS::AutoDelMethods::Release> newConfigLoader = ConfigLoaderFactory().Create()->CastTo<ConfigLoader>();
            newConfigLoader->SetBasePath(basePath);

            auto st = newConfigLoader->Init();
            if(st != Status::Success)
            {
                CLOG_ERROR_GLOBAL(ConfigLoaderProxy, "reload fail: init new config loader fail, st:%d", st);
                return;
            }

            st = newConfigLoader->Start();
            if(st != Status::Success)
            {
                CLOG_ERROR_GLOBAL(ConfigLoaderProxy, "reload fail: start new config loader fail, st:%d", st);
                return;
            }

            service->GetPoller()->Push([service, newConfigLoader]()
            {
                auto configLoaderProxy = service->GetComp<ConfigLoaderProxy>();
                auto oldConfigLoader = configLoaderProxy->_configLoader;
                configLoaderProxy->_configLoader = newConfigLoader;

                CLOG_INFO_GLOBAL(ConfigLoaderProxy, "reload success old config loader:%p, new config loader:%p", oldConfigLoader.AsSelf(), newConfigLoader.AsSelf());
            });
        });
    });

    return Status::Success;
}

Int32 ConfigLoaderProxy::_OnHostStart()
{
    auto st = _configLoader->Start();
    if(st!= Status::Success)
    {
        CLOG_ERROR("config loader start fail st:%d", st);
        return st;
    }
    return Status::Success;
}

void ConfigLoaderProxy::_OnHostWillClose()
{

}

void ConfigLoaderProxy::_OnHostClose()
{
}

SERVICE_END
