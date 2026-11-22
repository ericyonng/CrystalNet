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
 * Description: HTTP服务器Session上下文与监听Pending
*/

#ifndef __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_IMPL_HTTP_SESSION_CONTEXT_H__
#define __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_IMPL_HTTP_SESSION_CONTEXT_H__

#pragma once

#include <OptionComp/Http/Impl/HttpPendingRequest.h>
#include <deque>

KERNEL_BEGIN

class HttpService;

struct HttpSessionContext
{
    UInt64 _sessionId = 0;
    UInt64 _pollerId = 0;
    bool _handling = false;
    bool _closed = false;
    std::deque<HttpRequest *> _requests;

    ~HttpSessionContext();
};

class HttpPendingListen
{
public:
    HttpPendingListen();
    void AddRef();
    void Release();
    bool Complete(Int32 errCode, const std::vector<UInt64> &sessionIds);
    bool IsCompleted() const;

public:
    HttpService *_owner = NULL;
    HttpUrl _url;
    HttpListenResult _result;
    CoLocker *_waitLocker = NULL;
    SpinLock _waitLck;

private:
    std::atomic<Int32> _refs{1};
    std::atomic_bool _claimed{false};
    std::atomic_bool _completed{false};
};

class HttpListenRef
{
public:
    explicit HttpListenRef(HttpPendingListen *pending = NULL);
    ~HttpListenRef();
    HttpListenRef(const HttpListenRef &) = delete;
    HttpListenRef &operator=(const HttpListenRef &) = delete;
    HttpListenRef(HttpListenRef &&other) noexcept;
    HttpPendingListen *Get() const;

private:
    HttpPendingListen *_pending;
};

KERNEL_END

#endif
