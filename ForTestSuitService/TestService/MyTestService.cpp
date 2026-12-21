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
 * Date: 2022-06-26 19:11:12
 * Author: Eric Yonng
 * Description: 
*/

#include <pch.h>
#include <kernel/kernel.h>
#include <service_common/ServiceCommon.h>
#include <service/common/common.h>
#include <TestService/Common/ServiceCommon.h>

// TODO:业务组件
#include <TestService/Comps/Comps.h>

#include <protocols/protocols.h>
#include <TestService/ServiceFactory.h>
#include <TestService/MyTestService.h>
#include <kernel/comp/LibStringYaml.h>
#include <kernel/comp/SmartPtr.h>
#include <service/common/Configs/StorageOptions.h>
#include <OptionComp/storage/MongoDB/MongoDBComp.h>

#include "OptionComp/storage/MongoDB/Impl/MongodbProxyFactory.h"
#include "OptionComp/storage/MongoDB/Interface/IMongodbProxy.h"
#include <kernel/comp/NetEngine/Poller/impl/Session/ISessionBridge.h>

SERVICE_BEGIN
    // 配置项

MyTestService::MyTestService(KERNEL_NS::IServiceProxy *proxy)
:UnifiedService(proxy, KERNEL_NS::RttiUtil::GetTypeId<MyTestService>())
,_storageOptions(KERNEL_NS::FileMonitor<StorageOptions, KERNEL_NS::YamlDeserializer>::New_FileMonitor())
,_dbLoadedEventStub(INVALID_LISTENER_STUB)
,_dbLoaded(false)
{
    ILogicSys::GetCurrentService() = this;
}

MyTestService::~MyTestService()
{
    _OnUnifiedServiceClear();
}

void MyTestService::Release()
{
    MyTestService::DeleteByAdapter_MyTestService(ServiceFactory::_buildType.V, this);
}

KERNEL_NS::SmartPtr<StorageOptions, KERNEL_NS::AutoDelMethods::Release> MyTestService::GetStorageOption() const
{
    return _storageOptions->Current();
}


void MyTestService::_OnUnifiedServiceClear()
{
    g_Log->Info(LOGFMT_OBJ_TAG("service %s service clear "), GetObjName().c_str());
    _Clear();
}

void MyTestService::_OnUnifiedServiceRegisterComps()
{
#ifdef CRYSTAL_STORAGE_ENABLE
    // mongodb
    RegisterComp<KERNEL_NS::MongodbProxyFactory>();
#endif
    
    // 事件转发器 从Service 转发到其他事件管理器
    RegisterComp<EventRelayGlobalFactory>();
    // 配置表
    RegisterComp<ConfigLoaderProxyFactory>();
    // 会话管理
    RegisterComp<SessionMgrFactory>();
     // 系统逻辑管理
    RegisterComp<SysLogicMgrFactory>();
    // 存根系统
    RegisterComp<StubHandleMgrFactory>();

#ifdef CRYSTAL_STORAGE_ENABLE
    // 存储组件
    // RegisterComp<MysqlMgrFactory>();
#endif

    // 全球唯一id组件(需要有存储组件)
    // RegisterComp<GlobalUidMgrFactory>();

    // 跨时间组件(需要有GlobalUidMgr与存储组件)
    RegisterComp<PassTimeGlobalFactory>();

    // 测试组件
    // RegisterComp<MyServiceCompFactory>();

    // 测试
    RegisterComp<TestMgrFactory>();

    // 用户系统
    RegisterComp<UserMgrFactory>();

    // 昵称系统
    // RegisterComp<NicknameGlobalFactory>();

    // 图书馆
    // RegisterComp<LibraryGlobalFactory>();

    // 邀请码
    // RegisterComp<InviteCodeGlobalFactory>();

    // 书袋
    // RegisterComp<BookBagGlobalFactory>();

    // 离线处理模块
    // RegisterComp<OfflineGlobalFactory>();

    // 通知模块
    // RegisterComp<NotifyGlobalFactory>();

    // 系统日志模块
    // RegisterComp<SystemLogGlobalFactory>();

    // 插件集
    RegisterComp<PluginMgrFactory>();

    // 中转节点功能
    // RegisterComp<MiddleNodeMgrFactory>();
}

Int32 MyTestService::_OnUnifiedServiceInit()
{
    auto &serviceName = GetServiceName();
    {// 2.读取配置
        if (!_storageOptions->Init(GetApp()->GetSourceWrap(), KERNEL_NS::LibString().AppendFormat("%s.StorageOptions", serviceName.c_str())))
        {
            CLOG_ERROR("init storage option fail, service name:%s", serviceName.c_str());
            return Status::ConfigError;
        }
    }

    g_Log->Info(LOGFMT_OBJ_TAG("service %s init suc "), GetObjName().c_str());
    return Status::Success;
}

Int32 MyTestService::_OnServicePriorityLevelCompsCreated()
{

    return Status::Success;
}

Int32 MyTestService::_OnUnifiedServiceCompsCreated()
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

    _dbLoadedEventStub = GetEventMgr()->AddListener(EventEnums::DB_LOADED_FINISH_ON_STARTUP, this, &MyTestService::_OnDbLoaded);

    // 设置回调
// #ifdef CRYSTAL_STORAGE_ENABLE
//     auto globalUidMgr = GetComp<IGlobalUidMgr>();
//     if(globalUidMgr)
//     {
//         auto mysqlMgr = GetComp<IMysqlMgr>();
//         globalUidMgr->SetUpdateLastIdCallback(mysqlMgr, &IMysqlMgr::PurgeAndWaitComplete);
//     }
// #endif
    
    auto sysLogic = GetComp<ISysLogicMgr>();
    sysLogic->SetSessionBridge(GetComp<KERNEL_NS::ISessionBridge>());
    sysLogic->SetTcpPollerMgr(_tcpPollerMgr);
    
    // 设置帧尾回调
    GetPoller()->SetFrameTick(this, &MyTestService::_OnFrameTick);

    _CheckStartup();

    return Status::Success;
}


void MyTestService::_OnDbLoaded(KERNEL_NS::LibEvent *ev)
{
    _dbLoaded = true;
    
}
bool MyTestService::HasDbComps() const
{
    // TODO:后续如果接入mongodb则替换掉
    return GetComp<IMysqlMgr>();
}

void MyTestService::_CheckStartup()
{
    KERNEL_NS::PostCaller([this]()->KERNEL_NS::CoTask<>
    {
        do
        {
            co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromSeconds(1));
            
            auto service = reinterpret_cast<IService *>(this);
            auto sysLogicMgr = service->GetComp<ISysLogicMgr>();
            if(!sysLogicMgr->IsAllTaskFinish())
            {
                CLOG_WARN("%s not finish task.", sysLogicMgr->GetObjName().c_str());
                continue;
            }

            // 先执行跨天
            auto passTimeGlobal = service->GetComp<IPassTimeGlobal>();
            if(passTimeGlobal)
                co_await passTimeGlobal->CheckPassTime();

            auto ev = KERNEL_NS::LibEvent::NewThreadLocal_LibEvent(EventEnums::SERVICE_WILL_STARTUP);
            GetEventMgr()->FireEvent(ev);

            ev = KERNEL_NS::LibEvent::NewThreadLocal_LibEvent(EventEnums::SERVICE_STARTUP);
            GetEventMgr()->FireEvent(ev);

            break;
        }
        while (true);

        CLOG_INFO("service start up, service:%s", ToString().c_str());
    });
    
}


void MyTestService::_Clear()
{
    auto eventMgr = GetEventMgr();
    if(eventMgr && (_dbLoadedEventStub != INVALID_LISTENER_STUB))
        eventMgr->RemoveListenerX(_dbLoadedEventStub);

    if (_storageOptions)
    {
        KERNEL_NS::FileMonitor<StorageOptions, KERNEL_NS::YamlDeserializer>::Delete_FileMonitor(_storageOptions);
        _storageOptions = NULL;
    }
}


void MyTestService::_OnFrameTick()
{
    auto ev = KERNEL_NS::LibEvent::NewThreadLocal_LibEvent(EventEnums::SERVICE_FRAME_TICK);
    GetEventMgr()->FireEvent(ev);
}


SERVICE_END
