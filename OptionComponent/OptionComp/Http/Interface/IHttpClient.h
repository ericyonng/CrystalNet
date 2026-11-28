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
 * Description: HTTP客户端组件接口
*/

#ifndef __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_INTERFACE_IHTTP_CLIENT_H__
#define __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_INTERFACE_IHTTP_CLIENT_H__

#pragma once

#include <OptionComp/Http/HttpResult.h>
#include <OptionComp/Http/HttpRequest.h>
#include <kernel/comp/CompObject/CompObject.h>
#include <kernel/comp/Coroutines/CoTask.h>
#include <kernel/comp/TimeSlice.h>

KERNEL_BEGIN

class Poller;
class IPollerMgr;

class IHttpClient : public CompObject
{
public:
    explicit IHttpClient(UInt64 objTypeId) : CompObject(objTypeId) {}
    ~IHttpClient() override = default;

    // 注入外部持有的网络环境，HTTP 不创建线程或 PollerMgr
    virtual void SetNetworkEnv(Poller *poller, IPollerMgr *pollerMgr) = 0;
    virtual void SetBaseUrl(const LibString &url) = 0;
    virtual void SetTimeout(const TimeSlice &timeout) = 0;
    // 域名解析IP优先级, 取值见 KERNEL_NS::AddrIpConfig::IpPreference, 默认 Ipv6First(ipv6优先, 解析不到回退ipv4)
    virtual void SetIpPreference(Int32 preference) = 0;
    // true表示域名只解析ipv4, false恢复默认策略
    virtual void SetIpv4Only(bool enable) = 0;
    virtual void SetTlsVerifyPeer(bool verifyPeer, const LibString &caFile = "") = 0;
    virtual void SetMaxBodyBytes(UInt64 maxBodyBytes) = 0;
    virtual CoTask<HttpResult> Request(HttpRequest *req) = 0;
    virtual void Shutdown() = 0;
};

KERNEL_END

#endif
