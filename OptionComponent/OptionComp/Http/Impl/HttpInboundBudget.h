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
 * Date: 2026-12-15
 * Author: Eric Yonng
 * Description: HTTP读入原始字节的跨线程会话与服务端预算账本
*/

#ifndef __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_IMPL_HTTP_INBOUND_BUDGET_H__
#define __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_IMPL_HTTP_INBOUND_BUDGET_H__

#pragma once

#include <OptionComp/Http/HttpDefs.h>
#include <kernel/comp/memory/ObjPoolMacro.h>
#include <atomic>

KERNEL_BEGIN

class HttpInboundSessionBudget;

/*
 * HTTP Server 全局读入预算。
 *
 * 统计所有 Session 已读入、但对应请求尚未释放的原始 HTTP 明文字节，避免半包、
 * 流水线和压缩请求在完整报文检查之前无限占用内存。多个 I/O Poller 会并发预留/
 * 归还额度，因此 _serverBytes 使用原子 CAS，不使用全局锁。HttpInboundSessionBudget
 * 通过引用计数延长本账本的生命周期，保证 owner 线程释放请求时账本仍然有效。
 */
class HttpInboundBudget
{
    POOL_CREATE_OBJ_DEFAULT(HttpInboundBudget);

    friend class HttpInboundSessionBudget;

public:
    static HttpInboundBudget *Create()
    {
        return NewThreadLocal_HttpInboundBudget();
    }

    void Retain()
    {
        _refs.fetch_add(1, std::memory_order_relaxed);
    }

    void Release()
    {
        if(_refs.fetch_sub(1, std::memory_order_acq_rel) == 1)
            DeleteThreadLocal_HttpInboundBudget(this);
    }

public:
    HttpInboundBudget() = default;
    ~HttpInboundBudget() = default;

private:
    /*
     * CAS 预留 bytes 额度；任何失败路径都不得修改计数。
     * 上限判断使用 limit - bytes 而不是 current + bytes，避免无符号加法溢出绕过限制。
     * CAS 失败时 current 会更新为其他线程的最新值，循环后重新检查预算。
     */
    static bool _TryReserveCounter(std::atomic<UInt64> &counter, UInt64 limit, UInt64 bytes)
    {
        UInt64 current = counter.load(std::memory_order_relaxed);
        for(;;)
        {
            if((bytes > limit) || (current > (limit - bytes)))
                return false;
            if(counter.compare_exchange_weak(current, current + bytes
                , std::memory_order_acq_rel, std::memory_order_relaxed))
                return true;
        }
    }

    /*
     * 原子归还额度并返回实际扣减量。释放量最多为当前持有量，防止异常路径下扣成负数，
     * 进而把别的 Session 正在使用的全局额度错误释放掉。
     */
    static UInt64 _ReleaseCounter(std::atomic<UInt64> &counter, UInt64 bytes)
    {
        UInt64 current = counter.load(std::memory_order_relaxed);
        for(;;)
        {
            const UInt64 released = (bytes < current) ? bytes : current;
            if(released == 0)
                return 0;
            if(counter.compare_exchange_weak(current, current - released
                , std::memory_order_acq_rel, std::memory_order_relaxed))
                return released;
        }
    }

private:
    std::atomic<Int32> _refs{1};
    std::atomic<UInt64> _serverBytes{0};
    const UInt64 _serverLimit = HttpDefaultLimit::MAX_BUFFERED_BODY_BYTES_PER_SERVER;
};

/*
 * 单个 Session 的读入预算及跨线程所有权载体。
 *
 * 数据进入 parser 前由 I/O 线程调用 TryReserve；完整请求产生后，额度转交给
 * HttpRequest，owner 线程处理并释放请求时调用 ReleaseBytes。I/O 与 owner 可位于
 * 不同线程，因此额度和引用计数都必须是原子的。Session 最后释放时会归还残余额度，
 * 再释放其持有的全局账本引用，避免请求比 Session 后销毁时出现悬空指针。
 */
class HttpInboundSessionBudget
{
    POOL_CREATE_OBJ_DEFAULT(HttpInboundSessionBudget);

public:
    static HttpInboundSessionBudget *Create(HttpInboundBudget *budget, UInt64 sessionLimit)
    {
        if(!budget)
            return NULL;
        auto *account = NewThreadLocal_HttpInboundSessionBudget(budget, sessionLimit);
        if(account)
            budget->Retain();
        return account;
    }

    void Retain()
    {
        _refs.fetch_add(1, std::memory_order_relaxed);
    }

    // 最后一个引用释放时归还异常残留额度，再释放全局账本并回池。
    void Release()
    {
        if(_refs.fetch_sub(1, std::memory_order_acq_rel) != 1)
            return;

        const UInt64 leftBytes = _sessionBytes.exchange(0, std::memory_order_acq_rel);
        HttpInboundBudget::_ReleaseCounter(_budget->_serverBytes, leftBytes);
        _budget->Release();
        _budget = NULL;
        DeleteThreadLocal_HttpInboundSessionBudget(this);
    }

    /*
     * 一次请求的两级预留：先占 Session，再占 Server；Server 超限会回滚 Session。
     * 只有两级都成功才允许数据进入 parser，调用方不得把 false 当成可继续接收。
     */
    bool TryReserve(UInt64 bytes)
    {
        if(bytes == 0)
            return true;
        if(!HttpInboundBudget::_TryReserveCounter(_sessionBytes, _sessionLimit, bytes))
            return false;
        if(HttpInboundBudget::_TryReserveCounter(_budget->_serverBytes, _budget->_serverLimit, bytes))
            return true;

        HttpInboundBudget::_ReleaseCounter(_sessionBytes, bytes);
        return false;
    }

    // 请求释放时归还额度：先确定 Session 的实际扣减量，再等量归还 Server，保持账本一致。
    void ReleaseBytes(UInt64 bytes)
    {
        if(bytes == 0)
            return;
        const UInt64 released = HttpInboundBudget::_ReleaseCounter(_sessionBytes, bytes);
        HttpInboundBudget::_ReleaseCounter(_budget->_serverBytes, released);
    }

public:
    HttpInboundSessionBudget(HttpInboundBudget *budget, UInt64 sessionLimit)
        :_budget(budget), _sessionLimit(sessionLimit)
    {
    }
    ~HttpInboundSessionBudget() = default;

private:
    std::atomic<Int32> _refs{1};
    HttpInboundBudget *_budget = NULL;
    std::atomic<UInt64> _sessionBytes{0};
    const UInt64 _sessionLimit;
};

KERNEL_END

#endif
