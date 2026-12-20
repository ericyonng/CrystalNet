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
 * Description: HTTP/1.1与TLS共享协议栈
*/

#ifndef __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_IMPL_HTTP_PROTOCOL_STACK_H__
#define __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_IMPL_HTTP_PROTOCOL_STACK_H__

#pragma once

#include <OptionComp/Http/Impl/HttpParser.h>
#include <OptionComp/Http/Impl/HttpInboundBudget.h>
#include <OptionComp/Http/Impl/HttpTlsContext.h>
#include <OptionComp/Http/HttpRawCoder.h>
#include <kernel/comp/memory/ObjPoolMacro.h>
#include <kernel/comp/NetEngine/Protocol/IProtocolStack.h>
#include <kernel/comp/NetEngine/LibPacket.h>
#include <kernel/comp/Delegate/IDelegate.h>
#include <openssl/ssl.h>
#include <unordered_map>
#include <vector>
#include <atomic>

KERNEL_BEGIN

    class IPollerMgr;

    struct SessionStateImpl;

class HttpProtocolStack : public IProtocolStack
{
    POOL_CREATE_OBJ_DEFAULT(HttpProtocolStack);

public:
    using RawSendHandler = IDelegate<Int32, UInt64, UInt64, LibPacket *>;
    using TlsHandshakeHandler = IDelegate<void, UInt64, Int32>;
    using PacketHandler = IDelegate<void, LibPacket *>;
    using CloseHandler = IDelegate<void, UInt64, Int32>;

    explicit HttpProtocolStack(Int32 mode);
    ~HttpProtocolStack() override;

    void Release() override;
    Int32 InitSession(LibSession *session) override;
    Int32 ParsingPacket(LibSession *session, LibStream<_Build::TL> &stream, UInt64 &handledBytes, UInt64 &packetCount, LibList<LibList<LibPacket *> *, _Build::TL> *&recvPacketsBatch) override;
    Int32 PacketsToBin(LibSession *session, LibPacket *packet, LibStream<_Build::TL> *stream, UInt64 &handledBytes) override;
    ICoderFactory *GetCoderFactory(Int32 opcode) override;
    void RegisterCoderFactory(Int32 opcode, ICoderFactory *factory) override;

    Int32 Init();
    void SetTlsContext(HttpTlsContext *tlsContext);
    void SetMaxBodyBytes(UInt64 maxBodyBytes);
    // JSON 参数预解析开关与体积阈值(超过阈值跳过预解析, 业务 GetParam 惰性解析)
    void SetJsonPreParse(bool enabled, UInt64 maxJsonBytes);
    // 是否自动解压 gzip 请求体(仅服务端请求; 关闭后保留原始压缩 body 与编码头)
    void SetRequestGzipDecompress(bool enabled);
    // Session 总生命周期(毫秒), 启动时只调度一次, 收包和 handler 不续期, 默认 30 秒; 0=不限
    void SetSessionLifetime(Int64 lifetimeMs);
    
    Int32 StartTlsClient(UInt64 pollerId, UInt64 sessionId, const LibString &host);
    // 完整 HTTP 消息统一后处理: gzip 解压与参数预解析, 普通收包和 EOF 收包共用
    Int32 PostProcessMessage(HttpMessage *message, bool bodyAllowed = true);
    void SetRawSendHandler(RawSendHandler *handler);
    void SetTlsHandshakeHandler(TlsHandshakeHandler *handler);
    void SetPacketHandler(PacketHandler *handler);
    void SetCloseHandler(CloseHandler *handler);
    void SetPollerMgr(IPollerMgr *pollerMgr);

    PacketHandler *GetPacketHandler();
    const PacketHandler *GetPacketHandler() const;
    CloseHandler *GetCloseHandler();
    const CloseHandler *GetCloseHandler() const;
    Int32 GetPendingIoTaskCount() const { return _pendingIoTasks.load(std::memory_order_acquire); }
#ifdef ENABLE_TEST_SERVICE
    // 让下一条空闲客户端请求在 I/O 写出前被拒绝, 验证 Http_RequestNotSent 与安全重放, 不影响已发送分支
    static void RejectNextClientRequestBeforeWriteForTest();
#endif

private:
    Int32 _DriveHandshake(SessionStateImpl &state);
    Int32 _ConsumePlain(SessionStateImpl &state, const Byte8 *data, UInt64 len, LibSession *session, UInt64 &packetCount, LibList<LibList<LibPacket *> *, _Build::TL> *&recvPacketsBatch);
    Int32 _WriteApplicationData(SessionStateImpl &state, const Byte8 *data, UInt64 len, LibStream<_Build::TL> *stream, UInt64 &handledBytes);
    /*
     * 将TLS close_notify写入当前输出流, 并为CloseAfterFlush登记传输层有序关闭; 不在序列化阶段半关闭socket
     * @param state 当前Session的I/O线程独占状态, 函数推进其关闭标志但不取得所有权
     * @param stream 当前发送输出流, TLS关闭密文追加在已序列化响应之后, 由调用方随后提交发送
     * @return Status::Success表示关闭控制已处理; 其他错误码表示TLS关闭或WBIO冲刷失败
     */
    Int32 _DriveTlsClose(SessionStateImpl &state, LibStream<_Build::TL> *stream);
    void _PushMessage(SessionStateImpl &state, HttpMessage *message, LibSession *session, UInt64 &packetCount, LibList<LibList<LibPacket *> *, _Build::TL> *&recvPacketsBatch);
    /*
     * 禁止客户端 Session 继续复用, 将同批已解析响应标记为不可回池并有序通知 owner 关闭
     * @param state 当前 Session 的 I/O 线程独占状态, 污染标志置位后不再清除
     * @param session 当前网络 Session, 仅用于禁止后续接收, 不转移所有权
     * @param packetCount 当前收包批次的消息计数, 追加控制包后递增
     * @param recvPacketsBatch 当前收包批次, 控制包追加在已解析响应之后, 由框架按既有顺序释放
     */
    void _ForbidClientReuse(SessionStateImpl &state, LibSession *session, UInt64 &packetCount, LibList<LibList<LibPacket *> *, _Build::TL> *&recvPacketsBatch);
    Int32 _FlushWbio(SessionStateImpl &state, LibStream<_Build::TL> *stream);
    Int32 _SendRaw(SessionStateImpl &state, const Byte8 *data, UInt64 len, Int32 opcode);
    // 解析失败时尽力回一个错误响应(之后由调用方关闭会话); 完成后的后处理失败显式传 completedVersion
    void _SendErrorResponse(SessionStateImpl &state, Int32 errCode, const LibString *completedVersion = NULL);
    void _NotifyHandshake(SessionStateImpl &state, Int32 errCode);
    void _NotifyHandshake(UInt64 sessionId, Int32 errCode);

private:
    const Int32 _mode;
    std::atomic<HttpTlsContext *> _tlsContext;
    std::atomic<UInt64> _maxBodyBytes;
    std::atomic<bool> _jsonPreParse{true};
    std::atomic<UInt64> _jsonPreParseMaxBytes{256 * 1024};
    std::atomic<bool> _requestGzipDecompress{true};
    bool _ShouldPreParse(HttpMessage *message) const;
    // 单个 Session 的总生命周期(毫秒), 0 表示不限
    std::atomic<Int64> _sessionLifetimeMs;

    // 回调
    RawSendHandler *_rawSendHandler;
    TlsHandshakeHandler *_tlsHandshakeHandler;
    PacketHandler *_packetHandler;
    CloseHandler *_closeHandler;

    // I/O poller 上尚未执行完的协议栈任务, 释放 bridge 前必须等待归零
    std::atomic<Int32> _pendingIoTasks{0};

    // pollermgr
    IPollerMgr *_pollerMgr;
    // 服务端所有 I/O 线程共享的原始读入字节预算
    HttpInboundBudget *_inboundBudget = NULL;
};

ALWAYS_INLINE HttpProtocolStack::PacketHandler *HttpProtocolStack::GetPacketHandler()
{
    return _packetHandler;
}

ALWAYS_INLINE const HttpProtocolStack::PacketHandler *HttpProtocolStack::GetPacketHandler() const
{
    return _packetHandler;
}

ALWAYS_INLINE HttpProtocolStack::CloseHandler *HttpProtocolStack::GetCloseHandler()
{
    return _closeHandler;
}

ALWAYS_INLINE const HttpProtocolStack::CloseHandler *HttpProtocolStack::GetCloseHandler() const
{
    return _closeHandler;
}

KERNEL_END

#endif
