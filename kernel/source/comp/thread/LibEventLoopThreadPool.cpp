// MIT License
// 
// Copyright (c) 2020 ericyonng<120453674@qq.com>
// 
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
// 
// The above copyright notice and this permission notice shall be included in all
// copies or substantial portions of the Software.
// 
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.
// 
// Date: 2025-12-22 23:12:31
// Author: Eric Yonng
// Description:


#include <pch.h>
#include <kernel/comp/thread/LibEventLoopThreadPool.h>
#include <kernel/comp/Cpu/LibCpuInfo.h>
#include <kernel/comp/thread/LibEventLoopThread.h>
#include <kernel/comp/Log/log.h>

#include <algorithm>

KERNEL_BEGIN
    LibEventLoopThreadPool::LibEventLoopThreadPool(const Byte8 *poolName)
    :_maxNum(2 * LibCpuInfo::GetInstance()->GetCpuCoreCnt())    // 默认是CPU核数的2倍
,_workingNum{0}
,_rrIndex{0}
,_start{false}
,_close{false}
,_disablePost{false}
,_poolName(poolName)
{
    _threads.resize(_maxNum, NULL);
}

LibEventLoopThreadPool::LibEventLoopThreadPool(Int32 minNum, Int32 maxNum, const Byte8 *poolName)
    :_maxNum(maxNum >= minNum ? maxNum : minNum)
,_workingNum(minNum < maxNum ? minNum : maxNum)
,_rrIndex{0}
,_start{false}
,_close{false}
,_disablePost{false}
{
    _threads.resize(_maxNum, NULL);
    _poolName = poolName;
}

LibEventLoopThreadPool::~LibEventLoopThreadPool()
{
    Close();
}


Int32 LibEventLoopThreadPool::_StartAndWaitReady(LibEventLoopThread *thread)
{
    // 1. 原生创建失败直接返回, 此时不得进入Poller等待
    auto st = thread->Start();
    if(UNLIKELY(st != Status::Success))
    {
        CRYSTAL_TRACE("start event loop thread fail, pool:%s, thread:%p, st:%d", _poolName.c_str(), thread, st);
        return st;
    }

    // 2. 等待工作线程发布Poller; 提前退出必须识别为失败, 不能形成永久等待
    Int32 count = 0;
    Int32 logCountdown = 1;
    while(!thread->GetPollerNoAsync())
    {
        if(UNLIKELY(!thread->IsWorking()))
        {
            CRYSTAL_TRACE("event loop thread quit before poller ready, pool:%s, thread:%p", _poolName.c_str(), thread);
            return Status::Failed;
        }

        // 每1000次空转仍让出cpu, 避免等待方影响新线程初始化
        if(++count < 1000)
            continue;

        KERNEL_NS::SystemUtil::YieldScheduler();
        count = 0;

        // 首次等待超时立即告警, 后续每1000次让出cpu再告警, 避免日志争抢输出通道拖慢初始化
        if(--logCountdown != 0)
            continue;

        logCountdown = 1000;
        CRYSTAL_TRACE("have no poller too long, pool:%s, newThread:%p", _poolName.c_str(), thread);
    }

    return Status::Success;
}

Int32 LibEventLoopThreadPool::Start()
{
    if(_start.exchange(true))
        return _close.load(std::memory_order_acquire) ? Status::Failed : Status::Success;

    auto workingNum = _workingNum.load(std::memory_order_acquire);
    if(workingNum == 0)
        return Status::Success;

    for(Int32 idx = 0; idx < workingNum; ++idx)
    {
        auto t = _threads[idx];
        if(t)
            continue;
        
        _threads[idx] = new LibEventLoopThread(_poolName);
    }

    for(Int32 idx = 0; idx < workingNum; ++idx)
    {
        const auto st = _StartAndWaitReady(_threads[idx]);
        if(UNLIKELY(st != Status::Success))
        {
            // 初始启动失败不允许留下半可用线程池, Close按既有半关闭/完成关闭顺序清理已创建对象
            Close();
            return st;
        }
    }

    return Status::Success;
}

void LibEventLoopThreadPool::Close()
{
    if(_close.exchange(true))
        return;

    HalfClose();
    FinishClose();
}

void LibEventLoopThreadPool::HalfClose()
{
    if(_disablePost.exchange(true))
        return;

    auto workingNum = _workingNum.load(std::memory_order_acquire);
    for(Int32 idx = 0; idx < workingNum; ++idx)
    {
        auto thread = _threads[idx];
        if(UNLIKELY(!thread))
            continue;
        
        thread->HalfClose();
    }
}

void LibEventLoopThreadPool::FinishClose()
{
    auto workingNum = _workingNum.load(std::memory_order_acquire);
    for(Int32 idx = 0; idx < workingNum; ++idx)
    {
        auto thread = _threads[idx];
        if(UNLIKELY(!thread))
            continue;
        
        thread->FinishClose();
    }

    auto cnt = static_cast<Int32>(_threads.size());
    for(Int32 idx = 0; idx < cnt; ++idx)
    {
        CRYSTAL_RELEASE_SAFE(_threads[idx]);
    }
}

ALWAYS_INLINE static bool _IsThreadIdle(LibEventLoopThread *thread)
{
    auto poller = thread->GetPollerNoAsync();
    if(UNLIKELY(!poller))
        return false;
    
    return poller->IsWaiting();
}

Poller *LibEventLoopThreadPool::_SelectPoller(bool priorityToUsingNewThread)
{
    auto workingNum = _workingNum.load(std::memory_order_acquire);
    // 1. 先寻找空闲的线程
    LibEventLoopThread *thread = NULL;
    if(LIKELY(!priorityToUsingNewThread))
    {
        for(Int32 idx = 0; idx < workingNum; ++idx)
        {
            auto t = _threads[idx];
            if(UNLIKELY(!t))
                continue;

            if(!_IsThreadIdle(t))
                continue;

            thread = t;
            break;
        }
    }

    // 2.如果线程都繁忙则创建新的线程; 只有扩容慢路径持有锁, 就绪后先写槽位再发布工作线程数
    if(UNLIKELY(!thread))
    {
        _resizeLck.Lock();
        workingNum = _workingNum.load(std::memory_order_acquire);
        if(workingNum < _maxNum)
        {
            auto newThread = new LibEventLoopThread(_poolName);
            const auto st = _StartAndWaitReady(newThread);
            if(LIKELY(st == Status::Success))
            {
                _threads[workingNum] = newThread;
                _workingNum.store(workingNum + 1, std::memory_order_release);
                thread = newThread;
            }
            else
            {
                // 失败不增加workingNum, 因而不存在空槽或虚假的工作线程计数
                CRYSTAL_RELEASE_SAFE(newThread);
            }
        }
        _resizeLck.Unlock();
    }

    // 如果依然没有可选线程(都忙碌, 扩容失败或达到上限), 则使用rr选择一个已就绪线程
    if(UNLIKELY(!thread))
    {
        workingNum = _workingNum.load(std::memory_order_acquire);
        if(workingNum > 0)
        {
            auto rrIndex = _rrIndex.load(std::memory_order_acquire);
            auto newIndex = rrIndex % workingNum;
            while (!_rrIndex.compare_exchange_weak(rrIndex, (newIndex + 1) % workingNum, std::memory_order_acq_rel))
            {
                newIndex = rrIndex % workingNum;
            }

            auto candidate = _threads[newIndex];
            if(candidate && candidate->GetPollerNoAsync())
                thread = candidate;

            // 防御性处理尚未发布或已退出槽位, 轮询未命中可用线程时按序寻找
            if(!thread)
            {
                for(Int32 idx = 0; idx < workingNum; ++idx)
                {
                    candidate = _threads[idx];
                    if(!candidate || !candidate->GetPollerNoAsync())
                        continue;

                    thread = candidate;
                    break;
                }
            }
        }
    }

    return thread ? thread->GetPollerNoAsync() : NULL;
}

Int32 LibEventLoopThreadPool::MakeThreadEnough(Int32 threadNum)
{
    threadNum = threadNum >= _maxNum ? _maxNum : threadNum;

    // 与动态扩容共用慢路径锁, 每次只发布已就绪线程; 失败后可安全重试且不会跳过空槽
    _resizeLck.Lock();
    auto curWorkingNum = _workingNum.load(std::memory_order_acquire);
    while(curWorkingNum < threadNum)
    {
        auto newThread = new LibEventLoopThread(_poolName);
        const auto st = _StartAndWaitReady(newThread);
        if(UNLIKELY(st != Status::Success))
        {
            CRYSTAL_RELEASE_SAFE(newThread);
            _resizeLck.Unlock();
            return st;
        }

        _threads[curWorkingNum] = newThread;
        ++curWorkingNum;
        _workingNum.store(curWorkingNum, std::memory_order_release);
    }
    _resizeLck.Unlock();

    return Status::Success;
}



KERNEL_END