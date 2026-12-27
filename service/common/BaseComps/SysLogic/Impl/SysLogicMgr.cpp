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
 * Date: 2022-09-22 15:03:11
 * Author: Eric Yonng
 * Description: 系统的业务,如连接，监听等
*/

#include <pch.h>
#include <service/common/BaseComps/StubHandle/StubHandle.h>

#include <service/common/common.h>

#include <service/common/BaseComps/SysLogic/Impl/SysLogicMgr.h>
#include <service/common/BaseComps/SysLogic/Impl/SysLogicMgrFactory.h>

#include "kernel/comp/Event/EventManager.h"
#include "kernel/comp/Event/LibEvent.h"
#include "kernel/comp/NetEngine/Defs/LibConnectInfo.h"
#include "kernel/comp/NetEngine/Defs/LibListenInfo.h"
#include "kernel/comp/NetEngine/Defs/ProtocolType.h"
#include "kernel/comp/NetEngine/Poller/impl/Tcp/TcpPollerMgr.h"
#include <kernel/comp/NetEngine/Poller/impl/Session/ISessionBridge.h>
#include <kernel/comp/NetEngine/Poller/interface/IPollerMgr.h>

#include "kernel/comp/Coroutines/CoDelay.h"

SERVICE_BEGIN
    SysLogicMgr::SysLogicMgr()
:ISysLogicMgr(KERNEL_NS::RttiUtil::GetTypeId<SysLogicMgr>())
,_isListenComplted(false)
,_detectLink(NULL)
,_closeServiceStub(INVALID_LISTENER_STUB)
,_sessionDestroyStub(INVALID_LISTENER_STUB)
,_options(KERNEL_NS::FileMonitor<SysLogicOptions, KERNEL_NS::YamlDeserializer>::New_FileMonitor())
,_sessionBridge(NULL)
,_tcpPollerMgr(NULL)
{

}

SysLogicMgr::~SysLogicMgr()
{
    _Clear();
}

void SysLogicMgr::Release()
{
    SysLogicMgr::DeleteByAdapter_SysLogicMgr(SysLogicMgrFactory::_buildType.V, this);
}

Int32 SysLogicMgr::AddTcpListen(const KERNEL_NS::AddrIpConfig &ip, UInt16 port
, UInt64 &stub, KERNEL_NS::IDelegate<void, UInt64, Int32, const KERNEL_NS::Variant *, bool &> *delg
, Int32 sessionCount
, const KERNEL_NS::PacketOptions &packetOptions, Int32 family, Int32 protocolStackType) const
{
    // 1.校验ip
    if(!ip._ip.empty())
    {
        if(!KERNEL_NS::SocketUtil::IsIp(ip._ip))
        {
            g_Log->Warn(LOGFMT_OBJ_TAG("illegal ip:%s"), ip.ToString().c_str());
            return Status::SockError_IllegalIp;
        }
    }

    auto service = IGlobalSys::GetCurrentService();
    auto stubHandleMgr = service->GetComp<IStubHandleMgr>();
    stub = stubHandleMgr->NewStub();
    if(stubHandleMgr->HasStub(stub))
    {
        g_Log->Warn(LOGFMT_OBJ_TAG("stub callback is already existes please check stub:%llu, ip:%s, port:%hu, family:%d")
                    , stub, ip.ToString().c_str(), port, family);

        return Status::Repeat;
    }

    KERNEL_NS::SessionOption option;

    // 发送和接收缓冲区使用默认值
    auto &config = GetApp()->GetKernelConfig();
    option._noDelay = true;
    option._sockSendBufferSize = 0;
    option._sockRecvBufferSize = 0;
    option._sessionBufferCapicity = config.NetConfig.SessionBufferCapacity;

    if(packetOptions.PacketSpeedLimitSwitch)
    {
        option._sessionRecvPacketSpeedLimit =       config.NetConfig.SessionRecvPacketSpeedLimit;
        option._sessionRecvPacketSpeedTimeUnitMs =  config.NetConfig.SessionRecvPacketSpeedTimeUnitMs;
    }
    else
    {
        option._sessionRecvPacketSpeedLimit = 0;
        option._sessionRecvPacketSpeedTimeUnitMs = 0;
    }

    option._sessionRecvPacketStackLimit = config.NetConfig.SessionRecvPacketStackLimit;

    option._forbidRecv = true;
    option._protocolStackType = protocolStackType;

    // 消息接收限制
    if(packetOptions.PacketRecvBytesLimitSwitch)
    {
        option._sessionRecvPacketContentLimit = GetApp()->GetKernelConfig().NetConfig.SessionRecvPacketContentLimit;
    }
    else
    {
        option._sessionRecvPacketContentLimit = 0;
    }

    // 消息发送限制
    if(packetOptions.PacketSendBytesLimitSwitch)
    {
        option._sessionSendPacketContentLimit = GetApp()->GetKernelConfig().NetConfig.SessionSendPacketContentLimit;
    }
    else
    {
        option._sessionSendPacketContentLimit = 0;
    }

    auto listenInfo = KERNEL_NS::LibListenInfo::New_LibListenInfo();
    listenInfo->_ip = ip._ip;
    listenInfo->_port = port;
    listenInfo->_family = family;
    listenInfo->_serviceId = service->GetServiceId();
    listenInfo->_stub = stub;
    listenInfo->_protocolType = KERNEL_NS::ProtocolType::TCP;

    // windows下同一个端口只能一个session
    #if CRYSTAL_TARGET_PLATFORM_WINDOWS
    if(listenInfo->_port != 0)
        sessionCount = 1;
    #endif
    listenInfo->_sessionCount = sessionCount;
    listenInfo->_sessionOption = option;
    listenInfo->_bridge = const_cast<KERNEL_NS::ISessionBridge *>(GetService()->GetComp<KERNEL_NS::ISessionBridge>());

    if(g_Log->IsEnable(KERNEL_NS::LogLevel::Info))
        g_Log->Info(LOGFMT_OBJ_TAG("add listen info:%s"), listenInfo->ToString().c_str());

    auto tcpPollerMgr = service->GetTcpPollerMgr();
    tcpPollerMgr->PostAddlisten(listenInfo);

    // 回调
    if(delg)
        stubHandleMgr->NewHandle(stub, delg);

    if(g_Log->IsEnable(KERNEL_NS::LogLevel::Info))
        g_Log->Info(LOGFMT_OBJ_TAG("post a new listen ip:%s, port:%hu, family:%d, stub:%llu")
                , ip.ToString().c_str(), port, family, stub);

    return Status::Success;
}

Int32 SysLogicMgr::AddTcpListen(const KERNEL_NS::AddrIpConfig &ip, UInt16 port, UInt64 &stub, Int32 sessionCount, const KERNEL_NS::PacketOptions &packetOptions, Int32 family, Int32 protocolStackType) const
{
    return AddTcpListen(ip, port, stub, NULL, sessionCount, packetOptions, family, protocolStackType);
}

Int32 SysLogicMgr::AsynTcpConnect(const KERNEL_NS::AddrIpConfig &remoteIp, UInt16 remotePort, UInt64 &stub
, KERNEL_NS::IDelegate<void, UInt64, Int32, const KERNEL_NS::Variant *, bool &> *callback
, const KERNEL_NS::AddrIpConfig &localIp
, UInt16 localPort
, KERNEL_NS::IProtocolStack *stack /* 指定协议栈 */
, Int32 retryTimes    /* 超时重试次数 */
, Int64 periodMs  /* 超时时间 */
, const KERNEL_NS::PacketOptions &packetOptions /* 包配置 */
, Int32 family /* AF_INET:ipv4, AF_INET6:ipv6 */
, Int32 protocolStackType
) const
{
    // 1.校验参数
    if(remoteIp._ip.empty())
    {
        g_Log->Warn(LOGFMT_OBJ_TAG("invalid remote ip:%s"), remoteIp.ToString().c_str());
        return Status::SockError_IllegalIp;
    }

    if(!localIp._ip.empty() && !KERNEL_NS::SocketUtil::IsIp(localIp._ip))
    {
        g_Log->Warn(LOGFMT_OBJ_TAG("invalid local ip:%s"), localIp.ToString().c_str());
        return Status::SockError_IllegalIp;
    }

    auto service = IGlobalSys::GetCurrentService();
    auto stubHandlMgr = service->GetComp<IStubHandleMgr>();
    auto st = stubHandlMgr->NewHandle(callback, stub);
    if(st != Status::Success)
    {
        g_Log->Error(LOGFMT_OBJ_TAG("create new stub handler fail st:%d, remote ip:%s, port:%hu"), st, remoteIp.ToString().c_str(), remotePort);
        return Status::CreateNewStubFail;
    }

    auto &config = GetApp()->GetKernelConfig();
    KERNEL_NS::SessionOption option;
    option._noDelay = true;
    option._sockSendBufferSize = 0;
    option._sockRecvBufferSize = 0;
    option._sessionBufferCapicity = config.NetConfig.SessionBufferCapacity;

    {
        if(packetOptions.PacketSpeedLimitSwitch)
        {
            option._sessionRecvPacketSpeedLimit =       config.NetConfig.SessionRecvPacketSpeedLimit;
            option._sessionRecvPacketSpeedTimeUnitMs =  config.NetConfig.SessionRecvPacketSpeedTimeUnitMs;
        }
        else
        {
            option._sessionRecvPacketSpeedLimit = 0;
            option._sessionRecvPacketSpeedTimeUnitMs = 0;
        }

        // 消息接收限制
        if(packetOptions.PacketRecvBytesLimitSwitch)
        {
            option._sessionRecvPacketContentLimit = GetApp()->GetKernelConfig().NetConfig.SessionRecvPacketContentLimit;
        }
        else
        {
            option._sessionRecvPacketContentLimit = 0;
        }

        // 消息发送限制
        if(packetOptions.PacketSendBytesLimitSwitch)
        {
            option._sessionSendPacketContentLimit = GetApp()->GetKernelConfig().NetConfig.SessionSendPacketContentLimit;
        }
        else
        {
            option._sessionSendPacketContentLimit = 0;
        }
    }
    
    option._sessionRecvPacketStackLimit = config.NetConfig.SessionRecvPacketStackLimit;

    option._forbidRecv = false;
    option._protocolStackType = protocolStackType;

    auto connectInfo = KERNEL_NS::LibConnectInfo::New_LibConnectInfo();
    connectInfo->_localIp = localIp;
    connectInfo->_localPort = localPort;
    connectInfo->_targetIp = remoteIp;
    connectInfo->_targetPort = remotePort;
    connectInfo->_family = static_cast<UInt16>(family);
    connectInfo->_protocolType = KERNEL_NS::ProtocolType::TCP;
    connectInfo->_pollerId = 0;
    connectInfo->_retryTimes = retryTimes;
    connectInfo->_periodMs = periodMs;
    connectInfo->_stub = stub;
    connectInfo->_fromServiceId = service->GetServiceId();
    connectInfo->_stack = stack;
    connectInfo->_sessionOption = option;
    // g_Log->Info(LOGFMT_OBJ_TAG("add connect info:%s"), connectInfo->ToString().c_str());
    auto tcpPollerMgr = service->GetTcpPollerMgr();
    tcpPollerMgr->PostConnect(connectInfo);

    return Status::Success;
}

bool SysLogicMgr::IsAllTaskFinish() const
{
    if (!_unhandledContectAddr.empty())
        return false;
    
    // 监听端口是否都结束
    if (_unhandledListenAddr.empty() || _isListenComplted)
        return true;
    
    return false;
}

void SysLogicMgr::SetSessionBridge(KERNEL_NS::ISessionBridge *sessionBridge)
{
    _sessionBridge = sessionBridge;
}

void SysLogicMgr::SetTcpPollerMgr(KERNEL_NS::TcpPollerMgr *tcpPollerMgr)
{
    _tcpPollerMgr = tcpPollerMgr;
}


Int32 SysLogicMgr::_OnGlobalSysInit()
{
    _detectLink = KERNEL_NS::LibTimer::NewThreadLocal_LibTimer();
    _detectLink->SetTimeOutHandler(this, &SysLogicMgr::_OnDetectLinkTimer);


    _closeServiceStub = GetEventMgr()->AddListener(EventEnums::QUIT_SERVICE_EVENT, this, &SysLogicMgr::_CloseServiceEvent);
    _sessionDestroyStub = GetEventMgr()->AddListener(EventEnums::SESSION_DESTROY, this, &SysLogicMgr::_OnSessionDestroy);

    if(!_options->Init(GetApp()->GetSourceWrap(), KERNEL_NS::LibString().AppendFormat("%s.SysLogicOptions", GetService()->GetServiceName().c_str())))
    {
        CLOG_ERROR("SysLogicOptions init fail service name:%s", GetService()->GetServiceName().c_str());
        return Status::ConfigError;
    }
    
    if (!_sessionBridge)
    {
        CLOG_ERROR("have no session bridge please check");
        return Status::ConfigError;
    }
    
    if (!_tcpPollerMgr)
    {
        CLOG_ERROR("have no tcp poller mgr please check");
        return Status::ConfigError;
    }

    return Status::Success;
}

Int32 SysLogicMgr::_OnHostStart()
{
    // 1.添加监听
    auto &listenAddrs = _options->Current()->TcpListenList;
    
    for(auto &addrInfo : listenAddrs)
    {
        auto &&addrIp = addrInfo.ToAddrIp();
        
#if CRYSTAL_TARGET_PLATFORM_WINDOWS
        if(addrInfo.Port != 0)
            _unhandledListenAddr.push_back(std::make_pair(addrIp, std::make_pair(1, false)));
        else
            _unhandledListenAddr.push_back(std::make_pair(addrIp, std::make_pair(addrInfo.ListenSessionCount, false)));
#else
            _unhandledListenAddr.push_back(std::make_pair(addrIp, std::make_pair(addrInfo.ListenSessionCount, false)));
#endif
        
        auto index = _unhandledListenAddr.size() - 1;
        KERNEL_NS::PostCaller([this, addrIp, addrInfo, index]()->KERNEL_NS::CoTask<>
        {
            auto ret = co_await _sessionBridge->AddTcpListen(addrInfo.TurnStackType(), static_cast<UInt16>(addrInfo.Port), addrIp._ip
                , addrInfo.ListenSessionCount, addrInfo.ToPacketOptions());
            
            if (ret._errCode != Status::Success)
            {
                CLOG_ERROR("AddTcpListen fail errCode:%d, addrInfo:%s", ret._errCode, addrInfo.ToString().c_str());
                co_return;
            }
            
            CLOG_INFO("Add Listen success addrInfo:%s, real count:%d", addrInfo.ToString().c_str(), static_cast<Int32>(ret._sessionIds.size()));
            
            auto &unhandledInfo = _unhandledListenAddr[index];
            unhandledInfo.second.first -= static_cast<Int32>(ret._sessionIds.size());
            _listenSessionIds.insert(ret._sessionIds.begin(), ret._sessionIds.end());
            if (unhandledInfo.second.first <= 0)
            {
                unhandledInfo.second.second = true;
            }
        });
    }

    // 4.启动定时器检测
    _detectLink->Schedule(1000);

    return Status::Success;
}

void SysLogicMgr::_OnGlobalSysClose()
{
    _Clear();

    if (_closeServiceStub != INVALID_LISTENER_STUB)
    {
        GetEventMgr()->RemoveListenerX(_closeServiceStub);
    }
    if (_sessionDestroyStub != INVALID_LISTENER_STUB)
    {
        GetEventMgr()->RemoveListenerX(_sessionDestroyStub);
    }
}

void SysLogicMgr::OnStartup()
{
    KERNEL_NS::LibString listenAddrs;
    auto currentConfig = _options->Current();
    for(auto &addr : currentConfig->TcpListenList)
    {
        listenAddrs.AppendData(addr.ToString());
        listenAddrs.AppendFormat(";");
    }

    g_Log->Info(LOGFMT_OBJ_TAG("service start up finish:%s, listen at:%s"), ToString().c_str(), listenAddrs.c_str());

}

void SysLogicMgr::_OnDetectLinkTimer(KERNEL_NS::LibTimer *timer)
{
    // 1.检测监听是否成功
    bool isListenCompleted = true;
    for(auto iter : _unhandledListenAddr)
    {
        if(!iter.second.second)
        {
            CLOG_WARN("listen addr %s, not success...", iter.first.ToString().c_str());
            isListenCompleted = false;
        }
    }

    for(auto iter : _unhandledContectAddr)
    {
        auto addrConfig = iter.second;
        auto toIpv4 = addrConfig->_remoteIp._isHostName ? (addrConfig->_remoteIp._toIpv4 ? "to ipv4" : "to ipv6") : "None";
        CLOG_WARN("connect [%s:%hu => %s:%hu(%s)]...", addrConfig->_localIp._ip.c_str(), addrConfig->_localPort
        , addrConfig->_remoteIp._ip.c_str(), addrConfig->_remotePort, toIpv4);
    }

    if(isListenCompleted && _unhandledContectAddr.empty())
    {
        _isListenComplted = true;
        timer->Cancel();

        auto ev = KERNEL_NS::LibEvent::NewThreadLocal_LibEvent(EventEnums::SERVICE_COMMON_SESSION_READY);
        GetEventMgr()->FireEvent(ev);
    }
}

void SysLogicMgr::_OnConnectRes(UInt64 stub, Int32 errCode, const KERNEL_NS::Variant *params, bool &doRemove)
{
    auto failureIps = (*params)[EventParams::TARGET_ADDR_FAILURE_IP_SET].AsPtr<std::set<KERNEL_NS::LibString>>();
    auto targetAddrConfig = (*params)[EventParams::TARGET_ADDR_IP_CONFIG].AsPtr<KERNEL_NS::AddrIpConfig>();
    auto remoteAddr = (*params)[EventParams::REMOTE_ADDR].AsPtr<KERNEL_NS::BriefAddrInfo>();
    auto localAddr = (*params)[EventParams::LOCAL_ADDR].AsPtr<KERNEL_NS::BriefAddrInfo>();
    auto sessionId = (*params)[EventParams::SESSION_ID].AsUInt64();
    auto packetOptions = (*params)[EventParams::TARGET_PACKET_OPTIONS].AsPtr<KERNEL_NS::PacketOptions>();

    if(errCode != Status::Success)
    {
        if(g_Log->IsEnable(KERNEL_NS::LogLevel::Info))
            g_Log->Info(LOGFMT_OBJ_TAG("[connect res]fail, [%s:%hu => %s:%hu] fail stub:%llu, sessionId:%llu, errCode:%d, failure ip:%s")
            , localAddr->_ip.c_str(), localAddr->_port, targetAddrConfig->_ip.c_str(), remoteAddr->_port,  stub, sessionId, errCode
            , KERNEL_NS::StringUtil::ToString(*failureIps, ',').c_str());

        auto iter = _unhandledContectAddr.find(stub);
        if(iter == _unhandledContectAddr.end())
        {
            g_Log->Warn(LOGFMT_OBJ_TAG("[connect res]unhandled connect callback not exists stub:%llu"), stub);
            return;
        }

        // 失败要重新连接
        Int32 af = AF_INET;
        auto addr = iter->second;
        if(addr->_remoteIp._isHostName)
        {
            af = addr->_remoteIp._toIpv4 ? AF_INET : AF_INET6;
        }
        else
        {
            af = KERNEL_NS::SocketUtil::IsIpv4(addr->_remoteIp._ip) ? AF_INET : AF_INET6;
        }
        stub = 0;
        auto st = ISysLogicMgr::AsynTcpConnect(addr->_remoteIp
        , addr->_remotePort
        , stub
        , this
        , &SysLogicMgr::_OnConnectRes
        , addr->_localIp
        , addr->_localPort
        , NULL
        , 0
        , 0
        ,  *packetOptions
        , af
        , addr->_protocolStackType);
        if(st != Status::Success)
        {
            g_Log->Error(LOGFMT_OBJ_TAG("[connect res]asyn connect fail st:%d, center addr:%s"), st, addr->ToString().c_str());
            return;
        }

        if(stub == 0)
        {
            g_Log->Warn(LOGFMT_OBJ_TAG("[connect res]asyn tcp connect stub fail addr:%s"), addr->ToString().c_str());
            return;
        }

        _unhandledContectAddr.erase(iter);
        _unhandledContectAddr.insert(std::make_pair(stub, addr));

        if(g_Log->IsEnable(KERNEL_NS::LogLevel::Info))
        {
            auto toIpv4 = addr->_remoteIp._isHostName ? (addr->_remoteIp._toIpv4 ? "to ipv4" : "to ipv6") : "None";
            g_Log->Info(LOGFMT_OBJ_TAG("[connect res]try reconnect [%s:%hu => %s:%hu(%s)]... \n addr:%s")
            , addr->_localIp._ip.c_str(), addr->_localPort, addr->_remoteIp._ip.c_str(), addr->_remotePort, toIpv4, addr->ToString().c_str());
        }

        return;
    }

    auto iter = _unhandledContectAddr.find(stub);
    if(iter == _unhandledContectAddr.end())
    {
        g_Log->Warn(LOGFMT_OBJ_TAG("[connect res]suc but have no callback stub:%llu"), stub);
        return;
    }

    if(g_Log->IsEnable(KERNEL_NS::LogLevel::Info))
    {
        auto addrInfo = iter->second;
        g_Log->Info(LOGFMT_OBJ_TAG("[connect res]success, stub:%llu, sessionId:%llu [%s:%hu => %s(%s):%hu]\naddr info:%s ")
        , stub, sessionId, localAddr->_ip.c_str(), localAddr->_port
        , addrInfo->_remoteIp._ip.c_str(), remoteAddr->_ip.c_str(), remoteAddr->_port
        , addrInfo->ToString().c_str());
    }

    _unhandledContectAddr.erase(iter);
}

void SysLogicMgr::_DoQuitListenSessions()
{
    auto service = GetService();
    for (auto iter = _listenSessionIds.begin(); iter != _listenSessionIds.end(); )
    {
        auto sessionId = *iter;
        auto session = service->GetComp<ISessionMgr>()->GetSession(sessionId);
        if (!session)
        {
            iter = _listenSessionIds.erase(iter);
            continue;
        }
        
        CLOG_INFO("post close listen session id:%llu, session:%s", sessionId, session->ToString().c_str());
        ++iter;
        service->GetApp()->GetComp<KERNEL_NS::IPollerMgr>()->GetComp<KERNEL_NS::TcpPollerMgr>()
        ->PostCloseSession(session->GetSessionInfo()->_pollerId,  service->GetServiceId(), service->GetComp<KERNEL_NS::ISessionBridge>(), sessionId, 0, true, true);
    }
    
    // 退出listen sessions
    KERNEL_NS::PostCaller([this]()->KERNEL_NS::CoTask<>
    {
        while (!_listenSessionIds.empty())
        {
            co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromSeconds(1));
            CLOG_INFO("waiting all listen session closed left:%d...", static_cast<Int32>(_listenSessionIds.size()));
        }
        
        CLOG_INFO("all listen session closed");
        GetService()->MaskServiceModuleQuitFlag(this);
        
        co_return;
    });
}

void SysLogicMgr::_CloseServiceEvent(KERNEL_NS::LibEvent *ev)
{
    // 没有, 或者都监听完成了则请求退出所有监听会话
    if (_unhandledListenAddr.empty() || _isListenComplted)
    {
        _DoQuitListenSessions();
        
        return;
    }
    
    // 等待 _isListenComplted 为true 后退出所有监听会话
    KERNEL_NS::PostCaller([this]()->KERNEL_NS::CoTask<>
    {
        while (!_isListenComplted)
        {
            co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromSeconds(1));
            
            CLOG_INFO("waiting add listen completed...");
        }
        
        CLOG_INFO("add listen all completed.");
        _DoQuitListenSessions();
    });
}

void SysLogicMgr::_OnSessionDestroy(KERNEL_NS::LibEvent *ev)
{
    auto sessionId = ev->GetParam(EventParams::SESSION_ID).AsUInt64();
    _listenSessionIds.erase(sessionId);
}



void SysLogicMgr::_Clear()
{
    _unhandledListenAddr.clear();
    _unhandledContectAddr.clear();

    if(_detectLink)
    {
        KERNEL_NS::LibTimer::DeleteThreadLocal_LibTimer(_detectLink);
        _detectLink = NULL;
    }

    if(_options)
    {
        KERNEL_NS::FileMonitor<SysLogicOptions, KERNEL_NS::YamlDeserializer>::Delete_FileMonitor(_options);
        _options = NULL;
    }
}

SERVICE_END
