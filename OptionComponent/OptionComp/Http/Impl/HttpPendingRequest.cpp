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
 * Description: HTTP运行时请求上下文与CoLocker结果等待实现
*/

#include <pch.h>
#include <OptionComp/Http/Impl/HttpPendingRequest.h>
#include <OptionComp/Http/Impl/HttpRuntime.h>
#include <kernel/common/macro.h>

KERNEL_BEGIN

HttpPendingRequest::HttpPendingRequest(HttpRuntime *runtime)
    :_runtime(runtime)
    ,_timeout(TimeSlice::FromSeconds(30))
    ,_refs(1)
    ,_completed(false)
{
    _resultLocker = CoLocker::NewThreadLocal_CoLocker();
    if(_runtime)
        _runtime->Retain();
}

HttpPendingRequest::~HttpPendingRequest()
{
    if(_request)
        _request->Release();
    _request = NULL;
    if(_timer)
    {
        _timer->Cancel();
        LibTimer::DeleteThreadLocal_LibTimer(_timer);
        _timer = NULL;
    }
    if(_handshakeLocker)
    {
        _handshakeLocker->Release();
        _handshakeLocker = NULL;
    }
    if(_resultLocker)
    {
        _resultLocker->Release();
        _resultLocker = NULL;
    }
    if(_runtime)
    {
        _runtime->Release();
        _runtime = NULL;
    }
}

void HttpPendingRequest::AddRef()
{
    ++_refs;
}

void HttpPendingRequest::Release()
{
    if(--_refs == 0)
        CRYSTAL_DELETE(this);
}

bool HttpPendingRequest::Complete(Int32 errCode, const HttpResponse *response)
{
    if(_completed)
        return false;

    _result._errCode = errCode;
    _result._hasResponse = response != NULL;
    if(response)
        _result._response = *response;
    _completed = true;
    if(_resultLocker)
        _resultLocker->Sinal();
    return true;
}

bool HttpPendingRequest::IsCompleted() const
{
    return _completed;
}

KERNEL_END
