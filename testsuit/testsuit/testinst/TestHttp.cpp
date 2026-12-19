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
#include <kernel/comp/LibTime.h>
#include <OptionComp/Http/Impl/HttpTlsContext.h>
#include <OptionComp/Http/Impl/HttpParser.h>
#include <OptionComp/Http/Impl/HttpProtocolStack.h>
#include <OptionComp/Http/Impl/HttpClient.h>
#include <OptionComp/Http/Impl/HttpSessionStateComp.h>
#include <OptionComp/Http/Impl/SessionStateImpl.h>
#include <OptionComp/Http/HttpRawCoder.h>
#include <kernel/comp/NetEngine/LibPacket.h>
#include <kernel/comp/NetEngine/Poller/impl/Session/LibSession.h>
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
#include <OptionComp/Http/Impl/HttpGzip.h>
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
#include <sys/select.h>
#include <fcntl.h>
#include <unistd.h>
#endif

namespace
{
    static SOCKET ConnectTestTcp(UInt16 port)
    {
        SOCKET sock = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if(sock == INVALID_SOCKET)
            return INVALID_SOCKET;

        sockaddr_in addr = {};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        const Int32 connectRet = ::connect(sock, reinterpret_cast<sockaddr *>(&addr), sizeof(addr));
        if(connectRet != 0)
        {
#if CRYSTAL_TARGET_PLATFORM_WINDOWS
            const Int32 connectErr = ::WSAGetLastError();
            std::printf("[CONNDBG] port=%hu sock=%llu ret=%d err=%d\n"
                , static_cast<unsigned short>(port), static_cast<unsigned long long>(sock), connectRet, connectErr);
            closesocket(sock);
#else
            std::printf("[CONNDBG] port=%hu sock=%llu ret=%d err=%d\n"
                , static_cast<unsigned short>(port), static_cast<unsigned long long>(sock), connectRet, errno);
            ::close(sock);
#endif
            return INVALID_SOCKET;
        }
        std::printf("[CONNDBG] ok port=%hu sock=%llu\n", static_cast<unsigned short>(port), static_cast<unsigned long long>(sock));

#if CRYSTAL_TARGET_PLATFORM_WINDOWS
        const DWORD recvTimeoutMs = 300;
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&recvTimeoutMs), sizeof(recvTimeoutMs));
#else
        timeval recvTimeout = {};
        recvTimeout.tv_usec = 300 * 1000;
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &recvTimeout, sizeof(recvTimeout));
#endif
        return sock;
    }

    static void CloseTestTcp(SOCKET sock)
    {
#if CRYSTAL_TARGET_PLATFORM_WINDOWS
        closesocket(sock);
#else
        ::close(sock);
#endif
    }

    static void SetTestSocketNonBlock(SOCKET sock)
    {
#if CRYSTAL_TARGET_PLATFORM_WINDOWS
        u_long nonBlock = 1;
        ioctlsocket(sock, FIONBIO, &nonBlock);
#else
        fcntl(sock, F_SETFL, fcntl(sock, F_GETFL, 0) | O_NONBLOCK);
#endif
    }

    // 非阻塞等待已有 socket: closeOnly=true 只接受对端关闭; 否则读取到 needle 才成功
    static KERNEL_NS::CoTask<bool> PollTestSocket(SOCKET sock, KERNEL_NS::LibString &response
        , const char *needle, bool closeOnly, Int32 maxWaitMs)
    {
        const Int64 deadlineMs = KERNEL_NS::LibTime::NowMilliTimestamp() + maxWaitMs;
        while(KERNEL_NS::LibTime::NowMilliTimestamp() < deadlineMs)
        {
            char buffer[4096];
            const Int32 bytes = ::recv(sock, buffer, static_cast<Int32>(sizeof(buffer)), 0);
            if(bytes == 0)
                co_return closeOnly;
            if(bytes > 0)
            {
                if(!closeOnly && needle)
                {
                    response.AppendData(buffer, bytes);
                    if(response.find(needle) != KERNEL_NS::LibString::npos)
                        co_return true;
                }
            }
            else
            {
#if CRYSTAL_TARGET_PLATFORM_WINDOWS
                const Int32 recvErr = ::WSAGetLastError();
                const bool wouldBlock = (recvErr == WSAEWOULDBLOCK);
#else
                const bool wouldBlock = (errno == EAGAIN) || (errno == EWOULDBLOCK) || (errno == EINTR);
#endif
                if(!wouldBlock)
                    co_return closeOnly;
            }
            co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(10));
        }
        co_return false;
    }

    // 解析 application/x-www-form-urlencoded 或 query string: 返回 "k1=v1;k2=v2;"
    static KERNEL_NS::LibString ParseUrlEncodedFields(const KERNEL_NS::LibString &encoded)
    {
        KERNEL_NS::LibString out;
        UInt64 pos = 0;
        while(pos < encoded.size())
        {
            const auto ampPos = encoded.find('&', pos);
            const KERNEL_NS::LibString pair = (ampPos == KERNEL_NS::LibString::npos)
                ? encoded.substr(pos) : encoded.substr(pos, ampPos - pos);
            pos = (ampPos == KERNEL_NS::LibString::npos) ? encoded.size() : (ampPos + 1);
            if(pair.empty())
                continue;

            const auto eqPos = pair.find('=');
            const KERNEL_NS::LibString rawKey = (eqPos == KERNEL_NS::LibString::npos) ? pair : KERNEL_NS::LibString(pair.substr(0, eqPos));
            const KERNEL_NS::LibString rawVal = (eqPos == KERNEL_NS::LibString::npos) ? KERNEL_NS::LibString() : KERNEL_NS::LibString(pair.substr(eqPos + 1));
            out.AppendFormat("%s=%s;"
                , KERNEL_NS::HttpUriEncode::Decode(rawKey, true).c_str()
                , KERNEL_NS::HttpUriEncode::Decode(rawVal, true).c_str());
        }
        return out;
    }

    // 裸 socket 发一段请求, 读到出现 needle 或超时为止
    static bool RawExchange(UInt16 port, const KERNEL_NS::LibString &request, KERNEL_NS::LibString &response, const char *needle)
    {
        SOCKET sock = ConnectTestTcp(port);
        if(sock == INVALID_SOCKET)
        {
#if CRYSTAL_TARGET_PLATFORM_WINDOWS
            response.AppendFormat("[connect fail err=%d]", ::WSAGetLastError());
#else
            response.AppendFormat("[connect fail err=%d]", errno);
#endif
            return false;
        }

        UInt64 sent = 0;
        while(sent < request.size())
        {
            const Int32 bytes = ::send(sock, request.data() + sent, static_cast<Int32>(request.size() - sent), 0);
            if(bytes <= 0)
            {
#if CRYSTAL_TARGET_PLATFORM_WINDOWS
                response.AppendFormat("[send=%d err=%d]", bytes, ::WSAGetLastError());
#else
                response.AppendFormat("[send=%d err=%d]", bytes, errno);
#endif
                break;
            }
            sent += static_cast<UInt64>(bytes);
        }

        bool found = false;
        for(Int32 idx = 0; idx < 25 && !found; ++idx)
        {
            char buffer[4096];
            const Int32 bytes = ::recv(sock, buffer, static_cast<Int32>(sizeof(buffer)), 0);
            if(bytes <= 0)
                break;
            response.AppendData(buffer, bytes);
            if(response.find(needle) != KERNEL_NS::LibString::npos)
                found = true;
        }

        CloseTestTcp(sock);
        if(!found)
            std::printf("[RAWDIAG] sent=%llu response=%s\n", static_cast<unsigned long long>(sent), response.c_str());
        return found;
    }

    static KERNEL_NS::CoTask<bool> RawExchangeAsync(UInt16 port, const KERNEL_NS::LibString &request
        , KERNEL_NS::LibString &response, const char *needle, bool waitForClose = false)
    {
        SOCKET sock = ConnectTestTcp(port);
        if(sock == INVALID_SOCKET)
            co_return false;
#if CRYSTAL_TARGET_PLATFORM_WINDOWS
        u_long nonBlock = 1;
        ioctlsocket(sock, FIONBIO, &nonBlock);
#else
        fcntl(sock, F_SETFL, fcntl(sock, F_GETFL, 0) | O_NONBLOCK);
#endif
        UInt64 sent = 0;
        while(sent < request.size())
        {
            const Int32 bytes = ::send(sock, request.data() + sent, static_cast<Int32>(request.size() - sent), 0);
            if(bytes <= 0)
                break;
            sent += static_cast<UInt64>(bytes);
        }

        bool found = false;
        bool peerClosed = false;
        for(Int32 idx = 0; idx < 100 && (!found || (waitForClose && !peerClosed)); ++idx)
        {
            char buffer[4096];
            const Int32 bytes = ::recv(sock, buffer, static_cast<Int32>(sizeof(buffer)), 0);
            if(bytes > 0)
            {
                response.AppendData(buffer, bytes);
                found = response.find(needle) != KERNEL_NS::LibString::npos;
                if(found && !waitForClose)
                    break;
            }
            else if(bytes == 0)
            {
                peerClosed = true;
                break;
            }
            else
            {
                // 非阻塞模式下 EAGAIN 才是继续等待; FIN/RST 等其他结果都说明连接已结束
#if CRYSTAL_TARGET_PLATFORM_WINDOWS
                if(::WSAGetLastError() != WSAEWOULDBLOCK)
#else
                if((errno != EAGAIN) && (errno != EWOULDBLOCK))
#endif
                {
                    peerClosed = true;
                    break;
                }
            }
            co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(10));
        }
        CloseTestTcp(sock);
        const bool exchanged = found && (!waitForClose || peerClosed);
        if(!exchanged)
            std::printf("[RAWASYNCDIAG] sent=%llu found:%d peerClosed:%d response=%s\n"
                , static_cast<unsigned long long>(sent), found ? 1 : 0, peerClosed ? 1 : 0, response.c_str());
        co_return exchanged;
    }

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

    /*
     * 裸 TLS 客户端握手后只发送 close_notify, 在测试线程内保持 TCP 连接以隔离服务端 half-close 行为
     * @param port 被测服务端端口, 仅连接 127.0.0.1
     * @param closeSent 成功发出 close_notify 后置位, 由 owner 线程读取
     * @param releaseClient owner 完成观察后置位, 通知本函数关闭 TCP 并退出; 内部有 3 秒兜底
     * @return true 表示已完成握手并发出 close_notify, 其他情况为连接或握手失败
     */
    static bool RunTlsCloseNotifyClient(UInt16 port, std::atomic_bool *closeSent, std::atomic_bool *releaseClient)
    {
        SOCKET sock = ConnectTestTcp(port);
        if(sock == INVALID_SOCKET)
            return false;

        SSL_CTX *ctx = SSL_CTX_new(TLS_client_method());
        SSL *ssl = ctx ? SSL_new(ctx) : NULL;
        bool ok = false;
        if(ssl)
        {
            SSL_CTX_set_verify(ctx, SSL_VERIFY_NONE, NULL);
            SSL_set_fd(ssl, static_cast<Int32>(sock));
            if(SSL_connect(ssl) == 1)
            {
                // 首次 SSL_shutdown 只发送本端 close_notify; 不关闭 TCP, 也不等待对端通知
                ok = SSL_shutdown(ssl) >= 0;
                if(ok)
                    closeSent->store(true, std::memory_order_release);
                for(Int32 idx = 0; (idx < 3000) && !releaseClient->load(std::memory_order_acquire); ++idx)
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }

        if(ssl)
            SSL_free(ssl);
        if(ctx)
            SSL_CTX_free(ctx);
        CloseTestTcp(sock);
        return ok;
    }

    static KERNEL_NS::LibString GzipEncodeForTest(const KERNEL_NS::LibString &plain)
    {
        KERNEL_NS::LibString encoded;
        KERNEL_NS::HttpGzip::Compress(plain, encoded);
        return encoded;
    }

    static bool RunRawTlsEofServer(UInt16 port, const char *certFile, const char *keyFile
        , const KERNEL_NS::LibString &body, bool closeNotify, std::atomic_bool *listenReady)
    {
        SOCKET listener = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if(listener == INVALID_SOCKET)
            return false;
        const int reuse = 1;
        setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char *>(&reuse), sizeof(reuse));
        sockaddr_in addr = {};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        if((::bind(listener, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0)
            || (::listen(listener, 1) != 0))
        {
            CloseTestTcp(listener);
            return false;
        }
        listenReady->store(true, std::memory_order_release);
        SOCKET client = ::accept(listener, NULL, NULL);
        if(client == INVALID_SOCKET)
        {
            CloseTestTcp(listener);
            return false;
        }

        bool ok = false;
        SSL_CTX *ctx = SSL_CTX_new(TLS_server_method());
        SSL *ssl = NULL;
        if(ctx && (SSL_CTX_use_certificate_chain_file(ctx, certFile) == 1)
            && (SSL_CTX_use_PrivateKey_file(ctx, keyFile, SSL_FILETYPE_PEM) == 1))
        {
            ssl = SSL_new(ctx);
        }
        if(ssl)
        {
            SSL_set_fd(ssl, static_cast<Int32>(client));
            if(SSL_accept(ssl) == 1)
            {
                char buffer[2048];
                (void)SSL_read(ssl, buffer, static_cast<Int32>(sizeof(buffer)));
                if(SSL_write(ssl, body.data(), static_cast<Int32>(body.size())) == static_cast<Int32>(body.size()))
                {
                    if(closeNotify)
                        (void)SSL_shutdown(ssl);
                    ok = true;
                }
            }
        }
        if(ssl)
            SSL_free(ssl);
        if(ctx)
            SSL_CTX_free(ctx);
        CloseTestTcp(client);
        CloseTestTcp(listener);
        return ok;
    }

    /*
     * 向裸 socket 写完全部测试字节
     * @param sock 已连接的 TCP socket, 由调用方持有并关闭
     * @param data 待发送字节起点, 调用期间保持有效
     * @param len 待发送字节数, 0 表示无需发送
     * @return true 表示全部写出, false 表示连接或发送失败
     */
    static bool WriteRawAll(SOCKET sock, const char *data, UInt64 len)
    {
        UInt64 sent = 0;
        while(sent < len)
        {
            const Int32 bytes = ::send(sock, data + sent, static_cast<Int32>(len - sent), 0);
            if(bytes <= 0)
                return false;
            sent += static_cast<UInt64>(bytes);
        }
        return true;
    }

    /*
     * 校验大响应之后紧跟完整的畸形请求错误响应, 防止CloseAfterFlush截断同流数据
     * @param response 裸TCP或TLS解密后收到的全部字节, 必须包含8MB的/too-large响应及其后的400响应
     * @return true表示首个200响应长度和内容完整, 且其后精确匹配400空Body响应; false表示截断、乱序或内容不符
     */
    static bool ValidateLargeResponseThenBadRequest(const KERNEL_NS::LibString &response)
    {
        static constexpr UInt64 bodyBytes = 8 * 1024 * 1024;
        static const char expectedBadRequest[] = "HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        const auto firstHeadEnd = response.find("\r\n\r\n");
        if((firstHeadEnd == KERNEL_NS::LibString::npos)
            || (response.find("Content-Length: 8388608") == KERNEL_NS::LibString::npos))
            return false;

        const UInt64 secondBegin = firstHeadEnd + 4 + bodyBytes;
        if((response.size() <= secondBegin)
            || ((response.size() - secondBegin) != (sizeof(expectedBadRequest) - 1)))
            return false;
        if((response[firstHeadEnd + 4] != 'B') || (response[secondBegin - 1] != 'B'))
            return false;
        return response.compare(secondBegin, sizeof(expectedBadRequest) - 1, expectedBadRequest) == 0;
    }

    /*
     * 在明文大响应发送期间注入重复Content-Length, 验证错误响应和TCP关闭顺序
     * @param port 被测明文HTTP监听端口, 仅连接127.0.0.1
     * @param response 输出完整收发字节, 供长度与顺序校验, 函数开始时清空
     * @return true表示8MB响应和400均完整且对端随后正常EOF; false表示连接、发送、接收或内容校验失败
     */
    static bool RawLargeResponseThenBadRequest(UInt16 port, KERNEL_NS::LibString &response)
    {
        response.clear();
        SOCKET sock = ConnectTestTcp(port);
        if(sock == INVALID_SOCKET)
            return false;
#if CRYSTAL_TARGET_PLATFORM_WINDOWS
        const DWORD recvTimeoutMs = 3000;
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&recvTimeoutMs), sizeof(recvTimeoutMs));
#else
        timeval recvTimeout = {};
        recvTimeout.tv_sec = 3;
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &recvTimeout, sizeof(recvTimeout));
#endif

        bool peerClosed = false;
        do
        {
            // 1. 先让大响应进入异步发送, 不能只发送畸形请求而覆盖不到合并输出流窗口
            static const char firstRequest[] = "GET /too-large HTTP/1.1\r\nHost:x\r\nConnection: keep-alive\r\n\r\n";
            if(!WriteRawAll(sock, firstRequest, sizeof(firstRequest) - 1))
                break;
            while(response.size() < 64 * 1024)
            {
                char buffer[65536];
                const Int32 bytes = ::recv(sock, buffer, static_cast<Int32>(sizeof(buffer)), 0);
                if(bytes <= 0)
                    break;
                response.AppendData(buffer, bytes);
            }
            if(response.size() < 64 * 1024)
                break;

            // 2. 在前一响应尚未完成时触发400和CloseAfterFlush, 随后必须读到完整错误响应及EOF
            static const char badRequest[] = "POST /x HTTP/1.1\r\nHost:x\r\nContent-Length: 1\r\nContent-Length: 1\r\n\r\nA";
            if(!WriteRawAll(sock, badRequest, sizeof(badRequest) - 1))
                break;
            for(;;)
            {
                char buffer[65536];
                const Int32 bytes = ::recv(sock, buffer, static_cast<Int32>(sizeof(buffer)), 0);
                if(bytes == 0)
                {
                    peerClosed = true;
                    break;
                }
                if(bytes < 0)
                    break;
                response.AppendData(buffer, bytes);
            }
        } while(false);
        CloseTestTcp(sock);
        const bool ok = peerClosed && ValidateLargeResponseThenBadRequest(response);
        if(!ok)
            std::printf("[HTTP_CLOSE_PROBE] peerClosed:%d bytes:%llu\n", peerClosed ? 1 : 0, static_cast<unsigned long long>(response.size()));
        return ok;
    }

    /*
     * 在TLS大响应发送期间注入重复Content-Length, 验证400与close_notify均先于TCP关闭交付
     * @param port 被测HTTPS监听端口, 仅连接127.0.0.1并使用测试自签证书
     * @param response 输出TLS解密后的完整HTTP字节, 供长度与顺序校验, 函数开始时清空
     * @return true表示8MB响应和400均完整且收到对端close_notify; false表示握手、收发、关闭或内容校验失败
     */
    static bool TlsLargeResponseThenBadRequest(UInt16 port, KERNEL_NS::LibString &response)
    {
        response.clear();
        SOCKET sock = ConnectTestTcp(port);
        if(sock == INVALID_SOCKET)
            return false;
#if CRYSTAL_TARGET_PLATFORM_WINDOWS
        const DWORD recvTimeoutMs = 3000;
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&recvTimeoutMs), sizeof(recvTimeoutMs));
#else
        timeval recvTimeout = {};
        recvTimeout.tv_sec = 3;
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &recvTimeout, sizeof(recvTimeout));
#endif

        SSL_CTX *ctx = SSL_CTX_new(TLS_client_method());
        SSL *ssl = ctx ? SSL_new(ctx) : NULL;
        bool peerCloseNotify = false;
        if(ssl)
        {
            SSL_CTX_set_verify(ctx, SSL_VERIFY_NONE, NULL);
            SSL_set_fd(ssl, static_cast<Int32>(sock));
            do
            {
                if(SSL_connect(ssl) != 1)
                    break;

                // 1. TLS下同样先形成未完成的大响应, 避免错误响应抢在前一handler响应之前入队
                static const char firstRequest[] = "GET /too-large HTTP/1.1\r\nHost:x\r\nConnection: keep-alive\r\n\r\n";
                if(SSL_write(ssl, firstRequest, static_cast<Int32>(sizeof(firstRequest) - 1)) != static_cast<Int32>(sizeof(firstRequest) - 1))
                    break;
                while(response.size() < 64 * 1024)
                {
                    char buffer[65536];
                    const Int32 bytes = SSL_read(ssl, buffer, static_cast<Int32>(sizeof(buffer)));
                    if(bytes <= 0)
                        break;
                    response.AppendData(buffer, bytes);
                }
                if(response.size() < 64 * 1024)
                    break;

                // 2. 错误响应和close_notify都必须进入已排队密文之后, 收到ZERO_RETURN证明不是直接断TCP
                static const char badRequest[] = "POST /x HTTP/1.1\r\nHost:x\r\nContent-Length: 1\r\nContent-Length: 1\r\n\r\nA";
                if(SSL_write(ssl, badRequest, static_cast<Int32>(sizeof(badRequest) - 1)) != static_cast<Int32>(sizeof(badRequest) - 1))
                    break;
                for(;;)
                {
                    char buffer[65536];
                    const Int32 bytes = SSL_read(ssl, buffer, static_cast<Int32>(sizeof(buffer)));
                    if(bytes > 0)
                    {
                        response.AppendData(buffer, bytes);
                        continue;
                    }
                    peerCloseNotify = SSL_get_error(ssl, bytes) == SSL_ERROR_ZERO_RETURN;
                    break;
                }
            } while(false);
        }

        const bool ok = peerCloseNotify && ValidateLargeResponseThenBadRequest(response);
        if(!ok)
            std::printf("[HTTPS_CLOSE_PROBE] closeNotify:%d bytes:%llu\n", peerCloseNotify ? 1 : 0, static_cast<unsigned long long>(response.size()));
        if(ssl)
            SSL_free(ssl);
        if(ctx)
            SSL_CTX_free(ctx);
        CloseTestTcp(sock);
        return ok;
    }

    /*
     * 在独立线程驱动阻塞式裸TCP/TLS探针, 避免占用执行路由handler的owner Poller; 调用方必须co_await
     * @param useTls true执行HTTPS探针并校验close_notify, false执行明文HTTP探针并校验TCP EOF
     * @param port 被测监听端口, 仅连接127.0.0.1
     * @param response 输出探针收到的完整HTTP字节, 生命周期覆盖整个co_await及测试线程join
     * @return true表示对应协议的大响应、400和有序关闭全部通过; false表示任一步骤失败
     */
    static KERNEL_NS::CoTask<bool> RunLargeResponseCloseProbeAsync(bool useTls, UInt16 port, KERNEL_NS::LibString &response)
    {
        std::atomic_bool done{false};
        bool probeOk = false;
        std::thread worker([useTls, port, &response, &probeOk, &done]()
        {
            probeOk = useTls ? TlsLargeResponseThenBadRequest(port, response)
                : RawLargeResponseThenBadRequest(port, response);
            done.store(true, std::memory_order_release);
        });
        while(!done.load(std::memory_order_acquire))
            co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(10));
        worker.join();
        co_return probeOk;
    }

    /*
     * 将 memory BIO 中已生成的 TLS 密文全部写入对端
     * @param sock 当前 TLS 会话的 TCP socket, 由调用方持有
     * @param wbio SSL 输出 memory BIO, 仅读取并消费其中密文
     * @return true 表示当前密文全部排空, false 表示读取 BIO 或 socket 发送失败
     */
    static bool FlushTlsWbio(SOCKET sock, BIO *wbio)
    {
        char buffer[16384];
        for(;;)
        {
            const Int32 bytes = BIO_read(wbio, buffer, static_cast<Int32>(sizeof(buffer)));
            if(bytes <= 0)
                return true;
            if(!WriteRawAll(sock, buffer, static_cast<UInt64>(bytes)))
                return false;
        }
    }

    /*
     * 从 TCP 读取一段密文并写入 SSL 输入 memory BIO
     * @param sock 当前 TLS 会话的 TCP socket, 由调用方持有
     * @param rbio SSL 输入 memory BIO, 写入后由 OpenSSL 继续解析
     * @return true 表示一段密文成功送入 BIO, false 表示接收或 BIO 写入失败
     */
    static bool FeedTlsRbio(SOCKET sock, BIO *rbio)
    {
        char buffer[16384];
        const Int32 bytes = ::recv(sock, buffer, static_cast<Int32>(sizeof(buffer)), 0);
        return (bytes > 0) && (BIO_write(rbio, buffer, bytes) == bytes);
    }

    /*
     * 控制额外响应 TLS 记录只先到达 3 字节, 覆盖空闲后到达及与正常响应同批到达两种路径
     * @param port 本地监听端口, 仅绑定 127.0.0.1
     * @param certFile 测试服务端 PEM 证书路径, 由调用方保持有效
     * @param keyFile 测试服务端 PEM 私钥路径, 由调用方保持有效
     * @param prefixWithFirst true 表示正常响应与额外记录前缀同批发出, false 表示等正常响应交付后再发前缀
     * @param listenReady 监听建立后置位, 通知客户端开始请求
     * @param responseReceived 客户端确认正常 first 响应已交付后置位, prefixWithFirst=false 时用于同步
     * @param allowRemaining 客户端完成空闲期隔离检查后置位, 允许尝试发送剩余密文
     * @return true 表示正常响应和额外 TLS 记录前缀均成功发出, false 表示握手、读取或发送失败
     */
    static bool RunRawTlsPartialServer(UInt16 port, const char *certFile, const char *keyFile, bool prefixWithFirst
        , std::atomic_bool *listenReady, std::atomic_bool *responseReceived, std::atomic_bool *allowRemaining)
    {
        SOCKET listener = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if(listener == INVALID_SOCKET)
            return false;
        const int reuse = 1;
        setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char *>(&reuse), sizeof(reuse));
        sockaddr_in addr = {};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        if((::bind(listener, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0)
            || (::listen(listener, 1) != 0))
        {
            CloseTestTcp(listener);
            return false;
        }
        listenReady->store(true, std::memory_order_release);
        SOCKET client = ::accept(listener, NULL, NULL);
        CloseTestTcp(listener);
        if(client == INVALID_SOCKET)
            return false;
#if CRYSTAL_TARGET_PLATFORM_WINDOWS
        const DWORD recvTimeoutMs = 3000;
        setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&recvTimeoutMs), sizeof(recvTimeoutMs));
#else
        timeval recvTimeout = {};
        recvTimeout.tv_sec = 3;
        setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &recvTimeout, sizeof(recvTimeout));
#endif

        SSL_CTX *ctx = SSL_CTX_new(TLS_server_method());
        SSL *ssl = NULL;
        bool ok = false;
        do
        {
            if(!ctx || (SSL_CTX_use_certificate_chain_file(ctx, certFile) != 1)
                || (SSL_CTX_use_PrivateKey_file(ctx, keyFile, SSL_FILETYPE_PEM) != 1))
                break;
            ssl = SSL_new(ctx);
            BIO *rbio = BIO_new(BIO_s_mem());
            BIO *wbio = BIO_new(BIO_s_mem());
            if(!ssl || !rbio || !wbio)
            {
                if(rbio)
                    BIO_free(rbio);
                if(wbio)
                    BIO_free(wbio);
                break;
            }
            SSL_set_bio(ssl, rbio, wbio);
            SSL_set_accept_state(ssl);

            // 1. 用 socket 与 memory BIO 往返驱动握手, 后续才能精确控制每条 TLS 记录的 TCP 分片
            for(Int32 idx = 0; (idx < 100) && !ok; ++idx)
            {
                const Int32 ret = SSL_accept(ssl);
                if(!FlushTlsWbio(client, wbio))
                    break;
                if(ret == 1)
                {
                    ok = true;
                    break;
                }
                const Int32 sslErr = SSL_get_error(ssl, ret);
                if(sslErr == SSL_ERROR_WANT_READ)
                {
                    if(!FeedTlsRbio(client, rbio))
                        break;
                }
                else if(sslErr != SSL_ERROR_WANT_WRITE)
                {
                    break;
                }
            }
            if(!ok)
                break;

            // 2. 读取完整 HTTP 请求后再发送正常 first 响应, 不对请求内容做业务假设
            ok = false;
            std::string request;
            for(Int32 idx = 0; idx < 100; ++idx)
            {
                char plain[2048];
                const Int32 ret = SSL_read(ssl, plain, static_cast<Int32>(sizeof(plain)));
                if(ret > 0)
                {
                    request.append(plain, static_cast<size_t>(ret));
                    if(request.find("\r\n\r\n") != std::string::npos)
                    {
                        ok = true;
                        break;
                    }
                    continue;
                }
                if(!FlushTlsWbio(client, wbio))
                    break;
                const Int32 sslErr = SSL_get_error(ssl, ret);
                if(sslErr == SSL_ERROR_WANT_READ)
                {
                    if(!FeedTlsRbio(client, rbio))
                        break;
                }
                else if(sslErr != SSL_ERROR_WANT_WRITE)
                {
                    break;
                }
            }
            const KERNEL_NS::LibString first = "HTTP/1.1 200 OK\r\nContent-Length: 5\r\nConnection: keep-alive\r\n\r\nfirst";
            if(!ok || (SSL_write(ssl, first.data(), static_cast<Int32>(first.size())) != static_cast<Int32>(first.size())))
            {
                ok = false;
                break;
            }
            ok = false;
            UInt64 firstEncryptedBytes = 0;
            if(prefixWithFirst)
                // 同批模式先保留正常响应密文, 记录其边界后再生成额外响应, 不提前 Flush
                firstEncryptedBytes = BIO_ctrl_pending(wbio);
            else if(!FlushTlsWbio(client, wbio))
                break;

            // 3. 空闲模式等 first 交付; 同批模式直接生成额外记录并只发送 first 全文加其 3 字节前缀
            if(!prefixWithFirst)
            {
                for(Int32 idx = 0; (idx < 300) && !responseReceived->load(std::memory_order_acquire); ++idx)
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                if(!responseReceived->load(std::memory_order_acquire))
                    break;
            }
            const KERNEL_NS::LibString stale = "HTTP/1.1 200 OK\r\nContent-Length: 5\r\nConnection: keep-alive\r\n\r\nstale";
            if(SSL_write(ssl, stale.data(), static_cast<Int32>(stale.size())) != static_cast<Int32>(stale.size()))
                break;
            const UInt64 encryptedBytes = BIO_ctrl_pending(wbio);
            const UInt64 prefixBytes = firstEncryptedBytes + 3;
            if((firstEncryptedBytes == 0) && prefixWithFirst)
                break;
            if(encryptedBytes < prefixBytes)
                break;
            KERNEL_NS::LibString encrypted;
            encrypted.resize(encryptedBytes);
            if(BIO_read(wbio, encrypted.data(), static_cast<Int32>(encryptedBytes)) != static_cast<Int32>(encryptedBytes))
                break;
            if(!WriteRawAll(client, encrypted.data(), prefixBytes))
                break;
            ok = true;

            // 对端可能已按预期关闭, 剩余密文只作协议推进尝试, 发送结果不影响前缀隔离结论
            for(Int32 idx = 0; (idx < 300) && !allowRemaining->load(std::memory_order_acquire); ++idx)
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            if(allowRemaining->load(std::memory_order_acquire))
                (void)WriteRawAll(client, encrypted.data() + prefixBytes, encryptedBytes - prefixBytes);
        } while(false);

        if(ok)
        {
            char drain[512];
            while(::recv(client, drain, static_cast<Int32>(sizeof(drain)), 0) > 0)
            {
            }
        }
        if(ssl)
            SSL_free(ssl);
        if(ctx)
            SSL_CTX_free(ctx);
        CloseTestTcp(client);
        return ok;
    }

    static bool RunRawTcpEofGzipServer(UInt16 port, const KERNEL_NS::LibString &plain, std::atomic_bool *listenReady)
    {
        SOCKET listener = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if(listener == INVALID_SOCKET)
            return false;
        const int reuse = 1;
        setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char *>(&reuse), sizeof(reuse));
        sockaddr_in addr = {};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        if((::bind(listener, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0)
            || (::listen(listener, 1) != 0))
        {
            CloseTestTcp(listener);
            return false;
        }
        listenReady->store(true, std::memory_order_release);
        SOCKET client = ::accept(listener, NULL, NULL);
        if(client == INVALID_SOCKET)
        {
            CloseTestTcp(listener);
            return false;
        }

        char buffer[2048];
        (void)::recv(client, buffer, static_cast<Int32>(sizeof(buffer)), 0);
        KERNEL_NS::LibString response = "HTTP/1.1 200 OK\r\nContent-Encoding: gzip\r\nConnection: close\r\n\r\n";
        response.AppendData(GzipEncodeForTest(plain));
        const Int32 sent = ::send(client, response.data(), static_cast<Int32>(response.size()), 0);
        CloseTestTcp(client);
        CloseTestTcp(listener);
        return sent == static_cast<Int32>(response.size());
    }

    // 额外响应注入方式: 同批半包、同批完整响应、当前响应交付后的空闲期半包
    enum ExtraResponseTestMode : Int32
    {
        SamePacketPartial = 0,
        SamePacketFull = 1,
        IdlePartial = 2,
    };

    /*
     * 启动单连接原始 TCP 对端, 在正常响应 first 后注入不应属于任何后续请求的 stale
     * @param port 监听端口, 仅绑定 127.0.0.1, 调用方负责避免端口冲突
     * @param mode ExtraResponseTestMode 之一, 决定额外响应与当前响应的时间/分片关系
     * @param listenReady 监听建立后置位, 用于让 owner 协程开始发起请求
     * @param responseReceived IdlePartial 模式下等待调用方确认 first 已交付, 确保 stale 在连接空闲期到达
     * @return true 表示收到完整请求并成功发出要求的响应字节, false 表示监听、接收或发送失败
     */
    static bool RunRawExtraResponseServer(UInt16 port, Int32 mode, std::atomic_bool *listenReady, std::atomic_bool *responseReceived)
    {
        SOCKET listener = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if(listener == INVALID_SOCKET)
            return false;
        const int reuse = 1;
        setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char *>(&reuse), sizeof(reuse));
        sockaddr_in addr = {};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        if((::bind(listener, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0)
            || (::listen(listener, 1) != 0))
        {
            CloseTestTcp(listener);
            return false;
        }
        listenReady->store(true, std::memory_order_release);
        SOCKET client = ::accept(listener, NULL, NULL);
        CloseTestTcp(listener);
        if(client == INVALID_SOCKET)
            return false;

#if CRYSTAL_TARGET_PLATFORM_WINDOWS
        const DWORD recvTimeoutMs = 3000;
        setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&recvTimeoutMs), sizeof(recvTimeoutMs));
#else
        timeval recvTimeout = {};
        recvTimeout.tv_sec = 3;
        setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &recvTimeout, sizeof(recvTimeout));
#endif
        std::string request;
        for(Int32 idx = 0; (idx < 20) && (request.find("\r\n\r\n") == std::string::npos); ++idx)
        {
            char buffer[2048];
            const Int32 bytes = ::recv(client, buffer, static_cast<Int32>(sizeof(buffer)), 0);
            if(bytes <= 0)
                break;
            request.append(buffer, static_cast<size_t>(bytes));
        }
        if(request.find("\r\n\r\n") == std::string::npos)
        {
            CloseTestTcp(client);
            return false;
        }

        // 不捕获环境的短写处理: 小响应也要保证全部发出, 否则测试无法区分实现缺陷与对端截断
        const auto sendAll = [](SOCKET sock, const KERNEL_NS::LibString &data) -> bool
        {
            UInt64 sent = 0;
            while(sent < data.size())
            {
                const Int32 bytes = ::send(sock, data.data() + sent, static_cast<Int32>(data.size() - sent), 0);
                if(bytes <= 0)
                    return false;
                sent += static_cast<UInt64>(bytes);
            }
            return true;
        };
        const KERNEL_NS::LibString first = "HTTP/1.1 200 OK\r\nContent-Length: 5\r\nConnection: keep-alive\r\n\r\nfirst";
        const KERNEL_NS::LibString stale = "HTTP/1.1 200 OK\r\nContent-Length: 5\r\nConnection: keep-alive\r\n\r\nstale";
        bool sendOk = false;
        if(mode == IdlePartial)
        {
            sendOk = sendAll(client, first);
            for(Int32 idx = 0; sendOk && (idx < 300) && !responseReceived->load(std::memory_order_acquire); ++idx)
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            if(!sendOk || !responseReceived->load(std::memory_order_acquire))
                sendOk = false;
            else
                sendOk = sendAll(client, stale.substr(0, stale.size() - 3));
        }
        else
        {
            KERNEL_NS::LibString wire = first;
            wire.AppendData(stale.data(), (mode == SamePacketFull) ? stale.size() : (stale.size() - 3));
            sendOk = sendAll(client, wire);
        }

        // 等待客户端按修复后的禁止复用策略或测试 Shutdown 关闭连接, 服务端不主动抢先断连
        char drain[256];
        while(::recv(client, drain, static_cast<Int32>(sizeof(drain)), 0) > 0)
        {
        }
        CloseTestTcp(client);
        return sendOk;
    }
}
namespace
{
    static std::atomic<Int32> g_redirLoopHits{0};
    // /echo 实际到达服务端的请求数, 用于验证超时请求没有在网络侧产生副作用
    static std::atomic<Int32> g_httpEchoHits{0};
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

    static bool GenSelfSignedCert(const char *certFile, const char *keyFile, bool expired = false)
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
        if(expired)
        {
            X509_gmtime_adj(X509_getm_notBefore(x509), -370L * 24 * 3600);
            X509_gmtime_adj(X509_getm_notAfter(x509), -10L * 24 * 3600);
        }
        else
        {
            X509_gmtime_adj(X509_getm_notBefore(x509), 0);
            X509_gmtime_adj(X509_getm_notAfter(x509), 365L * 24 * 3600);
        }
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
        {
            auto *comp = KERNEL_NS::HttpSessionStateComp::Create(KERNEL_NS::HttpStackMode::Server
                , false, 0, 0, NULL, 1024, NULL);
            comp->SetSessionLifetime(60000);
            const auto *state = comp->GetStateImpl();
            CheckTrue(state->_sessionLifetimeMs == 60000
                , "session lifetime is configurable above default 30 seconds");
            comp->SetSessionLifetime(-1);
            CheckTrue(state->_sessionLifetimeMs == 0
                , "non-positive session lifetime disables expiration");
            comp->Release();
        }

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
        CheckTrue(request && request->IsChunked(), "parser marks chunked message state");
        if(request)
            request->Release();

        {
            // 100-continue: 只到 header 时应等待 body, 并提示上层先回 100; body 到齐后完成且标志清除
            KERNEL_NS::HttpParser expectParser(KERNEL_NS::HttpStackMode::Server);
            const KERNEL_NS::LibString expectHead = "POST /echo HTTP/1.1\r\nHost:x\r\nExpect: 100-continue\r\nContent-Length: 5\r\n\r\n";
            expectParser.Append(expectHead.data(), expectHead.size());
            KERNEL_NS::HttpMessage *expectMsg = NULL;
            const Int32 expectHeadErr = expectParser.ParseNext(expectMsg);
            CheckTrue(expectHeadErr == Status::Success && (expectMsg == NULL) && expectParser.ConsumeExpect100Continue()
                , "parser expect 100-continue waits body");

            const KERNEL_NS::LibString expectBody = "hello";
            expectParser.Append(expectBody.data(), expectBody.size());
            KERNEL_NS::HttpMessage *expectReq = NULL;
            const Int32 expectErr = expectParser.ParseNext(expectReq);
            CheckTrue(expectErr == Status::Success && expectReq
                && dynamic_cast<KERNEL_NS::HttpRequest *>(expectReq)->GetBody() == "hello"
                && !expectParser.ConsumeExpect100Continue()
                , "parser expect 100-continue body completes");
            if(expectReq)
                expectReq->Release();
        }
        {
            // Content-Length 只按已收到的 body 做初始预留, 不能在半包 header 后按声明值分配完整容量
            constexpr UInt64 contentLength = 256 * 1024;
            KERNEL_NS::LibString payload;
            payload.assign(contentLength, 'x');
            KERNEL_NS::LibString head;
            head.AppendFormat("POST /echo HTTP/1.1\r\nHost:x\r\nContent-Length: %llu\r\n\r\n", contentLength);

            KERNEL_NS::HttpParser fixedBodyParser(KERNEL_NS::HttpStackMode::Server);
            fixedBodyParser.Append(head.data(), head.size());
            fixedBodyParser.Append(payload.data(), 3);
            KERNEL_NS::HttpMessage *partial = NULL;
            const Int32 headErr = fixedBodyParser.ParseNext(partial);
            CheckTrue((headErr == Status::Success) && (partial == NULL)
                && (fixedBodyParser.GetCurrentBodyCapacityForTest() < contentLength)
                , "parser content-length reserves received bytes only");
            if(partial)
                partial->Release();

            fixedBodyParser.Append(payload.data() + 3, contentLength - 3);
            KERNEL_NS::HttpMessage *completedBody = NULL;
            const Int32 bodyErr = fixedBodyParser.ParseNext(completedBody);
            CheckTrue((bodyErr == Status::Success) && completedBody && (completedBody->GetBody() == payload)
                , "parser incremental content-length body completes");
            if(completedBody)
                completedBody->Release();
        }
        {
            // chunk 扩展(5;foo=bar)是合法语法, 扩展部分应被忽略
            KERNEL_NS::HttpParser chunkExtParser(KERNEL_NS::HttpStackMode::Server);
            const KERNEL_NS::LibString chunkExt = "POST /echo HTTP/1.1\r\nHost:x\r\nTransfer-Encoding: chunked\r\n\r\n5;foo=bar\r\nhello\r\n0\r\n\r\n";
            chunkExtParser.Append(chunkExt.data(), chunkExt.size());
            KERNEL_NS::HttpMessage *chunkExtMsg = NULL;
            const Int32 chunkExtErr = chunkExtParser.ParseNext(chunkExtMsg);
            CheckTrue(chunkExtErr == Status::Success && chunkExtMsg
                && dynamic_cast<KERNEL_NS::HttpRequest *>(chunkExtMsg)->GetBody() == "hello"
                , "parser chunk extension accepted");
            if(chunkExtMsg)
                chunkExtMsg->Release();
        }
        {
            // 路径中 %00/控制字符应被拒绝
            KERNEL_NS::HttpParser nulPathParser(KERNEL_NS::HttpStackMode::Server);
            const KERNEL_NS::LibString nulPathReq = "GET /%00 HTTP/1.1\r\nHost:x\r\n\r\n";
            nulPathParser.Append(nulPathReq.data(), nulPathReq.size());
            KERNEL_NS::HttpMessage *nulPathMsg = NULL;
            const Int32 nulPathErr = nulPathParser.ParseNext(nulPathMsg);
            CheckTrue(nulPathErr == Status::Http_BadMessage, "parser rejects percent-encoded nul path");
            if(nulPathMsg)
                nulPathMsg->Release();
        }
        {
            // RFC remove_dot_segments: 末尾 "." / ".." 移除后仍表示目录, 必须保留尾斜杠
            KERNEL_NS::LibString normalizedDot;
            KERNEL_NS::LibString normalizedDotDot;
            const bool dotOk = KERNEL_NS::HttpParser::NormalizePath("/a/.", normalizedDot);
            const bool dotDotOk = KERNEL_NS::HttpParser::NormalizePath("/a/b/..", normalizedDotDot);
            CheckTrue(dotOk && (normalizedDot == "/a/"), "path normalization preserves trailing slash after final dot");
            CheckTrue(dotDotOk && (normalizedDotDot == "/a/"), "path normalization preserves trailing slash after final dot dot");
        }
        {
            // multipart: name 与 filename 顺序无关; filename* 走 RFC5987 解码
            auto *mpReq = KERNEL_NS::HttpRequest::NewThreadLocal_HttpRequest(KERNEL_NS::HttpMethodType::Post, "/");
            mpReq->SetHeader("Content-Type", "multipart/form-data; boundary=B");
            mpReq->SetBody("--B\r\nContent-Disposition: form-data; filename=\"a.txt\"; name=\"field\"\r\n\r\nv\r\n"
                "--B\r\nContent-Disposition: form-data; name=\"f\"; filename*=UTF-8''a%20b.txt\r\n\r\nD\r\n--B--\r\n");

            std::vector<KERNEL_NS::HttpRequest::FormPart> parts;
            const bool mpOk = mpReq->ParseMultipart(parts);
            CheckTrue(mpOk && (parts.size() == 2)
                && (parts[0]._name == "field") && (parts[0]._fileName == "a.txt")
                && (parts[1]._fileName == "a b.txt")
                , "multipart parses name/filename order and filename star");
            mpReq->Release();
        }

        {
            // OPTIONS * (asterisk-form): 解析器应接受并规范化为 "/*"
            KERNEL_NS::HttpParser asteriskParser(KERNEL_NS::HttpStackMode::Server);
            const KERNEL_NS::LibString asteriskReq = "OPTIONS * HTTP/1.1\r\nHost:x\r\n\r\n";
            asteriskParser.Append(asteriskReq.data(), asteriskReq.size());
            KERNEL_NS::HttpMessage *asteriskMsg = NULL;
            const Int32 asteriskErr = asteriskParser.ParseNext(asteriskMsg);
            if((asteriskErr != Status::Success) || !asteriskMsg)
                std::printf("[PARSERDIAG] options-star err=%d msg=%p\n", asteriskErr, asteriskMsg);

            auto *asteriskReqObj = dynamic_cast<KERNEL_NS::HttpRequest *>(asteriskMsg);
            CheckTrue((asteriskErr == Status::Success) && asteriskReqObj && (asteriskReqObj->GetPath() == "/*")
                , "parser options asterisk form");
            if(asteriskMsg)
                asteriskMsg->Release();
        }
        {
            // 1000 个小 header 应全部保留
            std::string manyHeaders = "GET /hello HTTP/1.1\r\nHost:x\r\n";
            for(Int32 idx = 0; idx < 1000; ++idx)
                manyHeaders += "X-Mini-" + std::to_string(idx) + ": v" + std::to_string(idx) + "\r\n";
            manyHeaders += "\r\n";

            KERNEL_NS::HttpParser manyHeaderParser(KERNEL_NS::HttpStackMode::Server);
            manyHeaderParser.Append(reinterpret_cast<const Byte8 *>(manyHeaders.data())
                , static_cast<UInt64>(manyHeaders.size()));
            KERNEL_NS::HttpMessage *manyHeaderMsg = NULL;
            const Int32 manyHeaderErr = manyHeaderParser.ParseNext(manyHeaderMsg);
            if((manyHeaderErr != Status::Success) || !manyHeaderMsg)
                std::printf("[PARSERDIAG] many-headers err=%d msg=%p size=%llu\n", manyHeaderErr, manyHeaderMsg
                    , static_cast<unsigned long long>(manyHeaders.size()));

            auto *manyHeaderReq = dynamic_cast<KERNEL_NS::HttpRequest *>(manyHeaderMsg);
            CheckTrue((manyHeaderErr == Status::Success) && manyHeaderReq
                && (manyHeaderReq->GetHeader("x-mini-999") != NULL), "parser thousand small headers");
            if(manyHeaderMsg)
                manyHeaderMsg->Release();
        }
        {
            // HTTP/1.0 + Connection: keep-alive: 解析版本与 keep-alive 语义
            KERNEL_NS::HttpParser http10Parser(KERNEL_NS::HttpStackMode::Server);
            const KERNEL_NS::LibString http10Req = "GET /hello HTTP/1.0\r\nHost:x\r\nConnection: keep-alive\r\n\r\n";
            http10Parser.Append(http10Req.data(), http10Req.size());
            KERNEL_NS::HttpMessage *http10Msg = NULL;
            const Int32 http10Err = http10Parser.ParseNext(http10Msg);
            if((http10Err != Status::Success) || !http10Msg)
                std::printf("[PARSERDIAG] http1.0 err=%d msg=%p\n", http10Err, http10Msg);

            auto *http10ReqObj = dynamic_cast<KERNEL_NS::HttpRequest *>(http10Msg);
            CheckTrue((http10Err == Status::Success) && http10ReqObj
                && (http10ReqObj->GetVersion() == "HTTP/1.0") && http10ReqObj->IsKeepAlive()
                , "parser http1.0 keep-alive semantics");
            if(http10Msg)
                http10Msg->Release();
        }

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
            "GET http://example.com:8080/a/b?x=1 HTTP/1.1\r\nHost:example.com:8080\r\n\r\n";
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
        {
            // 连续 ASCII、高位字节和保留字符混合时, 快速编码仍须逐字节等价
            const char raw[] = { 'A', 'z', '0', '9', '-', '.', '_', '~', static_cast<char>(0xff), ' ', '&', '/', '+' };
            const KERNEL_NS::LibString value(raw, sizeof(raw));
            KERNEL_NS::HttpRequest form(KERNEL_NS::HttpMethodType::Post, "/");
            form.AddParam("k", value);
            CheckTrue(form.BuildFormBody() == "k=Az09-._~%FF+%26%2F%2B"
                && KERNEL_NS::HttpUriEncode::Encode(value) == "Az09-._~%FF%20%26%2F%2B"
                , "form and rfc3986 encoding preserve exact bytes");
        }

        {
            // origin-form 的 query 可以包含绝对 URL, 不应触发 absolute-form 截断
            KERNEL_NS::HttpParser originParser(KERNEL_NS::HttpStackMode::Server);
            const KERNEL_NS::LibString raw = "GET /pay/callback?return_url=https://a.com/pay HTTP/1.1\r\nHost:x\r\n\r\n";
            originParser.Append(raw.data(), raw.size());
            KERNEL_NS::HttpMessage *message = NULL;
            const Int32 parseErr = originParser.ParseNext(message);
            auto *request = dynamic_cast<KERNEL_NS::HttpRequest *>(message);
            CheckTrue((parseErr == Status::Success) && request && (request->GetPath() == "/pay/callback")
                && (request->GetQuery() == "return_url=https://a.com/pay"), "parser origin-form query containing scheme");
            if(message)
                message->Release();
        }
        {
            // absolute-form 没有 path 时也必须保留 query
            KERNEL_NS::HttpParser absoluteQueryParser(KERNEL_NS::HttpStackMode::Server);
            const KERNEL_NS::LibString raw = "GET http://example.com?x=1 HTTP/1.1\r\nHost:example.com\r\n\r\n";
            absoluteQueryParser.Append(raw.data(), raw.size());
            KERNEL_NS::HttpMessage *message = NULL;
            const Int32 parseErr = absoluteQueryParser.ParseNext(message);
            auto *request = dynamic_cast<KERNEL_NS::HttpRequest *>(message);
            CheckTrue((parseErr == Status::Success) && request && (request->GetPath() == "/")
                && (request->GetQuery() == "x=1"), "parser absolute-form without path keeps query");
            if(message)
                message->Release();
        }

        // RFC 9112 严格分帧: 前后代理解释不一致的输入必须拒绝
        const auto checkBadRequest = [](const KERNEL_NS::LibString &raw, const char *name)
        {
            KERNEL_NS::HttpParser parser(KERNEL_NS::HttpStackMode::Server);
            parser.Append(raw.data(), raw.size());
            KERNEL_NS::HttpMessage *message = NULL;
            const Int32 parseErr = parser.ParseNext(message);
            CheckTrue((parseErr == Status::Http_BadMessage) || (parseErr == Status::Http_UnsupportedBody), name);
            if(message)
                message->Release();
        };
        checkBadRequest("POST / HTTP/1.1\r\nHost:x\r\nContent-Length : 1\r\n\r\nA", "parser rejects whitespace before header colon");
        checkBadRequest("POST / HTTP/1.1\r\nHost:x\r\nTransfer-Encoding: xchunked\r\n\r\n", "parser rejects chunked substring");
        checkBadRequest("POST / HTTP/1.1\r\nHost:x\r\nTransfer-Encoding: chunked, gzip\r\n\r\n", "parser rejects chunked non-final coding");
        checkBadRequest("GET / HTTP/1.1\r\nHost:x\r\nHost:y\r\n\r\n", "parser rejects duplicate host");
        checkBadRequest("GET / HTTP/1.1\r\nHost:\r\n\r\n", "parser rejects empty host");
        checkBadRequest("GET / HTTP/1.1\r\nHost:x\r\nX Bad: value\r\n\r\n", "parser rejects invalid header token");
        checkBadRequest("GET / HTTP/1.1\r\nHost:x\r\nX-Test: a\nb\r\n\r\n", "parser rejects bare lf in header value");
        checkBadRequest("GET /a b HTTP/1.1\r\nHost:x\r\n\r\n", "parser rejects space in request target");
        checkBadRequest("GET http://example.com/a HTTP/1.1\r\nHost:evil.com\r\n\r\n", "parser rejects absolute authority host mismatch");
        checkBadRequest("GET http:///a HTTP/1.1\r\nHost:x\r\n\r\n", "parser rejects empty absolute authority");
        checkBadRequest("GET / HTTP/1.1\r\nHost: example.com:80:90\r\n\r\n", "parser rejects host with multiple ports");
        checkBadRequest("GET / HTTP/1.1\r\nHost: example.com:\r\n\r\n", "parser rejects host with empty port");
        checkBadRequest("GET / HTTP/1.1\r\nHost: example.com:99999\r\n\r\n", "parser rejects host with invalid port");
        checkBadRequest("GET / HTTP/1.1\r\nHost: [::1\r\n\r\n", "parser rejects unclosed ipv6 host");
        checkBadRequest("POST /echo HTTP/1.0\r\nHost:x\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n0\r\n\r\n", "parser rejects http1.0 chunked transfer");
        checkBadRequest("GET * HTTP/1.1\r\nHost:x\r\n\r\n", "parser rejects asterisk form for non-options");
        {
            KERNEL_NS::HttpParser statusParser(KERNEL_NS::HttpStackMode::Client);
            const KERNEL_NS::LibString raw = "HTTP/1.1 20 OK\r\nContent-Length: 0\r\n\r\n";
            statusParser.Append(raw.data(), raw.size());
            KERNEL_NS::HttpMessage *message = NULL;
            CheckTrue(statusParser.ParseNext(message) == Status::Http_BadMessage, "parser rejects non three digit status");
            if(message)
                message->Release();
        }

        {
            // 多值 header 保留全部值, GetHeader 保持首个值兼容语义
            KERNEL_NS::HttpParser cookieParser(KERNEL_NS::HttpStackMode::Client);
            const KERNEL_NS::LibString raw = "HTTP/1.1 200 OK\r\nContent-Length: 0\r\nSet-Cookie: a=1\r\nSet-Cookie: b=2\r\n\r\n";
            cookieParser.Append(raw.data(), raw.size());
            KERNEL_NS::HttpMessage *message = NULL;
            const Int32 parseErr = cookieParser.ParseNext(message);
            auto *response = dynamic_cast<KERNEL_NS::HttpResponse *>(message);
            const auto cookies = response ? response->GetHeaderAll("set-cookie") : std::vector<KERNEL_NS::LibString>();
            CheckTrue((parseErr == Status::Success) && response && (cookies.size() == 2)
                && (cookies[0] == "a=1") && (cookies[1] == "b=2"), "parser preserves repeated set-cookie headers");
            if(message)
                message->Release();
        }
        {
            // HEAD/204/304 没有 body, 大 Content-Length 只是元数据, 不应触发 body 上限
            KERNEL_NS::HttpParser headParser(KERNEL_NS::HttpStackMode::Client, 64 * 1024, 16);
            headParser.SetHeadResponse(true);
            const KERNEL_NS::LibString raw = "HTTP/1.1 200 OK\r\nContent-Length: 1073741824\r\n\r\n";
            headParser.Append(raw.data(), raw.size());
            KERNEL_NS::HttpMessage *message = NULL;
            const Int32 parseErr = headParser.ParseNext(message);
            CheckTrue((parseErr == Status::Success) && message, "parser head large content-length is metadata");
            if(message)
                message->Release();
        }
        {
            // 响应移动必须同时保留 body/header 与已解析参数缓存
            KERNEL_NS::HttpResponse original;
            original.SetHeader("Content-Type", "application/x-www-form-urlencoded");
            original.SetBody("a=1");
            (void)original.GetParams();
            KERNEL_NS::HttpResponse moved(std::move(original));
            const auto *value = moved.GetParam("a");
            CheckTrue((moved.GetBody() == "a=1") && value && (*value == "1"), "response move preserves body and params");

            KERNEL_NS::HttpResult result;
            result._response.TakeFrom(moved);
            KERNEL_NS::HttpResult movedResult(std::move(result));
            value = movedResult.GetParam("a");
            CheckTrue((movedResult.GetBody() == "a=1") && value && (*value == "1"), "http result move preserves response");
            KERNEL_NS::HttpResult copiedResult(movedResult);
            value = copiedResult.GetParam("a");
            CheckTrue((copiedResult.GetBody() == "a=1") && value && (*value == "1"), "http result remains copyable for lvalue tasks");
        }
        {
            // body/query/header 修改后派生参数缓存必须失效
            KERNEL_NS::HttpRequest request(KERNEL_NS::HttpMethodType::Post, "/");
            request.SetHeader("Content-Type", "application/x-www-form-urlencoded");
            request.SetBody("a=1");
            const auto *firstValue = request.GetParam("a");
            const KERNEL_NS::LibString first = firstValue ? *firstValue : "";
            request.SetBody("a=2");
            const auto *secondValue = request.GetParam("a");
            const KERNEL_NS::LibString second = secondValue ? *secondValue : "";
            request.SetQuery("q=1");
            (void)request.GetParam("q");
            request.SetQuery("q=2");
            const auto *queryValue = request.GetParam("q");
            const KERNEL_NS::LibString query = queryValue ? *queryValue : "";
            CheckTrue((first == "1") && (second == "2") && (query == "2")
                , "message mutations invalidate parsed params");

            request.AddQueryParamRfc3986("space", "a b");
            const auto *spaceValue = request.GetParam("space");
            CheckTrue(spaceValue && (*spaceValue == "a b")
                && (request.GetQuery().find("space=a%20b") != KERNEL_NS::LibString::npos)
                , "append rfc3986 query invalidates params");
        }
        {
            KERNEL_NS::HttpRequest request(KERNEL_NS::HttpMethodType::Get, "/search?x=1");
            request.AddParam("a", "1");
            const auto *pathQuery = request.GetParam("x");
            CheckTrue(pathQuery && (*pathQuery == "1")
                && (request.BuildRequestTarget() == "/search?x=1&a=1"), "inline path query merges without duplicate question mark");
        }
        {
            KERNEL_NS::HttpRequest queryRequest(KERNEL_NS::HttpMethodType::Get, "/");
            queryRequest.SetQuery("a=1&a=2");
            KERNEL_NS::HttpRequest formRequest(KERNEL_NS::HttpMethodType::Post, "/");
            formRequest.SetHeader("Content-Type", "application/x-www-form-urlencoded");
            formRequest.SetBody("a=1&a=2");
            const auto *queryValue = queryRequest.GetParam("a");
            const auto *formValue = formRequest.GetParam("a");
            CheckTrue(queryValue && (*queryValue == "1") && formValue && (*formValue == "2")
                , "query first-value and form last-value semantics are stable");
        }
        {
            KERNEL_NS::HttpRequest multipart(KERNEL_NS::HttpMethodType::Post, "/");
            multipart.SetQuery("a=query&queryOnly=1");
            multipart.SetHeader("Content-Type", "multipart/form-data; boundary=B");
            multipart.SetBody("--B\r\nContent-Disposition: form-data; name=\"a\"\r\n\r\nbody\r\n--B--\r\n");
            const auto *bodyValue = multipart.GetParam("a");
            const auto *queryValue = multipart.GetParam("queryOnly");
            CheckTrue(bodyValue && (*bodyValue == "body") && queryValue && (*queryValue == "1")
                , "multipart body overrides duplicate query param");
        }
        {
            KERNEL_NS::HttpRequest truncated(KERNEL_NS::HttpMethodType::Post, "/");
            truncated.SetHeader("Content-Type", "multipart/form-data; boundary=B");
            truncated.SetBody("--B\r\nContent-Disposition: form-data; name=\"a\"\r\n\r\npartial");
            std::vector<KERNEL_NS::HttpRequest::FormPart> parts;
            CheckTrue(!truncated.ParseMultipart(parts), "multipart missing closing boundary fails");
        }
        {
            KERNEL_NS::HttpResponse streamSource;
            auto produce = [](KERNEL_NS::LibString &) -> Int32 { return Status::Success; };
            streamSource.SetBodyStream(KERNEL_CREATE_CLOSURE_DELEGATE(produce, Int32, KERNEL_NS::LibString &));
            KERNEL_NS::HttpResponse streamCopy(streamSource);
            const bool copyDropsOwnership = streamSource.GetBodyStream() && !streamCopy.GetBodyStream();
            KERNEL_NS::HttpResponse streamMoved(std::move(streamSource));
            CheckTrue(copyDropsOwnership && streamMoved.GetBodyStream() && !streamSource.GetBodyStream()
                , "body stream copy drops ownership and move transfers it");
            streamMoved.SetBodyStream(NULL);
        }
        {
            // 非表单方法只允许把普通参数编码进 query, 文件必须拒绝且不能进入 request-target
            KERNEL_NS::HttpRequest invalidUpload(KERNEL_NS::HttpMethodType::Get, "/pay");
            invalidUpload.AddParam("a", "b");
            invalidUpload.AddFormFile("f", "n.txt", "text/plain", "x\r\nX-Evil: 1\r\n");
            const KERNEL_NS::LibString target = invalidUpload.BuildRequestTarget();
            CheckTrue((invalidUpload.ValidatePendingFormPayload() == Status::ParamError)
                && (target == "/pay?a=b") && (target.find_first_of("\r\n") == KERNEL_NS::LibString::npos)
                , "non-form upload rejected without multipart request target injection");

            KERNEL_NS::HttpRequest fileOnly(KERNEL_NS::HttpMethodType::Head, "/pay");
            fileOnly.AddFormFile("f", "n.txt", "text/plain", "data");
            CheckTrue(fileOnly.ValidatePendingFormPayload() == Status::ParamError
                , "non-form file-only payload rejected");

            KERNEL_NS::HttpRequest normalQuery(KERNEL_NS::HttpMethodType::Get, "/pay");
            normalQuery.AddParam("space", "a b");
            CheckTrue((normalQuery.ValidatePendingFormPayload() == Status::Success)
                && (normalQuery.BuildRequestTarget() == "/pay?space=a+b")
                , "non-form urlencoded query params remain supported");
        }
        {
            // 原始 query 已在路径规范化前分离, 编码后的 ?/# 不得再次形成参数或 fragment 边界
            KERNEL_NS::HttpParser parser(KERNEL_NS::HttpStackMode::Server);
            const KERNEL_NS::LibString raw = "GET /api/foo%3Famount=1%23fragment?real=2 HTTP/1.1\r\nHost:x\r\n\r\n";
            parser.Append(raw.data(), raw.size());
            KERNEL_NS::HttpMessage *message = NULL;
            const Int32 err = parser.ParseNext(message);
            auto *request = dynamic_cast<KERNEL_NS::HttpRequest *>(message);
            const auto *injected = request ? request->GetParam("amount") : NULL;
            const auto *real = request ? request->GetParam("real") : NULL;
            CheckTrue((err == Status::Success) && request
                && (request->GetPath() == "/api/foo%3Famount=1%23fragment")
                && (request->GetQuery() == "real=2") && !injected && real && (*real == "2")
                && (request->BuildRequestTarget() == "/api/foo%3Famount=1%23fragment?real=2")
                , "encoded question and hash stay inside normalized path");
            if(message)
                message->Release();
        }
        {
            // boundary 参数定位必须忽略其他引号参数中的同名字符串, ParseMultipart/GetParam 共用相同边界
            KERNEL_NS::HttpRequest multipart(KERNEL_NS::HttpMethodType::Post, "/");
            multipart.SetHeader("Content-Type", "multipart/form-data; note=\"x; boundary=evil\"; boundary=\"real\"");
            multipart.SetBody("--real\r\nContent-Disposition: form-data; name=\"field\"\r\n\r\nvalue\r\n--real--\r\n");
            std::vector<KERNEL_NS::HttpRequest::FormPart> parts;
            const bool parsed = multipart.ParseMultipart(parts);
            const auto *field = multipart.GetParam("field");
            CheckTrue(parsed && (parts.size() == 1) && (parts[0]._data == "value")
                && field && (*field == "value")
                , "multipart boundary ignores quoted text in other parameters");
        }
        {
            // request-target 的控制字符必须拒绝, 不能依赖调用方自觉编码
            KERNEL_NS::HttpRequest injectedPath(KERNEL_NS::HttpMethodType::Get, "/ok\r\nX-Evil: 1");
            KERNEL_NS::HttpRequest injectedQuery(KERNEL_NS::HttpMethodType::Get, "/ok");
            injectedQuery.SetQuery("x=1\r\nX-Evil: 1");
            CheckTrue(injectedPath.Serialize().empty() && injectedQuery.Serialize().empty(), "request target rejects crlf injection");
        }
        {
            KERNEL_NS::HttpResponse connection;
            connection.SetHeader("Connection", "disclose");
            const bool disclosureKeepsAlive = connection.IsKeepAlive();
            connection.SetHeader("Connection", "foo, close");
            const bool explicitClose = !connection.IsKeepAlive();
            connection.SetHeader("Connection", "keep-alive");
            connection.AddHeader("Connection", "close");
            CheckTrue(disclosureKeepsAlive && explicitClose && !connection.IsKeepAlive(), "connection header uses exact tokens");
        }
        {
            KERNEL_NS::HttpResponse head;
            head.SetSuppressBody(true);
            head.SetChunked(true);
            head.SetBody("abc");
            const KERNEL_NS::LibString raw = head.SerializeHead();
            CheckTrue((raw.find("Transfer-Encoding: chunked") != KERNEL_NS::LibString::npos)
                && (raw.find("\r\nabc") == KERNEL_NS::LibString::npos), "head preserves chunked metadata without body");
        }
        {
            KERNEL_NS::HttpResponse http10;
            http10.SetVersion("HTTP/1.0");
            http10.SetChunked(true);
            http10.SetBody("abc");
            const KERNEL_NS::LibString raw = http10.Serialize();
            CheckTrue((raw.find("HTTP/1.0") == 0)
                && (raw.find("Transfer-Encoding") == KERNEL_NS::LibString::npos)
                && (raw.find("Content-Length: 3") != KERNEL_NS::LibString::npos), "http1.0 serialization forbids chunked transfer");
        }
        {
            KERNEL_NS::HttpRequest multipart(KERNEL_NS::HttpMethodType::Post, "/");
            multipart.AddFormFile("field\r\nX-Evil: 1", "a\"\r\nX-Evil: 1", "text/plain\r\nX-Evil: 1", "data");
            const KERNEL_NS::LibString raw = multipart.Serialize();
            CheckTrue((raw.find("\r\nX-Evil: 1") == KERNEL_NS::LibString::npos)
                && (raw.find("\r\ndata\r\n") != KERNEL_NS::LibString::npos), "multipart metadata rejects header injection");
        }
        {
            KERNEL_NS::HttpRequest original(KERNEL_NS::HttpMethodType::Post, "/");
            original.AddFormFile("field", "a\"b\\c.txt", "text/plain; charset=\"utf-8\"", "data");
            KERNEL_NS::HttpRequest parsed(KERNEL_NS::HttpMethodType::Post, "/");
            parsed.SetHeader("Content-Type", *original.GetHeader("content-type"));
            parsed.SetBody(original.BuildFormBody());
            std::vector<KERNEL_NS::HttpRequest::FormPart> parts;
            const bool ok = parsed.ParseMultipart(parts);
            CheckTrue(ok && (parts.size() == 1) && (parts[0]._fileName == "a\"b\\c.txt")
                && (parts[0]._contentType == "text/plain; charset=\"utf-8\""), "multipart quoted-pair round trip");
        }
        {
            auto *parser = KERNEL_NS::HttpParser::Create(KERNEL_NS::HttpStackMode::Server);
            const KERNEL_NS::LibString head = "POST /echo HTTP/1.0\r\nHost:x\r\nExpect: 100-continue\r\nContent-Length: 5\r\n\r\n";
            KERNEL_NS::HttpMessage *message = NULL;
            const Int32 appendErr = parser->Append(head.data(), head.size());
            const Int32 parseErr = parser->ParseNext(message);
            CheckTrue((appendErr == Status::Success) && (parseErr == Status::Success) && !message
                && !parser->ConsumeExpect100Continue(), "http1.0 expect does not trigger 100 continue");
            const Int32 bodyErr = parser->Append("hello", 5);
            const Int32 bodyParseErr = parser->ParseNext(message);
            CheckTrue((bodyErr == Status::Success) && (bodyParseErr == Status::Success) && message
                && (message->GetBody() == "hello"), "http1.0 expect request still completes normally");
            if(message)
                message->Release();
            parser->Release();
        }
        checkBadRequest("GET http://example.com/a HTTP/1.0\r\n\r\n", "parser http1.0 absolute form requires authority host");
        checkBadRequest("GET http://example.com/a HTTP/1.0\r\nHost:evil.com\r\n\r\n", "parser http1.0 absolute authority host mismatch");
        {
            auto *parser = KERNEL_NS::HttpParser::Create(KERNEL_NS::HttpStackMode::Server);
            KERNEL_NS::LibString raw = "POST /echo HTTP/1.1\r\nHost:x\r\nTransfer-Encoding: chunked\r\n\r\n";
            const std::string longChunkLine(KERNEL_NS::HttpDefaultLimit::MAX_CHUNKED_LINE_BYTES + 1, '0');
            raw.AppendData(longChunkLine.data(), longChunkLine.size());
            const Int32 appendErr = parser->Append(raw.data(), raw.size());
            KERNEL_NS::HttpMessage *message = NULL;
            const Int32 parseErr = parser->ParseNext(message);
            CheckTrue((appendErr == Status::Success) && (parseErr == Status::Http_BadMessage) && !message
                , "parser rejects overlong chunk size line");
            if(message)
                message->Release();
            parser->Release();
        }
        {
            KERNEL_NS::HttpRequest request(KERNEL_NS::HttpMethodType::Post, "/");
            request.SetHeader("Content-Type", "multipart/form-data; boundary=B");
            request.SetBody("--B\r\nContent-Disposition: form-data; name=\"first\"\r\n\r\nvalue\r\n"
                "--B\r\nContent-Disposition: form-data; name=\"truncated\"\r\n\r\npartial");
            std::vector<KERNEL_NS::HttpRequest::FormPart> parts;
            CheckTrue(!request.ParseMultipart(parts) && parts.empty()
                , "multipart failure leaves no partial fields");
        }
        {
            KERNEL_NS::HttpProtocolStack stack(KERNEL_NS::HttpStackMode::Client);
            KERNEL_NS::HttpResponse response;
            response.AddHeader("Content-Encoding", "gzip");
            response.AddHeader("Content-Encoding", "identity");
            response.SetBody("not-gzip");
            CheckTrue(stack.PostProcessMessage(&response) == Status::Http_UnsupportedBody
                , "multiple content encodings are explicitly rejected");
        }
        {
            KERNEL_NS::HttpProtocolStack stack(KERNEL_NS::HttpStackMode::Client);
            KERNEL_NS::HttpResponse response;
            response.SetHeader("Content-Encoding", "identity");
            response.SetHeader("Content-Length", "8");
            response.SetHeader("Content-Type", "text/plain");
            response.SetBody("raw-body");
            CheckTrue((stack.PostProcessMessage(&response) == Status::Success)
                && (response.GetBody() == "raw-body")
                && response.GetHeader("content-encoding") && (*response.GetHeader("content-encoding") == "identity")
                && response.GetHeader("content-length") && (*response.GetHeader("content-length") == "8")
                , "single identity preserves body and representation length");
        }
        {
            KERNEL_NS::HttpProtocolStack stack(KERNEL_NS::HttpStackMode::Client);
            KERNEL_NS::HttpResponse response;
            KERNEL_NS::LibString compressed;
            CheckTrue(KERNEL_NS::HttpGzip::Compress("case-gzip", compressed), "uppercase gzip fixture compressed");
            response.SetHeader("Content-Encoding", "GZIP");
            response.SetBody(compressed);
            CheckTrue((stack.PostProcessMessage(&response) == Status::Success)
                && (response.GetBody() == "case-gzip") && !response.GetHeader("content-encoding")
                , "content encoding token is case insensitive");
        }
        {
            KERNEL_NS::HttpProtocolStack stack(KERNEL_NS::HttpStackMode::Client);
            KERNEL_NS::HttpResponse response;
            response.SetHeader("Content-Encoding", "br");
            response.SetBody("unsupported");
            CheckTrue(stack.PostProcessMessage(&response) == Status::Http_UnsupportedBody
                , "unknown content encoding is rejected explicitly");
        }
        {
            KERNEL_NS::HttpResponse response;
            response.SetVersion("HTTP/1.0");
            response.SetChunked(true);
            response.SetBody("abc");
            KERNEL_NS::LibStream<KERNEL_NS::_Build::TL> stream;
            stream.Init(128);
            const bool encoded = response.Encode(stream);
            const KERNEL_NS::LibString raw(stream.GetReadBegin(), stream.GetReadableSize());
            CheckTrue(encoded && (raw.find("HTTP/1.0") == 0)
                && (raw.find("Transfer-Encoding") == KERNEL_NS::LibString::npos)
                && (raw.find("Content-Length: 3") != KERNEL_NS::LibString::npos)
                && (raw.find("0\r\n") == KERNEL_NS::LibString::npos), "http1.0 encode uses content length framing");
        }
        {
            // IOCP 会把同一帧的前序累计值传入后续 packet; RawData 分支也必须只累加当前包
            auto *session = KERNEL_NS::LibSession::NewThreadLocal_LibSession(1, false, true);
            if(!session)
            {
                CheckTrue(false, "create session for packets to bin accumulation test");
            }
            else
            {
                KERNEL_NS::HttpProtocolStack stack(KERNEL_NS::HttpStackMode::Client);
                KERNEL_NS::LibStream<KERNEL_NS::_Build::TL> stream;
                stream.Init(64);
                UInt64 handledBytes = 5;

                auto *firstPacket = KERNEL_NS::LibPacket::New_LibPacket();
                firstPacket->SetOpcode(KERNEL_NS::HttpOpcode::RawData);
                firstPacket->SetCoder(KERNEL_NS::HttpRawCoder::Create("ab", 2));
                const Int32 firstErr = stack.PacketsToBin(session, firstPacket, &stream, handledBytes);
                KERNEL_NS::LibPacket::Delete_LibPacket(firstPacket);

                auto *secondPacket = KERNEL_NS::LibPacket::New_LibPacket();
                secondPacket->SetOpcode(KERNEL_NS::HttpOpcode::RawData);
                secondPacket->SetCoder(KERNEL_NS::HttpRawCoder::Create("cde", 3));
                const Int32 secondErr = stack.PacketsToBin(session, secondPacket, &stream, handledBytes);
                KERNEL_NS::LibPacket::Delete_LibPacket(secondPacket);

                auto *badPacket = KERNEL_NS::LibPacket::New_LibPacket();
                badPacket->SetOpcode(KERNEL_NS::HttpOpcode::RawData);
                const Int32 badErr = stack.PacketsToBin(session, badPacket, &stream, handledBytes);
                KERNEL_NS::LibPacket::Delete_LibPacket(badPacket);

                const KERNEL_NS::LibString raw(stream.GetReadBegin(), stream.GetReadableSize());
                CheckTrue((firstErr == Status::Success) && (secondErr == Status::Success)
                    && (badErr == Status::ParamError) && (handledBytes == 10) && (raw == "abcde")
                    , "packets to bin preserves prior frame handled bytes");
                KERNEL_NS::LibSession::DeleteThreadLocal_LibSession(session);
            }
        }
        {
            KERNEL_NS::LibString gzip;
            CheckTrue(KERNEL_NS::HttpGzip::Compress("header-check", gzip), "gzip header fixture compressed");
            KERNEL_NS::LibString badMagic = gzip;
            badMagic[0] = 0;
            KERNEL_NS::LibString reserved = gzip;
            reserved[3] = 0x20;
            KERNEL_NS::LibString inflated;
            CheckTrue((KERNEL_NS::HttpGzip::Decompress(badMagic, inflated, 1024) == KERNEL_NS::HttpGzip::Bad)
                && (KERNEL_NS::HttpGzip::Decompress(reserved, inflated, 1024) == KERNEL_NS::HttpGzip::Bad)
                && (KERNEL_NS::HttpGzip::Decompress(gzip.substr(0, 9), inflated, 1024) == KERNEL_NS::HttpGzip::Bad)
                , "gzip rejects bad magic reserved flags and truncated header");
        }
        {
            KERNEL_NS::HttpProtocolStack stack(KERNEL_NS::HttpStackMode::Server);
            stack.SetRequestGzipDecompress(false);
            KERNEL_NS::HttpRequest request;
            KERNEL_NS::LibString compressed;
            CheckTrue(KERNEL_NS::HttpGzip::Compress("raw-gzip-body", compressed), "raw gzip fixture compressed");
            request.SetHeader("Content-Encoding", "gzip");
            request.SetBody(compressed);
            CheckTrue((stack.PostProcessMessage(&request) == Status::Success)
                && (request.GetBody() == compressed)
                && (request.GetHeader("content-encoding") != NULL)
                && (*request.GetHeader("content-encoding") == "gzip")
                , "server can preserve raw gzip request body for signature verification");
        }
        {
            KERNEL_NS::HttpResponse response;
            response.SetHeader("Connection", "keep-alive");
            const bool initiallyAlive = response.IsKeepAlive();
            response.AddHeader("Connection", "close");
            const bool closeWins = !response.IsKeepAlive();
            response.RemoveHeader("connection");
            const bool default11Alive = response.IsKeepAlive();
            response.SetVersion("HTTP/1.0");
            const bool default10Closed = !response.IsKeepAlive();
            response.SetHeader("Connection", "keep-alive");
            CheckTrue(initiallyAlive && closeWins && default11Alive && default10Closed && response.IsKeepAlive()
                , "keep alive cache invalidates on version and header mutations");
        }
        {
            // 目标与源先缓存相反的 keep-alive 状态, 移动后目标必须采用源的语义
            KERNEL_NS::HttpResponse moveTarget;
            moveTarget.SetVersion("HTTP/1.0");
            const bool moveTargetWasClosed = !moveTarget.IsKeepAlive();
            KERNEL_NS::HttpResponse moveSource;
            moveSource.SetHeader("Connection", "keep-alive");
            const bool moveSourceWasAlive = moveSource.IsKeepAlive();
            moveTarget = std::move(moveSource);
            CheckTrue(moveTargetWasClosed && moveSourceWasAlive && moveTarget.IsKeepAlive()
                , "response move assignment transfers keep alive cache state");

            KERNEL_NS::HttpResponse takeTarget;
            const bool takeTargetWasAlive = takeTarget.IsKeepAlive();
            KERNEL_NS::HttpResponse takeSource;
            takeSource.SetVersion("HTTP/1.0");
            const bool takeSourceWasClosed = !takeSource.IsKeepAlive();
            takeTarget.TakeFrom(takeSource);
            CheckTrue(takeTargetWasAlive && takeSourceWasClosed && !takeTarget.IsKeepAlive()
                , "response take from transfers keep alive cache state");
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

    static bool TestExpectContinueOrdering()
    {
        SOCKET sock = ConnectTestTcp(18080);
        if(sock == INVALID_SOCKET)
            return false;
#if CRYSTAL_TARGET_PLATFORM_WINDOWS
        const DWORD timeoutMs = 2000;
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&timeoutMs), sizeof(timeoutMs));
#else
        timeval timeout = {};
        timeout.tv_sec = 2;
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
#endif
        const char headers[] =
            "GET /slow HTTP/1.1\r\nHost:127.0.0.1\r\n\r\n"
            "POST /echo HTTP/1.1\r\nHost:127.0.0.1\r\nExpect:100-continue\r\nContent-Length:5\r\n\r\n";
        const Int32 sent = ::send(sock, headers, static_cast<Int32>(sizeof(headers) - 1), 0);
        std::string raw;
        char buffer[2048];
        for(Int32 idx = 0; idx < 20 && raw.find("100 Continue") == std::string::npos; ++idx)
        {
            const Int32 bytes = ::recv(sock, buffer, static_cast<Int32>(sizeof(buffer)), 0);
            if(bytes <= 0)
                break;
            raw.append(buffer, static_cast<size_t>(bytes));
        }
        const auto finalPos = raw.find("slow");
        const auto continuePos = raw.find("100 Continue");
        const bool ordered = (finalPos != std::string::npos) && (continuePos != std::string::npos)
            && (finalPos < continuePos);
        if(ordered)
            (void)::send(sock, "hello", 5, 0);
        for(Int32 idx = 0; idx < 20 && ordered && (raw.find("hello") == std::string::npos); ++idx)
        {
            const Int32 bytes = ::recv(sock, buffer, static_cast<Int32>(sizeof(buffer)), 0);
            if(bytes <= 0)
                break;
            raw.append(buffer, static_cast<size_t>(bytes));
        }
        CloseTestTcp(sock);
        return (sent == static_cast<Int32>(sizeof(headers) - 1)) && ordered
            && (raw.find("hello") != std::string::npos);
    }

    // 显式演示服务端退出顺序; HttpServer::Release 本身只负责最终销毁对象
    static KERNEL_NS::CoTask<void> ShutdownAndReleaseHttpServer(KERNEL_NS::IHttpServer *server, const char *readyCaseName = NULL)
    {
        server->Shutdown();
        co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromSeconds(5));

        auto *bridge = server->GetComp<KERNEL_NS::HttpSessionBridge>();
        if(bridge)
            bridge->CloseAllSessions(false);
        while(!server->IsReadyExit())
            co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(10));
        if(readyCaseName)
            CheckTrue(server->IsReadyExit(), readyCaseName);

        co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromSeconds(5));
        server->Release();
    }

    // 策略/健壮性用例: 单独成协程, 避免 RunNetworkTests 过大
    static KERNEL_NS::CoTask<void> RunPolicyTests(KERNEL_NS::Poller *owner, KERNEL_NS::IPollerMgr *pollerMgr
        , KERNEL_NS::IHttpServer *server, KERNEL_NS::IHttpClient *client)
    {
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
            // 重定向保留鉴权头
            auto *req = KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/redir-auth");
            req->SetHeader("Authorization", "Bearer token-x");
            auto res = co_await client->Request(req);
            CheckTrue(res._errCode == Status::Success && res.GetBody() == "Bearer token-x", "redirect keeps authorization header");
        }
        {
            // 303 改 GET
            auto res = co_await client->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/redir303"));
            CheckTrue(res._errCode == Status::Success && res.GetBody() == "GET", "303 redirect downgrades to get");
        }
        {
            auto *req = KERNEL_NS::HttpPost::NewThreadLocal_HttpPost("/redir303-entity");
            req->SetBody(GzipEncodeForTest("payload"));
            req->SetHeader("Content-Type", "application/octet-stream");
            req->SetHeader("Content-Encoding", "gzip");
            req->SetHeader("Content-MD5", "old-md5");
            req->SetHeader("Digest", "sha-256=old");
            req->SetHeader("Content-Digest", "sha-256=old");
            req->SetHeader("X-Sign-Input", "preserved");
            auto res = co_await client->Request(req);
            const auto isCleared = [&res](const char *name)
            {
                const auto *value = res.GetHeader(name);
                return value && (*value == "0");
            };
            CheckTrue(res._errCode == Status::Success && res._hasResponse && res.GetBody().empty()
                && isCleared("x-has-content-type") && isCleared("x-has-content-encoding")
                && isCleared("x-has-content-md5") && isCleared("x-has-digest") && isCleared("x-has-content-digest")
                && res.GetHeader("x-sign-input") && (*res.GetHeader("x-sign-input") == "preserved")
                , "303 without body drops stale representation and digest headers");
        }
        {
            auto *req = KERNEL_NS::HttpPost::NewThreadLocal_HttpPost("/redir307-entity");
            req->SetBody(GzipEncodeForTest("payload"));
            req->SetHeader("Content-Type", "application/octet-stream");
            req->SetHeader("Content-Encoding", "gzip");
            req->SetHeader("Content-MD5", "old-md5");
            req->SetHeader("Digest", "sha-256=old");
            req->SetHeader("Content-Digest", "sha-256=old");
            req->SetHeader("X-Sign-Input", "preserved");
            auto res = co_await client->Request(req);
            const auto isPresent = [&res](const char *name)
            {
                const auto *value = res.GetHeader(name);
                return value && (*value == "1");
            };
            // 服务端 gzip 后处理会在 handler 前删除 Content-Encoding; 其余表示/摘要头必须随 307 保留
            CheckTrue(res._errCode == Status::Success && res._hasResponse && (res.GetBody() == "payload")
                && isPresent("x-has-content-type")
                && res.GetHeader("x-has-content-encoding") && (*res.GetHeader("x-has-content-encoding") == "0")
                && isPresent("x-has-content-md5") && isPresent("x-has-digest") && isPresent("x-has-content-digest")
                , "307 with body preserves representation and digest headers");
        }
        {
            // gzip 解压超过 maxBodyBytes: 按错误结束(防 zip bomb)
            auto res = co_await client->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/gzip-bomb"));
            CheckTrue(res._errCode != Status::Success, "gzip response over max body rejected");
        }
        {
            // 服务端频繁关掉池会话时, 请求仍应成功(池失效自动换新连接)
            server->SetSessionLifetime(50);
            {
                auto staleClient = KERNEL_NS::HttpClientFactory::Create(pollerMgr, "http://127.0.0.1:18080");
                staleClient->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(2));
                staleClient->SetPoolIdleTimeout(60000);
                staleClient->SetKeepAlivePool(true);
                staleClient->Init();

                bool allOk = true;
                for(Int32 idx = 0; idx < 20; ++idx)
                {
                    auto res = co_await staleClient->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/hello"));
                    if((res._errCode != Status::Success) || (res.GetBody() != "hello"))
                    {
                        std::printf("[FAIL] stale pooled request idx:%d, err:%d, status:%d, active:%d, queued:%d\n"
                            , idx, res._errCode, res.GetStatusCode(), staleClient->GetActiveOriginConnectionCountForTest()
                            , staleClient->GetQueuedOriginRequestCountForTest());
                        allOk = false;
                        break;
                    }
                    co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(70));
                }
                CheckTrue(allOk, "requests survive server closing pooled session");
                co_await staleClient->Shutdown();
            }
            server->SetSessionLifetime(30000);
        }
        {
            // 307 重定向后自动补 form Content-Type
            auto *req = KERNEL_NS::HttpPost::NewThreadLocal_HttpPost("/redir307-form-ct");
            req->AddParam("a", "b");
            auto res = co_await client->Request(req);
            CheckTrue(res._errCode == Status::Success
                && (res.GetBody().find("application/x-www-form-urlencoded") != KERNEL_NS::LibString::npos)
                , "307 redirect keeps form content type");
        }
        {
            // 协议相对 Location(//host/path) 应作为跨源绝对地址解析
            auto res = co_await client->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/redir-scheme-relative"));
            CheckTrue(res._errCode == Status::Success && res.GetBody() == "hello"
                , "scheme relative redirect resolved as absolute");
        }
        {
            // Location 中的 #fragment 应剥离
            auto res = co_await client->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/redir-fragment"));
            CheckTrue(res._errCode == Status::Success && res.GetBody() == "hello", "redirect strips fragment");
        }
        {
            // query-only Location(?page=2) 保留当前路径, 替换 query
            auto res = co_await client->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/redir-query-only"));
            CheckTrue(res._errCode == Status::Success && res.GetBody() == "page2", "redirect query only keeps path");
        }
        {
            // 空 gzip body 按空处理
            KERNEL_NS::LibString emptyInflated;
            CheckTrue(KERNEL_NS::HttpGzip::Decompress("", emptyInflated, 1024) == KERNEL_NS::HttpGzip::Ok
                && emptyInflated.empty(), "empty gzip body treated as empty");
        }
        {
            // 引号内的分号不应截断 multipart 参数
            auto *mpReq = KERNEL_NS::HttpRequest::NewThreadLocal_HttpRequest(KERNEL_NS::HttpMethodType::Post, "/");
            mpReq->SetHeader("Content-Type", "multipart/form-data; boundary=B");
            mpReq->SetBody("--B\r\nContent-Disposition: form-data; name=\"a;b\"\r\n\r\nv\r\n--B--\r\n");

            std::vector<KERNEL_NS::HttpRequest::FormPart> quotedParts;
            const bool quotedOk = mpReq->ParseMultipart(quotedParts);
            CheckTrue(quotedOk && (quotedParts.size() == 1) && (quotedParts[0]._name == "a;b")
                , "multipart quoted semicolon in name");
            mpReq->Release();
        }
        {
            // Session 总生命周期 100ms: 即使连接空闲且已进入客户端池, 到期仍由服务端关闭
            server->SetSessionLifetime(100);
            {
                auto idleClient = KERNEL_NS::HttpClientFactory::Create(pollerMgr, "http://127.0.0.1:18080");
                idleClient->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(2));
                idleClient->SetPoolIdleTimeout(60000);
                idleClient->SetKeepAlivePool(true);
                idleClient->Init();
                auto res = co_await idleClient->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/hello"));
                CheckTrue(res._errCode == Status::Success, "server session lifetime request ok");

                for(Int32 idx = 0; idx < 40 && idleClient->GetPooledSessionCountForTest() > 0; ++idx)
                    co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(20));

                CheckTrue(idleClient->GetPooledSessionCountForTest() == 0, "server session lifetime closes keep-alive session");
                co_await idleClient->Shutdown();
            }
            server->SetSessionLifetime(30000);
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
                            u_long nonBlock = 1;
                            ioctlsocket(secondSock, FIONBIO, &nonBlock);
#else
                            fcntl(secondSock, F_SETFL, fcntl(secondSock, F_GETFL, 0) | O_NONBLOCK);
#endif
                            // 不能在 owner 协程中阻塞 recv, 否则会把处理 SESSION_CREATED/CloseSession 的 Poller 一起堵住
                            for(Int32 idx = 0; idx < 100 && !secondRejected; ++idx)
                            {
                                char buffer[64];
                                const Int32 bytes = ::recv(secondSock, buffer, static_cast<Int32>(sizeof(buffer)), 0);
                                // FIN/RST 都证明对端已关闭; EAGAIN 只表示尚未收到关闭事件, 不能误判为拒绝成功
                                if(bytes == 0)
                                {
                                    secondRejected = true;
                                }
                                else
                                {
#if CRYSTAL_TARGET_PLATFORM_WINDOWS
                                    if(::WSAGetLastError() != WSAEWOULDBLOCK)
#else
                                    if((errno != EAGAIN) && (errno != EWOULDBLOCK))
#endif
                                        secondRejected = true;
                                }
                                if(!secondRejected)
                                    co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(10));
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

            co_await ShutdownAndReleaseHttpServer(limitServer, "max session server ready exit before release");
        }
        {
            auto *lateServer = KERNEL_NS::HttpServerFactory().Create()->CastTo<KERNEL_NS::IHttpServer>();
            lateServer->SetPollerMgr(pollerMgr);
            lateServer->SetPoller(owner);
            lateServer->SetGracefulCloseTimingForTest(5, 30);
            lateServer->SetListenTimingForTest(20, 80);
            const Int32 initErr = lateServer->Init();
            const Int32 startErr = (initErr == Status::Success) ? lateServer->Start() : initErr;
            auto listen = co_await lateServer->AddListen("http://127.0.0.1:18090");
            CheckTrue((startErr == Status::Success) && (listen._errCode == Status::CoTaskTimeout)
                , "add listen returns configured timeout");
            co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(150));
            co_await ShutdownAndReleaseHttpServer(lateServer);
            SOCKET lateSock = ConnectTestTcp(18090);
            const bool listenerRemoved = lateSock == INVALID_SOCKET;
            if(lateSock != INVALID_SOCKET)
                CloseTestTcp(lateSock);
            CheckTrue(listenerRemoved, "late successful listen is closed after caller timeout");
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
            // 大响应发送期间出现后续畸形请求: 200和400都必须在有序关闭前完整交付
            KERNEL_NS::LibString response;
            CheckTrue(co_await RunLargeResponseCloseProbeAsync(false, 18080, response)
                , "http large response and malformed 400 drain before close");
        }
        {
            // HTTPS额外验证close_notify随最后密文交付, 不得直接截断TCP连接
            KERNEL_NS::LibString response;
            CheckTrue(co_await RunLargeResponseCloseProbeAsync(true, 18443, response)
                , "https large response malformed 400 and close notify drain before close");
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
                co_await inflight->Shutdown();
            }
            co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(300));
            auto res = co_await client->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/hello"));
            CheckTrue(res._errCode == Status::Success && res.GetBody() == "hello", "client destroyed during inflight request keeps others working");
        }
        {
            // 完整 URL 覆盖 base 后, 相对 Location 必须继续基于当前 hop 的 origin
            auto redirectClient = KERNEL_NS::HttpClientFactory::Create(pollerMgr, "http://127.0.0.1:18081");
            redirectClient->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(2));
            redirectClient->SetFollowRedirects(true);
            redirectClient->Init();
            auto hostRes = co_await redirectClient->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("http://127.0.0.1:18080/redir-host"));
            CheckTrue((hostRes._errCode == Status::Success) && (hostRes.GetBody() == "127.0.0.1:18080")
                , "relative redirect keeps current hop origin");

            auto queryRes = co_await redirectClient->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/redir-absolute-query"));
            CheckTrue((queryRes._errCode == Status::Success) && (queryRes.GetBody() == "code=abc&state=xyz")
                , "absolute redirect preserves query");

            auto *multiHeader = KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/redir-multi-header");
            multiHeader->AddHeader("X-Multi", "one");
            multiHeader->AddHeader("X-Multi", "two");
            auto multiHeaderRes = co_await redirectClient->Request(multiHeader);
            CheckTrue((multiHeaderRes._errCode == Status::Success) && (multiHeaderRes.GetBody() == "one;two;")
                , "redirect preserves repeated request headers");

            auto *sensitive = KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/redir-cross-header");
            sensitive->SetHeader("X-Api-Key", "secret-key");
            sensitive->SetHeader("Authorization", "Bearer secret");
            sensitive->SetHeader("Accept", "application/json");
            auto sensitiveRes = co_await redirectClient->Request(sensitive);
            CheckTrue((sensitiveRes._errCode == Status::Success)
                && (sensitiveRes.GetBody() == "key=<null>;auth=<null>;accept=application/json")
                , "cross-origin redirect strips custom credentials");

            auto *crossPost = KERNEL_NS::HttpPost::NewThreadLocal_HttpPost("/redir-cross-307");
            crossPost->SetBody("payment-secret");
            auto crossRes = co_await redirectClient->Request(crossPost);
            CheckTrue(crossRes._errCode == Status::Http_BadUrl, "cross-origin 307 with body is blocked");

            auto *fullQuery = KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("http://127.0.0.1:18080/query?x=1");
            fullQuery->AddQueryParamRfc3986("y", "2");
            auto fullQueryRes = co_await redirectClient->Request(fullQuery);
            CheckTrue((fullQueryRes._errCode == Status::Success) && (fullQueryRes.GetBody() == "x=1&y=2")
                , "absolute url merges appended query");

            auto *inlineQuery = KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/query?x=1");
            inlineQuery->AddParam("a", "1");
            auto inlineQueryRes = co_await redirectClient->Request(inlineQuery);
            CheckTrue((inlineQueryRes._errCode == Status::Success) && (inlineQueryRes.GetBody() == "x=1&a=1")
                , "relative inline query merges form params");

            auto unsupportedRes = co_await redirectClient->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/redir-unsupported"));
            CheckTrue(unsupportedRes._errCode == Status::Http_BadUrl, "redirect rejects unsupported absolute scheme");
            co_await redirectClient->Shutdown();
        }
        {
            auto *rawJson = KERNEL_NS::HttpPost::NewThreadLocal_HttpPost("/echo-content-type");
            rawJson->SetBody("{\"a\":1}");
            auto res = co_await client->Request(rawJson);
            CheckTrue((res._errCode == Status::Success) && res.GetBody().empty(), "raw body content-type remains unspecified");
        }
        {
            auto wildcardRes = co_await client->Request(KERNEL_NS::HttpPost::NewThreadLocal_HttpPost("/static/a"));
            const auto *allow = wildcardRes._hasResponse ? wildcardRes._response.GetHeader("allow") : NULL;
            CheckTrue((wildcardRes._errCode == Status::Success) && (wildcardRes.GetStatusCode() == 405)
                && allow && (allow->find("GET") != KERNEL_NS::LibString::npos), "wildcard route method mismatch returns 405");
        }
        {
            server->SetResponseGzipMinBytes(1);
            auto *gzipRequest = KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/auto-gzip-vary");
            gzipRequest->AddHeader("Accept-Encoding", "br");
            gzipRequest->AddHeader("Accept-Encoding", "gzip");
            auto gzipRes = co_await client->Request(gzipRequest);
            server->SetResponseGzipMinBytes(0);
            const auto *vary = gzipRes._hasResponse ? gzipRes._response.GetHeader("vary") : NULL;
            CheckTrue((gzipRes._errCode == Status::Success) && (gzipRes.GetBody().size() == 128)
                && vary && (vary->find("Origin") != KERNEL_NS::LibString::npos)
                && (vary->find("Accept-Encoding") != KERNEL_NS::LibString::npos)
                , "multi accept-encoding and vary values are preserved");
        }
        {
            auto closingClient = KERNEL_NS::HttpClientFactory::Create(pollerMgr, "http://127.0.0.1:18080");
            closingClient->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(2));
            closingClient->SetGracefulCloseTimingForTest(20, 1000);
            closingClient->SetKeepAlivePool(true);
            closingClient->Init();
            auto first = co_await closingClient->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/hello"));
            auto done = std::make_shared<std::atomic_bool>(false);
            auto resultCode = std::make_shared<std::atomic<Int32>>(Status::Success);
            auto *closingRaw = closingClient.AsSelf();
            auto inFlight = [closingRaw, done, resultCode]() -> KERNEL_NS::CoTask<void>
            {
                auto res = co_await closingRaw->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/slow"));
                resultCode->store(res._errCode, std::memory_order_release);
                done->store(true, std::memory_order_release);
                co_return;
            };
            KERNEL_NS::RunRightNow(inFlight);
            // 先确保请求 driver 已持有活动连接许可, 否则首次 Shutdown 可能在重复调用前就已完成
            for(Int32 idx = 0; idx < 400 && (closingClient->GetActiveOriginConnectionCountForTest() == 0); ++idx)
                co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(1));
            CheckTrue(closingClient->GetActiveOriginConnectionCountForTest() > 0
                , "duplicate shutdown test enters active request state");

            auto shutdownDone = std::make_shared<std::atomic_bool>(false);
            auto firstShutdown = [closingRaw, shutdownDone]() -> KERNEL_NS::CoTask<void>
            {
                co_await closingRaw->Shutdown();
                shutdownDone->store(true, std::memory_order_release);
            };
            KERNEL_NS::RunRightNow(firstShutdown);

            // 重入调用必须立即返回; 当前协程不能据此提前 Release, 仍等待首次 Shutdown 完成
            co_await closingClient->Shutdown();
            const bool duplicateReturnedBeforeCompletion = !shutdownDone->load(std::memory_order_acquire);
            for(Int32 idx = 0; idx < 400 && !shutdownDone->load(std::memory_order_acquire); ++idx)
                co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(5));
            CheckTrue(duplicateReturnedBeforeCompletion && shutdownDone->load(std::memory_order_acquire)
                , "duplicate shutdown returns without adding another waiter");

            closingClient->SetPoolIdleTimeout(50); // 关闭后不得重建 sweep timer
            for(Int32 idx = 0; idx < 200 && !done->load(std::memory_order_acquire); ++idx)
                co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(5));
            CheckTrue((first._errCode == Status::Success) && done->load(std::memory_order_acquire)
                && (resultCode->load(std::memory_order_acquire) == Status::Http_SessionClosed)
                , "shutdown completes reused in-flight request without retry");
        }
        {
            // 显式关闭生命周期限制后, 半包 header 可以超过 30 秒等待, 不会被其他定时器关闭
            server->SetSessionLifetime(0);
            SOCKET sock = ConnectTestTcp(18080);
            bool completed = false;
            Int32 firstSent = 0;
            Int32 lastSent = 0;
            Int32 lastRecv = 0;
            KERNEL_NS::LibString raw;
            if(sock != INVALID_SOCKET)
            {
                const char firstPart[] = "GET /hello HTTP/1.1\r\nHost:x\r\n";
                firstSent = ::send(sock, firstPart, static_cast<Int32>(sizeof(firstPart) - 1), 0);
                co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(200));
                const char lastPart[] = "X-Test: y\r\n\r\n";
                lastSent = ::send(sock, lastPart, static_cast<Int32>(sizeof(lastPart) - 1), 0);
                co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(20));
                for(Int32 idx = 0; idx < 8 && !completed; ++idx)
                {
                    char buffer[1024];
                    lastRecv = ::recv(sock, buffer, static_cast<Int32>(sizeof(buffer)), 0);
                    if(lastRecv <= 0)
                        break;
                    raw.AppendData(buffer, lastRecv);
                    completed = raw.find("hello") != KERNEL_NS::LibString::npos;
                }
                CloseTestTcp(sock);
            }
            // 专项结束, 后续连接恢复默认 30 秒总生命周期
            server->SetSessionLifetime(30000);
            if(!completed)
                std::printf("[TIMEOUTDIAG] firstSent:%d lastSent:%d lastRecv:%d raw:%s\n", firstSent, lastSent, lastRecv, raw.c_str());
            CheckTrue(completed, "zero session lifetime disables expiration");
        }
        {
            // 确定性场景: 复用连接上的第二个 POST 被服务端接收后关闭, 不允许自动另建连接重发
            std::atomic<Int32> connectionCount{0};
            std::atomic_bool listenReady{false};
            std::thread rawServer([&]()
            {
                SOCKET listener = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
                if(listener == INVALID_SOCKET)
                    return;
                sockaddr_in addr = {};
                addr.sin_family = AF_INET;
                addr.sin_port = htons(18086);
                inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
                if((::bind(listener, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0)
                    || (::listen(listener, 2) != 0))
                {
                    CloseTestTcp(listener);
                    return;
                }
                listenReady.store(true, std::memory_order_release);

                const auto receiveRequest = [](SOCKET sock)
                {
#if CRYSTAL_TARGET_PLATFORM_WINDOWS
                    const DWORD recvTimeoutMs = 3000;
                    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&recvTimeoutMs), sizeof(recvTimeoutMs));
#else
                    timeval recvTimeout = {};
                    recvTimeout.tv_sec = 3;
                    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &recvTimeout, sizeof(recvTimeout));
#endif
                    std::string received;
                    for(Int32 idx = 0; idx < 30; ++idx)
                    {
                        char buffer[2048];
                        const Int32 bytes = ::recv(sock, buffer, static_cast<Int32>(sizeof(buffer)), 0);
                        if(bytes <= 0)
                            return false;
                        received.append(buffer, static_cast<size_t>(bytes));
                        if(received.find("\r\n\r\n") != std::string::npos)
                            return true;
                    }
                    return false;
                };
                static const char response[] = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: keep-alive\r\n\r\nok";

                SOCKET first = ::accept(listener, NULL, NULL);
                if(first != INVALID_SOCKET)
                {
                    connectionCount.fetch_add(1, std::memory_order_release);
                    if(receiveRequest(first))
                    {
                        ::send(first, response, static_cast<Int32>(sizeof(response) - 1), 0);
                        (void)receiveRequest(first);
                    }
                    CloseTestTcp(first);
                }

                // 旧行为会自动重试并接受第二条连接; 新行为不应再有连接
                fd_set readSet;
                FD_ZERO(&readSet);
                FD_SET(listener, &readSet);
                timeval wait = {};
                wait.tv_usec = 200 * 1000;
#if CRYSTAL_TARGET_PLATFORM_WINDOWS
                const Int32 selectRet = ::select(0, &readSet, NULL, NULL, &wait);
#else
                const Int32 selectRet = ::select(static_cast<Int32>(listener) + 1, &readSet, NULL, NULL, &wait);
#endif
                if(selectRet > 0)
                {
                    SOCKET retried = ::accept(listener, NULL, NULL);
                    if(retried != INVALID_SOCKET)
                    {
                        connectionCount.fetch_add(1, std::memory_order_release);
                        if(receiveRequest(retried))
                            ::send(retried, response, static_cast<Int32>(sizeof(response) - 1), 0);
                        CloseTestTcp(retried);
                    }
                }
                CloseTestTcp(listener);
            });

            for(Int32 idx = 0; idx < 100 && !listenReady.load(std::memory_order_acquire); ++idx)
                co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(1));
            auto postClient = KERNEL_NS::HttpClientFactory::Create(pollerMgr, "http://127.0.0.1:18086");
            postClient->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(2));
            postClient->SetPoolIdleTimeout(60000);
            postClient->SetKeepAlivePool(true);
            postClient->Init();
            auto first = co_await postClient->Request(KERNEL_NS::HttpPost::NewThreadLocal_HttpPost("/fire"));
            auto second = co_await postClient->Request(KERNEL_NS::HttpPost::NewThreadLocal_HttpPost("/fire"));
            rawServer.join();
            CheckTrue((first._errCode == Status::Success) && (second._errCode == Status::Http_SessionClosed)
                && (connectionCount.load(std::memory_order_acquire) == 1), "pooled connection failure never retries post");
            co_await postClient->Shutdown();
        }
        {
            auto res = co_await client->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/stream-error"));
            CheckTrue(res._errCode != Status::Success, "stream producer failure is not a complete chunked response");
        }
        {
            auto *head = KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/stream-head");
            head->SetMethod(KERNEL_NS::HttpMethodType::Head);
            auto headRes = co_await client->Request(head);
            auto nextRes = co_await client->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/hello"));
            CheckTrue((headRes._errCode == Status::Success) && headRes.GetBody().empty()
                && (nextRes._errCode == Status::Success) && (nextRes.GetBody() == "hello")
                , "head stream does not poison reused connection");
        }
        {
            auto res = co_await client->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/multi-cookie"));
            const auto cookies = res._hasResponse ? res._response.GetHeaderAll("set-cookie") : std::vector<KERNEL_NS::LibString>();
            CheckTrue((res._errCode == Status::Success) && (cookies.size() == 2)
                && (cookies[0] == "a=1") && (cookies[1] == "b=2"), "network response preserves multiple cookies");
        }
        {
            auto slowRedirect = KERNEL_NS::HttpClientFactory::Create(pollerMgr, "http://127.0.0.1:18080");
            slowRedirect->SetTimeout(KERNEL_NS::TimeSlice::FromMilliSeconds(150));
            slowRedirect->SetFollowRedirects(true);
            slowRedirect->Init();
            const Int64 beginMs = KERNEL_NS::LibTime::NowMilliTimestamp();
            auto res = co_await slowRedirect->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/redir-slow"));
            const Int64 elapsedMs = KERNEL_NS::LibTime::NowMilliTimestamp() - beginMs;
            CheckTrue((res._errCode != Status::Success) && (elapsedMs < 550), "redirect chain shares total deadline");
            co_await slowRedirect->Shutdown();
        }
        {
            auto limited = KERNEL_NS::HttpClientFactory::Create(pollerMgr, "http://127.0.0.1:18080");
            limited->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(2));
            limited->SetMaxInFlightRequests(1);
            limited->Init();
            auto done = std::make_shared<std::atomic<Int32>>(0);
            auto *limitedRaw = limited.AsSelf();
            auto slowRequest = [limitedRaw, done]() -> KERNEL_NS::CoTask<void>
            {
                (void)co_await limitedRaw->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/slow"));
                done->store(1, std::memory_order_release);
                co_return;
            };
            KERNEL_NS::RunRightNow(slowRequest);
            auto overloaded = co_await limited->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/hello"));
            for(Int32 idx = 0; idx < 200 && !done->load(std::memory_order_acquire); ++idx)
                co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(10));
            CheckTrue((overloaded._errCode == Status::Http_Overload) && done->load(std::memory_order_acquire)
                , "client max in-flight requests fails fast");
            co_await limited->Shutdown();
        }
        {
            auto limited = KERNEL_NS::HttpClientFactory::Create(pollerMgr, "http://127.0.0.1:18080");
            limited->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(2));
            limited->SetMaxInFlightRequests(1);
            limited->SetFollowRedirects(true);
            limited->Init();
            auto res = co_await limited->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/redir"));
            CheckTrue((res._errCode == Status::Success) && (res.GetBody() == "hello")
                , "single in-flight request retains admission across redirect hops");
            co_await limited->Shutdown();
        }
        {
            auto capped = KERNEL_NS::HttpClientFactory::Create(pollerMgr, "http://127.0.0.1:18080");
            capped->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(3));
            capped->SetMaxActiveConnectionsPerOrigin(1);
            capped->SetKeepAlivePool(true);
            capped->Init();
            auto done = std::make_shared<std::atomic<Int32>>(0);
            auto succeeded = std::make_shared<std::atomic<Int32>>(0);
            auto *raw = capped.AsSelf();
            auto request = [raw, done, succeeded](KERNEL_NS::LibString path, KERNEL_NS::LibString expected) -> KERNEL_NS::CoTask<void>
            {
                auto res = co_await raw->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet(path));
                if((res._errCode == Status::Success) && (res.GetBody() == expected))
                    succeeded->fetch_add(1, std::memory_order_acq_rel);
                done->fetch_add(1, std::memory_order_acq_rel);
                co_return;
            };
            KERNEL_NS::RunRightNow([request]() -> KERNEL_NS::CoTask<void>
            {
                co_await request("/slow", "slow");
            });
            co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(10));
            KERNEL_NS::RunRightNow([request]() -> KERNEL_NS::CoTask<void>
            {
                co_await request("/hello", "hello");
            });
            co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(10));
            const bool queued = (capped->GetActiveOriginConnectionCountForTest() == 1)
                && (capped->GetQueuedOriginRequestCountForTest() == 1);
            for(Int32 idx = 0; idx < 300 && (done->load(std::memory_order_acquire) != 2); ++idx)
                co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(10));
            CheckTrue(queued && (done->load(std::memory_order_acquire) == 2)
                && (succeeded->load(std::memory_order_acquire) == 2)
                && (capped->GetReusedSessionCountForTest() > 0)
                , "origin active connection limit queues and reuses session");
            co_await capped->Shutdown();
        }
        co_return;
    }

    // 路由注册: 单独函数, 避免大量 lambda 模板实例化集中在 RunNetworkTests
    static void RegisterHttpTestRoutes(KERNEL_NS::IHttpServer *server
        , std::atomic<Int32> *fireCount, std::atomic_bool *largeStarted)
    {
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
        server->Get("/large", [largeStarted](KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            largeStarted->store(true, std::memory_order_release);
            KERNEL_NS::LibString body;
            body.resize(32 * 1024 * 1024, 'x');
            res->SetKeepAlive(true);
            res->SetBody(body);
            co_return;
        });
        {
            auto echo = [](KERNEL_NS::HttpRequest *req, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
            {
                g_httpEchoHits.fetch_add(1, std::memory_order_release);
                res->SetBody(req->GetBody());
                co_return;
            };
            server->Post("/echo", echo);
            server->Route(KERNEL_NS::HttpMethodType::Put, "/echo", echo);
        }
        server->Post("/fire", [fireCount](KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            fireCount->fetch_add(1, std::memory_order_release);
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

        server->Get("/echo-host", [](KERNEL_NS::HttpRequest *req, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            if(auto *host = req->GetHeader("host"))
                res->SetBody(*host);
            co_return;
        });
        server->Get("/redir-host", [](KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            res->SetStatusCode(302);
            res->SetHeader("Location", "/echo-host");
            co_return;
        });
        server->Get("/redir-absolute-query", [](KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            res->SetStatusCode(302);
            res->SetHeader("Location", "http://127.0.0.1:18080/query?code=abc&state=xyz");
            co_return;
        });
        server->Get("/echo-multi-header", [](KERNEL_NS::HttpRequest *req, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            KERNEL_NS::LibString body;
            for(const auto &value : req->GetHeaderAll("x-multi"))
                body.AppendFormat("%s;", value.c_str());
            res->SetBody(body);
            co_return;
        });
        server->Get("/redir-multi-header", [](KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            res->SetStatusCode(302);
            res->SetHeader("Location", "/echo-multi-header");
            co_return;
        });
        server->Get("/echo-sensitive", [](KERNEL_NS::HttpRequest *req, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            const auto *apiKey = req->GetHeader("x-api-key");
            const auto *authorization = req->GetHeader("authorization");
            const auto *accept = req->GetHeader("accept");
            res->SetBody(KERNEL_NS::LibString().AppendFormat("key=%s;auth=%s;accept=%s"
                , apiKey ? apiKey->c_str() : "<null>", authorization ? authorization->c_str() : "<null>"
                , accept ? accept->c_str() : "<null>"));
            co_return;
        });
        server->Get("/redir-cross-header", [](KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            res->SetStatusCode(302);
            res->SetHeader("Location", "http://127.0.0.1:18080/echo-sensitive");
            co_return;
        });
        server->Post("/redir-cross-307", [](KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            res->SetStatusCode(307);
            res->SetHeader("Location", "http://127.0.0.1:18080/echo");
            co_return;
        });
        server->Get("/redir-slow", [](KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(100));
            res->SetStatusCode(302);
            res->SetHeader("Location", "/redir-slow");
            co_return;
        });
        server->Get("/stream-error", [](KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            auto counter = std::make_shared<Int32>(0);
            auto produceChunk = [counter](KERNEL_NS::LibString &chunk) -> Int32
            {
                if((*counter)++ == 0)
                {
                    chunk = "partial";
                    return Status::Success;
                }
                return Status::Error;
            };
            res->SetBodyStream(KERNEL_CREATE_CLOSURE_DELEGATE(produceChunk, Int32, KERNEL_NS::LibString &));
            co_return;
        });
        {
            auto streamHead = [](KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
            {
                auto counter = std::make_shared<Int32>(0);
                auto produceChunk = [counter](KERNEL_NS::LibString &chunk) -> Int32
                {
                    if((*counter)++ > 0)
                        return Status::Success;
                    chunk = "must-not-send";
                    return Status::Success;
                };
                res->SetBodyStream(KERNEL_CREATE_CLOSURE_DELEGATE(produceChunk, Int32, KERNEL_NS::LibString &));
                co_return;
            };
            server->Route(KERNEL_NS::HttpMethodType::Get, "/stream-head", streamHead);
            server->Route(KERNEL_NS::HttpMethodType::Head, "/stream-head", streamHead);
        }
        server->Get("/multi-cookie", [](KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            res->AddHeader("Set-Cookie", "a=1");
            res->AddHeader("Set-Cookie", "b=2");
            res->SetBody("ok");
            co_return;
        });

        server->Get("/gzip", [](KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            res->SetHeader("Content-Type", "text/plain; charset=utf-8");
            res->SetHeader("Content-Encoding", "gzip");
            res->SetBody(GzipEncodeForTest("hello-gzip"));
            co_return;
        });

        server->Get("/identity-response", [](KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            res->SetHeader("Content-Type", "text/plain; charset=utf-8");
            res->SetHeader("Content-Encoding", "identity");
            res->SetBody("identity-response");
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

        server->Get("/echo-auth", [](KERNEL_NS::HttpRequest *req, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            if(auto *auth = req->GetHeader("authorization"))
                res->SetBody(*auth);
            co_return;
        });

        server->Get("/redir-auth", [](KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            res->SetStatusCode(KERNEL_NS::HttpStatusCode::Found);
            res->SetHeader("Location", "/echo-auth");
            co_return;
        });

        server->Get("/method-echo", [](KERNEL_NS::HttpRequest *req, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            res->SetBody(KERNEL_NS::HttpMethodType::ToString(req->GetMethod()));
            co_return;
        });

        server->Get("/redir303", [](KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            res->SetStatusCode(303);
            res->SetHeader("Location", "/method-echo");
            co_return;
        });

        server->Post("/redir303-entity", [](KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            res->SetStatusCode(303);
            res->SetHeader("Location", "/entity-headers");
            co_return;
        });
        server->Post("/redir307-entity", [](KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            res->SetStatusCode(307);
            res->SetHeader("Location", "/entity-headers");
            co_return;
        });
        {
            auto entityHeaders = [](KERNEL_NS::HttpRequest *req, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
            {
                static const char *s_sourceHeaders[] =
                {
                    "content-type", "content-encoding", "content-md5", "digest", "content-digest"
                };
                static const char *s_resultHeaders[] =
                {
                    "X-Has-Content-Type", "X-Has-Content-Encoding", "X-Has-Content-MD5", "X-Has-Digest", "X-Has-Content-Digest"
                };
                for(UInt64 idx = 0; idx < (sizeof(s_sourceHeaders) / sizeof(s_sourceHeaders[0])); ++idx)
                    res->SetHeader(s_resultHeaders[idx], req->GetHeader(s_sourceHeaders[idx]) ? "1" : "0");
                if(const auto *signInput = req->GetHeader("x-sign-input"))
                    res->SetHeader("X-Sign-Input", *signInput);
                res->SetBody(req->GetBody());
                co_return;
            };
            server->Route(KERNEL_NS::HttpMethodType::Get, "/entity-headers", entityHeaders);
            server->Route(KERNEL_NS::HttpMethodType::Post, "/entity-headers", entityHeaders);
        }
        server->Route(KERNEL_NS::HttpMethodType::Head, "/head-hang", [](KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(500));
            res->SetBody("head-hang-done");
            co_return;
        });

        server->Get("/gzip-bomb", [](KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            const std::string plain(20 * 1024 * 1024, 'A');
            KERNEL_NS::LibString plainBody;
            plainBody.AppendData(plain.data(), plain.size());

            res->SetHeader("Content-Encoding", "gzip");
            res->SetBody(GzipEncodeForTest(plainBody));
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
        server->Get("/hang-short", [](KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            // 50ms handler 超时后、100ms 延迟关闭前返回, 用于验证超时后不会启动排队请求
            co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(75));
            res->SetBody("hang-short-done");
            co_return;
        });

        {
            auto headClHandler = [](KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
            {
                res->SetHeader("Content-Length", "999");
                res->SetBody("head-body");
                co_return;
            };
            server->Route(KERNEL_NS::HttpMethodType::Get, "/head-cl", headClHandler);
            server->Route(KERNEL_NS::HttpMethodType::Head, "/head-cl", headClHandler);
        }

        {
            auto methodHeader = [](KERNEL_NS::HttpRequest *req, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
            {
                res->SetHeader("X-Method", KERNEL_NS::HttpMethodType::ToString(req->GetMethod()));
                res->SetBody("method");
                co_return;
            };
            server->Route(KERNEL_NS::HttpMethodType::Get, "/method-header", methodHeader);
            server->Route(KERNEL_NS::HttpMethodType::Head, "/method-header", methodHeader);
        }

        {
            auto paramsApi = [](KERNEL_NS::HttpRequest *req, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
            {
                auto valueOrNull = [req](const char *key) -> KERNEL_NS::LibString
                {
                    auto *value = req->GetParam(key);
                    return value ? *value : KERNEL_NS::LibString("<null>");
                };

                KERNEL_NS::LibString body;
                body.AppendFormat("a=%s;s=%s;field=%s;missing=%s;count=%llu"
                    , valueOrNull("a").c_str()
                    , valueOrNull("s").c_str()
                    , valueOrNull("field").c_str()
                    , valueOrNull("missing").c_str()
                    , static_cast<UInt64>(req->GetParams().size()));
                res->SetBody(body);
                co_return;
            };
            server->Route(KERNEL_NS::HttpMethodType::Get, "/params-api", paramsApi);
            server->Route(KERNEL_NS::HttpMethodType::Post, "/params-api", paramsApi);
        }

        server->Get("/form-response", [](KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            res->SetHeader("Content-Type", "application/x-www-form-urlencoded");
            res->SetBody("code=0&msg=hello+world&p=a%2Fb");
            co_return;
        });

        server->Get("/form-response-gzip", [](KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            KERNEL_NS::LibString compressed;
            KERNEL_NS::HttpGzip::Compress("code=0&msg=gzip+ok", compressed);
            res->SetHeader("Content-Type", "application/x-www-form-urlencoded");
            res->SetHeader("Content-Encoding", "gzip");
            res->SetBody(compressed);
            co_return;
        });

        server->Get("/json-deep", [](KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            static const std::string s_deep = []
            {
                std::string body = "{\"a\":";
                body += std::string(80, '[');
                body += "1";
                body += std::string(80, ']');
                body += "}";
                return body;
            }();
            res->SetHeader("Content-Type", "application/json");
            res->SetBody(s_deep.data(), s_deep.size());
            co_return;
        });

        server->Get("/json-response", [](KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            res->SetHeader("Content-Type", "application/json");
            res->SetBody("{\"code\":0,\"msg\":\"ok\",\"nested\":{\"a\":1},\"list\":[1,2]}");
            co_return;
        });

        {
            auto jsonParams = [](KERNEL_NS::HttpRequest *req, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
            {
                auto valueOrNull = [req](const char *key) -> KERNEL_NS::LibString
                {
                    auto *value = req->GetParam(key);
                    return value ? *value : KERNEL_NS::LibString("<null>");
                };

                KERNEL_NS::LibString body;
                body.AppendFormat("name=%s;n=%s;nested=%s;list=%s;missing=%s;count=%llu"
                    , valueOrNull("name").c_str()
                    , valueOrNull("n").c_str()
                    , valueOrNull("nested").c_str()
                    , valueOrNull("list").c_str()
                    , valueOrNull("missing").c_str()
                    , static_cast<UInt64>(req->GetParams().size()));
                res->SetBody(body);
                co_return;
            };
            server->Route(KERNEL_NS::HttpMethodType::Post, "/json-params", jsonParams);
        }

        {
            auto paramsDemo = [](KERNEL_NS::HttpRequest *req, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
            {
                const std::string contentType = req->GetHeader("content-type")
                    ? std::string(*req->GetHeader("content-type")) : std::string("none");
                const bool isFormPost = (req->GetMethod() == KERNEL_NS::HttpMethodType::Post)
                    && (contentType.find("application/x-www-form-urlencoded") != std::string::npos);

                const KERNEL_NS::LibString fields = isFormPost ? ParseUrlEncodedFields(req->GetBody())
                    : ((req->GetMethod() == KERNEL_NS::HttpMethodType::Get) ? ParseUrlEncodedFields(req->GetQuery()) : KERNEL_NS::LibString());

                KERNEL_NS::LibString body;
                body.AppendFormat("method=%s;ct=%s;query=%s;body=%s;fields=%s"
                    , KERNEL_NS::HttpMethodType::ToString(req->GetMethod())
                    , contentType.c_str()
                    , req->GetQuery().c_str()
                    , req->GetBody().c_str()
                    , fields.c_str());
                res->SetBody(body);
                co_return;
            };
            server->Route(KERNEL_NS::HttpMethodType::Get, "/params-demo", paramsDemo);
            server->Route(KERNEL_NS::HttpMethodType::Post, "/params-demo", paramsDemo);
        }

        {
            auto echoContentType = [](KERNEL_NS::HttpRequest *req, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
            {
                if(auto *contentType = req->GetHeader("content-type"))
                    res->SetBody(*contentType);
                co_return;
            };
            server->Route(KERNEL_NS::HttpMethodType::Get, "/echo-content-type", echoContentType);
            server->Route(KERNEL_NS::HttpMethodType::Post, "/echo-content-type", echoContentType);
        }

        server->Post("/redir307-form-ct", [](KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            res->SetStatusCode(307);
            res->SetHeader("Location", "/echo-content-type");
            co_return;
        });

        server->Get("/redir-fragment", [](KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            res->SetStatusCode(302);
            res->SetHeader("Location", "/hello#section");
            co_return;
        });

        server->Get("/redir-query-only", [](KERNEL_NS::HttpRequest *req, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            if(req->GetQuery() == "page=2")
            {
                res->SetBody("page2");
                co_return;
            }

            res->SetStatusCode(302);
            res->SetHeader("Location", "?page=2");
            co_return;
        });

        server->Get("/redir-scheme-relative", [](KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            res->SetStatusCode(302);
            res->SetHeader("Location", "//127.0.0.1:18080/hello");
            co_return;
        });

        server->Post("/redir307-form", [](KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            res->SetStatusCode(307);
            res->SetHeader("Location", "/echo");
            co_return;
        });

        server->Post("/redir307-multipart", [](KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            res->SetStatusCode(307);
            res->SetHeader("Location", "/multipart-parse");
            co_return;
        });

        {
            auto redir303Head = [](KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
            {
                res->SetStatusCode(303);
                res->SetHeader("Location", "/method-header");
                co_return;
            };
            server->Route(KERNEL_NS::HttpMethodType::Get, "/redir303-head", redir303Head);
            server->Route(KERNEL_NS::HttpMethodType::Head, "/redir303-head", redir303Head);
        }

        server->Get("/redir-loop", [](KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            g_redirLoopHits.fetch_add(1, std::memory_order_release);
            res->SetStatusCode(302);
            res->SetHeader("Location", "/redir-loop");
            co_return;
        });

        server->Get("/stream-large", [](KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            auto counter = std::make_shared<Int32>(0);
            auto produceChunk = [counter](KERNEL_NS::LibString &chunk) -> Int32
            {
                if(*counter >= 64)
                    return Status::Success;

                ++(*counter);
                const std::string data(64 * 1024, 'C');
                chunk.AppendData(data.data(), data.size());
                return Status::Success;
            };
            auto *producer = KERNEL_CREATE_CLOSURE_DELEGATE(produceChunk, Int32, KERNEL_NS::LibString &);

            res->SetHeader("Content-Type", "application/octet-stream");
            res->SetBodyStream(producer);
            co_return;
        });

        server->Get("/too-large", [](KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            static const std::string s_large(8 * 1024 * 1024, 'B');
            KERNEL_NS::LibString body;
            body.AppendData(s_large.data(), s_large.size());
            res->SetBody(body);
            co_return;
        });

        server->Post("/multipart-parse", [](KERNEL_NS::HttpRequest *req, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            std::vector<KERNEL_NS::HttpRequest::FormPart> parts;
            const bool ok = req->ParseMultipart(parts);

            KERNEL_NS::LibString out;
            out.AppendFormat("ok=%d;count=%llu", ok ? 1 : 0, static_cast<UInt64>(parts.size()));
            for(const auto &part : parts)
                out.AppendFormat(";name=%s,file=%s,data=%s", part._name.c_str(), part._fileName.c_str(), part._data.c_str());

            res->SetHeader("Content-Type", "text/plain; charset=utf-8");
            res->SetBody(out);
            co_return;
        });

        server->Get("/redir-downgrade", [](KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            res->SetStatusCode(302);
            res->SetHeader("Location", "http://127.0.0.1:18080/hello");
            co_return;
        });

        server->Get("/gzip-multi", [](KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            KERNEL_NS::LibString first;
            KERNEL_NS::LibString second;
            KERNEL_NS::HttpGzip::Compress("abc", first);
            KERNEL_NS::HttpGzip::Compress("def", second);
            first.AppendData(second);

            res->SetHeader("Content-Encoding", "gzip");
            res->SetBody(first);
            co_return;
        });

        server->Get("/gzip-corrupt", [](KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            KERNEL_NS::LibString body;
            KERNEL_NS::HttpGzip::Compress("corrupt-body", body);
            if(body.size() > 0)
                body[body.size() - 1] = static_cast<char>(body[body.size() - 1] ^ 0xff);

            res->SetHeader("Content-Encoding", "gzip");
            res->SetBody(body);
            co_return;
        });

        server->Get("/redir-unsupported", [](KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            res->SetStatusCode(302);
            res->SetHeader("Location", "ftp://example.com/file");
            co_return;
        });
        server->Get("/auto-gzip-vary", [](KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            res->AddHeader("Vary", "Accept-Language");
            res->AddHeader("Vary", "Origin");
            KERNEL_NS::LibString body;
            body.resize(128, 'A');
            res->SetBody(body);
            co_return;
        });
        server->Get("/auto-gzip", [](KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            const std::string plain(4096, 'A');
            KERNEL_NS::LibString body;
            body.AppendData(plain.data(), plain.size());
            res->SetBody(body);
            co_return;
        });

        server->Get("/no-content", [](KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            res->SetStatusCode(KERNEL_NS::HttpStatusCode::NoContent);
            res->SetHeader("Content-Length", "14");
            res->SetBody("should-not-send");
            co_return;
        });

        server->Get("/not-modified", [](KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
        {
            res->SetStatusCode(KERNEL_NS::HttpStatusCode::NotModified);
            res->SetBody("should-not-send");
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

    }

    // 协议边界: CL 纠正、HEAD/204/304、100-continue、chunk 扩展
    static KERNEL_NS::CoTask<void> RunProtocolEdgeTests(KERNEL_NS::IHttpClient *client, KERNEL_NS::IHttpServer *server
        , KERNEL_NS::IPollerMgr *pollerMgr)
    {
        {
            auto res = co_await client->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/head-cl"));
            CheckTrue(res._errCode == Status::Success && res.GetBody() == "head-body", "response content-length recomputed from body");
        }
        {
            auto *req = KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/head-cl");
            req->SetMethod(KERNEL_NS::HttpMethodType::Head);
            auto res = co_await client->Request(req);
            auto *length = res._hasResponse ? res._response.GetHeader("content-length") : NULL;
            CheckTrue(res._errCode == Status::Success && res.GetBody().empty() && (length != NULL) && (*length == "9")
                , "head response keeps content-length of body");
        }
        {
            auto res = co_await client->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/no-content"));
            CheckTrue(res._errCode == Status::Success && res.GetStatusCode() == 204 && res.GetBody().empty()
                && (!res._hasResponse || (res._response.GetHeader("content-length") == NULL))
                , "204 response has no body and no content-length");
        }
        {
            auto res = co_await client->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/not-modified"));
            CheckTrue(res._errCode == Status::Success && res.GetStatusCode() == 304 && res.GetBody().empty()
                , "304 response has no body");
        }
        {
            // gzip 多 member 拼接
            auto res = co_await client->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/gzip-multi"));
            CheckTrue(res._errCode == Status::Success && res.GetBody() == "abcdef", "gzip multi member response decoded");
        }
        {
            // gzip CRC/ISIZE 校验: 破坏 trailer 应拒绝
            auto res = co_await client->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/gzip-corrupt"));
            CheckTrue(res._errCode != Status::Success, "gzip corrupted response rejected");
        }
        {
            // 服务端自动 gzip(阈值 100): 客户端应解压回原文
            server->SetResponseGzipMinBytes(100);
            auto res = co_await client->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/auto-gzip"));
            CheckTrue(res._errCode == Status::Success && (res.GetBody().size() == 4096) && (res.GetBody()[0] == 'A')
                , "server auto gzip response compressed and client decodes");

            auto *noGzipReq = KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/auto-gzip");
            noGzipReq->SetHeader("Accept-Encoding", "gzip;q=0");
            auto noGzipRes = co_await client->Request(noGzipReq);
            CheckTrue(noGzipRes._errCode == Status::Success && (noGzipRes.GetBody().size() == 4096)
                && !noGzipRes._response.GetHeader("vary"), "server skips auto gzip when accept-encoding q=0");

            KERNEL_NS::LibString explicitRejectRaw;
            const bool explicitRejectOk = co_await RawExchangeAsync(18080
                , "GET /auto-gzip HTTP/1.1\r\nHost:x\r\nAccept-Encoding: gzip;q=0, *;q=1\r\nConnection: close\r\n\r\n"
                , explicitRejectRaw, "\r\n\r\n");
            CheckTrue(explicitRejectOk && (explicitRejectRaw.tolower().find("content-encoding: gzip") == KERNEL_NS::LibString::npos)
                , "explicit gzip q0 overrides wildcard in one header");

            KERNEL_NS::LibString splitRejectRaw;
            const bool splitRejectOk = co_await RawExchangeAsync(18080
                , "GET /auto-gzip HTTP/1.1\r\nHost:x\r\nAccept-Encoding: gzip;q=0\r\nAccept-Encoding: *;q=1\r\nConnection: close\r\n\r\n"
                , splitRejectRaw, "\r\n\r\n");
            CheckTrue(splitRejectOk && (splitRejectRaw.tolower().find("content-encoding: gzip") == KERNEL_NS::LibString::npos)
                , "explicit gzip q0 overrides wildcard across repeated headers");

            // 重复构造Connection: close的大响应, 覆盖异步入队、序列化与优雅关闭之间的时序窗口
            bool repeatedCloseOk = true;
            for(Int32 idx = 0; idx < 128; ++idx)
            {
                KERNEL_NS::LibString raw;
                const bool exchanged = co_await RawExchangeAsync(18080
                    , (idx % 2 == 0)
                        ? "GET /auto-gzip HTTP/1.1\r\nHost:x\r\nAccept-Encoding: gzip;q=0, *;q=1\r\nConnection: close\r\n\r\n"
                        : "GET /auto-gzip HTTP/1.1\r\nHost:x\r\nAccept-Encoding: gzip;q=0\r\nAccept-Encoding: *;q=1\r\nConnection: close\r\n\r\n"
                    , raw, "\r\n\r\n");
                if(!exchanged || (raw.tolower().find("content-encoding: gzip") != KERNEL_NS::LibString::npos))
                {
                    repeatedCloseOk = false;
                    break;
                }
            }
            CheckTrue(repeatedCloseOk, "repeated gzip q0 close responses flush before close");

            KERNEL_NS::LibString wildcardRaw;
            const bool wildcardOk = co_await RawExchangeAsync(18080
                , "GET /auto-gzip HTTP/1.1\r\nHost:x\r\nAccept-Encoding: *;q=1\r\nConnection: close\r\n\r\n"
                , wildcardRaw, "\r\n\r\n");
            CheckTrue(wildcardOk && (wildcardRaw.tolower().find("content-encoding: gzip") != KERNEL_NS::LibString::npos)
                , "wildcard accept encoding allows gzip");
            server->SetResponseGzipMinBytes(0);
        }
        {
            // multipart 服务端解析(字段 + 附件)
            auto *req = KERNEL_NS::HttpPost::NewThreadLocal_HttpPost("/multipart-parse");
            req->AddParam("field", "value");
            req->AddFormFile("file", "a.txt", "text/plain", "file-data");
            auto res = co_await client->Request(req);
            const bool ok = (res._errCode == Status::Success)
                && (res.GetBody().find("ok=1;count=2") != KERNEL_NS::LibString::npos)
                && (res.GetBody().find("name=field,file=,data=value") != KERNEL_NS::LibString::npos)
                && (res.GetBody().find("name=file,file=a.txt,data=file-data") != KERNEL_NS::LibString::npos);
            CheckTrue(ok, "server parses multipart form data");
        }
        {
            // 307 重定向保留 AddParam 自动构造的 form body
            auto *req = KERNEL_NS::HttpPost::NewThreadLocal_HttpPost("/redir307-form");
            req->AddParam("a", "b");
            auto res = co_await client->Request(req);
            CheckTrue(res._errCode == Status::Success && res.GetBody() == "a=b"
                , "307 redirect keeps form post body");
        }
        {
            // 307 重定向保留 multipart 自动构造的 body
            auto *req = KERNEL_NS::HttpPost::NewThreadLocal_HttpPost("/redir307-multipart");
            req->AddFormFile("file", "b.txt", "text/plain", "multipart307");
            auto res = co_await client->Request(req);
            CheckTrue(res._errCode == Status::Success
                && (res.GetBody().find("ok=1;count=1") != KERNEL_NS::LibString::npos)
                && (res.GetBody().find("multipart307") != KERNEL_NS::LibString::npos)
                , "307 redirect keeps multipart body");
        }
        {
            // 池会话频繁被服务端关闭时, 幂等 PUT 的 form body 重试仍应成功
            server->SetSessionLifetime(20);
            {
                auto retryClient = KERNEL_NS::HttpClientFactory::Create(pollerMgr, "http://127.0.0.1:18080");
                retryClient->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(2));
                retryClient->SetPoolIdleTimeout(60000);
                retryClient->SetKeepAlivePool(true);
                retryClient->Init();

                bool allOk = true;
                for(Int32 idx = 0; idx < 10; ++idx)
                {
                    auto *req = KERNEL_NS::HttpRequest::NewThreadLocal_HttpRequest(KERNEL_NS::HttpMethodType::Put, "/echo");
                    req->AddParam("a", "v");
                    auto res = co_await retryClient->Request(req);
                    if((res._errCode != Status::Success) || (res.GetBody() != "a=v"))
                    {
                        allOk = false;
                        break;
                    }
                    co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(40));
                }
                CheckTrue(allOk, "pool retry keeps idempotent form body");
                co_await retryClient->Shutdown();
            }
            server->SetSessionLifetime(30000);
        }
        {
            // https -> http 降级: 默认拦截, 允许后放行
            auto secureClient = KERNEL_NS::HttpClientFactory::Create(pollerMgr, "https://127.0.0.1:18443");
            secureClient->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(3));
            secureClient->SetKeepAlivePool(false);
            secureClient->SetTlsVerifyPeer(false);
            secureClient->SetFollowRedirects(true);
            secureClient->Init();

            auto blockedRes = co_await secureClient->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/redir-downgrade"));
            CheckTrue(blockedRes._errCode == Status::Http_BadUrl, "https to http downgrade blocked by default");

            secureClient->SetAllowHttpsToHttpDowngrade(true);
            auto allowedRes = co_await secureClient->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/redir-downgrade"));
            CheckTrue(allowedRes._errCode == Status::Success && allowedRes.GetBody() == "hello"
                , "https to http downgrade allowed when enabled");

            KERNEL_NS::LibString largePlain;
            largePlain.resize(256 * 1024, 'T');
            auto *largeTls = KERNEL_NS::HttpPost::NewThreadLocal_HttpPost("/echo");
            largeTls->SetHeader("Content-Type", "application/octet-stream");
            largeTls->SetBody(largePlain);
            auto largeTlsRes = co_await secureClient->Request(largeTls);
            if((largeTlsRes._errCode != Status::Success) || (largeTlsRes.GetBody() != largePlain))
                std::printf("[TLSDIAG] err:%d hasResponse:%d status:%d body:%llu\n", largeTlsRes._errCode
                    , largeTlsRes._hasResponse ? 1 : 0, largeTlsRes.GetStatusCode()
                    , static_cast<UInt64>(largeTlsRes.GetBody().size()));
            CheckTrue((largeTlsRes._errCode == Status::Success) && (largeTlsRes.GetBody() == largePlain)
                , "https plaintext larger than tls read buffer round trips");
            co_await secureClient->Shutdown();
        }
        {
            // 对端只发 TLS close_notify 而保持 TCP 时, 新会话仍必须由最长生命周期定时器兜底回收
            server->SetSessionLifetime(100);
            const Int32 liveBefore = server->GetLiveCountForTest();
            std::atomic_bool closeSent{false};
            std::atomic_bool releaseClient{false};
            std::thread worker([closeSentPtr = &closeSent, releaseClientPtr = &releaseClient]()
            {
                (void)RunTlsCloseNotifyClient(18443, closeSentPtr, releaseClientPtr);
            });
            for(Int32 idx = 0; (idx < 2000) && !closeSent.load(std::memory_order_acquire); ++idx)
                co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(1));
            Int32 liveAfter = server->GetLiveCountForTest();
            for(Int32 idx = 0; (idx < 100) && closeSent.load(std::memory_order_acquire) && (liveAfter != liveBefore); ++idx)
            {
                co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(10));
                liveAfter = server->GetLiveCountForTest();
            }
            releaseClient.store(true, std::memory_order_release);
            worker.join();
            server->SetSessionLifetime(30000);
            std::printf("[TLSPROBE] closeSent:%d liveBefore:%d liveAfter:%d\n"
                , closeSent.load(std::memory_order_acquire) ? 1 : 0, liveBefore, liveAfter);
            CheckTrue(closeSent.load(std::memory_order_acquire) && (liveAfter == liveBefore)
                , "tls close notify session reclaimed by lifetime fallback");
            co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(20));
        }
        {
            std::atomic_bool ready{false};
            const KERNEL_NS::LibString response = "HTTP/1.1 200 OK\r\n\r\npartial";
            std::thread worker([&]()
            {
                (void)RunRawTlsEofServer(18087, "test_http_v2_cert.pem", "test_http_v2_key.pem", response, false, &ready);
            });
            for(Int32 idx = 0; idx < 100 && !ready.load(std::memory_order_acquire); ++idx)
                co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(1));
            auto client = KERNEL_NS::HttpClientFactory::Create(pollerMgr, "https://127.0.0.1:18087");
            client->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(2));
            client->SetTlsVerifyPeer(false);
            client->Init();
            auto res = co_await client->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/"));
            worker.join();
            CheckTrue((res._errCode != Status::Success) && !res._hasResponse
                , "tls eof without close_notify is not a successful truncated response");
            co_await client->Shutdown();
        }
        {
            std::atomic_bool ready{false};
            const KERNEL_NS::LibString response = "HTTP/1.1 200 OK\r\n\r\ncomplete";
            std::thread worker([&]()
            {
                (void)RunRawTlsEofServer(18088, "test_http_v2_cert.pem", "test_http_v2_key.pem", response, true, &ready);
            });
            for(Int32 idx = 0; idx < 100 && !ready.load(std::memory_order_acquire); ++idx)
                co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(1));
            auto client = KERNEL_NS::HttpClientFactory::Create(pollerMgr, "https://127.0.0.1:18088");
            client->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(2));
            client->SetTlsVerifyPeer(false);
            client->SetKeepAlivePool(true);
            client->Init();
            auto res = co_await client->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/"));
            worker.join();
            if((res._errCode != Status::Success) || (res.GetBody() != "complete") || (client->GetPooledSessionCountForTest() != 0))
                std::printf("[TLSEOF_DIAG] err:%d body:%s pool:%d\n", res._errCode, res.GetBody().c_str(), client->GetPooledSessionCountForTest());
            CheckTrue((res._errCode == Status::Success) && (res.GetBody() == "complete")
                && (client->GetPooledSessionCountForTest() == 0), "tls close_notify completes eof response without pool reuse");
            co_await client->Shutdown();
        }
        {
            std::atomic_bool ready{false};
            std::thread worker([&]()
            {
                (void)RunRawTcpEofGzipServer(18089, "hello", &ready);
            });
            for(Int32 idx = 0; idx < 100 && !ready.load(std::memory_order_acquire); ++idx)
                co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(1));
            auto client = KERNEL_NS::HttpClientFactory::Create(pollerMgr, "http://127.0.0.1:18089");
            client->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(2));
            client->Init();
            auto res = co_await client->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/"));
            worker.join();
            CheckTrue((res._errCode == Status::Success) && (res.GetBody() == "hello")
                , "eof-delimited gzip response is decompressed");
            co_await client->Shutdown();
        }
        {
            // 运行时修改池空闲超时: sweep 间隔应随之重建
            auto runtimePool = KERNEL_NS::HttpClientFactory::Create(pollerMgr, "http://127.0.0.1:18080");
            runtimePool->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(2));
            runtimePool->SetPoolIdleTimeout(60000);
            runtimePool->SetKeepAlivePool(true);
            runtimePool->Init();

            auto res = co_await runtimePool->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/hello"));
            CheckTrue(res._errCode == Status::Success, "runtime pool idle request ok");

            runtimePool->SetPoolIdleTimeout(50);
            for(Int32 idx = 0; idx < 60 && runtimePool->GetPooledSessionCountForTest() > 0; ++idx)
                co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(20));
            CheckTrue(runtimePool->GetPooledSessionCountForTest() == 0, "runtime pool idle timeout takes effect");
            co_await runtimePool->Shutdown();
        }
        co_return;
    }

    // 压力/边界: 303 HEAD、重定向上限、OPTIONS、池上限 0、并发、超大响应、DNS/握手失败
    static KERNEL_NS::CoTask<void> RunStressTests(KERNEL_NS::IHttpClient *client, KERNEL_NS::IPollerMgr *pollerMgr)
    {
        {
            auto *req = KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/redir303-head");
            req->SetMethod(KERNEL_NS::HttpMethodType::Head);
            auto res = co_await client->Request(req);
            auto *method = res._hasResponse ? res._response.GetHeader("x-method") : NULL;
            CheckTrue(res._errCode == Status::Success && (method != NULL) && (*method == "HEAD")
                , "303 redirect keeps head method");
        }
        {
            g_redirLoopHits.store(0, std::memory_order_release);
            auto res = co_await client->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/redir-loop"));
            CheckTrue(res._errCode == Status::Success && (res.GetStatusCode() == 302)
                && (g_redirLoopHits.load(std::memory_order_acquire) == 6)
                , "redirect stops after 5 follows");
        }
        {
            auto *req = KERNEL_NS::HttpRequest::NewThreadLocal_HttpRequest(KERNEL_NS::HttpMethodType::Options, "/hello");
            auto res = co_await client->Request(req);
            auto *allow = res._hasResponse ? res._response.GetHeader("allow") : NULL;
            CheckTrue(res._errCode == Status::Success && (res.GetStatusCode() == 405)
                && (allow != NULL) && (allow->find("GET") != KERNEL_NS::LibString::npos)
                , "options on existing path returns 405 with allow");
        }
        {
            auto noIdle = KERNEL_NS::HttpClientFactory::Create(pollerMgr, "http://127.0.0.1:18080");
            noIdle->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(2));
            noIdle->SetPoolMaxIdlePerHost(0);
            noIdle->SetKeepAlivePool(true);
            noIdle->Init();
            auto res = co_await noIdle->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/hello"));
            CheckTrue(res._errCode == Status::Success && (noIdle->GetPooledSessionCountForTest() == 0)
                , "pool max idle 0 closes session after response");
            co_await noIdle->Shutdown();
        }
        {
            auto defaultShort = KERNEL_NS::HttpClientFactory::Create(pollerMgr, "http://127.0.0.1:18080");
            defaultShort->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(2));
            defaultShort->Init();
            auto res = co_await defaultShort->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/hello"));
            CheckTrue((res._errCode == Status::Success) && (defaultShort->GetPooledSessionCountForTest() == 0)
                , "client keep alive pool is disabled by default");
            co_await defaultShort->Shutdown();
        }
        {
            // 同一 client 两个在途请求(共享状态用 shared_ptr, 避免超时后协程写栈内存)
            auto doneCount = std::make_shared<std::atomic<Int32>>(0);
            auto failCount = std::make_shared<std::atomic<Int32>>(0);
            auto first = [client, doneCount, failCount]() -> KERNEL_NS::CoTask<void>
            {
                auto res = co_await client->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/hello"));
                if(res._errCode != Status::Success)
                    failCount->fetch_add(1, std::memory_order_release);
                doneCount->fetch_add(1, std::memory_order_release);
                co_return;
            };

            KERNEL_NS::RunRightNow(first);
            KERNEL_NS::RunRightNow(first);

            for(Int32 idx = 0; idx < 200 && (doneCount->load(std::memory_order_acquire) < 2); ++idx)
                co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(10));

            CheckTrue((doneCount->load(std::memory_order_acquire) == 2) && (failCount->load(std::memory_order_acquire) == 0)
                , "concurrent requests on same client");
        }
        {
            auto limited = KERNEL_NS::HttpClientFactory::Create(pollerMgr, "http://127.0.0.1:18080");
            limited->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(3));
            limited->SetMaxBodyBytes(1024 * 1024);
            limited->Init();
            auto res = co_await limited->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/too-large"));
            KERNEL_NS::LibString oversizedMsg;
            oversizedMsg.AppendFormat("oversized response rejected err:%d", res._errCode);
            CheckTrue(res._errCode == Status::Http_BodyTooLarge, oversizedMsg.c_str());
            co_await limited->Shutdown();
        }
        {
            auto dnsClient = KERNEL_NS::HttpClientFactory::Create(pollerMgr, "http://no-such-host-crystal.invalid:80");
            dnsClient->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(1));
            dnsClient->SetKeepAlivePool(false);
            dnsClient->Init();
            auto res = co_await dnsClient->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/"));
            CheckTrue(res._errCode != Status::Success, "dns failure reports error");
            co_await dnsClient->Shutdown();
        }
        {
            auto handshake = KERNEL_NS::HttpClientFactory::Create(pollerMgr, "https://127.0.0.1:18080");
            handshake->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(2));
            handshake->SetKeepAlivePool(false);
            handshake->SetTlsVerifyPeer(false);
            handshake->Init();
            auto res = co_await handshake->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/hello"));
            CheckTrue(res._errCode != Status::Success, "tls handshake against plain http fails");
            co_await handshake->Shutdown();
        }
        co_return;
    }

    /*
     * 验证正常响应之后的额外数据不会污染连接池, 且当前有效响应仍能正常交付
     * 调用方必须 co_await, 完成表示客户端、原始对端线程及 Session 均已结束
     * @param pollerMgr 测试网络环境, 生命周期覆盖整个协程, 由外层持有
     * @param port 当前用例独占的本地监听端口
     * @param mode ExtraResponseTestMode 之一, 覆盖同批半包、完整额外响应和空闲期半包
     * @param name CheckTrue 输出的用例名称, 调用方保证其生命周期覆盖当前协程
     */
    static KERNEL_NS::CoTask<void> RunPoolExtraResponseCase(KERNEL_NS::IPollerMgr *pollerMgr, UInt16 port, Int32 mode, const char *name)
    {
        std::atomic_bool listenReady{false};
        std::atomic_bool responseReceived{false};
        bool serverOk = false;
        auto *listenReadyPtr = &listenReady;
        auto *responseReceivedPtr = &responseReceived;
        std::thread serverThread([port, mode, listenReadyPtr, responseReceivedPtr, &serverOk]()
        {
            serverOk = RunRawExtraResponseServer(port, mode, listenReadyPtr, responseReceivedPtr);
        });
        for(Int32 idx = 0; (idx < 100) && !listenReady.load(std::memory_order_acquire); ++idx)
            co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(10));

        KERNEL_NS::LibString baseUrl;
        baseUrl.AppendFormat("http://127.0.0.1:%hu", port);
        auto client = KERNEL_NS::HttpClientFactory::Create(pollerMgr, baseUrl);
        client->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(2));
        client->SetKeepAlivePool(true);
        client->SetPoolIdleTimeout(5000);
        client->Init();
        auto res = co_await client->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/"));
        responseReceived.store(true, std::memory_order_release);

        // 同批模式应立即禁止回池; 空闲期模式等待 I/O 控制通知和关闭事件移除池项
        for(Int32 idx = 0; (idx < 200) && (client->GetPooledSessionCountForTest() != 0); ++idx)
            co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(5));
        const auto *connection = res.GetHeader("connection");
        const bool responseOk = (res._errCode == Status::Success) && (res.GetBody() == "first")
            && connection && (*connection == "keep-alive");
        const bool isolated = (client->GetPooledSessionCountForTest() == 0);
        co_await client->Shutdown();
        serverThread.join();
        CheckTrue(responseOk && isolated && serverOk, name);
    }

    /*
     * 验证额外响应 TLS 记录前缀在空闲后或与正常响应同批到达时都会阻止连接复用
     * 调用方必须 co_await, 完成表示客户端、原始 TLS 对端线程及 Session 均已结束
     * @param pollerMgr 测试网络环境, 生命周期覆盖整个协程, 由外层持有
     * @param port 当前用例独占的本地 TLS 监听端口
     * @param certFile 测试服务端 PEM 证书路径, 由调用方保持有效
     * @param keyFile 测试服务端 PEM 私钥路径, 由调用方保持有效
     * @param prefixWithFirst true 验证同批残留, false 验证空闲后到达
     * @param name CheckTrue 输出的用例名称, 调用方保证其生命周期覆盖当前协程
     */
    static KERNEL_NS::CoTask<void> RunPoolTlsPartialCase(KERNEL_NS::IPollerMgr *pollerMgr, UInt16 port, const char *certFile, const char *keyFile, bool prefixWithFirst, const char *name)
    {
        std::atomic_bool listenReady{false};
        std::atomic_bool responseReceived{false};
        std::atomic_bool allowRemaining{false};
        bool serverOk = false;
        auto *listenReadyPtr = &listenReady;
        auto *responseReceivedPtr = &responseReceived;
        auto *allowRemainingPtr = &allowRemaining;
        std::thread serverThread([port, certFile, keyFile, prefixWithFirst, listenReadyPtr, responseReceivedPtr, allowRemainingPtr, &serverOk]()
        {
            serverOk = RunRawTlsPartialServer(port, certFile, keyFile, prefixWithFirst, listenReadyPtr, responseReceivedPtr, allowRemainingPtr);
        });
        for(Int32 idx = 0; (idx < 100) && !listenReady.load(std::memory_order_acquire); ++idx)
            co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(10));

        KERNEL_NS::LibString baseUrl;
        baseUrl.AppendFormat("https://127.0.0.1:%hu", port);
        auto client = KERNEL_NS::HttpClientFactory::Create(pollerMgr, baseUrl);
        client->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(3));
        client->SetKeepAlivePool(true);
        client->SetPoolIdleTimeout(5000);
        client->SetTlsVerifyPeer(false);
        client->Init();
        auto res = co_await client->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/"));
        responseReceived.store(true, std::memory_order_release);

        // 必须在剩余密文允许发送前完成判断, 防止把后续明文识别误当成前缀隔离证据
        for(Int32 idx = 0; (idx < 200) && (client->GetPooledSessionCountForTest() != 0); ++idx)
            co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(5));
        const auto *connection = res.GetHeader("connection");
        const bool responseOk = (res._errCode == Status::Success) && (res.GetBody() == "first")
            && connection && (*connection == "keep-alive");
        const bool isolatedBeforeCompletion = (client->GetPooledSessionCountForTest() == 0);
        allowRemaining.store(true, std::memory_order_release);
        co_await client->Shutdown();
        serverThread.join();
        CheckTrue(responseOk && isolatedBeforeCompletion && serverOk, name);
    }

    // 裸 socket/压力/限制: OPTIONS *、CONNECT/TRACE、header 量、HTTP1.0 keep-alive、大流式、并发、RST、过期证书、TLS 版本
    static KERNEL_NS::CoTask<void> RunRawAndStressTests(KERNEL_NS::Poller *owner, KERNEL_NS::IPollerMgr *pollerMgr
        , KERNEL_NS::IHttpClient *client, KERNEL_NS::IHttpServer *server)
    {
        co_await RunPoolExtraResponseCase(pollerMgr, 18091, SamePacketPartial, "pool rejects same-packet partial extra response");
        co_await RunPoolExtraResponseCase(pollerMgr, 18092, SamePacketFull, "pool rejects same-packet complete extra response");
        co_await RunPoolExtraResponseCase(pollerMgr, 18093, IdlePartial, "pool rejects partial response arriving while idle");
        co_await RunPoolTlsPartialCase(pollerMgr, 18094, "test_http_v2_cert.pem", "test_http_v2_key.pem", false, "pool rejects idle partial tls record before completion");
        co_await RunPoolTlsPartialCase(pollerMgr, 18095, "test_http_v2_cert.pem", "test_http_v2_key.pem", true, "pool rejects same-read partial tls record before completion");
        {
            // 一个 200ms 慢请求占住 handler, 后续 129 个请求打满并超过每 Session 的 128 排队上限
            SOCKET overflowSock = ConnectTestTcp(18080);
            KERNEL_NS::LibString pipelined = "GET /slow HTTP/1.1\r\nHost:x\r\n\r\n";
            for(Int32 idx = 0; idx < 129; ++idx)
                pipelined.AppendData("GET /hello HTTP/1.1\r\nHost:x\r\n\r\n");
            bool sentAll = overflowSock != INVALID_SOCKET;
            UInt64 sent = 0;
            while(sentAll && (sent < pipelined.size()))
            {
                const Int32 bytes = ::send(overflowSock, pipelined.data() + sent, static_cast<Int32>(pipelined.size() - sent), 0);
                if(bytes <= 0)
                {
                    sentAll = false;
                    break;
                }
                sent += static_cast<UInt64>(bytes);
            }
            KERNEL_NS::LibString response;
            bool gotActiveResponse = false;
            if(sentAll)
            {
                SetTestSocketNonBlock(overflowSock);
                gotActiveResponse = co_await PollTestSocket(overflowSock, response, "slow", false, 2500);
            }
            if(overflowSock != INVALID_SOCKET)
                CloseTestTcp(overflowSock);
            CheckTrue(gotActiveResponse && (response.find("HTTP/1.1 200") != KERNEL_NS::LibString::npos)
                , "pipeline queue overflow still flushes the active response");
        }
        {
            // drain 状态不得吞掉 handler 超时: 同样的溢出场景在 50ms 后必须先收到 504 再关闭
            server->SetHandlerTimeout(50);
            SOCKET timeoutOverflowSock = ConnectTestTcp(18080);
            KERNEL_NS::LibString pipelined = "GET /slow HTTP/1.1\r\nHost:x\r\n\r\n";
            for(Int32 idx = 0; idx < 129; ++idx)
                pipelined.AppendData("GET /hello HTTP/1.1\r\nHost:x\r\n\r\n");
            bool sentAll = timeoutOverflowSock != INVALID_SOCKET;
            UInt64 sent = 0;
            while(sentAll && (sent < pipelined.size()))
            {
                const Int32 bytes = ::send(timeoutOverflowSock, pipelined.data() + sent, static_cast<Int32>(pipelined.size() - sent), 0);
                if(bytes <= 0)
                {
                    sentAll = false;
                    break;
                }
                sent += static_cast<UInt64>(bytes);
            }
            KERNEL_NS::LibString response;
            bool gotTimeoutResponse = false;
            if(sentAll)
            {
                SetTestSocketNonBlock(timeoutOverflowSock);
                gotTimeoutResponse = co_await PollTestSocket(timeoutOverflowSock, response, "504 Gateway Timeout", false, 2500);
            }
            if(timeoutOverflowSock != INVALID_SOCKET)
                CloseTestTcp(timeoutOverflowSock);
            server->SetHandlerTimeout(0);
            CheckTrue(gotTimeoutResponse, "pipeline queue overflow still applies handler timeout");
        }
        {
            KERNEL_NS::LibString response;
            const KERNEL_NS::LibString request = "GET /chunked HTTP/1.0\r\nHost:x\r\n\r\n";
            const bool exchanged = co_await RawExchangeAsync(18080, request, response, "HTTP/1.0");
            if(!exchanged || (response.find("Transfer-Encoding") != KERNEL_NS::LibString::npos)
                || (response.find("Content-Length: 16") == KERNEL_NS::LibString::npos))
                std::printf("[HTTP10_DIAG] exchanged:%d raw:%s\n", exchanged ? 1 : 0, response.c_str());
            CheckTrue(exchanged
                && (response.find("Transfer-Encoding") == KERNEL_NS::LibString::npos)
                && (response.find("Content-Length: 16") != KERNEL_NS::LibString::npos)
                , "http1.0 response uses content-length instead of chunked");
        }
        {
            KERNEL_NS::LibString response;
            const bool exchanged = co_await RawExchangeAsync(18080
                , "POST /echo HTTP/1.0\r\nHost:x\r\nExpect: 100-continue\r\nContent-Length: 5\r\nConnection: close\r\n\r\nhello"
                , response, "hello");
            CheckTrue(exchanged && (response.find("100 Continue") == KERNEL_NS::LibString::npos)
                && (response.find("HTTP/1.0 200") != KERNEL_NS::LibString::npos)
                , "http1.0 expect receives final response without interim response");

            // 连续128个HTTP/1.0 Expect请求验证最终响应不会被提前关闭吞掉
            bool repeatedFinalOk = true;
            for(Int32 idx = 0; idx < 128; ++idx)
            {
                KERNEL_NS::LibString raw;
                const bool exchanged = co_await RawExchangeAsync(18080
                    , "POST /echo HTTP/1.0\r\nHost:x\r\nExpect: 100-continue\r\nContent-Length: 5\r\nConnection: close\r\n\r\nhello"
                    , raw, "hello");
                if(!exchanged || (raw.find("100 Continue") != KERNEL_NS::LibString::npos)
                    || (raw.find("HTTP/1.0 200") == KERNEL_NS::LibString::npos))
                {
                    repeatedFinalOk = false;
                    break;
                }
            }
            CheckTrue(repeatedFinalOk, "repeated http1.0 expect final responses flush before close");
        }
        {
            KERNEL_NS::LibString response;
            const bool exchanged = co_await RawExchangeAsync(18080
                , "POST /echo HTTP/1.0\r\nHost:x\r\nContent-Length: invalid\r\n\r\n"
                , response, "HTTP/1.0 400");
            if(!exchanged)
                std::printf("[HTTP10_ERROR_DIAG] raw:%s\n", response.c_str());
            CheckTrue(exchanged, "http1.0 protocol error uses request version");
        }
        {
            KERNEL_NS::LibString response;
            const bool exchanged = co_await RawExchangeAsync(18080
                , "POST /echo HTTP/1.0\r\nHost:x\r\nContent-Encoding: gzip\r\nContent-Length: 4\r\nConnection: close\r\n\r\nbad!"
                , response, "HTTP/1.0 400");
            CheckTrue(exchanged, "http1.0 post-process error uses request version");
        }
        {
            server->SetHandlerTimeout(50);
            KERNEL_NS::LibString response;
            const bool exchanged = co_await RawExchangeAsync(18080, "GET /hang HTTP/1.0\r\nHost:x\r\n\r\n"
                , response, "HTTP/1.0 504");
            server->SetHandlerTimeout(0);
            if(!exchanged)
                std::printf("[HTTP10_TIMEOUT_DIAG] raw:%s\n", response.c_str());
            CheckTrue(exchanged, "http1.0 handler timeout uses request version");
        }
        {
            KERNEL_NS::LibString response;
            const KERNEL_NS::LibString request = "HEAD /stream-head HTTP/1.1\r\nHost:x\r\n\r\n";
            const bool exchanged = co_await RawExchangeAsync(18080, request, response, "Transfer-Encoding: chunked");
            if(!exchanged || (response.find("must-not-send") != KERNEL_NS::LibString::npos))
                std::printf("[HEAD_DIAG] exchanged:%d raw:%s\n", exchanged ? 1 : 0, response.c_str());
            CheckTrue(exchanged
                && (response.find("must-not-send") == KERNEL_NS::LibString::npos)
                , "head stream keeps chunked metadata without chunks");
        }
        {
            server->SetHandlerTimeout(50);
            KERNEL_NS::LibString response;
            const bool exchanged = co_await RawExchangeAsync(18080, "HEAD /head-hang HTTP/1.1\r\nHost:x\r\n\r\n"
                , response, "HTTP/1.1 504", true);
            server->SetHandlerTimeout(0);
            const auto headerEnd = response.find("\r\n\r\n");
            const bool noBody = (headerEnd != KERNEL_NS::LibString::npos) && (response.size() == headerEnd + 4);
            if(!noBody)
                std::printf("[HEAD_TIMEOUT_DIAG] raw:%s\n", response.c_str());
            CheckTrue(exchanged && noBody, "head handler timeout omits response body");
        }
        {
            const std::string bigValue(70 * 1024, 'a');
            KERNEL_NS::LibString request = "GET /hello HTTP/1.1\r\nHost:x\r\nX-Big: ";
            request.AppendData(bigValue.data(), bigValue.size());
            request.AppendData("\r\n\r\n");

            KERNEL_NS::LibString response;
            CheckTrue(RawExchange(18080, request, response, "431"), "oversized header gets 431");
        }
        {
            // 4MB 流式响应(64 个 64KB 块)
            auto res = co_await client->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/stream-large"));
            CheckTrue(res._errCode == Status::Success && (res.GetBody().size() == 4 * 1024 * 1024)
                && (res.GetBody()[0] == 'C'), "large streaming response delivered");
        }
        {
            // 128 并发短请求
            auto doneCount = std::make_shared<std::atomic<Int32>>(0);
            auto failCount = std::make_shared<std::atomic<Int32>>(0);
            auto firstErr = std::make_shared<std::atomic<Int32>>(0);
            auto oneRequest = [client, doneCount, failCount, firstErr]() -> KERNEL_NS::CoTask<void>
            {
                auto res = co_await client->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/hello"));
                if((res._errCode != Status::Success) || (res.GetBody() != "hello"))
                {
                    Int32 expected = 0;
                    firstErr->compare_exchange_strong(expected, res._errCode, std::memory_order_release);
                    failCount->fetch_add(1, std::memory_order_release);
                }
                doneCount->fetch_add(1, std::memory_order_release);
                co_return;
            };

            // 两波 64, 避免瞬时 128 连接把 listen backlog 打满造成偶发失败
            for(Int32 wave = 0; wave < 2; ++wave)
            {
                for(Int32 idx = 0; idx < 64; ++idx)
                    KERNEL_NS::RunRightNow(oneRequest);

                const Int32 target = (wave + 1) * 64;
                for(Int32 idx = 0; idx < 300 && (doneCount->load(std::memory_order_acquire) < target); ++idx)
                    co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(10));
            }

            if((doneCount->load(std::memory_order_acquire) != 128) || (failCount->load(std::memory_order_acquire) != 0))
            {
                std::printf("[CONCURDIAG] done=%d fail=%d firstErr=%d\n"
                    , doneCount->load(std::memory_order_acquire), failCount->load(std::memory_order_acquire)
                    , firstErr->load(std::memory_order_acquire));
            }
            CheckTrue((doneCount->load(std::memory_order_acquire) == 128) && (failCount->load(std::memory_order_acquire) == 0)
                , "128 concurrent requests succeed");
        }
        {
            // 半包响应 + RST: 客户端应报错而不是挂死
            std::thread([]
            {
                SOCKET listenSock = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
                if(listenSock == INVALID_SOCKET)
                    return;

                sockaddr_in addr = {};
                addr.sin_family = AF_INET;
                addr.sin_port = htons(18084);
                inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
                if((::bind(listenSock, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0)
                    || (::listen(listenSock, 1) != 0))
                {
                    CloseTestTcp(listenSock);
                    return;
                }

                SOCKET clientSock = ::accept(listenSock, NULL, NULL);
                if(clientSock != INVALID_SOCKET)
                {
                    char buffer[1024];
                    ::recv(clientSock, buffer, static_cast<Int32>(sizeof(buffer)), 0);
                    const char partial[] = "HTTP/1.1 200 OK\r\nContent-Length: 100\r\n\r\nabc";
                    ::send(clientSock, partial, static_cast<Int32>(sizeof(partial) - 1), 0);

                    struct linger resetLinger;
                    resetLinger.l_onoff = 1;
                    resetLinger.l_linger = 0;
                    setsockopt(clientSock, SOL_SOCKET, SO_LINGER, reinterpret_cast<const char *>(&resetLinger), sizeof(resetLinger));
                    CloseTestTcp(clientSock);
                }
                CloseTestTcp(listenSock);
            }).detach();

            co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(100));

            auto rstClient = KERNEL_NS::HttpClientFactory::Create(pollerMgr, "http://127.0.0.1:18084");
            rstClient->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(2));
            rstClient->SetKeepAlivePool(false);
            rstClient->Init();
            const Int64 rstStarted = KERNEL_NS::LibTime::NowMilliTimestamp();
            auto res = co_await rstClient->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/"));
            const Int64 rstElapsedMs = KERNEL_NS::LibTime::NowMilliTimestamp() - rstStarted;
            CheckTrue((res._errCode != Status::Success) && (rstElapsedMs < 1500)
                , "partial response and rst reports error promptly");
            co_await rstClient->Shutdown();
        }
        {
            // 过期证书: 第二个 https server(18085), 客户端校验证书应失败
            const char expiredCert[] = "test_http_expired_cert.pem";
            const char expiredKey[] = "test_http_expired_key.pem";
            CheckTrue(GenSelfSignedCert(expiredCert, expiredKey, true), "generate expired certificate");

            auto *expiredServer = KERNEL_NS::HttpServerFactory().Create()->CastTo<KERNEL_NS::IHttpServer>();
            expiredServer->SetPollerMgr(pollerMgr);
            expiredServer->SetPoller(owner);
            expiredServer->SetTlsCert(expiredCert, expiredKey);
            Int32 err = expiredServer->Init();
            if(err == Status::Success)
                err = expiredServer->Start();

            bool expiredRejected = false;
            if(err == Status::Success)
            {
                auto listen = co_await expiredServer->AddListen("https://127.0.0.1:18085");
                if(listen._errCode == Status::Success)
                {
                    auto expiredClient = KERNEL_NS::HttpClientFactory::Create(pollerMgr, "https://127.0.0.1:18085");
                    expiredClient->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(2));
                    expiredClient->SetKeepAlivePool(false);
                    expiredClient->SetTlsVerifyPeer(true, expiredCert);
                    expiredClient->Init();
                    auto res = co_await expiredClient->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/hello"));
                    expiredRejected = (res._errCode != Status::Success);
                    co_await expiredClient->Shutdown();
                }
            }

            CheckTrue(expiredRejected, "expired certificate rejected");

            co_await ShutdownAndReleaseHttpServer(expiredServer);
        }
        {
            // TLS 协商版本可观测(应为 TLS1.2 或 TLS1.3)
            auto tlsClient = KERNEL_NS::HttpClientFactory::Create(pollerMgr, "https://127.0.0.1:18443");
            tlsClient->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(3));
            tlsClient->SetKeepAlivePool(false);
            tlsClient->SetTlsVerifyPeer(false);
            tlsClient->Init();
            auto res = co_await tlsClient->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/hello"));
            const Int32 tlsVersion = KERNEL_NS::HttpTlsContext::GetLastNegotiatedVersionForTest();
            KERNEL_NS::LibString versionMsg;
            versionMsg.AppendFormat("tls negotiated version observable:0x%x", tlsVersion);
            CheckTrue((res._errCode == Status::Success)
                && ((tlsVersion == 0x0303) || (tlsVersion == 0x0304)), versionMsg.c_str());
            co_await tlsClient->Shutdown();
        }
        co_return;
    }

    // 参数添加与解出演示: GET 查询串 / POST 表单 / POST JSON + RFC3986 query
    static KERNEL_NS::CoTask<void> RunParamsDemoTests(KERNEL_NS::IHttpClient *client, KERNEL_NS::IPollerMgr *pollerMgr)
    {
        {
            // GET: SetQuery(原样) + AddQueryParamRfc3986(%20) + AddParam(表单编码, 空格变 +)
            auto *req = KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/params-demo");
            req->SetQuery("fixed=0");
            req->AddQueryParamRfc3986("r", "x y/z");
            req->AddParam("a", "1");
            req->AddParam("s", "a b");
            auto res = co_await client->Request(req);
            const KERNEL_NS::LibString &body = res.GetBody();
            CheckTrue(res._errCode == Status::Success
                && (body.find("method=GET;") != KERNEL_NS::LibString::npos)
                && (body.find("query=fixed=0&r=x%20y%2Fz&a=1&s=a+b") != KERNEL_NS::LibString::npos)
                && (body.find("fields=fixed=0;r=x y/z;a=1;s=a b;") != KERNEL_NS::LibString::npos)
                , "params demo get query string");
        }
        {
            // POST 表单: AddParam 进 body, 自动带 application/x-www-form-urlencoded
            auto *req = KERNEL_NS::HttpPost::NewThreadLocal_HttpPost("/params-demo");
            req->AddParam("a", "1");
            req->AddParam("s", "a b");
            auto res = co_await client->Request(req);
            const KERNEL_NS::LibString &body = res.GetBody();
            CheckTrue(res._errCode == Status::Success
                && (body.find("method=POST;ct=application/x-www-form-urlencoded;query=;body=a=1&s=a+b;fields=a=1;s=a b;")
                    != KERNEL_NS::LibString::npos)
                , "params demo post form body");
        }
        {
            // POST JSON: body 自己设, query 签名参数用 AddQueryParamRfc3986
            auto *req = KERNEL_NS::HttpPost::NewThreadLocal_HttpPost("/params-demo");
            req->AddQueryParamRfc3986("q", "a b");
            req->SetHeader("Content-Type", "application/json");
            req->SetBody("{\"k\":\"v\"}");
            auto res = co_await client->Request(req);
            const KERNEL_NS::LibString &body = res.GetBody();
            CheckTrue(res._errCode == Status::Success
                && (body.find("method=POST;ct=application/json;query=q=a%20b;body={\"k\":\"v\"};fields=")
                    != KERNEL_NS::LibString::npos)
                , "params demo post json with rfc3986 query");
        }
        {
            // 统一 GetParam: GET query(RFC3986 + AddParam) 自动解码
            auto *req = KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/params-api");
            req->AddQueryParamRfc3986("r", "x y/z");
            req->AddParam("a", "1");
            req->AddParam("s", "a b");
            auto res = co_await client->Request(req);
            CheckTrue(res._errCode == Status::Success
                && (res.GetBody() == "a=1;s=a b;field=<null>;missing=<null>;count=3")
                , "params api get param");
        }
        {
            // 统一 GetParam: POST 表单
            auto *req = KERNEL_NS::HttpPost::NewThreadLocal_HttpPost("/params-api");
            req->AddParam("a", "1");
            req->AddParam("s", "a b");
            auto res = co_await client->Request(req);
            CheckTrue(res._errCode == Status::Success
                && (res.GetBody() == "a=1;s=a b;field=<null>;missing=<null>;count=2")
                , "params api post form param");
        }
        {
            // 统一 GetParam: POST JSON 顶层字段也解析(不是表单但自动走 JSON)
            auto *req = KERNEL_NS::HttpPost::NewThreadLocal_HttpPost("/params-api");
            req->SetHeader("Content-Type", "application/json");
            req->SetBody("{\"k\":\"v\"}");
            auto res = co_await client->Request(req);
            CheckTrue(res._errCode == Status::Success
                && (res.GetBody() == "a=<null>;s=<null>;field=<null>;missing=<null>;count=1")
                , "params api parses json body");
        }
        {
            // 统一 GetParam: JSON 请求字段(字符串/数字/嵌套/数组)
            auto *req = KERNEL_NS::HttpPost::NewThreadLocal_HttpPost("/json-params");
            req->SetHeader("Content-Type", "application/json");
            req->SetBody("{\"name\":\"alice\",\"n\":42,\"nested\":{\"a\":1},\"list\":[1,2]}");
            auto res = co_await client->Request(req);
            auto expected = "name=alice;n=42;nested={\"a\":1};list=[1,2];missing=<null>;count=4";
            CheckTrue(res._errCode == Status::Success && (res.GetBody() == expected)
                , "request params from json body");
        }
        {
            // 统一 GetParam: multipart 普通字段可取, 附件不进参数
            auto *req = KERNEL_NS::HttpPost::NewThreadLocal_HttpPost("/params-api");
            req->AddParam("field", "value");
            req->AddFormFile("file", "a.txt", "text/plain", "file-data");
            auto res = co_await client->Request(req);
            CheckTrue(res._errCode == Status::Success
                && (res.GetBody() == "a=<null>;s=<null>;field=value;missing=<null>;count=1")
                , "params api multipart field");
        }
        {
            // 响应统一 GetParam: urlencoded 表单响应体自动解析(IO 线程收包完成时已预解析)
            auto res = co_await client->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/form-response"));
            auto *code = res.GetParam("code");
            auto *msg = res.GetParam("msg");
            auto *path = res.GetParam("p");
            CheckTrue(res._errCode == Status::Success
                && (code != NULL) && (*code == "0")
                && (msg != NULL) && (*msg == "hello world")
                && (path != NULL) && (*path == "a/b")
                && !res.HasParam("missing")
                && (res.GetParams().size() == 3)
                , "response params from form body");
        }
        {
            // 响应先 gzip 解压(协议栈 IO 线程)再预解析参数
            auto res = co_await client->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/form-response-gzip"));
            auto *msg = res.GetParam("msg");
            CheckTrue(res._errCode == Status::Success && (msg != NULL) && (*msg == "gzip ok")
                , "response params after gzip decompress");
        }
        {
            // JSON 响应: nlohmann 在 IO 线程预解析顶层字段(嵌套/数组为 compact 文本)
            auto res = co_await client->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/json-response"));
            auto *code = res.GetParam("code");
            auto *msg = res.GetParam("msg");
            auto *nested = res.GetParam("nested");
            auto *list = res.GetParam("list");
            CheckTrue(res._errCode == Status::Success
                && (code != NULL) && (*code == "0")
                && (msg != NULL) && (*msg == "ok")
                && (nested != NULL) && (*nested == "{\"a\":1}")
                && (list != NULL) && (*list == "[1,2]")
                && (res.GetParam("missing") == NULL)
                && (res.GetParams().size() == 4)
                , "response params from json body");
        }
        {
            // 深层嵌套 JSON 超过深度限制不解析(防递归栈溢出), body 原始可读
            auto res = co_await client->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/json-deep"));
            CheckTrue(res._errCode == Status::Success && (res.GetParam("a") == NULL) && (res.GetBody().size() > 100)
                , "response json depth limit rejects");
        }
        {
            // 大附件 multipart: 预解析只扫字段不复制附件, 字段仍可取
            auto *req = KERNEL_NS::HttpPost::NewThreadLocal_HttpPost("/params-api");
            const std::string bigFile(128 * 1024, 'F');
            KERNEL_NS::LibString bigData;
            bigData.AppendData(bigFile.data(), bigFile.size());
            req->AddFormFile("file", "big.bin", "application/octet-stream", bigData);
            req->AddParam("field", "value");
            auto res = co_await client->Request(req);
            CheckTrue(res._errCode == Status::Success
                && (res.GetBody() == "a=<null>;s=<null>;field=value;missing=<null>;count=1")
                , "params api multipart with large file");
        }
        {
            // 关闭 JSON 预解析: 业务首次 GetParam 惰性解析, 结果不变
            auto noPre = KERNEL_NS::HttpClientFactory::Create(pollerMgr, "http://127.0.0.1:18080");
            noPre->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(2));
            noPre->SetJsonPreParse(false, 256 * 1024);
            noPre->Init();
            auto res = co_await noPre->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/json-response"));
            auto *code = res.GetParam("code");
            CheckTrue(res._errCode == Status::Success && (code != NULL) && (*code == "0")
                , "json preparse disabled still parses lazily");
            co_await noPre->Shutdown();
        }
        {
            // JSON 预解析体积阈值: 超过阈值跳过预解析, GetParam 惰性解析结果一致
            auto smallPre = KERNEL_NS::HttpClientFactory::Create(pollerMgr, "http://127.0.0.1:18080");
            smallPre->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(2));
            smallPre->SetJsonPreParse(true, 4);
            smallPre->Init();
            auto res = co_await smallPre->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/json-response"));
            auto *msg = res.GetParam("msg");
            CheckTrue(res._errCode == Status::Success && (msg != NULL) && (*msg == "ok")
                , "json preparse threshold falls back to lazy");
            co_await smallPre->Shutdown();
        }
        co_return;
    }

    static KERNEL_NS::CoTask<void> RunNetworkTests(KERNEL_NS::Poller *owner, KERNEL_NS::IPollerMgr *pollerMgr)
    {
        constexpr Int32 concurrentCount = 64;
        {
            auto noEnv = KERNEL_NS::HttpClientFactory::Create(NULL, "http://127.0.0.1:18080");
            noEnv->Init();
            auto res = co_await noEnv->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/hello"));
            CheckTrue(res._errCode == Status::ConfigError, "request without injected network env fails without creating threads");
            co_await noEnv->Shutdown();
        }

        {
            auto invalidUrl = KERNEL_NS::HttpClientFactory::Create(pollerMgr, "ftp://example.com");
            CheckTrue(invalidUrl->Init() == Status::Http_BadUrl, "client init rejects invalid base url consistently");
            co_await invalidUrl->Shutdown();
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
        // 主服务使用默认 30 秒生命周期; 短生命周期只在对应专项连接建立前设置
        server->SetSessionLifetime(30000);
        server->SetTlsCert(certFile, keyFile);
        RegisterHttpTestRoutes(server, &fireCount, &largeStarted);
        // 组件必须先 Init/Start 才能监听, 未初始化直接 AddListen 属于用法错误
        {
            const Int32 initErr = server->Init();
            const Int32 startErr = initErr == Status::Success ? server->Start() : initErr;
            CheckTrue(startErr == Status::Success, "server init and start");
            if(startErr != Status::Success)
            {
                co_await ShutdownAndReleaseHttpServer(server);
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
            co_await ShutdownAndReleaseHttpServer(server);
            co_return;
        }

        // Session 生命周期: 只发半包 header 后沉默, 服务端应在 100ms 到期点关闭连接
        {
            server->SetSessionLifetime(100);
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
            CheckTrue(timeoutClosed, "session lifetime closes half-received request");
            server->SetSessionLifetime(30000);
        }

        // 固定生命周期: 继续收包不能推迟到期点; 另一个尚未到期的 Session 必须保持可用
        {
            server->SetSessionLifetime(400);
            SOCKET timeoutSock = ConnectTestTcp(18080);
            SOCKET healthySock = INVALID_SOCKET;
            bool healthyFirst = false;
            bool healthySecond = false;
            bool healthyExpired = false;
            bool timeoutSent = false;
            bool lifetimeClosed = false;
            if(timeoutSock != INVALID_SOCKET)
            {
                SetTestSocketNonBlock(timeoutSock);
                const char firstPart[] = "GET /hello HTTP/1.1\r\nHost:127.0.0.1\r\nX-Slow:";
                const Int32 firstSent = ::send(timeoutSock, firstPart, static_cast<Int32>(sizeof(firstPart) - 1), 0);

                // 在超时 Session 存活期间再建一个正常 Session, 其到期点比前者晚约 200ms
                co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(200));
                healthySock = ConnectTestTcp(18080);
                KERNEL_NS::LibString healthyResponse;
                if(healthySock != INVALID_SOCKET)
                {
                    SetTestSocketNonBlock(healthySock);
                    const char request[] = "GET /hello HTTP/1.1\r\nHost:127.0.0.1\r\n\r\n";
                    const Int32 healthySent = ::send(healthySock, request, static_cast<Int32>(sizeof(request) - 1), 0);
                    if(healthySent == static_cast<Int32>(sizeof(request) - 1))
                        healthyFirst = co_await PollTestSocket(healthySock, healthyResponse, "hello", false, 1000);
                }

                co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(100));
                const char secondPart[] = "next\r\n";
                const Int32 secondSent = ::send(timeoutSock, secondPart, static_cast<Int32>(sizeof(secondPart) - 1), 0);
                timeoutSent = (firstSent == static_cast<Int32>(sizeof(firstPart) - 1))
                    && (secondSent == static_cast<Int32>(sizeof(secondPart) - 1));
                KERNEL_NS::LibString ignored;
                lifetimeClosed = co_await PollTestSocket(timeoutSock, ignored, NULL, true, 350);

                if(healthySock != INVALID_SOCKET)
                {
                    healthyResponse.clear();
                    const char request[] = "GET /hello HTTP/1.1\r\nHost:127.0.0.1\r\n\r\n";
                    const Int32 secondHealthySent = ::send(healthySock, request, static_cast<Int32>(sizeof(request) - 1), 0);
                    if(secondHealthySent == static_cast<Int32>(sizeof(request) - 1))
                        healthySecond = co_await PollTestSocket(healthySock, healthyResponse, "hello", false, 1000);

                    // 完整请求和正常响应也不续期: 正常 Session 仍须在自己的原始到期点关闭
                    if(healthySecond)
                        healthyExpired = co_await PollTestSocket(healthySock, ignored, NULL, true, 350);
                }
            }
            if(healthySock != INVALID_SOCKET)
                CloseTestTcp(healthySock);
            if(timeoutSock != INVALID_SOCKET)
                CloseTestTcp(timeoutSock);
            server->SetSessionLifetime(30000);
            CheckTrue(timeoutSent && lifetimeClosed, "session lifetime does not renew when receiving data");
            CheckTrue(healthyFirst && healthySecond, "session lifetime closes only the expired session");
            CheckTrue(healthyExpired, "completed requests do not renew session lifetime");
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
        client->SetKeepAlivePool(true);
        client->SetFollowRedirects(true);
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
            req->AddParam("a", "1");
            req->SetHeader("Content-Type", "Application/X-Www-Form-Urlencoded ; charset=UTF-8");
            auto res = co_await client->Request(req);
            CheckTrue((res._errCode == Status::Success) && (res.GetBody() == "a=1")
                , "explicit matching form content type is accepted");
        }
        {
            auto *req = KERNEL_NS::HttpPost::NewThreadLocal_HttpPost("/echo");
            req->AddParam("a", "1");
            req->SetHeader("Content-Type", "application/json");
            auto res = co_await client->Request(req);
            CheckTrue(res._errCode == Status::ParamError, "json content type rejects auto form params");
        }
        {
            auto *req = KERNEL_NS::HttpPost::NewThreadLocal_HttpPost("/echo");
            req->AddFormFile("file", "a.txt", "text/plain", "file-data");
            req->SetHeader("Content-Type", "multipart/form-data; boundary=another-boundary");
            auto res = co_await client->Request(req);
            CheckTrue(res._errCode == Status::ParamError, "multipart rejects boundary different from generated body");
        }
        {
            auto *req = KERNEL_NS::HttpPost::NewThreadLocal_HttpPost("/echo");
            req->AddFormFile("file", "a.txt", "text/plain", "file-data");
            const auto *generatedContentType = req->GetHeader("content-type");
            const auto boundaryPos = generatedContentType ? generatedContentType->find("boundary=") : KERNEL_NS::LibString::npos;
            if(!generatedContentType || (boundaryPos == KERNEL_NS::LibString::npos))
            {
                CheckTrue(false, "multipart generated content type contains boundary");
                req->Release();
            }
            else
            {
                const KERNEL_NS::LibString boundary = generatedContentType->substr(boundaryPos + 9);
                req->SetHeader("Content-Type", KERNEL_NS::LibString().AppendFormat(
                    "Multipart/Form-Data; charset=UTF-8; boundary=\"%s\"", boundary.c_str()));
                auto res = co_await client->Request(req);
                CheckTrue(res._errCode == Status::Success && (res.GetBody().find("file-data") != KERNEL_NS::LibString::npos)
                    , "multipart accepts equivalent quoted boundary with extra parameters");
            }
        }
        {
            auto *req = KERNEL_NS::HttpPost::NewThreadLocal_HttpPost("/echo");
            req->SetBody("raw-body");
            req->AddParam("a", "1");
            auto res = co_await client->Request(req);
            CheckTrue(res._errCode == Status::ParamError, "set body then add param returns param error");
        }
        {
            auto *req = KERNEL_NS::HttpPost::NewThreadLocal_HttpPost("/echo");
            req->AddParam("a", "1");
            req->SetBody("raw-body");
            auto res = co_await client->Request(req);
            CheckTrue(res._errCode == Status::ParamError, "add param then set body returns param error");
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
            auto res = co_await second->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/hello"));
            CheckTrue(res._errCode == Status::Success && res.GetBody() == "hello", "server multiple http listeners");
            co_await second->Shutdown();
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
                co_await v6Client->Shutdown();
            }
        }

        // 域名双栈回退: localhost 可能优先解析到::1, 该端口只监听127.0.0.1时必须回退到ipv4
        {
            auto hostClient = KERNEL_NS::HttpClientFactory::Create(pollerMgr,"http://localhost:18080");
            hostClient->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(3));
            // 强制先尝试未监听的 ::1:18080, 验证总预算内确实切换到 127.0.0.1 而不是只测默认解析顺序
            hostClient->SetIpPreference(KERNEL_NS::AddrIpConfig::Ipv6First);
            hostClient->Init();
            auto res = co_await hostClient->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/hello"));
            if(res._errCode != Status::Success || res.GetBody() != "hello")
                std::printf("[FAIL] domain dual stack fallback err:%d, status:%d, body:%s\n", res._errCode, res.GetStatusCode(), res.GetBody().c_str());
            CheckTrue(res._errCode == Status::Success && res.GetBody() == "hello", "domain dual stack fallback to ipv4");
            co_await hostClient->Shutdown();
        }

        // 惰性协程: 必须 co_await 才会真正发起请求
        auto fireRes = co_await client->Request(KERNEL_NS::HttpPost::NewThreadLocal_HttpPost("/fire"));
        CheckTrue(fireRes._errCode == Status::Success && fireCount.load(std::memory_order_acquire) == 1, "awaited request reaches handler");
        {
            const Int32 before = fireCount.load(std::memory_order_acquire);
            KERNEL_NS::LibString raw;
            const bool exchanged = co_await RawExchangeAsync(18080
                , "POST /fire HTTP/1.1\r\nHost:x\r\nConnection: close\r\n\r\nPOST /fire HTTP/1.1\r\nHost:x\r\nConnection: close\r\n\r\n"
                , raw, "accepted");
            co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(50));
            CheckTrue(exchanged && (fireCount.load(std::memory_order_acquire) == before + 1)
                , "connection close stops later pipelined requests");
        }
        {
            // 第一个 handler 超时但会在延迟关闭前返回, 第二个排队请求必须直接丢弃
            server->SetHandlerTimeout(50);
            const Int32 before = fireCount.load(std::memory_order_acquire);
            KERNEL_NS::LibString raw;
            const bool exchanged = co_await RawExchangeAsync(18080
                , "GET /hang-short HTTP/1.1\r\nHost:x\r\n\r\nPOST /fire HTTP/1.1\r\nHost:x\r\nContent-Length: 0\r\n\r\n"
                , raw, "504 Gateway Timeout", true);
            co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(50));
            CheckTrue(exchanged && (raw.find("accepted") == KERNEL_NS::LibString::npos)
                && (raw.find("hang-short-done") == KERNEL_NS::LibString::npos)
                && (fireCount.load(std::memory_order_acquire) == before)
                , "handler timeout terminates session and drops queued requests");
            server->SetHandlerTimeout(0);
        }
        {
            const Int32 before = fireCount.load(std::memory_order_acquire);
            KERNEL_NS::LibString raw;
            const bool exchanged = co_await RawExchangeAsync(18080
                , "POST /fire HTTP/1.0\r\nHost:x\r\n\r\nPOST /fire HTTP/1.0\r\nHost:x\r\n\r\n"
                , raw, "accepted");
            co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(50));
            CheckTrue(exchanged && (fireCount.load(std::memory_order_acquire) == before + 1)
                , "http1.0 default close stops later pipelined requests");
        }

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
        bool expectOrderOk = false;
        std::atomic_bool rawCloseDone{false};
        std::thread rawCloseThread([&]()
        {
            expectOrderOk = TestExpectContinueOrdering();
            rawCloseDone.store(true, std::memory_order_release);
        });
        while(!rawCloseDone.load(std::memory_order_acquire))
            co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(1));
        rawCloseThread.join();
        CheckTrue(expectOrderOk, "100 continue follows prior final response");

        {
            auto bad = KERNEL_NS::HttpClientFactory::Create(pollerMgr, "http://127.0.0.1:65534");
            bad->SetTimeout(KERNEL_NS::TimeSlice::FromMilliSeconds(300));
            bad->SetMaxActiveConnectionsPerOrigin(1);
            bad->Init();
            const Int64 beginMs = KERNEL_NS::LibTime::NowMilliTimestamp();
            auto res = co_await bad->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/"));
            const Int64 elapsedMs = KERNEL_NS::LibTime::NowMilliTimestamp() - beginMs;
            CheckTrue((res._errCode != Status::Success) && (elapsedMs < 1200)
                , "client connection failure stays within total deadline");
            co_await bad->Shutdown();
            CheckTrue(bad->GetActiveOriginConnectionCountForTest() == 0
                , "client connection cleanup releases origin slot");
        }
        {
            auto res = co_await client->Request(KERNEL_NS::HttpPost::NewThreadLocal_HttpPost("/hello"));
            CheckTrue(res._errCode == Status::Success && res.GetStatusCode() == 405, "path exists but method not allowed returns 405");
        }
        {
            auto *emptyChunked = KERNEL_NS::HttpPost::NewThreadLocal_HttpPost("/echo");
            emptyChunked->SetChunked(true);
            emptyChunked->SetTimeoutMs(500);
            auto res = co_await client->Request(emptyChunked);
            CheckTrue(res._errCode == Status::Success && res.GetBody().empty()
                , "empty chunked request sends terminal chunk");
        }
        {
            auto *emptyChunkedByHeader = KERNEL_NS::HttpPost::NewThreadLocal_HttpPost("/echo");
            emptyChunkedByHeader->SetHeader("Transfer-Encoding", "chunked");
            emptyChunkedByHeader->SetTimeoutMs(500);
            auto res = co_await client->Request(emptyChunkedByHeader);
            CheckTrue(res._errCode == Status::Success && res.GetBody().empty()
                , "empty chunked request by header sends terminal chunk");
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
            co_await lazyTls->Shutdown();
        }
        {
            auto certClient = KERNEL_NS::HttpClientFactory::Create(pollerMgr, "https://127.0.0.1:18443");
            certClient->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(3));
            certClient->SetTlsVerifyPeer(true, certFile);
            CheckTrue(certClient->SetTlsClientCert(certFile, keyFile) == Status::Success
                && certClient->Init() == Status::Success, "https client certificate configuration and init");
            auto res = co_await certClient->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/hello"));
            CheckTrue(res._errCode == Status::Success && res.GetBody() == "hello"
                , "https request succeeds with client certificate config");
            co_await certClient->Shutdown();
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
            auto noFollow = KERNEL_NS::HttpClientFactory::Create(pollerMgr, "http://127.0.0.1:18081");
            noFollow->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(3));
            CheckTrue(noFollow->Init() == Status::Success, "no-follow client init");
            auto res = co_await noFollow->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/redir-host"));
            CheckTrue((res._errCode == Status::Success) && (res.GetStatusCode() == 302)
                && (res.GetHeader("location") != NULL) && (*res.GetHeader("location") == "/echo-host")
                , "redirect following is disabled by default");
            noFollow->SetFollowRedirects(true);
            auto followed = co_await noFollow->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/redir-host"));
            CheckTrue((followed._errCode == Status::Success) && (followed.GetStatusCode() == 200)
                && (followed.GetBody() == "127.0.0.1:18081")
                , "client can explicitly enable redirect following");
            co_await noFollow->Shutdown();
        }
        {
            auto perReqClient = KERNEL_NS::HttpClientFactory::Create(pollerMgr, "http://127.0.0.1:18080");
            perReqClient->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(3));
            CheckTrue(perReqClient->Init() == Status::Success, "per-request timeout client init");
            auto *slowReq = KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/hang");
            slowReq->SetTimeoutMs(60);
            const Int64 beginMs = KERNEL_NS::LibTime::NowMilliTimestamp();
            auto res = co_await perReqClient->Request(slowReq);
            const Int64 elapsedMs = KERNEL_NS::LibTime::NowMilliTimestamp() - beginMs;
            CheckTrue((res._errCode == Status::CoTaskTimeout) && (elapsedMs < 450)
                , "per-request timeout overrides client default timeout");
            auto health = co_await perReqClient->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/hello"));
            CheckTrue((health._errCode == Status::Success) && (health.GetBody() == "hello")
                , "client healthy after per-request timeout");
            co_await perReqClient->Shutdown();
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
            auto *req = KERNEL_NS::HttpPost::NewThreadLocal_HttpPost("/echo");
            req->SetHeader("Content-Encoding", "identity");
            req->SetBody("identity-request");
            auto res = co_await client->Request(req);
            CheckTrue((res._errCode == Status::Success) && (res.GetBody() == "identity-request")
                , "server accepts single identity request body");
        }
        {
            auto res = co_await client->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/identity-response"));
            CheckTrue((res._errCode == Status::Success) && (res.GetBody() == "identity-response")
                && res.GetHeader("content-encoding") && (*res.GetHeader("content-encoding") == "identity")
                , "client accepts single identity response body");
        }
        {
            KERNEL_NS::LibString response;
            const bool exchanged = co_await RawExchangeAsync(18080
                , "POST /echo HTTP/1.1\r\nHost:x\r\nContent-Encoding: br\r\nContent-Length: 3\r\nConnection: close\r\n\r\nbr?"
                , response, "415 Unsupported Media Type");
            CheckTrue(exchanged, "unsupported content encoding gets 415 before close");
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
            // 新建连接不抓快照; 池复用时为所有方法保留一次零字节拒绝的安全重放能力
            auto snapshotClient = KERNEL_NS::HttpClientFactory::Create(pollerMgr, "http://127.0.0.1:18080");
            snapshotClient->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(2));
            snapshotClient->SetPoolIdleTimeout(60000);
            snapshotClient->SetKeepAlivePool(true);
            snapshotClient->Init();

            auto *firstPost = KERNEL_NS::HttpPost::NewThreadLocal_HttpPost("/echo");
            firstPost->SetBody("snapshot-body");
            const auto firstPostRes = co_await snapshotClient->Request(firstPost);
            CheckTrue((firstPostRes._errCode == Status::Success) && (firstPostRes.GetBody() == "snapshot-body")
                && (KERNEL_NS::KernelCastTo<KERNEL_NS::HttpClient>(snapshotClient)->GetReplaySnapshotCountForTest() == 0)
                , "new pooled connection does not capture replay snapshot");

            auto *secondPost = KERNEL_NS::HttpPost::NewThreadLocal_HttpPost("/echo");
            secondPost->SetBody("snapshot-body");
            KERNEL_NS::HttpSessionBridge::FailNextRequestSendForTest();
            const auto secondPostRes = co_await snapshotClient->Request(secondPost);
            CheckTrue((secondPostRes._errCode == Status::Success) && (secondPostRes.GetBody() == "snapshot-body")
                && (snapshotClient->GetReusedSessionCountForTest() == 1)
                && (KERNEL_NS::KernelCastTo<KERNEL_NS::HttpClient>(snapshotClient)->GetReplaySnapshotCountForTest() == 1)
                , "unsent pooled post retries original request with safety snapshot retained");

            const auto getRes = co_await snapshotClient->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/hello"));
            CheckTrue((getRes._errCode == Status::Success) && (getRes.GetBody() == "hello")
                && (snapshotClient->GetReusedSessionCountForTest() == 2)
                && (KERNEL_NS::KernelCastTo<KERNEL_NS::HttpClient>(snapshotClient)->GetReplaySnapshotCountForTest() == 2)
                , "retryable reused request captures replay snapshot on demand");
            co_await snapshotClient->Shutdown();
        }
        {
            auto notSentClient = KERNEL_NS::HttpClientFactory::Create(pollerMgr, "http://127.0.0.1:18080");
            notSentClient->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(2));
            notSentClient->SetPoolIdleTimeout(60000);
            notSentClient->SetKeepAlivePool(true);
            notSentClient->Init();

            auto *firstPost = KERNEL_NS::HttpPost::NewThreadLocal_HttpPost("/echo");
            firstPost->SetBody("request-not-sent-body");
            const auto firstRes = co_await notSentClient->Request(firstPost);
            KERNEL_NS::HttpProtocolStack::RejectNextClientRequestBeforeWriteForTest();
            auto *rejectedPost = KERNEL_NS::HttpPost::NewThreadLocal_HttpPost("/echo");
            rejectedPost->SetBody("request-not-sent-body");
            const auto retriedRes = co_await notSentClient->Request(rejectedPost);
            CheckTrue((firstRes._errCode == Status::Success)
                && (retriedRes._errCode == Status::Success) && (retriedRes.GetBody() == "request-not-sent-body")
                && (notSentClient->GetReusedSessionCountForTest() == 1)
                && (KERNEL_NS::KernelCastTo<KERNEL_NS::HttpClient>(notSentClient)->GetReplaySnapshotCountForTest() == 1)
                , "request-not-sent pooled post retries once on a different connection");
            co_await notSentClient->Shutdown();
        }
        {
            auto deadlineClient = KERNEL_NS::HttpClientFactory::Create(pollerMgr, "http://127.0.0.1:18080");
            deadlineClient->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(2));
            deadlineClient->SetPoolIdleTimeout(60000);
            deadlineClient->SetKeepAlivePool(true);
            deadlineClient->Init();
            const auto warmupRes = co_await deadlineClient->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/hello"));

            const Int32 hitsBefore = g_httpEchoHits.load(std::memory_order_acquire);
            auto *expiredPost = KERNEL_NS::HttpPost::NewThreadLocal_HttpPost("/echo");
            expiredPost->SetBody("must-not-send-after-deadline");
            expiredPost->SetTimeoutMs(1);
            KERNEL_NS::HttpClient::SetReplaySnapshotDelayForTest(20);
            const auto expiredRes = co_await deadlineClient->Request(expiredPost);
            // 给错误实现留出发送和 handler 执行窗口, 断言必须基于服务端实际到达数而非仅看客户端错误码
            co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(50));
            CheckTrue((warmupRes._errCode == Status::Success)
                && (expiredRes._errCode == Status::CoTaskTimeout)
                && (g_httpEchoHits.load(std::memory_order_acquire) == hitsBefore)
                , "expired pooled request is not sent after replay snapshot delay");
            co_await deadlineClient->Shutdown();
        }
        {
            // 1. 并发建立两个独立会话并全部归还连接池, 后续才能验证同origin清理而不是空池重试
            auto purgeClient = KERNEL_NS::HttpClientFactory::Create(pollerMgr, "http://127.0.0.1:18080");
            purgeClient->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(2));
            purgeClient->SetPoolIdleTimeout(60000);
            purgeClient->SetKeepAlivePool(true);
            purgeClient->Init();
            auto *purgeRaw = purgeClient.AsSelf();
            std::atomic<Int32> done{0};
            std::atomic<Int32> firstErr{Status::Success};
            for(Int32 idx = 0; idx < 2; ++idx)
            {
                KERNEL_NS::RunRightNow([purgeRaw, &done, &firstErr]() -> KERNEL_NS::CoTask<void>
                {
                    auto res = co_await purgeRaw->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/hello"));
                    if((res._errCode != Status::Success) || (res.GetBody() != "hello"))
                        firstErr.store(res._errCode == Status::Success ? Status::Error : res._errCode, std::memory_order_release);
                    done.fetch_add(1, std::memory_order_release);
                    co_return;
                });
            }
            while(done.load(std::memory_order_acquire) != 2)
                co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(10));
            CheckTrue((firstErr.load(std::memory_order_acquire) == Status::Success)
                && (purgeClient->GetPooledSessionCountForTest() == 2)
                , "two in-flight requests create two idle sessions before purge");

            // 2. 注入一次池会话发送失败; 修复后其余同origin空闲会话被清理, 重试新建连接并成功
            KERNEL_NS::HttpSessionBridge::FailNextRequestSendForTest();
            auto retried = co_await purgeClient->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/hello"));
            CheckTrue((retried._errCode == Status::Success) && (retried.GetBody() == "hello")
                && (purgeClient->GetReusedSessionCountForTest() == 1)
                && (purgeClient->GetPooledSessionCountForTest() == 1)
                , "pooled send failure drains same-origin idle sessions before retry");
            co_await purgeClient->Shutdown();
        }
        {
            // keep-alive 池空闲超时回收
            auto poolClient = KERNEL_NS::HttpClientFactory::Create(pollerMgr, "http://127.0.0.1:18080");
            poolClient->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(2));
            poolClient->SetPoolIdleTimeout(100);
            poolClient->SetKeepAlivePool(true);
            poolClient->Init();
            auto res = co_await poolClient->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/hello"));
            CheckTrue(res._errCode == Status::Success, "pooled client request");
            for(Int32 idx = 0; idx < 40 && poolClient->GetPooledSessionCountForTest() > 0; ++idx)
                co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(20));
            CheckTrue(poolClient->GetPooledSessionCountForTest() == 0, "pool idle timeout closes session");
            co_await poolClient->Shutdown();
        }
        {
            auto first = KERNEL_NS::HttpClientFactory::Create(pollerMgr, "http://127.0.0.1:18080");
            auto second = KERNEL_NS::HttpClientFactory::Create(pollerMgr, "http://127.0.0.1:18080");
            first->SetGracefulCloseTimingForTest(5, 30);
            first->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(2));
            second->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(2));
            first->SetKeepAlivePool(true);
            second->SetKeepAlivePool(true);
            first->Init();
            second->Init();
            const auto firstRes = co_await first->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/hello"));
            const auto secondRes = co_await second->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/hello"));
            const Int32 reusedBefore = second->GetReusedSessionCountForTest();
            co_await first->Shutdown();
            co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(100));
            const bool isolated = (firstRes._errCode == Status::Success) && (secondRes._errCode == Status::Success)
                && (second->GetPooledSessionCountForTest() == 1);
            const auto secondAgain = co_await second->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/hello"));
            CheckTrue(isolated && (secondAgain._errCode == Status::Success)
                && (second->GetReusedSessionCountForTest() > reusedBefore)
                , "session destroy events are isolated by owner bridge");
            co_await second->Shutdown();
        }
        {
            auto pools = KERNEL_NS::HttpClientFactory::Create(pollerMgr, "http://127.0.0.1:18080");
            pools->SetPoolMaxIdlePerHost(1);
            pools->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(2));
            pools->SetKeepAlivePool(true);
            pools->Init();
            const auto first = co_await pools->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("http://127.0.0.1:18080/hello"));
            const auto second = co_await pools->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("http://127.0.0.1:18081/hello"));
            const Int32 reusedBefore = pools->GetReusedSessionCountForTest();
            const auto firstAgain = co_await pools->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("http://127.0.0.1:18080/hello"));
            const auto secondAgain = co_await pools->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("http://127.0.0.1:18081/hello"));
            CheckTrue((first._errCode == Status::Success) && (second._errCode == Status::Success)
                && (firstAgain._errCode == Status::Success) && (secondAgain._errCode == Status::Success)
                && (pools->GetPooledSessionCountForTest() == 2)
                && (pools->GetReusedSessionCountForTest() >= reusedBefore + 2)
                , "pool keys isolate ports and max idle applies per origin");
            co_await pools->Shutdown();
        }
        {
            {
                auto closing = KERNEL_NS::HttpClientFactory::Create(pollerMgr, "http://127.0.0.1:18080");
                closing->SetGracefulCloseTimingForTest(5, 30);
                closing->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(2));
                closing->Init();
                const auto closingRes = co_await closing->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/hello"));
                CheckTrue(closingRes._errCode == Status::Success, "deferred teardown request succeeds");
                co_await closing->Shutdown();
            }
            co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(100));
            const auto res = co_await client->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/hello"));
            CheckTrue(res._errCode == Status::Success && (res.GetBody() == "hello")
                , "deferred timer teardown completes without affecting other clients");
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
                    co_await tempClient->Shutdown();
                    break;
                }

                auto res = co_await tempClient->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/hello"));
                if(res._errCode != Status::Success)
                    allOk = false;
                co_await tempClient->Shutdown();
            }
            CheckTrue(allOk, "client create/destroy stress keeps requests working");
        }
        co_await RunPolicyTests(owner, pollerMgr, server, client.AsSelf());
        co_await RunProtocolEdgeTests(client.AsSelf(), server, pollerMgr);
        co_await RunStressTests(client.AsSelf(), pollerMgr);
        co_await RunRawAndStressTests(owner, pollerMgr, client.AsSelf(), server);
        co_await RunParamsDemoTests(client.AsSelf(), pollerMgr);
        {
            auto untrusted = KERNEL_NS::HttpClientFactory::Create(pollerMgr, "https://127.0.0.1:18443");
            untrusted->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(2));
            untrusted->Init();
            auto res = co_await untrusted->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/hello"));
            CheckTrue(res._errCode != Status::Success, "https untrusted certificate wakes handshake waiter");
            co_await untrusted->Shutdown();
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
            co_await https->Shutdown();
        }
        {
            // 客户端析构会释放 bridge 与 tls 上下文, 这里只验证"请求完成后析构"不会崩
            auto closing = KERNEL_NS::HttpClientFactory::Create(pollerMgr, "http://127.0.0.1:18080");
            closing->Init();
            auto closingRes = co_await closing->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/slow"));
            CheckTrue(closingRes._errCode == Status::Success, "client release after awaited request");
            co_await closing->Shutdown();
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
        co_await client->Shutdown();
        co_await ShutdownAndReleaseHttpServer(server, "server ready exit after all sessions closed");
#if CRYSTAL_TARGET_PLATFORM_NON_WINDOWS
        CheckTrue(KERNEL_NS::HttpSessionBridge::GetForceCloseCountForTest() > forceBefore, "expired pending epoll session enters forced close path");
#else
        (void)forceBefore;
#endif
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

    const Int64 waitDeadlineMs = KERNEL_NS::LibTime::NowMilliTimestamp() + 300 * 1000;
    while(!done.load(std::memory_order_acquire) && (KERNEL_NS::LibTime::NowMilliTimestamp() < waitDeadlineMs))
        KERNEL_NS::SystemUtil::ThreadSleep(1);
    CheckTrue(done.load(std::memory_order_acquire), "network tests completed before timeout");

    thread->Close();
    thread->Release();
    std::printf("========== OptionComp/Http test end, fail:%d ==========\n", s_failCount);
}
