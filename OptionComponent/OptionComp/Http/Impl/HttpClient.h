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
 * Description: 外部网络环境驱动的协程与即发即弃HTTP客户端
*/

#ifndef __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_IMPL_HTTP_CLIENT_H__
#define __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_IMPL_HTTP_CLIENT_H__

#pragma once

#include <OptionComp/Http/Interface/IHttpClient.h>
#include <OptionComp/Http/Impl/HttpRuntime.h>

KERNEL_BEGIN

class HttpClient : public IHttpClient
{
public:
    explicit HttpClient(const LibString &url = "");
    ~HttpClient() override;
    void Release() override;

    void SetNetworkEnv(Poller *poller, IPollerMgr *pollerMgr) override;
    void SetBaseUrl(const LibString &url) override;
    void SetTimeout(const TimeSlice &timeout) override;
    void SetIpPreference(Int32 preference) override;
    void SetIpv4Only(bool enable) override;
    void SetTlsVerifyPeer(bool verifyPeer, const LibString &caFile = "") override;
    void SetMaxBodyBytes(UInt64 maxBodyBytes) override;
#ifdef ENABLE_TEST_SERVICE
    void SetGracefulCloseTimingForTest(Int64 checkIntervalMs, Int64 maxWaitMs);
#endif
    CoTask<HttpResult> Request(HttpRequest *req) override;
    void Shutdown() override;

private:
    HttpRuntime *_runtime;
};

KERNEL_END

#endif
