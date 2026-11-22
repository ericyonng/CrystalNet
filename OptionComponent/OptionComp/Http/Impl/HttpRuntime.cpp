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
 * Description: HTTP网络运行时实现
*/

#include <pch.h>
#include <OptionComp/Http/Impl/HttpRuntime.h>
#include <kernel/comp/NetEngine/Poller/impl/PollerMgrFactory.h>
#include <kernel/comp/NetEngine/Poller/impl/Tcp/TcpPollerMgr.h>
#include <kernel/comp/Utils/SocketUtil.h>
#include <kernel/comp/Poller/Poller.h>
#include <kernel/comp/Log/log.h>

KERNEL_BEGIN

HttpRuntime::HttpRuntime(Int32 mode)
    :_mode(mode)
    ,_thread(NULL)
    ,_poller(NULL)
    ,_pollerMgr(NULL)
    ,_tcpPollerMgr(NULL)
    ,_bridge(NULL)
    ,_tlsContext(NULL)
    ,_maxBodyBytes(HttpDefaultLimit::MAX_BODY_BYTES)
    ,_verifyPeer(true)
    ,_closing(false)
    ,_started(false)
{
    _netConfig.Linker.Count = 1;
    _netConfig.DataTransfer.Count = 1;
}

HttpRuntime::~HttpRuntime()
{
    Close();
}

Int32 HttpRuntime::Start()
{
    _lifecycleLck.Lock();
    if(_started)
    {
        const Int32 err = _closing.load(std::memory_order_acquire) ? Status::Error : Status::Success;
        _lifecycleLck.Unlock();
        return err;
    }

    _closing.store(false, std::memory_order_release);
    Int32 err = SocketUtil::InitSocketEnv();
    if(err == Status::Success)
    {
        _thread = new LibEventLoopThread([]() {}, _mode == HttpStackMode::Client ? LibString("HttpClientRuntime") : LibString("HttpServiceRuntime"));
        _thread->Start();
        for(Int32 idx = 0; idx < 10000 && !_poller; ++idx)
        {
            _poller = _thread->GetPollerNoAsync();
            if(!_poller)
                SystemUtil::ThreadSleep(1);
        }
        if(!_poller)
            err = Status::PollerFail;
    }

    if(err == Status::Success)
    {
        _poller->SetMaxSleepMilliseconds(1);
        auto *factory = PollerMgrFactory::FactoryCreate();
        _pollerMgr = factory->Create()->CastTo<PollerMgr>();
        factory->Release();
        if(!_pollerMgr)
            err = Status::Error;
    }
    if(err == Status::Success)
    {
        _pollerMgr->SetConfig(_netConfig);
        err = _pollerMgr->OnCreated();
        if(err == Status::Success)
            err = _pollerMgr->Init();
        if(err == Status::Success)
            err = _pollerMgr->Start();
        if(err == Status::Success)
        {
            _tcpPollerMgr = _pollerMgr->GetComp<TcpPollerMgr>();
            if(!_tcpPollerMgr)
                err = Status::MissComp;
        }
    }

    if(err == Status::Success)
    {
        _bridge = new HttpSessionBridge(_mode);
        _bridge->SetPoller(_poller);
        _bridge->SetNetConfig(_netConfig);
        _bridge->SetTcpPollerMgr(_tcpPollerMgr);
        _bridge->SetMaxBodyBytes(_maxBodyBytes);
        if(_tlsContext)
            _bridge->SetTlsContext(_tlsContext);
        err = _bridge->OnCreated();
        if(err == Status::Success)
            err = _bridge->Init();
        if(err == Status::Success)
            err = _bridge->Start();
    }

    _started = true;
    _lifecycleLck.Unlock();
    if(err != Status::Success)
    {
        CLOG_ERROR_GLOBAL(HttpRuntime, "start http runtime fail err:%d", err);
        Close();
        return err;
    }
    return Status::Success;
}

void HttpRuntime::Close()
{
    _lifecycleLck.Lock();
    if(!_started || _closing.exchange(true, std::memory_order_acq_rel))
    {
        _lifecycleLck.Unlock();
        return;
    }
    _lifecycleLck.Unlock();

    if(_pollerMgr)
    {
        _pollerMgr->WillClose();
        _pollerMgr->Close();
    }

    if(_bridge && _poller)
    {
        InvokeSync([this]()
        {
            _bridge->CloseAllStacks();
            _bridge->ClearHandlers();
            _bridge->WillClose();
            _bridge->Close();
        });
    }

    const bool onRuntime = IsOnRuntimeThread();
    if(_thread)
    {
        if(onRuntime)
            _thread->HalfClose();
        else
            _thread->Close();
        _thread->Release();
        _thread = NULL;
    }
    _poller = NULL;

    if(_bridge)
    {
        _bridge->Release();
        _bridge = NULL;
    }
    if(_pollerMgr)
    {
        _pollerMgr->Release();
        _pollerMgr = NULL;
    }
    _tcpPollerMgr = NULL;
    if(_tlsContext)
    {
        CRYSTAL_DELETE(_tlsContext);
        _tlsContext = NULL;
    }

    _lifecycleLck.Lock();
    _started = false;
    _lifecycleLck.Unlock();
}

Int32 HttpRuntime::EnsureTlsReady()
{
    _lifecycleLck.Lock();
    if(_closing.load(std::memory_order_acquire))
    {
        _lifecycleLck.Unlock();
        return Status::Error;
    }
    if(_tlsContext && _tlsContext->IsValid())
    {
        if(_bridge)
            _bridge->SetTlsContext(_tlsContext);
        _lifecycleLck.Unlock();
        return Status::Success;
    }

    _tlsContext = new HttpTlsContext();
    const Int32 err = _mode == HttpStackMode::Client
        ? _tlsContext->InitClient(_verifyPeer, _caFile)
        : _tlsContext->InitServer(_certFile, _keyFile);
    if(err != Status::Success)
    {
        CRYSTAL_DELETE(_tlsContext);
        _tlsContext = NULL;
        _lifecycleLck.Unlock();
        return err;
    }
    if(_bridge)
        _bridge->SetTlsContext(_tlsContext);
    _lifecycleLck.Unlock();
    return Status::Success;
}

void HttpRuntime::ConfigureClientTls(bool verifyPeer, const LibString &caFile)
{
    _verifyPeer = verifyPeer;
    _caFile = caFile;
}

void HttpRuntime::ConfigureServerTls(const LibString &certFile, const LibString &keyFile)
{
    _certFile = certFile;
    _keyFile = keyFile;
}

void HttpRuntime::SetMaxBodyBytes(UInt64 maxBodyBytes)
{
    _maxBodyBytes = maxBodyBytes ? maxBodyBytes : HttpDefaultLimit::MAX_BODY_BYTES;
    if(_bridge)
        _bridge->SetMaxBodyBytes(_maxBodyBytes);
}

bool HttpRuntime::IsOnRuntimeThread() const
{
    return _poller && (KERNEL_NS::TlsUtil::GetPoller() == _poller);
}

bool HttpRuntime::IsClosing() const { return _closing.load(std::memory_order_acquire); }
Poller *HttpRuntime::GetBridgePoller() const { return _poller; }
HttpSessionBridge *HttpRuntime::GetBridge() const { return _bridge; }
TcpPollerMgr *HttpRuntime::GetTcpPollerMgr() const { return _tcpPollerMgr; }
IPollerMgr *HttpRuntime::GetPollerMgr() const { return _pollerMgr; }

KERNEL_END
