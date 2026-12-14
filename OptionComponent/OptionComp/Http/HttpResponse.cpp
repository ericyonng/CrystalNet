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

KERNEL_BEGIN

HttpResponse::HttpResponse()
    :_statusCode(HttpStatusCode::Ok)
    ,_reason(HttpStatusCode::Reason(HttpStatusCode::Ok))
    ,_suppressBody(false)
{
}

void HttpResponse::SetStatusCode(Int32 statusCode)
{
    _statusCode = statusCode;
    _reason = HttpStatusCode::Reason(statusCode);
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

LibString HttpResponse::Serialize() const
{
    const bool statusAllowsBody = !((_statusCode >= 100 && _statusCode < 200) || _statusCode == HttpStatusCode::NoContent || _statusCode == HttpStatusCode::NotModified);
    const bool bodyAllowed = statusAllowsBody && !_suppressBody;
    LibString startLine;
    startLine.AppendFormat("%s %d %s", _version.c_str(), _statusCode, _reason.c_str());
    return _BuildHead(startLine, bodyAllowed, statusAllowsBody);
}

KERNEL_END
