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
#include <OptionComp/Http/Impl/HttpTlsContext.h>
#include <OptionComp/Http/HttpRawCoder.h>
#include <kernel/comp/NetEngine/Protocol/IProtocolStack.h>
#include <kernel/comp/NetEngine/LibPacket.h>
#include <kernel/comp/Delegate/IDelegate.h>
#include <openssl/ssl.h>
#include <unordered_map>
#include <vector>
#include <atomic>

KERNEL_BEGIN

class HttpProtocolStack : public IProtocolStack
{
public:
    using RawSendHandler = IDelegate<void, UInt64, UInt64, LibPacket *>;
    using TlsHandshakeHandler = IDelegate<void, UInt64, Int32>;
    using PacketHandler = IDelegate<void, LibPacket *>;
    using CloseHandler = IDelegate<void, UInt64, Int32>;

    explicit HttpProtocolStack(Int32 mode);
    ~HttpProtocolStack() override;

    void Release() override;
    Int32 ParsingPacket(LibSession *session, LibStream<_Build::TL> &stream, UInt64 &handledBytes, UInt64 &packetCount, LibList<LibList<LibPacket *> *, _Build::TL> *&recvPacketsBatch) override;
    Int32 PacketsToBin(LibSession *session, LibPacket *packet, LibStream<_Build::TL> *stream, UInt64 &handledBytes) override;
    ICoderFactory *GetCoderFactory(Int32 opcode) override;
    void RegisterCoderFactory(Int32 opcode, ICoderFactory *factory) override;

    void Init(const std::vector<UInt64> &pollerIds);
    void SetTlsContext(HttpTlsContext *tlsContext);
    void SetMaxBodyBytes(UInt64 maxBodyBytes);
    Int32 StartTlsClient(UInt64 pollerId, UInt64 sessionId, const LibString &host);
    void FinishEof(UInt64 pollerId, UInt64 sessionId, Int32 closeReason);
    void CloseAllSessions();
    void SetRawSendHandler(RawSendHandler *handler);
    void SetTlsHandshakeHandler(TlsHandshakeHandler *handler);
    void SetPacketHandler(PacketHandler *handler);
    void SetCloseHandler(CloseHandler *handler);

private:
    struct SessionState;
    using SessionMap = std::unordered_map<UInt64, SessionState *>;

    SessionState *_GetOrCreateState(LibSession *session);
    SessionState *_GetOrCreateState(UInt64 pollerId, UInt64 sessionId, bool useTls);
    SessionState *_FindState(UInt64 pollerId, UInt64 sessionId) const;
    Int32 _DriveHandshake(SessionState &state);
    Int32 _ConsumePlain(SessionState &state, const Byte8 *data, UInt64 len, LibSession *session, UInt64 &packetCount, LibList<LibList<LibPacket *> *, _Build::TL> *&recvPacketsBatch);
    Int32 _WriteApplicationData(SessionState &state, const LibString &data, LibStream<_Build::TL> *stream, UInt64 &handledBytes);
    void _PushMessage(SessionState &state, HttpMessage *message, LibSession *session, UInt64 &packetCount, LibList<LibList<LibPacket *> *, _Build::TL> *&recvPacketsBatch);
    void _FlushWbio(SessionState &state, LibStream<_Build::TL> *stream);
    void _SendRaw(SessionState &state, const Byte8 *data, UInt64 len, Int32 opcode);
    void _NotifyHandshake(SessionState &state, Int32 errCode);

private:
    const Int32 _mode;
    std::atomic<HttpTlsContext *> _tlsContext;
    std::atomic<UInt64> _maxBodyBytes;
    std::unordered_map<UInt64, SessionMap> _ioSessions;
    RawSendHandler *_rawSendHandler;
    TlsHandshakeHandler *_tlsHandshakeHandler;
    PacketHandler *_packetHandler;
    CloseHandler *_closeHandler;
};

KERNEL_END

#endif
