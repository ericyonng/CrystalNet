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
 * Description: 协程与即发即弃HTTP客户端
*/

#ifndef __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_IMPL_HTTP_CLIENT_H__
#define __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_IMPL_HTTP_CLIENT_H__

#pragma once

#include <OptionComp/Http/Interface/IHttpClient.h>
#include <OptionComp/Http/Impl/HttpRuntime.h>
#include <OptionComp/Http/Impl/HttpPendingRequest.h>
#include <unordered_set>
#include <unordered_map>

KERNEL_BEGIN

class HttpClient : public IHttpClient
{
public:
    explicit HttpClient(const LibString &url = "");
    ~HttpClient() override;
    void Release() override;

    void SetBaseUrl(const LibString &url) override;
    void SetTimeout(const TimeSlice &timeout) override;
    void SetTlsVerifyPeer(bool verifyPeer, const LibString &caFile = "") override;
    void SetMaxBodyBytes(UInt64 maxBodyBytes) override;
    CoTask<HttpResult> Request(HttpRequest *req) override;
    void Shutdown() override;

private:
    CoTask<HttpResult> _WaitRequest(HttpPendingRef pendingRef);
    static CoTask<void> _DriveRequest(HttpRuntime *runtime, HttpPendingRequest *pending);
    void _EnsureHandlers();
    void _CompleteOnRuntime(HttpPendingRequest *pending, Int32 errCode, const HttpResponse *response = NULL);
    void _CloseAllOnRuntime();
    void _OnDriveEnd(HttpPendingRequest *pending);
    void _OnSessionDestroy(UInt64 sessionId, Int32 closeReason);
    void _OnResponse(UInt64 sessionId, HttpResponse *response);
    void _OnTlsResult(UInt64 sessionId, Int32 errCode);
    void _OnStackClosed(UInt64 sessionId, Int32 errCode);
    Int32 _ResolveRequestUrl(HttpRequest *request, HttpUrl &out);

private:
    HttpRuntime *_runtime;
    HttpUrl _baseUrl;
    Int32 _baseUrlErr;
    TimeSlice _timeout;
    bool _verifyPeer;
    LibString _caFile;
    UInt64 _maxBodyBytes;
    std::atomic_bool _closing;
    bool _handlersReady;
    std::unordered_set<HttpPendingRequest *> _active;
    std::unordered_set<HttpPendingRequest *> _driving;
    std::unordered_map<UInt64, HttpPendingRequest *> _sessionRefPending;
};

KERNEL_END

#endif
