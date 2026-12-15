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
#include <kernel/common/macro.h>

KERNEL_BEGIN

HttpPendingRequest::HttpPendingRequest()
    :_timeout(TimeSlice::FromSeconds(30))
    ,_completed(false)
{
    _resultLocker = CoLocker::NewThreadLocal_CoLocker();
}

HttpPendingRequest::~HttpPendingRequest()
{
    if(_originWaitLocker)
    {
        _originWaitLocker->Release();
        _originWaitLocker = NULL;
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
}


void HttpPendingRequest::Release()
{
    HttpPendingRequest::DeleteThreadLocal_HttpPendingRequest(this);
}

bool HttpPendingRequest::Complete(Int32 errCode, HttpResponse *response)
{
    if(_completed)
        return false;

    _result._errCode = errCode;
    _result._hasResponse = response != NULL;
    if(response)
        _result._response.TakeFrom(*response);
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
