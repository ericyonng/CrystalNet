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
 * Description: OptionComp/Http协议、协程、即发即弃、Keep-Alive及HTTPS回环测试
*/

#include <pch.h>
#include "TestHttp.h"
#include <OptionComp/Http/Http.h>
#include <OptionComp/Http/Impl/HttpParser.h>
#include <kernel/comp/Coroutines/Runner.h>
#include <kernel/comp/Coroutines/CoDelay.h>
#include <kernel/comp/thread/LibEventLoopThread.h>
#include <kernel/comp/Utils/SystemUtil.h>
#include <openssl/evp.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>
#include <atomic>
#include <cstdio>
#include <string>
#include <vector>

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
        FILE *exists = std::fopen(certFile, "rb");
        if(exists)
        {
            std::fclose(exists);
            return true;
        }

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

    static KERNEL_NS::CoTask<void> RunNetworkTests()
    {
        std::atomic<Int32> fireCount{0};
        const char certFile[] = "test_http_v2_cert.pem";
        const char keyFile[] = "test_http_v2_key.pem";
        CheckTrue(GenSelfSignedCert(certFile, keyFile), "https generate self-signed certificate");

        auto *server = new KERNEL_NS::HttpService();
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

        auto listen1 = co_await server->AddListen("http://127.0.0.1:18080");
        auto listen2 = co_await server->AddListen("http://127.0.0.1:18081");
        auto listen3 = co_await server->AddListen("https://127.0.0.1:18443");
        CheckTrue(listen1._errCode == Status::Success, "server listen first http port");
        CheckTrue(listen2._errCode == Status::Success, "server listen second http port");
        CheckTrue(listen3._errCode == Status::Success, "server listen https port");
        if((listen1._errCode != Status::Success) || (listen2._errCode != Status::Success) || (listen3._errCode != Status::Success))
        {
            server->Shutdown();
            CRYSTAL_DELETE(server);
            co_return;
        }

        auto *client = new KERNEL_NS::HttpClient("http://127.0.0.1:18080");
        client->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(3));
        {
            auto res = co_await client->Request(new KERNEL_NS::HttpGet("/hello"));
            CheckTrue(res._errCode == Status::Success && res.GetStatusCode() == 200 && res.GetBody() == "hello", "coroutine http get");
        }
        {
            auto *req = new KERNEL_NS::HttpPost("/echo");
            req->AddParam("name", "crystal net");
            req->AddParam("value", "a&b=1");
            auto res = co_await client->Request(req);
            CheckTrue(res._errCode == Status::Success && res.GetBody() == "name=crystal+net&value=a%26b%3D1", "coroutine http post form encoding");
        }
        {
            auto *req = new KERNEL_NS::HttpPost("/echo");
            req->SetHeader("Content-Type", "text/plain");
            req->SetBody("raw-post-body");
            auto res = co_await client->Request(req);
            CheckTrue(res._errCode == Status::Success && res.GetBody() == "raw-post-body", "coroutine http post raw body");
        }
        {
            auto res = co_await client->Request(new KERNEL_NS::HttpGet("/not-exist"));
            CheckTrue(res._errCode == Status::Success && res.GetStatusCode() == 404, "http status differs from transport error");
        }
        {
            auto res = co_await client->Request(new KERNEL_NS::HttpGet("/chunked"));
            CheckTrue(res._errCode == Status::Success && res.GetBody() == "chunked-response", "http chunked response");
        }
        {
            auto *second = new KERNEL_NS::HttpClient("http://127.0.0.1:18081");
            auto res = co_await second->Request(new KERNEL_NS::HttpGet("/hello"));
            CheckTrue(res._errCode == Status::Success && res.GetBody() == "hello", "server multiple http listeners");
            second->Shutdown();
            CRYSTAL_DELETE(second);
        }

        client->Request(new KERNEL_NS::HttpPost("/fire"));
        co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(300));
        CheckTrue(fireCount.load(std::memory_order_acquire) == 1, "fire-and-forget request continues without co_await");

        {
            std::vector<KERNEL_NS::CoTask<KERNEL_NS::HttpResult>> tasks;
            for(Int32 idx = 0; idx < 12; ++idx)
                tasks.push_back(client->Request(new KERNEL_NS::HttpGet("/hello")));
            bool allOk = true;
            for(auto &task : tasks)
            {
                auto res = co_await task;
                allOk = allOk && (res._errCode == Status::Success) && (res.GetBody() == "hello");
            }
            CheckTrue(allOk, "concurrent short-connection requests");
        }

        client->SetTimeout(KERNEL_NS::TimeSlice::FromMilliSeconds(50));
        {
            auto res = co_await client->Request(new KERNEL_NS::HttpGet("/slow"));
            CheckTrue(res._errCode != Status::Success, "request total timeout");
        }
        co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(300));
        client->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(3));
        CheckTrue(TestKeepAlivePipeline(), "server keep-alive and pipelined response order");

        {
            auto *bad = new KERNEL_NS::HttpClient("http://127.0.0.1:65534");
            bad->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(3));
            auto res = co_await bad->Request(new KERNEL_NS::HttpGet("/"));
            CheckTrue(res._errCode != Status::Success, "client connection failure result");
            bad->Shutdown();
            CRYSTAL_DELETE(bad);
        }
        {
            auto *https = new KERNEL_NS::HttpClient("https://127.0.0.1:18443");
            https->SetTlsVerifyPeer(true, certFile);
            https->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(5));
            auto res = co_await https->Request(new KERNEL_NS::HttpGet("/hello"));
            CheckTrue(res._errCode == Status::Success && res.GetBody() == "hello", "https trusted CA and hostname verification");
            https->Shutdown();
            CRYSTAL_DELETE(https);
        }

        client->Shutdown();
        CRYSTAL_DELETE(client);
        server->Shutdown();
        CRYSTAL_DELETE(server);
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
        poller->Push([&done]()
        {
            KERNEL_NS::RunRightNow([&done]() -> KERNEL_NS::CoTask<void>
            {
                co_await RunNetworkTests();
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
