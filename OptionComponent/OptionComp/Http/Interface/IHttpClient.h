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
 * Description: HTTP客户端组件接口
*/

#ifndef __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_INTERFACE_IHTTP_CLIENT_H__
#define __CRYSTAL_NET_OPTION_COMPONENT_OPTIONCOMP_HTTP_INTERFACE_IHTTP_CLIENT_H__

#pragma once

#include <OptionComp/Http/HttpResult.h>
#include <OptionComp/Http/HttpRequest.h>
#include <kernel/comp/Coroutines/CoTask.h>
#include <kernel/comp/TimeSlice.h>

KERNEL_BEGIN

class Poller;
class IPollerMgr;

class IHttpClient
{
    POOL_CREATE_OBJ_DEFAULT(IHttpClient);
    
public:
    // client需要Init后才能使用,Init建议不要在运行时Init, 应该在程序启动时加载, 避免加载ca证书耗时, 并且client可以重复使用
    // keep-alive 连接池(默认关闭): 同一 scheme://host:port 复用会话, 空闲超过 idleTimeoutMs 关闭
    // 默认一请求一连接, 避免异常对端的晚到响应污染后续请求; 明确信任对端时再开启
    virtual void SetKeepAlivePool(bool enable) = 0;
    virtual void SetPoolIdleTimeout(Int64 idleTimeoutMs) = 0;
    virtual void SetPoolMaxIdlePerHost(Int32 maxIdlePerHost) = 0;
    // 是否允许重定向把 https 降级为 http(默认 false, 直接返回 Http_BadUrl)
    virtual void SetAllowHttpsToHttpDowngrade(bool allow) = 0;
    // 观测: 池中空闲会话数 / 复用次数
    virtual Int32 GetPooledSessionCountForTest() const = 0;
    virtual Int32 GetReusedSessionCountForTest() const = 0;

    virtual Int32 Init() = 0;
    
    // 设置请求超时
    virtual void SetTimeout(const TimeSlice &timeout) = 0;
    // 单个 client 的最大在途+排队请求数, 默认 1024; 达到上限快速返回 Http_Overload
    virtual void SetMaxInFlightRequests(Int32 maxInFlightRequests) = 0;
    // 单个 origin 的活动连接许可上限, 默认 8; 超限 FIFO, 0=不限; 仅允许在请求开始前修改
    virtual void SetMaxActiveConnectionsPerOrigin(Int32 maxActiveConnections) = 0;
    virtual Int32 GetActiveOriginConnectionCountForTest() const = 0;
    virtual Int32 GetQueuedOriginRequestCountForTest() const = 0;
    // 域名解析IP优先级, 取值见 KERNEL_NS::AddrIpConfig::IpPreference, 默认 Ipv4First(ipv4优先, 解析不到回退ipv6)
    virtual void SetIpPreference(Int32 preference) = 0;
    // true表示域名只解析ipv4, false恢复默认策略
    virtual void SetIpv4Only(bool enable) = 0;
    // 设置 CA 与证书校验; 已创建上下文时仅允许在无活动请求/会话的安全窗口重建
    virtual Int32 SetTlsVerifyPeer(bool verifyPeer, const LibString &caFile = "") = 0;
    // 客户端证书(mTLS): 例如 Apple Pay 商户验证等要求双向认证的平台接口.
    // 仅在无活动请求/会话的安全窗口重建 TLS 上下文; 传空串表示清除客户端证书
    virtual Int32 SetTlsClientCert(const LibString &certFile, const LibString &keyFile) = 0;
    // 是否自动跟随 3xx 重定向, 默认 false(直接返回 3xx 响应); 签名类支付/登录接口必须保持关闭,
    // 普通网页/CDN 跳转场景按需显式开启
    virtual void SetFollowRedirects(bool enable) = 0;
    // 设置body数据量上限
    virtual void SetMaxBodyBytes(UInt64 maxBodyBytes) = 0;
    // JSON 参数预解析(I/O 线程收包完成时): 关闭或 body 超过 maxJsonBytes 则跳过预解析,
    // 业务首次 GetParam 时惰性解析(语义不变, 只影响解析所在线程)
    virtual void SetJsonPreParse(bool enabled, UInt64 maxJsonBytes) = 0;

    // http请求: 传入即转移裸指针所有权, 调用方不得再访问或释放
    // 硬性规则: 返回的 CoTask 必须 co_await; 禁止丢弃任务或即发即弃, 否则属于使用者错误并自行承担资源后果
    virtual CoTask<HttpResult> Request(HttpRequest *req) = 0;
    CoTask<HttpResult> Request(SmartPtr<HttpRequest, AutoDelMethods::Release> req) = delete;

    // 测试优雅关闭的等待间隔与兜底时间
    virtual void SetGracefulCloseTimingForTest(Int64 checkIntervalMs, Int64 maxWaitMs) = 0;

    // 关闭未决请求并停止接受新请求, 等待请求协程、driver、Session及协议栈任务全部退出
    // 必须在 owner poller 调用且必须 co_await; 关闭中的重复调用立即返回且不代表完成,
    // 只有首次 Shutdown 返回后才允许 Release 或让 SmartPtr 析构
    virtual CoTask<void> Shutdown() = 0;
    // 只释放已完成 Shutdown 的对象, 不执行隐藏关闭或等待
    virtual void Release() = 0;
};

KERNEL_END

#endif
