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

- Session 创建/销毁公共事件携带 `EventParams::SESSION_BRIDGE`，值为拥有该 Session 的 `ISessionBridge*`。`HttpSessionBridge`、`HttpClient`、`HttpServer` 的监听器必须先比较该指针与自身 bridge，不同立即忽略；同一 Poller 上多个 client/server 不得登记、移除或关闭彼此的会话。新增 Session 事件消费者也必须遵守这一过滤规则。
- 参数预解析是 **I/O 线程职责**：完整报文（含 gzip 解压）在 I/O 线程完成 query/form/multipart/JSON 解析与缓存，业务线程只读结果。禁止以“I/O 线程应空闲”为由把默认预解析迁到业务线程；业务线程要优先处理业务。仅 `SetJsonPreParse(false, ...)` 或 JSON 超过显式阈值时允许业务首次 `GetParam` 惰性解析，非 JSON 参数不享受该例外。预解析必须有 body/JSON 深度等预算，不能在 I/O 线程做无界 CPU/内存工作。
- 服务端自动 gzip 同样在 **I/O 序列化线程**执行：owner 只快照 Accept-Encoding 与阈值；报文解析、解压、压缩和参数预解析都利用多 I/O 线程并行，不占用单线程业务 owner。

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

co_await client->Shutdown();
// Shutdown 返回后才允许 SmartPtr 析构走 Release(); 也可显式 client->Release()
```

- `Request` 调用后立即取得 `req` 所有权，成功/失败/丢弃返回值都不要再用或释放该请求。
- GET 的 `AddParam` 进入 Query；POST/PUT/PATCH 在未设置原始 Body 时按 `application/x-www-form-urlencoded` 编码。原始 Body 与 `AddParam/AddFormFile` 互斥，已有 `Content-Type` 的媒体类型必须与自动生成的 urlencoded/multipart body 一致，冲突时 `Request` 返回 `Status::ParamError`，不会静默丢参数或发送头体不匹配的请求。
- 基础 URL 可带路径：`http://host/api` + `HttpGet("health")` → `/api/health`；`SetPath` 接受完整 `http://`/`https://` URL 覆盖基础 URL，TLS 上下文按首次 https 请求按需创建。完整 URL 自带 query 会与 `SetQuery/AddQueryParamRfc3986` 合并；相对 path 中内嵌的 `?query` 会先拆分再与后续参数合并，避免生成双 `?`。base URL 自带 query 仅在请求 path 为空时沿用，不会自动传播到每个相对请求路径。
- **keep-alive 连接池（默认关闭）**：默认一请求一连接，牺牲 TCP/TLS 握手开销换取最强的请求/响应隔离，避免异常对端的晚到响应污染后续请求。明确信任对端且需要复用时调用 `SetKeepAlivePool(true)`；同一 `scheme://host:port` 可复用 TCP/TLS 会话，`SetKeepAlivePool(false)` 关闭并清空池。`SetPoolIdleTimeout(ms)` 默认 55s（运行时修改立即重建清理定时器，0 表示不做空闲回收）；`SetPoolMaxIdlePerHost(n)` 默认 8，只影响后续归还，不裁剪已有连接。`SetMaxActiveConnectionsPerOrigin(n)` 限制每 origin 活动连接许可（默认 8，0=不限），超额请求按 FIFO 排队并计入 client 总在途上限；许可在请求完成且对应网络 driver 退出后才释放，调用方超时不会提前放大实际建连数。`Shutdown` 关闭所有池内会话，关闭后不会再重建清理定时器。EOF 定界的响应连接不会回池；重复 `Connection` 中任意 `close` 都禁止复用。
- **签名/编码**：`HttpRequest::AddQueryParamRfc3986(k, v)` 追加 RFC3986 编码（空格 `%20`）；需要整串规范 query 用 `HttpUriEncode::BuildCanonicalQuery(params)`；解码用 `HttpUriEncode::Decode`。
- `SetTimeout` 是客户端默认总超时；单请求可用 `HttpRequest::SetTimeoutMs(ms)` 覆盖，同一请求的重定向/重试链共享该总预算。HTTP 会将剩余预算写入 `AddrIpConfig::_totalTimeoutMs`，底层所有候选 IP 与重试共享绝对截止点，晚于截止点的连接成功也会按失败处理。超时只由 HttpClient 负责，**不要对 `Request` 返回的 `CoTask` 再调 `SetTimeout`**：任务级超时用 `ForceAwake` 打断协程，会与 Http 的等待/回收流程冲突（组件检测到会告警并忽略）。底层 `AsyncConnect/AddTcpListen` 尚无独立取消接口，同步 DNS 无法被截止点中断，调用方超时/关闭后，后台协程仍可能要等底层返回才能完全释放。

### 2.2 必须 co_await（不支持即发即弃）

```cpp
auto res = co_await client->Request(KERNEL_NS::HttpPost::NewThreadLocal_HttpPost("/post"));
```

`CoTask` 默认在 initial suspend 挂起，协程体要等 `co_await` 才执行。**所有协程函数都必须通过 `co_await` 调用，不允许丢弃任务或即发即弃；不加 `co_await` 属于使用者错误，由调用方承担请求未执行、无超时及相关资源后果。**`Request` 在协程启动时用 `SmartPtr` 接管裸指针，启动后的成功、失败和提前返回都会正确释放请求。

需要"发出去不管结果"的场景请自行 `co_await` 后忽略结果，或把请求包进一个 `PostCaller` 里执行。

程序退出前仍应调用 `Shutdown()`，让在途请求按关闭流程结束。

### 2.3 重定向、gzip、multipart 与 TLS 上下文

- **重定向**：默认**不跟随** 301/302/303/307/308，直接返回 3xx 响应；需要跟随的普通网页/CDN 场景显式调用 `SetFollowRedirects(true)`（最多 5 次）；签名类支付/登录接口必须保持关闭（**默认拦截 https→http 降级**，`SetAllowHttpsToHttpDowngrade(true)` 放行）；303 改 GET（HEAD 保持），301/302 的非 GET/HEAD 改 GET；同源 307/308 保留方法与 body；`Location` 支持绝对 http/https URL、`/path`、相对路径、协议相对 `//host/path`、query-only `?k=v` 并剥离 `#fragment`，不支持的绝对 scheme（如 `ftp:`/`mailto:`）返回 `Http_BadUrl`。每跳以当前 hop 的实际 path/query 解析，整个链共享总超时。**同源复制非逐跳 header 与全部同名值；跨源只保留 `Accept`、`Accept-Language`、`User-Agent`，其他 header（含自定义 trace/API key）均剥离；跨源 307/308 带非空 body 时直接返回 `Http_BadUrl**。池会话失效时，未发送的请求可重试一次；已发送时仅 GET/HEAD/OPTIONS/PUT/DELETE 可重试，POST/PATCH 不自动重发；`Shutdown` 后不再进入重试或重定向。
- **gzip**：请求默认带 `Accept-Encoding: gzip`；仅当 `Content-Encoding` 恰好为单层 `gzip` 时自动解压（服务端可用 `SetRequestGzipDecompress(false)` 关闭，保留原始压缩 body 与 `Content-Encoding/Content-Length` 供回调验签），**Content-Length/chunked 与 EOF 定界响应共用同一后处理**。重复/多值/其他 coding（包括 `br`、`identity` 与 `gzip` 组合）明确返回 `Http_UnsupportedBody`，不交付未解码或语义不明的 body。公共实现 `Impl/HttpGzip.h`（`3rd/miniz`）：校验 magic、deflate 方法、reserved flag、可选头长度/FHCRC，支持**多 member 拼接**、逐成员校验 **CRC32/ISIZE**、容忍 0 填充、解压超限中止（防 zip bomb）；`br` 不支持。服务端自动压缩合并多个 `Accept-Encoding`，显式 `gzip;q=0` 优先于任意 `*`，多个同名头也遵循同一优先级；通配符 `*` 只有在没有显式 gzip 时才决定是否允许。
- **multipart/form-data**：`HttpRequest::AddFormFile(field, fileName, contentType, data)` 构造上传体（首次调用生成 boundary 并设置 `Content-Type`）；普通字段仍可用 `AddParam`（会一起进 multipart），仅添加文件也会生成 body。服务端可用 `HttpRequest::ParseMultipart` 解析普通字段和附件，支持 quoted-pair 与 `filename*`，缺少终止 boundary 时整体解析失败；上传和解析均整包进内存，不提供流式落盘。
- **TLS 上下文按需创建**：base URL 为 `http://` 时，请求 `https://` URL（或跟随 http→https 重定向）会在 owner poller 上按需创建客户端 TLS 上下文并下发到 bridge。每个 client 的 TLS 上下文独占 `SSL_CTX`，创建/销毁/配置均在所属 owner 线程完成，无锁；连接复用由 keep-alive 池负责。

### 2.4 HTTPS 与域名解析

```cpp
// 默认校验证书与主机名, 使用系统默认 CA
client->SetTlsVerifyPeer(true);
// 自签证书测试: 指定 CA
client->SetTlsVerifyPeer(true, "test-ca.pem");
// 仅测试环境: 关闭校验
client->SetTlsVerifyPeer(false);
```

- 推荐在 `Init()` 前设置；base 是 https 时 `Init()` 创建 TLS 上下文，base 是 http 时首次遇到 https 请求再按需创建。上下文已创建后，`SetTlsVerifyPeer` / `SetTlsClientCert` 仅在没有活动请求和存活 Session 时重建并返回 `Status::Success`；否则返回错误并保留旧配置，不会静默忽略安全策略更新。需要客户端证书（mTLS，如 Apple Pay 商户验证）时调用 `SetTlsClientCert(certFile, keyFile)`。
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
- 每个 Session 有 FIFO 队列（个数上限 `MAX_REQUEST_QUEUE_SIZE_PER_SESSION`），排队及处理中 body 默认每连接不超过 32MB、整个 server 不超过 256MB；超限关闭异常会话。前一个 handler 完成并投递响应后才处理下一个请求，用于保证正常 pipelined 响应顺序；后续畸形报文导致的协议错误乱序属于 §12.3 的已知限制。
- handler 内的 `req`、`res` 由组件持有，禁止在 handler 返回后继续保存或使用。
- 无证书时只能监听 `http://`；监听 `https://` 会返回 `Status::Http_HaveNoTlsContexts`。
- 服务端容量与生命周期：`SetMaxSessionCount(n)`（0=不限，超限新连接直接关闭）、`SetSessionLifetime(ms)`（单 Session 总生命周期，默认 30s，可显式调大，启动时只调度一次，收包、完整请求和 handler 均不续期，0=不限，只影响之后建立的会话）、`SetHandlerTimeout(ms)`（0=关闭，超时回 504 并关会话，handler 协程无法强杀、结果丢弃；每请求即时生效）。
- 路由：精确匹配 + 以 `*` 结尾的前缀路由（如 `/static/*`）；路径存在但方法不匹配返回 405 + `Allow`。请求路径在解析时做 percent-decode（不把 `%2F` 解成分隔符）、折叠 `./..` 与 `//`，越出根返回 400。
- 流式响应：`res->SetChunked(true); res->SetBodyStream(producer)`（`producer` 每次产出一块，空块结束），组件按 chunked 分块发送；无背压控制。
- 内容编码：`identity` 原样通过；服务端默认对 `Content-Encoding: gzip` 的请求体自动解压（解压上限 = `maxBodyBytes`），客户端自动解压 gzip 响应；不支持的多值/多编码或其他编码明确拒绝，服务端返回 415。需要按原始压缩报文验签时调用 `SetRequestGzipDecompress(false)`。响应自动压缩用 `SetResponseGzipMinBytes`（默认关）。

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
3. 没有正在执行的路由 handler 协程，也没有尚未返回的监听 driver；
4. 底层 bridge 里不再有存活会话，优雅关闭 action/定时器与协议栈 I/O 任务全部归零。

注意：

- `Shutdown()` 只发起关闭，`_sessions` 的摘除由 `SESSION_WILL_DESTROY` 事件驱动。
- 优雅关闭会等待 Session 可发送数据排空，最长 `_closeMaxWaitMs`（默认 120 秒，测试可用 `SetGracefulCloseTimingForTest` 调整），期间 `IsReadyExit()` 为 false。
- `Release()` 只执行对象销毁，不包含检查、关闭、等待、日志或协程。`testsuit/testsuit/testinst/TestHttp.cpp` 的 `ShutdownAndReleaseHttpServer` 显式演示调用方顺序：调用 `Shutdown()`、等待 5 秒、关闭全部 Session、等待 `IsReadyExit()`、再等待 5 秒，最后调用 `Release()`。退出编排属于调用方，不隐藏在 Server 接口中。

## 4. 所有权与弃用说明

- `AddListen` 返回 `HttpListenResult`（传输/监听错误码 + 监听 Session Id 列表）；同样必须 `co_await`。调用方超时或服务关闭后，底层晚到的成功/部分成功监听会由 `_DriveListen` 立即关闭，不能残留无主的监听 Session；`IsReadyExit` 仍会等待底层监听 driver 与关闭任务结束。
- `HttpResult` 是值对象，响应保存在 `_response` 中，协程返回后可安全使用。
- 配置接口（路由、TLS、Body 上限、基础 URL、超时）应在首次请求/监听前完成，不要运行中并发修改。
- `Request` / `AddListen` 都是惰性协程，必须 `co_await`；丢弃返回值请求不会发出（见 §2.2）。
- `Route/SetNotFoundHandler` 接管 handler 委托所有权，替换和 server 析构时会 `Release()`；不要把同一个裸委托指针重复注册到多个路由，注册后也不要自行释放。
- **客户端关闭与释放**：
  1. `Shutdown()` 是必须 `co_await` 的协程：将未决请求以 `Http_SessionClosed` 结束并禁止后续重试/重定向，清空 bridge 回调，再对所有 Session 发起优雅关闭；超过 `_closeMaxWaitMs` 会强制关闭残余 Session。
  2. 首次 `Shutdown()` 每秒检查一次关闭状态，只有完整 `Request()` 协程、网络 driver、所有 Session、优雅关闭 action/定时器与协议栈 I/O 任务全部归零后才返回。关闭中的重复调用立即返回且不代表完成；只有首次调用返回后可以安全释放。强制关闭不等于提前放行，底层任务未退出时仍会继续等待。
  3. 调用顺序固定为 `co_await client->Shutdown(); client->Release();`。`Release()` 和析构不再执行隐藏关闭或异步清理；在 `Shutdown()` 完成前调用 `Release()` 会报错并拒绝释放。SmartPtr 析构前同样必须先完成 `Shutdown()`。

## 5. 工厂与宿主组件

简单场景可直接 `HttpServerFactory().Create()` / `HttpClientFactory::Create(...)`。需要接入 `CompHostObject` 时注册工厂：

```cpp
void MyHost::OnRegisterComps()
{
    RegisterComp<KERNEL_NS::HttpServerFactory>();
    // 或 RegisterComp<KERNEL_NS::HttpClientFactory>();
}
```

然后按接口获取对象：server 通过 `SetPoller/SetPollerMgr` 注入网络环境，client 在创建时注入 `PollerMgr` 并在 owner Poller 上 `Init()`；client 不使用 `SetPoller/SetPollerMgr` 接口。

## 6. 当前边界

- 客户端默认关闭 keep-alive 连接池，一请求一连接；显式调用 `SetKeepAlivePool(true)` 后按 `scheme://host:port` 串行复用（默认空闲 55s、单主机 8 个）。即使开启池也**不支持 HTTP pipelining**（同一连接同时只能有一个在途请求）。
- gzip 由 `HttpGzip` 统一实现：多 member/CRC/ISIZE 已校验，客户端与服务端解压都有 `maxBodyBytes` 上限；空 body 视为空；`br` 不支持；成员间非 0 尾部垃圾会被判为坏包。
- 不支持即发即弃：`Request`/`AddListen` 必须 `co_await`（惰性协程，丢弃返回值不会执行）。
- 不支持 HTTP/2、HTTP/3、WebSocket、代理、`br` 压缩；客户端 mTLS 已支持。
- multipart：客户端 `AddFormFile` 构造，服务端 `HttpRequest::ParseMultipart` 解析（字段/附件，均整包进内存）；`Content-Disposition` 参数按 `;` 分段（**引号内的 `;` 不切分**）精确匹配（`name`/`filename`/`filename*`，`filename*` 走 RFC5987 百分号解码）。任何 part 或终止 boundary 不完整时整体失败并返回空字段列表，不交付前半部分已解析字段。
- 解析失败按错误码回响应：`400 Bad Request`（格式错误/不支持的方法）、`413 Payload Too Large`（body 超限）、`431 Request Header Fields Too Large`（header 超限）；错误响应与 TLS `close_notify` 先进入输出流，明文 `ShutdownWrite` 延迟到 Poller 确认发送排空后的 `_OnWillClose`，已有“8MB 大响应发送中注入后续畸形请求”的 HTTP/HTTPS 回归验证响应与关闭通知完整交付。
- 路径规范化会拒绝 `%00` 与控制字符（`<0x20`/`0x7f`），避免日志截断与比较异常。
- 支持接收 chunked；发送既支持整包 `SetChunked(true)`，也支持流式 `SetBodyStream`（无背压）；客户端接收仍是整包缓冲。
- 报文默认上限：Header 64KB、Body 16MB（`SetMaxBodyBytes` 可调）。服务端另对**已完整解析、排队或处理中的请求 body**做预算：单连接 `max(32MB, maxBodyBytes)`、整个 server 256MB，超限拒绝并关闭会话；该预算不覆盖上传中、TLS、gzip 解压和事件队列尚未投递的临时内存，也不是进程总内存上限。
- Header 名/值与响应状态短语会剥离 `\r`/`\n`，避免报文拆分注入。
- 响应 `Content-Length` 一律按实际 body 长度重算：handler 设错会 `CLOG_WARN` 并纠正；`204/304` 不发送 body 与 `Content-Length`；`HEAD` 不发送 body，非 chunked 保留 body 长度的 `Content-Length`，chunked 保留 `Transfer-Encoding: chunked` 但不发送 chunk 或终止块。响应版本跟随请求版本；HTTP/1.0 不输出 `Transfer-Encoding`，整包 body 改用 Content-Length，流式响应因需要 chunked/EOF 语义不支持并关闭连接。
- **服务端 Session 总生命周期**：每个服务端非监听 Session 有一个独立 `LibTimer`，在 Session `Start()` 时调度一次，默认 30s，可按需显式调大。之后收包、header/body 阶段切换、完整请求、Keep-Alive 和 handler 执行都不会 Cancel 后重排，也不暂停计时；到期不检查期间是否有收发数据，直接禁止当前 Session 读写并投递 `PostCloseSession`，不遍历或关闭其他 Session。`SetSessionLifetime(ms)` 的正值直接生效，0 = 不限制，只影响之后建立的会话。客户端不启用该定时器，响应等待由 `Request` 的总超时负责。
- 请求侧硬化：HTTP/1.1 要求唯一非空且语法有效的 `Host`（端口、IPv6 方括号等按 `HttpUrl` 解析校验）；absolute-form 仅识别起始 http/https scheme，**包括 HTTP/1.0** 都要求提供并校验一致的 Host/authority（默认端口归一化），origin-form 的 HTTP/1.0 仍允许缺 Host，但存在时必须语法有效。拒绝空 authority、非法端口和 authority 与 Host 不一致。query 中的 `://` 不会误触发 absolute-form；asterisk-form 仅限 OPTIONS，响应状态码必须恰好 3 位数字。重复 CL/TE、CL+TE 直接拒绝，HTTP/1.0 的 `Transfer-Encoding` 直接拒绝，chunk-size 行（含扩展）上限 1KB。HTTP/1.0 的 `Expect` 不产生 `100 Continue`，默认 close 或显式 `Connection: close` 后不再执行后续 pipelined 请求，协议错误与 handler 超时响应沿用请求版本。HEAD/204/304 的大 Content-Length 只按元数据处理。明文解析失败时尽力回 `400/413/431` 后关闭，TLS 错误路径不再写响应。TLS 收发缓冲在每段消费后回卷，单次连续明文/密文超过 16KB 不会截断。
- 域名解析默认 IPv4 优先、解析不到回退 IPv6（`SetIpPreference`/`SetIpv4Only` 可改）；监听地址必须是 IP 字面量，不支持 IPv6 zone id。
- 本组件不抛业务异常，错误通过 `Status` 与结果对象返回。

## 7. API 速查

> 兼容性：`IHttpClient` 的虚函数、`HttpMessage` 多值 header 成员、`HttpResponse` EOF 标记及 `Status::Http_Overload` 均属于接口/布局变更；上层模块和测试必须**全量重编**，不要混用新旧 DLL、静态库或头文件。

### 7.1 IHttpClient

| 方法 | 说明 |
|---|---|
| `HttpClientFactory::Create(IPollerMgr*, baseUrl)` | 创建客户端；`baseUrl` 决定默认 scheme/host/port |
| `SetTimeout(TimeSlice)` | 客户端默认总超时：连接/TLS/等响应共享剩余预算（默认 30s）；单请求可用 `HttpRequest::SetTimeoutMs` 覆盖 |
| `SetTlsVerifyPeer(bool verify, caFile = "")` | 返回 `Int32`；校验开关与 CA 配置；安全窗口内可重建，活动请求/Session 存在时拒绝更新 |
| `SetTlsClientCert(certFile, keyFile)` | 返回 `Int32`；客户端证书（mTLS）配置，安全窗口内重建 TLS 上下文；传空串清除 |
| `SetFollowRedirects(bool)` | 是否自动跟随 3xx 重定向（默认 false，直接返回 3xx）；签名类接口必须保持关闭 |
| `SetIpPreference(Int32)` / `SetIpv4Only(bool)` | 解析策略（默认 IPv4 优先、回退 IPv6） |
| `SetMaxBodyBytes(UInt64)` | 响应体上限（默认 16MB）；运行时改 gzip 立即生效、解析器只影响新会话 |
| `SetJsonPreParse(bool, UInt64)` | JSON 参数预解析开关与体积阈值（默认 true / 256KB；关闭或超阈值时业务首次 `GetParam` 惰性解析） |
| `SetKeepAlivePool(bool)` / `SetPoolIdleTimeout(ms)` / `SetPoolMaxIdlePerHost(n)` | 连接池：开关 / 空闲回收（默认 55s，运行时生效）/ 单主机空闲上限（默认 8） |
| `SetMaxActiveConnectionsPerOrigin(n)` | 每 origin 活动连接许可（默认 8，0=不限），超限 FIFO 排队；仅允许在请求开始前修改 |
| `SetAllowHttpsToHttpDowngrade(bool)` | 是否允许重定向把 https 降级为 http（默认 false，返回 `Http_BadUrl`） |
| `GetPooledSessionCountForTest()` / `GetReusedSessionCountForTest()` | 观测：池内空闲会话数、复用次数 |
| `SetMaxInFlightRequests(n)` | 单 client 在途+origin 排队请求上限（默认 1024；达到后快速返回 `Http_Overload`，n<=0 忽略并保留旧值；重定向/重试 hop 同样检查） |
| `Init()` / `co_await Shutdown()` / `Release()` | 生命周期；`Init` 幂等（关闭后返回 `Http_SessionClosed`）；`Shutdown` 结束未决请求并等待完整 Request 协程、driver、Session 和协议栈任务全部退出，返回后才能 `Release` |
| `co_await Request(HttpRequest*)` | 发起并等待；**不要对返回的 CoTask 再 `SetTimeout`** |

### 7.2 IHttpServer

| 方法 | 说明 |
|---|---|
| `HttpServerFactory().Create()->CastTo<IHttpServer>()` | 创建服务端 |
| `SetPollerMgr(IPollerMgr*)` / `SetPoller(Poller*)` | 必须在 `Init()` 前 |
| `SetTlsCert(certFile, keyFile)` | HTTPS 证书（PEM），**必须在 `Init()` 前设置**；Init 后修改不生效 |
| `co_await AddListen(url)` | 多地址/多端口监听，URL 不允许域名与 path |
| `Get/Post(path, lambda)` / `Route(method, path, lambda)` | 精确路由；PUT/PATCH/DELETE 等使用 `Route`；`path` 以 `*` 结尾为前缀路由，路径存在但方法不匹配时精确/通配均返回 405 + Allow |
| `SetNotFoundHandler(lambda)` | 兜底 404 |
| `SetMaxBodyBytes(UInt64)` | 报文上限 |
| `SetSessionLifetime(ms)` | 单 Session 总生命周期（启动时只调度一次，默认 30000ms，可显式调大；0=不限） |
| `SetJsonPreParse(bool, UInt64)` | JSON 请求体参数预解析开关与体积阈值（默认 true / 256KB；超限时业务首次 `GetParam` 惰性解析） |
| `SetRequestGzipDecompress(bool)` | 是否自动解压 gzip 请求体（默认 true；关闭后保留原始压缩 body 与编码头用于验签） |
| `SetMaxSessionCount(n)` | 会话上限（0=不限，超限新连接直接关闭） |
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
| `HttpResponse::SetBodyStream(producer)` | 流式 chunked（`IDelegate<Int32, LibString&>`，空块结束，无背压）。组件接管委托所有权，替换、置 NULL 或析构时会 `Release()`；调用方不得重复释放或共享同一裸委托。producer 出错时关闭连接，不发送正常终止块 |
| `HttpMessage::SetHeader/AddHeader/GetHeader/GetHeaderAll` | `SetHeader` 替换全部同名值；`AddHeader` 追加；`GetHeader` 取首值；`GetHeaderAll` 取全部值 |
| `HttpMessage::GetHeaders()` | 仅返回每个名字的主值 map，不含附加值；完整多值场景必须按名字调用 `GetHeaderAll` |
| `HttpResponse` 拷贝/移动 | 普通内容可拷贝；拷贝**不复制 BodyStream 所有权**，移动/`TakeFrom` 转移 BodyStream 且源流为空。参数缓存随内容移动 |
| `HttpResponse::SetSuppressBody` | HEAD 响应由框架自动设置 |

### 7.4 参数读取细则（GetParam / JSON / 多值）

**合并来源与优先级**（后写入覆盖先写入的同名键）：
- `HttpRequest`：本地 `AddParam` → URL query → body（urlencoded 表单 / multipart 普通字段 / JSON 顶层字段）
- `HttpResponse`：urlencoded 表单体 / JSON 顶层字段

**同键重复规则**：
- URL query 与客户端本地 `AddParam`：**首现优先**；
- urlencoded 表单体（请求或响应）与 multipart 普通字段：**末现优先**；
- 不同来源之间：**body 覆盖 query**（请求 `?a=1` + JSON `{"a":2}` → 取 `2`）；
- JSON 对象内重复键：由 `nlohmann::json` 决定，保留最后一个；
- 客户端本地 `AddParam` 与 `AddQueryParamRfc3986` 混用同一 key 时：发送前 `GetParam` 看到本地值，服务端看到 URL query 里的值（避免同键混用）。

**`GetParams()` 返回引用**：指向请求/响应内部的缓存 map；若之后又修改了该消息（`SetHeader/AddHeader/SetBody/AppendBody/RemoveHeader/SetQuery/SetPath/AddParam/AddQueryParamRfc3986/ClearParams/AddFormFile` 等），缓存会被清空重建，旧引用失效，需重新调用获取。`ClearParams()` 仅清除本地 `AddParam` 参数，不会清除 `AddFormFile` 添加的文件。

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
- **解析器 body 上限**在会话创建时捕获 → 只影响之后建立的会话（与 `SetSessionLifetime` 的"只影响新会话"一致）。

**多值 header**：`SetHeader` 替换同名 header 的全部值；`AddHeader` 追加同名值，`GetHeaderAll` 按线上顺序取全部值，`GetHeader` 返回首个值。`GetHeaders()` 仅含主值，遍历完整多值字段必须按名字调用 `GetHeaderAll`。解析器保留多个 `Set-Cookie`、`WWW-Authenticate`、`Link` 等字段；自动 gzip 会合并判断多个 `Accept-Encoding`，合并 `Vary` 时保留原有全部值。Cookie 存储和自动回传仍需业务实现 Cookie jar。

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

### 8.2 用例与特性对照

| 分组 | 代表用例 |
|---|---|
| 解析器/分帧 | `parser byte-by-byte chunked`、`parser chunked body and trailer`、`parser sticky first/second request`、`parser eof body *`、`parser header limit`、`parser chunk size overflow` |
| 报文安全 | `header crlf injection stripped`、`parser requires host for http1.1`、`parser rejects duplicate content-length`、`parser absolute-form target path`、`chunked response has no content-length` |
| 请求/响应 | `coroutine http get`、`coroutine http post form encoding`、`coroutine http post raw body`、`http chunked response`、`http status differs from transport error`、`response framing keeps single content-length` |
| 路由 | `server multiple http listeners`、`path exists but method not allowed returns 405`、`request path normalized before routing` |
| 生命周期/回收 | `session lifetime closes half-received request`、`session lifetime does not renew when receiving data`、`session lifetime closes only the expired session`、`completed requests do not renew session lifetime`、`session lifetime is capped at 30 seconds`、`malformed request gets 400 before close`、`oversized body gets 413 before close`、`request total timeout`、`request after caller timeout keeps independent CoLocker pending` |
| TLS/HTTPS | `https generate self-signed certificate`、`https untrusted certificate wakes handshake waiter`、`https trusted CA and hostname verification`、`https url on http base creates tls context on demand`、`shared stack isolates concurrent http and https sessions` |
| 客户端能力 | `client follows 302 redirect`、`client gunzip response body`、`client receives chunked stream response`、`client builds multipart form data`、`server inflates gzip request body` |
| 并发/压力 | `concurrent short-connection requests`、`client create/destroy stress keeps requests working` |
| 容量/超时策略 | `prefix route matches longest prefix`、`307 redirect keeps post body`、`server session lifetime closes keep-alive session`、`max session count rejects extra session`、`handler timeout returns 504` |
| 参数编码 | `params demo get query string`、`params demo post form body`、`params demo post json with rfc3986 query`、`params api get param`、`params api post form param`、`params api ignores json body`、`params api multipart field`、`response params from form body`、`response params after gzip decompress`、`params api parses json body`、`request params from json body`、`response params from json body`、`response json depth limit rejects`、`params api multipart with large file`、`json preparse disabled still parses lazily`、`json preparse threshold falls back to lazy` |
| 重定向 body/解析边界 | `307 redirect keeps form post body`、`307 redirect keeps multipart body`、`pool retry keeps idempotent form body`、`parser rejects percent-encoded nul path`、`multipart parses name/filename order and filename star`、`oversized header gets 431`、`307 redirect keeps form content type`、`scheme relative redirect resolved as absolute`、`empty gzip body treated as empty`、`multipart quoted semicolon in name`、`redirect strips fragment`、`redirect query only keeps path`、`partial response and rst reports error promptly` |
| 裸 socket/协议边界 | `parser options asterisk form`（`OPTIONS *`→`/*`）、`parser http1.0 keep-alive semantics`、`parser thousand small headers`、`connect method rejected with 400`、`trace method rejected with 400`、`oversized header gets 400` |
| 容量/证书/版本 | `large streaming response delivered`（4MB/64 块）、`128 concurrent requests succeed`（两波 64）、`partial response and rst reports error`、`expired certificate rejected`、`tls negotiated version observable:0x304` |
| 压力/边界 | `303 redirect keeps head method`、`redirect stops after 5 follows`、`options on existing path returns 405 with allow`、`pool max idle 0 closes session after response`、`concurrent requests on same client`、`oversized response rejected err:6301`、`dns failure reports error`、`tls handshake against plain http fails` |
| 池/重定向/表单 | `runtime pool idle timeout takes effect`、`https to http downgrade blocked by default`、`https to http downgrade allowed when enabled`、`server parses multipart form data` |
| gzip | `gzip multi member response decoded`、`gzip corrupted response rejected`、`server auto gzip response compressed and client decodes`、`server skips auto gzip when accept-encoding q=0` |
| 协议边界 | `parser expect 100-continue waits body`、`parser expect 100-continue body completes`、`parser chunk extension accepted`、`response content-length recomputed from body`、`head response keeps content-length of body`、`204 response has no body and no content-length`、`304 response has no body` |
| 健壮性 | `tls malformed request gets 400 before close`、`pool idle timeout closes session`、`keep-alive reuses pooled session`、`inflight request times out before destroy`、`client destroyed during inflight request keeps others working`、`redirect keeps authorization header`、`303 redirect downgrades to get`、`gzip response over max body rejected`、`requests survive server closing pooled session` |
| 退出契约 | `large response started before service shutdown`、`server ready exit after all sessions closed`、`network tests completed before timeout` |
| 第二轮安全/边界回归 | `shutdown completes reused in-flight request without retry`、`pooled connection failure never retries post`、`absolute url merges appended query`、`relative inline query merges form params`、`redirect rejects unsupported absolute scheme`、`zero session lifetime disables expiration`、`https plaintext larger than tls read buffer round trips`、`wildcard route method mismatch returns 405`、`multi accept-encoding and vary values are preserved`、`multipart missing closing boundary fails` |
| 第三轮协议与关闭回归 | `parser rejects absolute authority host mismatch`、`parser rejects empty absolute authority`、`parser rejects http1.0 chunked transfer`、`parser rejects asterisk form for non-options`、`http1.0 response uses content-length instead of chunked`、`head stream keeps chunked metadata without chunks`、`eof-delimited gzip response is decompressed`、`tls eof without close_notify is not a successful truncated response`、`tls close_notify completes eof response without pool reuse` |
| 生命周期与第四轮边界回归 | `session destroy events are isolated by owner bridge`、`deferred timer teardown completes without affecting other clients`、`add listen returns configured timeout`、`late successful listen is closed after caller timeout`、`pool keys isolate ports and max idle applies per origin`、`http1.0 expect does not trigger 100 continue`、`http1.0 default close stops later pipelined requests`、`http1.0 protocol error uses request version`、`http1.0 handler timeout uses request version`、`multiple content encodings are explicitly rejected`、`gzip rejects bad magic reserved flags and truncated header`、`parser rejects overlong chunk size line`、`multipart failure leaves no partial fields`、`explicit gzip q0 overrides wildcard across repeated headers` |
| 第五轮发送排空关闭回归 | `http large response and malformed 400 drain before close`、`https large response malformed 400 and close notify drain before close`（8MB 响应发送中注入重复 Content-Length，分别校验完整 200/400/TCP EOF 与完整 200/400/TLS close_notify）、`repeated gzip q0 close responses flush before close`、`repeated http1.0 expect final responses flush before close` |

### 8.3 加新用例

1. 在 `RunNetworkTests` 里按现有风格加块：`co_await client->Request(...)` + `CheckTrue(cond, "用例名")`；
2. 畸形报文/超时类参考 `server read timeout`、`malformed request gets 400` 两段（带 `SO_RCVTIMEO` 的 recv 循环）；
3. 新路由加在 `server->Init()` 之前的注册区。

## 9. 错误语义

- **不抛异常**：失败经 `Int32` / `HttpResult::_errCode` 返回，值为 `Status::Http_*`。
- **传输成功 ≠ HTTP 成功**：`_errCode == Success` 且 `_hasResponse` 时还要看 `GetStatusCode()`（404/500 也是"传输成功"）。
- 会话关闭原因枚举/位图与 `Status` 不同：普通远端关闭、RST 等统一映射为 `Http_SessionClosed`；协议栈明确返回的 `Http_HeaderTooLarge/Http_BodyTooLarge/Http_TlsFail/...` 才保留具体错误码。会话同时记录 `_lastProtocolError`，即使销毁事件先于错误事件到达，也优先返回具体协议错误，避免把底层 reason `1/2/...` 误当成框架状态码。
- 传输层错误码全表（`kernel/common/status.h`）：

| 错误码 | 值 | 含义 / 处理 |
|---|---|---|
| `Http_HeaderTooLarge` | 6300 | header 超过 64KB，连接会被关 |
| `Http_BodyTooLarge` | 6301 | body 超过 `SetMaxBodyBytes`；gzip 解压超限也用它 |
| `Http_BadMessage` | 6302 | 报文格式错误（含解析失败、缺 Host、重复 CL/TE） |
| `Http_UnsupportedBody` | 6303 | 响应既无 CL 也非 chunked |
| `Http_TlsFail` | 6304 | TLS 握手/校验失败 |
| `Http_BadUrl` | 6305 | 空/非法 base URL、非法端口、非法 request-target、重定向到不支持的 scheme；`Init()` 对非法 base URL 统一返回此码 |
| `Http_ConnectFail` | 6306 | TCP 连接失败 |
| `Http_SessionClosed` | 6307 | 会话关闭/请求未完成；池复用失效时，未发送请求或 GET/HEAD/OPTIONS/PUT/DELETE 可重试一次，POST/PATCH 已发送后绝不自动重发 |
| `Http_HaveNoTlsContexts` | 6308 | 旧版本 https 无 TLS 上下文（现已按需创建） |
| `Http_Overload` | 6309 | 单 client 在途请求达到 `SetMaxInFlightRequests` 上限（默认 1024），快速失败 |
| `Http_RequestNotSent` | 6310 | I/O 序列化前拒绝，确认未写出任何字节；池复用请求可持快照换连接重试一次，包含 POST/PATCH，其他失败仍不自动重发 |
| `CoTaskTimeout` | 0x28 | 总超时（`SetTimeout` 预算耗尽） |

- 常见错误码：`Http_BadUrl`、`Http_ConnectFail`、`Http_TlsFail`、`Http_SessionClosed`、`Http_RequestNotSent`、`Http_HaveNoTlsContexts`、`Http_BadMessage`、`Http_BodyTooLarge`、`Http_HeaderTooLarge`、`Http_UnsupportedBody`、`CoTaskTimeout`（总超时）。
- 服务端 handler 超时：客户端收到 `504`，handler 结果被丢弃。

## 10. 对接外部平台注意

- **签名编码**：`AddParam` 走 form 编码（空格 `+`），腾讯/字节等签名要求 `%20` → 用 `AddQueryParamRfc3986`/`HttpUriEncode`。
- **性能**：连接池默认关闭以隔离响应；高频验票/token 校验可在明确信任平台对端后调用 `SetKeepAlivePool(true)` 复用 TCP+TLS，并结合平台限流调整 origin 并发。
- **HTTP/2 不支持（决策：本期网关/独立客户端承载）**：APNs 等强制 HTTP/2 的接口不经过本 HTTP/1.1 组件，改由专用 HTTP/2 网关/边车或独立客户端发送；Google/苹果/字节等 REST 接口按官方支持版本优先 HTTP/1.1 接入，若某接口强制 h2 同样走网关。后续如确需直连，再扩展 ALPN/HPACK/多路复用。
- **大文件**：客户端整包缓冲，默认 16MB；CDN/热更/资源下载请用专用下载器（决策：本期不在 HTTP 组件加流式 sink）。
- **mTLS（客户端已支持）/ 代理（决策：网关侧处理）**：客户端证书用 `SetTlsClientCert`；公网出口代理、CONNECT/SOCKS5 本期不侵入连接状态机，统一由部署侧出口代理/网关承载，确有直连需求再立项。
- **Cookie jar（决策：业务/网关自建）**：服务端 API 验票/支付主链路走 Header/签名，不依赖 Cookie；Steam OpenID 等网页登录流程建议用服务端票据接口，确需网页流程由业务或反向代理保存 Cookie。
- **重试/限流/退避（决策：业务适配层）**：组件保留幂等重试与总预算，429/5xx 退避、平台 QPS 限流、幂等键与对账由各平台适配层实现。
- **连接池调优**：对接本组件 Server 时，客户端 `SetPoolIdleTimeout` 应小于服务端 `SetSessionLifetime`（服务端默认 30s，而客户端池默认空闲 55s，可按部署调低），否则池内连接会被服务端先到期关闭（幂等请求可重试一次但浪费一次 RTT）；`SetPoolMaxIdlePerHost` 按并发峰值设，`SetMaxInFlightRequests` 限制单 client 在途请求数（默认 1024，超限返回 `Http_Overload`）。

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
server->SetSessionLifetime(30000);     // 可选: 单 Session 总生命周期(默认 30 秒, 可显式调大)
server->SetHandlerTimeout(30000);      // 可选: handler 超时(504)
server->Init(); server->Start();
co_await server->AddListen("http://0.0.0.0:8080");
// 退出: server->Shutdown(); while(!server->IsReadyExit()) co_await CoDelay(20ms); server->Release();

// 客户端
auto client = KERNEL_NS::HttpClientFactory::Create(pollerMgr, "http://127.0.0.1:8080");
client->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(3));
client->SetKeepAlivePool(true);        // 显式开启连接复用, 默认关闭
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

// client 退出: 等待全部请求协程和网络资源关闭后再释放
co_await client->Shutdown();
client->Release();
```



## 12. 待办与已知限制（Backlog，下一轮处理）

### 12.1 性能（按优先级）

| 优先级 | 项 | 现状/说明 |
|---|---|---|
| ✅ | 解析器去 front-erase（已完成） | `HttpParser` 改为 `_readPos` 读偏移 + 阈值压缩（≥64KB 或过半才 erase），消除 chunked/流水线的 O(n²) |
| ✅ | 接收侧响应移动（已完成） | `HttpResponse::TakeFrom` 接管字段，`Complete` 不再整包拷贝 body |
| ✅ | 主发送路径分段编码（已完成） | 普通响应使用 `SerializeHead()` + body 分片写；TLS 每片及时排空 WBIO，避免整包明文临时串和 WBIO 全量密文驻留 |
| ✅ | Session 一次性生命周期（已完成） | Start 时仅 Schedule 一次，默认 30s，可按需显式调大；收包、完整请求、Keep-Alive、handler 均不续期，到期只关闭当前 Session |
| ✅ | TLS 收发缓冲回卷（已完成） | `SSL_read` 明文缓冲与 `_FlushWbio` 密文缓冲每段消费后 `Reset()`，单次超过 16KB 不再截断 |
| P2 | 减少每请求字符串构造 | 路由 key `AppendFormat`、池 key、`GetHeader` 的 `StripCrlf+tolower` |
| P2（暂缓） | 降低单 waiter `CoLocker` 分配成本 | 当前每个结果等待器默认创建 16 个 `std::atomic<CoLockerInfo *>` 小对象；HTTPS 新连接另有握手等待器，origin 排队还会再增加一个。后续确认单 waiter 语义后改为 `waiterLimit=1` 或更轻量等待器，并用分配基准验证；本轮不修改通用 `CoLocker` |

### 12.2 功能

| 项 | 说明 |
|---|---|
| 客户端流式接收 | `IHttpResponseSink` + `Request(req, sink)`；SSE/大导出/下载前提；需空闲读超时，gzip 第一版可回退整包 |
| 收发背压（暂缓，本轮不处理） | `SetBodyStream` 无背压，producer 在 owner 线程同步执行，过快或过多 chunk 会阻塞 owner 并堆积发送队列；接收侧高水位暂停与发送 credit 闭环本轮明确不处理，公网需边缘限速/连接控制 |
| HTTP/2 + ALPN | APNs 前提；需 HPACK/流控，工程量大 |
| 代理 | HTTP 代理 / CONNECT 隧道 |
| `br` 压缩 | 需引入 brotli 依赖（`3rd/` 无产物）；`deflate`（zlib 格式）也未支持 |
| 每 IP 限流 / handler 并发上限 | 仅 `SetMaxSessionCount` 和请求 body 内存预算 |
| Cookie jar | 已支持多值 header 与 `AddHeader/GetHeaderAll`；Cookie 存储/回传需业务自建 |
| Cookie/认证/重试退避 | 均需业务层自建 |

### 12.3 已知限制与未解决风险

- **TLS 关闭完整性**：主动关闭通过有序 `TlsCloseNotify/CloseAfterFlush` 控制包执行 `SSL_shutdown` 并冲刷密文；明文 `ShutdownWrite` 在 Poller 确认发送排空后执行，不在序列化阶段提前半关闭。对端 `close_notify` 禁止连接复用，服务端会保留写侧完成已接收请求的响应。异常断开/无 `close_notify` 的 EOF 定界截断响应仍返回错误。
- **TCP FIN 半关闭**：本次不修改通用 `OnRecv/_CanClose` 语义；需要“对端 FIN 后继续保留 HTTP 写侧”的场景暂不支持，不以改动所有 TCP 业务为代价单独扩张该能力。
- **底层等待不可取消**：`AsyncConnect/AddTcpListen` 尚无独立取消接口。HTTP 连接通过 `AddrIpConfig::_totalTimeoutMs` 为所有候选 IP 与重试设置绝对截止点，默认 0 保持原有逐次 period/retry 行为；同步 DNS 无法被 deadline 中断。请求或监听等待超时后，driver/listen 协程仍可能要等底层返回。客户端 `Shutdown()` 与服务端 `IsReadyExit` 都不会在这些任务存活时放行，origin 许可也会持有到对应 driver 退出。
- **读入内存预算**：服务端在字节进入 parser 前按原始 HTTP 明文字节预留单 session 32MB、全 server 256MB 预算，覆盖半包、TLS 解密和流水线；完整请求将预算随 `HttpRequest` 生命周期持有并在释放时归还，超限立即 413/关闭，不等完整报文或参数预解析。socket 内核缓冲、TLS 握手密文和参数节点的实际内存仍可能高于原始字节账面。
- **公网输入 CPU/内存放大（部分处理）**：慢速 Header 已改为增量扫描位置，避免每次从头 find；urlencoded/multipart 仍缺少参数个数、part 个数和展开后内存的独立预算；gzip 在全局预算追加扣减前完成单包解压，多连接下仍可能产生瞬时内存放大。公网部署需由边缘代理限制请求速率、Header/body 大小和并发。
- **Host/absolute-form 边界**：已校验 absolute-form authority 与 Host 一致性，Host/端口/IPv6 复用 `HttpUrl` 基础语法校验，但不声称覆盖 RFC 的全部 DNS/IDNA/注册名规则；公网入口仍建议在受控反向代理/WAF 后使用。
- **handler 不可强杀**：handler 超时只回 504 并丢弃结果，业务协程仍可继续执行副作用；永不返回的 handler 会阻止优雅退出，支付/登录业务必须自行实现超时取消与幂等。
- **流水线协议错误乱序（已知限制，暂不修复）**：同一 TCP 收包批次中，合法请求 A 后面的畸形请求 B 会立即排队 400/413/431 与关闭控制包，而 A 仍需投递 owner 后才执行，因此 B 的错误响应可能先于 A 的正常响应，且 A 的业务副作用仍可能发生。当前没有足够简单且兼容现有生命周期的修复方案，暂不修改；支付/登录调用方必须按“结果未知”处理并使用幂等、对账，不能因收到错误响应或断连就认定前序请求未执行。
- 400/413/431 后紧跟 `CloseAfterFlush` 控制包，先提交响应序列化与 TLS close_notify 输出；Poller 确认发送队列、剩余流和待确认字节排空后，明文再执行 `ShutdownWrite`，最后销毁 Session，不再依赖解析错误脏关闭的事件顺序。
- **Slowloris / 长连接固定生命周期**：每个 Session 从 Start 起按 `SetSessionLifetime` 存活（默认 30s，可显式调大），持续滴流、完整请求、Keep-Alive 和 handler 均不续期；它是覆盖整个 TCP Session 的一次性到期点。`SetSessionLifetime(0)` 可显式关闭限制，公网不应使用该配置；仍建议由边缘代理实施连接数、每 IP 限速等控制。
- **同步 DNS（暂缓）**：域名解析仍可能在 TCP Poller 调用同步 `getaddrinfo`，慢 resolver 会影响同 Poller 其他连接；本轮不引入异步 resolver/DNS 缓存。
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
- 测试环境说明：端口 18080/18081/18083/18084/18085/18086/18087/18088/18089/18090/18443、自签/过期证书生成、用例顺序依赖；原始 TCP 重试用例兼容 Windows 与 POSIX `select`，原始 TLS 关闭用例在创建 SSL 对象前完成 `SSL_CTX` 证书配置。`SetListenTimingForTest` 用于 deterministic 构造监听调用超时和晚到成功，`SetGracefulCloseTimingForTest` 用于缩短真实延迟析构等待；压力用例使用正常读超时，慢速攻击专项才使用短超时，避免配置型假阳性。
- 安全模型应独立成节（已做：Host/CL-TE/CRLF/路径规范化/431；业务侧：鉴权、限流、Cookie）。

测试入口：`testsuit/testsuit/testinst/TestHttp.cpp`；Windows 构建后在输出目录执行 `testsuit_debug.exe --http-only`。
