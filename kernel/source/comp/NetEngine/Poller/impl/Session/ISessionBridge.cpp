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
// Date: 2026-09-24 22:09:54
// Author: Eric Yonng
// Description:

#include <pch.h>
#include <kernel/comp/NetEngine/Poller/impl/Session/ISessionBridge.h>
#include <kernel/comp/Poller/Poller.h>

#include "kernel/comp/Lock/Impl/CoLocker.h"
#include "kernel/comp/NetEngine/Poller/Defs/PollerEvent.h"
#include "kernel/comp/NetEngine/Poller/impl/Session/SessionOption.h"
#include "kernel/comp/Utils/SocketUtil.h"
#include <kernel/comp/Config/Config.h>

#include "kernel/comp/Event/LibEvent.h"
#include "kernel/comp/NetEngine/Defs/LibConnectInfo.h"
#include "kernel/comp/NetEngine/Defs/LibListenInfo.h"
#include "kernel/comp/NetEngine/Defs/ProtocolType.h"
#include "kernel/comp/NetEngine/Poller/impl/Tcp/TcpPollerMgr.h"
#include "kernel/comp/Utils/ContainerUtil.h"
#include "kernel/comp/Utils/StringUtil.h"
#include <kernel/comp/CommonEvent.h>
#include <kernel/comp/CommonEventParams.h>
#include <kernel/comp/LibTime.h>

#include "kernel/comp/Event/EventManager.h"
#include "kernel/comp/NetEngine/LibPacket.h"

KERNEL_BEGIN
    ISessionBridge::ISessionBridge(UInt64 objTypeId)
:CompObject(objTypeId)
    ,_bridgePoller(NULL)
    ,_netConfig(NULL)
    ,_tcpPollerMgr(NULL)
    ,_pollerMgr(NULL)
    ,_eventMgr(NULL)
{
        
}

ISessionBridge::~ISessionBridge()
{
    if(_netConfig)
    {
        NetConfig::DeleteThreadLocal_NetConfig(_netConfig);
    }
    ContainerUtil::DelContainer2(_pollerEventHandler);
}

void ISessionBridge::PostMsg(PollerEvent *msg, Int64 packetsCount)
{
    auto bridgeEvent = SessionBridgeEvent::New_SessionBridgeEvent();
    bridgeEvent->_events = LibList<PollerEvent *>::New_LibList();
    bridgeEvent->_events->PushBack(msg);
    bridgeEvent->_sessionBridge = this;
    
    CLOG_DEBUG("session bridge post msg:%s", msg->ToString().c_str());
    
    _bridgePoller->Push(bridgeEvent);
}

void ISessionBridge::PostMsg(KERNEL_NS::LibList<KERNEL_NS::PollerEvent *> *msg, Int64 packetsCount)
{
    auto bridgeEvent = SessionBridgeEvent::New_SessionBridgeEvent();
    bridgeEvent->_events = msg;
    bridgeEvent->_sessionBridge = this;
    _bridgePoller->Push(bridgeEvent);
}

void ISessionBridge::DoEvents(LibList<PollerEvent *> *&events)
{
    if(UNLIKELY(!events))
        return;

    for(auto iter = events->Begin(); iter; )
    {
        auto data = iter->_data;
        
        auto iterHandler = _pollerEventHandler.find(data->_type);
        if(LIKELY(iterHandler != _pollerEventHandler.end()))
        {
            auto handler = iterHandler->second;
            handler->Invoke(data);
        }
        else
        {
            CLOG_ERROR("event not Subscribe event:%s", data->ToString().c_str());
        }

        if(LIKELY(data))
            data->Release();
        
        iter = events->Erase(iter);
    }
}

void ISessionBridge::SetNetConfig(const KERNEL_NS::NetConfig &config)
{
    if(UNLIKELY(_netConfig))
    {
        CLOG_ERROR("net config releated");
        return;
    }

    _netConfig = NetConfig::NewThreadLocal_NetConfig(config);
}


CoTask<KERNEL_NS::AsyncMultiResult> ISessionBridge::AddTcpListen(Int32 protocolStackType, UInt16 port, const LibString addr
    , Int32 sessionCount, const KERNEL_NS::PacketOptions packetOptions)
{
    KERNEL_NS::AsyncMultiResult finalRes;

    // 1.校验ip
    if(!addr.empty())
    {
        if(!KERNEL_NS::SocketUtil::IsIp(addr))
        {
            CLOG_ERROR("illegal ip:%s", addr.c_str());
            finalRes._errCode = Status::ParamError;
            co_return finalRes;
        }
    }
    
    KERNEL_NS::SessionOption option;

    // 发送和接收缓冲区使用默认值
    option._noDelay = true;
    option._sockSendBufferSize = 0;
    option._sockRecvBufferSize = 0;
    option._sessionBufferCapicity = _netConfig->SessionBufferCapacity;

    if(packetOptions.PacketSpeedLimitSwitch)
    {
        option._sessionRecvPacketSpeedLimit =       _netConfig->SessionRecvPacketSpeedLimit;
        option._sessionRecvPacketSpeedTimeUnitMs =  _netConfig->SessionRecvPacketSpeedTimeUnitMs;
    }
    else
    {
        option._sessionRecvPacketSpeedLimit = 0;
        option._sessionRecvPacketSpeedTimeUnitMs = 0;
    }

    option._sessionRecvPacketStackLimit = _netConfig->SessionRecvPacketStackLimit;

    option._forbidRecv = true;
    option._protocolStackType = protocolStackType;

    // 消息接收限制
    if(packetOptions.PacketRecvBytesLimitSwitch)
    {
        option._sessionRecvPacketContentLimit = _netConfig->SessionRecvPacketContentLimit;
    }
    else
    {
        option._sessionRecvPacketContentLimit = 0;
    }

    // 消息发送限制
    if(packetOptions.PacketSendBytesLimitSwitch)
    {
        option._sessionSendPacketContentLimit = _netConfig->SessionSendPacketContentLimit;
    }
    else
    {
        option._sessionSendPacketContentLimit = 0;
    }

    KERNEL_NS::SmartPtr<KERNEL_NS::AsyncResult, KERNEL_NS::AutoDelMethods::Release> res = KERNEL_NS::AsyncResult::NewThreadLocal_AsyncResult();
    auto listenInfo = KERNEL_NS::LibListenInfo::New_LibListenInfo();
    auto family = KERNEL_NS::SocketUtil::IsIpv4(addr) ? AF_INET : AF_INET6;
    listenInfo->_ip = addr;
    listenInfo->_port = port;
    listenInfo->_family = family;
    listenInfo->_protocolType = KERNEL_NS::ProtocolType::TCP;

    // windows下同一个端口只能一个session
#if CRYSTAL_TARGET_PLATFORM_WINDOWS
    if(listenInfo->_port != 0)
        sessionCount = 1;
#endif
    
    listenInfo->_sessionCount = sessionCount;
    listenInfo->_sessionOption = option;
    listenInfo->_bridge = this;

    KERNEL_NS::SmartPtr<CoLocker, KERNEL_NS::AutoDelMethods::Release> lck = KERNEL_NS::CoLocker::NewThreadLocal_CoLocker();
    listenInfo->_lck = lck.AsSelf();
    listenInfo->_asyncResult = res.AsSelf();

    CLOG_INFO("will add listen info:%s", listenInfo->ToString().c_str());

    if(!_tcpPollerMgr->PostAddlisten(listenInfo))
    {
        CLOG_ERROR("tcp mgr post add listen fail, [%s:%hu]", addr.c_str(), port);
        finalRes._errCode = Status::ParamError;

        co_return finalRes;
    }

    // 所有session count 监听完成才返回
    KERNEL_NS::SmartPtr<Int32, KERNEL_NS::AutoDelMethods::CustomDelete> countRes = KERNEL_NS::KernelCastTo<Int32>(KERNEL_ALLOC_MEMORY_TL(sizeof(Int32)));
    countRes.SetClosureDelegate([](void *arg)
    {
        KERNEL_FREE_MEMORY_TL(arg);
    });

    *countRes = 0;

    do
    {
        // 在ListenInfo回调时唤醒
        const Int32 waitErr = co_await lck->Wait();
        if(UNLIKELY(waitErr != Status::Success))
        {
            CLOG_ERROR("wait add listen res fail err:%d, [%s:%hu]", waitErr, addr.c_str(), port);
            finalRes._errCode = waitErr;
            co_return finalRes;
        }

        if(res->_errCode != Status::Success)
        {
            finalRes._errCode = res->_errCode;
        }
        else
        {
            finalRes._sessionIds.push_back(res->_sessionId);
        }

        ++(*countRes);
        
        CLOG_INFO("add listen count:%d, final count:%d [%s:%hu], err:%d", *countRes, sessionCount, addr.c_str(), port, res->_errCode);
        
        if(*countRes >= sessionCount)
        {
            CLOG_INFO("add listen all session count [%s:%hu], session count:%d", addr.c_str(), port, sessionCount);
            break;
        }
    }
    while (true);

    // listenInfo 已销毁
    CLOG_INFO("add listen all success, res:[%s:%hu], family:%d, ErrCode:%d, sessionIds:%s"
        , addr.c_str(), port, family, finalRes._errCode, KERNEL_NS::StringUtil::ToString(finalRes._sessionIds, ',').c_str());
    
    co_return finalRes;
}

CoTask<KERNEL_NS::AsyncConnectResult> ISessionBridge::AsyncConnect(
    const KERNEL_NS::AddrIpConfig remoteAddr, UInt16 remotePort
    , Int32 protocolStackType  // 协议栈类型
    , const AddrIpConfig bindLocalAddr , UInt16 localPort
    , const KERNEL_NS::PacketOptions &packetOptions
    , Int32 retryTimes
    , Int64 periodMs
    , KERNEL_NS::IProtocolStack *stack
    )
{
    KERNEL_NS::AsyncConnectResult finalRes;

    // 1.校验参数
    if(remoteAddr._ip.empty())
    {
        CLOG_ERROR("invalid remote ip:%s", remoteAddr.ToString().c_str());

        finalRes._errCode = Status::SockError_IllegalIp;
        co_return finalRes;
    }

    if(!bindLocalAddr._ip.empty() && !KERNEL_NS::SocketUtil::IsIp(bindLocalAddr._ip))
    {
        CLOG_ERROR("invalid local ip:%s", bindLocalAddr.ToString().c_str());
        finalRes._errCode = Status::SockError_IllegalIp;
        co_return finalRes;
    }

    KERNEL_NS::SessionOption option;
    option._noDelay = true;
    option._sockSendBufferSize = 0;
    option._sockRecvBufferSize = 0;
    option._sessionBufferCapicity = _netConfig->SessionBufferCapacity;

    {
        if(packetOptions.PacketSpeedLimitSwitch)
        {
            option._sessionRecvPacketSpeedLimit =       _netConfig->SessionRecvPacketSpeedLimit;
            option._sessionRecvPacketSpeedTimeUnitMs =  _netConfig->SessionRecvPacketSpeedTimeUnitMs;
        }
        else
        {
            option._sessionRecvPacketSpeedLimit = 0;
            option._sessionRecvPacketSpeedTimeUnitMs = 0;
        }

        // 消息接收限制
        if(packetOptions.PacketRecvBytesLimitSwitch)
        {
            option._sessionRecvPacketContentLimit = _netConfig->SessionRecvPacketContentLimit;
        }
        else
        {
            option._sessionRecvPacketContentLimit = 0;
        }

        // 消息发送限制
        if(packetOptions.PacketSendBytesLimitSwitch)
        {
            option._sessionSendPacketContentLimit = _netConfig->SessionSendPacketContentLimit;
        }
        else
        {
            option._sessionSendPacketContentLimit = 0;
        }
    }
    
    option._sessionRecvPacketStackLimit = _netConfig->SessionRecvPacketStackLimit;

    option._forbidRecv = false;
    option._protocolStackType = protocolStackType;

    auto connectInfo = KERNEL_NS::LibConnectInfo::New_LibConnectInfo();
    connectInfo->_localIp = bindLocalAddr;
    connectInfo->_localPort = localPort;
    connectInfo->_targetIp = remoteAddr;
    connectInfo->_targetPort = remotePort;
    connectInfo->_family = static_cast<UInt16>(remoteAddr.GetAf());
    connectInfo->_protocolType = KERNEL_NS::ProtocolType::TCP;
    connectInfo->_pollerId = 0;
    connectInfo->_retryTimes = retryTimes;
    connectInfo->_periodMs = periodMs;
    if(remoteAddr._totalTimeoutMs > 0)
        // 默认路径保持 0; 显式总预算只在创建连接信息时计算一次, 后续所有候选IP共享同一截止点
        connectInfo->_deadlineMs = LibTime::NowMilliTimestamp() + remoteAddr._totalTimeoutMs;
    connectInfo->_bridge = this;
    KERNEL_NS::SmartPtr<CoLocker, KERNEL_NS::AutoDelMethods::Release> lck = KERNEL_NS::CoLocker::NewThreadLocal_CoLocker();
    connectInfo->_lck = lck.AsSelf();
    KERNEL_NS::SmartPtr<KERNEL_NS::AsyncConnectResult, KERNEL_NS::AutoDelMethods::Release> res = KERNEL_NS::AsyncConnectResult::NewThreadLocal_AsyncConnectResult();
    connectInfo->_asyncResult = res.AsSelf();
    
    connectInfo->_stack = stack;
    connectInfo->_sessionOption = option;

    CLOG_INFO("will async connect:%s", connectInfo->ToString().c_str());
    if(!_tcpPollerMgr->PostConnect(connectInfo))
    {
        CLOG_ERROR("post tcp connect fail connect:%s:%hu", remoteAddr.ToString().c_str(), remotePort);
        finalRes._errCode = Status::Socket_ConnectFail;
        co_return finalRes;
    }

    const Int32 waitErr = co_await lck->Wait();
    if(UNLIKELY(waitErr != Status::Success))
    {
        CLOG_ERROR("wait async connect res fail err:%d, %s:%hu", waitErr, remoteAddr._ip.c_str(), remotePort);
        finalRes._errCode = waitErr;
        co_return finalRes;
    }

    // connectInfo被释放了, 不可用
    if(res->_errCode != Status::Success)
    {
        CLOG_WARN("async connect fail err:%d, remotePort:%hu, retryTimes:%d, periodMs:%lld, stack:%p, protocol:%d"
            , res->_errCode, remotePort, retryTimes, periodMs, stack, protocolStackType);
    }

    finalRes._errCode = res->_errCode;
    finalRes._sessionId = res->_sessionId;

    co_return finalRes;
}

void ISessionBridge::PostCloseSession(UInt64 pollerId, UInt64 serviceId, UInt64 sessionId, Int64 closeMillisecondTimeDelay, bool forbidRead, bool forbidWrite)
{
    _tcpPollerMgr->PostCloseSession(pollerId, serviceId, this, sessionId, closeMillisecondTimeDelay, forbidRead, forbidWrite);
}

Int32 ISessionBridge::_OnInit()
{
    if(UNLIKELY(!_bridgePoller))
    {
        CLOG_ERROR("have no _bridgePoller");
        return Status::Failed;
    }

    if(UNLIKELY(!_netConfig))
    {
        CLOG_ERROR("net config not set");
        return Status::ConfigError;
    }

    if(UNLIKELY(!_tcpPollerMgr))
    {
        CLOG_ERROR("tcp poller mgr not set");
        return Status::ConfigError;
    }

    _eventMgr = _bridgePoller->GetEventManager();

    Subscribe(KERNEL_NS::PollerEventType::SessionCreated, this, &ISessionBridge::_OnSessionCreated);
    Subscribe(KERNEL_NS::PollerEventType::AsynConnectRes, this, &ISessionBridge::_OnAsynConnectRes);
    Subscribe(KERNEL_NS::PollerEventType::AddListenRes, this, &ISessionBridge::_OnAddListenRes);
    Subscribe(KERNEL_NS::PollerEventType::SessionDestroy, this, &ISessionBridge::_OnSessionDestroy);
    Subscribe(KERNEL_NS::PollerEventType::RecvMsg, this, &ISessionBridge::_OnRecvMsg);

    return Status::Success;
}

void ISessionBridge::_OnSessionCreated(PollerEvent *&ev)
{
    auto sessionCreatedEv = ev->CastTo<KERNEL_NS::SessionCreatedEvent>();
    CLOG_DEBUG("session created ev:%s", sessionCreatedEv->ToString().c_str());

    // 预创建
    {
        auto event = KERNEL_NS::LibEvent::NewThreadLocal_LibEvent(EventEnums::SESSION_WILL_CREATED);
        event->SetParam(EventParams::SESSION_ID, sessionCreatedEv->_sessionId);
        event->SetParam(EventParams::SESSION_BRIDGE, this);
        event->SetParam(EventParams::LOCAL_ADDR, &sessionCreatedEv->_localAddr);
        event->SetParam(EventParams::REMOTE_ADDR, &sessionCreatedEv->_targetAddr);
        event->SetParam(EventParams::PROTOCOL_TYPE, sessionCreatedEv->_protocolType);
        event->SetParam(EventParams::PROTOCOL_STACK, sessionCreatedEv->_protocolStackType);
        event->SetParam(EventParams::SESSION_POLLER_ID, sessionCreatedEv->_sessionPollerId);
        event->SetParam(EventParams::SERVICE_ID, sessionCreatedEv->_belongServiceId);
        event->SetParam(EventParams::STUB, sessionCreatedEv->_stub);
        event->SetParam(EventParams::IS_FROM_CONNECT, sessionCreatedEv->_isFromConnect);
        event->SetParam(EventParams::IS_LINKER, sessionCreatedEv->_isLinker);
        event->SetParam(EventParams::TARGET_ADDR_IP_CONFIG, &sessionCreatedEv->_targetConfig);
        event->SetParam(EventParams::TARGET_ADDR_FAILURE_IP_SET, &sessionCreatedEv->_failureIps);
        _eventMgr->FireEvent(event);
    }

    // 创建完成
    auto event = KERNEL_NS::LibEvent::NewThreadLocal_LibEvent(EventEnums::SESSION_CREATED);
    event->SetParam(EventParams::SESSION_ID, sessionCreatedEv->_sessionId);
    event->SetParam(EventParams::SESSION_BRIDGE, this);
    event->SetParam(EventParams::LOCAL_ADDR, &sessionCreatedEv->_localAddr);
    event->SetParam(EventParams::REMOTE_ADDR, &sessionCreatedEv->_targetAddr);
    event->SetParam(EventParams::PROTOCOL_TYPE, sessionCreatedEv->_protocolType);
    event->SetParam(EventParams::SESSION_POLLER_ID, sessionCreatedEv->_sessionPollerId);
    event->SetParam(EventParams::SERVICE_ID, sessionCreatedEv->_belongServiceId);
    event->SetParam(EventParams::STUB, sessionCreatedEv->_stub);
    event->SetParam(EventParams::IS_FROM_CONNECT, sessionCreatedEv->_isFromConnect);
    event->SetParam(EventParams::IS_LINKER, sessionCreatedEv->_isLinker);
    event->SetParam(EventParams::TARGET_ADDR_IP_CONFIG, &sessionCreatedEv->_targetConfig);
    event->SetParam(EventParams::TARGET_ADDR_FAILURE_IP_SET, &sessionCreatedEv->_failureIps);
    _eventMgr->FireEvent(event);
    
    // _sessionIdRefPollerId[created->_sessionId] = created->_sessionPollerId;
}

void ISessionBridge::_OnAsynConnectRes(PollerEvent *&ev)
{
    KERNEL_NS::AsynConnectResEvent *connectRes = ev->CastTo<KERNEL_NS::AsynConnectResEvent>();
    connectRes->_asyncResult->_errCode = connectRes->_errCode;
    connectRes->_asyncResult->_sessionId = connectRes->_sessionId;
    auto lck = connectRes->_lck;

    auto event = KERNEL_NS::LibEvent::NewThreadLocal_LibEvent(EventEnums::ASYN_CONNECT_RES);
    event->SetParam(EventParams::ERROR_CODE, connectRes->_errCode);
    event->SetParam(EventParams::LOCAL_ADDR, &connectRes->_localAddr);
    event->SetParam(EventParams::REMOTE_ADDR, &connectRes->_targetAddr);
    event->SetParam(EventParams::FAMILY, connectRes->_family);
    event->SetParam(EventParams::PROTOCOL_TYPE, connectRes->_protocolType);
    event->SetParam(EventParams::SESSION_POLLER_ID, connectRes->_sessionPollerId);
    event->SetParam(EventParams::SERVICE_ID, connectRes->_fromServiceId);
    event->SetParam(EventParams::STUB, connectRes->_stub);
    event->SetParam(EventParams::SESSION_ID, connectRes->_sessionId);
    event->SetParam(EventParams::TARGET_ADDR_IP_CONFIG, &connectRes->_targetConfig);
    event->SetParam(EventParams::TARGET_ADDR_FAILURE_IP_SET, &connectRes->_failureIps);
    event->SetParam(EventParams::TARGET_PACKET_OPTIONS, &connectRes->_packetOptions);
    _eventMgr->FireEvent(event);

    if(lck)
        lck->Broadcast();

    CLOG_DEBUG("session connected ev:%s", connectRes->ToString().c_str());
}

void ISessionBridge::_OnAddListenRes(PollerEvent *&ev)
{
    KERNEL_NS::AddListenResEvent *addListenEv = ev->CastTo<KERNEL_NS::AddListenResEvent>();

    // 异步返回包设置
    addListenEv->_asyncResult->_sessionId = addListenEv->_sessionId;
    addListenEv->_asyncResult->_errCode = addListenEv->_errCode;
    auto lck = addListenEv->_lck;

    // 抛事件
    auto event = KERNEL_NS::LibEvent::NewThreadLocal_LibEvent(EventEnums::ADD_LISTEN_RES);
    event->SetParam(EventParams::ERROR_CODE, addListenEv->_errCode);
    event->SetParam(EventParams::LOCAL_ADDR, &addListenEv->_localAddr);
    event->SetParam(EventParams::FAMILY, addListenEv->_family);
    event->SetParam(EventParams::SERVICE_ID, addListenEv->_serviceId);
    event->SetParam(EventParams::STUB, addListenEv->_stub);
    event->SetParam(EventParams::PROTOCOL_TYPE, addListenEv->_protocolType);
    event->SetParam(EventParams::SESSION_ID, addListenEv->_sessionId);
    _eventMgr->FireEvent(event);
    
    // 唤醒处理异步回调
    if(lck)
        lck->Broadcast();
    
    CLOG_DEBUG("session add listen res ev:%s", ev->ToString().c_str());
}

void ISessionBridge::_OnSessionDestroy(PollerEvent *&ev)
{
    CLOG_DEBUG("session destroy ev:%s", ev->ToString().c_str());

    KERNEL_NS::SessionDestroyEvent *destroyEv = ev->CastTo<KERNEL_NS::SessionDestroyEvent>();

    // 预创建
    {
        auto event = KERNEL_NS::LibEvent::NewThreadLocal_LibEvent(EventEnums::SESSION_WILL_DESTROY);
        event->SetParam(EventParams::SESSION_ID, destroyEv->_sessionId);
        event->SetParam(EventParams::SESSION_BRIDGE, this);
        event->SetParam(EventParams::SESSION_CLOSE_REASON, destroyEv->_closeReason);
        event->SetParam(EventParams::SERVICE_ID, destroyEv->_serviceId);
        event->SetParam(EventParams::STUB, destroyEv->_stub);

        _eventMgr->FireEvent(event);
    }

    // 销毁完成
    auto event = KERNEL_NS::LibEvent::NewThreadLocal_LibEvent(EventEnums::SESSION_DESTROY);
    event->SetParam(EventParams::SESSION_ID, destroyEv->_sessionId);
    event->SetParam(EventParams::SESSION_CLOSE_REASON, destroyEv->_closeReason);
    event->SetParam(EventParams::SERVICE_ID, destroyEv->_serviceId);
    event->SetParam(EventParams::STUB, destroyEv->_stub);

    _eventMgr->FireEvent(event);
}

void ISessionBridge::_OnRecvMsg(PollerEvent *&msg)
{
    // 正常收包不构造完整消息诊断字符串, 避免每包触发容器遍历和格式化; 异常分支仍保留ToString日志
    auto event = msg->CastTo<KERNEL_NS::RecvMsgEvent>();
    auto packets = event->_packets;
    if(UNLIKELY(!packets))
    {
        CLOG_ERROR("have no any packets msg:%s", msg->ToString().c_str());
        return;
    }

    for(auto node = packets->Begin(); node;)
    {
        auto packet = node->_data;
        node = packets->Erase(node);

        if(UNLIKELY(!packet))
        {
            CLOG_ERROR("packet cant be null session id:%llu, service id:%llu"
                , event->_sessionId, event->_serviceId);
            continue;
        }

        const auto opcode = packet->GetOpcode();
        const auto sessionId = packet->GetSessionId();

        // 来消息了
        auto ev = KERNEL_NS::LibEvent::NewThreadLocal_LibEvent(EventEnums::SESSION_BEFORE_PACKET_HANDLE);
        ev->SetParam(EventParams::SESSION_ID, sessionId);
        ev->SetParam(EventParams::OPCODE, opcode);
        ev->SetParam(EventParams::PACKET, packet);
        _eventMgr->FireEvent(ev);

        _OnPacketHandle(opcode, sessionId, packet);
    }

    KERNEL_NS::LibList<KERNEL_NS::LibPacket *>::Delete_LibList(packets);
    event->_packets = NULL;
}

Int32 ISessionBridge::_OnStart()
{
    return Status::Success;
}

void ISessionBridge::Subscribe(Int32 eventType, KERNEL_NS::IDelegate<void, KERNEL_NS::PollerEvent *&> *deleg)
{
    auto iter = _pollerEventHandler.find(eventType);
    if(iter != _pollerEventHandler.end())
    {
        auto cb = iter->second;
        if (g_Log && g_Log->IsEnable(LogLevel::Warn))
            g_Log->Warn(LOGFMT_OBJ_TAG("repeat eventType:%d callback, old callback owner:%s, callback:%s , and will replace with new one: owner:%s, callback:%s")
        ,eventType, cb->GetOwnerRtti().c_str(), cb->GetCallbackRtti().c_str(), deleg->GetOwnerRtti().c_str(), deleg->GetCallbackRtti().c_str());
        cb->Release();

        iter->second = deleg;
        return;
    }

    _pollerEventHandler.insert(std::make_pair(eventType, deleg));
}



KERNEL_END
