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
 * Description: HTTP异步请求与监听结果
*/

#ifndef __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_HTTP_RESULT_H__
#define __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_HTTP_RESULT_H__

#pragma once

#include <OptionComp/Http/HttpResponse.h>
#include <kernel/common/status.h>
#include <vector>

KERNEL_BEGIN

struct HttpResult
{
    Int32 _errCode = Status::Success;
    bool _hasResponse = false;
    HttpResponse _response;

    bool IsSuccess() const { return _errCode == Status::Success; }
    Int32 GetStatusCode() const { return _hasResponse ? _response.GetStatusCode() : 0; }
    const LibString &GetBody() const { return _response.GetBody(); }
    const LibString *GetHeader(const LibString &name) const { return _hasResponse ? _response.GetHeader(name) : NULL; }
    const LibString *GetHeader(const char *name) const { return _hasResponse ? _response.GetHeader(name) : NULL; }
    const LibString *GetParam(const LibString &key) const { return _response.GetParam(key); }
    bool HasParam(const LibString &key) const { return _response.HasParam(key); }
    const std::map<LibString, LibString> &GetParams() const { return _response.GetParams(); }
};

struct HttpListenResult
{
    Int32 _errCode = Status::Success;
    std::vector<UInt64> _sessionIds;

    bool IsSuccess() const { return _errCode == Status::Success; }
};

KERNEL_END

#endif
