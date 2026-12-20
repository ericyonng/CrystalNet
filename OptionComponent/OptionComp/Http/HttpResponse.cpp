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
 * Description: HTTP响应对象实现
*/

#include <pch.h>
#include <OptionComp/Http/HttpResponse.h>
#include <OptionComp/Http/Impl/HttpGzip.h>

#include "kernel/comp/Log/GlobalLog.h"
#include "kernel/comp/Log/ILog.h"
#include "kernel/comp/Log/LogMacro.h"

KERNEL_BEGIN
    HttpResponse::HttpResponse()
    :_statusCode(HttpStatusCode::Ok)
    ,_reason(HttpStatusCode::Reason(HttpStatusCode::Ok))
    ,_suppressBody(false)
{
}

HttpResponse::HttpResponse(const HttpResponse &other)
    :HttpMessage(other)
    ,_statusCode(other._statusCode)
    ,_reason(other._reason)
    ,_suppressBody(other._suppressBody)
    ,_eofDelimited(other._eofDelimited)
    ,_autoGzipMinBytes(other._autoGzipMinBytes)
    ,_autoGzipAccepted(other._autoGzipAccepted)
{
    // BodyStream 是独占委托, 拷贝普通响应内容但不复制流所有权
}

HttpResponse &HttpResponse::operator=(const HttpResponse &other)
{
    if(this == &other)
        return *this;

    HttpMessage::operator=(other);
    _statusCode = other._statusCode;
    _reason = other._reason;
    _suppressBody = other._suppressBody;
    _eofDelimited = other._eofDelimited;
    _autoGzipMinBytes = other._autoGzipMinBytes;
    _autoGzipAccepted = other._autoGzipAccepted;
    CRYSTAL_RELEASE_SAFE(_bodyStream);
    return *this;
}

HttpResponse::HttpResponse(HttpResponse &&other) noexcept
    :HttpResponse()
{
    TakeFrom(other);
}

HttpResponse &HttpResponse::operator=(HttpResponse &&other) noexcept
{
    TakeFrom(other);
    return *this;
}

void HttpResponse::SetStatusCode(Int32 statusCode)
{
    _statusCode = statusCode;
    _reason = HttpStatusCode::Reason(statusCode);
}

void HttpResponse::TakeFrom(HttpResponse &other)
{
    if(this == &other)
        return;

    HttpMessage::operator=(std::move(other));

    _statusCode = other._statusCode;
    _reason = std::move(other._reason);
    _suppressBody = other._suppressBody;
    _eofDelimited = other._eofDelimited;
    _autoGzipMinBytes = other._autoGzipMinBytes;
    _autoGzipAccepted = other._autoGzipAccepted;
    other._eofDelimited = false;
    other._autoGzipMinBytes = 0;
    other._autoGzipAccepted = false;

    if(_bodyStream)
    {
        _bodyStream->Release();
        _bodyStream = NULL;
    }
    _bodyStream = other._bodyStream;
    other._bodyStream = NULL;
}

HttpResponse::~HttpResponse()
{
    if(_bodyStream)
    {
        _bodyStream->Release();
        _bodyStream = NULL;
    }
}

void HttpResponse::SetBodyStream(BodyStream *stream)
{
    if(_bodyStream == stream)
        return;

    CRYSTAL_RELEASE_SAFE(_bodyStream);
    _bodyStream = stream;
}

HttpResponse::BodyStream *HttpResponse::GetBodyStream() const
{
    return _bodyStream;
}

void HttpResponse::Release()
{
    HttpResponse::DeleteThreadLocal_HttpResponse(this);
}

Int32 HttpResponse::GetStatusCode() const { return _statusCode; }
void HttpResponse::SetReason(const LibString &reason) { _reason = _StripCrlf(reason); }
const LibString &HttpResponse::GetReason() const { return _reason; }
void HttpResponse::SetSuppressBody(bool suppress) { _suppressBody = suppress; }
bool HttpResponse::IsSuppressBody() const { return _suppressBody; }

void HttpResponse::_CollectParams(std::map<LibString, LibString> &out) const
{
    if(_body.empty())
        return;

    const LibString lowerContentType = GetHeader("content-type")
        ? GetHeader("content-type")->tolower() : LibString();
    if(lowerContentType.find("application/x-www-form-urlencoded") != LibString::npos)
    {
        ParseUrlEncodedParams(_body, out, true);
    }
    else if((lowerContentType.find("json") != LibString::npos)
        || (lowerContentType.empty() && LooksLikeJsonBody(_body)))
    {
        ParseJsonParams(_body, out);
    }
    else if(lowerContentType.empty() && (_body[0] != '<') && (_body.find('=') != LibString::npos))
    {
        // 未声明 Content-Type、不是 JSON/XML 且形如 k=v 时按表单兜底
        ParseUrlEncodedParams(_body, out, true);
    }
}

void HttpResponse::SetAutoGzip(UInt64 minBytes, bool accepted)
{
    _autoGzipMinBytes = minBytes;
    _autoGzipAccepted = accepted;
}

void HttpResponse::ApplyAutoGzip()
{
    const UInt64 minBytes = _autoGzipMinBytes;
    const bool accepted = _autoGzipAccepted;
    _autoGzipMinBytes = 0;
    _autoGzipAccepted = false;
    if(!accepted || (minBytes == 0) || _bodyStream || _chunked
        || (GetHeader("content-encoding") != NULL) || (_statusCode != HttpStatusCode::Ok)
        || (_body.size() < minBytes))
        return;

    LibString compressed;
    if(!HttpGzip::Compress(_body, compressed))
    {
        CLOG_WARN("auto gzip response fail in io thread");
        return;
    }

    SetBody(std::move(compressed));
    SetHeader("Content-Encoding", "gzip");
    RemoveHeader("content-length");

    const LibString *primaryVary = GetHeader("vary");
    const auto *additionalVary = GetAdditionalHeaderValues("vary");
    LibString combined;
    bool hasAcceptEncoding = false;
    const auto combineValue = [&combined, &hasAcceptEncoding](const LibString &value)
    {
        UInt64 pos = 0;
        while(pos <= value.size())
        {
            const auto comma = value.find(',', pos);
            LibString token = (comma == LibString::npos) ? value.substr(pos) : value.substr(pos, comma - pos);
            token = token.tolower();
            const UInt64 begin = token.find_first_not_of(" \t");
            const UInt64 end = token.find_last_not_of(" \t");
            if((begin != LibString::npos) && (token.substr(begin, end - begin + 1) == "accept-encoding"))
                hasAcceptEncoding = true;
            if(comma == LibString::npos)
                break;
            pos = comma + 1;
        }
        if(!combined.empty())
            combined.AppendData(", ");
        combined.AppendData(value);
    };
    if(primaryVary)
        combineValue(*primaryVary);
    if(additionalVary)
    {
        for(const auto &value : *additionalVary)
            combineValue(value);
    }
    if(hasAcceptEncoding)
        return;
    if(combined.empty())
        SetHeader("Vary", "Accept-Encoding");
    else
        SetHeader("Vary", combined.AppendData(", Accept-Encoding"));
}

LibString HttpResponse::SerializeHead() const
{
    const bool statusAllowsBody = !((_statusCode >= 100 && _statusCode < 200) || _statusCode == HttpStatusCode::NoContent || _statusCode == HttpStatusCode::NotModified);
    const bool bodyAllowed = statusAllowsBody && !_suppressBody;
    LibString startLine;
    startLine.AppendFormat("%s %d %s", _version.c_str(), _statusCode, _reason.c_str());
    return _BuildHead(startLine, bodyAllowed, statusAllowsBody, false);
}

template<typename StreamType>
ALWAYS_INLINE bool HttpResponse::_EncodeTo(StreamType &stream) const
{
    const LibString head = SerializeHead();
    if(!head.empty() && !stream.Write(head.data(), static_cast<Int64>(head.size())))
        return false;

    const bool statusAllowsBody = !((_statusCode >= 100 && _statusCode < 200) || _statusCode == HttpStatusCode::NoContent || _statusCode == HttpStatusCode::NotModified);
    if(!statusAllowsBody || _suppressBody)
        return true;

    if(_chunked && (_version == "HTTP/1.1"))
    {
        if(!_body.empty())
        {
            LibString framed;
            framed.AppendFormat("%llx\r\n", static_cast<UInt64>(_body.size()));
            framed.AppendData(_body).AppendData("\r\n");
            if(!stream.Write(framed.data(), static_cast<Int64>(framed.size())))
                return false;
        }

        static const Byte8 endChunk[] = "0\r\n\r\n";
        return stream.Write(endChunk, sizeof(endChunk) - 1);
    }

    return _body.empty() || stream.Write(_body.data(), static_cast<Int64>(_body.size()));
}

bool HttpResponse::Encode(LibStream<_Build::MT> &stream) const
{
    return _EncodeTo(stream);
}

bool HttpResponse::Encode(LibStream<_Build::TL> &stream) const
{
    return _EncodeTo(stream);
}

LibString HttpResponse::Serialize() const
{
    const bool statusAllowsBody = !((_statusCode >= 100 && _statusCode < 200) || _statusCode == HttpStatusCode::NoContent || _statusCode == HttpStatusCode::NotModified);
    const bool bodyAllowed = statusAllowsBody && !_suppressBody;
    LibString startLine;
    startLine.AppendFormat("%s %d %s", _version.c_str(), _statusCode, _reason.c_str());
    return _BuildHead(startLine, bodyAllowed, statusAllowsBody);
}

KERNEL_END
