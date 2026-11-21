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
 * Date: 2022-09-19 02:24:42
 * Author: Eric Yonng
 * Description: 
*/

#include <pch.h>
#include <service/common/common.h>

#include <service/common/BaseComps/StubHandle/Impl/StubHandleMgr.h>
#include <service/common/BaseComps/StubHandle/Impl/StubHandleMgrFactory.h>

SERVICE_BEGIN


StubHandleMgr::StubHandleMgr()
:SERVICE_NS::IStubHandleMgr(KERNEL_NS::RttiUtil::GetTypeId<StubHandleMgr>())
,_maxStub(0)
,_addListenResEvStub(INVALID_LISTENER_STUB)
,_asynConnectResEvStub(INVALID_LISTENER_STUB)
{

}

StubHandleMgr::~StubHandleMgr()
{
    _Clear();
}

void StubHandleMgr::Release()
{
    StubHandleMgr::DeleteByAdapter_StubHandleMgr(StubHandleMgrFactory::_buildType.V, this);
}

KERNEL_NS::LibString StubHandleMgr::ToString() const
{
    return IStubHandleMgr::ToString();
}

UInt64 StubHandleMgr::NewStub()
{
    return ++_maxStub;
}

bool StubHandleMgr::HasStub(UInt64 stub) const 
{
    auto iter = _stubRefCallback.find(stub);
    return iter != _stubRefCallback.end();
}

Int32 StubHandleMgr::NewHandle(UInt64 stub, KERNEL_NS::IDelegate<void, UInt64, Int32, const KERNEL_NS::Variant *, bool &> *delg)
{
    if(_stubRefCallback.find(stub) != _stubRefCallback.end())
    {
        g_Log->Error(LOGFMT_OBJ_TAG("repeat stub:%llu"), stub);
        return Status::Repeat;
    }

    _stubRefCallback.insert(std::make_pair(stub, delg));

    // g_Log->Info(LOGFMT_OBJ_TAG("new stub with callback stub:%llu"), stub);
    return Status::Success;
}

Int32 StubHandleMgr::NewHandle(KERNEL_NS::IDelegate<void, UInt64, Int32, const KERNEL_NS::Variant *, bool &> *delg, UInt64 &stub)
{
    auto newStub = NewStub();
    auto st = NewHandle(newStub, delg);
    if(st != Status::Success)
    {
        g_Log->Error(LOGFMT_OBJ_TAG("repeate stub:%llu"), newStub);
        return st;
    }

    stub = newStub;
    return Status::Success;
}

void StubHandleMgr::InvokeHandle(UInt64 stub, Int32 errCode, const KERNEL_NS::Variant *params)
{
    auto iter = _stubRefCallback.find(stub);
    if(iter == _stubRefCallback.end())
    {
        g_Log->Warn(LOGFMT_OBJ_TAG("stub:%llu, callback not found errCode:%d"), stub, errCode);
        return;
    }

    bool doRemove = true;
    if(LIKELY(iter->second))
    {
        iter->second->Invoke(stub, errCode, params, doRemove);

        if(LIKELY(doRemove))
           iter->second->Release();
    }

    if(LIKELY(doRemove))
        _stubRefCallback.erase(iter);
}

Int32 StubHandleMgr::_OnGlobalSysInit() 
{
    _RegisterEvents();
    return Status::Success;
}

void StubHandleMgr::_OnGlobalSysClose()
{
    _Clear();
}

void StubHandleMgr::_Clear()
{
    _UnRegisterEvents();

    KERNEL_NS::ContainerUtil::DelContainer(_stubRefCallback, [](KERNEL_NS::IDelegate<void, UInt64, Int32, const KERNEL_NS::Variant *, bool &> *ptr){
        if(LIKELY(ptr))
        {
            ptr->Release();
        }
    });
}

void StubHandleMgr::_RegisterEvents()
{
    if(_addListenResEvStub)
        return;

    // TODO:监听有stub的相关事件
    auto eventMgr = GetEventMgr();
    _addListenResEvStub = eventMgr->AddListener(EventEnums::ADD_LISTEN_RES, this, &StubHandleMgr::_OnAddListenResEvent);
    _asynConnectResEvStub = eventMgr->AddListener(EventEnums::ASYN_CONNECT_RES, this, &StubHandleMgr::_OnAsynConnectResEvent);
}

void StubHandleMgr::_UnRegisterEvents()
{
    if(_addListenResEvStub == INVALID_LISTENER_STUB)
        return;

    auto eventMgr = GetEventMgr();
    eventMgr->RemoveListenerX(_addListenResEvStub);
    eventMgr->RemoveListenerX(_asynConnectResEvStub);
}

void StubHandleMgr::_OnAddListenResEvent(KERNEL_NS::LibEvent *ev)
{
    auto errCode = ev->GetParam(EventParams::ERROR_CODE).AsInt32();
    auto localAddr = ev->GetParam(EventParams::LOCAL_ADDR).AsPtr<KERNEL_NS::BriefSockAddr>();
    auto family = ev->GetParam(EventParams::FAMILY).AsUInt16();
    auto serviceId = ev->GetParam(EventParams::SERVICE_ID).AsUInt64();
    auto stub = ev->GetParam(EventParams::STUB).AsUInt64();
    auto protocolType = ev->GetParam(EventParams::PROTOCOL_TYPE).AsInt32();
    auto sessionId = ev->GetParam(EventParams::SESSION_ID).AsUInt64();

    auto var = KERNEL_NS::Variant::NewThreadLocal_Variant();
    var->BecomeDict();
    
    (*var)[EventParams::ERROR_CODE] = errCode;
    (*var)[EventParams::LOCAL_ADDR] = localAddr;
    (*var)[EventParams::FAMILY] = family;
    (*var)[EventParams::SERVICE_ID] = serviceId;
    (*var)[EventParams::STUB] = stub;
    (*var)[EventParams::PROTOCOL_TYPE] = protocolType;
    (*var)[EventParams::SESSION_ID] = sessionId;
    
    InvokeHandle(stub, errCode, var);
    KERNEL_NS::Variant::DeleteThreadLocal_Variant(var);
}

void StubHandleMgr::_OnAsynConnectResEvent(KERNEL_NS::LibEvent *ev)
{
    auto var = KERNEL_NS::Variant::NewThreadLocal_Variant();
    var->BecomeDict();
    (*var)[EventParams::ERROR_CODE] = ev->GetParam(EventParams::ERROR_CODE).AsInt32();
    (*var)[EventParams::LOCAL_ADDR] = ev->GetParam(EventParams::LOCAL_ADDR).AsPtr<KERNEL_NS::BriefAddrInfo>();
    (*var)[EventParams::REMOTE_ADDR] = ev->GetParam(EventParams::REMOTE_ADDR).AsPtr<KERNEL_NS::BriefAddrInfo>();
    (*var)[EventParams::FAMILY] = ev->GetParam(EventParams::FAMILY).AsUInt16();
    (*var)[EventParams::PROTOCOL_TYPE] = ev->GetParam(EventParams::PROTOCOL_TYPE).AsInt32();
    (*var)[EventParams::SESSION_POLLER_ID] = ev->GetParam(EventParams::SESSION_POLLER_ID).AsUInt64();
    (*var)[EventParams::SERVICE_ID] = ev->GetParam(EventParams::SERVICE_ID).AsUInt64();
    (*var)[EventParams::STUB] = ev->GetParam(EventParams::STUB).AsUInt64();
    (*var)[EventParams::SESSION_ID] = ev->GetParam(EventParams::SESSION_ID).AsUInt64();
    (*var)[EventParams::TARGET_ADDR_IP_CONFIG] = ev->GetParam(EventParams::TARGET_ADDR_IP_CONFIG).AsPtr<KERNEL_NS::AddrIpConfig>();
    (*var)[EventParams::TARGET_ADDR_FAILURE_IP_SET] = ev->GetParam(EventParams::TARGET_ADDR_FAILURE_IP_SET).AsPtr<std::set<KERNEL_NS::LibString>>();
    (*var)[EventParams::TARGET_PACKET_OPTIONS] = ev->GetParam(EventParams::TARGET_PACKET_OPTIONS).AsPtr<KERNEL_NS::PacketOptions>();

    InvokeHandle(ev->GetParam(EventParams::STUB).AsUInt64()
                , ev->GetParam(EventParams::ERROR_CODE).AsInt32()
                , var);
                
    KERNEL_NS::Variant::DeleteThreadLocal_Variant(var);
}

SERVICE_END