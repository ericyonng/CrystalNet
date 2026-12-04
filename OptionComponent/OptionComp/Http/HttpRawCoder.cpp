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
 * Description: HTTP及TLS原始字节编码器实现
*/

#include <pch.h>
#include <OptionComp/Http/HttpRawCoder.h>
#include <kernel/comp/LibStream.h>
#include <kernel/common/macro.h>

KERNEL_BEGIN

HttpRawCoder::HttpRawCoder(const Byte8 *data, UInt64 len)
{
    SetData(data, len);
}

HttpRawCoder *HttpRawCoder::Create(const Byte8 *data, UInt64 len)
{
    return HttpRawCoder::New_HttpRawCoder(data, len);
}

void HttpRawCoder::SetData(const Byte8 *data, UInt64 len)
{
    _data.clear();
    if(data && len)
        _data.AppendData(data, static_cast<Int64>(len));
}

const LibString &HttpRawCoder::GetData() const
{
    return _data;
}

void HttpRawCoder::Release()
{
    HttpRawCoder::Delete_HttpRawCoder(this);
}

bool HttpRawCoder::Encode(LibStream<_Build::MT> &stream) const
{
    return _data.empty() || stream.Write(_data.data(), static_cast<Int64>(_data.size()));
}

bool HttpRawCoder::Encode(LibStream<_Build::TL> &stream) const
{
    return _data.empty() || stream.Write(_data.data(), static_cast<Int64>(_data.size()));
}

bool HttpRawCoder::Decode(const LibStream<_Build::MT> &stream)
{
    SetData(stream.GetReadBegin(), static_cast<UInt64>(stream.GetReadableSize()));
    return true;
}

bool HttpRawCoder::Decode(const LibStream<_Build::TL> &stream)
{
    SetData(stream.GetReadBegin(), static_cast<UInt64>(stream.GetReadableSize()));
    return true;
}

bool HttpRawCoder::Decode(LibStream<_Build::MT> &stream)
{
    SetData(stream.GetReadBegin(), static_cast<UInt64>(stream.GetReadableSize()));
    return true;
}

bool HttpRawCoder::Decode(LibStream<_Build::TL> &stream)
{
    SetData(stream.GetReadBegin(), static_cast<UInt64>(stream.GetReadableSize()));
    return true;
}

KERNEL_END
