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

void HttpSessionStateComp::SetReadTimeout(Int64 headerTimeoutMs, Int64 bodyTimeoutMs)
{
    if(UNLIKELY(!_impl))
        return;

    _impl->_readHeaderTimeoutMs = headerTimeoutMs;
    _impl->_readBodyTimeoutMs = bodyTimeoutMs;
}

void HttpSessionStateComp::SetIdleTimeout(Int64 idleTimeoutMs)
{
    if(UNLIKELY(!_impl))
        return;

    _impl->_idleTimeoutMs = idleTimeoutMs;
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
    // 只有服务端需要防 slowloris: 一个请求收全前超时就关会话;
    // 收全后停止计时, 所以不会打断慢 handler(空闲 keep-alive 也不计时)
    // 客户端的响应等待由 Request 的 TimeWait 负责, 这里不重复计时
    if(UNLIKELY(!_impl) || (_impl->_mode != HttpStackMode::Server) || !_tcpPollerMgr || !_session || _impl->_readTimer)
        return Status::Success;

    // header=0 表示 header 阶段不限制; body 超时时器等进入 body 阶段后再启动
    if((_impl->_readHeaderTimeoutMs <= 0) && (_impl->_readBodyTimeoutMs <= 0) && (_impl->_idleTimeoutMs <= 0))
        return Status::Success;

    auto *timer = LibTimer::NewThreadLocal_LibTimer();
    if(UNLIKELY(!timer))
    {
        CLOG_WARN("create read timeout timer fail session id:%llu", _impl->_sessionId);
        return Status::Success;
    }

    auto *state = _impl;
    auto *tcpPollerMgr = _tcpPollerMgr;
    auto *bridge = _session->GetBridge();
    timer->SetTimeOutHandler([state, tcpPollerMgr, bridge](LibTimer *timer)
    {
        CLOG_WARN_GLOBAL(HttpSessionStateComp, "http session read timeout, will close session:%llu, poller:%llu", state->_sessionId, state->_pollerId);

        if(LIKELY(tcpPollerMgr))
            tcpPollerMgr->PostCloseSession(state->_pollerId, 0, bridge, state->_sessionId, 0, true, false);

        // 末尾销毁定时器: 之后不再使用捕获对象
        state->_readTimer = NULL;
        LibTimer::DeleteThreadLocal_LibTimer(timer);
    });

    state->_readTimer = timer;
    if(_impl->_readHeaderTimeoutMs > 0)
        timer->Schedule(TimeSlice::FromMilliSeconds(_impl->_readHeaderTimeoutMs));
    return Status::Success;
}

void HttpSessionStateComp::_OnWillClose()
{
    if(UNLIKELY(!_impl))
    {
        CLOG_WARN("have no SessionStateImpl");
        return;
    }

    // 关闭流程里不再需要读超时
    if(_impl->_readTimer)
    {
        _impl->_readTimer->Cancel();
        LibTimer::DeleteThreadLocal_LibTimer(_impl->_readTimer);
        _impl->_readTimer = NULL;
    }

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
    Int32 err = (_impl->_lastProtocolError != Status::Success) ? _impl->_lastProtocolError
        : ((closeReason != 0) ? closeReason : Status::Http_SessionClosed);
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

        if((err == Status::Success) && (closeReason != Status::Success))
            err = closeReason;
    }

    _impl->ReleasePendingInbound();

    // 关闭
    auto closeHandler = httpStack->GetCloseHandler();
    if(LIKELY(closeHandler))
    {
        closeHandler->Invoke(sessionId, err);
    }
}

KERNEL_END