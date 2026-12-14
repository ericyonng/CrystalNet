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
 * Description: OptionComp/Http协议、协程、即发即弃、Keep-Alive及HTTPS回环测试
*/

#include <pch.h>
#include "TestHttp.h"
#include <OptionComp/Http/Http.h>
#include <OptionComp/Http/Impl/HttpParser.h>
#include <kernel/comp/Coroutines/Runner.h>
#include <kernel/comp/Coroutines/CoDelay.h>
#include <kernel/comp/thread/LibEventLoopThread.h>
#include <kernel/comp/NetEngine/Poller/impl/PollerMgrFactory.h>
#include <kernel/comp/NetEngine/Poller/interface/IPollerMgr.h>
#include <kernel/comp/Utils/SystemUtil.h>
#include <kernel/comp/Utils/SocketUtil.h>
#include <openssl/evp.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>
#include <atomic>
#include <cerrno>
#include <3rd/miniz/include/miniz/miniz.h>
#include <memory>
#include <cstdio>
#include <string>
#include <vector>
#include <thread>

#include "OptionComp/Http/Impl/HttpServerFactory.h"
#include "OptionComp/Http/Impl/HttpSessionBridge.h"
#include "OptionComp/Http/Interface/IHttpServer.h"

#if CRYSTAL_TARGET_PLATFORM_WINDOWS
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace
{
    // 裸 TLS 握手后发畸形请求, 验证服务端能回 400
    static bool TlsRawBadRequest(UInt16 port, KERNEL_NS::LibString &response)
    {
        SOCKET sock = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if(sock == INVALID_SOCKET)
            return false;

        sockaddr_in addr = {};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        if(::connect(sock, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0)
        {
#if CRYSTAL_TARGET_PLATFORM_WINDOWS
            closesocket(sock);
#else
            ::close(sock);
#endif
            return false;
        }

#if CRYSTAL_TARGET_PLATFORM_WINDOWS
        const DWORD recvTimeoutMs = 300;
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&recvTimeoutMs), sizeof(recvTimeoutMs));
#else
        timeval recvTimeout = {};
        recvTimeout.tv_usec = 300 * 1000;
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &recvTimeout, sizeof(recvTimeout));
#endif

        SSL_CTX *ctx = SSL_CTX_new(TLS_client_method());
        bool gotBadRequest = false;
        if(ctx)
        {
            SSL_CTX_set_verify(ctx, SSL_VERIFY_NONE, NULL);
            SSL *ssl = SSL_new(ctx);
            if(ssl)
            {
                SSL_set_fd(ssl, static_cast<Int32>(sock));
                if(SSL_connect(ssl) == 1)
                {
                    const char badRequest[] = "POST /x HTTP/1.1\r\nHost:x\r\nContent-Length: 1\r\nContent-Length: 1\r\n\r\nA";
                    SSL_write(ssl, badRequest, static_cast<Int32>(sizeof(badRequest) - 1));

                    char buffer[512];
                    for(Int32 idx = 0; idx < 10 && !gotBadRequest; ++idx)
                    {
                        const Int32 bytes = SSL_read(ssl, buffer, static_cast<Int32>(sizeof(buffer)));
                        if(bytes <= 0)
                            break;

                        response.AppendData(buffer, bytes);
                        if(response.find("400") != KERNEL_NS::LibString::npos)
                            gotBadRequest = true;
                    }
                }
                SSL_free(ssl);
            }
            SSL_CTX_free(ctx);
        }

#if CRYSTAL_TARGET_PLATFORM_WINDOWS
        closesocket(sock);
#else
        ::close(sock);
#endif
        return gotBadRequest;
    }

    static KERNEL_NS::LibString GzipEncodeForTest(const KERNEL_NS::LibString &plain)
    {
        KERNEL_NS::LibString out;
        const char header[10] = {0x1f, static_cast<char>(0x8b), 8, 0, 0, 0, 0, 0, 0, 3};
        out.AppendData(header, 10);

        size_t outLen = 0;
        void *raw = tdefl_compress_mem_to_heap(plain.data(), static_cast<size_t>(plain.size()), &outLen, 0);
        if(!raw)
            return out;

        out.AppendData(reinterpret_cast<const char *>(raw), static_cast<UInt64>(outLen));
        mz_free(raw);

        const UInt32 crc = static_cast<UInt32>(mz_crc32(0, reinterpret_cast<const unsigned char *>(plain.data()), plain.size()));
        const UInt32 isize = static_cast<UInt32>(plain.size());
        char tail[8];
        for(Int32 idx = 0; idx < 4; ++idx)
        {
            tail[idx] = static_cast<char>((crc >> (8 * idx)) & 0xff);
            tail[4 + idx] = static_cast<char>((isize >> (8 * idx)) & 0xff);
        }
        out.AppendData(tail, 8);
        return out;
    }
}
namespace
{
    static Int32 s_failCount = 0;

    static void CheckTrue(bool condition, const char *name)
    {
        if(condition)
            std::printf("[PASS] %s\n", name);
        else
        {
            std::printf("[FAIL] %s\n", name);
            ++s_failCount;
        }
    }

    static bool GenSelfSignedCert(const char *certFile, const char *keyFile)
    {
        FILE *certExists = std::fopen(certFile, "rb");
        FILE *keyExists = std::fopen(keyFile, "rb");
        if(certExists && keyExists)
        {
            std::fclose(certExists);
            std::fclose(keyExists);
            return true;
        }
        if(certExists)
            std::fclose(certExists);
        if(keyExists)
            std::fclose(keyExists);

        RSA *rsa = RSA_generate_key(2048, RSA_F4, NULL, NULL);
        EVP_PKEY *key = EVP_PKEY_new();
        if(!rsa || !key || (EVP_PKEY_assign_RSA(key, rsa) != 1))
        {
            if(rsa)
                RSA_free(rsa);
            if(key)
                EVP_PKEY_free(key);
            return false;
        }

        X509 *x509 = X509_new();
        X509_set_version(x509, 2);
        ASN1_INTEGER_set(X509_get_serialNumber(x509), 1);
        X509_gmtime_adj(X509_getm_notBefore(x509), 0);
        X509_gmtime_adj(X509_getm_notAfter(x509), 365L * 24 * 3600);
        X509_set_pubkey(x509, key);
        X509_NAME *name = X509_get_subject_name(x509);
        const unsigned char commonName[] = "localhost";
        X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, commonName, -1, -1, 0);
        X509_set_issuer_name(x509, name);
        X509_EXTENSION *san = X509V3_EXT_conf_nid(NULL, NULL, NID_subject_alt_name, const_cast<char *>("DNS:localhost,IP:127.0.0.1"));
        if(san)
        {
            X509_add_ext(x509, san, -1);
            X509_EXTENSION_free(san);
        }
        X509_EXTENSION *basic = X509V3_EXT_conf_nid(NULL, NULL, NID_basic_constraints, const_cast<char *>("critical,CA:TRUE"));
        if(basic)
        {
            X509_add_ext(x509, basic, -1);
            X509_EXTENSION_free(basic);
        }
        const bool signedOk = X509_sign(x509, key, EVP_sha256()) != 0;

        bool ok = false;
        FILE *cert = std::fopen(certFile, "wb");
        if(cert)
        {
            PEM_write_X509(cert, x509);
            std::fclose(cert);
            FILE *privateKey = std::fopen(keyFile, "wb");
            if(privateKey)
            {
                PEM_write_PrivateKey(privateKey, key, NULL, NULL, 0, NULL, NULL);
                std::fclose(privateKey);
                ok = true;
            }
        }
        X509_free(x509);
        EVP_PKEY_free(key);
        return signedOk && ok;
    }

    static void RunParserTests()
    {
        const KERNEL_NS::LibString chunked =
            "POST /chunk HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n"
            "4\r\ntest\r\n3;ext=value\r\n123\r\n0\r\nX-Trailer: yes\r\n\r\n";
        KERNEL_NS::HttpParser parser(KERNEL_NS::HttpStackMode::Server);
        KERNEL_NS::HttpRequest *request = NULL;
        Int32 err = Status::Success;
        for(UInt64 idx = 0; idx < chunked.size() && !request; ++idx)
        {
            err = parser.Append(chunked.data() + idx, 1);
            if(err != Status::Success)
                break;
            KERNEL_NS::HttpMessage *message = NULL;
            err = parser.ParseNext(message);
            if(err != Status::Success)
                break;
            request = dynamic_cast<KERNEL_NS::HttpRequest *>(message);
        }
        CheckTrue(err == Status::Success, "parser byte-by-byte chunked");
        CheckTrue(request && request->GetBody() == "test123", "parser chunked body and trailer");
        if(request)
            request->Release();

        KERNEL_NS::HttpParser sticky(KERNEL_NS::HttpStackMode::Server);
        const KERNEL_NS::LibString twoRequests = "GET /one HTTP/1.1\r\nHost:x\r\n\r\nGET /two HTTP/1.1\r\nHost:x\r\n\r\n";
        sticky.Append(twoRequests.data(), twoRequests.size());
        KERNEL_NS::HttpMessage *first = NULL;
        KERNEL_NS::HttpMessage *second = NULL;
        sticky.ParseNext(first);
        sticky.ParseNext(second);
        CheckTrue(first && dynamic_cast<KERNEL_NS::HttpRequest *>(first)->GetPath() == "/one", "parser sticky first request");
        CheckTrue(second && dynamic_cast<KERNEL_NS::HttpRequest *>(second)->GetPath() == "/two", "parser sticky second request");
        if(first)
            first->Release();
        if(second)
            second->Release();

        KERNEL_NS::HttpParser eof(KERNEL_NS::HttpStackMode::Client);
        const KERNEL_NS::LibString eofResponse = "HTTP/1.1 200 OK\r\nConnection: close\r\n\r\neof-body";
        eof.Append(eofResponse.data(), eofResponse.size());
        KERNEL_NS::HttpMessage *early = NULL;
        eof.ParseNext(early);
        CheckTrue(early == NULL, "parser eof body waits close");
        KERNEL_NS::HttpMessage *completed = NULL;
        const Int32 eofErr = eof.FinishEof(completed);
        CheckTrue(eofErr == Status::Success && completed && dynamic_cast<KERNEL_NS::HttpResponse *>(completed)->GetBody() == "eof-body", "parser eof body completion");
        if(completed)
            completed->Release();

        KERNEL_NS::HttpParser limited(KERNEL_NS::HttpStackMode::Server, 32, 32);
        const KERNEL_NS::LibString tooLarge = "GET / HTTP/1.1\r\nX-Long: 1234567890123456789012345678901234567890\r\n\r\n";
        limited.Append(tooLarge.data(), tooLarge.size());
        KERNEL_NS::HttpMessage *ignored = NULL;
        CheckTrue(limited.ParseNext(ignored) == Status::Http_HeaderTooLarge, "parser header limit");

        // chunk size 必须用减法比较, 否则 64 位十六进制会溢出绕过 body 上限
        KERNEL_NS::HttpParser overflow(KERNEL_NS::HttpStackMode::Server, 64 * 1024, 32);
        const KERNEL_NS::LibString overflowChunk =
            "POST /chunk HTTP/1.1\r\nHost:x\r\nTransfer-Encoding: chunked\r\n\r\nffffffffffffffff\r\n";
        overflow.Append(overflowChunk.data(), overflowChunk.size());
        KERNEL_NS::HttpMessage *overflowMessage = NULL;
        CheckTrue(overflow.ParseNext(overflowMessage) == Status::Http_BodyTooLarge, "parser chunk size overflow");

        // chunked 时不能再输出 Content-Length
        KERNEL_NS::HttpResponse chunkedRes;
        chunkedRes.SetChunked(true);
        chunkedRes.SetHeader("Content-Length", "10");
        chunkedRes.SetBody("abc");
        const KERNEL_NS::LibString chunkedRaw = chunkedRes.Serialize();
        CheckTrue(chunkedRaw.find("Content-Length") == KERNEL_NS::LibString::npos, "chunked response has no content-length");
        CheckTrue(chunkedRaw.find("Transfer-Encoding: chunked") != KERNEL_NS::LibString::npos, "chunked response has transfer-encoding");

        // header 值里的 CR/LF 必须被剥离, 禁止报文拆分
        KERNEL_NS::HttpRequest injected;
        injected.SetMethod(KERNEL_NS::HttpMethodType::Get);
        injected.SetPath("/");
        injected.SetHeader("X-Test", "a\r\nInjected: 1");
        const KERNEL_NS::LibString injectedRaw = injected.Serialize();
        CheckTrue(injectedRaw.find("\r\nInjected: 1") == KERNEL_NS::LibString::npos, "header crlf injection stripped");

        // HTTP/1.1 请求缺 Host 必须拒绝
        KERNEL_NS::HttpParser noHost(KERNEL_NS::HttpStackMode::Server);
        const KERNEL_NS::LibString noHostReq = "GET /a HTTP/1.1\r\n\r\n";
        noHost.Append(noHostReq.data(), noHostReq.size());
        KERNEL_NS::HttpMessage *noHostMessage = NULL;
        CheckTrue(noHost.ParseNext(noHostMessage) == Status::Http_BadMessage, "parser requires host for http1.1");

        // 重复 Content-Length 必须拒绝(请求走私)
        KERNEL_NS::HttpParser dupLength(KERNEL_NS::HttpStackMode::Server);
        const KERNEL_NS::LibString dupLengthReq =
            "POST /a HTTP/1.1\r\nHost:x\r\nContent-Length: 1\r\nContent-Length: 1\r\n\r\nA";
        dupLength.Append(dupLengthReq.data(), dupLengthReq.size());
        KERNEL_NS::HttpMessage *dupLengthMessage = NULL;
        CheckTrue(dupLength.ParseNext(dupLengthMessage) == Status::Http_BadMessage, "parser rejects duplicate content-length");

        // absolute-form 请求行只取 path/query 做路由
        KERNEL_NS::HttpParser absoluteForm(KERNEL_NS::HttpStackMode::Server);
        const KERNEL_NS::LibString absoluteReq =
            "GET http://example.com:8080/a/b?x=1 HTTP/1.1\r\nHost:example.com\r\n\r\n";
        absoluteForm.Append(absoluteReq.data(), absoluteReq.size());
        KERNEL_NS::HttpMessage *absoluteMessage = NULL;
        const Int32 absoluteErr = absoluteForm.ParseNext(absoluteMessage);
        auto *absoluteRequest = dynamic_cast<KERNEL_NS::HttpRequest *>(absoluteMessage);
        CheckTrue(absoluteErr == Status::Success && absoluteRequest
            && absoluteRequest->GetPath() == "/a/b" && absoluteRequest->GetQuery() == "x=1", "parser absolute-form target path");
        if(absoluteMessage)
            absoluteMessage->Release();

        // RFC3986 编码工具: 空格必须 %20(平台签名用), 与 form 编码的 '+' 区分
        CheckTrue(KERNEL_NS::HttpUriEncode::Encode("a b&c/") == "a%20b%26c%2F", "uri encode rfc3986");
        CheckTrue(KERNEL_NS::HttpUriEncode::Encode("a/b", false) == "a/b", "uri encode keeps slash when asked");
        CheckTrue(KERNEL_NS::HttpUriEncode::Decode("a%20b%26c") == "a b&c", "uri decode");
        {
            std::vector<KERNEL_NS::HttpUriEncode::Pair> params;
            KERNEL_NS::HttpUriEncode::Pair pair;
            pair._name = "q";
            pair._value = "a b&c";
            params.push_back(pair);
            CheckTrue(KERNEL_NS::HttpUriEncode::BuildCanonicalQuery(params) == "q=a%20b%26c", "canonical query encoding");
        }
    }

    static bool TestKeepAlivePipeline()
    {
        SOCKET sock = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if(sock == INVALID_SOCKET)
            return false;
        sockaddr_in addr = {};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(18080);
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        if(::connect(sock, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0)
        {
#if CRYSTAL_TARGET_PLATFORM_WINDOWS
            closesocket(sock);
#else
            ::close(sock);
#endif
            return false;
        }

#if CRYSTAL_TARGET_PLATFORM_WINDOWS
        const DWORD recvTimeoutMs = 1000;
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&recvTimeoutMs), sizeof(recvTimeoutMs));
#else
        timeval recvTimeout = {};
        recvTimeout.tv_sec = 1;
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &recvTimeout, sizeof(recvTimeout));
#endif

        const char request[] =
            "GET /seq?q=1 HTTP/1.1\r\nHost:127.0.0.1\r\nConnection:keep-alive\r\n\r\n"
            "GET /seq?q=2 HTTP/1.1\r\nHost:127.0.0.1\r\nConnection:keep-alive\r\n\r\n";
        const Int32 sent = ::send(sock, request, static_cast<Int32>(sizeof(request) - 1), 0);
        std::string raw;
        char buffer[2048];
        for(Int32 idx = 0; idx < 20 && raw.find("q=2") == std::string::npos; ++idx)
        {
            const Int32 bytes = ::recv(sock, buffer, static_cast<Int32>(sizeof(buffer)), 0);
            if(bytes <= 0)
                break;
            raw.append(buffer, static_cast<size_t>(bytes));
        }
#if CRYSTAL_TARGET_PLATFORM_WINDOWS
        closesocket(sock);
#else
        ::close(sock);
#endif
        const auto first = raw.find("q=1");
        const auto second = raw.find("q=2");
        return (sent == static_cast<Int32>(sizeof(request) - 1)) && (first != std::string::npos) && (second != std::string::npos) && (first < second);
    }

    static KERNEL_NS::CoTask<void> RunNetworkTests(KERNEL_NS::Poller *owner, KERNEL_NS::IPollerMgr *pollerMgr)
    {
        constexpr Int32 concurrentCount = 64;
        {
            auto noEnv = KERNEL_NS::HttpClientFactory::Create(NULL, "http://127.0.0.1:18080");
            noEnv->Init();
            auto res = co_await noEnv->Request(new KERNEL_NS::HttpGet("/hello"));
            CheckTrue(res._errCode == Status::ConfigError, "request without injected network env fails without creating threads");
        }

        std::atomic<Int32> fireCount{0};
        std::atomic_bool largeStarted{false};
        const char certFile[] = "test_http_v2_cert.pem";
        const char keyFile[] = "test_http_v2_key.pem";
        CheckTrue(GenSelfSignedCert(certFile, keyFile), "https generate self-signed certificate");

        auto *server = KERNEL_NS::HttpServerFactory().Create()->CastTo<KERNEL_NS::IHttpServer>();
        server->SetPollerMgr(pollerMgr);
        server->SetPoller(owner);
        server->SetGracefulCloseTimingForTest(20, 100);
        // 读超时缩短到 100ms 便于回归"半包请求被读超时关闭"
        server->SetReadTimeout(100, 100);
        server->SetTlsCert(certFile, keyFile);
        server->Get("/hello", [](KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            res->SetBody("hello");
            co_return;
        });
        server->Get("/seq", [](KERNEL_NS::HttpRequest *req, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            res->SetBody(req->GetQuery());
            co_return;
        });
        server->Get("/chunked", [](KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            res->SetChunked(true);
            res->SetBody("chunked-response");
            co_return;
        });
        server->Get("/slow", [](KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(200));
            res->SetBody("slow");
            co_return;
        });
        server->Get("/large", [&largeStarted](KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            largeStarted.store(true, std::memory_order_release);
            KERNEL_NS::LibString body;
            body.resize(32 * 1024 * 1024, 'x');
            res->SetKeepAlive(true);
            res->SetBody(body);
            co_return;
        });
        server->Post("/echo", [](KERNEL_NS::HttpRequest *req, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            res->SetBody(req->GetBody());
            co_return;
        });
        server->Post("/fire", [&fireCount](KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            fireCount.fetch_add(1, std::memory_order_release);
            res->SetBody("accepted");
            co_return;
        });

        server->Get("/framing", [](KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            // 非 chunked 的 TE 应被丢弃, 只保留 Content-Length
            res->SetHeader("Transfer-Encoding", "gzip");
            res->SetHeader("Content-Length", "10");
            res->SetBody("framing-ok");
            co_return;
        });

        server->Get("/redir", [](KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            res->SetStatusCode(KERNEL_NS::HttpStatusCode::Found);
            res->SetHeader("Location", "/hello");
            res->SetBody("redirect");
            co_return;
        });

        server->Get("/gzip", [](KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            res->SetHeader("Content-Type", "text/plain; charset=utf-8");
            res->SetHeader("Content-Encoding", "gzip");
            res->SetBody(GzipEncodeForTest("hello-gzip"));
            co_return;
        });

        server->Get("/static/*", [](KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            res->SetBody("static");
            co_return;
        });

        server->Get("/static/api/*", [](KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            res->SetBody("api");
            co_return;
        });

        server->Post("/redir307", [](KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            res->SetStatusCode(307);
            res->SetHeader("Location", "/echo");
            res->SetBody("redirect307");
            co_return;
        });

        server->Get("/hang", [](KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(500));
            res->SetBody("hang-done");
            co_return;
        });

        server->Get("/query", [](KERNEL_NS::HttpRequest *req, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            res->SetHeader("Content-Type", "text/plain; charset=utf-8");
            res->SetBody(req->GetQuery());
            co_return;
        });

        server->Get("/stream", [](KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            auto counter = std::make_shared<Int32>(0);
            auto produceChunk = [counter](KERNEL_NS::LibString &chunk) -> Int32
            {
                if(*counter >= 3)
                    return Status::Success;

                ++(*counter);
                chunk.AppendFormat("chunk-%d;", *counter);
                return Status::Success;
            };
            auto *producer = KERNEL_CREATE_CLOSURE_DELEGATE(produceChunk, Int32, KERNEL_NS::LibString &);

            res->SetHeader("Content-Type", "text/plain; charset=utf-8");
            res->SetBodyStream(producer);
            co_return;
        });

        // 组件必须先 Init/Start 才能监听, 未初始化直接 AddListen 属于用法错误
        {
            const Int32 initErr = server->Init();
            const Int32 startErr = initErr == Status::Success ? server->Start() : initErr;
            CheckTrue(startErr == Status::Success, "server init and start");
            if(startErr != Status::Success)
            {
                server->Release();
                co_return;
            }
        }

        auto listen1 = co_await server->AddListen("http://127.0.0.1:18080");
        auto listen2 = co_await server->AddListen("http://127.0.0.1:18081");
        auto listen3 = co_await server->AddListen("https://127.0.0.1:18443");
        CheckTrue(listen1._errCode == Status::Success, "server listen first http port");
        CheckTrue(listen2._errCode == Status::Success, "server listen second http port");
        CheckTrue(listen3._errCode == Status::Success, "server listen https port");
        if((listen1._errCode != Status::Success) || (listen2._errCode != Status::Success) || (listen3._errCode != Status::Success))
        {
            server->Shutdown();
            for(Int32 idx = 0; idx < 200 && !server->IsReadyExit(); ++idx)
                co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(5));
            server->Release();
            co_return;
        }

        // 读超时: 只发半包 header 后沉默, 服务端应在读超时(100ms)内关闭连接
        {
            bool timeoutClosed = false;
            SOCKET partialSock = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if(partialSock != INVALID_SOCKET)
            {
                sockaddr_in addr = {};
                addr.sin_family = AF_INET;
                addr.sin_port = htons(18080);
                inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
                if(::connect(partialSock, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0)
                {
#if CRYSTAL_TARGET_PLATFORM_WINDOWS
                    const DWORD recvTimeoutMs = 200;
                    setsockopt(partialSock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&recvTimeoutMs), sizeof(recvTimeoutMs));
#else
                    timeval recvTimeout = {};
                    recvTimeout.tv_usec = 200 * 1000;
                    setsockopt(partialSock, SOL_SOCKET, SO_RCVTIMEO, &recvTimeout, sizeof(recvTimeout));
#endif
                    const char partialRequest[] = "GET /hello HTTP/1.1\r\nHost:127.0.0.1\r\n";
                    ::send(partialSock, partialRequest, static_cast<Int32>(sizeof(partialRequest) - 1), 0);

                    for(Int32 idx = 0; idx < 10 && !timeoutClosed; ++idx)
                    {
                        char buffer[64];
                        const Int32 bytes = ::recv(partialSock, buffer, static_cast<Int32>(sizeof(buffer)), 0);
                        if(bytes == 0)
                        {
                            timeoutClosed = true;
                            break;
                        }

                        if(bytes < 0)
                        {
#if CRYSTAL_TARGET_PLATFORM_WINDOWS
                            const Int32 recvErr = ::WSAGetLastError();
                            if((recvErr != WSAETIMEDOUT) && (recvErr != WSAEWOULDBLOCK))
                                timeoutClosed = true;
#else
                            if((errno != EAGAIN) && (errno != EWOULDBLOCK) && (errno != EINTR))
                                timeoutClosed = true;
#endif
                        }
                    }
                }
#if CRYSTAL_TARGET_PLATFORM_WINDOWS
                closesocket(partialSock);
#else
                ::close(partialSock);
#endif
            }
            CheckTrue(timeoutClosed, "server read timeout closes half-received request");
        }

        // B2: 畸形请求应回 400(重复 Content-Length 是请求走私向量)
        {
            bool gotBadRequest = false;
            SOCKET badSock = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if(badSock != INVALID_SOCKET)
            {
                sockaddr_in addr = {};
                addr.sin_family = AF_INET;
                addr.sin_port = htons(18080);
                inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
                if(::connect(badSock, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0)
                {
#if CRYSTAL_TARGET_PLATFORM_WINDOWS
                    const DWORD recvTimeoutMs = 300;
                    setsockopt(badSock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&recvTimeoutMs), sizeof(recvTimeoutMs));
#else
                    timeval recvTimeout = {};
                    recvTimeout.tv_usec = 300 * 1000;
                    setsockopt(badSock, SOL_SOCKET, SO_RCVTIMEO, &recvTimeout, sizeof(recvTimeout));
#endif
                    const char dupLen[] = "POST /x HTTP/1.1\r\nHost:x\r\nContent-Length: 1\r\nContent-Length: 1\r\n\r\nA";
                    ::send(badSock, dupLen, static_cast<Int32>(sizeof(dupLen) - 1), 0);

                    KERNEL_NS::LibString received;
                    for(Int32 idx = 0; idx < 8 && !gotBadRequest; ++idx)
                    {
                        char buffer[256];
                        const Int32 bytes = ::recv(badSock, buffer, static_cast<Int32>(sizeof(buffer)), 0);
                        if(bytes <= 0)
                            break;
                        received.AppendData(buffer, bytes);
                        if(received.find("400") != KERNEL_NS::LibString::npos)
                            gotBadRequest = true;
                    }
                }
#if CRYSTAL_TARGET_PLATFORM_WINDOWS
                closesocket(badSock);
#else
                ::close(badSock);
#endif
            }
            CheckTrue(gotBadRequest, "malformed request gets 400 before close");
        }

        // B2: body 超限应回 413
        {
            bool gotTooLarge = false;
            SOCKET largeSock = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if(largeSock != INVALID_SOCKET)
            {
                sockaddr_in addr = {};
                addr.sin_family = AF_INET;
                addr.sin_port = htons(18080);
                inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
                if(::connect(largeSock, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0)
                {
#if CRYSTAL_TARGET_PLATFORM_WINDOWS
                    const DWORD recvTimeoutMs = 300;
                    setsockopt(largeSock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&recvTimeoutMs), sizeof(recvTimeoutMs));
#else
                    timeval recvTimeout = {};
                    recvTimeout.tv_usec = 300 * 1000;
                    setsockopt(largeSock, SOL_SOCKET, SO_RCVTIMEO, &recvTimeout, sizeof(recvTimeout));
#endif
                    const char tooLarge[] = "POST /x HTTP/1.1\r\nHost:x\r\nContent-Length: 33554432\r\n\r\n";
                    ::send(largeSock, tooLarge, static_cast<Int32>(sizeof(tooLarge) - 1), 0);

                    KERNEL_NS::LibString received;
                    for(Int32 idx = 0; idx < 8 && !gotTooLarge; ++idx)
                    {
                        char buffer[256];
                        const Int32 bytes = ::recv(largeSock, buffer, static_cast<Int32>(sizeof(buffer)), 0);
                        if(bytes <= 0)
                            break;
                        received.AppendData(buffer, bytes);
                        if(received.find("413") != KERNEL_NS::LibString::npos)
                            gotTooLarge = true;
                    }
                }
#if CRYSTAL_TARGET_PLATFORM_WINDOWS
                closesocket(largeSock);
#else
                ::close(largeSock);
#endif
            }
            CheckTrue(gotTooLarge, "oversized body gets 413 before close");
        }

        auto client = KERNEL_NS::HttpClientFactory::Create(pollerMgr, "http://127.0.0.1:18080");
        client->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(3));
        client->Init();
        
        {
            auto res = co_await client->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/hello"));
            CheckTrue(res._errCode == Status::Success && res.GetStatusCode() == 200 && res.GetBody() == "hello", "coroutine http get");
        }
        {
            auto *req = KERNEL_NS::HttpPost::NewThreadLocal_HttpPost("/echo");
            req->AddParam("name", "crystal net");
            req->AddParam("value", "a&b=1");
            auto res = co_await client->Request(req);
            CheckTrue(res._errCode == Status::Success && res.GetBody() == "name=crystal+net&value=a%26b%3D1", "coroutine http post form encoding");
        }
        {
            auto *req = KERNEL_NS::HttpPost::NewThreadLocal_HttpPost("/echo");
            req->SetHeader("Content-Type", "text/plain");
            req->SetBody("raw-post-body");
            auto res = co_await client->Request(req);
            CheckTrue(res._errCode == Status::Success && res.GetBody() == "raw-post-body", "coroutine http post raw body");
        }
        {
            auto res = co_await client->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/not-exist"));
            CheckTrue(res._errCode == Status::Success && res.GetStatusCode() == 404, "http status differs from transport error");
        }
        {
            auto res = co_await client->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/chunked"));
            CheckTrue(res._errCode == Status::Success && res.GetBody() == "chunked-response", "http chunked response");
        }
        {
            auto second = KERNEL_NS::HttpClientFactory::Create(pollerMgr, "http://127.0.0.1:18081");
            second->Init();
            auto res = co_await second->Request(new KERNEL_NS::HttpGet("/hello"));
            CheckTrue(res._errCode == Status::Success && res.GetBody() == "hello", "server multiple http listeners");
            // second->Shutdown();
        }

        // IPv6 回环: [::1] 监听与请求, 本机无 IPv6 时跳过
        {
            auto listenV6 = co_await server->AddListen("http://[::1]:18082");
            if(listenV6._errCode != Status::Success)
            {
                std::printf("[SKIP] server listen ipv6 loopback, err:%d\n", listenV6._errCode);
            }
            else
            {
                auto v6Client = KERNEL_NS::HttpClientFactory::Create(pollerMgr, "http://[::1]:18082");
                v6Client->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(3));
                v6Client->Init();
                auto res = co_await v6Client->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/hello"));
                CheckTrue(res._errCode == Status::Success && res.GetStatusCode() == 200 && res.GetBody() == "hello", "ipv6 loopback http get");
            }
        }

        // 域名双栈回退: localhost 可能优先解析到::1, 该端口只监听127.0.0.1时必须回退到ipv4
        {
            auto hostClient = KERNEL_NS::HttpClientFactory::Create(pollerMgr,"http://localhost:18080");
            hostClient->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(3));
            hostClient->Init();
            auto res = co_await hostClient->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/hello"));
            if(res._errCode != Status::Success || res.GetBody() != "hello")
                std::printf("[FAIL] domain dual stack fallback err:%d, status:%d, body:%s\n", res._errCode, res.GetStatusCode(), res.GetBody().c_str());
            CheckTrue(res._errCode == Status::Success && res.GetBody() == "hello", "domain dual stack fallback to ipv4");
        }

        // 惰性协程: 必须 co_await 才会真正发起请求
        auto fireRes = co_await client->Request(KERNEL_NS::HttpPost::NewThreadLocal_HttpPost("/fire"));
        CheckTrue(fireRes._errCode == Status::Success && fireCount.load(std::memory_order_acquire) == 1, "awaited request reaches handler");

        {
            std::vector<KERNEL_NS::CoTask<KERNEL_NS::HttpResult>> tasks;
            for(Int32 idx = 0; idx < concurrentCount; ++idx)
                tasks.push_back(client->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/hello")));
            bool allOk = true;
            for(Int32 idx = 0; idx < static_cast<Int32>(tasks.size()); ++idx)
            {
                auto res = co_await tasks[idx];
                const bool ok = (res._errCode == Status::Success) && (res.GetBody() == "hello");
                if(!ok)
                    std::printf("[FAIL] concurrent request idx:%d, err:%d, status:%d\n", idx, res._errCode, res.GetStatusCode());
                allOk = allOk && ok;
            }
            CheckTrue(allOk, "concurrent short-connection requests");
        }

        client->SetTimeout(KERNEL_NS::TimeSlice::FromMilliSeconds(50));
        {
            auto res = co_await client->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/slow"));
            CheckTrue(res._errCode != Status::Success, "request total timeout");
        }
        client->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(3));
        {
            auto res = co_await client->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/hello"));
            if(res._errCode != Status::Success || res.GetBody() != "hello")
                std::printf("[FAIL] request after timeout err:%d, status:%d, body:%s\n", res._errCode, res.GetStatusCode(), res.GetBody().c_str());
            CheckTrue(res._errCode == Status::Success && res.GetBody() == "hello", "request after caller timeout keeps independent CoLocker pending");
        }
        bool pipelineOk = false;
        std::atomic_bool pipelineDone{false};
        std::thread pipelineThread([&]()
        {
            pipelineOk = TestKeepAlivePipeline();
            pipelineDone.store(true, std::memory_order_release);
        });
        while(!pipelineDone.load(std::memory_order_acquire))
            co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(1));
        pipelineThread.join();
        CheckTrue(pipelineOk, "server keep-alive and pipelined response order");

        {
            auto bad = KERNEL_NS::HttpClientFactory::Create(pollerMgr, "http://127.0.0.1:65534");
            bad->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(3));
            bad->Init();
            auto res = co_await bad->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/"));
            CheckTrue(res._errCode != Status::Success, "client connection failure result");
        }
        {
            auto res = co_await client->Request(KERNEL_NS::HttpPost::NewThreadLocal_HttpPost("/hello"));
            CheckTrue(res._errCode == Status::Success && res.GetStatusCode() == 405, "path exists but method not allowed returns 405");
        }
        {
            auto res = co_await client->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/a/../hello"));
            CheckTrue(res._errCode == Status::Success && res.GetBody() == "hello", "request path normalized before routing");
        }
        {
            // 响应分帧: handler 同时设 TE(非 chunked) + CL, 序列化应只保留 CL
            auto *req = KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/framing");
            auto res = co_await client->Request(req);
            CheckTrue(res._errCode == Status::Success && res.GetStatusCode() == 200 && res.GetBody() == "framing-ok"
                , "response framing keeps single content-length");
        }
        {
            // http base 上直接请求 https URL: 按需创建 TLS 上下文
            auto lazyTls = KERNEL_NS::HttpClientFactory::Create(pollerMgr, "http://127.0.0.1:18080");
            lazyTls->SetTlsVerifyPeer(true, certFile);
            lazyTls->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(3));
            lazyTls->Init();
            auto res = co_await lazyTls->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("https://127.0.0.1:18443/hello"));
            CheckTrue(res._errCode == Status::Success && res.GetBody() == "hello", "https url on http base creates tls context on demand");
        }
        {
            // A4: redirect
            auto res = co_await client->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/redir"));
            CheckTrue(res._errCode == Status::Success && res.GetBody() == "hello", "client follows 302 redirect");
        }
        {
            // A4: gzip 解压
            auto res = co_await client->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/gzip"));
            CheckTrue(res._errCode == Status::Success && res.GetBody() == "hello-gzip", "client gunzip response body");
        }
        {
            // B5: 流式 chunked 响应
            auto res = co_await client->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/stream"));
            CheckTrue(res._errCode == Status::Success && res.GetBody() == "chunk-1;chunk-2;chunk-3;", "client receives chunked stream response");
        }
        {
            // A4: multipart 上传(服务端按原样回显 body)
            auto *req = KERNEL_NS::HttpPost::NewThreadLocal_HttpPost("/echo");
            req->AddParam("name", "crystal");
            req->AddFormFile("file", "a.txt", "text/plain", "file-data");
            auto res = co_await client->Request(req);
            CheckTrue(res._errCode == Status::Success
                && (res.GetBody().find("name=\"file\"; filename=\"a.txt\"") != KERNEL_NS::LibString::npos)
                && (res.GetBody().find("file-data") != KERNEL_NS::LibString::npos)
                , "client builds multipart form data");
        }
        {
            // 服务端解压 gzip 请求体
            auto *req = KERNEL_NS::HttpPost::NewThreadLocal_HttpPost("/echo");
            req->SetHeader("Content-Encoding", "gzip");
            req->SetBody(GzipEncodeForTest("gzip-req-body"));
            auto res = co_await client->Request(req);
            CheckTrue(res._errCode == Status::Success && res.GetBody() == "gzip-req-body", "server inflates gzip request body");
        }
        {
            // keep-alive 池: 连续请求复用同一会话
            const Int32 beforeReuse = client->GetReusedSessionCountForTest();
            for(Int32 idx = 0; idx < 3; ++idx)
            {
                auto res = co_await client->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/hello"));
                CheckTrue(res._errCode == Status::Success && res.GetBody() == "hello", "keep-alive pooled request");
            }
            CheckTrue(client->GetReusedSessionCountForTest() > beforeReuse, "keep-alive reuses pooled session");
        }
        {
            // keep-alive 池空闲超时回收
            auto poolClient = KERNEL_NS::HttpClientFactory::Create(pollerMgr, "http://127.0.0.1:18080");
            poolClient->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(2));
            poolClient->SetPoolIdleTimeout(100);
            poolClient->Init();
            auto res = co_await poolClient->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/hello"));
            CheckTrue(res._errCode == Status::Success, "pooled client request");
            for(Int32 idx = 0; idx < 40 && poolClient->GetPooledSessionCountForTest() > 0; ++idx)
                co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(20));
            CheckTrue(poolClient->GetPooledSessionCountForTest() == 0, "pool idle timeout closes session");
        }
        {
            // RFC3986 query 编码: 服务端拿到的 query 应为 %20/%26 编码
            auto *req = KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/query");
            req->AddQueryParamRfc3986("q", "a b&c");
            auto res = co_await client->Request(req);
            CheckTrue(res._errCode == Status::Success && res.GetBody() == "q=a%20b%26c", "request uses rfc3986 query encoding");
        }
        {
            // A10: 客户端反复创建/析构, 析构走延迟释放, 不应崩溃
            bool allOk = true;
            for(Int32 idx = 0; idx < 16; ++idx)
            {
                auto tempClient = KERNEL_NS::HttpClientFactory::Create(pollerMgr, "http://127.0.0.1:18080");
                tempClient->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(2));
                if(tempClient->Init() != Status::Success)
                {
                    allOk = false;
                    break;
                }

                auto res = co_await tempClient->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/hello"));
                if(res._errCode != Status::Success)
                    allOk = false;
            }
            CheckTrue(allOk, "client create/destroy stress keeps requests working");
        }
        {
            // 前缀路由 + 最长匹配
            auto res1 = co_await client->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/static/x"));
            auto res2 = co_await client->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/static/api/y"));
            CheckTrue(res1._errCode == Status::Success && res1.GetBody() == "static"
                && res2._errCode == Status::Success && res2.GetBody() == "api"
                , "prefix route matches longest prefix");
        }
        {
            // 307 保留方法与 body
            auto *req = KERNEL_NS::HttpPost::NewThreadLocal_HttpPost("/redir307");
            req->SetBody("keep-body");
            auto res = co_await client->Request(req);
            CheckTrue(res._errCode == Status::Success && res.GetBody() == "keep-body", "307 redirect keeps post body");
        }
        {
            // 服务端 keep-alive 空闲回收(100ms): 客户端池里的会话应被服务端关掉
            server->SetIdleTimeout(100);
            {
                auto idleClient = KERNEL_NS::HttpClientFactory::Create(pollerMgr, "http://127.0.0.1:18080");
                idleClient->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(2));
                idleClient->SetPoolIdleTimeout(60000);
                idleClient->Init();
                auto res = co_await idleClient->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/hello"));
                CheckTrue(res._errCode == Status::Success, "server idle timeout request ok");

                for(Int32 idx = 0; idx < 40 && idleClient->GetPooledSessionCountForTest() > 0; ++idx)
                    co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(20));

                CheckTrue(idleClient->GetPooledSessionCountForTest() == 0, "server idle timeout closes keep-alive session");
            }
            server->SetIdleTimeout(75000);
        }
        {
            // 会话上限: 独立 server, 上限 1, 第二个连接应被拒
            auto limitServer = KERNEL_NS::HttpServerFactory().Create()->CastTo<KERNEL_NS::IHttpServer>();
            limitServer->SetPollerMgr(pollerMgr);
            limitServer->SetPoller(owner);
            limitServer->SetMaxSessionCount(1);
            Int32 limitErr = limitServer->Init();
            if(limitErr == Status::Success)
                limitErr = limitServer->Start();

            bool secondRejected = false;
            if(limitErr == Status::Success)
            {
                auto listen = co_await limitServer->AddListen("http://127.0.0.1:18083");
                if(listen._errCode == Status::Success)
                {
                    sockaddr_in addr = {};
                    addr.sin_family = AF_INET;
                    addr.sin_port = htons(18083);
                    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

                    SOCKET firstSock = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
                    SOCKET secondSock = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
                    if((firstSock != INVALID_SOCKET) && (secondSock != INVALID_SOCKET)
                        && (::connect(firstSock, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0))
                    {
                        const char partialReq[] = "GET /x HTTP/1.1\r\nHost:x\r\n";
                        ::send(firstSock, partialReq, static_cast<Int32>(sizeof(partialReq) - 1), 0);
                        co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(50));

                        if(::connect(secondSock, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0)
                        {
#if CRYSTAL_TARGET_PLATFORM_WINDOWS
                            const DWORD recvTimeoutMs = 300;
                            setsockopt(secondSock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&recvTimeoutMs), sizeof(recvTimeoutMs));
#else
                            timeval recvTimeout = {};
                            recvTimeout.tv_usec = 300 * 1000;
                            setsockopt(secondSock, SOL_SOCKET, SO_RCVTIMEO, &recvTimeout, sizeof(recvTimeout));
#endif
                            for(Int32 idx = 0; idx < 10 && !secondRejected; ++idx)
                            {
                                char buffer[64];
                                const Int32 bytes = ::recv(secondSock, buffer, static_cast<Int32>(sizeof(buffer)), 0);
                                if(bytes <= 0)
                                    secondRejected = true;
                            }
                        }
                        else
                        {
                            // 直接连不上也算被拒
                            secondRejected = true;
                        }
                    }

#if CRYSTAL_TARGET_PLATFORM_WINDOWS
                    if(firstSock != INVALID_SOCKET) closesocket(firstSock);
                    if(secondSock != INVALID_SOCKET) closesocket(secondSock);
#else
                    if(firstSock != INVALID_SOCKET) ::close(firstSock);
                    if(secondSock != INVALID_SOCKET) ::close(secondSock);
#endif
                }
            }

            CheckTrue(secondRejected, "max session count rejects extra session");

            limitServer->Shutdown();
            for(Int32 idx = 0; idx < 200 && !limitServer->IsReadyExit(); ++idx)
                co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(5));
            limitServer->Release();
        }
        {
            // handler 超时 → 504
            server->SetHandlerTimeout(50);
            auto res = co_await client->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/hang"));
            CheckTrue(res._errCode == Status::Success && res.GetStatusCode() == 504, "handler timeout returns 504");
            server->SetHandlerTimeout(0);
        }
        {
            // TLS 畸形请求 → 握手后仍能收到 400
            KERNEL_NS::LibString tlsResponse;
            CheckTrue(TlsRawBadRequest(18443, tlsResponse), "tls malformed request gets 400 before close");
        }
        {
            // 请求在途超时后立刻析构 client, 不应崩溃, 且不影响其它 client
            {
                auto inflight = KERNEL_NS::HttpClientFactory::Create(pollerMgr, "http://127.0.0.1:18080");
                inflight->SetTimeout(KERNEL_NS::TimeSlice::FromMilliSeconds(50));
                inflight->SetKeepAlivePool(false);
                inflight->Init();
                auto res = co_await inflight->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/slow"));
                CheckTrue(res._errCode != Status::Success, "inflight request times out before destroy");
            }
            co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(300));
            auto res = co_await client->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/hello"));
            CheckTrue(res._errCode == Status::Success && res.GetBody() == "hello", "client destroyed during inflight request keeps others working");
        }
        {
            auto untrusted = KERNEL_NS::HttpClientFactory::Create(pollerMgr, "https://127.0.0.1:18443");
            untrusted->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(2));
            untrusted->Init();
            auto res = co_await untrusted->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/hello"));
            CheckTrue(res._errCode != Status::Success, "https untrusted certificate wakes handshake waiter");
        }
        {
            auto https = KERNEL_NS::HttpClientFactory::Create(pollerMgr, "https://127.0.0.1:18443");
            https->SetTlsVerifyPeer(true, certFile);
            https->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(5));
            https->Init();
            auto res = co_await https->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/hello"));
            CheckTrue(res._errCode == Status::Success && res.GetBody() == "hello", "https trusted CA and hostname verification");

            auto httpTask = client->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/slow"));
            auto httpsTask = https->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/hello"));
            auto httpsMixedRes = co_await httpsTask;
            auto httpMixedRes = co_await httpTask;
            CheckTrue(httpsMixedRes._errCode == Status::Success && httpsMixedRes.GetBody() == "hello"
                && httpMixedRes._errCode == Status::Success && httpMixedRes.GetBody() == "slow"
                , "shared stack isolates concurrent http and https sessions");
        }
        {
            // 客户端析构会释放 bridge 与 tls 上下文, 这里只验证"请求完成后析构"不会崩
            auto closing = KERNEL_NS::HttpClientFactory::Create(pollerMgr, "http://127.0.0.1:18080");
            closing->Init();
            auto closingRes = co_await closing->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/slow"));
            CheckTrue(closingRes._errCode == Status::Success, "client release after awaited request");
        }

        // 慢请求保持连接, 后面的 /large 用例依赖服务端还有活跃会话
        auto slowRes = co_await client->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/slow"));
        CheckTrue(slowRes._errCode == Status::Success, "slow request before large response case");

        bool pendingResponseReady = false;
        SOCKET largeSock = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        do
        {
            if(largeSock == INVALID_SOCKET)
                break;
            sockaddr_in addr = {};
            addr.sin_family = AF_INET;
            addr.sin_port = htons(18080);
            inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
            if(::connect(largeSock, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0)
                break;
            int recvBuffer = 1024;
            setsockopt(largeSock, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char *>(&recvBuffer), sizeof(recvBuffer));
            const char request[] = "GET /large HTTP/1.1\r\nHost:127.0.0.1\r\nConnection:keep-alive\r\n\r\n";
            if(::send(largeSock, request, static_cast<Int32>(sizeof(request) - 1), 0) != static_cast<Int32>(sizeof(request) - 1))
                break;
            for(Int32 idx = 0; idx < 100 && !largeStarted.load(std::memory_order_acquire); ++idx)
                co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(10));
            pendingResponseReady = largeStarted.load(std::memory_order_acquire);
        } while(false);
        CheckTrue(pendingResponseReady, "large response started before service shutdown");
        co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(20));
        const Int32 forceBefore = KERNEL_NS::HttpSessionBridge::GetForceCloseCountForTest();
        server->Shutdown();
        // 外部必须等 IsReadyExit 为真后才能 Release, 否则会话仍在 I/O 线程使用 server/bridge/tls 上下文
        for(Int32 idx = 0; idx < 400 && !server->IsReadyExit(); ++idx)
            co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(5));
        CheckTrue(server->IsReadyExit(), "server ready exit after all sessions closed");
#if CRYSTAL_TARGET_PLATFORM_NON_WINDOWS
        CheckTrue(KERNEL_NS::HttpSessionBridge::GetForceCloseCountForTest() > forceBefore, "expired pending epoll session enters forced close path");
#else
        (void)forceBefore;
#endif
        server->Release();
        if(largeSock != INVALID_SOCKET)
        {
#if CRYSTAL_TARGET_PLATFORM_WINDOWS
            closesocket(largeSock);
#else
            ::close(largeSock);
#endif
        }
        co_return;
    }
}

void TestHttp::Run()
{
    std::printf("========== OptionComp/Http test begin ==========\n");
    s_failCount = 0;
    RunParserTests();

    auto *thread = new KERNEL_NS::LibEventLoopThread([]() {}, "TestHttpCaller");
    thread->Start();
    KERNEL_NS::Poller *poller = NULL;
    for(Int32 idx = 0; idx < 10000 && !poller; ++idx)
    {
        poller = thread->GetPollerNoAsync();
        if(!poller)
            KERNEL_NS::SystemUtil::ThreadSleep(1);
    }

    std::atomic_bool done{false};
    if(poller)
    {
        poller->Push([&done, poller]()
        {
            KERNEL_NS::SocketUtil::InitSocketEnv();
            auto *factory = KERNEL_NS::PollerMgrFactory::FactoryCreate();
            auto *pollerMgr = factory->Create()->CastTo<KERNEL_NS::IPollerMgr>();
            factory->Release();
            KERNEL_NS::NetConfig netConfig;
            netConfig.Linker.Count = 1;
            netConfig.DataTransfer.Count = 2;
            netConfig.MaxSendBytesPerFrame = 1024;
            pollerMgr->SetConfig(netConfig);
            Int32 err = pollerMgr->OnCreated();
            if(err == Status::Success)
                err = pollerMgr->Init();
            if(err == Status::Success)
                err = pollerMgr->Start();
            if(err != Status::Success)
            {
                CheckTrue(false, "create external test poller manager");
                pollerMgr->Release();
                done.store(true, std::memory_order_release);
                return;
            }

            KERNEL_NS::RunRightNow([poller, pollerMgr, &done]() -> KERNEL_NS::CoTask<void>
            {
                co_await RunNetworkTests(poller, pollerMgr);
                co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(5200));
                // CheckTrue(KERNEL_NS::HttpRuntime::GetLiveCountForTest() == 0, "all http runtimes release before external network teardown");
                pollerMgr->WillClose();
                pollerMgr->Close();
                pollerMgr->Release();
                done.store(true, std::memory_order_release);
            });
        });
    }
    else
    {
        CheckTrue(false, "create test caller poller");
        done.store(true, std::memory_order_release);
    }

    for(Int32 idx = 0; idx < 60000 && !done.load(std::memory_order_acquire); ++idx)
        KERNEL_NS::SystemUtil::ThreadSleep(1);
    CheckTrue(done.load(std::memory_order_acquire), "network tests completed before timeout");

    thread->Close();
    thread->Release();
    std::printf("========== OptionComp/Http test end, fail:%d ==========\n", s_failCount);
}
