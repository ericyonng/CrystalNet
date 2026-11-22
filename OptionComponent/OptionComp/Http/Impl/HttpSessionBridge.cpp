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
 * Date: 2026-11-22
 * Author: CrystalNet
 * Description: HTTP Session桥接器实现
*/

#include <pch.h>
#include <OptionComp/Http/Impl/HttpSessionBridge.h>
#include <OptionComp/Http/Impl/HttpRuntime.h>
#include <kernel/comp/NetEngine/Poller/impl/Tcp/TcpPollerMgr.h>
#include <kernel/comp/NetEngine/Poller/impl/Tcp/IocpTcpPoller.h>
#include <kernel/comp/NetEngine/Poller/impl/Tcp/EpollTcpPoller.h>
#include <kernel/comp/Poller/Poller.h>
#include <kernel/comp/Log/log.h>
#include <kernel/comp/Utils/RttiUtil.h>

KERNEL_BEGIN

HttpSessionBridge::HttpSessionBridge(Int32 mode)
    :ISessionBridge(KERNEL_NS::RttiUtil::GetTypeId<HttpSessionBridge>())
    ,_mode(mode)
    ,_tlsContext(NULL)
    ,_maxBodyBytes(HttpDefaultLimit::MAX_BODY_BYTES)
    ,_sessionCreatedHandler(NULL)
    ,_sessionDestroyHandler(NULL)
    ,_requestHandler(NULL)
    ,_responseHandler(NULL)
    ,_tlsResultHandler(NULL)
    ,_stackCloseHandler(NULL)
{
}

HttpSessionBridge::~HttpSessionBridge()
{
    CloseAllStacks();
    ClearHandlers();
}

void HttpSessionBridge::Release()
{
    CRYSTAL_DELETE(this);
}

IProtocolStack *HttpSessionBridge::GetProtocolStack(LibSession *session)
{
    if(!session || session->IsLinker())
        return NULL;
    const bool useTls = session->GetProtocolStackType() == HttpProtocolStackType::HTTPS;
    if(useTls && !_tlsContext)
    {
        CLOG_ERROR("https session has no tls context, session:%llu", session->GetId());
        return NULL;
    }

    auto *stack = new HttpProtocolStack(_mode, useTls, session->GetId(), session->GetPollerId(), _tlsContext, _maxBodyBytes);
    auto rawSend = [this](UInt64 pollerId, UInt64 sessionId, LibPacket *packet)
    {
        if(_tcpPollerMgr)
            _tcpPollerMgr->PostSend(pollerId, sessionId, packet);
        else
            packet->Release();
    };
    stack->SetRawSendHandler(KERNEL_CREATE_CLOSURE_DELEGATE(rawSend, void, UInt64, UInt64, LibPacket *));

    auto tlsResult = [this](UInt64 sessionId, Int32 errCode)
    {
        _OnStackTlsResult(sessionId, errCode);
    };
    stack->SetTlsHandshakeHandler(KERNEL_CREATE_CLOSURE_DELEGATE(tlsResult, void, UInt64, Int32));

    auto packetHandler = [this](LibPacket *packet)
    {
        _OnStackPacket(packet);
    };
    stack->SetPacketHandler(KERNEL_CREATE_CLOSURE_DELEGATE(packetHandler, void, LibPacket *));

    auto closeHandler = [this](UInt64 sessionId, Int32 errCode)
    {
        _OnStackClosed(sessionId, errCode);
    };
    stack->SetCloseHandler(KERNEL_CREATE_CLOSURE_DELEGATE(closeHandler, void, UInt64, Int32));

    _stackLck.Lock();
    _stacks[session->GetId()] = stack;
    _stackLck.Unlock();
    return stack;
}

void HttpSessionBridge::SetTlsContext(HttpTlsContext *tlsContext) { _tlsContext = tlsContext; }
void HttpSessionBridge::SetMaxBodyBytes(UInt64 maxBodyBytes) { _maxBodyBytes = maxBodyBytes; }

bool HttpSessionBridge::GetSessionInfo(UInt64 sessionId, HttpSessionInfo &out) const
{
    auto iter = _sessions.find(sessionId);
    if(iter == _sessions.end())
        return false;
    out = iter->second;
    return true;
}

bool HttpSessionBridge::SendMessage(UInt64 sessionId, HttpMessage *message)
{
    if(!message)
        return false;
    HttpSessionInfo info;
    if(!GetSessionInfo(sessionId, info))
    {
        message->Release();
        return false;
    }
    auto *packet = LibPacket::New_LibPacket();
    packet->SetSessionId(sessionId);
    packet->SetOpcode(HttpOpcode::Message);
    packet->SetCoder(message);
    _tcpPollerMgr->PostSend(info._pollerId, sessionId, packet);
    return true;
}

bool HttpSessionBridge::StartTlsClient(UInt64 sessionId, const LibString &host)
{
    _stackLck.Lock();
    auto iter = _stacks.find(sessionId);
    auto *stack = iter == _stacks.end() ? NULL : iter->second;
    _stackLck.Unlock();
    if(!stack)
        return false;

    HttpSessionInfo info;
    if(!GetSessionInfo(sessionId, info))
        return false;
    auto action = [stack, host]() mutable
    {
        stack->StartTlsClient(host);
    };
    return _PostToIo(info._pollerId, KERNEL_CREATE_CLOSURE_DELEGATE(action, void));
}

void HttpSessionBridge::CloseSession(UInt64 sessionId, Int64 delayMs)
{
    HttpSessionInfo info;
    if(!GetSessionInfo(sessionId, info))
        return;
    _tcpPollerMgr->PostCloseSession(info._pollerId, 0, this, sessionId, delayMs, true, false);
}

void HttpSessionBridge::CloseAllStacks()
{
    std::unordered_map<UInt64, HttpProtocolStack *> stacks;
    _stackLck.Lock();
    stacks.swap(_stacks);
    _stackLck.Unlock();
    for(auto &iter : stacks)
        iter.second->Release();
}

void HttpSessionBridge::ClearHandlers()
{
    CRYSTAL_RELEASE_SAFE(_sessionCreatedHandler);
    CRYSTAL_RELEASE_SAFE(_sessionDestroyHandler);
    CRYSTAL_RELEASE_SAFE(_requestHandler);
    CRYSTAL_RELEASE_SAFE(_responseHandler);
    CRYSTAL_RELEASE_SAFE(_tlsResultHandler);
    CRYSTAL_RELEASE_SAFE(_stackCloseHandler);
}

void HttpSessionBridge::SetSessionCreatedHandler(SessionCreatedHandler *handler)
{
    CRYSTAL_RELEASE_SAFE(_sessionCreatedHandler);
    _sessionCreatedHandler = handler;
}

void HttpSessionBridge::SetSessionDestroyHandler(SessionDestroyHandler *handler)
{
    CRYSTAL_RELEASE_SAFE(_sessionDestroyHandler);
    _sessionDestroyHandler = handler;
}

void HttpSessionBridge::SetRequestHandler(RequestHandler *handler)
{
    CRYSTAL_RELEASE_SAFE(_requestHandler);
    _requestHandler = handler;
}

void HttpSessionBridge::SetResponseHandler(ResponseHandler *handler)
{
    CRYSTAL_RELEASE_SAFE(_responseHandler);
    _responseHandler = handler;
}

void HttpSessionBridge::SetTlsResultHandler(TlsResultHandler *handler)
{
    CRYSTAL_RELEASE_SAFE(_tlsResultHandler);
    _tlsResultHandler = handler;
}

void HttpSessionBridge::SetStackCloseHandler(StackCloseHandler *handler)
{
    CRYSTAL_RELEASE_SAFE(_stackCloseHandler);
    _stackCloseHandler = handler;
}

void HttpSessionBridge::_OnSessionCreated(PollerEvent *&ev)
{
    ISessionBridge::_OnSessionCreated(ev);
    auto *created = ev->CastTo<SessionCreatedEvent>();
    HttpSessionInfo info;
    info._sessionId = created->_sessionId;
    info._pollerId = created->_sessionPollerId;
    info._protocolStackType = created->_protocolStackType;
    info._isFromConnect = created->_isFromConnect;
    info._isLinker = created->_isLinker;
    _sessions[info._sessionId] = info;
    if(_sessionCreatedHandler)
        _sessionCreatedHandler->Invoke(created);
}

void HttpSessionBridge::_OnSessionDestroy(PollerEvent *&ev)
{
    ISessionBridge::_OnSessionDestroy(ev);
    auto *destroyed = ev->CastTo<SessionDestroyEvent>();
    HttpSessionInfo info;
    GetSessionInfo(destroyed->_sessionId, info);
    _sessions.erase(destroyed->_sessionId);
    if(_sessionDestroyHandler)
        _sessionDestroyHandler->Invoke(destroyed->_sessionId, destroyed->_closeReason);
    _DestroyStack(destroyed->_sessionId, info._pollerId, destroyed->_closeReason);
}

void HttpSessionBridge::_OnPacketHandle(Int32 opcode, UInt64 sessionId, LibPacket *&packet)
{
    if(!packet)
        return;
    if(opcode != HttpOpcode::Message)
    {
        packet->Release();
        packet = NULL;
        return;
    }

    auto *message = packet->PopCoder();
    packet->Release();
    packet = NULL;
    if(_mode == HttpStackMode::Client)
    {
        auto *response = dynamic_cast<HttpResponse *>(message);
        if(response && (response->GetStatusCode() >= 100) && (response->GetStatusCode() < 200))
        {
            response->Release();
            return;
        }
        if(response && _responseHandler)
        {
            _responseHandler->Invoke(sessionId, response);
            return;
        }
    }
    else
    {
        auto *request = dynamic_cast<HttpRequest *>(message);
        if(request && _requestHandler)
        {
            _requestHandler->Invoke(sessionId, request);
            return;
        }
    }
    if(message)
        message->Release();
}

void HttpSessionBridge::_OnStackPacket(LibPacket *packet)
{
    auto *event = RecvMsgEvent::New_RecvMsgEvent();
    event->_sessionId = packet->GetSessionId();
    event->_packets = LibList<LibPacket *>::New_LibList();
    event->_packets->PushBack(packet);
    PostMsg(event, 1);
}

void HttpSessionBridge::_OnStackTlsResult(UInt64 sessionId, Int32 errCode)
{
    auto action = [this, sessionId, errCode]()
    {
        if(_tlsResultHandler)
            _tlsResultHandler->Invoke(sessionId, errCode);
    };
    auto *actionEvent = ActionPollerEvent::New_ActionPollerEvent();
    actionEvent->_action = KERNEL_CREATE_CLOSURE_DELEGATE(action, void);
    if(!_bridgePoller->Push(actionEvent))
        CLOG_WARN("drop tls result because bridge poller is closing, session:%llu", sessionId);
}

void HttpSessionBridge::_OnStackClosed(UInt64 sessionId, Int32 errCode)
{
    auto action = [this, sessionId, errCode]()
    {
        if(_stackCloseHandler)
            _stackCloseHandler->Invoke(sessionId, errCode);
    };
    auto *actionEvent = ActionPollerEvent::New_ActionPollerEvent();
    actionEvent->_action = KERNEL_CREATE_CLOSURE_DELEGATE(action, void);
    if(!_bridgePoller->Push(actionEvent))
        CLOG_WARN("drop stack close because bridge poller is closing, session:%llu", sessionId);
}

void HttpSessionBridge::_DestroyStack(UInt64 sessionId, UInt64 pollerId, Int32 closeReason)
{
    auto *stack = _PopStack(sessionId);
    if(!stack)
        return;
    auto action = [stack, closeReason]() mutable
    {
        stack->FinishEof(closeReason);
        stack->Release();
    };
    if(!_PostToIo(pollerId, KERNEL_CREATE_CLOSURE_DELEGATE(action, void)))
        stack->Release();
}

HttpProtocolStack *HttpSessionBridge::_PopStack(UInt64 sessionId)
{
    _stackLck.Lock();
    auto iter = _stacks.find(sessionId);
    auto *stack = iter == _stacks.end() ? NULL : iter->second;
    if(iter != _stacks.end())
        _stacks.erase(iter);
    _stackLck.Unlock();
    return stack;
}

bool HttpSessionBridge::_PostToIo(UInt64 pollerId, IDelegate<void> *action)
{
    if(!_tcpPollerMgr || !action)
    {
        if(action)
            action->Release();
        return false;
    }
    auto *tcpPoller = _tcpPollerMgr->GetPoller(pollerId);
    auto *poller = tcpPoller ? tcpPoller->GetPoller() : NULL;
    if(!poller)
    {
        action->Release();
        return false;
    }
    auto *event = ActionPollerEvent::New_ActionPollerEvent();
    event->_action = action;
    return poller->Push(event);
}

KERNEL_END
