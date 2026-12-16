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
 * Date: 2026-12-14
 * Author: Eric Yonng
 * Description: URI/Query 编码工具(RFC 3986), 供平台签名/规范串拼接使用
*/

#ifndef __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_HTTP_URI_ENCODE_H__
#define __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_HTTP_URI_ENCODE_H__

#pragma once

#include <kernel/comp/LibString.h>
#include <vector>
#include <utility>

KERNEL_BEGIN

// 与 application/x-www-form-urlencoded(空格编码为 '+') 区分:
// 平台签名(腾讯 TC3/AWS/字节等) 的规范串要求 RFC 3986, 空格必须是 %20, '&'/'=' 等必须转义.
class HttpUriEncode
{
public:
    struct Pair
    {
        LibString _name;
        LibString _value;
    };

    // RFC 3986 unreserved: A-Z a-z 0-9 - . _ ~, 其它一律 %XX(大写十六进制)
    // encodeSlash 为 false 时保留 '/' 作为路径分隔符
    static LibString Encode(const LibString &value, bool encodeSlash = true)
    {
        static const char s_hex[] = "0123456789ABCDEF";
        LibString out;
        out.reserve(value.size());

        // 签名规范串常在热路径使用; 连续原样字符一次追加, 避免逐字节扩容和函数调用
        UInt64 literalBegin = 0;
        for(UInt64 idx = 0; idx < value.size(); ++idx)
        {
            const U8 ch = static_cast<U8>(value[idx]);
            const bool unreserved = ((ch >= 'A') && (ch <= 'Z'))
                || ((ch >= 'a') && (ch <= 'z'))
                || ((ch >= '0') && (ch <= '9'))
                || (ch == '-') || (ch == '.') || (ch == '_') || (ch == '~');
            if(unreserved || ((ch == '/') && !encodeSlash))
                continue;

            if(idx > literalBegin)
                out.AppendData(value.data() + literalBegin, idx - literalBegin);
            const char encoded[3] = { '%', s_hex[(ch >> 4) & 0x0F], s_hex[ch & 0x0F] };
            out.AppendData(encoded, 3);
            literalBegin = idx + 1;
        }
        if(literalBegin < value.size())
            out.AppendData(value.data() + literalBegin, value.size() - literalBegin);
        return out;
    }

    // percent-decode; plusAsSpace=true 时把 '+' 当空格(表单语义)
    static LibString Decode(const LibString &value, bool plusAsSpace = false)
    {
        LibString out;
        for(UInt64 idx = 0; idx < value.size(); ++idx)
        {
            const char ch = value[idx];
            if((ch == '+') && plusAsSpace)
            {
                out.AppendData(" ");
                continue;
            }

            if((ch != '%') || ((idx + 2) >= value.size()))
            {
                out.AppendData(&ch, 1);
                continue;
            }

            const auto hexValue = [](char c) -> Int32
            {
                if((c >= '0') && (c <= '9')) return c - '0';
                if((c >= 'a') && (c <= 'f')) return c - 'a' + 10;
                if((c >= 'A') && (c <= 'F')) return c - 'A' + 10;
                return -1;
            };

            const Int32 hi = hexValue(value[idx + 1]);
            const Int32 lo = hexValue(value[idx + 2]);
            if((hi < 0) || (lo < 0))
            {
                out.AppendData(&ch, 1);
                continue;
            }

            const char decoded = static_cast<char>((hi << 4) | lo);
            out.AppendData(&decoded, 1);
            idx += 2;
        }
        return out;
    }

    // 按传入顺序拼规范 query(不排序); 平台签名需要排序时由调用方先排好
    static LibString BuildCanonicalQuery(const std::vector<Pair> &params)
    {
        LibString out;
        for(const auto &param : params)
        {
            if(!out.empty())
                out.AppendData("&");

            out.AppendData(Encode(param._name)).AppendData("=").AppendData(Encode(param._value));
        }
        return out;
    }
};

KERNEL_END

#endif
