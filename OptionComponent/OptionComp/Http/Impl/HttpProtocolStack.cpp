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
 * Description: HTTP/1.1与TLS Session协议栈实现
*/

#include <pch.h>
#include <OptionComp/Http/Impl/HttpProtocolStack.h>
#include <kernel/comp/NetEngine/Poller/impl/Session/LibSession.h>
#include <kernel/comp/NetEngine/LibSocket.h>
#include <kernel/comp/LibStream.h>
#include <kernel/common/macro.h>
#include <kernel/comp/Log/log.h>
#include <openssl/err.h>

KERNEL_BEGIN

HttpProtocolStack::HttpProtocolStack(Int32 mode, bool useTls, UInt64 sessionId, UInt64 pollerId, HttpTlsContext *tlsContext, UInt64 maxBodyBytes)
    :_mode(mode)
    ,_useTls(useTls)
    ,_sessionId(sessionId)
    ,_pollerId(pollerId)
    ,_tlsContext(tlsContext)
    ,_parser(mode, HttpDefaultLimit::MAX_HEADER_BYTES, maxBodyBytes)
    ,_ssl(NULL)
    ,_rbio(NULL)
    ,_wbio(NULL)
    ,_handshakeStarted(false)
    ,_handshaked(false)
    ,_handshakeNotified(false)
    ,_rawSendHandler(NULL)
    ,_tlsHandshakeHandler(NULL)
    ,_packetHandler(NULL)
    ,_closeHandler(NULL)
{
    if(_useTls && _tlsContext)
    {
        _ssl = _tlsContext->CreateSsl();
        if(_ssl)
        {
            _rbio = BIO_new(BIO_s_mem());
            _wbio = BIO_new(BIO_s_mem());
            if(_rbio && _wbio)
            {
                SSL_set_bio(_ssl, _rbio, _wbio);
                SSL_set_mode(_ssl, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
                if(_mode == HttpStackMode::Server)
                    SSL_set_accept_state(_ssl);
                else
                    SSL_set_connect_state(_ssl);
            }
        }
    }
}

HttpProtocolStack::~HttpProtocolStack()
{
    if(_ssl)
        SSL_free(_ssl);
    _ssl = NULL;
    _rbio = NULL;
    _wbio = NULL;
    CRYSTAL_RELEASE_SAFE(_rawSendHandler);
    CRYSTAL_RELEASE_SAFE(_tlsHandshakeHandler);
    CRYSTAL_RELEASE_SAFE(_packetHandler);
    CRYSTAL_RELEASE_SAFE(_closeHandler);
}

void HttpProtocolStack::Release()
{
    CRYSTAL_DELETE(this);
}

Int32 HttpProtocolStack::ParsingPacket(LibSession *session, LibStream<_Build::TL> &stream, UInt64 &handledBytes, UInt64 &packetCount, LibList<LibList<LibPacket *> *, _Build::TL> *&recvPacketsBatch)
{
    handledBytes = 0;
    const UInt64 bytes = static_cast<UInt64>(stream.GetReadableSize());
    if(bytes == 0)
        return Status::Success;
    const Byte8 *data = stream.GetReadBegin();
    if(!_useTls)
    {
        stream.ShiftReadPos(bytes);
        handledBytes = bytes;
        const Int32 err = _ConsumePlain(data, bytes, session, packetCount, recvPacketsBatch);
        if(err != Status::Success)
            CLOG_ERROR_GLOBAL(HttpProtocolStack, "consume plain http fail err:%d, session:%llu", err, _sessionId);
        return err;
    }

    if(!_ssl || !_rbio || !_wbio)
        return Status::Http_TlsFail;
    if(BIO_write(_rbio, data, static_cast<Int32>(bytes)) != static_cast<Int32>(bytes))
        return Status::Http_TlsFail;
    stream.ShiftReadPos(bytes);
    handledBytes = bytes;

    Int32 err = _DriveHandshake();
    if(err != Status::Success)
        return err;
    if(!_handshaked)
        return Status::Success;

    char buffer[16384];
    for(;;)
    {
        const Int32 readBytes = SSL_read(_ssl, buffer, static_cast<Int32>(sizeof(buffer)));
        if(readBytes > 0)
        {
            err = _ConsumePlain(reinterpret_cast<const Byte8 *>(buffer), static_cast<UInt64>(readBytes), session, packetCount, recvPacketsBatch);
            if(err != Status::Success)
                return err;
            continue;
        }

        const Int32 sslErr = SSL_get_error(_ssl, readBytes);
        if((sslErr == SSL_ERROR_WANT_READ) || (sslErr == SSL_ERROR_WANT_WRITE) || (sslErr == SSL_ERROR_ZERO_RETURN))
            break;
        return Status::Http_TlsFail;
    }
    _FlushWbio(NULL);
    return Status::Success;
}

Int32 HttpProtocolStack::PacketsToBin(LibSession *session, LibPacket *packet, LibStream<_Build::TL> *stream, UInt64 &handledBytes)
{
    (void)session;
    handledBytes = 0;
    if(!packet || !stream)
        return Status::ParamError;
    auto *raw = packet->GetCoder<HttpRawCoder>();
    if(packet->GetOpcode() == HttpOpcode::RawData)
    {
        if(!raw)
            return Status::ParamError;
        const LibString &data = raw->GetData();
        if(!data.empty() && !stream->Write(data.data(), static_cast<Int64>(data.size())))
            return Status::Error;
        handledBytes = data.size();
        return Status::Success;
    }

    LibString data;
    if(packet->GetOpcode() == HttpOpcode::HttpLayerData)
    {
        if(!raw)
            return Status::ParamError;
        data = raw->GetData();
    }
    else
    {
        auto *message = packet->GetCoder<HttpMessage>();
        if(!message)
            return Status::ParamError;
        if(_mode == HttpStackMode::Client)
        {
            auto *request = dynamic_cast<HttpRequest *>(message);
            if(request)
                _parser.SetHeadResponse(request->GetMethod() == HttpMethodType::Head);
        }
        data = message->Serialize();
    }
    return _WriteApplicationData(data, stream, handledBytes);
}

ICoderFactory *HttpProtocolStack::GetCoderFactory(Int32 opcode)
{
    (void)opcode;
    return NULL;
}

void HttpProtocolStack::RegisterCoderFactory(Int32 opcode, ICoderFactory *factory)
{
    (void)opcode;
    if(factory)
        factory->Release();
}

Int32 HttpProtocolStack::StartTlsClient(const LibString &host)
{
    if(!_useTls || (_mode != HttpStackMode::Client) || !_ssl)
        return Status::Http_TlsFail;
    Int32 err = _tlsContext->ConfigureClient(_ssl, host);
    if(err != Status::Success)
    {
        _NotifyHandshake(err);
        return err;
    }
    _handshakeStarted = true;
    return _DriveHandshake();
}

void HttpProtocolStack::FinishEof(Int32 closeReason)
{
    HttpMessage *message = NULL;
    Int32 err = _parser.FinishEof(message);
    if(message)
    {
        auto *packet = LibPacket::New_LibPacket();
        packet->SetSessionId(_sessionId);
        packet->SetOpcode(HttpOpcode::Message);
        packet->SetCoder(message);
        if(_packetHandler)
            _packetHandler->Invoke(packet);
        else
            packet->Release();
    }
    if((err == Status::Success) && (closeReason != Status::Success))
        err = closeReason;
    if(_closeHandler)
        _closeHandler->Invoke(_sessionId, err);
}

void HttpProtocolStack::SetRawSendHandler(RawSendHandler *handler)
{
    CRYSTAL_RELEASE_SAFE(_rawSendHandler);
    _rawSendHandler = handler;
}

void HttpProtocolStack::SetTlsHandshakeHandler(TlsHandshakeHandler *handler)
{
    CRYSTAL_RELEASE_SAFE(_tlsHandshakeHandler);
    _tlsHandshakeHandler = handler;
}

void HttpProtocolStack::SetPacketHandler(PacketHandler *handler)
{
    CRYSTAL_RELEASE_SAFE(_packetHandler);
    _packetHandler = handler;
}

void HttpProtocolStack::SetCloseHandler(CloseHandler *handler)
{
    CRYSTAL_RELEASE_SAFE(_closeHandler);
    _closeHandler = handler;
}

bool HttpProtocolStack::IsHandshaked() const { return _handshaked; }

Int32 HttpProtocolStack::_DriveHandshake()
{
    if(!_useTls || _handshaked)
        return Status::Success;
    if(!_ssl)
        return Status::Http_TlsFail;
    _handshakeStarted = true;
    const Int32 ret = _mode == HttpStackMode::Client ? SSL_connect(_ssl) : SSL_accept(_ssl);
    if(ret == 1)
    {
        _handshaked = true;
        _FlushWbio(NULL);
        _NotifyHandshake(Status::Success);
        return Status::Success;
    }

    const Int32 sslErr = SSL_get_error(_ssl, ret);
    _FlushWbio(NULL);
    if((sslErr == SSL_ERROR_WANT_READ) || (sslErr == SSL_ERROR_WANT_WRITE))
        return Status::Success;
    _NotifyHandshake(Status::Http_TlsFail);
    return Status::Http_TlsFail;
}

Int32 HttpProtocolStack::_ConsumePlain(const Byte8 *data, UInt64 len, LibSession *session, UInt64 &packetCount, LibList<LibList<LibPacket *> *, _Build::TL> *&recvPacketsBatch)
{
    Int32 err = _parser.Append(data, len);
    if(err != Status::Success)
        return err;
    if((_mode == HttpStackMode::Server) && _parser.ConsumeExpect100Continue())
    {
        static const Byte8 continueData[] = "HTTP/1.1 100 Continue\r\n\r\n";
        _SendRaw(continueData, sizeof(continueData) - 1, HttpOpcode::HttpLayerData);
    }

    for(;;)
    {
        HttpMessage *message = NULL;
        err = _parser.ParseNext(message);
        if(err != Status::Success)
            return err;
        if(!message)
            break;
        _PushMessage(message, session, packetCount, recvPacketsBatch);
    }
    return Status::Success;
}

Int32 HttpProtocolStack::_WriteApplicationData(const LibString &data, LibStream<_Build::TL> *stream, UInt64 &handledBytes)
{
    handledBytes = 0;
    if(!_useTls)
    {
        if(!data.empty() && !stream->Write(data.data(), static_cast<Int64>(data.size())))
            return Status::Error;
        handledBytes = data.size();
        return Status::Success;
    }
    if(!_handshaked)
        return Status::Http_TlsFail;

    UInt64 written = 0;
    while(written < data.size())
    {
        const UInt64 left = data.size() - written;
        const Int32 requestBytes = static_cast<Int32>(left > 0x3fffffff ? 0x3fffffff : left);
        const Int32 ret = SSL_write(_ssl, data.data() + written, requestBytes);
        if(ret <= 0)
        {
            _FlushWbio(stream);
            return Status::Http_TlsFail;
        }
        written += static_cast<UInt64>(ret);
    }
    _FlushWbio(stream);
    handledBytes = data.size();
    return Status::Success;
}

void HttpProtocolStack::_PushMessage(HttpMessage *message, LibSession *session, UInt64 &packetCount, LibList<LibList<LibPacket *> *, _Build::TL> *&recvPacketsBatch)
{
    if(!recvPacketsBatch)
    {
        if(message)
            message->Release();
        return;
    }
    auto *parsedPacket = recvPacketsBatch->End() ? recvPacketsBatch->End()->_data : NULL;
    if(!parsedPacket)
    {
        parsedPacket = LibList<LibPacket *>::New_LibList();
        recvPacketsBatch->PushBack(parsedPacket);
    }
    auto *packet = LibPacket::New_LibPacket();
    packet->SetSessionId(_sessionId);
    packet->SetOpcode(HttpOpcode::Message);
    packet->SetCoder(message);
    if(session && session->GetSock() && session->GetSock()->GetAddr())
    {
        auto addr = session->GetSock()->GetAddr();
        packet->SetLocalAddr(addr->GetLocalBriefAddr());
        packet->SetRemoteAddr(addr->GetRemoteBriefAddr());
    }
    parsedPacket->PushBack(packet);
    ++packetCount;
}

void HttpProtocolStack::_FlushWbio(LibStream<_Build::TL> *stream)
{
    if(!_wbio)
        return;
    char buffer[16384];
    for(;;)
    {
        const Int32 bytes = BIO_read(_wbio, buffer, static_cast<Int32>(sizeof(buffer)));
        if(bytes <= 0)
            break;
        if(stream)
        {
            if(!stream->Write(buffer, bytes))
                return;
        }
        else
        {
            _SendRaw(reinterpret_cast<const Byte8 *>(buffer), static_cast<UInt64>(bytes), HttpOpcode::RawData);
        }
    }
}

void HttpProtocolStack::_SendRaw(const Byte8 *data, UInt64 len, Int32 opcode)
{
    auto *packet = LibPacket::New_LibPacket();
    packet->SetSessionId(_sessionId);
    packet->SetOpcode(opcode);
    packet->SetCoder(new HttpRawCoder(data, len));
    if(_rawSendHandler)
        _rawSendHandler->Invoke(_pollerId, _sessionId, packet);
    else
        packet->Release();
}

void HttpProtocolStack::_NotifyHandshake(Int32 errCode)
{
    if(_handshakeNotified)
        return;
    _handshakeNotified = true;
    if(_tlsHandshakeHandler)
        _tlsHandshakeHandler->Invoke(_sessionId, errCode);
}

KERNEL_END
