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

KERNEL_BEGIN


// TODO:移除
struct HttpSessionContext
{
    POOL_CREATE_OBJ_DEFAULT(HttpSessionContext);
    
    explicit HttpSessionContext(HttpRuntime *runtime);
    ~HttpSessionContext();

    HttpRuntime *_runtime = NULL;
    UInt64 _sessionId = 0;
    UInt64 _pollerId = 0;
    bool _handling = false;
    bool _closed = false;
    std::deque<HttpRequest *> _requests;
};

class HttpPendingListen
{
    POOL_CREATE_OBJ_DEFAULT(HttpPendingListen);
    
public:
    explicit HttpPendingListen(HttpRuntime *runtime);
    ~HttpPendingListen();
    void AddRef();
    void Release();
    bool Complete(Int32 errCode, const std::vector<UInt64> &sessionIds);
    bool IsCompleted() const;

public:
    HttpRuntime *_runtime = NULL;
    HttpUrl _url;
    CoLocker *_resultLocker = NULL;
    HttpListenResult _result;

private:
    Int32 _refs = 1;
    bool _completed = false;
};

KERNEL_END

#endif
