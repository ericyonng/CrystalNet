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
- `SetTimeout` 是**唯一的总超时**：连接、TLS 握手、等待响应共享同一份剩余预算。超时只由它负责，**不要对 `Request` 返回的 `CoTask` 再调 `SetTimeout`**：任务级超时用 `ForceAwake` 打断协程，会与 Http 的等待/回收流程冲突（组件检测到会告警并忽略）。

### 2.2 必须 co_await（不支持即发即弃）

```cpp
auto res = co_await client->Request(KERNEL_NS::HttpPost::NewThreadLocal_HttpPost("/post"));
```

`CoTask` 默认在 initial suspend 挂起，协程体要等 `co_await` 才执行。因此**不能丢弃 `Request` 的返回值**：丢弃后请求不会发出，协程帧与其持有的请求对象会泄漏。超时也依赖协程体内的 `TimeWait`，丢弃后不存在任何客户端侧截止时间。

需要"发出去不管结果"的场景请自行 `co_await` 后忽略结果，或把请求包进一个 `PostCaller` 里执行。

程序退出前仍应调用 `Shutdown()`，让在途请求按关闭流程结束。

### 2.3 HTTPS 与域名解析

```cpp
// 默认校验证书与主机名, 使用系统默认 CA
client->SetTlsVerifyPeer(true);
// 自签证书测试: 指定 CA
client->SetTlsVerifyPeer(true, "test-ca.pem");
// 仅测试环境: 关闭校验
client->SetTlsVerifyPeer(false);
```

- 需在 `Init()` 前设置；`Init()` 时按基础 URL 的 scheme 决定是否创建 TLS 上下文。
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

- 客户端为每请求一条 TCP/TLS 连接，没有 Keep-Alive 连接池与 HTTP pipelining。
- 不支持即发即弃：`Request`/`AddListen` 必须 `co_await`（惰性协程，丢弃返回值不会执行）。
- 不支持 HTTP/2、HTTP/3、WebSocket、代理、自动重定向、multipart 解析。
- 支持接收 chunked；发送整包 chunked 用 `SetChunked(true)`（此时不会输出 `Content-Length`），暂无流式 chunk 发送 API。
- 报文默认上限：Header 64KB、Body 16MB（`SetMaxBodyBytes` 可调）。
- Header 名/值与响应状态短语会剥离 `\r`/`\n`，避免报文拆分注入。
- **服务端读超时**：每个服务端会话有一个 `LibTimer`，按"两个阶段"给空闲上限——header 阶段 `READ_HEADER_TIMEOUT_MS`（默认 10s），body 阶段 `READ_BODY_TIMEOUT_MS`（默认 60s，每次收到数据重新计时）。**报文收全后停止计时**，所以不会打断慢 handler，空闲 keep-alive 也不计时；超时（连上不发数据、半包 header/body、TLS 握手不推进）投递 `PostCloseSession` 关会话。可用 `SetReadTimeout(headerMs, bodyMs)` 调整（0 = 关闭对应阶段，只影响之后建立的会话）。客户端不启用该定时器，响应等待由 `Request` 的总超时负责。
- 请求侧硬化：HTTP/1.1 缺 `Host` 直接拒绝；重复的 `Content-Length`/`Transfer-Encoding` 直接拒绝（请求走私）；absolute-form 请求行（`GET http://host/path`）只取 path/query 做路由。明文解析失败时会**尽力**回 `400 Bad Request`（body 超限回 `413 Payload Too Large`），随后关闭连接；TLS 会话不在错误路径上再写响应。
- 域名解析默认 IPv4 优先、解析不到回退 IPv6（`SetIpPreference`/`SetIpv4Only` 可改）；监听地址必须是 IP 字面量，不支持 IPv6 zone id。
- 本组件不抛业务异常，错误通过 `Status` 与结果对象返回。

测试入口：`testsuit/testsuit/testinst/TestHttp.cpp`；Windows 构建后在输出目录执行 `testsuit_debug.exe --http-only`。
