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
 * Description: HTTP报文公共基类实现
*/

#include <pch.h>
#include <OptionComp/Http/HttpMessage.h>
#include <kernel/comp/LibStream.h>
#include <kernel/common/macro.h>
#include <cstdlib>

KERNEL_BEGIN

HttpMessage::HttpMessage()
    :_version("HTTP/1.1")
    ,_chunked(false)
{
}

HttpMessage::~HttpMessage() = default;

bool HttpMessage::Encode(LibStream<_Build::MT> &stream) const
{
    const LibString data = Serialize();
    return stream.Write(data.data(), static_cast<Int64>(data.size()));
}

bool HttpMessage::Encode(LibStream<_Build::TL> &stream) const
{
    const LibString data = Serialize();
    return stream.Write(data.data(), static_cast<Int64>(data.size()));
}

bool HttpMessage::Decode(const LibStream<_Build::MT> &stream)
{
    (void)stream;
    CLOG_ERROR_GLOBAL(HttpMessage, "HttpMessage::Decode is not supported, use HttpParser");
    return false;
}

bool HttpMessage::Decode(const LibStream<_Build::TL> &stream)
{
    (void)stream;
    CLOG_ERROR_GLOBAL(HttpMessage, "HttpMessage::Decode is not supported, use HttpParser");
    return false;
}

bool HttpMessage::Decode(LibStream<_Build::MT> &stream)
{
    (void)stream;
    CLOG_ERROR_GLOBAL(HttpMessage, "HttpMessage::Decode is not supported, use HttpParser");
    return false;
}

bool HttpMessage::Decode(LibStream<_Build::TL> &stream)
{
    (void)stream;
    CLOG_ERROR_GLOBAL(HttpMessage, "HttpMessage::Decode is not supported, use HttpParser");
    return false;
}

void HttpMessage::SetVersion(const LibString &version) { _version = version; }
const LibString &HttpMessage::GetVersion() const { return _version; }

void HttpMessage::SetHeader(const LibString &name, const LibString &value)
{
    _headers[_NormalizeHeaderName(_StripCrlf(name))] = _StripCrlf(value);
}

const LibString *HttpMessage::GetHeader(const LibString &name) const
{
    auto iter = _headers.find(_NormalizeHeaderName(_StripCrlf(name)));
    return iter == _headers.end() ? NULL : &iter->second;
}

bool HttpMessage::RemoveHeader(const LibString &name)
{
    return _headers.erase(_NormalizeHeaderName(_StripCrlf(name))) != 0;
}

const std::map<LibString, LibString> &HttpMessage::GetHeaders() const { return _headers; }

void HttpMessage::SetBody(const LibString &body) { _body = body; }

void HttpMessage::SetBody(const Byte8 *data, UInt64 len)
{
    _body.clear();
    if(data && len)
        _body.AppendData(data, static_cast<Int64>(len));
}

void HttpMessage::AppendBody(const Byte8 *data, UInt64 len)
{
    if(data && len)
        _body.AppendData(data, static_cast<Int64>(len));
}

const LibString &HttpMessage::GetBody() const { return _body; }
void HttpMessage::SetChunked(bool chunked) { _chunked = chunked; }
bool HttpMessage::IsChunked() const { return _chunked; }

void HttpMessage::SetKeepAlive(bool keepAlive)
{
    SetHeader("Connection", keepAlive ? "keep-alive" : "close");
}

bool HttpMessage::IsKeepAlive() const
{
    auto connection = GetHeader("connection");
    if(connection)
    {
        const LibString value = connection->tolower();
        if(value.find("close") != LibString::npos)
            return false;
        if(value.find("keep-alive") != LibString::npos)
            return true;
    }
    return _version == "HTTP/1.1";
}

LibString HttpMessage::_BuildHead(const LibString &startLine, bool bodyAllowed, bool emitContentLength, bool includeBody) const
{
    LibString out(startLine);
    out.AppendData("\r\n");

    // 分帧归一化: Content-Length 与 Transfer-Encoding 只能二选一(RFC 7230 3.3.3),
    // TE 只允许 chunked; 两者同时出现是请求/响应走私向量, 这里强制纠正为 chunked
    bool bodyAllowedChunked = _chunked;
    bool hasContentLength = false;
    for(const auto &iter : _headers)
    {
        if(iter.first == "content-length")
        {
            hasContentLength = true;
            continue;
        }

        if(iter.first == "transfer-encoding")
        {
            const LibString value = iter.second.tolower();
            if(value.find("chunked") != LibString::npos)
            {
                bodyAllowedChunked = true;
            }
            else
            {
                CLOG_ERROR("drop unsupported transfer-encoding:%s, only chunked is allowed", iter.second.c_str());
            }
            continue;
        }

        out.AppendData(iter.first).AppendData(": ").AppendData(iter.second).AppendData("\r\n");
    }

    if(bodyAllowedChunked)
    {
        if(bodyAllowed)
            out.AppendData("Transfer-Encoding: chunked\r\n");
    }
    else if(emitContentLength)
    {
        // Content-Length 一律按实际 body 长度重算: handler 设错 CL 会造成客户端错位/响应走私
        if(hasContentLength)
        {
            for(const auto &iter : _headers)
            {
                if(iter.first != "content-length")
                    continue;

                const auto handlerLength = ::strtoull(iter.second.c_str(), NULL, 10);
                if(handlerLength != static_cast<UInt64>(_body.size()))
                {
                    CLOG_WARN("response content-length mismatch handler:%llu body:%llu, use body size"
                        , static_cast<UInt64>(handlerLength), static_cast<UInt64>(_body.size()));
                }
                break;
            }
        }

        out.AppendFormat("Content-Length: %llu\r\n", static_cast<UInt64>(_body.size()));
    }
    out.AppendData("\r\n");

    if(!bodyAllowed || !includeBody)
        return out;

    if(bodyAllowedChunked)
    {
        if(!_body.empty())
        {
            out.AppendFormat("%llx\r\n", static_cast<UInt64>(_body.size()));
            out.AppendData(_body).AppendData("\r\n");
        }
        out.AppendData("0\r\n\r\n");
    }
    else if(!_body.empty())
    {
        out.AppendData(_body);
    }
    return out;
}

LibString HttpMessage::_NormalizeHeaderName(const LibString &name)
{
    return name.tolower();
}

// header 名/值/状态短语里出现 CR/LF 会造成报文拆分注入, 统一剥离
LibString HttpMessage::_StripCrlf(const LibString &value)
{
    if((value.find('\r') == LibString::npos) && (value.find('\n') == LibString::npos))
        return value;

    LibString out;
    for(UInt64 idx = 0; idx < value.size(); ++idx)
    {
        const Byte8 ch = value[idx];
        if((ch == '\r') || (ch == '\n'))
            continue;

        out.AppendData(&ch, 1);
    }
    return out;
}

KERNEL_END
