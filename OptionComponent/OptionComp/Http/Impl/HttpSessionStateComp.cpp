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
#include <kernel/comp/NetEngine/Poller/impl/Tcp/TcpPollerMgr.h>
#include <kernel/comp/NetEngine/LibPacket.h>
#include <kernel/comp/NetEngine/LibSocket.h>
#include <kernel/comp/Utils/SocketUtil.h>
#include <kernel/comp/Timer/LibTimer.h>

#include "OptionComp/Http/Impl/HttpProtocolStack.h"

KERNEL_BEGIN
    class HttpMessage;

HttpSessionStateComp::HttpSessionStateComp(Int32 mode, bool useTls, UInt64 sessionId, UInt64 pollerId, HttpTlsContext *tlsContext, UInt64 maxBodyBytes, HttpInboundSessionBudget *inboundBudget)
 :CompObject(KERNEL_NS::RttiUtil::GetTypeId<HttpSessionStateComp>())
,_impl(SessionStateImpl::Create(mode, useTls, sessionId, pollerId, tlsContext, maxBodyBytes, inboundBudget))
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

HttpSessionStateComp *HttpSessionStateComp::Create(Int32 mode, bool useTls, UInt64 sessionId, UInt64 pollerId, HttpTlsContext *tlsContext, UInt64 maxBodyBytes, HttpInboundSessionBudget *inboundBudget)
{
    return HttpSessionStateComp::NewThreadLocal_HttpSessionStateComp(mode, useTls, sessionId, pollerId, tlsContext, maxBodyBytes, inboundBudget);
}

void HttpSessionStateComp::SetSessionLifetime(Int64 lifetimeMs)
{
    if(UNLIKELY(!_impl))
        return;

    _impl->_sessionLifetimeMs = lifetimeMs <= 0 ? 0 : lifetimeMs;
}

Int32 HttpSessionStateComp::_OnInit()
{
    if (!_impl->IsValid())
    {
        CLOG_ERROR("_impl is not valid session id:%llu", _impl->_sessionId);
        return Status::ParamError;
    }
    
    return Status::Success;
}

Int32 HttpSessionStateComp::_OnStart()
{
    // Session 总生命周期从 Start 起算; 只在此处 Schedule 一次, 后续任何网络/业务事件都不得重排
    if(UNLIKELY(!_impl) || (_impl->_mode != HttpStackMode::Server) || !_tcpPollerMgr || !_session || _impl->_lifetimeTimer)
        return Status::Success;
    if(_impl->_sessionLifetimeMs <= 0)
        return Status::Success;

    auto *timer = LibTimer::NewThreadLocal_LibTimer();
    if(UNLIKELY(!timer))
    {
        CLOG_WARN("create session lifetime timer fail session id:%llu", _impl->_sessionId);
        return Status::Success;
    }

    auto *state = _impl;
    auto *tcpPollerMgr = _tcpPollerMgr;
    auto *bridge = _session->GetBridge();
    timer->SetTimeOutHandler([state, tcpPollerMgr, bridge](LibTimer *timer)
    {
        CLOG_WARN_GLOBAL(HttpSessionStateComp, "http session lifetime expired, close session:%llu, poller:%llu", state->_sessionId, state->_pollerId);

        // 生命周期结束是终止状态: 直接禁止当前 Session 读写并关闭, 不影响其他 Session
        if(LIKELY(tcpPollerMgr))
            tcpPollerMgr->PostCloseSession(state->_pollerId, 0, bridge, state->_sessionId, 0, true, true);

        // 末尾销毁定时器: 之后不再使用捕获对象
        state->_lifetimeTimer = NULL;
        LibTimer::DeleteThreadLocal_LibTimer(timer);
    });

    state->_lifetimeTimer = timer;
    timer->Schedule(TimeSlice::FromMilliSeconds(state->_sessionLifetimeMs));
    return Status::Success;
}

void HttpSessionStateComp::_OnWillClose()
{
    if(UNLIKELY(!_impl))
    {
        CLOG_WARN("have no SessionStateImpl");
        return;
    }

    // 1. CloseAfterFlush的输出流已由Poller确认排空, 此刻才允许半关闭写方向, 避免提前截断同流响应
    if(_impl->_shutdownWriteAfterFlush)
    {
        _impl->_shutdownWriteAfterFlush = false;
        auto *sock = _session ? _session->GetSock() : NULL;
        if(sock && SocketUtil::IsValidSock(sock->GetSock()))
        {
            const Int32 shutdownErr = SocketUtil::ShutdownWrite(sock->GetSock());
            if(shutdownErr != Status::Success)
                CLOG_NET_WARN("shutdown write after flush failed session:%llu err:%d", _impl->_sessionId, shutdownErr);
        }
    }

    // 2. 关闭流程里清理尚未到期的一次性生命周期定时器
    if(_impl->_lifetimeTimer)
    {
        _impl->_lifetimeTimer->Cancel();
        LibTimer::DeleteThreadLocal_LibTimer(_impl->_lifetimeTimer);
        _impl->_lifetimeTimer = NULL;
    }

    // 3. 按关闭原因决定能否完成EOF定界报文, 只有完整报文才交付给业务handler
    auto stack = _session->GetProtocolStack();
    if(UNLIKELY(!stack))
    {
        CLOG_WARN("have no protocol stack session:%s", _session->ToString().c_str());
        return;
    }

    auto &closeReasonInfo = _session->GetCloseInfo();
    const auto closeReason = static_cast<Int32>(closeReasonInfo.GetReason());
    const bool cleanRemoteClose = closeReason == (1 << CloseSessionInfo::REMOTE_DISONNECT);
    const bool canCompleteEof = cleanRemoteClose && (_impl->_lastProtocolError == Status::Success)
        && (!_impl->_useTls || (_impl->_handshaked && _impl->_peerCloseNotifyReceived));
    // CloseSessionInfo 是位图而不是 Status; 干净的远端关闭没有未完成报文时按正常关闭处理
    Int32 err = (_impl->_lastProtocolError != Status::Success) ? _impl->_lastProtocolError
        : (cleanRemoteClose ? Status::Success : Status::Http_SessionClosed);
    auto sessionId = _session->GetId();
    auto httpStack = kernel::KernelCastTo<HttpProtocolStack>(stack);
    auto packetHandler = httpStack->GetPacketHandler();
    if(LIKELY(packetHandler) && canCompleteEof)
    {
        HttpMessage *message = NULL;
        err = _impl->_parser->FinishEof(message);
        if(message)
        {
            _impl->AdoptCompletedMessageBudget(message);
            bool bodyAllowed = !_impl->_parser->IsHeadResponse();
            if(bodyAllowed)
            {
                if(auto *response = dynamic_cast<HttpResponse *>(message))
                {
                    const Int32 status = response->GetStatusCode();
                    bodyAllowed = !(((status >= 100) && (status < 200)) || (status == HttpStatusCode::NoContent)
                        || (status == HttpStatusCode::NotModified));
                }
            }
            err = httpStack->PostProcessMessage(message, bodyAllowed);
            if(err == Status::Success)
            {
                auto *packet = LibPacket::New_LibPacket();
                packet->SetSessionId(sessionId);
                packet->SetOpcode(HttpOpcode::Message);
                packet->SetCoder(message);
                packetHandler->Invoke(packet);
            }
            else
            {
                message->Release();
            }
        }
    }

    // 4. 归还入站预算并通知bridge关闭结果, socket及Session仍由Poller按原生命周期释放
    _impl->ReleasePendingInbound();

    auto closeHandler = httpStack->GetCloseHandler();
    if(LIKELY(closeHandler))
    {
        closeHandler->Invoke(sessionId, err);
    }
}

KERNEL_END