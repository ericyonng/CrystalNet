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
 * Author: Eric Yonng
 * Description: 外部网络环境驱动的多监听协程HTTP服务器实现
*/

#include <pch.h>
#include <OptionComp/Http/Impl/HttpService.h>
#include <kernel/comp/Utils/RttiUtil.h>

KERNEL_BEGIN

HttpService::HttpService()
    :IHttpService(KERNEL_NS::RttiUtil::GetTypeId<HttpService>())
    ,_runtime(new HttpRuntime(HttpStackMode::Server))
{
}

HttpService::~HttpService()
{
    Shutdown();
    if(_runtime)
    {
        _runtime->Release();
        _runtime = NULL;
    }
}

void HttpService::Release()
{
    Shutdown();
    CRYSTAL_DELETE(this);
}

void HttpService::SetNetworkEnv(Poller *poller, IPollerMgr *pollerMgr)
{
    _runtime->SetNetworkEnv(poller, pollerMgr);
}

CoTask<HttpListenResult> HttpService::AddListen(const LibString &url)
{
    return _runtime->AddListen(url);
}

void HttpService::Route(Int32 method, const LibString &path, Handler *handler)
{
    _runtime->Route(method, path, handler);
}

void HttpService::SetNotFoundHandler(Handler *handler)
{
    _runtime->SetNotFoundHandler(handler);
}

void HttpService::SetTlsCert(const LibString &certFile, const LibString &keyFile)
{
    _runtime->ConfigureServerTls(certFile, keyFile);
}

void HttpService::SetMaxBodyBytes(UInt64 maxBodyBytes)
{
    _runtime->SetMaxBodyBytes(maxBodyBytes);
}

#ifdef ENABLE_TEST_SERVICE
void HttpService::SetGracefulCloseTimingForTest(Int64 checkIntervalMs, Int64 maxWaitMs)
{
    _runtime->SetGracefulCloseTimingForTest(checkIntervalMs, maxWaitMs);
}
#endif

void HttpService::Shutdown()
{
    if(_runtime)
        _runtime->Shutdown();
}

KERNEL_END
