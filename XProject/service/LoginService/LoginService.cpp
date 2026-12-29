/*!
 *  MIT License
 *  
 *  Copyright (c) 2020 ericyonng<120453674@qq.com>
 *  
 *  Permission is hereby granted, free of charge, to any person obtaining a copy
 *  of this software and associated documentation files (the "Software"), to deal
 *  in the Software without restriction, including without limitation the rights
 *  to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 *  copies of the Software, and to permit persons to whom the Software is
 *  furnished to do so, subject to the following conditions:
 *  
 *  The above copyright notice and this permission notice shall be included in all
 *  copies or substantial portions of the Software.
 *  
 *  THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 *  IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 *  FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 *  AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 *  LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 *  OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 *  SOFTWARE.
 * 
 * Date: 2026-09-10 00:08:55
 * Author: Eric Yonng
 * Description: 
*/

#include <pch.h>
#include <service/LoginService/LoginService.h>

#include "LoginServiceFactory.h"
#include "LoginService/Comps/Test/Impl/TestMgrFactory.h"
#include <service/common/BaseComps/config/config.h>

#include "kernel/comp/Coroutines/CoDelay.h"
#include "kernel/comp/Coroutines/Runner.h"
#include "kernel/comp/Event/EventManager.h"
#include "kernel/comp/Event/LibEvent.h"
#include "kernel/comp/NetEngine/Poller/impl/IpRule/IpRuleMgr.h"
#include "OptionComp/storage/MongoDB/MongoDBComp.h"
#include "OptionComp/WinToast/Impl/WinToastMgrFactory.h"
#include "OptionComp/WinToast/Interface/IWinToastMgr.h"
#include "service/common/BaseComps/SessionMgrComp/Impl/SessionMgrFactory.h"
#include "service/common/BaseComps/StubHandle/Impl/StubHandleMgrFactory.h"
#include "service/common/BaseComps/SysLogic/Impl/SysLogicMgrFactory.h"
#include <kernel/comp/NetEngine/Poller/impl/Session/ISessionBridge.h>

#include "LoginService/Comps/Http/Impl/HttpServerProxyFactory.h"

LOGIN_SERVICE_BEGIN

LoginService::LoginService(KERNEL_NS::IServiceProxy *proxy)
:UnifiedService(proxy, KERNEL_NS::RttiUtil::GetTypeId<LoginService>())
,_storageOptions(KERNEL_NS::FileMonitor<SERVICE_NS::StorageOptions, KERNEL_NS::YamlDeserializer>::New_FileMonitor())
{
}

LoginService::~LoginService()
{
    _OnUnifiedServiceClear();
}

void LoginService::_OnUnifiedServiceClear() 
{
    if (_storageOptions)
    {
        KERNEL_NS::FileMonitor<SERVICE_NS::StorageOptions, KERNEL_NS::YamlDeserializer>::Delete_FileMonitor(_storageOptions);
        _storageOptions = NULL;
    }
}

void LoginService::_OnUnifiedServiceRegisterComps()
{
#ifdef CRYSTAL_STORAGE_ENABLE
    // mongodb
    RegisterComp<KERNEL_NS::MongodbProxyFactory>();
#endif
    
    // 事件转发器 从Service 转发到其他事件管理器
    // RegisterComp<EventRelayGlobalFactory>();
    // 配置表
    RegisterComp<SERVICE_NS::ConfigLoaderProxyFactory>();
    // 会话管理
    RegisterComp<SERVICE_NS::SessionMgrFactory>();
    // 系统逻辑管理
    RegisterComp<SERVICE_NS::SysLogicMgrFactory>();
    // 存根系统
    RegisterComp<SERVICE_NS::StubHandleMgrFactory>();

    // 测试
    RegisterComp<TestMgrFactory>();

    // http支持
    RegisterComp<HttpServerProxyFactory>();
}

Int32 LoginService::_OnUnifiedServiceInit()
{
    auto &serviceName = GetServiceName();
    if (!_storageOptions->Init(GetApp()->GetSourceWrap(), KERNEL_NS::LibString().AppendFormat("%s.StorageOptions", serviceName.c_str())))
    {
        CLOG_ERROR("init storage option fail, service name:%s", serviceName.c_str());
        return Status::ConfigError;
    }

    // 公钥私钥不能为空
    if(_rsaPrivKey.empty() || _rsaPubKey.empty())
    {
        CLOG_ERROR("rsa priv key or rsa pub key is empty service name:%s", serviceName.c_str());
        return Status::ConfigError;
    }
    
    return Status::Success;
}

Int32 LoginService::_OnUnifiedServiceCompsCreated()
{
    // db设置
#if CRYSTAL_STORAGE_ENABLE
    auto mongoProxy = GetComp<KERNEL_NS::IMongodbProxy>();
    // mongodb管理
    mongoProxy->SetMongodbMgr(GetApp()->GetComp<KERNEL_NS::IMongoDbMgr>());
    // 检查模块是否退出
    mongoProxy->SetCheckDependenceQuit([this](const KERNEL_NS::CompHostObject *host)->bool
    {
        return IsServiceModuleQuit(host);
    });
    // 设置Proxy退出
    mongoProxy->SetMongoProxyMaskQuit([this](const KERNEL_NS::CompHostObject *host)->void
    {
        MaskServiceModuleQuitFlag(host);
    });
    // 设置关注，退出的时候需要等待Proxy退出
    mongoProxy->SetRegisterFocus([this](const KERNEL_NS::CompHostObject *host) ->void
    {
        this->RegisterFocusServiceModule(host);
    });
    // 监听关闭事件
    mongoProxy->ListenClose(GetEventMgr(), EventEnums::QUIT_SERVICE_EVENT);
    
#endif
    
    // 配置路径设置
    auto configLoader = GetComp<SERVICE_NS::ConfigLoaderProxy>()->GetConfigLoader();
    auto curConfig = _serviceConfig->Current();
    configLoader->SetBasePath(curConfig->ConfigDataPath);

    // 设置ip rule mgr
    auto &config = GetApp()->GetKernelConfig();
    auto ipRuleMgr = GetComp<KERNEL_NS::IpRuleMgr>();
    auto flags = config.NetConfig.BlackWhiteListMode.ToFlags();
    if(!ipRuleMgr->SetBlackWhiteListFlag(flags))
    {
        CLOG_ERROR("SetBlackWhiteListFlag fail black white list flag:%u", flags);
        if(GetOwner())
            GetOwner()->SetErrCode(this, Status::Failed);
        return Status::Failed;
    }

    auto sysLogic = GetComp<SERVICE_NS::ISysLogicMgr>();
    sysLogic->SetSessionBridge(GetComp<KERNEL_NS::ISessionBridge>());
    sysLogic->SetTcpPollerMgr(_tcpPollerMgr);

    return Status::Success;
}

void LoginService::_OnEventLoopStart()
{
  KERNEL_NS::PostCaller([this]()->KERNEL_NS::CoTask<>
  {
      do
      {
          co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromSeconds(1));
            
          auto service = reinterpret_cast<IService *>(this);
          auto sysLogicMgr = service->GetComp<SERVICE_NS::ISysLogicMgr>();
          if(!sysLogicMgr->IsAllTaskFinish())
          {
              CLOG_WARN("%s not finish task.", sysLogicMgr->GetObjName().c_str());
              continue;
          }

          auto ev = KERNEL_NS::LibEvent::NewThreadLocal_LibEvent(EventEnums::SERVICE_WILL_STARTUP);
          GetEventMgr()->FireEvent(ev);

          ev = KERNEL_NS::LibEvent::NewThreadLocal_LibEvent(EventEnums::SERVICE_STARTUP);
          GetEventMgr()->FireEvent(ev);
          
#if CRYSTAL_TARGET_PLATFORM_WINDOWS
          auto span = static_cast<double>((KERNEL_NS::LibTime::Now() - GetApp()->GetAppStartTime()).GetTotalMilliSeconds()) / 1000;
          GetApp()->GetComp<KERNEL_NS::IWinToastMgr>()->Notify(KERNEL_NS::LibString().AppendFormat("%s started cost time:(%lf)seconds.", GetServiceName().c_str(), span));
#endif
          break;
      }
      while (true);

      CLOG_INFO("service start up, service:%s", ToString().c_str());
  });
}


void LoginService::Release()
{
    LoginService::DeleteByAdapter_LoginService(LoginServiceFactory::_buildType.V, this);
}

KERNEL_NS::SmartPtr<SERVICE_NS::StorageOptions, KERNEL_NS::AutoDelMethods::Release> LoginService::GetStorageOption() const
{
    return _storageOptions->Current();
}


LOGIN_SERVICE_END
