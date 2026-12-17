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
 * Description: HTTP请求对象实现
*/

#include <pch.h>
#include <OptionComp/Http/HttpRequest.h>
#include <OptionComp/Http/Impl/HttpInboundBudget.h>
#include <cctype>
#include <cstring>

KERNEL_BEGIN

namespace
{
    static LibString EncodeHttpFormComponent(const LibString &value)
    {
        static const char hex[] = "0123456789ABCDEF";
        LibString out;
        out.reserve(value.size());

        // 连续 unreserved 字符整段追加, 避免每字节两次 vsnprintf; 只处理 ASCII, 不依赖 locale
        UInt64 literalBegin = 0;
        for(UInt64 idx = 0; idx < value.size(); ++idx)
        {
            const U8 ch = static_cast<U8>(value[idx]);
            const bool unreserved = ((ch >= 'A') && (ch <= 'Z')) || ((ch >= 'a') && (ch <= 'z'))
                || ((ch >= '0') && (ch <= '9')) || (ch == '-') || (ch == '_') || (ch == '.') || (ch == '~');
            if(unreserved)
                continue;

            if(idx > literalBegin)
                out.AppendData(value.data() + literalBegin, idx - literalBegin);
            if(ch == ' ')
            {
                out.AppendData("+");
            }
            else
            {
                const char encoded[3] = { '%', hex[ch >> 4], hex[ch & 0x0f] };
                out.AppendData(encoded, 3);
            }
            literalBegin = idx + 1;
        }
        if(literalBegin < value.size())
            out.AppendData(value.data() + literalBegin, value.size() - literalBegin);
        return out;
    }

    static bool ContainsRequestControl(const LibString &value)
    {
        for(UInt64 idx = 0; idx < value.size(); ++idx)
        {
            const unsigned char ch = static_cast<unsigned char>(value[idx]);
            if((ch <= 0x20) || (ch == 0x7f))
                return true;
        }
        return false;
    }

    // Content-Type 的媒体类型按 ASCII 不区分大小写比较, 忽略首尾 OWS 与分号后的参数
    static bool MatchMediaType(const LibString &contentType, const char *expected)
    {
        UInt64 begin = 0;
        UInt64 end = contentType.find(';');
        if(end == LibString::npos)
            end = contentType.size();
        while((begin < end) && ((contentType[begin] == ' ') || (contentType[begin] == '\t')))
            ++begin;
        while((end > begin) && ((contentType[end - 1] == ' ') || (contentType[end - 1] == '\t')))
            --end;

        const UInt64 expectedLen = ::strlen(expected);
        if((end - begin) != expectedLen)
            return false;
        for(UInt64 idx = 0; idx < expectedLen; ++idx)
        {
            unsigned char ch = static_cast<unsigned char>(contentType[begin + idx]);
            if((ch >= 'A') && (ch <= 'Z'))
                ch = static_cast<unsigned char>(ch + ('a' - 'A'));
            if(ch != static_cast<unsigned char>(expected[idx]))
                return false;
        }
        return true;
    }

    static LibString EncodeMultipartQuoted(const LibString &value, bool escapeQuotedPair = true)
    {
        LibString out;
        for(UInt64 idx = 0; idx < value.size(); ++idx)
        {
            const unsigned char ch = static_cast<unsigned char>(value[idx]);
            if((ch < 0x20) || (ch == 0x7f))
                continue;
            if(escapeQuotedPair && ((ch == '\\') || (ch == '"')))
                out.AppendData("\\");
            out.AppendData(&value[idx], 1);
        }
        return out;
    }
}

HttpRequest::HttpRequest(Int32 method, const LibString &path)
    :_method(method)
    ,_path(path)
{
}

HttpRequest::~HttpRequest()
{
    if(_inboundBudget)
    {
        _inboundBudget->ReleaseBytes(_inboundBudgetBytes);
        _inboundBudget->Release();
        _inboundBudget = NULL;
        _inboundBudgetBytes = 0;
    }
}

void HttpRequest::SetInboundBudget(HttpInboundSessionBudget *budget, UInt64 bytes)
{
    if(budget == _inboundBudget)
    {
        if(bytes > _inboundBudgetBytes)
        {
            const UInt64 additional = bytes - _inboundBudgetBytes;
            if(_inboundBudget && !_inboundBudget->TryReserve(additional))
                return;
        }
        else if(_inboundBudget)
        {
            _inboundBudget->ReleaseBytes(_inboundBudgetBytes - bytes);
        }
        _inboundBudgetBytes = bytes;
        return;
    }

    if(budget)
        budget->Retain();
    if(_inboundBudget)
    {
        _inboundBudget->ReleaseBytes(_inboundBudgetBytes);
        _inboundBudget->Release();
    }
    _inboundBudget = budget;
    _inboundBudgetBytes = bytes;
}

bool HttpRequest::AddInboundBudgetBytes(UInt64 bytes)
{
    if((bytes == 0) || !_inboundBudget)
        return true;
    if(!_inboundBudget->TryReserve(bytes))
        return false;
    _inboundBudgetBytes += bytes;
    return true;
}

void HttpRequest::Release()
{
    HttpRequest::DeleteThreadLocal_HttpRequest(this);
}

void HttpRequest::SetMethod(Int32 method) { _method = method; _InvalidateTarget(); }
Int32 HttpRequest::GetMethod() const { return _method; }
const Byte8 *HttpRequest::GetRawMethod() const { return HttpMethodType::ToString(_method); }
void HttpRequest::SetPath(const LibString &path) { _path = path; _InvalidateParams(); _InvalidateTarget(); }
const LibString &HttpRequest::GetPath() const { return _path; }
void HttpRequest::SetQuery(const LibString &query) { _query = query; _InvalidateParams(); _InvalidateTarget(); }
const LibString &HttpRequest::GetQuery() const { return _query; }

void HttpRequest::AddParam(const LibString &name, const LibString &value)
{
    _params.push_back(std::make_pair(name, value));
    _InvalidateParams();
    _InvalidateTarget();
}

namespace
{
    LibString TrimMultipartOws(const LibString &value)
    {
        UInt64 begin = 0;
        UInt64 end = value.size();
        while((begin < end) && ((value[begin] == ' ') || (value[begin] == '\t')))
            ++begin;
        while((end > begin) && ((value[end - 1] == ' ') || (value[end - 1] == '\t')))
            --end;
        return value.substr(begin, end - begin);
    }

    LibString ReadMultipartToken(const LibString &value);

    // 解析 Content-Type/Content-Disposition 参数(boundary/name/filename 等): 按 ';' 分段(引号内不切), key 完全匹配
    bool ReadMultipartParam(const LibString &value, const char *paramName, LibString &out)
    {
        const LibString lowerName = LibString(paramName).tolower();
        const UInt64 size = value.size();
        UInt64 pos = 0;
        while(pos < size)
        {
            bool inQuotes = false;
            UInt64 segmentEnd = pos;
            for(; segmentEnd < size; ++segmentEnd)
            {
                const char ch = value[segmentEnd];
                if(inQuotes && (ch == '\\') && (segmentEnd + 1 < size))
                {
                    ++segmentEnd;
                    continue;
                }
                if(ch == '"')
                {
                    inQuotes = !inQuotes;
                }
                else if((ch == ';') && !inQuotes)
                {
                    break;
                }
            }

            const LibString segment = value.substr(pos, segmentEnd - pos);
            pos = (segmentEnd < size) ? (segmentEnd + 1) : size;

            const auto equalPos = segment.find('=');
            if(equalPos == LibString::npos)
                continue;

            const LibString key = TrimMultipartOws(segment.substr(0, equalPos)).tolower();
            if(key != lowerName)
                continue;

            out = ReadMultipartToken(segment.substr(equalPos + 1));
            return true;
        }
        return false;
    }

    // 读取 "xxx" 或 xxx(直到 ; 或行尾)
    LibString ReadMultipartToken(const LibString &value)
    {
        const LibString trimmed = TrimMultipartOws(value);
        if(trimmed.empty())
            return trimmed;

        if(trimmed[0] == '"')
        {
            LibString out;
            bool escaped = false;
            for(UInt64 idx = 1; idx < trimmed.size(); ++idx)
            {
                const char ch = trimmed[idx];
                if(escaped)
                {
                    out.AppendData(&ch, 1);
                    escaped = false;
                    continue;
                }
                if(ch == '\\')
                {
                    escaped = true;
                    continue;
                }
                if(ch == '"')
                    break;
                out.AppendData(&ch, 1);
            }
            return out;
        }

        const auto semiPos = trimmed.find(';');
        return (semiPos == LibString::npos) ? trimmed : TrimMultipartOws(trimmed.substr(0, semiPos));
    }
}

bool HttpRequest::ParseMultipart(std::vector<FormPart> &parts) const
{
    parts.clear();

    auto *contentType = GetHeader("content-type");
    if(!contentType)
        return false;

    const LibString lowerContentType = contentType->tolower();
    if(lowerContentType.find("multipart/form-data") == LibString::npos)
        return false;

    const auto boundaryPos = lowerContentType.find("boundary=");
    if(boundaryPos == LibString::npos)
        return false;

    LibString boundary = contentType->substr(boundaryPos + 9);
    const auto semiPos = boundary.find(';');
    if(semiPos != LibString::npos)
        boundary = boundary.substr(0, semiPos);
    boundary = TrimMultipartOws(boundary);
    if((boundary.size() >= 2) && (boundary[0] == '"') && (boundary[boundary.size() - 1] == '"'))
        boundary = boundary.substr(1, boundary.size() - 2);
    if(boundary.empty())
        return false;

    const LibString delimiter = LibString("--") + boundary;
    const LibString nextDelimiter = LibString("\r\n") + delimiter;
    const LibString &body = _body;
    UInt64 pos = body.find(delimiter);
    if(pos == LibString::npos)
        return false;

    bool closed = false;
    std::vector<FormPart> parsedParts;
    while(true)
    {
        pos += delimiter.size();
        if(((pos + 1) < body.size()) && (body[pos] == '-') && (body[pos + 1] == '-'))
        {
            closed = true;
            break;
        }

        if(((pos + 1) < body.size()) && (body[pos] == '\r') && (body[pos + 1] == '\n'))
            pos += 2;

        const auto nextPos = body.find(nextDelimiter, pos);
        if(nextPos == LibString::npos)
            return false;

        const auto headEnd = body.find("\r\n\r\n", pos);
        if((headEnd == LibString::npos) || (headEnd > nextPos))
            return false;

        FormPart part;
        const UInt64 dataStart = headEnd + 4;
        if(dataStart <= nextPos)
            part._data = body.substr(dataStart, nextPos - dataStart);

        const LibString headBlock = body.substr(pos, headEnd - pos);
        UInt64 linePos = 0;
        while(linePos < headBlock.size())
        {
            const auto lineEnd = headBlock.find("\r\n", linePos);
            const LibString line = (lineEnd == LibString::npos) ? headBlock.substr(linePos)
                : headBlock.substr(linePos, lineEnd - linePos);
            linePos = (lineEnd == LibString::npos) ? headBlock.size() : (lineEnd + 2);

            const auto colonPos = line.find(':');
            if(colonPos == LibString::npos)
                continue;

            const LibString headerName = LibString(line.substr(0, colonPos)).tolower();
            const LibString headerValue = line.substr(colonPos + 1);
            if(headerName == "content-disposition")
            {
                ReadMultipartParam(headerValue, "name", part._name);

                LibString fileNameExt;
                if(ReadMultipartParam(headerValue, "filename*", fileNameExt))
                {
                    // RFC5987: charset'lang'percent-encoded
                    const auto firstQuote = fileNameExt.find('\'');
                    const auto secondQuote = (firstQuote == LibString::npos) ? LibString::npos
                        : fileNameExt.find('\'', firstQuote + 1);
                    part._fileName = (secondQuote == LibString::npos)
                        ? fileNameExt : HttpUriEncode::Decode(fileNameExt.substr(secondQuote + 1));
                }
                else
                {
                    ReadMultipartParam(headerValue, "filename", part._fileName);
                }
            }
            else if(headerName == "content-type")
            {
                part._contentType = TrimMultipartOws(headerValue);
            }
        }

        parsedParts.push_back(std::move(part));
        pos = nextPos + 2;
    }

    if(closed && !parsedParts.empty())
    {
        parts.swap(parsedParts);
        return true;
    }
    return false;
}

void HttpRequest::AddQueryParamRfc3986(const LibString &name, const LibString &value)
{
    if(!_query.empty())
        _query.AppendData("&");

    _query.AppendData(HttpUriEncode::Encode(name)).AppendData("=").AppendData(HttpUriEncode::Encode(value));
    _InvalidateParams();
    _InvalidateTarget();
}

void HttpRequest::ClearParams()
{
    _params.clear();
    _InvalidateParams();
    _InvalidateTarget();
}

bool HttpRequest::ExtractMultipartFields(std::map<LibString, LibString> &out) const
{
    auto *contentType = GetHeader("content-type");
    if(!contentType)
        return false;

    const LibString lowerContentType = contentType->tolower();
    if(lowerContentType.find("multipart/form-data") == LibString::npos)
        return false;

    const auto boundaryPos = lowerContentType.find("boundary=");
    if(boundaryPos == LibString::npos)
        return false;

    LibString boundary = contentType->substr(boundaryPos + 9);
    const auto semiPos = boundary.find(';');
    if(semiPos != LibString::npos)
        boundary = boundary.substr(0, semiPos);
    boundary = TrimMultipartOws(boundary);
    if((boundary.size() >= 2) && (boundary[0] == '"') && (boundary[boundary.size() - 1] == '"'))
        boundary = boundary.substr(1, boundary.size() - 2);
    if(boundary.empty())
        return false;

    const LibString delimiter = LibString("--") + boundary;
    const LibString nextDelimiter = LibString("\r\n") + delimiter;
    const LibString &body = _body;
    UInt64 pos = body.find(delimiter);
    if(pos == LibString::npos)
        return false;

    bool anyField = false;
    bool closed = false;
    std::map<LibString, LibString> fields;
    while(true)
    {
        pos += delimiter.size();
        if(((pos + 1) < body.size()) && (body[pos] == '-') && (body[pos + 1] == '-'))
        {
            closed = true;
            break;
        }

        if(((pos + 1) < body.size()) && (body[pos] == '\r') && (body[pos + 1] == '\n'))
            pos += 2;

        const auto nextPos = body.find(nextDelimiter, pos);
        if(nextPos == LibString::npos)
            return false;

        const auto headEnd = body.find("\r\n\r\n", pos);
        if((headEnd == LibString::npos) || (headEnd > nextPos))
            return false;

        // 只扫头部: 有 filename/filename* 的附件直接跳过数据, 不复制附件内容
        LibString name;
        bool isFile = false;
        UInt64 linePos = pos;
        while(linePos < headEnd)
        {
            const auto lineEnd = body.find("\r\n", linePos);
            const UInt64 lineStop = (lineEnd == LibString::npos) ? headEnd : (lineEnd < headEnd ? lineEnd : headEnd);
            const LibString line = LibString(body.substr(linePos, lineStop - linePos));
            linePos = (lineEnd == LibString::npos) ? headEnd : (lineEnd + 2);

            const auto colonPos = line.find(':');
            if(colonPos == LibString::npos)
                continue;

            const LibString headerName = LibString(line.substr(0, colonPos)).tolower();
            if(headerName != "content-disposition")
                continue;

            const LibString headerValue = line.substr(colonPos + 1);
            ReadMultipartParam(headerValue, "name", name);
            LibString fileName;
            LibString fileNameExt;
            if(ReadMultipartParam(headerValue, "filename*", fileNameExt)
                || ReadMultipartParam(headerValue, "filename", fileName))
            {
                isFile = true;
            }
        }

        if(!isFile && !name.empty())
        {
            const UInt64 dataStart = headEnd + 4;
            if(dataStart <= nextPos)
            {
                fields[name] = LibString(body.substr(dataStart, nextPos - dataStart));
                anyField = true;
            }
        }

        pos = nextPos + 2;
    }

    if(closed && anyField)
    {
        // 与 urlencoded/JSON 一致: body 中的同名字段覆盖 query 和本地 AddParam
        for(auto &field : fields)
            out[field.first] = std::move(field.second);
        return true;
    }
    return false;
}

void HttpRequest::_CollectParams(std::map<LibString, LibString> &out) const
{
    // 客户端本地 AddParam(尚未编码进 query/body 时也能取)
    for(const auto &param : _params)
        out.emplace(param.first, param.second);

    // 1) query string(所有方法); SetPath 中内嵌的 query 也参与本地参数读取
    const auto pathQueryPos = _path.find('?');
    if(pathQueryPos != LibString::npos)
        ParseUrlEncodedParams(_path.substr(pathQueryPos + 1), out, false);
    if(!_query.empty())
        ParseUrlEncodedParams(_query, out, false);

    // 2) 表单体 / multipart 字段
    if(!_body.empty())
    {
        const LibString lowerContentType = GetHeader("content-type")
            ? GetHeader("content-type")->tolower() : LibString();
        if(lowerContentType.find("application/x-www-form-urlencoded") != LibString::npos)
        {
            ParseUrlEncodedParams(_body, out, true);
        }
        else if(lowerContentType.find("multipart/form-data") != LibString::npos)
        {
            ExtractMultipartFields(out);
        }
        else if((lowerContentType.find("json") != LibString::npos)
            || (lowerContentType.empty() && LooksLikeJsonBody(_body)))
        {
            ParseJsonParams(_body, out);
        }
        else if(lowerContentType.empty() && (_body[0] != '<') && (_body.find('=') != LibString::npos))
        {
            // 未声明 Content-Type 且形如 k=v 的简单表单体
            ParseUrlEncodedParams(_body, out, true);
        }
    }
}

LibString HttpRequest::BuildRequestTarget() const
{
    return GetRequestTarget();
}

const LibString &HttpRequest::GetRequestTarget() const
{
    if(_targetCached)
        return _cachedTarget;

    _cachedTarget.clear();
    LibString target = _path.empty() ? LibString("/") : _path;
    LibString query = _query;
    const auto pathQueryPos = target.find('?');
    if(pathQueryPos != LibString::npos)
    {
        LibString mergedQuery = target.substr(pathQueryPos + 1);
        target = target.substr(0, pathQueryPos);
        if(!query.empty())
        {
            if(!mergedQuery.empty())
                mergedQuery.AppendData("&");
            mergedQuery.AppendData(query);
        }
        query = mergedQuery;
    }
    if(target.empty())
        target = "/";
    if(target[0] != '/')
        target.insert(0, 1, '/');

    const bool formMethod = (_method == HttpMethodType::Post) || (_method == HttpMethodType::Put) || (_method == HttpMethodType::Patch);
    if(!formMethod && !_params.empty())
    {
        const LibString params = BuildFormBody();
        if(!params.empty())
        {
            if(!query.empty())
                query.AppendData("&");
            query.AppendData(params);
        }
    }

    if(!query.empty())
        target.AppendData("?").AppendData(query);
    _cachedTarget = std::move(target);
    _targetCached = true;
    return _cachedTarget;
}

void HttpRequest::AddFormFile(const LibString &field, const LibString &fileName, const LibString &contentType, const LibString &data)
{
    if(_boundary.empty())
    {
        _boundary.AppendFormat("----CrystalNetBoundary%llx", static_cast<UInt64>(reinterpret_cast<UInt64>(this)));
        SetHeader("Content-Type", LibString().AppendFormat("multipart/form-data; boundary=%s", _boundary.c_str()));
    }

    FormFile file;
    file._field = field;
    file._fileName = fileName;
    file._contentType = contentType;
    file._data = data;
    _files.push_back(file);
    _InvalidateParams();
    _InvalidateTarget();
}

Int32 HttpRequest::ValidatePendingFormPayload() const
{
    const bool formMethod = (_method == HttpMethodType::Post) || (_method == HttpMethodType::Put) || (_method == HttpMethodType::Patch);
    if(!formMethod || !HasPendingFormPayload())
        return Status::Success;

    if(!_body.empty())
    {
        CLOG_ERROR("http raw body and form params/files are mutually exclusive method:%d path:%s", _method, _path.c_str());
        return Status::ParamError;
    }

    const auto *contentType = GetHeader("content-type");
    if(!contentType)
    {
        if(_files.empty())
            return Status::Success;
        CLOG_ERROR("http multipart form requires content type with boundary method:%d path:%s", _method, _path.c_str());
        return Status::ParamError;
    }

    const char *expected = _files.empty() ? "application/x-www-form-urlencoded" : "multipart/form-data";
    if(!MatchMediaType(*contentType, expected))
    {
        CLOG_ERROR("http form payload content-type mismatch method:%d path:%s expected:%s actual:%s"
            , _method, _path.c_str(), expected, contentType->c_str());
        return Status::ParamError;
    }

    if(_files.empty())
        return Status::Success;

    // body 始终使用内部 _boundary 构造; 调用方覆盖 Content-Type 时必须声明同一个值
    LibString declaredBoundary;
    if(!ReadMultipartParam(*contentType, "boundary", declaredBoundary) || (declaredBoundary != _boundary))
    {
        CLOG_ERROR("http multipart boundary mismatch method:%d path:%s expected:%s actual:%s"
            , _method, _path.c_str(), _boundary.c_str(), declaredBoundary.c_str());
        return Status::ParamError;
    }
    return Status::Success;
}

LibString HttpRequest::BuildMultipartBody() const
{
    LibString body;
    for(const auto &param : _params)
    {
        body.AppendFormat("--%s\r\n", _boundary.c_str());
        body.AppendFormat("Content-Disposition: form-data; name=\"%s\"\r\n\r\n", EncodeMultipartQuoted(param.first).c_str());
        body.AppendData(param.second).AppendData("\r\n");
    }

    for(const auto &file : _files)
    {
        body.AppendFormat("--%s\r\n", _boundary.c_str());
        body.AppendFormat("Content-Disposition: form-data; name=\"%s\"; filename=\"%s\"\r\n"
            , EncodeMultipartQuoted(file._field).c_str(), EncodeMultipartQuoted(file._fileName).c_str());
        body.AppendFormat("Content-Type: %s\r\n\r\n"
            , file._contentType.empty() ? "application/octet-stream" : EncodeMultipartQuoted(file._contentType, false).c_str());
        body.AppendData(file._data).AppendData("\r\n");
    }

    body.AppendFormat("--%s--\r\n", _boundary.c_str());
    return body;
}

LibString HttpRequest::BuildFormBody() const
{
    if(!_files.empty())
        return BuildMultipartBody();

    LibString body;
    for(const auto &param : _params)
    {
        if(!body.empty())
            body.AppendData("&");
        body.AppendData(EncodeHttpFormComponent(param.first));
        body.AppendData("=");
        body.AppendData(EncodeHttpFormComponent(param.second));
    }
    return body;
}

LibString HttpRequest::Serialize() const
{
    if(ContainsRequestControl(_path) || ContainsRequestControl(_query) || ContainsRequestControl(_version))
        return LibString();

    const bool formMethod = (_method == HttpMethodType::Post) || (_method == HttpMethodType::Put) || (_method == HttpMethodType::Patch);
    const bool generateFormBody = formMethod && _body.empty() && (!_params.empty() || !_files.empty());
    LibString generatedBody;
    const LibString *bodyOverride = NULL;
    const LibString *contentTypeOverride = NULL;
    static const LibString formContentType("application/x-www-form-urlencoded");
    if(generateFormBody)
    {
        generatedBody = BuildFormBody();
        bodyOverride = &generatedBody;
        if(!GetHeader("content-type"))
            contentTypeOverride = &formContentType;
    }

    LibString startLine;
    startLine.reserve(GetRawMethod() ? ::strlen(GetRawMethod()) + 16 + GetRequestTarget().size() + _version.size() : 64);
    startLine.AppendFormat("%s %s %s", GetRawMethod(), GetRequestTarget().c_str(), _version.c_str());
    return _BuildHead(startLine, true, true, true, bodyOverride, contentTypeOverride);
}

LibString HttpRequest::SerializeHead() const
{
    if(ContainsRequestControl(_path) || ContainsRequestControl(_query) || ContainsRequestControl(_version))
        return LibString();

    const bool formMethod = (_method == HttpMethodType::Post) || (_method == HttpMethodType::Put) || (_method == HttpMethodType::Patch);
    const bool generateFormBody = formMethod && _body.empty() && (!_params.empty() || !_files.empty());
    LibString generatedBody;
    const LibString *bodyOverride = NULL;
    const LibString *contentTypeOverride = NULL;
    static const LibString formContentType("application/x-www-form-urlencoded");
    if(generateFormBody)
    {
        generatedBody = BuildFormBody();
        bodyOverride = &generatedBody;
        if(!GetHeader("content-type"))
            contentTypeOverride = &formContentType;
    }

    LibString startLine;
    startLine.reserve(GetRawMethod() ? ::strlen(GetRawMethod()) + 16 + GetRequestTarget().size() + _version.size() : 64);
    startLine.AppendFormat("%s %s %s", GetRawMethod(), GetRequestTarget().c_str(), _version.c_str());
    return _BuildHead(startLine, true, true, false, bodyOverride, contentTypeOverride);
}

HttpGet::HttpGet(const LibString &path)
    :HttpRequest(HttpMethodType::Get, path)
{
}

void HttpGet::Release()
{
    HttpGet::DeleteThreadLocal_HttpGet(this);
}

HttpPost::HttpPost(const LibString &path)
    :HttpRequest(HttpMethodType::Post, path)
{
}

void HttpPost::Release()
{
    HttpPost::DeleteThreadLocal_HttpPost(this);
}


KERNEL_END
