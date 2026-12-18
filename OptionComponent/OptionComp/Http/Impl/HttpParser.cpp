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
 * Description: HTTP/1.1增量解析器实现
*/

#include <pch.h>
#include <OptionComp/Http/Impl/HttpParser.h>
#include <OptionComp/Http/Impl/HttpUrl.h>
#include <string>
#include <vector>
#include <kernel/common/macro.h>
#include <charconv>
#include <cstring>
#include <string_view>
#include <algorithm>

KERNEL_BEGIN

namespace
{
    static std::string_view TrimHttpOws(std::string_view value)
    {
        while(!value.empty() && (value.front() == ' ' || value.front() == '\t'))
            value.remove_prefix(1);
        while(!value.empty() && (value.back() == ' ' || value.back() == '\t'))
            value.remove_suffix(1);
        return value;
    }

    static bool IsHttpToken(std::string_view value)
    {
        if(value.empty())
            return false;
        static const char *separators = "()<>@,;:\\\"/[]?={} \t";
        for(unsigned char ch : value)
        {
            if((ch <= 0x20) || (ch >= 0x7f) || (std::strchr(separators, ch) != NULL))
                return false;
        }
        return true;
    }

    static bool HasInvalidHttpControl(std::string_view value, bool allowTab = false)
    {
        for(unsigned char ch : value)
        {
            if(allowTab && (ch == '\t'))
                continue;
            if((ch < 0x20) || (ch == 0x7f))
                return true;
        }
        return false;
    }

    static LibString ToHttpString(std::string_view value)
    {
        LibString out;
        if(!value.empty())
            out.AppendData(value.data(), static_cast<Int64>(value.size()));
        return out;
    }

    static bool ParseHttpUInt64(std::string_view value, UInt64 &out, Int32 base = 10)
    {
        value = TrimHttpOws(value);
        if(value.empty())
            return false;
        UInt64 result = 0;
        auto parsed = std::from_chars(value.data(), value.data() + value.size(), result, base);
        if((parsed.ec != std::errc()) || (parsed.ptr != value.data() + value.size()))
            return false;
        out = result;
        return true;
    }

    static bool AsciiEqualsIgnoreCase(std::string_view value, const char *lowerLiteral)
    {
        const size_t literalLen = ::strlen(lowerLiteral);
        if(value.size() != literalLen)
            return false;
        for(size_t idx = 0; idx < literalLen; ++idx)
        {
            unsigned char ch = static_cast<unsigned char>(value[idx]);
            if((ch >= 'A') && (ch <= 'Z'))
                ch = static_cast<unsigned char>(ch + 0x20);
            if(ch != static_cast<unsigned char>(lowerLiteral[idx]))
                return false;
        }
        return true;
    }
}

HttpParser::HttpParser(Int32 mode, UInt64 maxHeaderBytes, UInt64 maxBodyBytes)
    :_mode(mode)
    ,_maxHeaderBytes(maxHeaderBytes)
    ,_maxBodyBytes(maxBodyBytes)
    ,_current(NULL)
    ,_stage(Start)
    ,_errCode(Status::Success)
    ,_bodyRemaining(0)
    ,_chunkRemaining(0)
    ,_trailerBytes(0)
    ,_headResponse(false)
    ,_expect100Continue(false)
{
}

HttpParser::~HttpParser()
{
    _ResetMessage();
}

HttpParser *HttpParser::Create(Int32 mode, UInt64 maxHeaderBytes, UInt64 maxBodyBytes)
{
    return HttpParser::NewThreadLocal_HttpParser(mode, maxHeaderBytes, maxBodyBytes);
}

void HttpParser::Release()
{
    HttpParser::DeleteThreadLocal_HttpParser(this);
}

Int32 HttpParser::Append(const Byte8 *data, UInt64 len)
{
    if(_stage == Error)
        return _errCode;
    if(!data && len)
        return _Fail(Status::ParamError);
    if(len)
        _buffer.AppendData(data, static_cast<Int64>(len));
    return Status::Success;
}

void HttpParser::_Consume(UInt64 len)
{
    const UInt64 consumed = std::min<UInt64>(len, _Remaining());
    _messageWireBytes += consumed;
    _readPos = std::min<UInt64>(_buffer.size(), _readPos + len);
    if((_readPos >= 64 * 1024) || ((_readPos > 0) && ((_readPos * 2) >= _buffer.size())))
    {
        _buffer.erase(0, _readPos);
        _readPos = 0;
    }
}

Int32 HttpParser::ParseNext(HttpMessage *&message)
{
    message = NULL;
    if(_stage == Error)
        return _errCode;

    for(;;)
    {
        switch(_stage)
        {
        case Start:
        {
            const Int32 err = _ParseStart(message);
            if(err != Status::Success)
                return err;
            if(message)
                return Status::Success;
            if(_stage == Start)
                return Status::Success;
            break;
        }
        case FixedBody:
        {
            const Int32 err = _ParseFixedBody(message);
            if((err != Status::Success) || message || (_stage == FixedBody))
                return err;
            break;
        }
        case ChunkSize:
        {
            const Int32 err = _ParseChunkSize();
            if(err != Status::Success)
                return err;
            if(_stage == ChunkSize)
                return Status::Success;
            break;
        }
        case ChunkData:
        {
            const Int32 err = _ParseChunkData();
            if(err != Status::Success)
                return err;
            if(_stage == ChunkData)
                return Status::Success;
            break;
        }
        case ChunkDataEnd:
        {
            const Int32 err = _ParseChunkDataEnd();
            if(err != Status::Success)
                return err;
            if(_stage == ChunkDataEnd)
                return Status::Success;
            break;
        }
        case ChunkTrailer:
        {
            const Int32 err = _ParseChunkTrailer(message);
            if((err != Status::Success) || message || (_stage == ChunkTrailer))
                return err;
            break;
        }
        case EofBody:
        {
            const UInt64 remaining = _Remaining();
            if(remaining != 0)
            {
                if((_current->GetBody().size() + remaining) > _maxBodyBytes)
                    return _Fail(Status::Http_BodyTooLarge);
                _current->AppendBody(_ReadBegin(), remaining);
                _Consume(remaining);
            }
            return Status::Success;
        }
        case Error:
            return _errCode;
        default:
            return _Fail(Status::Http_BadMessage);
        }
    }
}

Int32 HttpParser::FinishEof(HttpMessage *&message)
{
    message = NULL;
    if(_stage == Error)
        return _errCode;
    if(_stage == EofBody)
    {
        Int32 err = ParseNext(message);
        if(err != Status::Success)
            return err;
        return _Complete(message);
    }
    if(_current || (_Remaining() != 0))
        return Status::Http_SessionClosed;
    return Status::Success;
}

void HttpParser::SetHeadResponse(bool isHead)
{
    _headResponse = isHead;
}

bool HttpParser::ConsumeExpect100Continue(UInt64 *sequence)
{
    if(!_expect100Continue)
        return false;
    if(sequence)
    {
        if(auto *request = dynamic_cast<HttpRequest *>(_current))
            *sequence = request->GetRequestSequence();
    }
    _expect100Continue = false;
    return true;
}

bool HttpParser::IsEofBody() const
{
    return _stage == EofBody;
}

bool HttpParser::HasPendingData() const
{
    return (_stage != Start) || (_Remaining() != 0);
}

bool HttpParser::IsReceivingHeader() const
{
    // Start 表示还在等起始行/header; 其它 stage(FixedBody/Chunk*/EofBody) 是 body 阶段
    return _stage == Start;
}

bool HttpParser::NormalizePath(std::string_view path, LibString &out)
{
    const auto hexValue = [](char value) -> Int32
    {
        if((value >= '0') && (value <= '9')) return value - '0';
        if((value >= 'a') && (value <= 'f')) return value - 'a' + 10;
        if((value >= 'A') && (value <= 'F')) return value - 'A' + 10;
        return -1;
    };

    LibString normalized;
    std::string segment;
    bool trailingSlash = false;
    const auto flushSegment = [&normalized, &segment]() -> bool
    {
        if(segment.empty() || (segment == "."))
        {
            segment.clear();
            return true;
        }
        if(segment == "..")
        {
            segment.clear();
            if(normalized.empty())
                return false;
            const auto slashPos = normalized.rfind('/');
            if(slashPos == LibString::npos)
                return false;
            normalized.erase(slashPos);
            return true;
        }
        normalized.AppendData("/");
        normalized.AppendData(segment.data(), static_cast<Int64>(segment.size()));
        segment.clear();
        return true;
    };

    for(UInt64 idx = 0; idx < path.size(); ++idx)
    {
        const char ch = path[idx];
        if((static_cast<U8>(ch) < 0x20) || (static_cast<U8>(ch) == 0x7f))
            return false;
        if(ch == '/')
        {
            if(!flushSegment())
                return false;
            trailingSlash = (idx + 1 == path.size());
            continue;
        }
        if(ch != '%')
        {
            segment.push_back(ch);
            continue;
        }
        if(idx + 2 >= path.size())
            return false;
        const Int32 hi = hexValue(path[idx + 1]);
        const Int32 lo = hexValue(path[idx + 2]);
        if((hi < 0) || (lo < 0))
            return false;
        const char code = static_cast<char>((hi << 4) | lo);
        if((static_cast<U8>(code) < 0x20) || (static_cast<U8>(code) == 0x7f))
            return false;
        // 路径分隔符及 query/fragment 边界保留原始百分号编码, 防止规范化后改变 URI 结构或伪造参数
        if((code == '/') || (code == '\\') || (code == '?') || (code == '#'))
            segment.append(path.data() + idx, 3);
        else
            segment.push_back(code);
        idx += 2;
    }

    // 末尾 "." / ".." 被移除后仍表示目录, RFC remove_dot_segments 会保留尾斜杠
    const bool finalDotSegment = (segment == ".") || (segment == "..");
    if(!flushSegment())
        return false;
    if(finalDotSegment)
        trailingSlash = true;

    if(normalized.empty())
    {
        out = "/";
        return true;
    }
    if(trailingSlash)
        normalized.AppendData("/");
    out = std::move(normalized);
    return true;
}

Int32 HttpParser::_ParseStart(HttpMessage *&message)
{
    const auto headerEnd = _buffer.find("\r\n\r\n", _headerSearchPos);
    if(headerEnd == LibString::npos)
    {
        if(_Remaining() > _maxHeaderBytes)
            return _Fail(Status::Http_HeaderTooLarge);
        const auto firstLineEnd = _buffer.find("\r\n", _startLineSearchPos);
        if((firstLineEnd == LibString::npos) && (_Remaining() > HttpDefaultLimit::MAX_START_LINE_BYTES))
            return _Fail(Status::Http_HeaderTooLarge);
        // 下次只从可能构成完整分隔符的尾部重叠区继续扫描
        _headerSearchPos = (_buffer.size() >= 3) ? (_buffer.size() - 3) : _readPos;
        if(_headerSearchPos < _readPos)
            _headerSearchPos = _readPos;
        if(firstLineEnd == LibString::npos)
            _startLineSearchPos = (_buffer.size() >= 1) ? (_buffer.size() - 1) : _readPos;
        else
            _startLineSearchPos = firstLineEnd;
        if(_startLineSearchPos < _readPos)
            _startLineSearchPos = _readPos;
        return Status::Success;
    }
    if(((headerEnd + 4) - _readPos) > _maxHeaderBytes)
        return _Fail(Status::Http_HeaderTooLarge);

    std::string_view block(_ReadBegin(), headerEnd - _readPos);
    const auto firstEnd = block.find("\r\n");
    const std::string_view firstLine = firstEnd == std::string_view::npos ? block : block.substr(0, firstEnd);
    if(firstLine.empty() || (firstLine.size() > HttpDefaultLimit::MAX_START_LINE_BYTES))
        return _Fail(Status::Http_BadMessage);

    LibString absoluteQuery;
    LibString absoluteAuthority;
    LibString absoluteScheme;
    if(_mode == HttpStackMode::Server)
    {
        const auto firstSpace = firstLine.find(' ');
        const auto lastSpace = firstLine.rfind(' ');
        if((firstSpace == std::string_view::npos) || (lastSpace == firstSpace))
            return _Fail(Status::Http_BadMessage);
        const auto methodText = firstLine.substr(0, firstSpace);
        std::string_view target = firstLine.substr(firstSpace + 1, lastSpace - firstSpace - 1);
        const auto version = firstLine.substr(lastSpace + 1);
        const Int32 method = HttpMethodType::FromString(methodText.data(), methodText.size());
        if((method == HttpMethodType::Unknown) || target.empty())
            return _Fail(Status::Http_BadMessage);
        if((version != "HTTP/1.1") && (version != "HTTP/1.0"))
            return _Fail(Status::Http_BadMessage);

        if(HasInvalidHttpControl(target) || (target.find(' ') != std::string_view::npos))
            return _Fail(Status::Http_BadMessage);

        // absolute-form 只允许 http/https 且 scheme 必须位于起始位置; query 中的 :// 不参与判断
        bool absoluteForm = false;
        if(const auto schemePos = target.find("://"); schemePos != std::string_view::npos)
        {
            const auto scheme = ToHttpString(target.substr(0, schemePos)).tolower();
            absoluteForm = (scheme == "http") || (scheme == "https");
            if(absoluteForm)
            {
                HttpUrl parsedAbsolute;
                if(HttpUrl::Parse(ToHttpString(target), parsedAbsolute, false) != Status::Success)
                    return _Fail(Status::Http_BadMessage);
                absoluteAuthority = parsedAbsolute.MakeHostHeader();
                absoluteScheme = parsedAbsolute._scheme;

                const auto authorityBegin = schemePos + 3;
                const auto pathPos = target.find('/', authorityBegin);
                const auto authorityQueryPos = target.find('?', authorityBegin);
                if((pathPos == std::string_view::npos)
                    || ((authorityQueryPos != std::string_view::npos) && (authorityQueryPos < pathPos)))
                {
                    if(authorityQueryPos != std::string_view::npos)
                        absoluteQuery = ToHttpString(target.substr(authorityQueryPos + 1));
                    target = std::string_view("/");
                }
                else
                {
                    target = target.substr(pathPos);
                }
            }
        }

        if((target == "*") && (method != HttpMethodType::Options))
            return _Fail(Status::Http_BadMessage);
        if(!absoluteForm && (target != "*") && (target.front() != '/'))
            return _Fail(Status::Http_BadMessage);

        const auto queryPos = target.find('?');
        const std::string_view rawPath = (queryPos == std::string_view::npos) ? target : target.substr(0, queryPos);
        LibString normalizedPath;
        if(!NormalizePath(rawPath, normalizedPath))
            return _Fail(Status::Http_BadMessage);

        auto *request = HttpRequest::NewThreadLocal_HttpRequest(method);
        request->SetRequestSequence(_nextRequestSequence++);
        request->SetVersion(ToHttpString(version));
        request->SetPath(normalizedPath);
        if(queryPos != std::string_view::npos)
            request->SetQuery(ToHttpString(target.substr(queryPos + 1)));
        else if(!absoluteQuery.empty())
            request->SetQuery(absoluteQuery);
        _current = request;
    }
    else
    {
        const auto firstSpace = firstLine.find(' ');
        if(firstSpace == std::string_view::npos)
            return _Fail(Status::Http_BadMessage);
        const auto secondSpace = firstLine.find(' ', firstSpace + 1);
        const auto version = firstLine.substr(0, firstSpace);
        if((version != "HTTP/1.1") && (version != "HTTP/1.0"))
            return _Fail(Status::Http_BadMessage);
        const auto statusText = firstLine.substr(firstSpace + 1, secondSpace == std::string_view::npos ? std::string_view::npos : secondSpace - firstSpace - 1);
        UInt64 status = 0;
        if((statusText.size() != 3) || !ParseHttpUInt64(statusText, status) || (status < 100) || (status > 999))
            return _Fail(Status::Http_BadMessage);

        auto *response = HttpResponse::NewThreadLocal_HttpResponse();
        response->SetVersion(ToHttpString(version));
        response->SetStatusCode(static_cast<Int32>(status));
        if(secondSpace != std::string_view::npos)
            response->SetReason(ToHttpString(TrimHttpOws(firstLine.substr(secondSpace + 1))));
        _current = response;
    }

    std::string_view headers = firstEnd == std::string_view::npos ? std::string_view() : block.substr(firstEnd + 2);
    bool seenContentLength = false;
    bool seenTransferEncoding = false;
    bool seenHost = false;
    while(!headers.empty())
    {
        const auto lineEnd = headers.find("\r\n");
        const std::string_view line = lineEnd == std::string_view::npos ? headers : headers.substr(0, lineEnd);
        if(line.empty())
            return _Fail(Status::Http_BadMessage);
        const auto colon = line.find(':');
        if(colon == std::string_view::npos || colon == 0)
            return _Fail(Status::Http_BadMessage);
        const auto name = line.substr(0, colon);
        const auto value = TrimHttpOws(line.substr(colon + 1));
        if(!IsHttpToken(name) || HasInvalidHttpControl(value, true))
            return _Fail(Status::Http_BadMessage);

        // 重复 CL/TE/Host 会造成前后端解释歧义, 直接拒绝; 解析阶段仅按需比较, 避免每个 header 分配规范化名字
        if(AsciiEqualsIgnoreCase(name, "content-length"))
        {
            if(seenContentLength)
                return _Fail(Status::Http_BadMessage);
            seenContentLength = true;
        }
        else if(AsciiEqualsIgnoreCase(name, "transfer-encoding"))
        {
            if(seenTransferEncoding)
                return _Fail(Status::Http_BadMessage);
            seenTransferEncoding = true;
        }
        else if((_mode == HttpStackMode::Server) && AsciiEqualsIgnoreCase(name, "host"))
        {
            if(seenHost)
                return _Fail(Status::Http_BadMessage);
            seenHost = true;
        }

        _current->AddHeaderView(name, value);
        if(lineEnd == std::string_view::npos)
            break;
        headers.remove_prefix(lineEnd + 2);
    }

    _Consume(headerEnd + 4 - _readPos);
    _headerSearchPos = _readPos;
    _startLineSearchPos = _readPos;

    // Host 存在时各版本都做语法校验; absolute-form 必须提供一致的 Host
    if(_mode == HttpStackMode::Server)
    {
        const auto *host = _current->GetHeader("host");
        if(!absoluteAuthority.empty() && !host)
            return _Fail(Status::Http_BadMessage);
        if(host)
        {
            if(host->empty() || (host->find_first_of(" \t/\\@,#?") != LibString::npos))
                return _Fail(Status::Http_BadMessage);

            HttpUrl parsedHost;
            const LibString scheme = absoluteScheme.empty() ? LibString("http") : absoluteScheme;
            if(HttpUrl::Parse(scheme + "://" + *host + "/", parsedHost, false) != Status::Success)
                return _Fail(Status::Http_BadMessage);
            if(!absoluteAuthority.empty() && (parsedHost.MakeHostHeader().tolower() != absoluteAuthority.tolower()))
                return _Fail(Status::Http_BadMessage);
        }
        else if(_current->GetVersion() == "HTTP/1.1")
        {
            return _Fail(Status::Http_BadMessage);
        }
    }

    UInt64 contentLength = 0;
    bool hasContentLength = false;
    if(auto length = _current->GetHeader("content-length"))
    {
        const std::string_view text(length->data(), length->size());
        if(!ParseHttpUInt64(text, contentLength))
            return _Fail(Status::Http_BadMessage);
        hasContentLength = true;
    }

    bool chunked = false;
    if(auto transfer = _current->GetHeader("transfer-encoding"))
    {
        if(_current->GetVersion() == "HTTP/1.0")
            return _Fail(Status::Http_UnsupportedBody);
        // 当前实现只支持唯一且最终的 chunked coding, 拒绝子串/多 coding 造成的分帧歧义
        chunked = transfer->tolower() == "chunked";
        if(!chunked)
            return _Fail(Status::Http_UnsupportedBody);
    }
    if(chunked && hasContentLength)
        return _Fail(Status::Http_BadMessage);
    if(chunked)
        _current->SetChunked(true);

    bool responseWithoutBody = false;
    if(_mode == HttpStackMode::Client)
    {
        auto *response = static_cast<HttpResponse *>(_current);
        const Int32 status = response->GetStatusCode();
        responseWithoutBody = _headResponse || ((status >= 100) && (status < 200)) || (status == HttpStatusCode::NoContent) || (status == HttpStatusCode::NotModified);
    }

    if(!responseWithoutBody && hasContentLength && (contentLength > _maxBodyBytes))
        return _Fail(Status::Http_BodyTooLarge);

    if(!responseWithoutBody && hasContentLength && (contentLength > 0))
    {
        // 入站预算只覆盖实收字节, 初始预留也不得超过已进入 parser 的数据;
        // 后续由 AppendBody 随实收 body 增长, 避免仅凭 Content-Length 声明就预留完整大 body
        const UInt64 receivedBodyBytes = std::min(contentLength, _Remaining());
        if(receivedBodyBytes > 0)
            _current->ReserveBody(receivedBodyBytes);
    }

    if(auto expect = _current->GetHeader("expect"))
    {
        if((_mode == HttpStackMode::Server) && (_current->GetVersion() == "HTTP/1.1") && (expect->tolower() == "100-continue") && (chunked || (hasContentLength && contentLength != 0)))
            _expect100Continue = true;
    }

    if(responseWithoutBody || ((_mode == HttpStackMode::Server) && !chunked && !hasContentLength))
    {
        return _Complete(message);
    }

    _bodyRemaining = contentLength;
    _chunkRemaining = 0;
    _trailerBytes = 0;
    if(chunked)
        _stage = ChunkSize;
    else if(hasContentLength)
    {
        if(contentLength == 0)
        {
            return _Complete(message);
        }
        _stage = FixedBody;
    }
    else
    {
        static_cast<HttpResponse *>(_current)->SetEofDelimited(true);
        _stage = EofBody;
    }
    return Status::Success;
}

Int32 HttpParser::_ParseFixedBody(HttpMessage *&message)
{
    const UInt64 remaining = _Remaining();
    if(remaining != 0)
    {
        const UInt64 take = std::min<UInt64>(_bodyRemaining, remaining);
        _current->AppendBody(_ReadBegin(), take);
        _Consume(take);
        _bodyRemaining -= take;
    }
    if(_bodyRemaining == 0)
        return _Complete(message);
    return Status::Success;
}

Int32 HttpParser::_ParseChunkSize()
{
    const auto lineEnd = _buffer.find("\r\n", _readPos);
    if(lineEnd == LibString::npos)
    {
        if((_Remaining() > HttpDefaultLimit::MAX_CHUNKED_LINE_BYTES))
            return _Fail(Status::Http_BadMessage);
        return Status::Success;
    }
    if((lineEnd - _readPos) > HttpDefaultLimit::MAX_CHUNKED_LINE_BYTES)
        return _Fail(Status::Http_BadMessage);
    std::string_view line(_ReadBegin(), lineEnd - _readPos);
    const auto extension = line.find(';');
    if(extension != std::string_view::npos)
        line = line.substr(0, extension);
    UInt64 chunkSize = 0;
    if(!ParseHttpUInt64(line, chunkSize, 16))
        return _Fail(Status::Http_BadMessage);
    // 用减法比较避免 body.size() + chunkSize 溢出导致上限失效
    const UInt64 bodySize = static_cast<UInt64>(_current->GetBody().size());
    if((chunkSize > _maxBodyBytes) || (bodySize > (_maxBodyBytes - chunkSize)))
        return _Fail(Status::Http_BodyTooLarge);
    _Consume(lineEnd + 2 - _readPos);
    _chunkRemaining = chunkSize;
    _stage = chunkSize == 0 ? ChunkTrailer : ChunkData;
    return Status::Success;
}

Int32 HttpParser::_ParseChunkData()
{
    const UInt64 remaining = _Remaining();
    if(remaining != 0)
    {
        const UInt64 take = std::min<UInt64>(_chunkRemaining, remaining);
        _current->AppendBody(_ReadBegin(), take);
        _Consume(take);
        _chunkRemaining -= take;
    }
    if(_chunkRemaining == 0)
        _stage = ChunkDataEnd;
    return Status::Success;
}

Int32 HttpParser::_ParseChunkDataEnd()
{
    if(_Remaining() < 2)
        return Status::Success;
    if((_ReadBegin()[0] != '\r') || (_ReadBegin()[1] != '\n'))
        return _Fail(Status::Http_BadMessage);
    _Consume(2);
    _stage = ChunkSize;
    return Status::Success;
}

Int32 HttpParser::_ParseChunkTrailer(HttpMessage *&message)
{
    for(;;)
    {
        const auto lineEnd = _buffer.find("\r\n", _readPos);
        if(lineEnd == LibString::npos)
        {
            if((_trailerBytes + _Remaining()) > _maxHeaderBytes)
                return _Fail(Status::Http_HeaderTooLarge);
            return Status::Success;
        }
        _trailerBytes += (lineEnd + 2 - _readPos);
        if(_trailerBytes > _maxHeaderBytes)
            return _Fail(Status::Http_HeaderTooLarge);
        if(lineEnd == _readPos)
        {
            _Consume(2);
            return _Complete(message);
        }
        const std::string_view line(_ReadBegin(), lineEnd - _readPos);
        if(line.find(':') == std::string_view::npos)
            return _Fail(Status::Http_BadMessage);
        _Consume(lineEnd + 2 - _readPos);
    }
}

Int32 HttpParser::_Complete(HttpMessage *&message)
{
    message = _current;
    _current = NULL;
    _stage = Start;
    _bodyRemaining = 0;
    _chunkRemaining = 0;
    _trailerBytes = 0;
    _expect100Continue = false;
    _lastCompletedWireBytes = _messageWireBytes;
    _messageWireBytes = 0;
    _headerSearchPos = _readPos;
    _startLineSearchPos = _readPos;
    return Status::Success;
}

Int32 HttpParser::_Fail(Int32 errCode)
{
    _stage = Error;
    _errCode = errCode;
    return errCode;
}

void HttpParser::_ResetMessage()
{
    if(_current)
        _current->Release();
    _current = NULL;
    _buffer.clear();
    _readPos = 0;
    _stage = Start;
    _messageWireBytes = 0;
    _lastCompletedWireBytes = 0;
    _headerSearchPos = 0;
    _startLineSearchPos = 0;
}

KERNEL_END
