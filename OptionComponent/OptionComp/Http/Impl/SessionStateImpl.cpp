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
 * Date: 2026-12-03
 * Author: Eric Yonng
 * Description: HTTP 会话状态
*/

#include <pch.h>
#include <OptionComp/Http/Impl/SessionStateImpl.h>

#include "OptionComp/Http/HttpDefs.h"
#include <OptionComp/Http/Impl/HttpParser.h>
#include <kernel/comp/Timer/LibTimer.h>
#include <openssl/err.h>
#include <OptionComp/Http/Impl/HttpTlsContext.h>

KERNEL_BEGIN

SessionStateImpl::SessionStateImpl(Int32 mode, bool useTls, UInt64 sessionId, UInt64 pollerId, HttpTlsContext *tlsContext, UInt64 maxBodyBytes)
:_useTls(useTls)
,_mode(mode)
,_sessionId(sessionId)
,_pollerId(pollerId)
,_tlsContext(tlsContext)
,_parser(HttpParser::Create(mode, HttpDefaultLimit::MAX_HEADER_BYTES, maxBodyBytes))
,_ssl(NULL)
,_rbio(NULL)
,_wbio(NULL)
,_readTimer(NULL)
,_readHeaderTimeoutMs(static_cast<Int64>(HttpDefaultLimit::READ_HEADER_TIMEOUT_MS))
,_readBodyTimeoutMs(static_cast<Int64>(HttpDefaultLimit::READ_BODY_TIMEOUT_MS))
,_idleTimeoutMs(static_cast<Int64>(HttpDefaultLimit::IDLE_TIMEOUT_MS))
,_handshakeStarted(false)
,_handshaked(false)
,_handshakeNotified(false)
{
    if(!_useTls)
        return;

    if(_tlsContext)
        _ssl = _tlsContext->CreateSsl();
    if(_ssl)
    {
        _rbio = BIO_new(BIO_s_mem());
        _wbio = BIO_new(BIO_s_mem());
    }
    if(_ssl && _rbio && _wbio)
    {
        SSL_set_bio(_ssl, _rbio, _wbio);
        SSL_set_mode(_ssl, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
        if(mode == HttpStackMode::Server)
            SSL_set_accept_state(_ssl);
        else
            SSL_set_connect_state(_ssl);
        return;
    }

    if(_ssl)
        SSL_free(_ssl);
    if(_rbio)
        BIO_free(_rbio);
    if(_wbio)
        BIO_free(_wbio);
    _ssl = NULL;
    _rbio = NULL;
    _wbio = NULL;
}

SessionStateImpl::~SessionStateImpl()
{
    if(_readTimer)
    {
        LibTimer::DeleteThreadLocal_LibTimer(_readTimer);
        _readTimer = NULL;
    }

    if(_ssl)
        SSL_free(_ssl);
    _ssl = NULL;
    _rbio = NULL;
    _wbio = NULL;
    
    CRYSTAL_RELEASE_SAFE(_parser);
}

SessionStateImpl* SessionStateImpl::Create(Int32 mode, bool useTls, UInt64 sessionId, UInt64 pollerId, HttpTlsContext *tlsContext, UInt64 maxBodyBytes)
{
  return SessionStateImpl::NewThreadLocal_SessionStateImpl(mode, useTls, sessionId, pollerId, tlsContext, maxBodyBytes);
}

void SessionStateImpl::Release()
{
    SessionStateImpl::DeleteThreadLocal_SessionStateImpl(this);
}

bool SessionStateImpl::IsValid() const
{
    return !_useTls || (_ssl && _rbio && _wbio);
}

KERNEL_END
