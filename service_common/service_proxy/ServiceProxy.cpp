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
 * Date: 2021-12-09 01:36:02
 * Author: Eric Yonng
 * Description: 
*/

#include <pch.h>
#include <service_common/service_proxy/ServiceProxy.h>
#include <service_common/service/service.h>
#include <service_common/application/Application.h>
#include <service_common/service_proxy/ServiceProxyFactory.h>
#include <service_common/service_proxy/ServiceProxyStatisticsInfo.h>
#include <kernel/comp/Log/log.h>

#include "kernel/comp/KernelFinally/KernelFinally.h"
#include "kernel/comp/NetEngine/Poller/Defs/PollerEvent.h"
#include "kernel/comp/NetEngine/Poller/impl/Session/LibSession.h"
#include "kernel/comp/NetEngine/Poller/interface/IPollerMgr.h"
#include "kernel/comp/thread/LibThread.h"
#include "kernel/comp/Utils/ContainerUtil.h"
#include <kernel/comp/LibStringYaml.h>

#include "kernel/comp/Coroutines/Runner.h"
#include "kernel/comp/thread/LibEventLoopThread.h"
#include <kernel/comp/NetEngine/Poller/impl/Session/ISessionBridge.h>

#include "kernel/comp/Coroutines/CoDelay.h"

SERVICE_COMMON_BEGIN
    ServiceProxy::ServiceProxy()
:IServiceProxy(KERNEL_NS::RttiUtil::GetTypeId<ServiceProxy>())
,_maxServiceId{0}
,_closeServiceNum{0}
,_activeServiceNum{0}
,_serviceFactory(NULL)
{

}
    
ServiceProxy::~ServiceProxy()
{
    _Clear();
}

void ServiceProxy::Release()
{
    ServiceProxy::DeleteByAdapter_ServiceProxy(ServiceProxyFactory::_buildType.V, this);
}

void ServiceProxy::PostMsg(UInt64 serviceId, KERNEL_NS::PollerEvent *msg, Int64 packetsCount)
{
    auto iter = _serviceIdRefRejectServiceStatus.find(serviceId);
    if(UNLIKELY(iter->second))
    {
        CLOG_DEBUG("reject post msg serviceId:%llu, msg:%s", serviceId, msg->ToString().c_str());
        msg->Release();
        return;
    }

    // service一定会等session全部退出
    auto service = _GetService(serviceId);
    if(UNLIKELY(!service))
    {
        CLOG_ERROR("post msg fail service not exists serviceId:%llu, msg:%s", serviceId, msg->ToString().c_str());
        msg->Release();
        return;
    }
        
    service->Push(msg);

    if(packetsCount > 0)
        service->AddRecvPackets(packetsCount);
}

bool ServiceProxy::IsServiceReady(const KERNEL_NS::LibString &serviceName) const
{
    _guard.Lock();
    bool isReady = !_idRefService.empty();
    for (auto iter : _idRefService)
    {
        auto service = iter.second;
        if (service->GetServiceName() != serviceName)
        {
            continue;
        }

        if (!service->IsReady())
        {
            _guard.Unlock();
            return false;
        }
    }
    _guard.Unlock();

    return isReady;
}

std::vector<IService *> ServiceProxy::GetServices(const KERNEL_NS::LibString &serviceName) const
{
    std::vector<IService *> services;
    _guard.Lock();
    for (auto iter : _idRefService)
    {
        auto service = iter.second;
        if (service->GetServiceName() != serviceName)
        {
            continue;
        }

        services.push_back(const_cast<IService *>(service));
    }
    _guard.Unlock();
    
    return services;
}

void ServiceProxy::PostQuitService()
{
    _guard.Lock();
    CLOG_INFO("will quit service count:%d", static_cast<Int32>(_idRefService.size()));
    for(auto iter : _idRefService)
    {
        CLOG_INFO("post quit service:%s", iter.second->GetServiceName().c_str());
        auto ev = KERNEL_NS::QuitServiceEvent::New_QuitServiceEvent();
        PostMsg(iter.second->GetServiceId(), ev);
    }
    _guard.Unlock();
}

KERNEL_NS::IProtocolStack *ServiceProxy::GetProtocolStack(KERNEL_NS::LibSession *session)
{
    const auto serviceId = session->GetServiceId();
    auto service = _GetService(serviceId);
    if(UNLIKELY(!service))
    {
        CLOG_ERROR("get protocol stack fail service not exists serviceId:%llu, sessionId:%llu", serviceId, session->GetId());
        return NULL;
    }

    return service->GetProtocolStack(session);
}

void ServiceProxy::CloseApp(Int32 err)
{
    GetOwner()->CastTo<Application>()->SinalFinish(err);
}

void ServiceProxy::OnMonitor(ServiceProxyStatisticsInfo &info)
{
    for(auto iter : _idRefService)
    {
        const auto serviceId = iter.first;

        _guard.Lock();
        bool isReject = false;
        auto iterStatus = _serviceIdRefRejectServiceStatus.find(serviceId);
        if(iterStatus !=  _serviceIdRefRejectServiceStatus.end())
            isReject = iterStatus->second;

        if(!isReject)
        {
            ServiceStatisticsInfo serviceInfo;
            iter.second->OnMonitor(serviceInfo);
            info._serviceStatistatics.push_back(serviceInfo);
        }

        _guard.Unlock();
    }
}

void ServiceProxy::Clear()
{
    _Clear();

    CLOG_INFO("service proxy clear");
}

Int32 ServiceProxy::_OnInit() 
{
    // 读取服务相关配置创建服务的线程
    auto application = GetOwner()->CastTo<Application>();
    _closeServiceNum = 0;
    _activeServiceNum = 0;

    {
        auto &yamlNode = application->GetYamlConfig();
        auto &&serviceCommonCfg = yamlNode["ServiceCommon"];
        if(!serviceCommonCfg.IsMap())
        {
            CLOG_ERROR("have no active service, SERVICE_COMMON_CONFIG_SEG:%s, ACTIVE_SERVICE_ITEM_KEY:%s", SERVICE_COMMON_CONFIG_SEG, ACTIVE_SERVICE_ITEM_KEY);
            SetErrCode(NULL, Status::ConfigError);
            return Status::ConfigError;
        }

        auto &&activeList = serviceCommonCfg["ActiveServiceItem"];
        if(!activeList.IsSequence())
        {
            CLOG_ERROR("ActiveServiceItem not sequence, SERVICE_COMMON_CONFIG_SEG:%s, ACTIVE_SERVICE_ITEM_KEY:%s", SERVICE_COMMON_CONFIG_SEG, ACTIVE_SERVICE_ITEM_KEY);
            SetErrCode(NULL, Status::ConfigError);
            return Status::ConfigError;
        }

        _activeServices = activeList.as<std::vector<KERNEL_NS::LibString>>();
        
        if(_activeServices.empty())
        {
            CLOG_ERROR("have no active service SERVICE_COMMON_CONFIG_SEG:%s, ACTIVE_SERVICE_ITEM_KEY:%s", SERVICE_COMMON_CONFIG_SEG, ACTIVE_SERVICE_ITEM_KEY);
            SetErrCode(NULL, Status::ConfigError);
            return Status::ConfigError;
        }
    }

    const Int32 serviceCount = static_cast<Int32>(_activeServices.size());
    _serviceThreads.resize(serviceCount);
    for(Int32 idx = 0; idx < serviceCount; ++idx)
    {
        const UInt64 serviceId = ++_maxServiceId;
        auto &serviceName = _activeServices[idx];
        auto newThread = new KERNEL_NS::LibEventLoopThread([serviceName, serviceId, this]()
        {
            KERNEL_NS::RunRightNow([serviceName, serviceId, this]()->KERNEL_NS::CoTask<>
            {
                co_await _OnServiceThread(serviceName, serviceId);
            });
        }, KERNEL_NS::LibString().AppendFormat("service-%llu-%s", serviceId, serviceName.c_str()));
        _serviceThreads[idx] = newThread;

        // 初始化服务的设施
        _OnPrepareServiceThread(serviceId, serviceName);
    }

    CLOG_INFO("init service proxy suc");
    return Status::Success;
}

Int32 ServiceProxy::_OnStart()
{
    for(auto thread : _serviceThreads)
    {
        thread->Start();
    }

    g_Log->Info(LOGFMT_OBJ_TAG("service proxy start."));
    return Status::Success;
}

void ServiceProxy::_OnWillClose()
{
    PostQuitService();

    CLOG_INFO("service proxy quit service loop...");

    // 等待所有service完成
    while (_closeServiceNum.load(std::memory_order_acquire) < _activeServiceNum.load(std::memory_order_acquire))
    {
        KERNEL_NS::SystemUtil::ThreadSleep(1000);
        CLOG_INFO("waiting for all service quit, close service num:%d, activeNum:%d"
            , _closeServiceNum.load(std::memory_order_acquire), _activeServiceNum.load(std::memory_order_acquire));
    }

    CLOG_INFO("service proxy half close service thread...");
    for(auto thread:_serviceThreads)
        thread->HalfClose();

    CLOG_INFO("service proxy finish close service thread...");

    for(auto thread:_serviceThreads)
        thread->FinishClose();

    MaskReady(false);

    CLOG_INFO("service proxy will close.");
}

void ServiceProxy::_OnClose()
{
    g_Log->Info(LOGFMT_OBJ_TAG("service proxy close"));
    _Clear();
    CompObject::_OnClose();
}

void ServiceProxy::_Clear()
{
    KERNEL_NS::ContainerUtil::DelContainer(_serviceThreads);

    if(_serviceFactory)
        _serviceFactory->Release();
    _serviceFactory = NULL;

    _idRefService.clear();
    _activeServices.clear();

    _serviceIdRefRejectServiceStatus.clear();
}

void ServiceProxy::_OnPrepareServiceThread(UInt64 serviceId, const KERNEL_NS::LibString &serviceName)
{
    _guard.Lock();

    _serviceIdRefRejectServiceStatus.insert(std::make_pair(serviceId, false));

    _guard.Unlock();
}

 KERNEL_NS::CoTask<> ServiceProxy::_OnServiceThread(const KERNEL_NS::LibString &serviceName, UInt64 serviceId)
 {
    g_Log->Info(LOGFMT_OBJ_TAG("service %s serviceId:%llu thread will start thread id:%llu.")
                    , serviceName.c_str(), serviceId, KERNEL_NS::SystemUtil::GetCurrentThreadId());
    KERNEL_NS::SmartPtr<IService, KERNEL_NS::AutoDelMethods::ReleaseSafe> service = _serviceFactory->Create(serviceName, this);

    bool cleanWithClose = false;
    Int32 errCode = Status::Success;
    bool hasAbnormal = false;
    
    KERNEL_FINALLY_BEGIN(cleaner)
    {
        // 异常走这里
        if(!hasAbnormal)
            return;

        // 必须不能再抛异常了
        try
        {
            if(cleanWithClose)
                service->WillClose();

            _guard.Lock();
            _idRefService.erase(serviceId);
            _guard.Unlock();

            if(cleanWithClose)
                service->Close();
        }
        catch (std::exception &e)
        {
            CLOG_ERROR("abnormal:%s, when clean service: %s", e.what(), service->IntroduceInfo().c_str());
        }
        catch (...)
        {
            CLOG_ERROR("unknown abnormal when clean service: %s", service->IntroduceInfo().c_str());
        }
    }
    KERNEL_FINALLY_END();

    // 服务启动需要管控异常
    try
    {
        do
        {
            // 设置参数
            service->SetServiceProxy(this);
            service->SetServiceId(serviceId);
            service->SetServiceName(serviceName);
            // 延迟后面处理
            service->SetDestroyCompsWhenErr(false);

            _guard.Lock();
            _idRefService.insert(std::make_pair(serviceId, service));
            _guard.Unlock();

            // 1.获取配置,创建激活的服务t中需要带本服务线程所需要的相关服务信息，且本线程必须是某个服务独占的
            CLOG_INFO("service %s init...", service->IntroduceInfo().c_str());
            errCode = service->Init();
            if(errCode != Status::Success)
            {
                g_Log->Error(LOGFMT_OBJ_TAG("service %s init fail errCode:%d "), service->IntroduceInfo().c_str(), errCode);
                SetErrCode(NULL, errCode);
                break;
            }

            // 2.启动服务
            CLOG_INFO("service %s start...",  service->IntroduceInfo().c_str());
            errCode = service->Start();
            if(errCode != Status::Success)
            {
                // TODO:失败后把所有组件都删了, ....
                g_Log->Error(LOGFMT_OBJ_TAG("service %s start fail errCode:%d"), service->IntroduceInfo().c_str(), errCode);
                SetErrCode(NULL, errCode);
                break;
            }

            cleanWithClose = true;
            g_Log->Info(LOGFMT_OBJ_TAG("service %s prepare loop..."), service->IntroduceInfo().c_str());
        }
        while (false);
        
    }
    catch (std::exception &e)
    {
        hasAbnormal = true;
        errCode = Status::Failed;
        cleanWithClose = true;
        g_Log->Error(LOGFMT_OBJ_TAG("service exception service:%s, exception:%s"), service->IntroduceInfo().c_str(), e.what());
        throw;
    }
    catch (...)
    {
        hasAbnormal = true;
        errCode = Status::Failed;
        cleanWithClose = true;
        g_Log->Error(LOGFMT_OBJ_TAG("service unknown exception service:%s"), service->IntroduceInfo().c_str());
        throw;
    }
    
    // 判断所有服务是否启动完成
    _guard.Lock();
    if(_idRefService.size() >= _serviceThreads.size())
    {
        g_Log->Info(LOGFMT_OBJ_TAG("all service start suc. service count:%llu, final suc service:%s"), static_cast<UInt64>(_idRefService.size()), service->IntroduceInfo().c_str());
        MaskReady(true);
    }
    _guard.Unlock();

    // 报错就退出
    if (errCode != Status::Success)
    {
        // TODO:sessionBridge还没初始化
        CLOG_WARN("service fail will quit service err:%d, service:%s", errCode, service->IntroduceInfo().c_str());
        service->QuitService();
    }

    // 3.服务的事件循环
    g_Log->Info(LOGFMT_OBJ_TAG("service %s safty event loop begin."), service->IntroduceInfo().c_str());
    co_await service->EventLoop();

    // 停止服务
    g_Log->Info(LOGFMT_OBJ_TAG("service %s reject service."), service->IntroduceInfo().c_str());
    _RejectService(serviceId);

    // 等待若秒
    co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromSeconds(5));
    
    // 4.事件循环结束,销毁
    g_Log->Info(LOGFMT_OBJ_TAG("service %s on event loop end..."), service->IntroduceInfo().c_str());

    // // 剔除所有service的会话
    // g_Log->Info(LOGFMT_OBJ_TAG("service %s quit all sessions..."), service->IntroduceInfo().c_str());
    // auto bridge = service->GetComp<KERNEL_NS::ISessionBridge>();
    // service->GetApp()->GetComp<KERNEL_NS::IPollerMgr>()->QuitAllSessions(service->GetServiceId(), bridge);

    try
    {
        g_Log->Info(LOGFMT_OBJ_TAG("service %s will close..."), service->IntroduceInfo().c_str());
        service->WillClose();
    }
    catch (std::exception &e)
    {
        g_Log->Error(LOGFMT_OBJ_TAG("abnormal:%s, when will close service: %s"), e.what(), service->IntroduceInfo().c_str());
    }
    catch (...)
    {
        g_Log->Error(LOGFMT_OBJ_TAG("unknown abnormal when will close service: %s"), service->IntroduceInfo().c_str());
    }

    try
    {
        g_Log->Info(LOGFMT_OBJ_TAG("service %s close..."), service->IntroduceInfo().c_str());
        service->Close();
    }
    catch (std::exception &e)
    {
        g_Log->Error(LOGFMT_OBJ_TAG("abnormal:%s, when close service: %s"), e.what(), service->IntroduceInfo().c_str());
    }
    catch (...)
    {
        g_Log->Error(LOGFMT_OBJ_TAG("unknown abnormal when close service: %s"), service->IntroduceInfo().c_str());
    }

    g_Log->Info(LOGFMT_OBJ_TAG("service %s close finish"), service->IntroduceInfo().c_str());

    // // 判断所有服务是否结束
    // const UInt64 closeNum = ++_closeServiceNum;
    // if(closeNum >= _serviceThreads.size())
    // {
    //     g_Log->Info(LOGFMT_OBJ_TAG("all service close suc, final service:%s, closeNum:%llu."), service->IntroduceInfo().c_str(), closeNum);
    //     MaskReady(false);
    // }
 }


SERVICE_COMMON_END