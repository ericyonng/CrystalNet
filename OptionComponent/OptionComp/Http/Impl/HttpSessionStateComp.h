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

#ifndef __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_IMPL_HTTP_SESSION_STATE_COMP_H__
#define __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_IMPL_HTTP_SESSION_STATE_COMP_H__

#pragma once

#include <kernel/comp/CompObject/CompObject.h>

KERNEL_BEGIN

struct SessionStateImpl;
class HttpTlsContext;
class LibSession;
class TcpPollerMgr;
class HttpInboundSessionBudget;

class HttpSessionStateComp : public CompObject
{
    POOL_CREATE_OBJ_DEFAULT_P1(CompObject, HttpSessionStateComp);
    
public:
    HttpSessionStateComp(Int32 mode, bool useTls, UInt64 sessionId, UInt64 pollerId, HttpTlsContext *tlsContext, UInt64 maxBodyBytes, HttpInboundSessionBudget *inboundBudget);
    ~HttpSessionStateComp() override;
    
    void Release() override;
    static  HttpSessionStateComp *Create(Int32 mode, bool useTls, UInt64 sessionId, UInt64 pollerId, HttpTlsContext *tlsContext, UInt64 maxBodyBytes, HttpInboundSessionBudget *inboundBudget);

    SessionStateImpl *GetStateImpl();
    const SessionStateImpl *GetStateImpl() const;

    void SetSession(LibSession *session);
    // 读超时需要把超时会话投递关闭到所属 I/O poller
    void SetTcpPollerMgr(TcpPollerMgr *tcpPollerMgr);
    // 读超时(毫秒), 0 表示对应阶段不限制; 必须在 Start 之前设置
    void SetReadTimeout(Int64 headerTimeoutMs, Int64 bodyTimeoutMs);
    // keep-alive 空闲超时(毫秒), 0 表示不限
    void SetIdleTimeout(Int64 idleTimeoutMs);
    
private:
    virtual Int32 _OnInit() override;
    virtual Int32 _OnStart() override;
    virtual void _OnWillClose() override;

    SessionStateImpl *_impl;
    LibSession *_session = NULL;
    TcpPollerMgr *_tcpPollerMgr = NULL;
};

ALWAYS_INLINE SessionStateImpl *HttpSessionStateComp::GetStateImpl()
{
    return _impl;
}

ALWAYS_INLINE const SessionStateImpl *HttpSessionStateComp::GetStateImpl() const
{
    return _impl;
}

ALWAYS_INLINE void HttpSessionStateComp::SetSession(LibSession *session)
{
    _session = session;
}

ALWAYS_INLINE void HttpSessionStateComp::SetTcpPollerMgr(TcpPollerMgr *tcpPollerMgr)
{
    _tcpPollerMgr = tcpPollerMgr;
}

KERNEL_END


#endif