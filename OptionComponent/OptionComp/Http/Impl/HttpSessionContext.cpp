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
 * Description: HTTP服务端Session上下文与监听运行时状态实现
*/

#include <pch.h>
#include <OptionComp/Http/Impl/HttpSessionContext.h>
#include <kernel/common/macro.h>
#include <kernel/comp/Timer/LibTimer.h>

KERNEL_BEGIN

HttpSessionContext::HttpSessionContext()
{
}

HttpSessionContext::~HttpSessionContext()
{
    if(_handlerTimer)
    {
        _handlerTimer->Cancel();
        LibTimer::DeleteThreadLocal_LibTimer(_handlerTimer);
        _handlerTimer = NULL;
    }

    for(auto *request : _requests)
        request->Release();
    _requests.clear();
}

void HttpSessionContext::Release()
{
    HttpSessionContext::DeleteThreadLocal_HttpSessionContext(this);
}


HttpPendingListen::HttpPendingListen()
{
    _resultLocker = CoLocker::NewThreadLocal_CoLocker();
}

HttpPendingListen::~HttpPendingListen()
{
    CRYSTAL_RELEASE_SAFE(_resultLocker);
}

void HttpPendingListen::Release()
{
    HttpPendingListen::DeleteThreadLocal_HttpPendingListen(this);
}

bool HttpPendingListen::Complete(Int32 errCode, const std::vector<UInt64> &sessionIds)
{
    if(_completed)
        return false;

    _result._errCode = errCode;
    _result._sessionIds = sessionIds;
    _completed = true;
    if(_resultLocker)
        _resultLocker->Sinal();
    return true;
}

bool HttpPendingListen::IsCompleted() const
{
    return _completed;
}

KERNEL_END
