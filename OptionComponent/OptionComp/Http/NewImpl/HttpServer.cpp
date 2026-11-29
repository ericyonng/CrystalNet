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

KERNEL_BEGIN

HttpServer::HttpServer()
    :IHttpServer(KERNEL_NS::RttiUtil::GetTypeId<HttpServer>())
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
}

CoTask<HttpListenResult> HttpServer::AddListen(const LibString& url)
{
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
}

void HttpServer::Shutdown()
{
}

Int32 HttpServer::_OnHostInit()
{
    return Status::Success;
}

Int32 HttpServer::_OnCompsCreated()
{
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
