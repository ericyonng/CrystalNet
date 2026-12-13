/*!
* MIT License
 *
 * Copyright (c) 2020 ericyonng<120453674@qq.com>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 *
 * Date: 2026-12-03
 * Author: Eric Yonng
 * Description: HTTP HTTP 会话状态
*/

#include <pch.h>
#include <OptionComp/Http/Impl/HttpSessionStateComp.h>
#include <OptionComp/Http/Impl/SessionStateImpl.h>

#include "OptionComp/Http/Impl/HttpParser.h"
#include "OptionComp/Http/HttpDefs.h"
#include <kernel/comp/NetEngine/Poller/impl/Session/LibSession.h>
#include <kernel/comp/NetEngine/LibPacket.h>

#include "OptionComp/Http/Impl/HttpProtocolStack.h"

KERNEL_BEGIN
    class HttpMessage;

HttpSessionStateComp::HttpSessionStateComp(Int32 mode, bool useTls, UInt64 sessionId, UInt64 pollerId, HttpTlsContext *tlsContext, UInt64 maxBodyBytes)
 :CompObject(KERNEL_NS::RttiUtil::GetTypeId<HttpSessionStateComp>())
,_impl(SessionStateImpl::Create(mode, useTls, sessionId, pollerId, tlsContext, maxBodyBytes))
{
 
}

HttpSessionStateComp::~HttpSessionStateComp()
{
  CRYSTAL_RELEASE_SAFE(_impl);
}

void HttpSessionStateComp::Release()
{
    HttpSessionStateComp::DeleteThreadLocal_HttpSessionStateComp(this);
}

HttpSessionStateComp *HttpSessionStateComp::Create(Int32 mode, bool useTls, UInt64 sessionId, UInt64 pollerId, HttpTlsContext *tlsContext, UInt64 maxBodyBytes)
{
    return HttpSessionStateComp::NewThreadLocal_HttpSessionStateComp(mode, useTls, sessionId, pollerId, tlsContext, maxBodyBytes);
}

Int32 HttpSessionStateComp::_OnInit()
{
    if (_impl->IsValid())
    {
        CLOG_ERROR("_impl is not valid session id:%llu", _impl->_sessionId);
        return Status::ParamError;
    }
    
    return Status::Success;
}

void HttpSessionStateComp::_OnWillClose()
{
    if(UNLIKELY(!_impl))
    {
        CLOG_WARN("have no SessionStateImpl");
        return;
    }

    auto stack = _session->GetProtocolStack();
    if(UNLIKELY(!stack))
    {
        CLOG_WARN("have no protocol stack session:%s", _session->ToString().c_str());
        return;
    }

    auto &closeReasonInfo = _session->GetCloseInfo();
    const auto closeReason = static_cast<Int32>(closeReasonInfo.GetReason());
    Int32 err = closeReason;
    auto sessionId = _session->GetId();
    auto httpStack = kernel::KernelCastTo<HttpProtocolStack>(stack);
    auto packetHandler = httpStack->GetPacketHandler();
    if(LIKELY(packetHandler))
    {
        HttpMessage *message = NULL;
        err = _impl->_parser->FinishEof(message);
        if(message)
        {
            auto *packet = LibPacket::New_LibPacket();
            packet->SetSessionId(sessionId);
            packet->SetOpcode(HttpOpcode::Message);
            packet->SetCoder(message);
            packetHandler->Invoke(packet);
        }

        if((err == Status::Success) && (closeReason != Status::Success))
            err = closeReason;
    }

    // 关闭
    auto closeHandler = httpStack->GetCloseHandler();
    if(LIKELY(closeHandler))
    {
        closeHandler->Invoke(sessionId, err);
    }
}

KERNEL_END