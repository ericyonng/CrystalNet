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
 * Description: HTTP客户端跨线程Pending与可选等待引用
*/

#ifndef __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_IMPL_HTTP_PENDING_REQUEST_H__
#define __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_IMPL_HTTP_PENDING_REQUEST_H__

#pragma once

#include <OptionComp/Http/HttpResult.h>
#include <OptionComp/Http/HttpRequest.h>
#include <OptionComp/Http/Impl/HttpUrl.h>
#include <kernel/comp/Lock/Impl/CoLocker.h>
#include <kernel/comp/Lock/Impl/SpinLock.h>
#include <kernel/comp/Timer/LibTimer.h>
#include <atomic>

KERNEL_BEGIN

class HttpClient;

class HttpPendingRequest
{
public:
    HttpPendingRequest();
    ~HttpPendingRequest();

    void AddRef();
    void Release();
    bool Complete(Int32 errCode, const HttpResponse *response = NULL);
    bool IsCompleted() const;

public:
    HttpClient *_owner = NULL;
    HttpRequest *_request = NULL;
    HttpUrl _url;
    TimeSlice _timeout;
    UInt64 _sessionId = 0;
    UInt64 _pollerId = 0;
    Int32 _closeReason = Status::Success;
    LibTimer *_timer = NULL;
    CoLocker *_handshakeLocker = NULL;
    Int32 _handshakeErr = Status::Success;
    bool _requestSent = false;

    HttpResult _result;
    CoLocker *_waitLocker = NULL;
    SpinLock _waitLck;

private:
    std::atomic<Int32> _refs;
    std::atomic_bool _completionClaimed;
    std::atomic_bool _completed;
};

class HttpPendingRef
{
public:
    explicit HttpPendingRef(HttpPendingRequest *pending = NULL);
    ~HttpPendingRef();
    HttpPendingRef(const HttpPendingRef &) = delete;
    HttpPendingRef &operator=(const HttpPendingRef &) = delete;
    HttpPendingRef(HttpPendingRef &&other) noexcept;
    HttpPendingRef &operator=(HttpPendingRef &&other) noexcept;

    HttpPendingRequest *Get() const;

private:
    HttpPendingRequest *_pending;
};

KERNEL_END

#endif
