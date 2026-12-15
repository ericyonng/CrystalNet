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
 * FITNESS FOR A PARTICULAR PURPOSE OR NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 *
 * Date: 2026-11-22
 * Author: Eric Yonng
 * Description: HTTP Session桥接器
*/

#ifndef __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_IMPL_HTTP_SESSION_BRIDGE_H__
#define __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_IMPL_HTTP_SESSION_BRIDGE_H__

#pragma once

#include <OptionComp/Http/Impl/HttpProtocolStack.h>
#include <kernel/comp/NetEngine/Poller/impl/Session/ISessionBridge.h>
#include <kernel/comp/NetEngine/Poller/Defs/PollerEvent.h>
#include <unordered_map>
#include <unordered_set>

KERNEL_BEGIN

struct HttpSessionInfo
{
    POOL_CREATE_OBJ_DEFAULT(HttpSessionInfo);

    void Release()
    {
        HttpSessionInfo::DeleteThreadLocal_HttpSessionInfo(this);
    }
    
    UInt64 _sessionId = 0;
    UInt64 _pollerId = 0;
    Int32 _protocolStackType = HttpProtocolStackType::HTTP;
    bool _isFromConnect = false;
    bool _isLinker = false;
};

class HttpSessionBridge : public ISessionBridge
{
    POOL_CREATE_OBJ_DEFAULT_P1(ISessionBridge, HttpSessionBridge);
    
public:
    using SessionCreatedHandler = IDelegate<void, SessionCreatedEvent *>;
    using SessionDestroyHandler = IDelegate<void, UInt64, Int32>;
    using RequestHandler = IDelegate<void, UInt64, HttpRequest *>;
    using ExpectContinueHandler = IDelegate<void, UInt64, UInt64>;
    using ResponseHandler = IDelegate<void, UInt64, HttpResponse *>;
    using TlsResultHandler = IDelegate<void, UInt64, Int32>;
    using StackCloseHandler = IDelegate<void, UInt64, Int32>;

    HttpSessionBridge();
    explicit HttpSessionBridge(Int32 mode);
    ~HttpSessionBridge() override;
    void Release() override;

    void SetMode(Int32 mode);
    IProtocolStack *GetProtocolStack(LibSession *session) override;
    void SetTlsContext(HttpTlsContext *tlsContext);
    void SetMaxBodyBytes(UInt64 maxBodyBytes);
    void SetJsonPreParse(bool enabled, UInt64 maxJsonBytes);
    // 服务端读超时(毫秒), 0 表示对应阶段不限制
    void SetReadTimeout(Int64 headerTimeoutMs, Int64 bodyTimeoutMs);
    // keep-alive 空闲超时(毫秒), 0 表示不限; 只影响之后建立的会话
    void SetIdleTimeout(Int64 idleTimeoutMs);
    // 请求处理期间暂停读/空闲计时; 响应投递后恢复 keep-alive 空闲计时
    void PauseSessionReadTimeout(UInt64 sessionId);
    void ResumeSessionIdleTimeout(UInt64 sessionId);
    const HttpSessionInfo *GetSessionInfo(UInt64 sessionId) const;
    HttpSessionInfo *GetSessionInfo(UInt64 sessionId);
    // 当前 bridge 里登记的会话数量(含监听会话), 供宿主判断是否可以安全释放
    UInt64 GetLiveSessionCount() const;
    // 正在跑的请求驱动协程数量(owner 线程独占), 释放 bridge 前需要等它归零
    void AddDriver() { ++_inFlightDrivers; }
    void RemoveDriver() { if(_inFlightDrivers > 0) --_inFlightDrivers; }
    Int32 GetInFlightDriverCount() const { return _inFlightDrivers; }
    Int32 GetPendingCloseTaskCount() const;
    Int32 GetPendingIoTaskCount() const;
    bool SendHttpMsg(UInt64 sessionId, HttpMessage *message);
    bool SendContinue(UInt64 sessionId);
    bool StartTlsClient(UInt64 sessionId, const LibString &host);
    void CloseSession(UInt64 sessionId, Int64 delayMs = 0);
    void ForceCloseSession(UInt64 sessionId);
    void CloseSessionGracefully(UInt64 sessionId, Int64 checkIntervalMs = 5000, Int64 maxWaitMs = 120000);
    void CloseAllSessions(bool graceful, Int64 checkIntervalMs = 5000, Int64 maxWaitMs = 120000);
#ifdef ENABLE_TEST_SERVICE
    static Int32 GetForceCloseCountForTest();
#endif
    void CloseProtocolStack();
    void ClearHandlers();

    void SetSessionCreatedHandler(SessionCreatedHandler *handler);
    void SetSessionDestroyHandler(SessionDestroyHandler *handler);
    void SetRequestHandler(RequestHandler *handler);
    void SetExpectContinueHandler(ExpectContinueHandler *handler);
    void SetResponseHandler(ResponseHandler *handler);
    void SetTlsResultHandler(TlsResultHandler *handler);
    void SetStackCloseHandler(StackCloseHandler *handler);

protected:
    Int32 _OnInit() override;
    virtual void _OnWillClose() override;
    void _Clear();

    void _OnSessionCreatedEv(LibEvent *ev);
    void _OnSessionDestroyEv(LibEvent *ev);
    void _OnPacketHandle(Int32 opcode, UInt64 sessionId, LibPacket *&packet) override;

private:
    void _OnStackPacket(LibPacket *packet);
    void _OnStackTlsResult(UInt64 sessionId, Int32 errCode);
    void _OnStackClosed(UInt64 sessionId, Int32 errCode);
    bool _PostToIo(UInt64 pollerId, IDelegate<void> *action);
    // 以 HttpLayerData 原样发送一段字节(流式 chunk 用)
    void _SendRawPacket(UInt64 pollerId, UInt64 sessionId, const Byte8 *data, UInt64 len);

private:
    Int32 _mode;
    HttpTlsContext *_tlsContext;
    UInt64 _maxBodyBytes;
    bool _jsonPreParse = true;
    UInt64 _jsonPreParseMaxBytes = 256 * 1024;
    HttpProtocolStack *_protocolStack;
    std::unordered_map<UInt64, HttpSessionInfo *> _sessions;
    std::unordered_set<UInt64> _closingSessions;
    // 在跑的请求驱动协程数量(owner 线程独占)
    Int32 _inFlightDrivers = 0;
    // 尚未执行完的优雅关闭 action/timer(owner 与 I/O poller 共同读写)
    std::atomic<Int32> _pendingCloseTasks{0};
    std::atomic<Int32> _pendingOwnerCallbacks{0};
    // 读超时(毫秒), 0 表示对应阶段不限制
    Int64 _readHeaderTimeoutMs = static_cast<Int64>(HttpDefaultLimit::READ_HEADER_TIMEOUT_MS);
    Int64 _readBodyTimeoutMs = static_cast<Int64>(HttpDefaultLimit::READ_BODY_TIMEOUT_MS);
    Int64 _idleTimeoutMs = static_cast<Int64>(HttpDefaultLimit::IDLE_TIMEOUT_MS);
    // owner poller 上的会话事件监听; 释放 bridge 前必须摘除, 否则事件会打到已释放对象
    UInt64 _sessionCreatedListenerStub = 0;
    UInt64 _sessionWillDestroyListenerStub = 0;

    SessionCreatedHandler *_sessionCreatedHandler;
    SessionDestroyHandler *_sessionDestroyHandler;
    RequestHandler *_requestHandler;
    ExpectContinueHandler *_expectContinueHandler = NULL;
    ResponseHandler *_responseHandler;
    std::atomic<TlsResultHandler *> _tlsResultHandler;
    std::atomic<StackCloseHandler *> _stackCloseHandler;
};

ALWAYS_INLINE void HttpSessionBridge::SetMode(Int32 mode)
{
    _mode = mode;
}


KERNEL_END

#endif
