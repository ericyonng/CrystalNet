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
 * Description: HTTP及TLS原始字节编码器
*/

#ifndef __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_HTTP_RAW_CODER_H__
#define __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_HTTP_RAW_CODER_H__

#pragma once

#include <kernel/comp/NetEngine/Protocol/ICoder.h>
#include <kernel/comp/LibString.h>

KERNEL_BEGIN

class HttpRawCoder : public ICoder
{
    POOL_CREATE_OBJ_DEFAULT_P1(ICoder, HttpRawCoder);
    
public:
    HttpRawCoder() = default;
    explicit HttpRawCoder(const Byte8 *data, UInt64 len);
    ~HttpRawCoder() override = default;
    
    static HttpRawCoder *Create(const Byte8 *data, UInt64 len);
    void SetData(const Byte8 *data, UInt64 len);
    const LibString &GetData() const;
    void Release() override;
    bool Encode(LibStream<_Build::MT> &stream) const override;
    bool Encode(LibStream<_Build::TL> &stream) const override;
    bool Decode(const LibStream<_Build::MT> &stream) override;
    bool Decode(const LibStream<_Build::TL> &stream) override;
    bool Decode(LibStream<_Build::MT> &stream) override;
    bool Decode(LibStream<_Build::TL> &stream) override;

private:
    LibString _data;
};

KERNEL_END

#endif
