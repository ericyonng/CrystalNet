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
 * Date: 2026-11-06 14:38:00
 * Author: Eric Yonng
 * Description: 
*/

#include <pch.h>
#include <service/common/BaseComps/Event/CommonEventHelper.h>
#include <kernel/comp/Event/event_inc.h>
#include <service/common/BaseComps/Event/Defs/EventEnums.h>

#include "kernel/comp/NetEngine/Poller/Defs/PollerEvent.h"
#include <service/common/EventParams.h>

SERVICE_BEGIN
    
void CommonEventHelper::FireCreateSessionEvent(KERNEL_NS::EventManager *eventMgr, KERNEL_NS::SessionCreatedEvent *sessionCreatedEv)
{
 // 预创建
    {
        auto ev = KERNEL_NS::LibEvent::NewThreadLocal_LibEvent(EventEnums::SESSION_WILL_CREATED);
        ev->SetParam(EventParams::SESSION_ID, sessionCreatedEv->_sessionId);
        ev->SetParam(EventParams::LOCAL_ADDR, &sessionCreatedEv->_localAddr);
        ev->SetParam(EventParams::REMOTE_ADDR, &sessionCreatedEv->_targetAddr);
        ev->SetParam(EventParams::PROTOCOL_TYPE, sessionCreatedEv->_protocolType);
        ev->SetParam(EventParams::PROTOCOL_STACK, sessionCreatedEv->_protocolStackType);
        ev->SetParam(EventParams::SESSION_POLLER_ID, sessionCreatedEv->_sessionPollerId);
        ev->SetParam(EventParams::SERVICE_ID, sessionCreatedEv->_belongServiceId);
        ev->SetParam(EventParams::STUB, sessionCreatedEv->_stub);
        ev->SetParam(EventParams::IS_FROM_CONNECT, sessionCreatedEv->_isFromConnect);
        ev->SetParam(EventParams::IS_LINKER, sessionCreatedEv->_isLinker);
        ev->SetParam(EventParams::TARGET_ADDR_IP_CONFIG, &sessionCreatedEv->_targetConfig);
        ev->SetParam(EventParams::TARGET_ADDR_FAILURE_IP_SET, &sessionCreatedEv->_failureIps);
        eventMgr->FireEvent(ev);
    }

    // 创建完成
    auto ev = KERNEL_NS::LibEvent::NewThreadLocal_LibEvent(EventEnums::SESSION_CREATED);
    ev->SetParam(EventParams::SESSION_ID, sessionCreatedEv->_sessionId);
    ev->SetParam(EventParams::LOCAL_ADDR, &sessionCreatedEv->_localAddr);
    ev->SetParam(EventParams::REMOTE_ADDR, &sessionCreatedEv->_targetAddr);
    ev->SetParam(EventParams::PROTOCOL_TYPE, sessionCreatedEv->_protocolType);
    ev->SetParam(EventParams::SESSION_POLLER_ID, sessionCreatedEv->_sessionPollerId);
    ev->SetParam(EventParams::SERVICE_ID, sessionCreatedEv->_belongServiceId);
    ev->SetParam(EventParams::STUB, sessionCreatedEv->_stub);
    ev->SetParam(EventParams::IS_FROM_CONNECT, sessionCreatedEv->_isFromConnect);
    ev->SetParam(EventParams::IS_LINKER, sessionCreatedEv->_isLinker);
    ev->SetParam(EventParams::TARGET_ADDR_IP_CONFIG, &sessionCreatedEv->_targetConfig);
    ev->SetParam(EventParams::TARGET_ADDR_FAILURE_IP_SET, &sessionCreatedEv->_failureIps);
    eventMgr->FireEvent(ev);
}

void CommonEventHelper::FireAsynConnectRes(KERNEL_NS::EventManager *eventMgr, KERNEL_NS::AsynConnectResEvent *connectRes)
{
    auto ev = KERNEL_NS::LibEvent::NewThreadLocal_LibEvent(EventEnums::ASYN_CONNECT_RES);
    ev->SetParam(EventParams::ERROR_CODE, connectRes->_errCode);
    ev->SetParam(EventParams::LOCAL_ADDR, &connectRes->_localAddr);
    ev->SetParam(EventParams::REMOTE_ADDR, &connectRes->_targetAddr);
    ev->SetParam(EventParams::FAMILY, connectRes->_family);
    ev->SetParam(EventParams::PROTOCOL_TYPE, connectRes->_protocolType);
    ev->SetParam(EventParams::SESSION_POLLER_ID, connectRes->_sessionPollerId);
    ev->SetParam(EventParams::SERVICE_ID, connectRes->_fromServiceId);
    ev->SetParam(EventParams::STUB, connectRes->_stub);
    ev->SetParam(EventParams::SESSION_ID, connectRes->_sessionId);
    ev->SetParam(EventParams::TARGET_ADDR_IP_CONFIG, &connectRes->_targetConfig);
    ev->SetParam(EventParams::TARGET_ADDR_FAILURE_IP_SET, &connectRes->_failureIps);
    ev->SetParam(EventParams::TARGET_PACKET_OPTIONS, &connectRes->_packetOptions);
    eventMgr->FireEvent(ev);
}

void CommonEventHelper::FireAddListenRes(KERNEL_NS::EventManager *eventMgr, KERNEL_NS::AddListenResEvent *addListenEv)
{
    // 抛事件
    auto ev = KERNEL_NS::LibEvent::NewThreadLocal_LibEvent(EventEnums::ADD_LISTEN_RES);
    ev->SetParam(EventParams::ERROR_CODE, addListenEv->_errCode);
    ev->SetParam(EventParams::LOCAL_ADDR, &addListenEv->_localAddr);
    ev->SetParam(EventParams::FAMILY, addListenEv->_family);
    ev->SetParam(EventParams::SERVICE_ID, addListenEv->_serviceId);
    ev->SetParam(EventParams::STUB, addListenEv->_stub);
    ev->SetParam(EventParams::PROTOCOL_TYPE, addListenEv->_protocolType);
    ev->SetParam(EventParams::SESSION_ID, addListenEv->_sessionId);
    eventMgr->FireEvent(ev);
}

void CommonEventHelper::FireSessionDestroy(KERNEL_NS::EventManager *eventMgr, KERNEL_NS::SessionDestroyEvent *destroyEv)
{
    // 预创建
    {
        auto ev = KERNEL_NS::LibEvent::NewThreadLocal_LibEvent(EventEnums::SESSION_WILL_DESTROY);
        ev->SetParam(EventParams::SESSION_ID, destroyEv->_sessionId);
        ev->SetParam(EventParams::SESSION_CLOSE_REASON, destroyEv->_closeReason);
        ev->SetParam(EventParams::SERVICE_ID, destroyEv->_serviceId);
        ev->SetParam(EventParams::STUB, destroyEv->_stub);

        eventMgr->FireEvent(ev);
    }

    // 销毁完成
    auto ev = KERNEL_NS::LibEvent::NewThreadLocal_LibEvent(EventEnums::SESSION_DESTROY);
    ev->SetParam(EventParams::SESSION_ID, destroyEv->_sessionId);
    ev->SetParam(EventParams::SESSION_CLOSE_REASON, destroyEv->_closeReason);
    ev->SetParam(EventParams::SERVICE_ID, destroyEv->_serviceId);
    ev->SetParam(EventParams::STUB, destroyEv->_stub);

    eventMgr->FireEvent(ev);
}



SERVICE_END