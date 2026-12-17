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
 * Description: HTTP OpenSSL上下文实现
*/

#include <pch.h>
#include <OptionComp/Http/Impl/HttpTlsContext.h>
#include <OptionComp/Http/Impl/HttpCaBundle.h>
#include <kernel/comp/Utils/SocketUtil.h>
#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/x509v3.h>

KERNEL_BEGIN

std::atomic<Int32> HttpTlsContext::s_lastNegotiatedVersion{0};

namespace
{
    // 把内存中的 PEM bundle 灌进 SSL_CTX 的证书库
    Int32 LoadPemBundleToStore(SSL_CTX *ctx, const char *pem)
    {
        X509_STORE *store = SSL_CTX_get_cert_store(ctx);
        if(!store)
            return 0;

        BIO *bio = BIO_new_mem_buf(pem, -1);
        if(!bio)
            return 0;

        Int32 loaded = 0;
        for(;;)
        {
            X509 *cert = PEM_read_bio_X509(bio, NULL, NULL, NULL);
            if(!cert)
                break;

            if(X509_STORE_add_cert(store, cert) == 1)
                ++loaded;
            X509_free(cert);
        }

        BIO_free(bio);
        ERR_clear_error();
        return loaded;
    }
}

HttpTlsContext::HttpTlsContext()
    :_ctx(NULL)
    ,_verifyPeer(true)
{
}

HttpTlsContext::~HttpTlsContext()
{
    if(_ctx)
        SSL_CTX_free(_ctx);
    _ctx = NULL;
}

Int32 HttpTlsContext::InitClient(bool verifyPeer, const LibString &caFile
    , const LibString &clientCertFile, const LibString &clientKeyFile)
{
    if(_ctx)
        return Status::Error;
    if(clientCertFile.empty() != clientKeyFile.empty())
        return Status::ParamError;
    _verifyPeer = verifyPeer;

    SSL_CTX *ctx = SSL_CTX_new(TLS_client_method());
    if(!ctx)
        return Status::Http_TlsFail;
    SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);
    SSL_CTX_set_options(ctx, SSL_OP_NO_COMPRESSION);
    if(verifyPeer)
    {
        Int32 ret = 0;
        if(caFile.empty())
        {
            // 默认用内置 Mozilla CA bundle(部署零依赖, 行为跨平台一致)
            if(LoadPemBundleToStore(ctx, g_HttpCaBundlePem) > 0)
                ret = 1;
            else
            {
                CLOG_WARN_GLOBAL(HttpTlsContext, "load embedded ca bundle fail, fallback to default verify paths");
                ret = SSL_CTX_set_default_verify_paths(ctx);
            }
        }
        else
        {
            // 显式指定 CA(自签/企业代理/内网根证书)
            ret = SSL_CTX_load_verify_locations(ctx, caFile.c_str(), NULL);
        }

        if(ret != 1)
        {
            SSL_CTX_free(ctx);
            return Status::Http_TlsFail;
        }
        SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, NULL);
    }
    else
    {
        SSL_CTX_set_verify(ctx, SSL_VERIFY_NONE, NULL);
    }

    if(!clientCertFile.empty())
    {
        if((SSL_CTX_use_certificate_chain_file(ctx, clientCertFile.c_str()) != 1)
            || (SSL_CTX_use_PrivateKey_file(ctx, clientKeyFile.c_str(), SSL_FILETYPE_PEM) != 1)
            || (SSL_CTX_check_private_key(ctx) != 1))
        {
            SSL_CTX_free(ctx);
            return Status::Http_TlsFail;
        }
    }

    _ctx = ctx;
    return Status::Success;
}

Int32 HttpTlsContext::InitServer(const LibString &certFile, const LibString &keyFile)
{
    if(_ctx)
        return Status::Error;
    if(certFile.empty() || keyFile.empty())
        return Status::ParamError;
    _ctx = SSL_CTX_new(TLS_server_method());
    if(!_ctx)
        return Status::Http_TlsFail;
    SSL_CTX_set_min_proto_version(_ctx, TLS1_2_VERSION);
    SSL_CTX_set_options(_ctx, SSL_OP_NO_COMPRESSION);
    if(SSL_CTX_use_certificate_chain_file(_ctx, certFile.c_str()) != 1)
        return Status::Http_TlsFail;
    if(SSL_CTX_use_PrivateKey_file(_ctx, keyFile.c_str(), SSL_FILETYPE_PEM) != 1)
        return Status::Http_TlsFail;
    if(SSL_CTX_check_private_key(_ctx) != 1)
        return Status::Http_TlsFail;
    return Status::Success;
}

SSL *HttpTlsContext::CreateSsl() const
{
    return _ctx ? SSL_new(_ctx) : NULL;
}

Int32 HttpTlsContext::ConfigureClient(SSL *ssl, const LibString &host) const
{
    if(!ssl || host.empty())
        return Status::ParamError;
    if(SocketUtil::IsIp(host))
    {
        if(_verifyPeer && (X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(ssl), host.c_str()) != 1))
            return Status::Http_TlsFail;
    }
    else
    {
        if(SSL_set_tlsext_host_name(ssl, host.c_str()) != 1)
            return Status::Http_TlsFail;
        if(_verifyPeer && (SSL_set1_host(ssl, host.c_str()) != 1))
            return Status::Http_TlsFail;
    }
    return Status::Success;
}

bool HttpTlsContext::IsValid() const { return _ctx != NULL; }
void HttpTlsContext::SetLastNegotiatedVersionForTest(Int32 version)
{
    s_lastNegotiatedVersion.store(version, std::memory_order_release);
}

Int32 HttpTlsContext::GetLastNegotiatedVersionForTest()
{
    return s_lastNegotiatedVersion.load(std::memory_order_acquire);
}

bool HttpTlsContext::IsVerifyPeer() const { return _verifyPeer; }

KERNEL_END
