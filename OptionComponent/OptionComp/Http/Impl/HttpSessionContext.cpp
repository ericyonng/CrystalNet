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
 * Description: HTTP服务器Session上下文与监听Pending实现
*/

#include <pch.h>
#include <OptionComp/Http/Impl/HttpSessionContext.h>
#include <kernel/common/macro.h>

KERNEL_BEGIN

HttpSessionContext::~HttpSessionContext()
{
    for(auto *request : _requests)
        request->Release();
    _requests.clear();
}

HttpPendingListen::HttpPendingListen() = default;

void HttpPendingListen::AddRef() { _refs.fetch_add(1, std::memory_order_acq_rel); }

void HttpPendingListen::Release()
{
    if(_refs.fetch_sub(1, std::memory_order_acq_rel) == 1)
        CRYSTAL_DELETE(this);
}

bool HttpPendingListen::Complete(Int32 errCode, const std::vector<UInt64> &sessionIds)
{
    if(_claimed.exchange(true, std::memory_order_acq_rel))
        return false;
    _result._errCode = errCode;
    _result._sessionIds = sessionIds;
    _completed.store(true, std::memory_order_release);
    _waitLck.Lock();
    auto *locker = _waitLocker;
    if(locker)
        locker->Sinal();
    _waitLck.Unlock();
    return true;
}

bool HttpPendingListen::IsCompleted() const { return _completed.load(std::memory_order_acquire); }

HttpListenRef::HttpListenRef(HttpPendingListen *pending)
    :_pending(pending)
{
    if(_pending)
        _pending->AddRef();
}

HttpListenRef::~HttpListenRef()
{
    if(_pending)
        _pending->Release();
    _pending = NULL;
}

HttpListenRef::HttpListenRef(HttpListenRef &&other) noexcept
    :_pending(other._pending)
{
    other._pending = NULL;
}

HttpPendingListen *HttpListenRef::Get() const { return _pending; }

KERNEL_END
