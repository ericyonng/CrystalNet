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
 * Author: CrystalNet
 * Description: HTTP请求及GET/POST便捷类型
*/

#ifndef __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_HTTP_REQUEST_H__
#define __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_HTTP_REQUEST_H__

#pragma once

#include <OptionComp/Http/HttpMessage.h>
#include <vector>

KERNEL_BEGIN

class HttpRequest : public HttpMessage
{
public:
    explicit HttpRequest(Int32 method = HttpMethodType::Get, const LibString &path = "");
    ~HttpRequest() override = default;

    void SetMethod(Int32 method);
    Int32 GetMethod() const;
    const Byte8 *GetRawMethod() const;
    void SetPath(const LibString &path);
    const LibString &GetPath() const;
    void SetQuery(const LibString &query);
    const LibString &GetQuery() const;
    void AddParam(const LibString &name, const LibString &value);
    void ClearParams();
    LibString BuildRequestTarget() const;
    LibString BuildFormBody() const;
    LibString Serialize() const override;

private:
    Int32 _method;
    LibString _path;
    LibString _query;
    std::vector<std::pair<LibString, LibString>> _params;
};

class HttpGet : public HttpRequest
{
public:
    explicit HttpGet(const LibString &path = "");
};

class HttpPost : public HttpRequest
{
public:
    explicit HttpPost(const LibString &path = "");
};

KERNEL_END

#endif
