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
 * Date: 2026-09-29 12:03:00
 * Author: Eric Yonng
 * Description: 
*/

#include "pch.h"
#include <service/common//UnifiedSessionBridge.h>

#include "kernel/comp/memory/ObjPoolWrap.h"
#include <service/common/UnifiedService.h>

#include "kernel/comp/NetEngine/Poller/Defs/PollerEvent.h"
#include <service/common/EventParams.h>
#include <service/common/BaseComps/Event/Event.h>

#include "BaseComps/Event/CommonEventHelper.h"
#include "kernel/comp/PerformanceRecord.h"
#include "kernel/comp/Event/LibEvent.h"
#include "kernel/comp/Log/log.h"
#include "kernel/comp/NetEngine/LibPacket.h"
#include "protocols/Opcodes.h"

SERVICE_BEGIN
    UnifiedSessionBridge::UnifiedSessionBridge()
 :ISessionBridge( KERNEL_NS::RttiUtil::GetTypeId<UnifiedSessionBridge>())
,_service(NULL)
{
 
}

UnifiedSessionBridge::~UnifiedSessionBridge()
{
 
}

void UnifiedSessionBridge::Release()
{
    UnifiedSessionBridge::DeleteByAdapter_UnifiedSessionBridge(UnifiedSessionBridgeFactory::_buildType.V, this);
}

KERNEL_NS::IProtocolStack* UnifiedSessionBridge::GetProtocolStack(KERNEL_NS::LibSession* session)
{
    return _service->GetProtocolStack(session);
}

void UnifiedSessionBridge::_OnPacketHandle(Int32 opcode, UInt64 sessionId, KERNEL_NS::LibPacket *&packet)
{
    auto handler = _service->GetMsgHandler(opcode);
    if(UNLIKELY(!handler))
    {
        CLOG_WARN("a packet with unknown opcode handler packet:%s", packet->ToString().c_str());
        packet->ReleaseUsingPool();
        return;
    }

#ifdef ENABLE_PERFORMANCE_RECORD
    const auto packetId = packet->GetPacketId();
    auto &&outputLogFunc = [sessionId, packetId, opcode](UInt64 costMs){
        const auto opcodeInfo = Opcodes::GetOpcodeInfo(opcode);
        CLOG_WARN_GLOBAL(UnifiedSessionBridge, "sessionId:%llu, packetid:%lld, opcode:%d,[%s], costMs:%llu ms. ",  sessionId, packetId, opcode, opcodeInfo ? opcodeInfo->_opcodeName.c_str() : "Unknown Opcode.", costMs);
    };
                
    PERFORMANCE_RECORD_DEF(pr, outputLogFunc, 10);
#endif

    handler->Invoke(packet);
    if(LIKELY(packet))
        packet->ReleaseUsingPool();

    // 消费消息数量统计
    _service->AddConsumePackets(1);
}

void UnifiedSessionBridge::_OnQuitingServiceEv(KERNEL_NS::PollerEvent*& msg)
{
    _service->OnQuitingServiceEv(msg);
}

Int32 UnifiedSessionBridge::_OnInit()
{
    _service = GetOwner()->CastTo<UnifiedService>();
    
    SetPoller(_service->GetPoller());
    _eventMgr = _service->GetEventManager();
    
    auto st = ISessionBridge::_OnInit();
    if (st != Status::Success)
    {
        CLOG_ERROR("session bridge init fail st:%d", st);
        return st;
    }
    
    // 订阅退出服务事件
    Subscribe(KERNEL_NS::PollerEventType::QuitServiceEvent, this, &UnifiedSessionBridge::_OnQuitingServiceEv);
    
    return Status::Success;
}
    

KERNEL_NS::CompFactory *UnifiedSessionBridgeFactory::FactoryCreate()
{
  return kernel::ObjPoolWrap<UnifiedSessionBridgeFactory>::NewByAdapter(_buildType.V);
}

void UnifiedSessionBridgeFactory::Release()
{
    KERNEL_NS::ObjPoolWrap<UnifiedSessionBridgeFactory>::DeleteByAdapter(_buildType.V, this);
}

KERNEL_NS::CompObject *UnifiedSessionBridgeFactory::Create() const
{
    auto comp = UnifiedSessionBridge::NewByAdapter_UnifiedSessionBridge(_buildType.V);
    comp->SetInterfaceTypeId(KERNEL_NS::RttiUtil::GetTypeId<KERNEL_NS::ISessionBridge>());
    
    return comp;
}

SERVICE_END
