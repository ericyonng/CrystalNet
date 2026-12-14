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
}

void HttpRequest::AddQueryParamRfc3986(const LibString &name, const LibString &value)
{
    if(!_query.empty())
        _query.AppendData("&");

    _query.AppendData(HttpUriEncode::Encode(name)).AppendData("=").AppendData(HttpUriEncode::Encode(value));
}

void HttpRequest::ClearParams() { _params.clear(); }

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
