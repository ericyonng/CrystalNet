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
 * Description: HTTP运行时请求上下文与CoLocker结果等待
*/

#ifndef __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_IMPL_HTTP_PENDING_REQUEST_H__
#define __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_IMPL_HTTP_PENDING_REQUEST_H__

#pragma once

#include <OptionComp/Http/HttpResult.h>
#include <OptionComp/Http/HttpRequest.h>
#include <OptionComp/Http/Impl/HttpUrl.h>
#include <kernel/comp/Lock/Impl/CoLocker.h>
#include <kernel/comp/Timer/LibTimer.h>

KERNEL_BEGIN

class HttpPendingRequest
{
    POOL_CREATE_OBJ_DEFAULT(HttpPendingRequest);
    
public:
    HttpPendingRequest();
    ~HttpPendingRequest();

    void Release();
    // response 非空时接管其内容(移动), 调用方随后可安全 Release 空壳
    bool Complete(Int32 errCode, HttpResponse *response = NULL);
    bool IsCompleted() const;

public:
    using HeaderSnapshot = std::vector<std::pair<LibString, LibString>>;

    SmartPtr<HttpRequest, AutoDelMethods::Release> _request;
    HttpUrl _url;
    LibString _poolKey;
    TimeSlice _timeout;
    // 总超时截止时间(毫秒), 连接/握手/等响应共享同一个预算
    Int64 _deadLineMs = 0;
    UInt64 _sessionId = 0;
    UInt64 _pollerId = 0;
    CoLocker *_resultLocker = NULL;
    CoLocker *_handshakeLocker = NULL;
    CoLocker *_originWaitLocker = NULL;
    bool _originSlotHeld = false;
    bool _originQueued = false;
    // origin 许可必须持有到请求完成且网络 driver 退出, 防止超时后实际建连数突破上限
    bool _driverRunning = false;
    Int32 _handshakeErr = Status::Success;
    bool _requestSent = false;
    // 响应允许复用连接(keep-alive)时, 完成后把会话放回池
    bool _reusable = false;
    // 本次请求复用了池会话(发送失败时上层可换新连接重试一次)
    bool _reusedSession = false;
    // 整个 Request 协程共享一次池失效重试预算; 已用完后不再为重试创建快照
    bool _allowPoolRetry = true;
    // 仅在 owner 线程、真正发送前按需捕获; 未发送失败由 _request 保留原对象, 不依赖快照
    bool _replayCaptured = false;
    LibString _replayBody;
    HeaderSnapshot _replayHeaders;
    // Shutdown 完成 pending 后禁止 Request 再进入重试/重定向循环
    bool _allowFollow = true;
    HttpResult _result;

private:
    bool _completed;
};

KERNEL_END

#endif
