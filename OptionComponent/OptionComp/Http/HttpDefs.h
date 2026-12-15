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
 * Description: HTTP/1.1公共类型、常量与协议限制
*/

#ifndef __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_HTTP_DEFS_H__
#define __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_HTTP_DEFS_H__

#pragma once

#include <kernel/common/BaseMacro.h>
#include <kernel/common/BaseType.h>

KERNEL_BEGIN

class HttpMethodType
{
public:
    enum Type : Int32
    {
        Unknown = 0,
        Get,
        Post,
        Head,
        Put,
        Delete,
        Options,
        Patch,
    };

    static const Byte8 *ToString(Int32 method);
    static Int32 FromString(const Byte8 *method, UInt64 len);
};

class HttpStatusCode
{
public:
    enum Type : Int32
    {
        Continue = 100,
        SwitchingProtocols = 101,
        Ok = 200,
        Created = 201,
        Accepted = 202,
        NoContent = 204,
        MovedPermanently = 301,
        Found = 302,
        NotModified = 304,
        BadRequest = 400,
        Unauthorized = 401,
        Forbidden = 403,
        NotFound = 404,
        MethodNotAllowed = 405,
        RequestTimeout = 408,
        LengthRequired = 411,
        PayloadTooLarge = 413,
        InternalServerError = 500,
        NotImplemented = 501,
        BadGateway = 502,
        ServiceUnavailable = 503,
        GatewayTimeout = 504,
    };

    static const Byte8 *Reason(Int32 statusCode);
};

class HttpOpcode
{
public:
    enum Type : Int32
    {
        Message = 1,
        RawData = 2,
        HttpLayerData = 3,
        TlsCloseNotify = 4,
        CloseAfterFlush = 5,
        ExpectContinue = 6,
    };
};

class HttpStackMode
{
public:
    enum Type : Int32
    {
        Server = 1,
        Client = 2,
    };
};

class HttpProtocolStackType
{
public:
    enum Type : Int32
    {
        HTTP = 1001,
        HTTPS = 1002,
    };
};

class HttpDefaultLimit
{
public:
    enum : UInt64
    {
        MAX_HEADER_BYTES = 64 * 1024,
        MAX_BODY_BYTES = 16 * 1024 * 1024,
        MAX_START_LINE_BYTES = 8 * 1024,
        MAX_CHUNKED_LINE_BYTES = 1024,
        // 单连接最大队列请求数量
        MAX_REQUEST_QUEUE_SIZE_PER_SESSION = 128,
        // 完整 body 已读入内存后, 单连接/整个 server 的排队+处理中 body 预算
        MAX_BUFFERED_BODY_BYTES_PER_SESSION = 32 * 1024 * 1024,
        MAX_BUFFERED_BODY_BYTES_PER_SERVER = 256 * 1024 * 1024,
        // 请求头收全的最长空闲时间(期间一个字节都没收到就关闭会话, 防 slowloris)
        READ_HEADER_TIMEOUT_MS = 10 * 1000,
        // 请求 body 收全的最长空闲时间(大文件慢速上传每收到数据会重新计时)
        READ_BODY_TIMEOUT_MS = 60 * 1000,
        // keep-alive 连接空闲超时: 必须大于客户端连接池的空闲时间(常见 55~60s), 否则池中连接会被服务端先关
        IDLE_TIMEOUT_MS = 75 * 1000,
    };
};

KERNEL_END

#endif
