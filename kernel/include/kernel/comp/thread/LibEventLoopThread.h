/*!
*  MIT License
 *  
 *  Copyright (c) 2020 ericyonng<120453674@qq.com>
 *  
 *  Permission is hereby granted, free of charge, to any person obtaining a copy
 *  of this software and associated documentation files (the "Software"), to deal
 *  in the Software without restriction, including without limitation the rights
 *  to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 *  copies of the Software, and to permit persons to whom the Software is
 *  furnished to do so, subject to the following conditions:
 *  
 *  The above copyright notice and this permission notice shall be included in all
 *  copies or substantial portions of the Software.
 *  
 *  THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 *  IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 *  FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 *  AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 *  LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 *  OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 *  SOFTWARE.
 * 
 * Date: 2025-11-12 12:00:32
 * Author: Eric Yonng
 * Description:
 * 1. 提供EventLoop
 * 2. 提供GetPoller接口(协程/或者普通接口版)
 * 3. 提供SendAsync的普通接口版, 协程版
*/

#ifndef __CRYSTAL_NET_KERNEL_INCLUDE_KERNEL_COMP_THREAD_LIB_EVENT_LOOP_THREAD_H__
#define __CRYSTAL_NET_KERNEL_INCLUDE_KERNEL_COMP_THREAD_LIB_EVENT_LOOP_THREAD_H__

#pragma once

#include <kernel/kernel_export.h>
#include <kernel/common/BaseMacro.h>
#include <kernel/common/BaseType.h>
#include <kernel/common/status.h>

#include "kernel/comp/SmartPtr.h"
#include <kernel/comp/Poller/Poller.h>
#include <kernel/comp/thread/IThreadStartUp.h>

KERNEL_BEGIN

class LibThread;

class KERNEL_EXPORT LibEventLoopThread
{

public:
     LibEventLoopThread(const LibString &threadName = "", IThreadStartUp *startUp = NULL);
    
     template<typename LambdaType>
     requires requires(LambdaType obj)
     {
         {obj()} -> std::same_as<void>;
     }
     LibEventLoopThread(LambdaType &&lambda, const LibString &threadName = "")
         :_thread(NULL)
     {
         auto startUp = DefaultThreadStartUp::Create(std::forward<LambdaType>(lambda));
         _CreateThreadObj(startUp, threadName);
     }
    
     virtual  ~LibEventLoopThread();
     virtual void Release();

     /*
      * 投递事件循环任务并创建原生线程, 本接口自身不等待Poller就绪
      * @return Status::Success表示创建成功或已启动, 其他为错误码; 创建失败时已释放尚未执行的任务
      */
     Int32 Start();
     // 关闭 = HalfClose + WaitDestroy合并
     void Close();
     // 半关闭 返回值表示可否执行WaitDestroy
     bool HalfClose();
     // 等待退出
     void FinishClose();

#ifdef CRYSTAL_NET_CPP20
     CoTask<const Poller *> GetPoller() const;
     CoTask<Poller *> GetPoller();
#endif
     const Poller * GetPollerNoAsync() const;
     Poller * GetPollerNoAsync();
     /*
      * 查询原生线程是否仍在运行, 供启动等待识别线程在Poller发布前提前退出
      * @return true表示仍在运行, false表示尚未成功创建或已经退出
      */
     bool IsWorking() const;
 
 #ifdef CRYSTAL_NET_CPP20
    // 调用者当前线程投递req给this
    // req暂时只能传指针，而且会在otherChannel（可能不同线程）释放
    // req/res 必须实现Release, ToString接口
    template<typename ResType, typename ReqType>
    requires requires(ReqType req, ResType res)
    {
        // req/res必须有Release接口
        req.Release();
        res.Release();

        // req/res必须有ToString接口
        req.ToString();
        res.ToString();
    }
    CoTask<KERNEL_NS::SmartPtr<ResType, AutoDelMethods::Release>> SendAsync3(ReqType *req)
    {
        auto poller = co_await GetPoller();
        co_return co_await poller->template SendAsync<ResType, ReqType>(req);
    }

    // 调用者当前线程投递req给this
    // req暂时只能传指针，而且会在otherChannel（可能不同线程）释放
    // req/res 必须实现Release, ToString接口
    template<typename ReqType>
    requires requires(ReqType req)
    {
        // req/res必须有Release接口
        req.Release();

        // req/res必须有ToString接口
        req.ToString();
    }
    CoTask<> SendAsync2(ReqType *req)
    {
        auto poller = co_await GetPoller();
        poller->template Send<ReqType>(req);
    }
#endif

    // 线程中执行行为
    template<typename LambdaType>
    #ifdef CRYSTAL_NET_CPP20
    requires requires (LambdaType lam) 
    {
        {lam()} -> std::convertible_to<void>;
    }
    #endif
    void Send(LambdaType &&lambda)
    {
        auto poller = GetPollerNoAsync();
        while (UNLIKELY(!poller))
        poller = GetPollerNoAsync();

        poller->Push(std::forward<LambdaType>(lambda));
    }
    
    // 线程中执行lambda行为并返回结果到调用线程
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
    CoTask<KERNEL_NS::SmartPtr<ResType, AutoDelMethods::Release>> SendAsync(LambdaType &&lamb)
    {
         auto poller = co_await GetPoller();
         co_return co_await poller->template SendAsync<ResType, LambdaType>(std::forward<LambdaType>(lamb));
    }
    #endif

    const LibThread *GetThread() const;
private:

    void _CreateThreadObj(IThreadStartUp *startUp, const LibString &threadName);
    
    LibThread *_thread;
};

ALWAYS_INLINE const LibThread *LibEventLoopThread::GetThread() const
{
    return _thread;
}

KERNEL_END

#endif
