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
 * Description: HTTP OpenSSL上下文封装
*/

#ifndef __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_IMPL_HTTP_TLS_CONTEXT_H__
#define __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_IMPL_HTTP_TLS_CONTEXT_H__

#pragma once

#include <OptionComp/Http/HttpDefs.h>
#include <kernel/comp/LibString.h>
#include <atomic>
#include <kernel/common/status.h>
#include <openssl/ssl.h>

#include "kernel/comp/memory/ObjPoolMacro.h"

KERNEL_BEGIN

class HttpTlsContext
{
    POOL_CREATE_OBJ_DEFAULT(HttpTlsContext);
    
public:
    HttpTlsContext();
    ~HttpTlsContext();

    // 客户端 TLS 上下文: 每个 context 独占一个 SSL_CTX, 创建/销毁/配置均由所属 owner 线程无锁执行
    Int32 InitClient(bool verifyPeer, const LibString &caFile
        , const LibString &clientCertFile = "", const LibString &clientKeyFile = "");
    Int32 InitServer(const LibString &certFile, const LibString &keyFile);
    SSL *CreateSsl() const;
    Int32 ConfigureClient(SSL *ssl, const LibString &host) const;
    bool IsValid() const;
    bool IsVerifyPeer() const;

    // 测试观测: 最近一次握手协商出的 TLS 版本(如 0x0303/0x0304), 0 表示未知
    static void SetLastNegotiatedVersionForTest(Int32 version);
    static Int32 GetLastNegotiatedVersionForTest();

private:
    static std::atomic<Int32> s_lastNegotiatedVersion;
    SSL_CTX *_ctx;
    bool _verifyPeer;
};

KERNEL_END

#endif
