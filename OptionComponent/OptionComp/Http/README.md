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
- **keep-alive 连接池（默认开启）**：同一 `scheme://host:port` 复用 TCP/TLS 会话，免重复握手；`SetKeepAlivePool(false)` 关闭（同时清空池），`SetPoolIdleTimeout(ms)`（默认 55s，**运行时修改立即重建清理定时器**），`SetPoolMaxIdlePerHost(n)`（默认 8）；`Shutdown` 关闭所有池内会话。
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

- **重定向**：自动跟随 301/302/303/307/308，最多 5 次（**默认拦截 https→http 降级**，`SetAllowHttpsToHttpDowngrade(true)` 放行）；303 改 GET（HEAD 保持），301/302 的非 GET/HEAD 改 GET，307/308 保留方法与 body；`Location` 支持绝对 URL、`/path`、相对路径、协议相对 `//host/path`（按当前 scheme 补全）、query-only `?k=v`（保留当前路径）并会剥离 `#fragment`；form 重定向/重试会保留 `Content-Type`；**复制非逐跳请求头**（跨源不携带 `Authorization`/`Cookie`，同源 = scheme+host+port 全等）；**307/308 保留自动构造的 form/multipart body**（重试同样保留）。池内会话失效（服务端刚好关闭）时自动换新连接重试一次。
- **gzip**：请求默认带 `Accept-Encoding: gzip`；响应 `Content-Encoding: gzip` 自动解压。公共实现 `Impl/HttpGzip.h`（`3rd/miniz`）：支持**多 member 拼接**、逐成员校验 **CRC32/ISIZE**、容忍 0 填充、解压超限中止（防 zip bomb）。不支持 `br`（无依赖）。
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
- 服务端容量与超时：`SetMaxSessionCount(n)`（0=不限，超限新连接直接关闭）、`SetIdleTimeout(ms)`（keep-alive 空闲回收，默认 75s，**只影响之后建立的会话**）、`SetHandlerTimeout(ms)`（0=关闭，超时回 504 并关会话，handler 协程无法强杀、结果丢弃；每请求即时生效）。`SetReadTimeout` 同样只影响新会话。
- 路由：精确匹配 + 以 `*` 结尾的前缀路由（如 `/static/*`）；路径存在但方法不匹配返回 405 + `Allow`。请求路径在解析时做 percent-decode（不把 `%2F` 解成分隔符）、折叠 `./..` 与 `//`，越出根返回 400。
- 流式响应：`res->SetChunked(true); res->SetBodyStream(producer)`（`producer` 每次产出一块，空块结束），组件按 chunked 分块发送；无背压控制。
- gzip 请求体：服务端对 `Content-Encoding: gzip` 的请求体自动解压（解压上限 = `maxBodyBytes`）；响应自动压缩用 `SetResponseGzipMinBytes`（默认关）。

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
- gzip 由 `HttpGzip` 统一实现：多 member/CRC/ISIZE 已校验，客户端与服务端解压都有 `maxBodyBytes` 上限；空 body 视为空；`br` 不支持；成员间非 0 尾部垃圾会被判为坏包。
- 不支持即发即弃：`Request`/`AddListen` 必须 `co_await`（惰性协程，丢弃返回值不会执行）。
- 不支持 HTTP/2、HTTP/3、WebSocket、代理、mTLS、`br` 压缩。
- multipart：客户端 `AddFormFile` 构造，服务端 `HttpRequest::ParseMultipart` 解析（字段/附件，均整包进内存）；`Content-Disposition` 参数按 `;` 分段（**引号内的 `;` 不切分**）精确匹配（`name`/`filename`/`filename*`，`filename*` 走 RFC5987 百分号解码）。
- 解析失败按错误码回响应：`400 Bad Request`（格式错误/不支持的方法）、`413 Payload Too Large`（body 超限）、`431 Request Header Fields Too Large`（header 超限）；依赖"先发后关"的 I/O 投递顺序（已有裸 socket/裸 TLS 回归），**没有显式 flush 保证**。
- 路径规范化会拒绝 `%00` 与控制字符（`<0x20`/`0x7f`），避免日志截断与比较异常。
- 支持接收 chunked；发送既支持整包 `SetChunked(true)`，也支持流式 `SetBodyStream`（无背压）；客户端接收仍是整包缓冲。
- 报文默认上限：Header 64KB、Body 16MB（`SetMaxBodyBytes` 可调）。
- Header 名/值与响应状态短语会剥离 `\r`/`\n`，避免报文拆分注入。
- 响应 `Content-Length` 一律按实际 body 长度重算：handler 设错会 `CLOG_WARN` 并纠正；`204/304` 不发送 body 与 `Content-Length`；`HEAD` 不发送 body 但保留 body 长度的 `Content-Length`。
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
| `SetMaxBodyBytes(UInt64)` | 响应体上限（默认 16MB）；运行时改 gzip 立即生效、解析器只影响新会话 |
| `SetJsonPreParse(bool, UInt64)` | JSON 参数预解析开关与体积阈值（默认 true / 256KB；关闭或超阈值时业务首次 `GetParam` 惰性解析） |
| `SetKeepAlivePool(bool)` / `SetPoolIdleTimeout(ms)` / `SetPoolMaxIdlePerHost(n)` | 连接池：开关 / 空闲回收（默认 55s，运行时生效）/ 单主机空闲上限（默认 8） |
| `SetAllowHttpsToHttpDowngrade(bool)` | 是否允许重定向把 https 降级为 http（默认 false，返回 `Http_BadUrl`） |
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
| `SetJsonPreParse(bool, UInt64)` | JSON 请求体参数预解析开关与体积阈值（默认 true / 256KB；超限时业务首次 `GetParam` 惰性解析） |
| `SetMaxSessionCount(n)` | 会话上限（0=不限，超限新连接直接关闭） |
| `SetIdleTimeout(ms)` | keep-alive 空闲回收（默认 75s，0=不限） |
| `SetHandlerTimeout(ms)` | handler 超时回 504 并关会话（0=关闭；handler 协程无法强杀） |
| `SetResponseGzipMinBytes(n)` | 响应 body ≥ n 且客户端接受 gzip 时自动压缩（0=关闭，默认关） |
| `Shutdown()` + 轮询 `IsReadyExit()` + `Release()` | **退出契约**，见 §3.2 |

### 7.3 消息对象

| 方法 | 说明 |
|---|---|
| `HttpRequest::AddParam(k, v)` | GET→query（form 编码，空格为 `+`）；POST→urlencoded body |
| `HttpRequest::AddFormFile(field, fileName, contentType, data)` | multipart/form-data 上传 |
| `HttpRequest::ParseMultipart(parts)` | 服务端解析 multipart（`FormPart{_name,_fileName,_contentType,_data}`） |
| `HttpMessage::GetParam(key)` / `HasParam` / `GetParams()`（`HttpRequest` 与 `HttpResponse` 通用） | 统一参数读取（已解码）；请求 = query + urlencoded 表单体 + multipart 普通字段 + JSON 顶层字段 + 本地 `AddParam`，响应 = urlencoded 表单体或 JSON 顶层字段；未找到返回 NULL。**收发双向均在 I/O 线程收包完成（含 gzip 解压）后预解析并缓存，业务线程只查缓存**；原始串仍可用 `GetQuery()/GetBody()/ParseMultipart()`。细则见 §7.4 |
| `HttpRequest::SetPath/SetQuery/SetHeader/SetBody` | 签名类接口建议用 `SetQuery` 传已编码串 |
| `HttpRequest::AddQueryParamRfc3986(k, v)` | RFC3986 编码后追加 query（空格 `%20`，签名场景用这个） |
| `HttpUriEncode::Encode/Decode/BuildCanonicalQuery` | 编码/解码/规范 query 拼接工具 |
| `HttpResponse::SetStatusCode/SetReason/SetHeader/SetBody` | 响应组装 |
| `HttpResponse::SetChunked(true)` | 整包 chunked |
| `HttpResponse::SetBodyStream(producer)` | 流式 chunked（`IDelegate<Int32, LibString&>`，空块结束，无背压） |
| `HttpResponse::SetSuppressBody` | HEAD 响应由框架自动设置 |

### 7.4 参数读取细则（GetParam / JSON / 多值）

**合并来源与优先级**（后写入覆盖先写入的同名键）：
- `HttpRequest`：本地 `AddParam` → URL query → body（urlencoded 表单 / multipart 普通字段 / JSON 顶层字段）
- `HttpResponse`：urlencoded 表单体 / JSON 顶层字段

**同键重复规则**：
- 同一来源内（如 `?a=1&a=2`、表单 `a=1&a=2`）**首现优先**（`emplace`，取 `1`）；
- 不同来源之间：**body 覆盖 query**（请求 `?a=1` + JSON `{"a":2}` → 取 `2`）；
- JSON 对象内重复键：由 `nlohmann::json` 决定，保留最后一个；
- 客户端本地 `AddParam` 与 `AddQueryParamRfc3986` 混用同一 key 时：发送前 `GetParam` 看到本地值，服务端看到 URL query 里的值（避免同键混用）。

**`GetParams()` 返回引用**：指向请求/响应内部的缓存 map；若之后又修改了该消息（`SetHeader/SetBody/AppendBody/RemoveHeader/SetQuery/AddParam/ClearParams/AddFormFile` 等），缓存会被清空重建，旧引用失效，需重新调用获取。

**JSON 文本规则**（`nlohmann::json::parse`，仅在 I/O 线程预解析或首次 `GetParam` 时执行一次）：
- 只解析**顶层对象/数组**；嵌套对象、数组以 compact JSON 文本作为值（如 `{"a":1}`、`[1,2]`，业务可再 `parse` 该字符串）；
- 字符串原样（UTF-8）；数字/布尔按 JSON 文本（`42`、`1.5`、`true`）；`null` → 文本 `"null"`；
- 顶层数组用下标键 `"0"`、`"1"`…；
- 嵌套深度 > 64、非对象/数组、解析失败：不产生参数（不修改参数表），`GetBody()` 仍可读；
- 识别条件：`Content-Type` 含 `json`（`application/json`、`text/json`、`*+json`），或空 `Content-Type` 且 body 跳过前导空白以 `{`/`[` 开头；空 `Content-Type` 且含 `=` 才按 urlencoded 兜底。

**`SetJsonPreParse(bool enabled, UInt64 maxJsonBytes)`**（client/server，默认 `true`、256KB）：
- 仅约束 **JSON body**；表单/query/multipart 仍照常预解析；
- `enabled=false` 或 JSON body 大于 `maxJsonBytes` → 跳过 I/O 线程预解析，业务首次 `GetParam` 时在**调用线程**惰性解析（结果不变，只改变解析所在线程）；
- 运行时修改经 bridge 透传到协议栈，对已有会话生效。

**`SetMaxBodyBytes(UInt64)`**（默认 16MB）：
- **gzip 解压上限**读取协议栈当前值 → 运行时修改立即生效（含已有会话）；
- **解析器 body 上限**在会话创建时捕获 → 只影响之后建立的会话（与 `SetReadTimeout` 的"只影响新会话"一致）。

**多值 header 限制**：header 容器是 `std::map<name, value>`（单值），同名 header（多个 `Set-Cookie`、多个 `WWW-Authenticate`、多段 `Link`）在解析时后者覆盖前者，发送时 `SetHeader` 也只能设一个；无 `AddHeader/GetHeaderAll`、无 Cookie jar。不影响以 JSON/表单 + Authorization 为主的服务器 API；如涉及网页登录/收银台/多 Cookie 会话需另行扩展（见 §12.2）。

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

### 8.2 用例与特性对照（共 139 条断言，全绿）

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
| 参数编码 | `params demo get query string`、`params demo post form body`、`params demo post json with rfc3986 query`、`params api get param`、`params api post form param`、`params api ignores json body`、`params api multipart field`、`response params from form body`、`response params after gzip decompress`、`params api parses json body`、`request params from json body`、`response params from json body`、`response json depth limit rejects`、`params api multipart with large file`、`json preparse disabled still parses lazily`、`json preparse threshold falls back to lazy` |
| 重定向 body/解析边界 | `307 redirect keeps form post body`、`307 redirect keeps multipart body`、`pool retry keeps form post body`、`parser rejects percent-encoded nul path`、`multipart parses name/filename order and filename star`、`oversized header gets 431`、`307 redirect keeps form content type`、`scheme relative redirect resolved as absolute`、`empty gzip body treated as empty`、`multipart quoted semicolon in name`、`redirect strips fragment`、`redirect query only keeps path`、`partial response and rst reports error promptly` |
| 裸 socket/协议边界 | `parser options asterisk form`（`OPTIONS *`→`/*`）、`parser http1.0 keep-alive semantics`、`parser thousand small headers`、`connect method rejected with 400`、`trace method rejected with 400`、`oversized header gets 400` |
| 容量/证书/版本 | `large streaming response delivered`（4MB/64 块）、`128 concurrent requests succeed`（两波 64）、`partial response and rst reports error`、`expired certificate rejected`、`tls negotiated version observable:0x304` |
| 压力/边界 | `303 redirect keeps head method`、`redirect stops after 5 follows`、`options on existing path returns 405 with allow`、`pool max idle 0 closes session after response`、`concurrent requests on same client`、`oversized response rejected err:6301`、`dns failure reports error`、`tls handshake against plain http fails` |
| 池/重定向/表单 | `runtime pool idle timeout takes effect`、`https to http downgrade blocked by default`、`https to http downgrade allowed when enabled`、`server parses multipart form data` |
| gzip | `gzip multi member response decoded`、`gzip corrupted response rejected`、`server auto gzip response compressed and client decodes`、`server skips auto gzip when accept-encoding q=0` |
| 协议边界 | `parser expect 100-continue waits body`、`parser expect 100-continue body completes`、`parser chunk extension accepted`、`response content-length recomputed from body`、`head response keeps content-length of body`、`204 response has no body and no content-length`、`304 response has no body` |
| 健壮性 | `tls malformed request gets 400 before close`、`pool idle timeout closes session`、`keep-alive reuses pooled session`、`inflight request times out before destroy`、`client destroyed during inflight request keeps others working`、`redirect keeps authorization header`、`303 redirect downgrades to get`、`gzip response over max body rejected`、`requests survive server closing pooled session` |
| 退出契约 | `large response started before service shutdown`、`server ready exit after all sessions closed`、`network tests completed before timeout` |

### 8.3 加新用例

1. 在 `RunNetworkTests` 里按现有风格加块：`co_await client->Request(...)` + `CheckTrue(cond, "用例名")`；
2. 畸形报文/超时类参考 `server read timeout`、`malformed request gets 400` 两段（带 `SO_RCVTIMEO` 的 recv 循环）；
3. 新路由加在 `server->Init()` 之前的注册区。

## 9. 错误语义

- **不抛异常**：失败经 `Int32` / `HttpResult::_errCode` 返回，值为 `Status::Http_*`。
- **传输成功 ≠ HTTP 成功**：`_errCode == Success` 且 `_hasResponse` 时还要看 `GetStatusCode()`（404/500 也是"传输成功"）。
- 会话关闭时解析/超限错误会**透传具体错误码**（如响应超 `maxBodyBytes` 得到 `Http_BodyTooLarge`），只有内核未给具体码时才回落为 `Http_SessionClosed`。
- 传输层错误码全表（`kernel/common/status.h`）：

| 错误码 | 值 | 含义 / 处理 |
|---|---|---|
| `Http_HeaderTooLarge` | 6300 | header 超过 64KB，连接会被关 |
| `Http_BodyTooLarge` | 6301 | body 超过 `SetMaxBodyBytes`；gzip 解压超限也用它 |
| `Http_BadMessage` | 6302 | 报文格式错误（含解析失败、缺 Host、重复 CL/TE） |
| `Http_UnsupportedBody` | 6303 | 响应既无 CL 也非 chunked |
| `Http_TlsFail` | 6304 | TLS 握手/校验失败 |
| `Http_BadUrl` | 6305 | URL 不合法/基础 URL 未配置 |
| `Http_ConnectFail` | 6306 | TCP 连接失败 |
| `Http_SessionClosed` | 6307 | 会话关闭/请求未完成；池复用失效时组件会先重试一次 |
| `Http_HaveNoTlsContexts` | 6308 | 旧版本 https 无 TLS 上下文（现已按需创建） |
| `CoTaskTimeout` | 0x28 | 总超时（`SetTimeout` 预算耗尽） |

- 常见错误码：`Http_BadUrl`、`Http_ConnectFail`、`Http_TlsFail`、`Http_SessionClosed`、`Http_HaveNoTlsContexts`、`Http_BadMessage`、`Http_BodyTooLarge`、`Http_HeaderTooLarge`、`Http_UnsupportedBody`、`CoTaskTimeout`（总超时）。
- 服务端 handler 超时：客户端收到 `504`，handler 结果被丢弃。

## 10. 对接外部平台注意

- **签名编码**：`AddParam` 走 form 编码（空格 `+`），腾讯/字节等签名要求 `%20` → 用 `AddQueryParamRfc3986`/`HttpUriEncode`。
- **性能**：连接池已内置（默认开），高频验票/token 校验会复用 TCP+TLS；如需更高并发再考虑多连接/异步批量。
- **HTTP/2 不支持**：APNs 不能用；Google/字节的 REST 一般可回退 1.1。
- **大文件**：客户端整包缓冲，默认 16MB；CDN/热更下载请用专用下载器。
- **mTLS / 代理**：未支持，需网关侧处理。
- **连接池调优**：客户端 `SetPoolIdleTimeout` 应**小于**服务端 keep-alive 空闲（默认 55s < 75s），否则池内连接会被服务端先关（组件会重试一次但浪费一次 RTT）；`SetPoolMaxIdlePerHost` 按并发峰值设，池只缓存空闲会话、不限制在途连接数。

## 11. 最小示例

```cpp
// 服务端
auto *server = KERNEL_NS::HttpServerFactory().Create()->CastTo<KERNEL_NS::IHttpServer>();
server->SetPollerMgr(pollerMgr);
server->SetPoller(poller);
server->Get("/hello", [](KERNEL_NS::HttpRequest *, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
{
    res->SetHeader("Content-Type", "text/plain; charset=utf-8");
    res->SetBody("hello");
    co_return;
});
server->SetMaxSessionCount(1000);      // 可选: 会话上限
server->SetIdleTimeout(75000);         // 可选: keep-alive 空闲
server->SetHandlerTimeout(30000);      // 可选: handler 超时(504)
server->Init(); server->Start();
co_await server->AddListen("http://0.0.0.0:8080");
// 退出: server->Shutdown(); while(!server->IsReadyExit()) co_await CoDelay(20ms); server->Release();

// 客户端
auto client = KERNEL_NS::HttpClientFactory::Create(pollerMgr, "http://127.0.0.1:8080");
client->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(3));
client->SetKeepAlivePool(true);        // 默认开
client->SetPoolIdleTimeout(55000);
client->Init();
auto *req = KERNEL_NS::HttpPost::NewThreadLocal_HttpPost("/echo");
req->AddQueryParamRfc3986("q", "a b"); // 签名场景用 RFC3986(%20)
req->SetBody("payload");
auto res = co_await client->Request(req);
// res._errCode == Status::Success 且 res._hasResponse 时再看 res.GetStatusCode()

// https / 自签 CA
client->SetTlsVerifyPeer(true, "test-ca.pem");   // 空串用内置 Mozilla bundle

// multipart 上传 + 流式响应(服务端)
req->AddFormFile("file", "a.txt", "text/plain", "file-data");
res->SetChunked(true);
res->SetBodyStream(producer);   // IDelegate<Int32, LibString&>, 空块结束（无背压）
```



## 12. 待办与已知限制（Backlog，下一轮处理）

### 12.1 性能（按优先级）

| 优先级 | 项 | 现状/说明 |
|---|---|---|
| ✅ | 解析器去 front-erase（已完成） | `HttpParser` 改为 `_readPos` 读偏移 + 阈值压缩（≥64KB 或过半才 erase），消除 chunked/流水线的 O(n²) |
| ✅ | 接收侧响应移动（已完成） | `HttpResponse::TakeFrom` 接管字段，`Complete` 不再整包拷贝 body |
| ✅ | 发送分两次写（已完成） | `HttpResponse::SerializeHead()` + 重写 `Encode`：head 与 body 分两次写，非 chunked 不再拼整包 |
| ✅ | 读超时续期节流（已完成） | 仅档位变化/首次/距上次续期 ≥timeout/4（≥10ms）时重排定时器 |
| P2 | 服务端 pause/resume 按需 | 每请求 2 次 `_PostToIo`（超时全关时可跳过；同 poller 可直接调用） |
| P2 | 减少每请求字符串构造 | 路由 key `AppendFormat`、池 key、`GetHeader` 的 `StripCrlf+tolower` |

### 12.2 功能

| 项 | 说明 |
|---|---|
| 客户端流式接收 | `IHttpResponseSink` + `Request(req, sink)`；SSE/大导出/下载前提；需空闲读超时，gzip 第一版可回退整包 |
| per-request 超时 | 目前只能整 client `SetTimeout` |
| 流式响应背压 | `SetBodyStream` 无背压，producer 过快会堆发送队列 |
| mTLS | 客户端证书 + 服务端要求客户端证书（B2B 网关） |
| HTTP/2 + ALPN | APNs 前提；需 HPACK/流控，工程量大 |
| 代理 | HTTP 代理 / CONNECT 隧道 |
| `br` 压缩 | 需引入 brotli 依赖（`3rd/` 无产物）；`deflate`（zlib 格式）也未支持 |
| 连接池并发上限 | 池只限制"空闲数"，不限制在途连接 |
| 每 IP 限流 / handler 并发上限 | 仅 `SetMaxSessionCount` |
| 多值 header / Cookie jar | header 为单值 map（多个 `Set-Cookie` 只保留最后一个、无 `AddHeader/GetHeaderAll`）；Cookie 存储/回传需业务自建，影响网页登录/收银台/SSO 类流程 |
| Cookie/认证/重试退避 | 均需业务层自建 |

### 12.3 已知限制（不再视为缺陷）

- 400/413/431 采用"发完即关"，依赖内核 I/O 队列顺序，**无显式 flush 保证**（延迟关闭实测会丢响应，已回滚）。
- multipart 解析与上传均整包进内存；服务端不提供流式落盘。
- TLS1.3 依赖 OpenSSL 协商（无强制版本接口）；`HttpTlsContext::GetLastNegotiatedVersionForTest` 仅用于测试观测。
- 不支持 HTTP pipelining（同连接同时只能一个在途请求）。
- 服务端自动压缩仅状态 200；HEAD 的 CL 为压缩后长度（与 GET 同条件压缩时一致）。
- `HttpUriEncode::Decode` 对非法 `%ZZ` 原样保留（设计选择）。
- 观测接口以 `...ForTest` 命名（`GetPooledSessionCountForTest` 等），未做正式命名。

### 12.4 工程/文档事项

- 提交前确认新文件已跟踪：`OptionComponent/OptionComp/Http/Impl/HttpGzip.h`。
- 缺独立 samples 工程（server/client、自签 TLS、gzip、multipart、流式、池参数）。
- 缺迁移指南（旧 `HttpRuntime` → 当前模型：必须 `co_await`、不要对任务 `SetTimeout`）。
- 缺性能基准（有/无池 QPS、TLS 握手占比、大 body 内存峰值）。
- 测试环境说明：端口 18080/18081/18083/18084/18085/18443、自签/过期证书生成、用例顺序依赖。
- 安全模型应独立成节（已做：Host/CL-TE/CRLF/路径规范化/431；业务侧：鉴权、限流、Cookie）。

测试入口：`testsuit/testsuit/testinst/TestHttp.cpp`；Windows 构建后在输出目录执行 `testsuit_debug.exe --http-only`。
