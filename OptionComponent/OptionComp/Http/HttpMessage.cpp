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
#include <OptionComp/Http/HttpUriEncode.h>
#include <nlohmann/json.hpp>
#include <kernel/comp/LibStream.h>
#include <kernel/common/macro.h>
#include <cstdlib>
#include <cstring>

#include "kernel/comp/Log/log.h"

KERNEL_BEGIN
    HttpMessage::HttpMessage()
    :_version("HTTP/1.1")
    ,_chunked(false)
{
}

HttpMessage::~HttpMessage() = default;

HttpMessage::HttpMessage(HttpMessage &&other) noexcept
{
    *this = std::move(other);
}

HttpMessage &HttpMessage::operator=(HttpMessage &&other) noexcept
{
    if(this == &other)
        return *this;

    _version = std::move(other._version);
    _headers = std::move(other._headers);
    _additionalHeaders = std::move(other._additionalHeaders);
    _body = std::move(other._body);
    _chunked = other._chunked;
    _keepAliveState = other._keepAliveState;
    _parsedParams = std::move(other._parsedParams);
    _paramsParsed = other._paramsParsed;

    other._chunked = false;
    other._keepAliveState = KeepAliveState::Unknown;
    other._paramsParsed = false;
    other._parsedParams.clear();
    return *this;
}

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

bool HttpMessage::LooksLikeJsonBody(const LibString &body)
{
    for(UInt64 idx = 0; idx < body.size(); ++idx)
    {
        const char ch = body[idx];
        if((ch == ' ') || (ch == '\t') || (ch == '\r') || (ch == '\n'))
            continue;
        return (ch == '{') || (ch == '[');
    }
    return false;
}

bool HttpMessage::ParseJsonParams(const LibString &body, std::map<LibString, LibString> &out)
{
    if(body.empty())
        return false;

    // 限制嵌套深度(恶意 [[[[... 深层 JSON 会拖垮 nlohmann 递归解析/栈溢出)
    static constexpr Int32 kMaxJsonDepth = 64;
    Int32 depth = 0;
    bool inString = false;
    bool escaped = false;
    for(UInt64 idx = 0; idx < body.size(); ++idx)
    {
        const char ch = body[idx];
        if(inString)
        {
            if(escaped)
                escaped = false;
            else if(ch == '\\')
                escaped = true;
            else if(ch == '"')
                inString = false;
            continue;
        }
        if(ch == '"')
        {
            inString = true;
            continue;
        }
        if((ch == '{') || (ch == '['))
        {
            if(++depth > kMaxJsonDepth)
                return false;
        }
        else if((ch == '}') || (ch == ']'))
        {
            if(depth > 0)
                --depth;
        }
    }

    const auto doc = nlohmann::json::parse(body.c_str(), body.c_str() + body.size(), nullptr, false);
    if(doc.is_discarded() || ((!doc.is_object()) && (!doc.is_array())))
        return false;

    auto putValue = [&out](const LibString &key, const nlohmann::json &value)
    {
        if(value.is_string())
            out[key] = LibString(value.get<std::string>());
        else
            out[key] = LibString(value.dump());
    };

    if(doc.is_object())
    {
        for(auto iter = doc.begin(); iter != doc.end(); ++iter)
            putValue(LibString(iter.key()), iter.value());
    }
    else
    {
        UInt64 index = 0;
        for(const auto &element : doc)
        {
            putValue(LibString().AppendFormat("%llu", static_cast<UInt64>(index)), element);
            ++index;
        }
    }
    return true;
}

void HttpMessage::_InvalidateParams()
{
    _parsedParams.clear();
    _paramsParsed = false;
}

void HttpMessage::ParseUrlEncodedParams(const LibString &encoded, std::map<LibString, LibString> &out, bool overrideExisting)
{
    UInt64 pos = 0;
    while(pos < encoded.size())
    {
        const auto ampPos = encoded.find('&', pos);
        const LibString pair = (ampPos == LibString::npos)
            ? encoded.substr(pos) : encoded.substr(pos, ampPos - pos);
        pos = (ampPos == LibString::npos) ? encoded.size() : (ampPos + 1);
        if(pair.empty())
            continue;

        const auto eqPos = pair.find('=');
        const LibString rawKey = (eqPos == LibString::npos) ? pair : LibString(pair.substr(0, eqPos));
        const LibString rawVal = (eqPos == LibString::npos) ? LibString() : LibString(pair.substr(eqPos + 1));
        const LibString key = HttpUriEncode::Decode(rawKey, true);
        const LibString value = HttpUriEncode::Decode(rawVal, true);

        if(overrideExisting)
            out[key] = value;
        else
            out.emplace(key, value);
    }
}

void HttpMessage::_EnsureParamsParsed() const
{
    if(_paramsParsed)
        return;

    _paramsParsed = true;
    _parsedParams.clear();
    _CollectParams(_parsedParams);
}

const LibString *HttpMessage::GetParam(const LibString &key) const
{
    _EnsureParamsParsed();
    auto iter = _parsedParams.find(key);
    return iter == _parsedParams.end() ? NULL : &iter->second;
}

bool HttpMessage::HasParam(const LibString &key) const
{
    _EnsureParamsParsed();
    return _parsedParams.find(key) != _parsedParams.end();
}

const std::map<LibString, LibString> &HttpMessage::GetParams() const
{
    _EnsureParamsParsed();
    return _parsedParams;
}

void HttpMessage::SetVersion(const LibString &version) { _version = version; _keepAliveState = KeepAliveState::Unknown; }
const LibString &HttpMessage::GetVersion() const { return _version; }

void HttpMessage::SetHeader(const LibString &name, const LibString &value)
{
    LibString normalizedName = _NormalizeHeaderName(name);
    LibString normalizedValue = _StripCrlf(value);
    _additionalHeaders.erase(normalizedName);
    _headers[std::move(normalizedName)] = std::move(normalizedValue);
    _OnMessageChanged();
}

void HttpMessage::AddHeader(const LibString &name, const LibString &value)
{
    LibString normalizedName = _NormalizeHeaderName(name);
    LibString normalizedValue = _StripCrlf(value);
    auto iter = _headers.find(normalizedName);
    if(iter == _headers.end())
        _headers.emplace(std::move(normalizedName), std::move(normalizedValue));
    else
        _additionalHeaders[normalizedName].push_back(std::move(normalizedValue));
    _OnMessageChanged();
}

void HttpMessage::AddHeaderView(std::string_view name, std::string_view value)
{
    LibString normalizedName = _NormalizeHeaderNameView(name);
    LibString normalizedValue;
    if(!value.empty())
    {
        normalizedValue.assign(value.data(), static_cast<UInt64>(value.size()));
        bool hasCrlf = false;
        for(UInt64 idx = 0; idx < normalizedValue.size(); ++idx)
        {
            if((normalizedValue[idx] == '\r') || (normalizedValue[idx] == '\n'))
            {
                hasCrlf = true;
                break;
            }
        }
        if(hasCrlf)
        {
            UInt64 writePos = 0;
            for(UInt64 idx = 0; idx < normalizedValue.size(); ++idx)
            {
                const Byte8 ch = normalizedValue[idx];
                if((ch == '\r') || (ch == '\n'))
                    continue;
                normalizedValue[writePos++] = ch;
            }
            normalizedValue.resize(writePos);
        }
    }
    auto iter = _headers.find(normalizedName);
    if(iter == _headers.end())
        _headers.emplace(std::move(normalizedName), std::move(normalizedValue));
    else
        _additionalHeaders[std::move(normalizedName)].push_back(std::move(normalizedValue));
    _OnMessageChanged();
}

const LibString *HttpMessage::GetHeader(const LibString &name) const
{
    const LibString normalizedName = _NormalizeHeaderName(name);
    auto iter = _headers.find(normalizedName);
    return iter == _headers.end() ? NULL : &iter->second;
}

const LibString *HttpMessage::GetHeader(const char *name) const
{
    if(!name)
        return NULL;
    const UInt64 len = static_cast<UInt64>(::strlen(name));
    bool needNormalize = false;
    for(UInt64 idx = 0; idx < len; ++idx)
    {
        const unsigned char ch = static_cast<unsigned char>(name[idx]);
        if((ch >= 'A' && ch <= 'Z') || (ch == '\r') || (ch == '\n'))
        {
            needNormalize = true;
            break;
        }
    }
    LibString key;
    if(needNormalize)
        key = _NormalizeHeaderNameView(std::string_view(name, static_cast<size_t>(len)));
    else if(len)
        key.assign(name, static_cast<size_t>(len));
    auto iter = _headers.find(key);
    return iter == _headers.end() ? NULL : &iter->second;
}

const std::vector<LibString> *HttpMessage::GetAdditionalHeaderValues(const LibString &name) const
{
    if(_additionalHeaders.empty())
        return NULL;
    const LibString normalizedName = _NormalizeHeaderName(name);
    auto iter = _additionalHeaders.find(normalizedName);
    return iter == _additionalHeaders.end() ? NULL : &iter->second;
}

const std::vector<LibString> *HttpMessage::GetAdditionalHeaderValues(const char *name) const
{
    if(_additionalHeaders.empty() || !name)
        return NULL;
    const UInt64 len = static_cast<UInt64>(::strlen(name));
    bool needNormalize = false;
    for(UInt64 idx = 0; idx < len; ++idx)
    {
        const unsigned char ch = static_cast<unsigned char>(name[idx]);
        if((ch >= 'A' && ch <= 'Z') || (ch == '\r') || (ch == '\n'))
        {
            needNormalize = true;
            break;
        }
    }
    LibString key;
    if(needNormalize)
        key = _NormalizeHeaderNameView(std::string_view(name, static_cast<size_t>(len)));
    else if(len)
        key.assign(name, static_cast<size_t>(len));
    auto iter = _additionalHeaders.find(key);
    return iter == _additionalHeaders.end() ? NULL : &iter->second;
}

void HttpMessage::GetAllHeaderPairs(std::vector<std::pair<LibString, LibString>> &out) const
{
    out.clear();
    out.reserve(_headers.size() + _additionalHeaders.size());
    for(const auto &iter : _headers)
    {
        out.emplace_back(iter.first, iter.second);
        if(!_additionalHeaders.empty())
        {
            auto additional = _additionalHeaders.find(iter.first);
            if(additional != _additionalHeaders.end())
            {
                for(const auto &value : additional->second)
                    out.emplace_back(iter.first, value);
            }
        }
    }
}

std::vector<LibString> HttpMessage::GetHeaderAll(const LibString &name) const
{
    std::vector<LibString> values;
    const LibString normalizedName = _NormalizeHeaderName(name);
    auto iter = _headers.find(normalizedName);
    if(iter == _headers.end())
        return values;

    values.push_back(iter->second);
    auto additional = _additionalHeaders.find(normalizedName);
    if(additional != _additionalHeaders.end())
        values.insert(values.end(), additional->second.begin(), additional->second.end());
    return values;
}

bool HttpMessage::RemoveHeader(const LibString &name)
{
    const LibString normalizedName = _NormalizeHeaderName(_StripCrlf(name));
    const bool removedPrimary = _headers.erase(normalizedName) != 0;
    const bool removedAdditional = _additionalHeaders.erase(normalizedName) != 0;
    const bool removed = removedPrimary || removedAdditional;
    if(removed)
        _OnMessageChanged();
    return removed;
}

const std::map<LibString, LibString> &HttpMessage::GetHeaders() const { return _headers; }

void HttpMessage::SetBody(const LibString &body)
{
    _body = body;
    _OnMessageChanged();
}

void HttpMessage::SetBody(LibString &&body)
{
    _body = std::move(body);
    _OnMessageChanged();
}

void HttpMessage::SetBody(const Byte8 *data, UInt64 len)
{
    _body.clear();
    if(data && len)
        _body.AppendData(data, static_cast<Int64>(len));
    _OnMessageChanged();
}

void HttpMessage::AppendBody(const Byte8 *data, UInt64 len)
{
    if(data && len)
        _body.AppendData(data, static_cast<Int64>(len));
    _OnMessageChanged();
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
    if(_keepAliveState != KeepAliveState::Unknown)
        return _keepAliveState == KeepAliveState::Yes;

    bool hasKeepAliveToken = false;
    const auto processValues = [&hasKeepAliveToken](const LibString &rawValue) -> bool
    {
        const LibString value = rawValue.tolower();
        UInt64 pos = 0;
        while(pos <= value.size())
        {
            const auto comma = value.find(',', pos);
            LibString token = (comma == LibString::npos) ? value.substr(pos) : value.substr(pos, comma - pos);
            token.strip();
            if(token == "close")
                return false;
            if(token == "keep-alive")
                hasKeepAliveToken = true;
            if(comma == LibString::npos)
                break;
            pos = comma + 1;
        }
        return true;
    };
    if(auto *primary = GetHeader("connection"))
    {
        if(!processValues(*primary))
            return false;
    }
    if(auto *additional = GetAdditionalHeaderValues("connection"))
    {
        for(const auto &rawValue : *additional)
        {
            if(!processValues(rawValue))
                return false;
        }
    }

    _keepAliveState = (hasKeepAliveToken || (_version == "HTTP/1.1")) ? KeepAliveState::Yes : KeepAliveState::No;
    return _keepAliveState == KeepAliveState::Yes;
}

LibString HttpMessage::_BuildHead(const LibString &startLine, bool bodyAllowed, bool emitContentLength, bool includeBody
    , const LibString *bodyOverride, const LibString *contentTypeOverride) const
{
    const LibString &body = bodyOverride ? *bodyOverride : _body;
    UInt64 estimatedSize = startLine.size() + 2 + 32 + (contentTypeOverride ? contentTypeOverride->size() + 16 : 0);
    for(const auto &iter : _headers)
    {
        estimatedSize += iter.first.size() + iter.second.size() + 4;
        if(!_additionalHeaders.empty())
        {
            auto additional = _additionalHeaders.find(iter.first);
            if(additional != _additionalHeaders.end())
            {
                for(const auto &value : additional->second)
                    estimatedSize += iter.first.size() + value.size() + 4;
            }
        }
    }
    if(includeBody && bodyAllowed)
        estimatedSize += body.size() + 32;
    LibString out(startLine);
    out.reserve(static_cast<size_t>(estimatedSize));
    out.AppendData("\r\n");

    // 分帧归一化: Content-Length 与 Transfer-Encoding 只能二选一(RFC 7230 3.3.3),
    // TE 只允许 chunked; 两者同时出现是请求/响应走私向量, 这里强制纠正为 chunked
    bool bodyAllowedChunked = _chunked && (_version == "HTTP/1.1");
    bool hasContentLength = false;
    for(const auto &iter : _headers)
    {
        if(iter.first == "content-length")
        {
            hasContentLength = true;
            continue;
        }
        if(contentTypeOverride && (iter.first == "content-type"))
            continue;

        if(iter.first == "transfer-encoding")
        {
            const LibString value = iter.second.tolower();
            if((value == "chunked") && (_version == "HTTP/1.1"))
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
        if(!_additionalHeaders.empty())
        {
            auto additional = _additionalHeaders.find(iter.first);
            if(additional != _additionalHeaders.end())
            {
                for(const auto &value : additional->second)
                    out.AppendData(iter.first).AppendData(": ").AppendData(value).AppendData("\r\n");
            }
        }
    }

    if(contentTypeOverride && !contentTypeOverride->empty())
        out.AppendData("content-type: ").AppendData(*contentTypeOverride).AppendData("\r\n");

    if(bodyAllowedChunked)
    {
        // HEAD 保留 chunked 元数据但不发送 body; 204/304 不输出分帧头
        if(bodyAllowed || emitContentLength)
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
                if(handlerLength != static_cast<UInt64>(body.size()))
                {
                    CLOG_WARN("response content-length mismatch handler:%llu body:%llu, use body size"
                        , static_cast<UInt64>(handlerLength), static_cast<UInt64>(body.size()));
                }
                break;
            }
        }

        out.AppendFormat("Content-Length: %llu\r\n", static_cast<UInt64>(body.size()));
    }
    out.AppendData("\r\n");

    if(!bodyAllowed || !includeBody)
        return out;

    if(bodyAllowedChunked)
    {
        if(!body.empty())
        {
            out.AppendFormat("%llx\r\n", static_cast<UInt64>(body.size()));
            out.AppendData(body).AppendData("\r\n");
        }
        out.AppendData("0\r\n\r\n");
    }
    else if(!body.empty())
    {
        out.AppendData(body);
    }
    return out;
}

LibString HttpMessage::_NormalizeHeaderName(const LibString &name)
{
    return _NormalizeHeaderNameView(std::string_view(name.data(), name.size()));
}

LibString HttpMessage::_NormalizeHeaderNameView(std::string_view name)
{
    if(name.empty())
        return LibString();
    LibString out;
    out.assign(name.data(), static_cast<UInt64>(name.size()));
    UInt64 writePos = 0;
    for(UInt64 idx = 0; idx < name.size(); ++idx)
    {
        char ch = name[idx];
        if((ch == '\r') || (ch == '\n'))
            continue;
        if((ch >= 'A') && (ch <= 'Z'))
            ch = static_cast<char>(ch + 0x20);
        out[writePos++] = ch;
    }
    if(writePos != name.size())
        out.resize(writePos);
    return out;
}

// header 名/值/状态短语里出现 CR/LF 会造成报文拆分注入, 统一剥离
LibString HttpMessage::_StripCrlf(const LibString &value)
{
    if((value.find('\r') == LibString::npos) && (value.find('\n') == LibString::npos))
        return value;

    LibString out;
    out.reserve(value.size());
    UInt64 literalBegin = 0;
    for(UInt64 idx = 0; idx < value.size(); ++idx)
    {
        const Byte8 ch = value[idx];
        if((ch == '\r') || (ch == '\n'))
        {
            if(idx > literalBegin)
                out.AppendData(value.data() + literalBegin, static_cast<Int64>(idx - literalBegin));
            literalBegin = idx + 1;
        }
    }
    if(literalBegin < value.size())
        out.AppendData(value.data() + literalBegin, static_cast<Int64>(value.size() - literalBegin));
    return out;
}

KERNEL_END
