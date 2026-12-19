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
 * Author: Eric Yonng
 * Description: HTTP服务端Session上下文与监听运行时状态
*/

#ifndef __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_IMPL_HTTP_SESSION_CONTEXT_H__
#define __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_IMPL_HTTP_SESSION_CONTEXT_H__

#pragma once

#include <OptionComp/Http/Impl/HttpPendingRequest.h>
#include <deque>
#include <set>

KERNEL_BEGIN

class LibTimer;

struct HttpSessionContext
{
    POOL_CREATE_OBJ_DEFAULT(HttpSessionContext);
    
    explicit HttpSessionContext();
    ~HttpSessionContext();
    void Release();

    UInt64 _sessionId = 0;
    // 协程处理中
    bool _handling = false;
    bool _closed = false;
    // 队列超限后仅允许当前 handler 的最终响应有序发出再关闭, 后续排队请求一律拒绝
    bool _drainResponseBeforeClose = false;
    // 当前请求已被 handler 超时处理(结果丢弃, 会话已关闭)
    bool _timedOut = false;
    // handler 执行超时定时器(owner poller)
    LibTimer *_handlerTimer = NULL;
    UInt64 _nextFinalResponseSequence = 0;
    std::set<UInt64> _pendingContinues;
    std::deque<HttpRequest *> _requests;
};

class HttpPendingListen
{
    POOL_CREATE_OBJ_DEFAULT(HttpPendingListen);
    
public:
    explicit HttpPendingListen();
    ~HttpPendingListen();
    void Release();
    bool Complete(Int32 errCode, const std::vector<UInt64> &sessionIds);
    bool IsCompleted() const;

public:
    HttpUrl _url;
    CoLocker *_resultLocker = NULL;
    HttpListenResult _result;

private:
    bool _completed = false;
};

KERNEL_END

#endif
