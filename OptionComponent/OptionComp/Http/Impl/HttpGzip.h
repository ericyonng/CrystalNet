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
 * Date: 2026-12-15
 * Author: Eric Yonng
 * Description: gzip 压缩/解压(基于 3rd/miniz 的 raw deflate, 手工处理 gzip 头与 CRC/ISIZE)
*/

#ifndef __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_IMPL_HTTP_GZIP_H__
#define __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_IMPL_HTTP_GZIP_H__

#pragma once

#include <kernel/comp/LibString.h>
#include <3rd/miniz/include/miniz/miniz.h>

KERNEL_BEGIN

class HttpGzip
{
public:
    enum Result : Int32
    {
        Ok = 0,
        Bad = 1,        // 格式/CRC/ISIZE 错误
        TooLarge = 2,   // 解压后超过上限(zip bomb)
    };

    // 压成 gzip: 10 字节头 + raw deflate + CRC32 + ISIZE
    static bool Compress(const LibString &in, LibString &out)
    {
        out.clear();
        static const U8 s_header[10] = { 0x1f, 0x8b, 8, 0, 0, 0, 0, 0, 0, 3 };
        out.AppendData(reinterpret_cast<const Byte8 *>(s_header), sizeof(s_header));

        size_t outLen = 0;
        void *deflated = tdefl_compress_mem_to_heap(in.data(), static_cast<size_t>(in.size()), &outLen, 0);
        if(deflated == NULL)
            return false;

        out.AppendData(reinterpret_cast<const Byte8 *>(deflated), static_cast<UInt64>(outLen));
        mz_free(deflated);

        const UInt32 crc = static_cast<UInt32>(mz_crc32(0, reinterpret_cast<const unsigned char *>(in.data()), static_cast<size_t>(in.size())));
        const UInt32 size = static_cast<UInt32>(in.size());
        Byte8 trailer[8];
        for(Int32 idx = 0; idx < 4; ++idx)
        {
            trailer[idx] = static_cast<Byte8>((crc >> (8 * idx)) & 0xff);
            trailer[4 + idx] = static_cast<Byte8>((size >> (8 * idx)) & 0xff);
        }
        out.AppendData(trailer, sizeof(trailer));
        return true;
    }

    // 解压: 支持多 member 拼接、校验每成员 CRC32/ISIZE、容忍成员间 0 填充; 输出超 maxOutBytes 返回 TooLarge
    static Result Decompress(const LibString &in, LibString &out, UInt64 maxOutBytes)
    {
        // 空 body(如 204/304 或服务端 gzip 了空内容)按空处理
        if(in.empty())
            return Ok;

        const UInt64 len = in.size();
        UInt64 pos = 0;
        bool anyMember = false;

        while((pos + 18) <= len)
        {
            const Byte8 *member = in.data() + pos;
            if((static_cast<U8>(member[0]) != 0x1f) || (static_cast<U8>(member[1]) != 0x8b)
                || (static_cast<U8>(member[2]) != 8))
                return Bad;

            const UInt64 flags = static_cast<U8>(member[3]);
            if((flags & 0xe0) != 0)
                return Bad;
            UInt64 headerLen = 10;
            if((flags & 0x04) != 0)
            {
                if((pos + headerLen + 2) > len)
                    return Bad;
                const UInt64 extraLen = static_cast<U8>(member[headerLen])
                    | (static_cast<UInt64>(static_cast<U8>(member[headerLen + 1])) << 8);
                headerLen += 2 + extraLen;
            }
            if((flags & 0x08) != 0)
            {
                while(((pos + headerLen) < len) && (member[headerLen] != 0)) ++headerLen;
                ++headerLen;
            }
            if((flags & 0x10) != 0)
            {
                while(((pos + headerLen) < len) && (member[headerLen] != 0)) ++headerLen;
                ++headerLen;
            }
            if((flags & 0x02) != 0)
            {
                if((pos + headerLen + 2) > len)
                    return Bad;
                const UInt16 expectHeaderCrc = static_cast<UInt16>(static_cast<U8>(member[headerLen]))
                    | (static_cast<UInt16>(static_cast<U8>(member[headerLen + 1])) << 8);
                const UInt16 actualHeaderCrc = static_cast<UInt16>(mz_crc32(0
                    , reinterpret_cast<const unsigned char *>(member), static_cast<size_t>(headerLen)) & 0xffff);
                if(expectHeaderCrc != actualHeaderCrc)
                    return Bad;
                headerLen += 2;
            }

            if((pos + headerLen) >= len)
                return Bad;

            InflateSink sink;
            sink._out = &out;
            sink._maxBytes = (maxOutBytes > 0) ? maxOutBytes : static_cast<UInt64>(~static_cast<UInt64>(0));

            size_t consumed = static_cast<size_t>(len - (pos + headerLen));
            const Int32 ret = tinfl_decompress_mem_to_callback(member + headerLen, &consumed, InflatePutBuf, &sink, 0);
            if(ret != 1)
                return sink._overflow ? TooLarge : Bad;

            const UInt64 trailerPos = pos + headerLen + consumed;
            if((trailerPos + 8) > len)
                return Bad;

            const UInt32 expectCrc = ReadLe32(in.data() + trailerPos);
            const UInt32 expectSize = ReadLe32(in.data() + trailerPos + 4);
            if((expectCrc != sink._crc) || (expectSize != static_cast<UInt32>(sink._memberBytes)))
                return Bad;

            anyMember = true;
            pos = trailerPos + 8;

            // 容忍成员之间的 0 填充
            while((pos < len) && (in[pos] == 0)) ++pos;
        }

        while((pos < len) && (in[pos] == 0)) ++pos;
        if(pos != len)
            return Bad;

        return anyMember ? Ok : Bad;
    }

private:
    struct InflateSink
    {
        LibString *_out = NULL;
        UInt64 _maxBytes = 0;
        UInt64 _memberBytes = 0;
        UInt32 _crc = 0;
        bool _overflow = false;
    };

    static Int32 InflatePutBuf(const void *buf, Int32 len, void *user)
    {
        if(len <= 0)
            return 1;

        auto *sink = reinterpret_cast<InflateSink *>(user);
        const UInt64 chunkSize = static_cast<UInt64>(len);
        if((sink->_out->size() + chunkSize) > sink->_maxBytes)
        {
            sink->_overflow = true;
            return 0;
        }

        sink->_out->AppendData(reinterpret_cast<const Byte8 *>(buf), chunkSize);
        sink->_crc = static_cast<UInt32>(mz_crc32(sink->_crc, reinterpret_cast<const unsigned char *>(buf), static_cast<size_t>(len)));
        sink->_memberBytes += chunkSize;
        return 1;
    }

    static UInt32 ReadLe32(const Byte8 *data)
    {
        return static_cast<UInt32>(static_cast<U8>(data[0]))
            | (static_cast<UInt32>(static_cast<U8>(data[1])) << 8)
            | (static_cast<UInt32>(static_cast<U8>(data[2])) << 16)
            | (static_cast<UInt32>(static_cast<U8>(data[3])) << 24);
    }
};

KERNEL_END

#endif
