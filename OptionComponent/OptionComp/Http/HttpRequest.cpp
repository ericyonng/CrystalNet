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
#include <cctype>

KERNEL_BEGIN

namespace
{
    static LibString EncodeHttpFormComponent(const LibString &value)
    {
        static const Byte8 hex[] = "0123456789ABCDEF";
        LibString out;
        for(UInt64 idx = 0; idx < value.size(); ++idx)
        {
            const U8 ch = static_cast<U8>(value[idx]);
            if(std::isalnum(ch) || (ch == '-') || (ch == '_') || (ch == '.') || (ch == '~'))
                out.AppendFormat("%c", ch);
            else if(ch == ' ')
                out.AppendData("+");
            else
                out.AppendFormat("%%%c%c", hex[ch >> 4], hex[ch & 0x0f]);
        }
        return out;
    }
}

HttpRequest::HttpRequest(Int32 method, const LibString &path)
    :_method(method)
    ,_path(path)
{
}

void HttpRequest::Release()
{
    HttpRequest::DeleteThreadLocal_HttpRequest(this);
}

void HttpRequest::SetMethod(Int32 method) { _method = method; }
Int32 HttpRequest::GetMethod() const { return _method; }
const Byte8 *HttpRequest::GetRawMethod() const { return HttpMethodType::ToString(_method); }
void HttpRequest::SetPath(const LibString &path) { _path = path; }
const LibString &HttpRequest::GetPath() const { return _path; }
void HttpRequest::SetQuery(const LibString &query) { _query = query; }
const LibString &HttpRequest::GetQuery() const { return _query; }

void HttpRequest::AddParam(const LibString &name, const LibString &value)
{
    _params.push_back(std::make_pair(name, value));
    _InvalidateParams();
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

    // 解析 Content-Disposition 的某个参数(name/filename/filename*): 按 ';' 分段(引号内不切), key 完全匹配
    bool ReadDispositionParam(const LibString &value, const char *paramName, LibString &out)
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
            const auto closePos = trimmed.find('"', 1);
            return (closePos == LibString::npos) ? trimmed.substr(1) : trimmed.substr(1, closePos - 1);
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
    const LibString &body = _body;
    UInt64 pos = body.find(delimiter);
    if(pos == LibString::npos)
        return false;

    while(true)
    {
        pos += delimiter.size();
        if(((pos + 1) < body.size()) && (body[pos] == '-') && (body[pos + 1] == '-'))
            break;

        if(((pos + 1) < body.size()) && (body[pos] == '\r') && (body[pos + 1] == '\n'))
            pos += 2;

        const LibString nextDelimiter = LibString("\r\n") + delimiter;
        const auto nextPos = body.find(nextDelimiter, pos);
        if(nextPos == LibString::npos)
            break;

        const LibString block = body.substr(pos, nextPos - pos);
        const auto headEnd = block.find("\r\n\r\n");
        if(headEnd == LibString::npos)
            return false;

        FormPart part;
        part._data = block.substr(headEnd + 4);

        const LibString headBlock = block.substr(0, headEnd);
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
                ReadDispositionParam(headerValue, "name", part._name);

                LibString fileNameExt;
                if(ReadDispositionParam(headerValue, "filename*", fileNameExt))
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
                    ReadDispositionParam(headerValue, "filename", part._fileName);
                }
            }
            else if(headerName == "content-type")
            {
                part._contentType = TrimMultipartOws(headerValue);
            }
        }

        parts.push_back(part);
        pos = nextPos + 2;
    }

    return !parts.empty();
}

void HttpRequest::AddQueryParamRfc3986(const LibString &name, const LibString &value)
{
    if(!_query.empty())
        _query.AppendData("&");

    _query.AppendData(HttpUriEncode::Encode(name)).AppendData("=").AppendData(HttpUriEncode::Encode(value));
}

void HttpRequest::ClearParams()
{
    _params.clear();
    _InvalidateParams();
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
    const LibString &body = _body;
    UInt64 pos = body.find(delimiter);
    if(pos == LibString::npos)
        return false;

    bool anyField = false;
    while(true)
    {
        pos += delimiter.size();
        if(((pos + 1) < body.size()) && (body[pos] == '-') && (body[pos + 1] == '-'))
            break;

        if(((pos + 1) < body.size()) && (body[pos] == '\r') && (body[pos + 1] == '\n'))
            pos += 2;

        const LibString nextDelimiter = LibString("\r\n") + delimiter;
        const auto nextPos = body.find(nextDelimiter, pos);
        if(nextPos == LibString::npos)
            break;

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
            ReadDispositionParam(headerValue, "name", name);
            LibString fileName;
            LibString fileNameExt;
            if(ReadDispositionParam(headerValue, "filename*", fileNameExt)
                || ReadDispositionParam(headerValue, "filename", fileName))
            {
                isFile = true;
            }
        }

        if(!isFile && !name.empty())
        {
            const UInt64 dataStart = headEnd + 4;
            if(dataStart <= nextPos)
            {
                out[name] = LibString(body.substr(dataStart, nextPos - dataStart));
                anyField = true;
            }
        }

        pos = nextPos + 2;
    }

    return anyField;
}

void HttpRequest::_CollectParams(std::map<LibString, LibString> &out) const
{
    // 客户端本地 AddParam(尚未编码进 query/body 时也能取)
    for(const auto &param : _params)
        out.emplace(param.first, param.second);

    // 1) query string(所有方法)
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
    LibString target = _path.empty() ? LibString("/") : _path;
    if(target[0] != '/')
        target.insert(0, 1, '/');

    LibString query = _query;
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
    return target;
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
}

LibString HttpRequest::BuildMultipartBody() const
{
    LibString body;
    for(const auto &param : _params)
    {
        body.AppendFormat("--%s\r\n", _boundary.c_str());
        body.AppendFormat("Content-Disposition: form-data; name=\"%s\"\r\n\r\n", param.first.c_str());
        body.AppendData(param.second).AppendData("\r\n");
    }

    for(const auto &file : _files)
    {
        body.AppendFormat("--%s\r\n", _boundary.c_str());
        body.AppendFormat("Content-Disposition: form-data; name=\"%s\"; filename=\"%s\"\r\n"
            , file._field.c_str(), file._fileName.c_str());
        body.AppendFormat("Content-Type: %s\r\n\r\n"
            , file._contentType.empty() ? "application/octet-stream" : file._contentType.c_str());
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
    HttpRequest copy(*this);
    const bool formMethod = (_method == HttpMethodType::Post) || (_method == HttpMethodType::Put) || (_method == HttpMethodType::Patch);
    if(formMethod && copy._body.empty() && !_params.empty())
    {
        copy._body = BuildFormBody();
        if(!copy.GetHeader("content-type"))
            copy.SetHeader("Content-Type", "application/x-www-form-urlencoded");
    }

    LibString startLine;
    startLine.AppendFormat("%s %s %s", GetRawMethod(), BuildRequestTarget().c_str(), _version.c_str());
    return copy._BuildHead(startLine, true);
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
