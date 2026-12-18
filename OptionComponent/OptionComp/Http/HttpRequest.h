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
 * Description: HTTP请求及GET/POST便捷类型
*/

#ifndef __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_HTTP_REQUEST_H__
#define __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_HTTP_REQUEST_H__

#pragma once

#include <OptionComp/Http/HttpMessage.h>
#include <OptionComp/Http/HttpUriEncode.h>
#include <vector>

KERNEL_BEGIN

class HttpInboundSessionBudget;

class HttpRequest : public HttpMessage
{
    POOL_CREATE_OBJ_DEFAULT_P1(HttpMessage, HttpRequest);
    
public:
    explicit HttpRequest(Int32 method = HttpMethodType::Get, const LibString &path = "");
    ~HttpRequest() override;
    HttpRequest(const HttpRequest &) = delete;
    HttpRequest &operator=(const HttpRequest &) = delete;

    virtual void Release() override;
    // 内部: 将读入预算挂到请求生命周期, 请求释放时归还
    void SetInboundBudget(HttpInboundSessionBudget *budget, UInt64 bytes);
    bool AddInboundBudgetBytes(UInt64 bytes);
    void SetRequestSequence(UInt64 sequence) { _requestSequence = sequence; }
    UInt64 GetRequestSequence() const { return _requestSequence; }
    // 单请求总超时(毫秒, 含重定向/重试); <=0 表示使用 HttpClient 默认超时
    void SetTimeoutMs(Int64 timeoutMs) { _timeoutMs = timeoutMs > 0 ? timeoutMs : 0; }
    Int64 GetTimeoutMs() const { return _timeoutMs; }

    void SetMethod(Int32 method);
    Int32 GetMethod() const;
    const Byte8 *GetRawMethod() const;
    void SetPath(const LibString &path);
    const LibString &GetPath() const;
    void SetQuery(const LibString &query);
    const LibString &GetQuery() const;
    void AddParam(const LibString &name, const LibString &value);
    // 追加 RFC3986 编码的 query 参数(空格 %20, 平台签名场景用这个, 不要用 AddParam)
    void AddQueryParamRfc3986(const LibString &name, const LibString &value);
    void ClearParams();
    // multipart/form-data: 添加表单文件/字段; 首次调用会生成 boundary 并设置 Content-Type
    void AddFormFile(const LibString &field, const LibString &fileName, const LibString &contentType, const LibString &data);

    struct FormPart
    {
        LibString _name;
        LibString _fileName;
        LibString _contentType;
        LibString _data;
    };

    // 服务端解析 multipart/form-data 请求体(支持普通字段与附件); 失败返回 false
    bool ParseMultipart(std::vector<FormPart> &parts) const;

    LibString BuildRequestTarget() const;
    // 缓存的 request-target(含非表单方法参数编码), 同一请求重复获取不重复构造
    const LibString &GetRequestTarget() const;
    // 是否存在尚未物化到 _body 的自动表单/文件内容
    bool HasPendingFormPayload() const { return !_params.empty() || !_files.empty(); }
    // 发送前校验自动表单: 非表单方法禁止 AddFormFile, 但 AddParam 仍编码进 query;
    // POST/PUT/PATCH 的原始 body 与 AddParam/AddFormFile 互斥, 且 Content-Type 必须匹配实际生成体
    // 返回: Status::Success成功, Status::ParamError表示非法方法文件、表单参数冲突或Content-Type不匹配
    Int32 ValidatePendingFormPayload() const;
    LibString BuildFormBody() const;
    LibString Serialize() const override;
    // 只序列化 head(含 Content-Length/Transfer-Encoding); body 可由调用方分片写出
    LibString SerializeHead() const;

private:
    Int32 _method;
    LibString _path;
    LibString _query;
    std::vector<std::pair<LibString, LibString>> _params;
    HttpInboundSessionBudget *_inboundBudget = NULL;
    UInt64 _inboundBudgetBytes = 0;
    UInt64 _requestSequence = 0;

    struct FormFile
    {
        LibString _field;
        LibString _fileName;
        LibString _contentType;
        LibString _data;
    };

    LibString BuildMultipartBody() const;
    void _CollectParams(std::map<LibString, LibString> &out) const override;
    // 仅提取 multipart 普通字段(跳过附件数据, 不复制 form-data 内容)
    bool ExtractMultipartFields(std::map<LibString, LibString> &out) const;

    LibString _boundary;
    std::vector<FormFile> _files;
    mutable LibString _cachedTarget;
    mutable bool _targetCached = false;
    Int64 _timeoutMs = 0;

    void _InvalidateTarget() const { _targetCached = false; _cachedTarget.clear(); }
};

class HttpGet : public HttpRequest
{
    POOL_CREATE_OBJ_DEFAULT_P1(HttpRequest, HttpGet);
    
public:
    explicit HttpGet(const LibString &path = "");

    virtual void Release() override;
};

class HttpPost : public HttpRequest
{
    POOL_CREATE_OBJ_DEFAULT_P1(HttpRequest, HttpPost);
    
public:
    explicit HttpPost(const LibString &path = "");

    virtual void Release() override;

};

KERNEL_END

#endif
