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
 * Description: HTTP报文公共基类
*/

#ifndef __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_HTTP_MESSAGE_H__
#define __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_HTTP_MESSAGE_H__

#pragma once

#include <OptionComp/Http/HttpDefs.h>
#include <kernel/comp/NetEngine/Protocol/ICoder.h>
#include <kernel/comp/LibString.h>
#include <map>
#include <vector>

KERNEL_BEGIN

class HttpMessage : public ICoder
{
    POOL_CREATE_OBJ_DEFAULT_P1(ICoder, HttpMessage);
    
public:
    HttpMessage();
    HttpMessage(const HttpMessage &) = default;
    HttpMessage &operator=(const HttpMessage &) = default;
    HttpMessage(HttpMessage &&other) noexcept;
    HttpMessage &operator=(HttpMessage &&other) noexcept;
    ~HttpMessage() override;

    bool Encode(LibStream<_Build::MT> &stream) const override;
    bool Encode(LibStream<_Build::TL> &stream) const override;
    bool Decode(const LibStream<_Build::MT> &stream) override;
    bool Decode(const LibStream<_Build::TL> &stream) override;
    bool Decode(LibStream<_Build::MT> &stream) override;
    bool Decode(LibStream<_Build::TL> &stream) override;

    void SetVersion(const LibString &version);
    const LibString &GetVersion() const;
    void SetHeader(const LibString &name, const LibString &value);
    // 追加同名 header(如 Set-Cookie); SetHeader 则替换同名 header 的全部值
    void AddHeader(const LibString &name, const LibString &value);
    const LibString *GetHeader(const LibString &name) const;
    std::vector<LibString> GetHeaderAll(const LibString &name) const;
    bool RemoveHeader(const LibString &name);
    // 仅返回每个 header 名的主值 map, 不含 AddHeader 附加值; 完整多值场景用 GetHeaderAll
    const std::map<LibString, LibString> &GetHeaders() const;
    void SetBody(const LibString &body);
    void SetBody(LibString &&body);
    void SetBody(const Byte8 *data, UInt64 len);
    void AppendBody(const Byte8 *data, UInt64 len);
    const LibString &GetBody() const;
    void SetChunked(bool chunked);
    bool IsChunked() const;
    void SetKeepAlive(bool keepAlive);
    bool IsKeepAlive() const;

    // 统一参数读取(已解码, 惰性 + 缓存; 服务端/客户端均在 I/O 线程收包完成时预解析):
    // - HttpRequest : query + urlencoded/multipart 表单体 + 本地 AddParam
    // - HttpResponse: urlencoded 表单体响应 / JSON 顶层字段响应
    // 同名参数 body 覆盖 query; 未找到返回 NULL; 原始串仍可用 GetQuery/GetBody/ParseMultipart
    const LibString *GetParam(const LibString &key) const;
    bool HasParam(const LibString &key) const;
    const std::map<LibString, LibString> &GetParams() const;

    virtual LibString Serialize() const = 0;

protected:
    // emitContentLength: 该状态允许携带 Content-Length(HEAD 为 true, 204/304 为 false)
    LibString _BuildHead(const LibString &startLine, bool bodyAllowed, bool emitContentLength = true, bool includeBody = true
        , const LibString *bodyOverride = NULL, const LibString *contentTypeOverride = NULL) const;
    static LibString _NormalizeHeaderName(const LibString &name);
    // 剥离 CR/LF, 防止 header 名/值/状态短语造成报文拆分注入
    static LibString _StripCrlf(const LibString &value);
    // header/body 被修改时清理派生缓存(如参数解析缓存)
    virtual void _OnMessageChanged() { _InvalidateParams(); _keepAliveState = KeepAliveState::Unknown; }
    // 派生类向参数表追加键值(基类保证已清空)
    virtual void _CollectParams(std::map<LibString, LibString> &out) const {}
    // 解析 urlencoded 串进 map: 已解码('+'->空格, %XX); overrideExisting=false 时同键首现优先
    static void ParseUrlEncodedParams(const LibString &encoded, std::map<LibString, LibString> &out, bool overrideExisting);
    // 解析 JSON 顶层字段进 map(字符串原样, 数字/布尔/null/嵌套用 compact dump; 顶层数组按下标 "0","1"...);
    // 非对象/数组或解析失败返回 false(不修改 out)
    static bool ParseJsonParams(const LibString &body, std::map<LibString, LibString> &out);
    // 空 Content-Type 时判断 body 是否像 JSON(跳过前导空白后以 '{' 或 '[' 开头)
    static bool LooksLikeJsonBody(const LibString &body);
    void _InvalidateParams();
    void _EnsureParamsParsed() const;
    mutable std::map<LibString, LibString> _parsedParams;
    mutable bool _paramsParsed = false;

protected:
    enum class KeepAliveState : Int32
    {
        Unknown = 0,
        Yes = 1,
        No = 2,
    };
    mutable KeepAliveState _keepAliveState = KeepAliveState::Unknown;
    LibString _version;
    std::map<LibString, LibString> _headers;
    std::map<LibString, std::vector<LibString>> _additionalHeaders;
    LibString _body;
    bool _chunked;
};

KERNEL_END

#endif
