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

// TODO:业务组件
#include <Client/Comps/Comps.h>

#include <protocols/protocols.h>
#include <Client/ServiceFactory.h>
#include <Client/MyTestService.h>
#include <kernel/comp/LibStringYaml.h>
#include <kernel/comp/NetEngine/Poller/impl/Session/ISessionBridge.h>
#include <service/common/BaseComps/SysLogic/Interface/ISysLogicMgr.h>

SERVICE_BEGIN

// 配置项

MyTestService::MyTestService(KERNEL_NS::IServiceProxy *proxy)
:UnifiedService(proxy, KERNEL_NS::RttiUtil::GetTypeId<MyTestService>())
,_userOptions(KERNEL_NS::FileMonitor<UserOptions, KERNEL_NS::YamlDeserializer>::New_FileMonitor())
{
    // 消息到来是要私钥加密公钥解密
    _msgComingInRsaMode = KERNEL_NS::LibRsa::PRIV_ENCRYPT_PUB_DECRYPT;
    // 消息发出去公钥加密私钥解密
    _msgOutputRsaMode = KERNEL_NS::LibRsa::PUB_ENCRYPT_PRIV_DECRYPT;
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

void MyTestService::_OnUnifiedServiceClear()
{
    g_Log->Info(LOGFMT_OBJ_TAG("service %s service clear "), GetObjName().c_str());
    _Clear();
}

void MyTestService::_OnUnifiedServiceRegisterComps()
{
    // 会话管理
    RegisterComp<SessionMgrFactory>();
    
     // 系统逻辑管理
    RegisterComp<SysLogicMgrFactory>();
    // 存根系统
    RegisterComp<StubHandleMgrFactory>();

    // 测试组件
    RegisterComp<MyServiceCompFactory>();

    // 测试
    RegisterComp<TestMgrFactory>();

    // 用户管理
    // RegisterComp<ClientUserMgrFactory>();

    // const auto &serviceName = GetServiceName();
    // if(serviceName == "Client")
    // {
    //     // SendLog
    //     RegisterComp<SendLogFactory>();
    // }

    // if(serviceName == "LogReciever")
    // {
    //     RegisterComp<LogRecieverFactory>();
    // }

}

Int32 MyTestService::_OnUnifiedServiceInit()
{
    // poller event 接口初始化
    _eventMgr = KERNEL_NS::TlsUtil::GetPoller()->GetEventManager();

    Int32 err = Status::Success;
    {// 2.读取配置
        if(!_userOptions->Init(GetApp()->GetSourceWrap(), KERNEL_NS::LibString().AppendFormat("%s.UserOptions", GetServiceName().c_str())))
        {
            CLOG_ERROR("init user options fail, service name:%s", GetServiceName().c_str());
            return Status::ConfigError;
        }
        
        auto userOptions = _userOptions->Current();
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
    auto sysLogic = GetComp<ISysLogicMgr>();
    sysLogic->SetSessionBridge(GetComp<KERNEL_NS::ISessionBridge>());
    sysLogic->SetTcpPollerMgr(_tcpPollerMgr);
    return Status::Success;
}

void MyTestService::_Clear()
{
    if(_userOptions)
    {
        KERNEL_NS::FileMonitor<UserOptions, KERNEL_NS::YamlDeserializer>::Delete_FileMonitor(_userOptions);
        _userOptions = NULL;
    }
}

void MyTestService::_OnEventLoopStart()
{
    auto ev = KERNEL_NS::LibEvent::NewThreadLocal_LibEvent(EventEnums::SERVICE_WILL_STARTUP);
    GetEventMgr()->FireEvent(ev);

    ev = KERNEL_NS::LibEvent::NewThreadLocal_LibEvent(EventEnums::SERVICE_STARTUP);
    GetEventMgr()->FireEvent(ev);
}

SERVICE_END
