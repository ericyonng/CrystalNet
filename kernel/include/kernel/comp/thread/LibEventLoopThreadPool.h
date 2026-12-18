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
// Date: 2025-12-22 23:12:05
// Author: Eric Yonng
// Description:

#ifndef __CRYSTAL_NET_KERNEL_INCLUDE_KERNEL_COMP_THREAD_LIB_EVENT_LOOP_THREAD_POOL_H__
#define __CRYSTAL_NET_KERNEL_INCLUDE_KERNEL_COMP_THREAD_LIB_EVENT_LOOP_THREAD_POOL_H__

#pragma once

#include <kernel/kernel_export.h>
#include <kernel/common/BaseMacro.h>
#include <kernel/common/BaseType.h>
#include <kernel/common/status.h>
#include <vector>
#include <kernel/comp/LibString.h>
#include <kernel/comp/Lock/Impl/SpinLock.h>
#include <kernel/comp/Log/log.h>

#include "kernel/comp/Coroutines/CoTask.h"
#include <kernel/comp/Poller/Poller.h>

KERNEL_BEGIN

class LibEventLoopThread;

class KERNEL_EXPORT LibEventLoopThreadPool
{
public:
    LibEventLoopThreadPool(const Byte8 *poolName = "LibEventLoopThreadPool");
    LibEventLoopThreadPool(Int32 minNum, Int32 maxNum, const Byte8 *poolName = "LibEventLoopThreadPool");
    ~LibEventLoopThreadPool();
    
    void Release() const
    {
        delete this;
    }

    /*
     * 创建初始线程并逐个等待Poller就绪, 任一线程失败会关闭本池已创建的线程
     * @return Status::Success表示初始线程全部就绪或配置为0个, 其他为错误码
     */
    Int32 Start();
    void Close();
    void HalfClose();
    void FinishClose();

    /*
     * 将闭包投递到选中的Poller, 无可用Poller时记录错误并直接返回, 闭包不会执行
     * @tparam LambdaType 任务闭包类型, 需支持lam()且返回void, 按转发引用传入以避免额外复制
     * @param lambda 待执行闭包, 成功投递后由Poller线程调用, 失败时不执行
     * @param priorityToUsingNewThread true表示优先尝试新线程, false表示先寻找空闲线程
     */
    template<typename LambdaType>
    #ifdef CRYSTAL_NET_CPP20
    requires requires (LambdaType lam) 
    {
        {lam()} -> std::convertible_to<void>;
    }
    #endif
    void Send(LambdaType &&lambda, bool priorityToUsingNewThread = false)
    {
        if(UNLIKELY(_disablePost.load(std::memory_order_acquire)))
        {
            return;
        }
        
        auto poller = _SelectPoller(priorityToUsingNewThread);
        if(UNLIKELY(!poller))
        {
            if(g_Log)
                CLOG_ERROR("no available poller, drop send task, pool:%s", _poolName.c_str());
            return;
        }

        poller->Push(std::forward<LambdaType>(lambda));
    }

    // 线程池中执行lambda行为并返回结果到调用线程
#ifdef CRYSTAL_NET_CPP20
    template<typename ResType, typename LambdaType>
    requires requires(LambdaType lambda, ResType res)
    {
        // 可移动
        requires std::move_constructible<ResType>;
        
        {lambda()} -> std::convertible_to<ResType>;

        // res必须有Release接口
        res.Release();
    
        // res必须有ToString接口
        res.ToString();
    }
    /*
     * 投递闭包并以协程返回执行结果, 调用方必须co_await驱动任务; 无线程或已关闭时返回空结果
     * @tparam ResType 结果类型, 需可移动构造并提供Release/ToString, 最终由SmartPtr管理生命周期
     * @tparam LambdaType 任务闭包类型, 调用后返回ResType, 按转发引用移交以避免额外复制
     * @param lamb 待执行闭包, 成功投递后由Poller线程调用
     * @param priorityToUsingNewThread true表示优先尝试新线程, false表示先寻找空闲线程
     * @return co_await完成后得到执行结果; 线程池关闭或无可用Poller时为空SmartPtr
     */
    CoTask<KERNEL_NS::SmartPtr<ResType, AutoDelMethods::Release>> SendAsync(LambdaType &&lamb, bool priorityToUsingNewThread = false)
    {
        if(UNLIKELY(_disablePost.load(std::memory_order_acquire)))
        {
            co_return KERNEL_NS::SmartPtr<ResType, AutoDelMethods::Release>();
        }

        auto poller = _SelectPoller(priorityToUsingNewThread);
        if(UNLIKELY(!poller))
        {
            if(g_Log)
                CLOG_ERROR("no available poller, cancel send async task, pool:%s", _poolName.c_str());
            co_return KERNEL_NS::SmartPtr<ResType, AutoDelMethods::Release>();
        }

        co_return co_await poller->template SendAsync<ResType, LambdaType>(std::forward<LambdaType>(lamb));
    }

    template<typename ResType, typename LambdaType, typename SelectThreadLambdaType>
    requires requires(LambdaType lambda, SelectThreadLambdaType selectLamb, std::vector<LibEventLoopThread *> threads, ResType res)
    {
        // 可移动
        requires std::move_constructible<ResType>;
        
        {lambda()} -> std::convertible_to<ResType>;

        // 返回是poller, 传入是threads
        {selectLamb(threads)} -> std::convertible_to<KERNEL_NS::Poller *>;

        // res必须有Release接口
        res.Release();
    
        // res必须有ToString接口
        res.ToString();
    }
    CoTask<KERNEL_NS::SmartPtr<ResType, AutoDelMethods::Release>> SendAsync(LambdaType &&lamb, SelectThreadLambdaType &&selectLamb,  bool priorityToUsingNewThread = false)
    {
        if(UNLIKELY(_disablePost.load(std::memory_order_acquire)))
        {
            co_return KERNEL_NS::SmartPtr<ResType, AutoDelMethods::Release>();
        }

        auto poller = selectLamb(_threads);
        co_return co_await poller->template SendAsync<ResType, LambdaType>(std::forward<LambdaType>(lamb));
    }
    #endif
    
    Int32 GetWorkerNum() const;
    Int32 GetMaxWorkerNum() const;
    Int32 GetRRIndex() const;
    bool IsDisablePost() const;

    LibString ToString() const;

    Poller *SelectPoller(bool priorityToUsingNewThread = false);

    /*
     * 将线程数补足到指定值并等待新增线程Poller就绪
     * @param threadNum 期望的最小线程数, 超过上限时按上限处理
     * @return Status::Success表示无需扩容或全部扩容成功, 其他为创建或启动错误码
     */
    Int32 MakeThreadEnough(Int32 threadNum);
    std::vector<LibEventLoopThread *> &GetThreads();
    
private:
    Poller *_SelectPoller(bool priorityToUsingNewThread = false);

    /*
     * 启动单个事件循环线程并等待Poller发布, 仅由调用方持有并清理thread
     * @param thread 非空的事件循环线程, 本接口不取得所有权, 失败后仍由调用方关闭或释放
     * @return Status::Success表示Poller已就绪, 其他为原生创建失败或线程提前退出
     */
    Int32 _StartAndWaitReady(LibEventLoopThread *thread);
    
private:
    const Int32 _maxNum;
    // 已完整创建并发布的线程数量, 只在扩容慢路径递增
    std::atomic<Int32> _workingNum;
    std::vector<LibEventLoopThread *> _threads;
    std::atomic<Int32> _rrIndex;
    // 串行化创建/扩容及槽位发布, 空闲选择与轮询路径不持有该锁
    SpinLock _resizeLck;

    std::atomic_bool _start;
    std::atomic_bool _close;
    std::atomic_bool _disablePost;

    LibString _poolName;                // 池名
};

ALWAYS_INLINE Int32 LibEventLoopThreadPool::GetWorkerNum() const
{
    return _workingNum.load(std::memory_order_relaxed);
}

ALWAYS_INLINE Int32 LibEventLoopThreadPool::GetMaxWorkerNum() const
{
    return _maxNum;
}

ALWAYS_INLINE Int32 LibEventLoopThreadPool::GetRRIndex() const
{
    return _rrIndex.load(std::memory_order_relaxed);
}

ALWAYS_INLINE bool LibEventLoopThreadPool::IsDisablePost() const
{
    return _disablePost.load(std::memory_order_relaxed);
}

ALWAYS_INLINE LibString LibEventLoopThreadPool::ToString() const
{
    return LibString().AppendFormat("%s: workingNum:%d, maxNum:%d, rrIndex:%d, IsDisable:%d",
        _poolName.c_str(), GetWorkerNum(), GetMaxWorkerNum(), GetRRIndex(), IsDisablePost() ? 1 : 0);
}

ALWAYS_INLINE Poller *LibEventLoopThreadPool::SelectPoller(bool priorityToUsingNewThread)
{
    return _SelectPoller(priorityToUsingNewThread);
}

ALWAYS_INLINE std::vector<LibEventLoopThread *> &LibEventLoopThreadPool::GetThreads()
{
    return _threads;
}



KERNEL_END                                      

#endif
