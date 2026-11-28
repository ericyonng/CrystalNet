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
 * Description: 外部网络环境驱动的协程与即发即弃HTTP客户端实现
*/

#include <pch.h>
#include <OptionComp/Http/Impl/HttpClient.h>
#include <kernel/comp/Utils/RttiUtil.h>

KERNEL_BEGIN

HttpClient::HttpClient(const LibString &url)
    :IHttpClient(KERNEL_NS::RttiUtil::GetTypeId<HttpClient>())
    ,_runtime(new HttpRuntime(HttpStackMode::Client))
{
    SetBaseUrl(url);
}

HttpClient::~HttpClient()
{
    Shutdown();
    if(_runtime)
    {
        _runtime->Release();
        _runtime = NULL;
    }
}

void HttpClient::Release()
{
    Shutdown();
    CRYSTAL_DELETE(this);
}

void HttpClient::SetNetworkEnv(Poller *poller, IPollerMgr *pollerMgr)
{
    _runtime->SetNetworkEnv(poller, pollerMgr);
}

void HttpClient::SetBaseUrl(const LibString &url)
{
    _runtime->SetBaseUrl(url);
}

void HttpClient::SetTimeout(const TimeSlice &timeout)
{
    _runtime->SetTimeout(timeout);
}

void HttpClient::SetIpPreference(Int32 preference)
{
    _runtime->SetIpPreference(preference);
}

void HttpClient::SetIpv4Only(bool enable)
{
    _runtime->SetIpv4Only(enable);
}

void HttpClient::SetTlsVerifyPeer(bool verifyPeer, const LibString &caFile)
{
    _runtime->ConfigureClientTls(verifyPeer, caFile);
}

void HttpClient::SetMaxBodyBytes(UInt64 maxBodyBytes)
{
    _runtime->SetMaxBodyBytes(maxBodyBytes);
}

#ifdef ENABLE_TEST_SERVICE
void HttpClient::SetGracefulCloseTimingForTest(Int64 checkIntervalMs, Int64 maxWaitMs)
{
    _runtime->SetGracefulCloseTimingForTest(checkIntervalMs, maxWaitMs);
}
#endif

CoTask<HttpResult> HttpClient::Request(HttpRequest *req)
{
    return _runtime->Request(req);
}

void HttpClient::Shutdown()
{
    if(_runtime)
        _runtime->Shutdown();
}

KERNEL_END
