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
 * Date: 2022-04-21 18:08:09
 * Author: Eric Yonng
 * Description: 
*/

#ifndef __CRYSTAL_NET_KERNEL_INCLUDE_KERNEL_COMP_NET_ENGINE_POLLER_IMPL_TCP_IOCP_TCP_POLLER_H__
#define __CRYSTAL_NET_KERNEL_INCLUDE_KERNEL_COMP_NET_ENGINE_POLLER_IMPL_TCP_IOCP_TCP_POLLER_H__


#pragma once

#include <kernel/common/macro.h>

#include "kernel/comp/Poller/Channel.h"

#if CRYSTAL_TARGET_PLATFORM_WINDOWS

#include <kernel/comp/CompObject/CompHostObject.h>
#include <kernel/common/LibObject.h>
#include <kernel/comp/LibList.h>

KERNEL_BEGIN

template <typename Rtn, typename... Args>
class IDelegate;

struct PollerEvent;

class Poller;
class IocpTcpSession;
class TcpPollerMgr;
struct TcpPollerInstConfig;
class LibIocp;
struct LibConnectInfo;
struct LibConnectPendingInfo;
struct BuildSessionInfo;
struct LibListenInfo;
class LibPacket;
class IPollerMgr;
class IServiceProxy;
struct IpControlInfo;
class Variant;
struct IoEvent;
struct AddrIpConfig;
struct NetConfig;
class LibEventLoopThread;
class ISessionBridge;

template<typename KeyType, typename MaskValue>
class LibDirtyHelper;

class IocpTcpPoller : public CompHostObject
{
    POOL_CREATE_OBJ_DEFAULT_P1(CompHostObject, IocpTcpPoller);

public:
    IocpTcpPoller(TcpPollerMgr *pollerMgr, UInt64 pollerId, const NetConfig * cfg);
    ~IocpTcpPoller();
    void Release() override;
    // 有多线程所以这个时候不能直接ready
    void DefaultMaskReady(bool isReady) override {}
    
public:
    void OnRegisterComps() override;
    void Clear() override;
    LibString ToString() const override;
    UInt64 CalcLoadScore() const;
    UInt64 GetPollerId() const;
    UInt64 GetSessionAmount() const;

    // 异步事件投递
public:
    void PostSend(UInt64 sessionId, LibPacket *packet);
    void PostSend(UInt64 sessionId, LibList<LibPacket *> *packets);
    void PostNewSession(BuildSessionInfo *buildSessionInfo);
    bool PostAddlisten(LibListenInfo *listenInfo);
    void PostAddlistenList(std::vector<LibListenInfo *> &listenInfoList);
    bool PostConnect(LibConnectInfo *connectInfo);
    void PostCloseSession(UInt64 fromServiceId,KERNEL_NS::ISessionBridge *sessionBridge, UInt64 sessionId, Int64 closeMillisecondTimeDelay, bool forbidRead, bool forbidWrite);
    void PostIpControl(const std::list<IpControlInfo *> &controlList);
    void PostQuitServiceSessionsEvent(UInt64 serviceId,KERNEL_NS::ISessionBridge *sessionBridge);
    const Poller *GetPoller() const;
    Poller *GetPoller();
    // 仅供 owning TCP Poller 的 Action/Timer 做只读查询
    const IocpTcpSession *GetSession(UInt64 sessionId) const
    {
        auto iter = _sessionIdRefSession.find(sessionId);
        return iter == _sessionIdRefSession.end() ? NULL : iter->second;
    }
    
    IocpTcpSession *GetSession(UInt64 sessionId)
    {
        auto iter = _sessionIdRefSession.find(sessionId);
        return iter == _sessionIdRefSession.end() ? NULL : iter->second;
    }
    

private:
    IocpTcpSession *_GetSession(UInt64 sessionId);
    std::set<IocpTcpSession *> *_GetSessionsByIp(const LibString &ip);
    IocpTcpSession *_CreateSession(BuildSessionInfo *sessionInfo);
    IocpTcpSession *_CreateSession(LibListenInfo *listenInfo);
    void _CloseSession(IocpTcpSession *session, Int32 closeReasonEnum, UInt64 stub);
    bool _CanClose(IocpTcpSession *session) const;
    void _TryCloseSession(IocpTcpSession *session, Int32 closeReasonEnum, UInt64 stub);
    void _ControlCloseSession(IocpTcpSession *session, Int32 closeReason, Int64 closeMillisecondTime, UInt64 stub, bool forbidRead = true, bool forbidWrite = true);

private:
    bool _TryHandleConnecting(IoEvent &io, Int32 ioErrCode);

private:
    // 在组件初始化前
    Int32 _OnHostInit() override;
    // 优先级组件创建完成
    Int32 _OnPriorityLevelCompsCreated() override;
    // 所有组件创建完成
    Int32 _OnCompsCreated() override;
    // 在组件启动之前
    Int32 _OnHostWillStart() override;
    // 组件启动之后
    Int32 _OnHostStart() override;
    // 在组件willclose之前
    void _OnHostBeforeCompsWillClose() override;
    // 在组件willclose之后
    void _OnHostWillClose() override;
    // 在组件Close之后
    void _OnHostClose() override;
    // 清理
    void _Clear();

    // poller组件回调
    bool _OnPollerPrepare(Poller *poller);
    void _OnPollerWillDestroy(Poller *poller);

    // poller事件
    void _OnWrite(PollerEvent *ev);
    void _OnAsynConnect(PollerEvent *ev);
    void _OnNewSession(PollerEvent *ev);
    void _OnMonitor(PollerEvent *ev);
    void _OnCloseSession(PollerEvent *ev);
    void _OnAddListen(PollerEvent *ev);
    void _OnIpRuleControl(PollerEvent *ev);
    void _OnQuitServiceSessionsEvent(PollerEvent *ev);
    void _OnRealDoQuitServiceSessionEvent(PollerEvent *ev);

    void _OnConnectSuc(LibConnectPendingInfo *&connectPendingInfo);
    void _OnConnectFailure(LibConnectInfo *connectInfo, LibConnectPendingInfo *connectPending, Int32 errCode);

    void _OnAccept(IocpTcpSession *session, IoEvent &io);

    // 脏事件
    void _OnDirtySessionAccept(LibDirtyHelper<void *, UInt32> *dirtyHelper, void *&session, Variant *params);
    void _OnDirtySessionWrite(LibDirtyHelper<void *, UInt32> *dirtyHelper, void *&session, Variant *params);
    void _OnDirtySessionRead(LibDirtyHelper<void *, UInt32> *dirtyHelper, void *&session, Variant *params);
    void _OnDirtySessionClose(LibDirtyHelper<void *, UInt32> *dirtyHelper, void *&session, Variant *params);

    bool _OnThreadStart();

private:
    void _DestroyConnect(LibConnectPendingInfo *&connectPendingInfo, bool destroyConnectInfo);
    Int32 _CheckConnect(LibConnectPendingInfo *&connectPendingInfo, bool &giveup);
    LibConnectPendingInfo *_CreateNewConectPendingInfo(LibConnectInfo *connectInfo, const KERNEL_NS::LibString &currentTargetIp, Int32 leftTimes);
    bool _TryGetNewTargetIp(const KERNEL_NS::AddrIpConfig &targetIp, std::set<KERNEL_NS::LibString> &filter, KERNEL_NS::LibString &currentIp);

private:
    friend class MonitorStartup;
    friend class IocpPollerEventLoopStartup;
    
    const UInt64 _pollerId;
    TcpPollerMgr *_tcpPollerMgr;
    IPollerMgr *_pollerMgr;
    IServiceProxy *_serviceProxy;
    std::atomic<Poller *> _poller;

    const NetConfig *_cfg;
    std::map<UInt64, IocpTcpSession *> _sessionIdRefSession;
    std::map<KERNEL_NS::LibString, std::set<IocpTcpSession *>> _ipRefSessions;

    std::atomic<UInt64> _sessionCount;
    std::atomic<UInt64> _sessionPendingCount;
    std::map<UInt64, LibConnectPendingInfo *> _sessionIdRefAsynConnectPendingInfo;  // 连接中未完成

    LibIocp *_iocp;                // iocp 对象
    UInt64 _wakeupSessionId;        // 事件唤醒sessionId
    IDelegate<void> *_quitIocpWorker;   // iocp worker线程退出

    LibEventLoopThread *_monitor;                    // 监听线程
    LibEventLoopThread *_eventLoopThread;            // 事件循环线程
};

ALWAYS_INLINE UInt64 IocpTcpPoller::GetPollerId() const
{
    return _pollerId;
}

ALWAYS_INLINE UInt64 IocpTcpPoller::GetSessionAmount() const
{
    return _sessionCount.load(std::memory_order_acquire);
}

ALWAYS_INLINE const Poller *IocpTcpPoller::GetPoller() const
{
    return _poller.load(std::memory_order_acquire);
}

ALWAYS_INLINE Poller *IocpTcpPoller::GetPoller()
{
    return _poller.load(std::memory_order_acquire);
}

KERNEL_END

#endif

#endif
