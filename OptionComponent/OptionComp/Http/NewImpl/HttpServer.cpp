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
// Date: 2026-11-29 18:11:45
// Author: Eric Yonng
// Description:

#include <pch.h>
#include <OptionComp/Http/NewImpl/HttpServer.h>
#include <OptionComp/Http/NewImpl/HttpServerFactory.h>
#include <OptionComp/Http/Impl/HttpSessionBridgeFactory.h>

#include "OptionComp/Http/Impl/HttpSessionBridge.h"
#include "OptionComp/Http/Impl/HttpUrl.h"

KERNEL_BEGIN
    HttpServer::HttpServer()
    :IHttpServer(KERNEL_NS::RttiUtil::GetTypeId<HttpServer>())
    ,_ownerPoller(NULL)
{
    
}

HttpServer::~HttpServer()
{
    
}

void HttpServer::Release()
{
    HttpServer::DeleteByAdapter_HttpServer(HttpServerFactory::_buildType.V, this);
}

void HttpServer::OnRegisterComps()
{
    // 会话桥接器
    RegisterComp<HttpSessionBridgeFactory>();
}

void HttpServer::SetPollerMgr(IPollerMgr* pollerMgr)
{
    _pollerMgr = pollerMgr;
}

void HttpServer::SetPoller(Poller *poller)
{
    _ownerPoller = poller;
}


CoTask<HttpListenResult> HttpServer::AddListen(const LibString& url)
{
    HttpListenResult result;
    auto curPoller = KERNEL_NS::TlsUtil::GetPoller();
    if (curPoller != _ownerPoller)
    {
        result._errCode = Status::PollerFail;
        CLOG_ERROR("cant add listen at other poller:%p, ownerPoller:%p, url:%s", curPoller, _ownerPoller, url.c_str());
        co_return result;
    }
    
    HttpUrl listenUrl;
    Int32 err = _closing ? Status::Http_SessionClosed : HttpUrl::Parse(url, listenUrl, true);
    if (err != Status::Success)
    {
        result._errCode = err;
        CLOG_ERROR("pase url fail, err:%d, url:%s", err, url.c_str());
        co_return result;
    }

	// TODO:
    
    
    co_return HttpListenResult();
}

void HttpServer::Route(Int32 method, const LibString& path,
    IDelegate<CoTask<void>, HttpRequest*, HttpResponse*>* handler)
{
}

void HttpServer::SetNotFoundHandler(IDelegate<CoTask<void>, HttpRequest*, HttpResponse*>* handler)
{
}

void HttpServer::SetTlsCert(const LibString& certFile, const LibString& keyFile)
{
}

void HttpServer::SetMaxBodyBytes(UInt64 maxBodyBytes)
{
    _maxBodyBytes = maxBodyBytes ? maxBodyBytes : HttpDefaultLimit::MAX_BODY_BYTES;
    auto bridge = GetComp<HttpSessionBridge>();
    if(LIKELY(bridge))
        bridge->SetMaxBodyBytes(_maxBodyBytes);
}

void HttpServer::Shutdown()
{
}

Int32 HttpServer::_OnHostInit()
{
    if (!_pollerMgr || !_ownerPoller)
    {
        CLOG_ERROR("http lack poller mgr or owner poller");
        return Status::ConfigError;
    }
    
    if (_certFile.empty() || _keyFile.empty())
    {
        CLOG_ERROR("http lack cert/key file");
        return Status::ConfigError;
    }
    
    return Status::Success;
}

Int32 HttpServer::_OnCompsCreated()
{
    auto *config = _pollerMgr->GetConfig();
    auto tcpPollerMgr = _pollerMgr->GetComp<TcpPollerMgr>();
    
    auto bridge = GetComp<HttpSessionBridge>();
    bridge->SetNetConfig(*config);
    bridge->SetTcpPollerMgr(tcpPollerMgr);
    bridge->SetPoller(_ownerPoller);
    bridge->SetMaxBodyBytes(_maxBodyBytes);
    
    return Status::Success;
}

Int32 HttpServer::_OnHostWillStart()
{
    return Status::Success;
}

Int32 HttpServer::_OnHostStart()
{
    return Status::Success;
}

void HttpServer::_OnHostBeforeCompsWillClose()
{
}

void HttpServer::_OnHostWillClose()
{
}

void HttpServer::_OnHostBeforeCompsClose()
{
}

void HttpServer::_OnHostClose()
{
}

KERNEL_END
