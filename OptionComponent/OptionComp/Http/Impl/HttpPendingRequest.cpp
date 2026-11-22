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
 * Description: HTTP客户端Pending实现
*/

#include <pch.h>
#include <OptionComp/Http/Impl/HttpPendingRequest.h>
#include <kernel/common/macro.h>

KERNEL_BEGIN

HttpPendingRequest::HttpPendingRequest()
    :_timeout(TimeSlice::FromSeconds(30))
    ,_refs(1)
    ,_completionClaimed(false)
    ,_completed(false)
{
}

HttpPendingRequest::~HttpPendingRequest()
{
    if(_request)
        _request->Release();
    _request = NULL;
}

void HttpPendingRequest::AddRef()
{
    _refs.fetch_add(1, std::memory_order_acq_rel);
}

void HttpPendingRequest::Release()
{
    if(_refs.fetch_sub(1, std::memory_order_acq_rel) == 1)
        CRYSTAL_DELETE(this);
}

bool HttpPendingRequest::Complete(Int32 errCode, const HttpResponse *response)
{
    if(_completionClaimed.exchange(true, std::memory_order_acq_rel))
        return false;

    _result._errCode = errCode;
    _result._hasResponse = response != NULL;
    if(response)
        _result._response = *response;
    _completed.store(true, std::memory_order_release);

    _waitLck.Lock();
    auto *locker = _waitLocker;
    if(locker)
        locker->Sinal();
    _waitLck.Unlock();
    return true;
}

bool HttpPendingRequest::IsCompleted() const
{
    return _completed.load(std::memory_order_acquire);
}

HttpPendingRef::HttpPendingRef(HttpPendingRequest *pending)
    :_pending(pending)
{
    if(_pending)
        _pending->AddRef();
}

HttpPendingRef::~HttpPendingRef()
{
    if(_pending)
        _pending->Release();
    _pending = NULL;
}

HttpPendingRef::HttpPendingRef(HttpPendingRef &&other) noexcept
    :_pending(other._pending)
{
    other._pending = NULL;
}

HttpPendingRef &HttpPendingRef::operator=(HttpPendingRef &&other) noexcept
{
    if(this == &other)
        return *this;
    if(_pending)
        _pending->Release();
    _pending = other._pending;
    other._pending = NULL;
    return *this;
}

HttpPendingRequest *HttpPendingRef::Get() const { return _pending; }

KERNEL_END
