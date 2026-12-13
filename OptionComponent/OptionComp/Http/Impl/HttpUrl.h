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
 * Description: HTTP URL解析结果与工具
*/

#ifndef __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_IMPL_HTTP_URL_H__
#define __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_IMPL_HTTP_URL_H__

#pragma once

#include <OptionComp/Http/HttpDefs.h>
#include <kernel/comp/LibString.h>
#include <kernel/comp/NetEngine/Defs/AddrIpConfig.h>
#include <kernel/common/status.h>

KERNEL_BEGIN

struct HttpUrl
{
    POOL_CREATE_OBJ_DEFAULT(HttpUrl);
    
    bool _isTls = false;
    LibString _scheme;
    LibString _host;
    UInt16 _port = 0;
    LibString _path;
    LibString _query;
    bool _isHostName = false;

    static Int32 Parse(const LibString &url, HttpUrl &out, bool listenUrl = false);
    AddrIpConfig MakeAddrConfig() const;
    LibString MakeHostHeader() const;
    bool IsDefaultPort() const;

    LibString ToString() const;
};

KERNEL_END

#endif
