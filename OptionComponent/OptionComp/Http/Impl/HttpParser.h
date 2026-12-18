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
 * Description: HTTP/1.1增量解析器
*/

#ifndef __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_IMPL_HTTP_PARSER_H__
#define __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_IMPL_HTTP_PARSER_H__

#pragma once

#include <string_view>

#include <OptionComp/Http/HttpRequest.h>
#include <OptionComp/Http/HttpResponse.h>
#include <kernel/common/status.h>

KERNEL_BEGIN

class HttpParser
{
    POOL_CREATE_OBJ_DEFAULT(HttpParser);
    
public:
    explicit HttpParser(Int32 mode, UInt64 maxHeaderBytes = HttpDefaultLimit::MAX_HEADER_BYTES, UInt64 maxBodyBytes = HttpDefaultLimit::MAX_BODY_BYTES);
    ~HttpParser();
    
    static HttpParser *Create(Int32 mode, UInt64 maxHeaderBytes = HttpDefaultLimit::MAX_HEADER_BYTES, UInt64 maxBodyBytes = HttpDefaultLimit::MAX_BODY_BYTES);
    void Release();
    
    HttpParser(const HttpParser &) = delete;
    HttpParser &operator=(const HttpParser &) = delete;

    Int32 Append(const Byte8 *data, UInt64 len);
    Int32 ParseNext(HttpMessage *&message);
    Int32 FinishEof(HttpMessage *&message);
    void SetHeadResponse(bool isHead);
    bool IsHeadResponse() const { return _headResponse; }
    bool ConsumeExpect100Continue(UInt64 *sequence = NULL);
    bool IsEofBody() const;
    LibString GetCurrentVersion() const { return _current ? _current->GetVersion() : LibString("HTTP/1.1"); }
    UInt64 GetLastCompletedWireBytes() const { return _lastCompletedWireBytes; }
    // 测试当前半包 body 的已预留容量, 验证 Content-Length 不会预留尚未收到的字节
    UInt64 GetCurrentBodyCapacityForTest() const { return _current ? _current->GetBody().capacity() : 0; }
    // 是否还有没解析完的报文(半包 header/body), 用于会话读超时判断
    bool HasPendingData() const;
    // 当前是否停在收 header 阶段(Start 表示还没收全起始行+header)
    bool IsReceivingHeader() const;
    // 规范化路径: percent-decode 时保留 %2F/%5C/%3F/%23 的编码边界, 折叠 ./.. 与 //; 越出根返回 false
    static bool NormalizePath(std::string_view path, LibString &out);

private:
    enum Stage : Int32
    {
        Start = 0,
        FixedBody,
        ChunkSize,
        ChunkData,
        ChunkDataEnd,
        ChunkTrailer,
        EofBody,
        Error,
    };

    Int32 _ParseStart(HttpMessage *&message);
    Int32 _ParseFixedBody(HttpMessage *&message);
    Int32 _ParseChunkSize();
    Int32 _ParseChunkData();
    Int32 _ParseChunkDataEnd();
    Int32 _ParseChunkTrailer(HttpMessage *&message);
    Int32 _Complete(HttpMessage *&message);
    Int32 _Fail(Int32 errCode);
    void _ResetMessage();
    UInt64 _Remaining() const { return _buffer.size() - _readPos; }
    const Byte8 *_ReadBegin() const { return _buffer.data() + _readPos; }
    // 推进读偏移; 超过阈值/过半时一次性压缩, 避免每步 front-erase 退化 O(n^2)
    void _Consume(UInt64 len);

private:
    Int32 _mode;
    UInt64 _maxHeaderBytes;
    UInt64 _maxBodyBytes;
    LibString _buffer;
    UInt64 _readPos = 0;
    HttpMessage *_current;
    Stage _stage;
    Int32 _errCode;
    UInt64 _bodyRemaining;
    UInt64 _chunkRemaining;
    UInt64 _trailerBytes;
    UInt64 _messageWireBytes = 0;
    UInt64 _lastCompletedWireBytes = 0;
    UInt64 _nextRequestSequence = 0;
    // 增量扫描位置, 避免分片慢速 header 每次从头重复 find 退化 O(n^2)
    UInt64 _headerSearchPos = 0;
    UInt64 _startLineSearchPos = 0;
    bool _headResponse;
    bool _expect100Continue;
};

KERNEL_END

#endif
