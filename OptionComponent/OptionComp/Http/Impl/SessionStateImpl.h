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
 * Description: HTTP 会话状态
*/

#ifndef __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_IMPL_SESSION_STATE_IMPL_H__
#define __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_IMPL_SESSION_STATE_IMPL_H__

#pragma once

#include <kernel/comp/memory/ObjPoolMacro.h>
#include <kernel/comp/LibString.h>
#include <openssl/ssl.h>
#include <deque>
#include <kernel/common/status.h>

KERNEL_BEGIN

class HttpTlsContext;
class HttpParser;
class LibTimer;
class HttpInboundSessionBudget;
class HttpMessage;
class LibSession;

struct SessionStateImpl
{
    POOL_CREATE_OBJ_DEFAULT(SessionStateImpl);
     
    SessionStateImpl(Int32 mode, bool useTls, UInt64 sessionId, UInt64 pollerId, HttpTlsContext *tlsContext, UInt64 maxBodyBytes, HttpInboundSessionBudget *inboundBudget);
    ~SessionStateImpl();

    static SessionStateImpl *Create(Int32 mode, bool useTls, UInt64 sessionId, UInt64 pollerId, HttpTlsContext *tlsContext, UInt64 maxBodyBytes, HttpInboundSessionBudget *inboundBudget);
    void Release();

    bool ReserveInbound(UInt64 bytes);
    void RollbackInbound(UInt64 bytes);
    void ReleasePendingInbound();
    void AdoptCompletedMessageBudget(HttpMessage *message);
    bool IsValid() const;

    const bool _useTls;
    const Int32 _mode;
    const UInt64 _sessionId;
    const UInt64 _pollerId;
    HttpTlsContext *_tlsContext;
    HttpParser *_parser;
    HttpInboundSessionBudget *_inboundBudget = NULL;
    UInt64 _pendingInboundBytes = 0;
    SSL *_ssl;
    BIO *_rbio;
    BIO *_wbio;
    // SSL_write WANT_READ 时保留固定重试片段; 后续明文进入独立片段, 不改变重试长度
    std::deque<LibString> _pendingTlsPlain;
    UInt64 _tlsPlainOffset = 0;
    UInt64 _tlsRetryBytes = 0;
    bool _tlsWriteNeedRead = false;
    bool _tlsShutdownCalled = false;
    bool _tlsCloseNotifyPending = false;
    bool _tlsCloseAfterFlushPending = false;
    bool _closeNotifySent = false;
    // 明文CloseAfterFlush已进入输出流; 仅在Poller确认发送排空后的_OnWillClose中执行一次写方向半关闭
    bool _shutdownWriteAfterFlush = false;
    LibSession *_session = NULL;
    bool _closeAfterFlushQueued = false;
    bool _errorResponseQueued = false;
    // 生命周期定时器仅在 Session Start 时 Schedule 一次; 网络事件与业务 handler 不得 Cancel 后重排
    LibTimer *_lifetimeTimer;
    Int64 _sessionLifetimeMs;
    bool _handshakeStarted;
    bool _handshaked;
    bool _handshakeNotified;
    // 对端已发送 TLS close_notify; 只有干净 TLS 关闭才允许 EOF 定界响应按成功完成
    bool _peerCloseNotifyReceived = false;
    // 解析/握手阶段最后一个明确 HTTP/TLS 错误, 关闭时优先于底层 CloseSessionInfo
    Int32 _lastProtocolError = Status::Success;
    // 客户端请求已序列化但尚未收到最终响应; 仅所属 I/O 线程读写, 防止同一 Session 并发发送
    bool _clientRequestInFlight = false;
    // 客户端是否已完成过最终响应; 仅所属 I/O 线程读写, 用于区分全新 TLS 会话与空闲 Keep-Alive 会话
    bool _clientResponseCompleted = false;
    // 客户端发现额外响应或空闲期数据后永久禁止复用; 仅所属 I/O 线程读写, 只能由关闭结束生命周期
    bool _clientReuseForbidden = false;
};


KERNEL_END

#endif
