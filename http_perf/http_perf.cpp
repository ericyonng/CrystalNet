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
 * Date: 2026-12-17
 * Author: CodeBuddy
 * Description: 独立HTTP长连接压测服务端与客户端, 输出QPS及端到端延迟统计
*/

#include <pch.h>
#include <OptionComp/Http/Http.h>
#include <kernel/comp/Config/KernelConfig.h>
#include <kernel/comp/Coroutines/CoDelay.h>
#include <kernel/comp/Coroutines/Runner.h>
#include <kernel/comp/GlobalLifeCtrl.h>
#include <kernel/comp/Lock/Impl/CoLocker.h>
#include <kernel/comp/Log/log.h>
#include <kernel/comp/memory/MemoryPool.h>
#include <kernel/comp/NetEngine/Poller/impl/PollerMgrFactory.h>
#include <kernel/comp/NetEngine/Poller/interface/IPollerMgr.h>
#include <kernel/comp/Utils/SystemUtil.h>
#include <kernel/comp/thread/LibEventLoopThread.h>
#include <service_common/common/KernelForService.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <vector>

namespace
{
    /*
     * 返回当前可执行模块自己的全局生命周期控制器, 避免与kernel共享库内的控制器混淆
     * @return 进程内唯一的静态控制器引用, 由C++运行时负责析构
     */
    KERNEL_NS::GlobalLifeCtrl &GetHttpPerfGlobalLifeCtrl()
    {
        static KERNEL_NS::GlobalLifeCtrl lifeCtrl;
        return lifeCtrl;
    }
}

KERNEL_BEGIN

/*
 * 返回当前压测可执行模块的协程ID命名空间
 * @return 由kernel全局序列分配的模块ID, 首次调用后保持不变
 */
ALWAYS_HIDDEN UInt64 GetCrystalModuleId()
{
    static const UInt64 id = GetGlobalIdSrc().fetch_add(1, std::memory_order_release) + 1;
    return id;
}

/*
 * 注册当前模块池化对象的进程退出清理委托
 * @param deleg 由KERNEL_CREATE_CLOSURE_DELEGATE创建的委托, 控制器接管其所有权
 */
ALWAYS_HIDDEN void RegisterGlobalObjLife(void *deleg)
{
    GetHttpPerfGlobalLifeCtrl().Register(reinterpret_cast<KERNEL_NS::IDelegate<void> *>(deleg));
}

/*
 * 开关当前模块的全局对象退出清理
 * @param enable true允许进程退出时执行已注册委托, false禁止执行
 */
ALWAYS_HIDDEN void EnableGlobalLife(bool enable)
{
    GetHttpPerfGlobalLifeCtrl().Enable(enable);
}

KERNEL_END

namespace
{
    // 通用压测日志的RTTI标签, 无状态且不实例化
    struct HttpPerf
    {
    };

    // 服务端生命周期日志的RTTI标签, 无状态且不实例化
    struct HttpPerfServer
    {
    };

    // 客户端测量日志的RTTI标签, 无状态且不实例化
    struct HttpPerfClient
    {
    };

    // 压测进程参数; 所有字段仅在owner协程启动前读取, 运行期间不修改
    struct HttpPerfOptions
    {
        // true为监听进程, false为请求进程
        bool _server = false;
        // 服务端绑定地址或客户端目标地址, 仅支持IPv4/主机名, 不拥有外部资源
        KERNEL_NS::LibString _host;
        // 监听或目标TCP端口, 有效范围[1, 65535]
        Int32 _port = 18080;
        // 客户端并发worker数, 每个worker任一时刻最多一个在途请求
        Int32 _clients = 50;
        // 客户端测量时长或服务端监听运行时长, 单位秒
        Int32 _runSeconds = 10;
        // 客户端正式测量前的连接建立与预热时长, 单位秒
        Int32 _warmupSeconds = 3;
    };

    // 单owner线程统计状态; 延迟样本仅在测量窗口内追加, 窗口结束后排序
    struct HttpPerfStats
    {
        // 成功且HTTP状态为200、body为hello的请求延迟, 单位纳秒
        std::vector<UInt64> _latencyNs;
        // 测量窗口内成功请求数, 是QPS的分子
        UInt64 _success = 0;
        // 测量窗口内失败请求数, 不进入延迟样本
        UInt64 _failed = 0;
        // 预热阶段失败数, 用于识别建连风暴和暖机异常
        UInt64 _warmupFailed = 0;
        // 首次失败的框架状态码, Status::Success表示尚未出现框架错误
        Int32 _firstErr = Status::Success;
        // 首次非200响应的HTTP状态码, 0表示尚未出现非200响应
        Int32 _firstHttpStatus = 0;
    };

    /*
     * 向标准输出写入命令结果或用法, 该通道只承载程序输出, 业务诊断统一走CLOG
     * @param text 待完整写入的文本, 调用方持有内容且函数返回前保持有效
     */
    void WriteProgramOutput(const KERNEL_NS::LibString &text)
    {
        std::fwrite(text.data(), 1, text.size(), stdout);
        std::fwrite("\n", 1, 1, stdout);
        std::fflush(stdout);
    }

    /*
     * 判断命令行是否包含指定开关
     * @param argc main传入的参数数量, 必须非负
     * @param argv main传入的参数数组, 生命周期覆盖整个进程
     * @param name 不带前导横线的开关名, 例如help
     * @return true表示存在--name, false表示不存在
     */
    bool HasOption(int argc, char const *argv[], const char *name)
    {
        KERNEL_NS::LibString expected;
        expected.AppendFormat("--%s", name);
        for(int idx = 1; idx < argc; ++idx)
        {
            if(std::strcmp(argv[idx], expected.c_str()) == 0)
                return true;
        }
        return false;
    }

    /*
     * 读取--name=value形式的字符串参数
     * @param argc main传入的参数数量, 必须非负
     * @param argv main传入的参数数组, 仅读取且不接管内存
     * @param name 不带前导横线的参数名
     * @param defaultValue 参数缺失时返回的默认值, 可为NULL表示该参数无默认值
     * @return 指向argv或defaultValue的只读字符串, 参数缺失且无默认值时为NULL, 调用方不得释放
     */
    const char *GetOption(int argc, char const *argv[], const char *name, const char *defaultValue)
    {
        KERNEL_NS::LibString prefix;
        prefix.AppendFormat("--%s=", name);
        const size_t prefixSize = prefix.size();
        for(int idx = 1; idx < argc; ++idx)
        {
            if(std::strncmp(argv[idx], prefix.c_str(), prefixSize) == 0)
                return argv[idx] + prefixSize;
        }
        return defaultValue;
    }

    /*
     * 解析并校验一个有界十进制整数参数
     * @param argc main传入的参数数量, 必须非负
     * @param argv main传入的参数数组, 仅读取且不接管内存
     * @param name 不带前导横线的参数名, 用于错误定位
     * @param defaultValue 参数缺失时使用的默认值
     * @param minValue 可接受的最小值(含)
     * @param maxValue 可接受的最大值(含)
     * @param value 输出解析结果, 失败时保持为defaultValue
     * @return true表示缺失并已取默认值或解析成功, false表示格式错误或越界
     */
    bool ParseIntOption(int argc, char const *argv[], const char *name, Int32 defaultValue
        , Int32 minValue, Int32 maxValue, Int32 &value)
    {
        value = defaultValue;
        const char *raw = GetOption(argc, argv, name, NULL);
        if(!raw)
            return true;

        errno = 0;
        char *end = NULL;
        const long long parsed = std::strtoll(raw, &end, 10);
        if((errno == ERANGE) || (end == raw) || !end || (*end != '\0')
            || (parsed < minValue) || (parsed > maxValue))
        {
            CLOG_ERROR_GLOBAL(HttpPerf, "invalid option --%s=%s, expected integer in [%d, %d]"
                , name, raw, minValue, maxValue);
            return false;
        }

        value = static_cast<Int32>(parsed);
        return true;
    }

    /*
     * 按进程角色解析命令行; 两个可执行文件共享同一实现但只使用各自相关字段
     * @param argc main传入的参数数量, 必须非负
     * @param argv main传入的参数数组, 仅读取且不接管内存
     * @param isServer true解析监听参数, false解析并发与测量参数
     * @param options 输出完整参数, host带角色默认值, port默认18080
     * @return Status::Success成功, Status::ParamError表示任一参数非法
     */
    Int32 ParseOptions(int argc, char const *argv[], bool isServer, HttpPerfOptions &options)
    {
        options._server = isServer;
        options._host = GetOption(argc, argv, "host", isServer ? "0.0.0.0" : "127.0.0.1");
        options._runSeconds = isServer ? 30 : 10;

        bool ok = ParseIntOption(argc, argv, "port", 18080, 1, 65535, options._port);
        ok = ParseIntOption(argc, argv, "seconds", options._runSeconds, 1, 3600, options._runSeconds) && ok;
        if(!isServer)
        {
            ok = ParseIntOption(argc, argv, "clients", 50, 1, 10000, options._clients) && ok;
            ok = ParseIntOption(argc, argv, "warmup", 3, 0, 300, options._warmupSeconds) && ok;
        }

        if(options._host.empty())
        {
            CLOG_ERROR_GLOBAL(HttpPerf, "host must not be empty");
            return Status::ParamError;
        }
        return ok ? Status::Success : Status::ParamError;
    }

    /*
     * 输出与当前可执行文件角色匹配的命令行用法
     * @param isServer true输出服务端参数, false输出客户端参数
     */
    void PrintUsage(bool isServer)
    {
        if(isServer)
        {
            WriteProgramOutput("Usage: http_perf_server [--host=0.0.0.0] [--port=18080] [--seconds=30]");
        }
        else
        {
            WriteProgramOutput("Usage: http_perf_client [--host=127.0.0.1] [--port=18080] [--clients=50] [--seconds=10] [--warmup=3]");
        }
    }

    /*
     * 验证单次响应并累计当前阶段数据; 只在owner poller调用, 因此容器和计数无需锁
     * @param stats 进程级统计状态, 生命周期覆盖全部worker及最终汇总
     * @param success 仅当框架成功、HTTP 200且body为hello时为true
     * @param inMeasurement 请求必须从发起到完成均处于正式测量窗口才为true
     * @param elapsedNs 单次请求从调用Request前到响应协程恢复后的单调时钟纳秒数
     * @param errCode 框架返回的Status错误码, 成功时为Status::Success
     * @param httpStatus HTTP响应状态码, 无响应时为0
     */
    void AccumulateResult(HttpPerfStats &stats, bool success, bool inMeasurement, UInt64 elapsedNs
        , Int32 errCode, Int32 httpStatus)
    {
        if(!success)
        {
            if(stats._firstErr == Status::Success)
                stats._firstErr = errCode;
            if((stats._firstHttpStatus == 0) && (httpStatus != 200))
                stats._firstHttpStatus = httpStatus;
        }

        if(!inMeasurement)
        {
            if(!success)
                ++stats._warmupFailed;
            return;
        }

        if(!success)
        {
            ++stats._failed;
            return;
        }

        ++stats._success;
        stats._latencyNs.push_back(elapsedNs);
    }

    /*
     * 测量结束后排序样本并输出一行JSON; 排序不参与QPS测量窗口
     * @param options 已校验的客户端参数, 用于标记目标和并发数
     * @param stats 完成全部worker后的统计状态, 函数会对延迟样本原地排序
     * @param elapsedNs 正式测量窗口的单调时钟实际纳秒数, 必须大于0
     */
    void OutputClientResult(const HttpPerfOptions &options, HttpPerfStats &stats, UInt64 elapsedNs)
    {
        std::sort(stats._latencyNs.begin(), stats._latencyNs.end());

        UInt64 totalNs = 0;
        for(const UInt64 sample : stats._latencyNs)
            totalNs += sample;

        const double sampleCount = static_cast<double>(stats._latencyNs.size());
        const double minMs = stats._latencyNs.empty() ? 0.0 : static_cast<double>(stats._latencyNs.front()) / 1000000.0;
        const double maxMs = stats._latencyNs.empty() ? 0.0 : static_cast<double>(stats._latencyNs.back()) / 1000000.0;
        const double avgMs = stats._latencyNs.empty() ? 0.0 : static_cast<double>(totalNs) / sampleCount / 1000000.0;
        double medianMs = 0.0;
        if(!stats._latencyNs.empty())
        {
            const size_t middle = stats._latencyNs.size() / 2;
            const UInt64 upper = stats._latencyNs[middle];
            const UInt64 lower = (stats._latencyNs.size() % 2 == 0) ? stats._latencyNs[middle - 1] : upper;
            medianMs = (static_cast<long double>(lower) + static_cast<long double>(upper)) / 2000000.0;
        }

        const double elapsedSeconds = static_cast<double>(elapsedNs) / 1000000000.0;
        const double qps = (elapsedSeconds > 0.0) ? static_cast<double>(stats._success) / elapsedSeconds : 0.0;
        const bool ok = (stats._success > 0) && (stats._failed == 0);
        KERNEL_NS::LibString output;
        output.AppendFormat("HTTP_PERF_RESULT {\"ok\":%s,\"target\":\"http://%s:%d/hello\",\"clients\":%d"
            ",\"elapsed_ms\":%.3f,\"success\":%llu,\"failed\":%llu,\"warmup_failed\":%llu"
            ",\"qps\":%.3f,\"latency_ms\":{\"min\":%.3f,\"max\":%.3f,\"avg\":%.3f,\"median\":%.3f}"
            ",\"first_error\":%d,\"first_http_status\":%d}"
            , ok ? "true" : "false", options._host.c_str(), options._port
            , options._clients, elapsedSeconds * 1000.0, stats._success, stats._failed, stats._warmupFailed
            , qps, minMs, maxMs, avgMs, medianMs, stats._firstErr, stats._firstHttpStatus);
        WriteProgramOutput(output);
    }

    /*
     * 在owner poller上关闭并释放服务端; Shutdown只发起关闭, 本函数显式等待最终退出
     * @param server 已初始化或部分初始化的服务端, 调用后所有权被消耗且不得再访问
     */
    KERNEL_NS::CoTask<void> ShutdownServer(KERNEL_NS::IHttpServer *server)
    {
        server->Shutdown();
        while(!server->IsReadyExit())
            co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(10));
        server->Release();
    }

    /*
     * 运行固定时长HTTP监听, /hello返回固定5字节body
     * @param owner 当前协程所属owner poller, 生命周期由外层进程事件循环持有
     * @param pollerMgr 已启动的网络管理器, 由外层在协程结束后关闭并释放
     * @param options 已校验的服务端参数, 仅在监听期间只读访问
     * @return Status::Success表示监听及关闭完成, 其他值为初始化或监听错误码
     */
    KERNEL_NS::CoTask<Int32> RunServer(KERNEL_NS::Poller *owner, KERNEL_NS::IPollerMgr *pollerMgr
        , const HttpPerfOptions &options)
    {
        auto *factory = KERNEL_NS::HttpServerFactory::FactoryCreate();
        auto *serverObj = factory ? factory->Create() : NULL;
        auto *server = serverObj ? serverObj->CastTo<KERNEL_NS::IHttpServer>() : NULL;
        if(factory)
            factory->Release();
        if(!server)
        {
            CLOG_ERROR_GLOBAL(HttpPerfServer, "create http server failed");
            co_return Status::Failed;
        }

        server->SetPollerMgr(pollerMgr);
        server->SetPoller(owner);
        // 长连接压测期间不按固定30秒生命周期断连; 这是隔离的测试进程, 不作为公网服务配置
        server->SetSessionLifetime(0);
        server->SetMaxSessionCount(0);
        server->SetGracefulCloseTimingForTest(20, 10000);
        server->Get("/hello", [](KERNEL_NS::HttpRequest *req, KERNEL_NS::HttpResponse *response) -> KERNEL_NS::CoTask<void>
        {
            response->SetBody("hello");
            co_return;
        });

        Int32 err = server->Init();
        if(err == Status::Success)
            err = server->Start();
        if(err != Status::Success)
        {
            CLOG_ERROR_GLOBAL(HttpPerfServer, "init or start http server failed err:%d", err);
            co_await ShutdownServer(server);
            co_return err;
        }

        KERNEL_NS::LibString listenUrl;
        listenUrl.AppendFormat("http://%s:%d", options._host.c_str(), options._port);
        auto listenResult = co_await server->AddListen(listenUrl);
        if(listenResult._errCode != Status::Success)
        {
            CLOG_ERROR_GLOBAL(HttpPerfServer, "listen %s failed err:%d", listenUrl.c_str(), listenResult._errCode);
            co_await ShutdownServer(server);
            co_return listenResult._errCode;
        }

        CLOG_INFO_GLOBAL(HttpPerfServer, "HTTP_PERF_SERVER_READY listen:%s linker:id=1,count=1 data_transfer:id=2,count=4"
            , listenUrl.c_str());
        co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromSeconds(options._runSeconds));
        co_await ShutdownServer(server);
        CLOG_INFO_GLOBAL(HttpPerfServer, "HTTP_PERF_SERVER_DONE");
        co_return Status::Success;
    }

    /*
     * 先建立一条连接并校验协议响应, 避免服务未就绪时把连接拒绝计入正式性能数据
     * @param client 已在owner poller初始化的客户端, 本函数不取得所有权
     * @param lastErr 输出最后一次框架错误码, 供失败诊断
     * @param lastStatus 输出最后一次HTTP状态码, 无响应时为0
     * @return true表示收到200/hello, false表示有限次尝试后仍未就绪
     */
    KERNEL_NS::CoTask<bool> ProbeServer(KERNEL_NS::IHttpClient *client, Int32 &lastErr, Int32 &lastStatus)
    {
        lastErr = Status::Success;
        lastStatus = 0;
        for(Int32 idx = 0; idx < 50; ++idx)
        {
            auto result = co_await client->Request(KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/hello"));
            lastErr = result._errCode;
            lastStatus = result.GetStatusCode();
            if((result._errCode == Status::Success) && (lastStatus == 200) && (result.GetBody() == "hello"))
                co_return true;
            co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(100));
        }
        co_return false;
    }

    /*
     * 驱动Keep-Alive并发worker, 统计完整落在测量窗口内的成功端到端请求
     * @param pollerMgr 已启动的网络管理器, 由外层在协程结束后关闭并释放
     * @param options 已校验的客户端参数, 生命周期覆盖所有worker
     * @return Status::Success表示测量期全部请求有效, Status::Failed表示无成功样本或存在失败
     */
    KERNEL_NS::CoTask<Int32> RunClient(KERNEL_NS::IPollerMgr *pollerMgr, const HttpPerfOptions &options)
    {
        KERNEL_NS::LibString baseUrl;
        baseUrl.AppendFormat("http://%s:%d", options._host.c_str(), options._port);
        auto client = KERNEL_NS::HttpClientFactory::Create(pollerMgr, baseUrl);
        if(!client)
        {
            CLOG_ERROR_GLOBAL(HttpPerfClient, "create http client failed target:%s", baseUrl.c_str());
            co_return Status::Failed;
        }

        client->SetTimeout(KERNEL_NS::TimeSlice::FromSeconds(10));
        client->SetKeepAlivePool(true);
        client->SetPoolIdleTimeout((options._warmupSeconds + options._runSeconds + 60) * 1000LL);
        client->SetPoolMaxIdlePerHost(options._clients);
        client->SetMaxInFlightRequests(std::max<Int32>(1024, options._clients + 16));
        // 默认每origin仅8连接会使高并发排队; 压测要求由worker数直接控制在途请求数
        client->SetMaxActiveConnectionsPerOrigin(0);
        client->SetGracefulCloseTimingForTest(20, 10000);

        Int32 err = client->Init();
        if(err != Status::Success)
        {
            CLOG_ERROR_GLOBAL(HttpPerfClient, "init http client failed err:%d target:%s", err, baseUrl.c_str());
            co_await client->Shutdown();
            co_return err;
        }

        Int32 probeErr = Status::Success;
        Int32 probeStatus = 0;
        if(!co_await ProbeServer(client.AsSelf(), probeErr, probeStatus))
        {
            CLOG_ERROR_GLOBAL(HttpPerfClient, "probe server failed target:%s err:%d http_status:%d"
                , baseUrl.c_str(), probeErr, probeStatus);
            co_await client->Shutdown();
            co_return Status::Failed;
        }

        HttpPerfStats stats;
        const UInt64 reserveSamples = static_cast<UInt64>(options._clients)
            * static_cast<UInt64>(std::max<Int32>(1, options._runSeconds)) * 100ULL;
        stats._latencyNs.reserve(static_cast<size_t>(std::max<UInt64>(4096, reserveSamples)));

        // 0=预热, 1=正式测量, 2=停止; 所有读写均位于owner poller, 无需原子或锁
        Int32 phase = 0;
        Int32 finishedWorkers = 0;
        auto *clientRaw = client.AsSelf();
        auto worker = [clientRaw, &phase, &stats, &finishedWorkers]() -> KERNEL_NS::CoTask<void>
        {
            while(phase != 2)
            {
                const bool startsInMeasurement = phase == 1;
                auto *request = KERNEL_NS::HttpGet::NewThreadLocal_HttpGet("/hello");
                const auto begin = std::chrono::steady_clock::now();
                auto result = co_await clientRaw->Request(request);
                const auto end = std::chrono::steady_clock::now();
                const UInt64 elapsedNs = static_cast<UInt64>(std::chrono::duration_cast<std::chrono::nanoseconds>(end - begin).count());
                const bool success = (result._errCode == Status::Success)
                    && (result.GetStatusCode() == 200) && (result.GetBody() == "hello");
                const bool completeInMeasurement = startsInMeasurement && (phase == 1);
                AccumulateResult(stats, success, completeInMeasurement, elapsedNs, result._errCode, result.GetStatusCode());
            }
            ++finishedWorkers;
            co_return;
        };

        CLOG_INFO_GLOBAL(HttpPerfClient, "start http benchmark target:%s clients:%d warmup_s:%d duration_s:%d linker:id=1,count=1 data_transfer:id=2,count=2"
            , baseUrl.c_str(), options._clients, options._warmupSeconds, options._runSeconds);

        // 1. 分批启动worker, 将高并发建连摊到多个owner循环, 避免瞬时打满listen backlog
        for(Int32 idx = 0; idx < options._clients; ++idx)
        {
            KERNEL_NS::RunRightNow(worker);
            if(((idx + 1) % 64 == 0) && (idx + 1 < options._clients))
                co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(20));
        }

        // 2. 预热连接池; 预热完成的请求即使晚到也不会进入正式样本
        if(options._warmupSeconds > 0)
            co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromSeconds(options._warmupSeconds));

        // 3. 开始测量; 起点在phase切换后立即读取, QPS分母使用实际窗口而非名义整数秒
        phase = 1;
        const auto measureBegin = std::chrono::steady_clock::now();
        co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromSeconds(options._runSeconds));
        const auto measureEnd = std::chrono::steady_clock::now();
        phase = 2;
        const UInt64 measuredNs = static_cast<UInt64>(std::chrono::duration_cast<std::chrono::nanoseconds>(measureEnd - measureBegin).count());

        // 4. 等所有worker完成最后一个在途请求, 再关闭client, 防止请求协程访问已释放统计状态
        while(finishedWorkers != options._clients)
            co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(10));
        co_await client->Shutdown();

        OutputClientResult(options, stats, measuredNs);
        if((stats._success == 0) || (stats._failed != 0))
        {
            CLOG_ERROR_GLOBAL(HttpPerfClient, "benchmark has failures success:%llu failed:%llu first_err:%d first_http_status:%d"
                , stats._success, stats._failed, stats._firstErr, stats._firstHttpStatus);
            co_return Status::Failed;
        }
        co_return Status::Success;
    }

    /*
     * 验证过对齐池化对象及原始内存的分配/Realloc/释放, 默认不参与性能测试
     * @return Status::Success表示全部对齐与数据完整性检查通过, Status::FatalError表示布局或复制错误
     */
    Int32 RunMemoryAlignmentSelfTest()
    {
        // 1. 同批创建多个过对齐对象, 覆盖连续block、扩容和逆序释放, 防止只验证首块地址
        std::vector<KERNEL_NS::CoLockerInfo *> objects;
        objects.reserve(256);
        for(Int32 idx = 0; idx < 256; ++idx)
        {
            auto *obj = KERNEL_NS::CoLockerInfo::New_CoLockerInfo();
            objects.push_back(obj);
            if((reinterpret_cast<std::uintptr_t>(obj) % __MEMORY_ALIGN_BYTES__) != 0)
            {
                CLOG_ERROR_GLOBAL(HttpPerf, "over-aligned object address invalid obj:%p alignment:%llu"
                    , obj, static_cast<UInt64>(__MEMORY_ALIGN_BYTES__));
                for(auto *allocated : objects)
                    KERNEL_NS::CoLockerInfo::Delete_CoLockerInfo(allocated);
                return Status::FatalError;
            }
        }
        for(auto iter = objects.rbegin(); iter != objects.rend(); ++iter)
            KERNEL_NS::CoLockerInfo::Delete_CoLockerInfo(*iter);

        // 2. 同时覆盖池内小块与超过2MB的系统块; Realloc后原负载首尾字节必须保持
        const UInt64 sizes[] = {1, 8, 40, 64, 256, 4096, 3ULL * 1024 * 1024};
        for(const UInt64 oldBytes : sizes)
        {
            for(Int32 mode = 0; mode < 2; ++mode)
            {
                const bool useMt = mode == 1;
                void *raw = useMt ? KERNEL_ALLOC_MEMORY_MT(oldBytes) : KERNEL_ALLOC_MEMORY_TL(oldBytes);
                if(!raw)
                {
                    CLOG_ERROR_GLOBAL(HttpPerf, "self-test allocation failed bytes:%llu mt:%d", oldBytes, mode);
                    return Status::FatalError;
                }
                std::memset(raw, 0x5a, static_cast<size_t>(oldBytes));

                const UInt64 newBytes = oldBytes + 127;
                void *grown = useMt
                    ? KERNEL_NS::KernelGetDefaultMemoryPool()->Realloc(raw, newBytes)
                    : KERNEL_NS::KernelGetTlsMemoryPool()->ReallocThreadLocal(raw, newBytes);
                if(!grown)
                {
                    CLOG_ERROR_GLOBAL(HttpPerf, "self-test realloc failed old_bytes:%llu mt:%d", oldBytes, mode);
                    return Status::FatalError;
                }

                auto *bytes = reinterpret_cast<Byte8 *>(grown);
                if((bytes[0] != 0x5a) || (bytes[oldBytes - 1] != 0x5a))
                {
                    CLOG_ERROR_GLOBAL(HttpPerf, "self-test data mismatch old_bytes:%llu mt:%d", oldBytes, mode);
                    if(useMt)
                        KERNEL_FREE_MEMORY_MT(grown);
                    else
                        KERNEL_FREE_MEMORY_TL(grown);
                    return Status::FatalError;
                }
                if(useMt)
                    KERNEL_FREE_MEMORY_MT(grown);
                else
                    KERNEL_FREE_MEMORY_TL(grown);
            }
        }

        WriteProgramOutput("HTTP_PERF_SELF_TEST_OK objects=256 raw_cases=14");
        return Status::Success;
    }

    /*
     * 创建独立owner事件循环与网络管理器, 并按角色设置互不共用的Linker/DataTransfer线程
     * @param options 已校验参数, 外层main会等待done后再销毁该引用对象
     * @return Status::Success表示目标协程及网络资源正常关闭, 其他值为首个错误码
     */
    Int32 RunProcess(const HttpPerfOptions &options)
    {
        auto *thread = new KERNEL_NS::LibEventLoopThread([]() {}
            , options._server ? "HttpPerfServerOwner" : "HttpPerfClientOwner");
        thread->Start();

        KERNEL_NS::Poller *owner = NULL;
        const auto pollerDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while(!owner && (std::chrono::steady_clock::now() < pollerDeadline))
        {
            owner = thread->GetPollerNoAsync();
            if(!owner)
                KERNEL_NS::SystemUtil::ThreadSleep(1);
        }
        if(!owner)
        {
            CLOG_ERROR_GLOBAL(HttpPerf, "create owner poller timeout server:%d", options._server ? 1 : 0);
            thread->Close();
            thread->Release();
            return Status::PreparePollerFail;
        }

        std::atomic_bool done{false};
        Int32 result = Status::Failed;
        owner->Push([owner, &options, &done, &result]()
        {
            auto *factory = KERNEL_NS::PollerMgrFactory::FactoryCreate();
            auto *pollerMgrObj = factory ? factory->Create() : NULL;
            auto *pollerMgr = pollerMgrObj ? pollerMgrObj->CastTo<KERNEL_NS::IPollerMgr>() : NULL;
            if(factory)
                factory->Release();
            if(!pollerMgr)
            {
                CLOG_ERROR_GLOBAL(HttpPerf, "create poller manager failed");
                result = Status::Failed;
                done.store(true, std::memory_order_release);
                return;
            }

            KERNEL_NS::NetConfig netConfig;
            netConfig.Linker.Id = 1;
            netConfig.Linker.Count = 1;
            netConfig.DataTransfer.Id = 2;
            netConfig.DataTransfer.Count = options._server ? 4 : 2;
            netConfig.MaxSessionQuantity = 0;
            pollerMgr->SetConfig(netConfig);

            Int32 err = pollerMgr->OnCreated();
            if(err == Status::Success)
                err = pollerMgr->Init();
            if(err == Status::Success)
                err = pollerMgr->Start();
            if(err != Status::Success)
            {
                CLOG_ERROR_GLOBAL(HttpPerf, "start poller manager failed err:%d server:%d", err, options._server ? 1 : 0);
                pollerMgr->Release();
                result = err;
                done.store(true, std::memory_order_release);
                return;
            }

            KERNEL_NS::RunRightNow([owner, pollerMgr, &options, &done, &result]() -> KERNEL_NS::CoTask<void>
            {
                const Int32 runErr = options._server
                    ? co_await RunServer(owner, pollerMgr, options)
                    : co_await RunClient(pollerMgr, options);

                // HTTP对象已显式完成关闭后才能销毁其依赖的网络管理器
                pollerMgr->WillClose();
                pollerMgr->Close();
                pollerMgr->Release();
                result = runErr;
                done.store(true, std::memory_order_release);
            });
        });

        while(!done.load(std::memory_order_acquire))
            KERNEL_NS::SystemUtil::ThreadSleep(1);

        thread->Close();
        thread->Release();
        return result;
    }

    /*
     * 完成内核/日志初始化、参数解析、压测与逆序资源清理
     * @param argc main传入的参数数量, 必须非负
     * @param argv main传入的参数数组, 生命周期覆盖整个进程
     * @param isServer true运行监听角色, false运行压测客户端角色
     * @return Status::Success成功, 其他为参数、初始化或压测失败错误码
     */
    Int32 HttpPerfMain(int argc, char const *argv[], bool isServer)
    {
        // 输出目录中的ini符号链接在部分Windows环境会被视为不受信任装入点, 直接定位仓库真实配置目录
        Int32 err = SERVICE_COMMON_NS::KernelForService::Init(argc, argv, NULL, "/../../../doc/ini/", "Log.yaml"
            , SERVICE_COMMON_NS::KernelFlags::DefaultFlags, false);
        if(err != Status::Success)
            return err;

        SERVICE_COMMON_NS::KernelForService::Start();
        if(HasOption(argc, argv, "self-test"))
        {
            err = RunMemoryAlignmentSelfTest();
            SERVICE_COMMON_NS::KernelForService::Destroy();
            return err;
        }
        if(HasOption(argc, argv, "help"))
        {
            PrintUsage(isServer);
            SERVICE_COMMON_NS::KernelForService::Destroy();
            return Status::Success;
        }

        HttpPerfOptions options;
        err = ParseOptions(argc, argv, isServer, options);
        if(err == Status::Success)
            err = RunProcess(options);
        else
            PrintUsage(isServer);

        SERVICE_COMMON_NS::KernelForService::Destroy();
        return err;
    }

}

/*
 * 独立压测可执行入口; 构建宏决定生成server或client进程
 * @param argc 命令行参数数量, 由操作系统运行时提供
 * @param argv 命令行参数数组, 由操作系统运行时持有
 * @return Status::Success对应进程退出码0, 其他错误码对应非零退出
*/
int main(int argc, char const *argv[])
{
#if defined(HTTP_PERF_SERVER)
    return HttpPerfMain(argc, argv, true);
#else
    return HttpPerfMain(argc, argv, false);
#endif
}
