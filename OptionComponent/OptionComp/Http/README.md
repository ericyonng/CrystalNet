# Http 组件（HTTP/1.1 + HTTPS）

`OptionComp/Http` 是基于 CrystalNet NetEngine、`ISessionBridge`、C++20 `CoTask` 和 `CoLocker` 的 HTTP/1.1 组件，支持：

- HTTP/HTTPS 客户端，至少 GET/POST，也保留其他常见方法的请求对象能力。
- `co_await client->Request(req)` 协程等待结果。
- `client->Request(req)` 忽略返回值，立即发起请求但不等待结果（fire-and-forget）。
- 多地址、多端口 HTTP/HTTPS 服务器。
- 返回 `CoTask<void>` 的协程路由 handler。
- Content-Length、chunked、半包、粘包、1xx、204、304、HEAD 和连接关闭型响应 Body。
- 客户端短连接；服务端 HTTP/1.1 Keep-Alive，同一 Session 的请求严格串行处理。
- OpenSSL memory-BIO、SNI、CA 与主机名校验。

组件入口：

```cpp
#include <OptionComp/Http/Http.h>
```

## 1. 线程与协程原理

每个 `HttpClient` 或 `HttpService` 内部持有一个 `HttpRuntime`：

1. Runtime 创建 Bridge 事件循环线程和 `TcpPollerMgr`，后者使用 Windows IOCP 或 Linux epoll。
2. `HttpSessionBridge` 接管 `AsyncConnect`、`AddTcpListen`、Session 创建/销毁以及网络消息。
3. 每个非监听 Session 有独立的 `HttpProtocolStack`、增量 Parser 和可选 `SSL` 状态，解析热路径不使用互斥锁。
4. 调用 `Request` 时，请求所有权立即转给 Pending，启动动作被 Push 到 Runtime 线程。网络协程执行连接、TLS 握手和发送。
5. 响应或错误完成 Pending 后，通过 `CoLocker::Sinal` 将唤醒动作投回等待协程所属 Poller。

`Request` 返回的 `CoTask` 只承担“可选等待”职责。网络请求在 `Request` 调用时已经启动，因此忽略返回值不会取消请求。

## 2. 客户端

### 2.1 协程 GET/POST

以下代码需要运行在具有 Poller 的协程上下文中：

```cpp
auto *httpClient = new KERNEL_NS::HttpClient("http://127.0.0.1:18080");

auto *req = new KERNEL_NS::HttpPost("/echo");
req->AddParam("name", "crystal net");
req->AddParam("value", "a&b=1");
// 也可以 req->SetBody("raw body"); req->SetHeader("Content-Type", "text/plain");

auto res = co_await httpClient->Request(req);
if(res._errCode == Status::Success)
{
    // HTTP 404/500 也是传输成功，单独判断状态码。
    if(res._hasResponse && res._response.GetStatusCode() == KERNEL_NS::HttpStatusCode::Ok)
    {
        const auto &body = res._response.GetBody();
    }
}
else
{
    // DNS、连接、TLS、超时、Session 关闭等传输错误。
}

httpClient->Shutdown();
CRYSTAL_DELETE(httpClient);
```

GET 的 `AddParam` 参数进入 Query；POST/PUT/PATCH 在未设置原始 Body 时按 `application/x-www-form-urlencoded` 编码。参数名和值分别进行 URL 编码。

基础 URL 可以带路径：

```cpp
KERNEL_NS::HttpClient client("http://127.0.0.1:18080/api");
auto res = co_await client.Request(new KERNEL_NS::HttpGet("health")); // /api/health
```

`HttpRequest::SetPath` 也接受完整 `http://` 或 `https://` URL，此时覆盖客户端基础 URL。

### 2.2 即发即弃

```cpp
auto *client = new KERNEL_NS::HttpClient("http://127.0.0.1:18080");
client->Request(new KERNEL_NS::HttpPost("/fire-and-forget"));

// 程序退出前仍应调用 Shutdown，让在途请求按关闭流程结束。
client->Shutdown();
CRYSTAL_DELETE(client);
```

返回对象被忽略时只放弃等待权，不会取消 Pending。响应完成后由组件自行释放。

### 2.3 超时与 HTTPS

```cpp
client->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(10));

// 默认开启证书和主机名校验，使用系统默认 CA。
client->SetTlsVerifyPeer(true);

// 自签证书测试可指定 CA；仅测试环境也可显式关闭校验。
client->SetTlsVerifyPeer(true, "test-ca.pem");
// client->SetTlsVerifyPeer(false);
```

总超时覆盖连接、TLS 和响应等待；即使调用方不等待，网络侧定时器也会让请求结束。`HttpResult::_errCode` 表示传输结果，`_hasResponse` 表示是否收到最终 HTTP 响应。

## 3. 服务器

### 3.1 多监听与协程路由

```cpp
auto *server = new KERNEL_NS::HttpService();

server->Get("/hello", [](KERNEL_NS::HttpRequest *req, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
{
    // 可继续 co_await 数据库、RPC、CoDelay 等异步操作。
    res->SetHeader("Content-Type", "text/plain; charset=utf-8");
    res->SetBody("hello");
    co_return;
});

server->Post("/echo", [](KERNEL_NS::HttpRequest *req, KERNEL_NS::HttpResponse *res) -> KERNEL_NS::CoTask<void>
{
    res->SetBody(req->GetBody());
    co_return;
});

// AddListen 在调用时立即提交，可忽略返回值；协程中也可等待监听回执。
auto listenResult = co_await server->AddListen("http://127.0.0.1:18080");
auto secondListen = co_await server->AddListen("http://127.0.0.1:18081");

server->Shutdown();
CRYSTAL_DELETE(server);
```

- 多次 `AddListen` 可监听不同 IP/端口。
- 监听 URL 不允许域名、路径或 Query；例如使用 `http://0.0.0.0:18080`。
- 路由是 `method + path` 精确匹配，未匹配时默认返回 404。
- 每个 Session 有 FIFO 队列，前一个 handler 完成并投递响应后才处理下一个请求，防止 pipelined 响应乱序。
- handler 内的 `req`、`res` 由组件持有，禁止在 handler 返回后继续保存或使用。

### 3.2 HTTPS 监听

证书必须在首个 HTTPS 监听前配置：

```cpp
auto *server = new KERNEL_NS::HttpService();
server->SetTlsCert("server.crt", "server.key"); // PEM 证书链与私钥
auto listenResult = co_await server->AddListen("https://127.0.0.1:18443");
```

当前服务级证书配置应用于该 `HttpService` 的 HTTPS 监听。TLS 最低版本为 1.2。

## 4. 所有权与关闭

- `Request(req)` 调用后立即取得 `req` 所有权；成功、失败或即发即弃都不要再释放或访问该请求。
- `HttpResult` 是值对象，响应保存在 `_response` 中，协程返回后可安全使用。
- `AddListen` 返回 `HttpListenResult`，包含传输/监听错误码和监听 Session ID。
- `Shutdown()` 是幂等关闭接口；对象析构也会调用。可以使用 `delete`/`CRYSTAL_DELETE`，或使用 `Release()`。
- 配置接口（路由、TLS、Body 上限、基础 URL）应在首次请求或监听前完成，不要在运行中并发修改。

## 5. 工厂与宿主组件

简单使用场景可以直接 `new`。需要接入 `CompHostObject` 时可注册：

```cpp
void MyHost::OnRegisterComps()
{
    RegisterComp<KERNEL_NS::HttpServiceFactory>();
    // 或 RegisterComp<KERNEL_NS::HttpClientFactory>();
}
```

然后按接口获取 `IHttpService` / `IHttpClient`。工厂创建的空 URL 客户端需要先调用 `SetBaseUrl`。

## 6. 当前边界

- 客户端首版为每请求一个 TCP/TLS 连接，没有 Keep-Alive 连接池和 HTTP pipelining。
- 不支持 HTTP/2、HTTP/3、WebSocket、代理、自动重定向和 multipart 解析。
- 支持接收 chunked；发送整包 chunked 可通过 `SetChunked(true)`，暂未提供流式 chunk 发送 API。
- 报文默认上限：Header 64KB、Body 16MB，可通过 `SetMaxBodyBytes` 调整 Body 上限。
- 本组件不抛业务异常，错误通过 `Status` 和结果对象返回。

测试入口位于 `testsuit/testsuit/testinst/TestHttp.cpp`。
