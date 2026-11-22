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
 * Description: HTTP网络运行时
*/

#ifndef __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_IMPL_HTTP_RUNTIME_H__
#define __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_IMPL_HTTP_RUNTIME_H__

#pragma once

#include <OptionComp/Http/Impl/HttpSessionBridge.h>
#include <kernel/comp/NetEngine/Poller/impl/PollerMgr.h>
#include <kernel/comp/thread/LibEventLoopThread.h>
#include <kernel/comp/Lock/Impl/SpinLock.h>
#include <kernel/comp/Utils/SystemUtil.h>
#include <kernel/comp/Utils/TlsUtil.h>

KERNEL_BEGIN

class HttpRuntime
{
public:
    explicit HttpRuntime(Int32 mode);
    ~HttpRuntime();

    Int32 Start();
    void Close();
    Int32 EnsureTlsReady();
    void ConfigureClientTls(bool verifyPeer, const LibString &caFile);
    void ConfigureServerTls(const LibString &certFile, const LibString &keyFile);
    void SetMaxBodyBytes(UInt64 maxBodyBytes);

    bool IsOnRuntimeThread() const;
    bool IsClosing() const;
    Poller *GetBridgePoller() const;
    HttpSessionBridge *GetBridge() const;
    TcpPollerMgr *GetTcpPollerMgr() const;
    IPollerMgr *GetPollerMgr() const;

    template<typename LambdaType>
    bool Post(LambdaType &&lambda)
    {
        auto poller = _poller;
        if(!poller || IsClosing())
        {
            auto action = KERNEL_CREATE_CLOSURE_DELEGATE(lambda, void);
            action->Release();
            return false;
        }
        auto action = KERNEL_CREATE_CLOSURE_DELEGATE(lambda, void);
        auto *event = ActionPollerEvent::New_ActionPollerEvent();
        event->_action = action;
        return poller->Push(event);
    }

    template<typename LambdaType>
    Int32 InvokeSync(LambdaType &&lambda)
    {
        if(IsOnRuntimeThread())
        {
            lambda();
            return Status::Success;
        }

        auto poller = _poller;
        if(!poller)
            return Status::NotStart;
        std::atomic_bool done{false};
        auto action = KERNEL_CREATE_CLOSURE_DELEGATE(lambda, void);
        auto wrapper = [action, &done]() mutable
        {
            action->Invoke();
            action->Release();
            done.store(true, std::memory_order_release);
        };
        auto wrapperAction = KERNEL_CREATE_CLOSURE_DELEGATE(wrapper, void);
        auto *event = ActionPollerEvent::New_ActionPollerEvent();
        event->_action = wrapperAction;
        if(!poller->Push(event))
        {
            action->Release();
            return Status::PollerFail;
        }
        while(!done.load(std::memory_order_acquire))
            SystemUtil::ThreadSleep(1);
        return Status::Success;
    }

private:
    Int32 _mode;
    LibEventLoopThread *_thread;
    Poller *_poller;
    PollerMgr *_pollerMgr;
    TcpPollerMgr *_tcpPollerMgr;
    HttpSessionBridge *_bridge;
    HttpTlsContext *_tlsContext;
    NetConfig _netConfig;
    UInt64 _maxBodyBytes;
    bool _verifyPeer;
    LibString _caFile;
    LibString _certFile;
    LibString _keyFile;
    std::atomic_bool _closing;
    bool _started;
    SpinLock _lifecycleLck;
};

KERNEL_END

#endif
