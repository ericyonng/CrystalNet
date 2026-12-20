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
 * Description: HTTP响应报文
*/

#ifndef __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_HTTP_RESPONSE_H__
#define __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_HTTP_RESPONSE_H__

#pragma once

#include <OptionComp/Http/HttpMessage.h>
#include <kernel/comp/Delegate/IDelegate.h>
#include <kernel/comp/LibStream.h>

KERNEL_BEGIN

class HttpResponse : public HttpMessage
{
    POOL_CREATE_OBJ_DEFAULT_P1(HttpMessage, HttpResponse);
    
public:
    HttpResponse();
    HttpResponse(const HttpResponse &other);
    HttpResponse &operator=(const HttpResponse &other);
    HttpResponse(HttpResponse &&other) noexcept;
    HttpResponse &operator=(HttpResponse &&other) noexcept;
    ~HttpResponse() override;

    // 接管另一个响应的内容(移动字段, 源对象变为可安全析构状态), 避免整包拷贝
    void TakeFrom(HttpResponse &other);

    virtual void Release() override;

    void SetStatusCode(Int32 statusCode);
    Int32 GetStatusCode() const;
    void SetReason(const LibString &reason);
    const LibString &GetReason() const;
    void SetSuppressBody(bool suppress);
    bool IsSuppressBody() const;
    // 传输层分帧标记: 无 CL/TE 的响应只能由 EOF 定界, 完成后不可复用连接
    void SetEofDelimited(bool eofDelimited) { _eofDelimited = eofDelimited; }
    bool IsEofDelimited() const { return _eofDelimited; }
    LibString Serialize() const override;
    // 只序列化 head(含 Content-Length/Transfer-Encoding), body 由调用方分两次写
    LibString SerializeHead() const;
    // owner 只快照压缩策略, 实际压缩在 I/O 线程 PacketsToBin 中执行
    void SetAutoGzip(UInt64 minBytes, bool accepted);
    void ApplyAutoGzip();
    bool Encode(LibStream<_Build::MT> &stream) const override;
    bool Encode(LibStream<_Build::TL> &stream) const override;

    // 流式响应体: producer 每次产出一块(空块表示结束), 由 SendHttpMsg 按 chunked 分块发送。
    // 组件接管 stream 所有权, 替换/置空/析构时 Release; 移动转移所有权, 普通拷贝不复制流。
    using BodyStream = IDelegate<Int32, LibString &>;
    void SetBodyStream(BodyStream *stream);
    BodyStream *GetBodyStream() const;

private:
    Int32 _statusCode;
    LibString _reason;
    bool _suppressBody;
    bool _eofDelimited = false;
    UInt64 _autoGzipMinBytes = 0;
    bool _autoGzipAccepted = false;
    BodyStream *_bodyStream = NULL;

    void _CollectParams(std::map<LibString, LibString> &out) const override;

    template<typename StreamType>
    bool _EncodeTo(StreamType &stream) const;
};

KERNEL_END

#endif
