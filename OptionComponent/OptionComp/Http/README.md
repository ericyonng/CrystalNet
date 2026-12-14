# Http 组件（HTTP/1.1 + HTTPS）

`OptionComp/Http` 是基于 CrystalNet NetEngine、`ISessionBridge`、C++20 `CoTask` 和 `CoLocker` 的 HTTP/1.1 组件，支持：

- HTTP/HTTPS 客户端：GET/POST/PUT/PATCH/HEAD/DELETE/OPTIONS。
- `co_await client->Request(req)` 等待结果；**必须 `co_await`**（惰性协程，丢弃返回值请求不会发出）。
- 多地址、多端口 HTTP/HTTPS 服务器，协程路由（`CoTask<void>` handler）。
- Content-Length、chunked、半包、粘包、1xx、204、304、HEAD、连接关闭型 Body。
- 客户端短连接；服务端 HTTP/1.1 Keep-Alive，同一 Session 请求严格串行。
- OpenSSL memory-BIO、SNI、CA 与主机名校验。

组件入口：

```cpp
#include <OptionComp/Http/Http.h>
```

## 1. 线程与协程约束

组件本身不创建线程、`PollerMgr` 或 `TcpPollerMgr`，必须注入外部已有的 `Poller` 与 `IPollerMgr`：

- 客户端：`HttpClientFactory::Create(pollerMgr, url)` 注入 PollerMgr，owner Poller 取自当前线程（`Init()` 必须在 owner Poller 上调用）。
- 服务端：`SetPollerMgr(pollerMgr)` + `SetPoller(ownerPoller)`，都必须在 `Init()` 之前。
- `HttpSessionBridge` 在 owner Poller 上接管 `AsyncConnect`、`AddTcpListen`、Session 创建/销毁与网络消息；实际 I/O 使用外部 PollerMgr 的 DataTransfer 线程。
- 共享一个 `HttpProtocolStack`，每个非监听 Session 有独立的增量 Parser 与可选 SSL 状态，解析/序列化热路径不加互斥锁。

同一实例采用单 owner Poller 契约：配置、请求/监听、`Shutdown`、`Release` 均由该 owner 串行执行；其他线程必须先投递到 owner。

外部 `Poller` 与 `PollerMgr` 的生命周期必须覆盖 HTTP 的关闭与延迟清理。

## 2. 客户端

### 2.1 协程 GET/POST

```cpp
KERNEL_NS::SmartPtr<KERNEL_NS::IHttpClient, KERNEL_NS::AutoDelMethods::Release> client =
    KERNEL_NS::HttpClientFactory::Create(pollerMgr, "http://127.0.0.1:18080");
client->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(10));
if(client->Init() != Status::Success)
    return;

auto *req = KERNEL_NS::HttpPost::NewThreadLocal_HttpPost("/echo");
req->AddParam("name", "crystal net");
req->AddParam("value", "a&b=1");

auto res = co_await client->Request(req);
if(res._errCode == Status::Success)
{
    // HTTP 404/500 也是传输成功, 单独判断状态码
    if(res._hasResponse && res.GetStatusCode() == KERNEL_NS::HttpStatusCode::Ok)
    {
        const auto &body = res.GetBody();
    }
}
// 传输错误: DNS/连接/TLS/超时/Session 关闭等

client->Shutdown();
// SmartPtr 析构走 Release(); 也可显式 client->Release()
```

- `Request` 调用后立即取得 `req` 所有权，成功/失败/丢弃返回值都不要再用或释放该请求。
- GET 的 `AddParam` 进入 Query；POST/PUT/PATCH 在未设置原始 Body 时按 `application/x-www-form-urlencoded` 编码。
- 基础 URL 可带路径：`http://host/api` + `HttpGet("health")` → `/api/health`；`SetPath` 也接受完整 `http://`/`https://` URL 覆盖基础 URL（此时仍要求客户端已按基础 URL 初始化好对应的 TLS 上下文）。
- **keep-alive 连接池（默认开启）**：同一 `scheme://host:port` 复用 TCP/TLS 会话，免重复握手；`SetKeepAlivePool(false)` 关闭，`SetPoolIdleTimeout(ms)`（默认 55s）控制空闲回收，`SetPoolMaxIdlePerHost(n)`（默认 8）控制单主机空闲上限；`Shutdown` 会关闭所有池内会话。
- **签名/编码**：`HttpRequest::AddQueryParamRfc3986(k, v)` 追加 RFC3986 编码（空格 `%20`）；需要整串规范 query 用 `HttpUriEncode::BuildCanonicalQuery(params)`；解码用 `HttpUriEncode::Decode`。
- `SetTimeout` 是**唯一的总超时**：连接、TLS 握手、等待响应共享同一份剩余预算。超时只由它负责，**不要对 `Request` 返回的 `CoTask` 再调 `SetTimeout`**：任务级超时用 `ForceAwake` 打断协程，会与 Http 的等待/回收流程冲突（组件检测到会告警并忽略）。

### 2.2 必须 co_await（不支持即发即弃）

```cpp
auto res = co_await client->Request(KERNEL_NS::HttpPost::NewThreadLocal_HttpPost("/post"));
```

`CoTask` 默认在 initial suspend 挂起，协程体要等 `co_await` 才执行。因此**不能丢弃 `Request` 的返回值**：丢弃后请求不会发出，协程帧与其持有的请求对象会泄漏。超时也依赖协程体内的 `TimeWait`，丢弃后不存在任何客户端侧截止时间。

需要"发出去不管结果"的场景请自行 `co_await` 后忽略结果，或把请求包进一个 `PostCaller` 里执行。

程序退出前仍应调用 `Shutdown()`，让在途请求按关闭流程结束。

### 2.3 重定向、gzip、multipart 与 TLS 上下文

- **重定向**：自动跟随 301/302/303/307/308，最多 5 次；301/302/303 改为 GET（HEAD 保留），307/308 保留方法与 body；`Location` 支持绝对 URL、`/path`、相对路径。
- **gzip**：请求默认带 `Accept-Encoding: gzip`；响应 `Content-Encoding: gzip` 自动解压（`3rd/miniz`，手工跳过 gzip 头/trailer）。不支持 `br`（无依赖），也不支持多 member 拼接。
- **multipart/form-data**：`HttpRequest::AddFormFile(field, fileName, contentType, data)` 构造上传体（首次调用生成 boundary 并设置 `Content-Type`）；普通字段仍可用 `AddParam`（会一起进 multipart）。服务端解析 multipart 未提供。
- **TLS 上下文按需创建**：base URL 为 `http://` 时，请求 `https://` URL（或跟随 http→https 重定向）会在 owner poller 上按需创建客户端 TLS 上下文并下发到 bridge。

### 2.4 HTTPS 与域名解析

```cpp
// 默认校验证书与主机名, 使用系统默认 CA
client->SetTlsVerifyPeer(true);
// 自签证书测试: 指定 CA
client->SetTlsVerifyPeer(true, "test-ca.pem");
// 仅测试环境: 关闭校验
client->SetTlsVerifyPeer(false);
```

- 需在 `Init()` 前设置；base 是 https 时 `Init()` 创建 TLS 上下文，base 是 http 时首次遇到 https 请求再按需创建。
- **默认信任库是内置的 Mozilla CA bundle**（`Impl/HttpCaBundle.h`，来自 `curl.se/ca/cacert.pem`），部署不需要额外证书文件；`SetTlsVerifyPeer(true, caFile)` 可指定自签/企业代理/内网 CA 文件覆盖。
- 域名解析默认「优先 IPv4，解析不到回退 IPv6」；`SetIpv4Only(true)` 只走 IPv4，`SetIpv4Only(false)` 恢复默认；更细粒度用 `SetIpPreference(AddrIpConfig::Ipv6Only / Ipv4First / Ipv6First)`。
- IPv6 字面量用方括号：`http://[::1]:18080`，`Host` 头会自动补方括号。

## 3. 服务器

### 3.1 初始化、多监听与协程路由

```cpp
auto *server = KERNEL_NS::HttpServerFactory().Create()->CastTo<KERNEL_NS::IHttpServer>();
server->SetPollerMgr(pollerMgr);      // 必须在 Init 之前
server->SetPoller(ownerPoller);       // 必须在 Init 之前
server->SetTlsCert("server.crt", "server.key");   // 需要 HTTPS 时必须, 纯 HTTP 可不设

server->Get("/hello", [](KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
{
    res->SetHeader("Content-Type", "text/plain; charset=utf-8");
    res->SetBody("hello");
    co_return;
});

server->Post("/echo", [](KERNEL_NS::HttpRequest *req, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
{
    res->SetBody(req->GetBody());
    co_return;
});

if(server->Init() != Status::Success || server->Start() != Status::Success)
    return;

auto listen1 = co_await server->AddListen("http://127.0.0.1:18080");
auto listen2 = co_await server->AddListen("https://127.0.0.1:18443");
```

- 组件必须 `Init()/Start()` 后才能 `AddListen`。
- 监听 URL 不允许域名、路径或 Query；例如 `http://0.0.0.0:18080`。
- 路由是 `method + path` 精确匹配；未匹配走 `SetNotFoundHandler`，默认 404。
- 每个 Session 有 FIFO 队列（上限 `MAX_REQUEST_QUEUE_SIZE_PER_SESSION`），前一个 handler 完成并投递响应后才处理下一个请求，防止 pipelined 响应乱序。
- handler 内的 `req`、`res` 由组件持有，禁止在 handler 返回后继续保存或使用。
- 无证书时只能监听 `http://`；监听 `https://` 会返回 `Status::Http_HaveNoTlsContexts`。
- 服务端容量与超时：`SetMaxSessionCount(n)`（0=不限，超限新连接直接关闭）、`SetIdleTimeout(ms)`（keep-alive 空闲回收，默认 75s）、`SetHandlerTimeout(ms)`（0=关闭，超时回 504 并关会话，handler 协程无法强杀、结果丢弃）。
- 路由：精确匹配 + 以 `*` 结尾的前缀路由（如 `/static/*`）；路径存在但方法不匹配返回 405 + `Allow`。请求路径在解析时做 percent-decode（不把 `%2F` 解成分隔符）、折叠 `./..` 与 `//`，越出根返回 400。
- 流式响应：`res->SetChunked(true); res->SetBodyStream(producer)`（`producer` 每次产出一块，空块结束），组件按 chunked 分块发送；无背压控制。
- gzip 请求体：服务端对 `Content-Encoding: gzip` 的请求体自动解压（解压上限 = `maxBodyBytes`）。

### 3.2 关闭与退出契约

```cpp
server->Shutdown();                       // 幂等、非阻塞, 只发起关闭
while(!server->IsReadyExit())             // 必须等在 owner poller 上轮询
    co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(1));
server->Release();                        // 此时才能释放
```

`IsReadyExit()` 为真的条件（严格口径）：

1. 已调用过 `Shutdown()`；
2. `_sessions`（已接受连接）、监听 Session、未决监听全部为空；
3. 没有正在执行的路由 handler 协程；
4. 底层 bridge 里不再有存活会话。

注意：

- `Shutdown()` 只发起关闭，`_sessions` 的摘除由 `SESSION_WILL_DESTROY` 事件驱动。
- 优雅关闭会等待 Session 可发送数据排空，最长 `_closeMaxWaitMs`（默认 120 秒，测试可用 `SetGracefulCloseTimingForTest` 调整），期间 `IsReadyExit()` 为 false。
- 未等 `IsReadyExit()` 就 `Release()` 会让仍在 I/O 线程上的会话访问已释放的 server/bridge/TLS 上下文（析构里只会打 WARN 并兜底 `Shutdown`，不会等待）。

## 4. 所有权与弃用说明

- `AddListen` 返回 `HttpListenResult`（传输/监听错误码 + 监听 Session Id 列表）；同样必须 `co_await`。
- `HttpResult` 是值对象，响应保存在 `_response` 中，协程返回后可安全使用。
- 配置接口（路由、TLS、Body 上限、基础 URL、超时）应在首次请求/监听前完成，不要运行中并发修改。
- `Request` / `AddListen` 都是惰性协程，必须 `co_await`；丢弃返回值请求不会发出（见 §2.2）。
- **客户端关闭与释放**：
  1. `Shutdown()` 完成在途请求、清空 bridge 上的所有回调（回调都捕获了 client），并对所有 Session 做**优雅关闭**（请求不一定已全部发出，要等可发送数据排空；最长 `_closeMaxWaitMs`）。
  2. `~HttpClient` 不阻塞释放 bridge 与 TLS 上下文：它们在 owner poller 上由一个周期 `LibTimer` 轮询释放，条件是**所有 Session 已销毁且所有请求驱动协程已退出**（会话关闭是投递到 I/O poller 异步完成的）；最长等待 `_closeMaxWaitMs`，超时仍未清空会打 ERROR 后强制释放。
  3. 因此 `~HttpClient` 返回时网络资源可能还在延迟释放中，但不会再回调已释放的 client；`Shutdown()` 仍然是推荐的显式关闭入口。

## 5. 工厂与宿主组件

简单场景可直接 `HttpServerFactory().Create()` / `HttpClientFactory::Create(...)`。需要接入 `CompHostObject` 时注册工厂：

```cpp
void MyHost::OnRegisterComps()
{
    RegisterComp<KERNEL_NS::HttpServerFactory>();
    // 或 RegisterComp<KERNEL_NS::HttpClientFactory>();
}
```

然后按接口获取 `IHttpServer` / `IHttpClient`，并在 owner Poller 上完成 `SetPoller/SetPollerMgr` 与 `Init`。

## 6. 当前边界

- 客户端内置 keep-alive 连接池（按 `scheme://host:port`，默认空闲 55s、单主机 8 个），支持串行复用；**不支持 HTTP pipelining**（同一连接同时只能有一个在途请求）。
- gzip 解压是单 member 手工实现：不校验 CRC/ISIZE，不支持多 member 拼接与尾部垃圾；服务端解压有 `maxBodyBytes` 上限。
- 不支持即发即弃：`Request`/`AddListen` 必须 `co_await`（惰性协程，丢弃返回值不会执行）。
- 不支持 HTTP/2、HTTP/3、WebSocket、代理、mTLS、`br` 压缩；multipart 仅客户端构造、服务端不解析。
- 支持接收 chunked；发送既支持整包 `SetChunked(true)`，也支持流式 `SetBodyStream`（无背压）；客户端接收仍是整包缓冲。
- 报文默认上限：Header 64KB、Body 16MB（`SetMaxBodyBytes` 可调）。
- Header 名/值与响应状态短语会剥离 `\r`/`\n`，避免报文拆分注入。
- **服务端读超时**：每个服务端会话有一个 `LibTimer`，按"两个阶段"给空闲上限——header 阶段 `READ_HEADER_TIMEOUT_MS`（默认 10s），body 阶段 `READ_BODY_TIMEOUT_MS`（默认 60s，每次收到数据重新计时）。**报文收全后停止计时**，所以不会打断慢 handler，空闲 keep-alive 也不计时；超时（连上不发数据、半包 header/body、TLS 握手不推进）投递 `PostCloseSession` 关会话。可用 `SetReadTimeout(headerMs, bodyMs)` 调整（0 = 关闭对应阶段，只影响之后建立的会话）。客户端不启用该定时器，响应等待由 `Request` 的总超时负责。
- 请求侧硬化：HTTP/1.1 缺 `Host` 直接拒绝；重复的 `Content-Length`/`Transfer-Encoding` 直接拒绝（请求走私）；absolute-form 请求行（`GET http://host/path`）只取 path/query 做路由。明文解析失败时会**尽力**回 `400 Bad Request`（body 超限回 `413 Payload Too Large`），随后关闭连接；TLS 会话不在错误路径上再写响应。
- 域名解析默认 IPv4 优先、解析不到回退 IPv6（`SetIpPreference`/`SetIpv4Only` 可改）；监听地址必须是 IP 字面量，不支持 IPv6 zone id。
- 本组件不抛业务异常，错误通过 `Status` 与结果对象返回。

## 7. API 速查

### 7.1 IHttpClient

| 方法 | 说明 |
|---|---|
| `HttpClientFactory::Create(IPollerMgr*, baseUrl)` | 创建客户端；`baseUrl` 决定默认 scheme/host/port |
| `SetTimeout(TimeSlice)` | **唯一总超时**：连接/TLS/等响应共享剩余预算（默认 30s） |
| `SetTlsVerifyPeer(bool verify, caFile = "")` | 校验开关；`caFile` 空则用内置 Mozilla CA，非空用指定文件 |
| `SetIpPreference(Int32)` / `SetIpv4Only(bool)` | 解析策略（默认 IPv4 优先、回退 IPv6） |
| `SetMaxBodyBytes(UInt64)` | 响应体上限（默认 16MB） |
| `SetKeepAlivePool(bool)` / `SetPoolIdleTimeout(ms)` / `SetPoolMaxIdlePerHost(n)` | 连接池：开关 / 空闲回收（默认 55s）/ 单主机空闲上限（默认 8） |
| `GetPooledSessionCountForTest()` / `GetReusedSessionCountForTest()` | 观测：池内空闲会话数、复用次数 |
| `Init()` / `Shutdown()` / `Release()` | 生命周期；`Init` 幂等；`Shutdown` 优雅关闭并清回调（含关闭池内会话） |
| `co_await Request(HttpRequest*)` | 发起并等待；**不要对返回的 CoTask 再 `SetTimeout`** |

### 7.2 IHttpServer

| 方法 | 说明 |
|---|---|
| `HttpServerFactory().Create()->CastTo<IHttpServer>()` | 创建服务端 |
| `SetPollerMgr(IPollerMgr*)` / `SetPoller(Poller*)` | 必须在 `Init()` 前 |
| `SetTlsCert(certFile, keyFile)` | 需要 HTTPS 时设置（PEM） |
| `co_await AddListen(url)` | 多地址/多端口监听，URL 不允许域名与 path |
| `Get/Post/Put/Patch/Delete(path, lambda)` | 精确路由；`path` 以 `*` 结尾为前缀路由 |
| `SetNotFoundHandler(lambda)` | 兜底 404 |
| `SetMaxBodyBytes(UInt64)` / `SetReadTimeout(headerMs, bodyMs)` | 报文上限 / 分阶段读超时（0=关闭） |
| `SetMaxSessionCount(n)` | 会话上限（0=不限，超限新连接直接关闭） |
| `SetIdleTimeout(ms)` | keep-alive 空闲回收（默认 75s，0=不限） |
| `SetHandlerTimeout(ms)` | handler 超时回 504 并关会话（0=关闭；handler 协程无法强杀） |
| `Shutdown()` + 轮询 `IsReadyExit()` + `Release()` | **退出契约**，见 §3.2 |

### 7.3 消息对象

| 方法 | 说明 |
|---|---|
| `HttpRequest::AddParam(k, v)` | GET→query（form 编码，空格为 `+`）；POST→urlencoded body |
| `HttpRequest::AddFormFile(field, fileName, contentType, data)` | multipart/form-data 上传 |
| `HttpRequest::SetPath/SetQuery/SetHeader/SetBody` | 签名类接口建议用 `SetQuery` 传已编码串 |
| `HttpRequest::AddQueryParamRfc3986(k, v)` | RFC3986 编码后追加 query（空格 `%20`，签名场景用这个） |
| `HttpUriEncode::Encode/Decode/BuildCanonicalQuery` | 编码/解码/规范 query 拼接工具 |
| `HttpResponse::SetStatusCode/SetReason/SetHeader/SetBody` | 响应组装 |
| `HttpResponse::SetChunked(true)` | 整包 chunked |
| `HttpResponse::SetBodyStream(producer)` | 流式 chunked（`IDelegate<Int32, LibString&>`，空块结束，无背压） |
| `HttpResponse::SetSuppressBody` | HEAD 响应由框架自动设置 |

## 8. 测试与验证

### 8.1 怎么跑

```bash
# 一键（构建 kernel + testsuit，再跑 HTTP 回归；日志 output\build*.log / test.log）
build_check.bat

# 手动（路径按本机 VS 安装调整）
cd build/vs2022
"C:/Program Files/Microsoft Visual Studio/2022/Community/MSBuild/Current/Bin/MSBuild.exe" CrystalKernel.vcxproj -p:Configuration=Debug -p:Platform=x64 -m
"C:/Program Files/Microsoft Visual Studio/2022/Community/MSBuild/Current/Bin/MSBuild.exe" testsuit.vcxproj -p:Configuration=Debug -p:Platform=x64 -m
cd ../../output/vs2022/build
testsuit_debug.exe --http-only
```

- `--http-only`：只跳过后面的 `TestService`，HTTP 用例本身总会执行；不带参数会继续跑服务测试。
- 通过标准：`========== OptionComp/Http test end, fail:0 ==========`；单条失败打印 `[FAIL] 用例名`。
- 用例代码：`testsuit/testsuit/testinst/TestHttp.cpp`（`RunNetworkTests` 串行编排，`CheckTrue` 断言）。

### 8.2 用例与特性对照（共 75 条断言，全绿）

| 分组 | 代表用例 |
|---|---|
| 解析器/分帧 | `parser byte-by-byte chunked`、`parser chunked body and trailer`、`parser sticky first/second request`、`parser eof body *`、`parser header limit`、`parser chunk size overflow` |
| 报文安全 | `header crlf injection stripped`、`parser requires host for http1.1`、`parser rejects duplicate content-length`、`parser absolute-form target path`、`chunked response has no content-length` |
| 请求/响应 | `coroutine http get`、`coroutine http post form encoding`、`coroutine http post raw body`、`http chunked response`、`http status differs from transport error`、`response framing keeps single content-length` |
| 路由 | `server multiple http listeners`、`path exists but method not allowed returns 405`、`request path normalized before routing` |
| 超时/回收 | `server read timeout closes half-received request`、`malformed request gets 400 before close`、`oversized body gets 413 before close`、`request total timeout`、`request after caller timeout keeps independent CoLocker pending` |
| TLS/HTTPS | `https generate self-signed certificate`、`https untrusted certificate wakes handshake waiter`、`https trusted CA and hostname verification`、`https url on http base creates tls context on demand`、`shared stack isolates concurrent http and https sessions` |
| 客户端能力 | `client follows 302 redirect`、`client gunzip response body`、`client receives chunked stream response`、`client builds multipart form data`、`server inflates gzip request body` |
| 并发/压力 | `concurrent short-connection requests`、`client create/destroy stress keeps requests working` |
| 容量/超时策略 | `prefix route matches longest prefix`、`307 redirect keeps post body`、`server idle timeout closes keep-alive session`、`max session count rejects extra session`、`handler timeout returns 504` |
| 健壮性 | `tls malformed request gets 400 before close`、`pool idle timeout closes session`、`keep-alive reuses pooled session`、`inflight request times out before destroy`、`client destroyed during inflight request keeps others working` |
| 退出契约 | `large response started before service shutdown`、`server ready exit after all sessions closed`、`network tests completed before timeout` |

### 8.3 加新用例

1. 在 `RunNetworkTests` 里按现有风格加块：`co_await client->Request(...)` + `CheckTrue(cond, "用例名")`；
2. 畸形报文/超时类参考 `server read timeout`、`malformed request gets 400` 两段（带 `SO_RCVTIMEO` 的 recv 循环）；
3. 新路由加在 `server->Init()` 之前的注册区。

## 9. 错误语义

- **不抛异常**：失败经 `Int32` / `HttpResult::_errCode` 返回，值为 `Status::Http_*`。
- **传输成功 ≠ HTTP 成功**：`_errCode == Success` 且 `_hasResponse` 时还要看 `GetStatusCode()`（404/500 也是"传输成功"）。
- 常见错误码：`Http_BadUrl`、`Http_ConnectFail`、`Http_TlsFail`、`Http_SessionClosed`、`Http_HaveNoTlsContexts`、`Http_BadMessage`、`Http_BodyTooLarge`、`Http_HeaderTooLarge`、`Http_UnsupportedBody`、`CoTaskTimeout`（总超时）。
- 服务端 handler 超时：客户端收到 `504`，handler 结果被丢弃。

## 10. 对接外部平台注意

- **签名编码**：`AddParam` 走 form 编码（空格 `+`），腾讯/字节等签名要求 `%20` → 用 `AddQueryParamRfc3986`/`HttpUriEncode`。
- **性能**：连接池已内置（默认开），高频验票/token 校验会复用 TCP+TLS；如需更高并发再考虑多连接/异步批量。
- **HTTP/2 不支持**：APNs 不能用；Google/字节的 REST 一般可回退 1.1。
- **大文件**：客户端整包缓冲，默认 16MB；CDN/热更下载请用专用下载器。
- **mTLS / 代理**：未支持，需网关侧处理。

测试入口：`testsuit/testsuit/testinst/TestHttp.cpp`；Windows 构建后在输出目录执行 `testsuit_debug.exe --http-only`。
