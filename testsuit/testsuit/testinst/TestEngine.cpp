/*!
 *  MIT License
 *  
 *  Copyright (c) 2020 ericyonng<120453674@qq.com>
 *  
 *  Permission is hereby granted, free of charge, to any person obtaining a copy
 *  of this software and associated documentation files (the "Software"), to deal
 *  in the Software without restriction, including without limitation the rights
 *  to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 *  copies of the Software, and to permit persons to whom the Software is
 *  furnished to do so, subject to the following conditions:
 *  
 *  The above copyright notice and this permission notice shall be included in all
 *  copies or substantial portions of the Software.
 *  
 *  THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 *  IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 *  FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 *  AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 *  LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 *  OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 *  SOFTWARE.
 * 
 * Date: 2022-09-18 13:07:43
 * Author: Eric Yonng
 * Description: 独立NetEngine协议/连接/收发回归, 不启动业务应用或存储组件
*/

#include <pch.h>
#include <testsuit/testinst/TestEngine.h>
#include <service_common/protocol/CrystalProtocol/CrystalProtocolStack.h>
#include <service_common/protocol/CrystalProtocol/CrystalProtocolStackType.h>
#include <kernel/comp/NetEngine/Poller/impl/PollerMgrFactory.h>
#include <kernel/comp/NetEngine/Poller/interface/IPollerMgr.h>
#include <kernel/comp/NetEngine/Poller/impl/Tcp/TcpPollerMgr.h>
#include <kernel/comp/NetEngine/LibPacket.h>
#include <kernel/comp/NetEngine/Poller/Defs/PollerEvent.h>
#include <kernel/comp/Coroutines/Runner.h>
#include <kernel/comp/Coroutines/CoDelay.h>
#include <kernel/comp/thread/LibEventLoopThread.h>
#include <kernel/comp/Poller/Poller.h>
#include <kernel/comp/Utils/SystemUtil.h>
#include <kernel/comp/Utils/SocketUtil.h>
#include <kernel/comp/Utils/RttiUtil.h>
#include <kernel/comp/Log/log.h>
#include <atomic>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace
{
    // 本次独立 NetEngine 回归的失败断言数, 只在测试线程汇总, 不影响其他测试模块
    Int32 s_failCount = 0;

    /*
     * 记录一个断言结果并输出统一日志
     * @param condition 断言是否成立, false 时累加失败数
     * @param name 断言名称, 用于 PASS/FAIL 日志标识
     */
    void CheckNet(bool condition, const char *name)
    {
        if(condition)
            std::printf("[PASS] %s\n", name);
        else
        {
            ++s_failCount;
            std::printf("[FAIL] %s\n", name);
        }
    }
}

KERNEL_BEGIN

// 测试专用的原始字节编解码器: 编码时直接写出负载, 解码时只读取负载;
// 读位置由 CrystalProtocolStack 在 Decode 返回后统一推进, 本类不得重复推进
class EchoCoder : public ICoder
{
    POOL_CREATE_OBJ_DEFAULT_P1(ICoder, EchoCoder);

public:
    /*
     * 构造时按值保留负载, 调用方可在返回后释放自己的字符串
     * @param data 初始测试负载, 由本对象复制持有
     */
    explicit EchoCoder(const LibString &data = "") : _data(data) {}

    // 按对象池约定归还当前实例, 不退化为裸 delete
    void Release() override { EchoCoder::DeleteThreadLocal_EchoCoder(this); }

    /*
     * 将负载写入 MT 发送流, 空负载合法且不写任何字节
     * @param stream 输出流, 由调用方持有, 本函数仅追加数据
     * @return true 表示写入成功; false 表示底层写流失败
     */
    bool Encode(LibStream<_Build::MT> &stream) const override { return _Encode(stream); }

    /*
     * 将负载写入 TL 发送流, 空负载合法且不写任何字节
     * @param stream 输出流, 由调用方持有, 本函数仅追加数据
     * @return true 表示写入成功; false 表示底层写流失败
     */
    bool Encode(LibStream<_Build::TL> &stream) const override { return _Encode(stream); }

    /*
     * 从 MT 只读流读取全部负载, 读位置由协议栈后续统一推进
     * @param stream 输入流, 仅用于读取, 本函数不释放也不移动读位置
     * @return true 表示当前负载已接受
     */
    bool Decode(const LibStream<_Build::MT> &stream) override { return _Decode(stream); }

    /*
     * 从 TL 只读流读取全部负载, 读位置由协议栈后续统一推进
     * @param stream 输入流, 仅用于读取, 本函数不释放也不移动读位置
     * @return true 表示当前负载已接受
     */
    bool Decode(const LibStream<_Build::TL> &stream) override { return _Decode(stream); }

    /*
     * 从 MT 可写流读取全部负载, 接口语义与只读重载一致, 不修改流状态
     * @param stream 输入流, 仅用于读取, 本函数不释放也不移动读位置
     * @return true 表示当前负载已接受
     */
    bool Decode(LibStream<_Build::MT> &stream) override { return _Decode(stream); }

    /*
     * 从 TL 可写流读取全部负载, 接口语义与只读重载一致, 不修改流状态
     * @param stream 输入流, 仅用于读取, 本函数不释放也不移动读位置
     * @return true 表示当前负载已接受
     */
    bool Decode(LibStream<_Build::TL> &stream) override { return _Decode(stream); }

    /*
     * 返回内部负载的只读引用, 调用方不得在当前 coder 回收后继续访问
     * @return 当前完整负载的常量引用, 生命周期与本实例一致
     */
    const LibString &GetData() const { return _data; }

private:
    /*
     * 公共编码实现, 仅当负载非空时写流, 避免对空指针执行写操作
     * @tparam StreamType 输出流类型, 需支持 Write(data, len), 由调用方保证生命周期
     * @param stream 输出流, 本函数只追加当前负载
     * @return true 表示写入成功或负载为空; false 表示底层写流失败
     */
    template<typename StreamType>
    bool _Encode(StreamType &stream) const
    {
        return _data.empty() || stream.Write(_data.data(), static_cast<Int64>(_data.size()));
    }

    /*
     * 公共解码实现, 复制当前可读负载, 协议栈负责后续流位置推进
     * @tparam StreamType 输入流类型, 需支持 GetReadableSize/GetReadBegin, 调用方保证生命周期
     * @param stream 输入流, 仅读取当前负载, 本函数不移动读位置
     * @return true 表示当前负载已接受
     */
    template<typename StreamType>
    bool _Decode(StreamType &stream)
    {
        const UInt64 bytes = stream.GetReadableSize();
        if(bytes != 0)
            _data.AppendData(stream.GetReadBegin(), static_cast<Int64>(bytes));
        return true;
    }

private:
    // 当前报文的完整负载, 由本对象持有, 随对象池实例回收而释放
    LibString _data;
};

// EchoCoder 的对象池工厂; 协议栈收到 EchoOpcode 后通过它创建解码器实例
class EchoCoderFactory : public ICoderFactory
{
    POOL_CREATE_OBJ_DEFAULT_P1(ICoderFactory, EchoCoderFactory);

public:
    // 将工厂自身归还对象池, 不转移未创建的 coder 所有权
    void Release() override { EchoCoderFactory::DeleteThreadLocal_EchoCoderFactory(this); }

    /*
     * 创建空负载解码器, 由协议栈完成解码并释放
     * @return 新 EchoCoder 实例, 所有权移交协议栈; 分配失败时返回空指针
     */
    ICoder *Create() const override
    {
        return EchoCoder::NewThreadLocal_EchoCoder();
    }

    /*
     * 复制已有 EchoCoder 的负载; 非 EchoCoder 输入退化为空负载, 避免类型误用
     * @param coder 待复制的解码器, 可为空, 本函数不取得其释放责任
     * @return 负载副本, 所有权移交调用方; 无有效输入时返回空负载实例
     */
    ICoder *Create(const ICoder *coder) const override
    {
        auto *echo = coder ? KERNEL_NS::KernelCastTo<EchoCoder>(coder) : NULL;
        return echo ? EchoCoder::NewThreadLocal_EchoCoder(echo->GetData()) : EchoCoder::NewThreadLocal_EchoCoder();
    }
};

// 独立回显测试的 Session 桥接器: 负责协议栈选择、Session/Poller 映射和报文收发;
// 所有可变状态只在注入的 owner Poller 上访问, _stack 由测试协程持有并保证晚于本对象销毁
class EchoSessionBridge : public ISessionBridge
{
    POOL_CREATE_OBJ_DEFAULT_P1(ISessionBridge, EchoSessionBridge);

public:
    /*
     * 绑定协议栈和收发角色, 本对象不接管协议栈释放责任
     * @param stack 非拥有协议栈指针, 调用方必须保证其生命周期覆盖本桥接器
     * @param isServer true 表示服务端回显, false 表示客户端校验回显
     */
    EchoSessionBridge(IProtocolStack *stack, bool isServer)
        : ISessionBridge(KERNEL_NS::RttiUtil::GetTypeId<EchoSessionBridge>())
        , _stack(stack)
        , _isServer(isServer)
    {
    }

    // 在 owner Poller 上将桥接器归还对象池, 调用前必须先关闭并等待全部 Session 退出
    void Release() override { EchoSessionBridge::DeleteThreadLocal_EchoSessionBridge(this); }

    /*
     * 为 Session 提供协议栈; 当前实现所有 Session 共享无状态栈, 报文状态由 NetEngine 隔离
     * @param session 当前会话, 本实现不读取其成员
     * @return 构造时绑定的非拥有协议栈指针
     */
    IProtocolStack *GetProtocolStack(LibSession *session) override
    {
        (void)session;
        return _stack;
    }

    /*
     * 向指定 Session 投递一个回显包, sessionId 必须已在创建事件中登记 Poller
     * @param sessionId 目标数据 Session ID, 不能是监听 Session ID
     * @param data 回显负载, 按值复制到 EchoCoder
     * @return true 表示报文已提交到目标 Poller; false 表示映射缺失或分配失败
     */
    bool SendEcho(UInt64 sessionId, const LibString &data)
    {
        // 1.先定位目标 Poller; 映射缺失说明 Session 已销毁或尚未创建, 此时分配报文只会浪费资源
        auto iter = _sessionPollers.find(sessionId);
        if(iter == _sessionPollers.end())
        {
            CLOG_ERROR("send echo missing poller session id:%llu", sessionId);
            return false;
        }

        // 2.分配报文并复制负载, SetCoder 后 coder 的所有权交给 packet, 避免调用方承担释放责任
        auto *packet = LibPacket::New_LibPacket();
        if(!packet)
        {
            CLOG_ERROR("create echo packet fail session id:%llu", sessionId);
            return false;
        }
        packet->SetSessionId(sessionId);
        packet->SetOpcode(EchoOpcode());
        packet->SetPacketId(1);
        packet->SetCoder(EchoCoder::NewThreadLocal_EchoCoder(data));

        // 3.沿创建 Session 时记录的 Poller 定向提交; 提交成功不代表对端已收到, 完成由回显回调确认
        _tcpPollerMgr->PostSend(iter->second, sessionId, packet);
        return true;
    }

    /*
     * 查询已收到有效回显的 Session 数量; 同一 Session 的重复回显只计一次
     * @return 已通过固定负载校验的去重 Session 数量
     */
    UInt64 GetEchoedSessionCount() const { return _echoedSessions.size(); }

    /*
     * 查询当前登记的监听及数据 Session 总数, 清理时需等待其归零后再 Release
     * @return 未销毁 Session 数量
     */
    UInt64 GetLiveSessionCount() const { return _sessionPollers.size(); }

    // 对全部登记 Session 投递关闭请求; 先复制映射, 避免事件回调修改容器影响遍历
    void CloseAllSessions()
    {
        // 1.先复制 Session/Poller 映射, 固定本次关闭集合, 避免销毁事件修改容器导致迭代器失效
        std::vector<std::pair<UInt64, UInt64>> sessions;
        sessions.reserve(_sessionPollers.size());
        for(const auto &iter : _sessionPollers)
            sessions.push_back(iter);

        // 2.逐个定向提交关闭; 监听器直接禁写, 数据连接保留写侧排空已提交响应的机会
        for(const auto &item : sessions)
        {
            const bool isLinker = _linkers.find(item.first) != _linkers.end();
            _tcpPollerMgr->PostCloseSession(item.second, 0, this, item.first, 0, true, isLinker);
        }
    }

    /*
     * 测试专用 opcode, 与现有业务 opcode 隔离, 同时用于注册 EchoCoderFactory
     * @return 固定值 42
     */
    static Int32 EchoOpcode() { return 42; }

protected:
    /*
     * 处理完整回显包: 服务端原样回发, 客户端验证固定负载
     * @param opcode 当前报文 opcode, 仅接受 EchoOpcode
     * @param sessionId 报文所属数据 Session ID
     * @param packet 当前报文, 本函数取得释放责任并在处理后释放
     */
    void _OnPacketHandle(Int32 opcode, UInt64 sessionId, LibPacket *&packet) override
    {
        // 1.先校验 opcode 与 coder 类型; 不符合回显协议时立即释放输入包, 不进入角色处理
        auto *coder = packet ? packet->GetCoder<EchoCoder>() : NULL;
        if((opcode != EchoOpcode()) || !coder)
        {
            CLOG_ERROR("unexpected echo packet opcode:%d, session id:%llu", opcode, sessionId);
            if(packet)
                packet->Release();
            return;
        }

        // 2.服务端复制负载后回发, 客户端只接受固定测试负载; 不一致的数据不得提前标记完成
        if(_isServer)
        {
            const LibString data = coder->GetData();
            if(!SendEcho(sessionId, data))
                CLOG_ERROR("echo response send fail session id:%llu", sessionId);
        }
        else if(coder->GetData() == "net-engine-echo")
        {
            // 按 sessionId 去重记录有效回显, 防止同一连接重复包被误算成其他 Session 成功
            _echoedSessions.insert(sessionId);
        }

        // 3.无论回发是否成功都释放输入包; 回发报文拥有独立 coder, 不与输入包共享释放责任
        packet->Release();
    }

    /*
     * 记录 Session 到 Poller 的映射, 后续发送和关闭必须沿该 Poller 投递
     * @param ev 会话创建事件, 由框架持有, 本函数只读取不释放; 监听 Session 会单独标记
     */
    void _OnSessionCreated(PollerEvent *&ev) override
    {
        auto *created = ev->CastTo<SessionCreatedEvent>();
        _sessionPollers[created->_sessionId] = created->_sessionPollerId;
        if(created->_isLinker)
            _linkers.insert(created->_sessionId);
    }

    /*
     * 销毁事件只负责移除登记, 清理逻辑据此等待所有 Session 真正退出后再释放桥接器
     * @param ev 会话销毁事件, 由框架持有, 本函数只读取不释放
     */
    void _OnSessionDestroy(PollerEvent *&ev) override
    {
        auto *destroyed = ev->CastTo<SessionDestroyEvent>();
        _sessionPollers.erase(destroyed->_sessionId);
        _linkers.erase(destroyed->_sessionId);
    }

private:
    // 非拥有的协议栈指针, 生命周期由 RunEchoTest 的栈上对象保证, 不在此处释放
    IProtocolStack *_stack;
    // true 表示服务端回显, false 表示客户端等待并校验回显
    bool _isServer;
    // 已收到正确固定负载的 SessionId 集合, 仅 owner Poller 读写, 用于多 Session 去重统计
    std::unordered_set<UInt64> _echoedSessions;
    // SessionId 到 PollerId 的映射, 用于定向 PostSend/PostCloseSession
    std::unordered_map<UInt64, UInt64> _sessionPollers;
    // 监听 Session 集合, 关闭监听器与关闭普通数据连接时使用不同的写侧禁用策略
    std::unordered_set<UInt64> _linkers;
};

KERNEL_END

namespace
{
    /*
     * 在 owner Poller 上执行完整回显流程: 启动监听和客户端、发送固定负载、等待回显,
     * 再关闭全部 Session 并释放桥接器; 调用方必须 co_await 驱动至完成
     * @param owner 桥接器及协程所属 Poller, 负责所有状态变更和释放
     * @param pollerMgr 网络管理器, 提供配置及 TCP Poller, 调用方持有并保证其生命周期覆盖测试
     * @return Status::Success 表示回显与清理完成; 其他值表示初始化、连接、超时或清理失败
     */
    KERNEL_NS::CoTask<Int32> RunEchoTest(KERNEL_NS::Poller *owner, KERNEL_NS::IPollerMgr *pollerMgr)
    {
        // 1.创建服务端/客户端协议栈; 栈放在协程帧上, 生命周期自然覆盖本协程内创建的桥接器
        SERVICE_COMMON_NS::CrystalProtocolStack serverStack(SERVICE_COMMON_NS::CrystalProtocolStackType::CRYSTAL_PROTOCOL);
        SERVICE_COMMON_NS::CrystalProtocolStack clientStack(SERVICE_COMMON_NS::CrystalProtocolStackType::CRYSTAL_PROTOCOL);
        // 关闭协议日志委托, 保持回显断言日志简洁, 不改变协议收发行为
        auto noLog = []() -> bool { return false; };
        serverStack.SetOpenPorotoLog(noLog);
        clientStack.SetOpenPorotoLog(noLog);

        // 2.为测试 opcode 注册 EchoCoder 工厂; 协议栈只有这样才能把线上字节还原成可校验报文
        auto *coderFactory = KERNEL_NS::EchoCoderFactory::NewThreadLocal_EchoCoderFactory();
        if(!coderFactory)
            co_return Status::Error;
        serverStack.RegisterCoderFactory(KERNEL_NS::EchoSessionBridge::EchoOpcode(), coderFactory);

        // 3.创建并绑定双端桥接器; 桥接器只保存非拥有协议栈指针, 实际状态都归属当前 owner Poller
        auto *tcpMgr = pollerMgr->GetComp<KERNEL_NS::TcpPollerMgr>();
        auto *server = KERNEL_NS::EchoSessionBridge::NewThreadLocal_EchoSessionBridge(&serverStack, true);
        auto *client = KERNEL_NS::EchoSessionBridge::NewThreadLocal_EchoSessionBridge(&clientStack, false);
        if(!server || !client)
        {
            if(server)
                server->Release();
            if(client)
                client->Release();
            co_return Status::Error;
        }

        const auto &config = *pollerMgr->GetConfig();
        server->SetPoller(owner);
        server->SetPollerMgr(pollerMgr);
        server->SetTcpPollerMgr(tcpMgr);
        server->SetNetConfig(config);
        client->SetPoller(owner);
        client->SetPollerMgr(pollerMgr);
        client->SetTcpPollerMgr(tcpMgr);
        client->SetNetConfig(config);

        // 统一失败/成功清理: 先请求关闭, 等监听和数据 Session 销毁事件全部到齐,
        // 再执行 WillClose/Close/Release, 防止桥接器销毁后仍有异步事件访问悬空指针
        auto cleanup = [server, client]() -> KERNEL_NS::CoTask<void>
        {
            // 清理第1步: 提交关闭并等待销毁事件归零, 等待完成代表后续不会再收到本桥接器的 Session 事件
            server->CloseAllSessions();
            client->CloseAllSessions();
            for(Int32 idx = 0; idx < 2000 && ((server->GetLiveSessionCount() != 0) || (client->GetLiveSessionCount() != 0)); ++idx)
                co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(1));

            // 清理第2步: 按 WillClose/Close/Release 顺序释放, 防止异步事件访问已回收桥接器
            server->WillClose();
            server->Close();
            client->WillClose();
            client->Close();
            server->Release();
            client->Release();
        };

        // 4.初始化桥接器; 必须先完成事件订阅和 Poller 绑定, 后续监听/连接结果才有可靠接收者
        Int32 err = server->Init();
        if(err == Status::Success)
            err = client->Init();
        if(err != Status::Success)
        {
            CLOG_ERROR_GLOBAL(TestEngine, "echo bridge init fail err:%d", err);
            co_await cleanup();
            co_return err;
        }

        // 5.启动真实回环监听并等待结果, 不直接构造假 Session, 以覆盖 NetEngine 的监听链路
        constexpr UInt16 listenPort = 19090;
        auto listen = co_await server->AddTcpListen(SERVICE_COMMON_NS::CrystalProtocolStackType::CRYSTAL_PROTOCOL
            , listenPort, "127.0.0.1", 1, KERNEL_NS::PacketOptions());
        if(listen._errCode != Status::Success)
        {
            CLOG_ERROR_GLOBAL(TestEngine, "echo listen fail err:%d", listen._errCode);
            co_await cleanup();
            co_return listen._errCode;
        }

        // 6.在同一客户端桥接器上建立16个真实 Session; 连接顺序建立用于排除初始化竞争,
        // 后续发送阶段16个连接会同时在途, 从而覆盖多 Session 映射和并发收发
        constexpr Int32 sessionCount = 16;
        KERNEL_NS::AddrIpConfig remote;
        remote._ip = "127.0.0.1";
        remote._isHostName = false;
        remote._toIpv4 = true;
        remote._ipPreference = KERNEL_NS::AddrIpConfig::Ipv4Only;

        std::vector<UInt64> sessionIds;
        std::unordered_set<UInt64> uniqueSessionIds;
        sessionIds.reserve(sessionCount);
        for(Int32 idx = 0; idx < sessionCount; ++idx)
        {
            auto connected = co_await client->AsyncConnect(remote, listenPort
                , SERVICE_COMMON_NS::CrystalProtocolStackType::CRYSTAL_PROTOCOL
                , KERNEL_NS::AddrIpConfig(), 0, KERNEL_NS::PacketOptions(), 1, 1000, &clientStack);
            if(connected._errCode != Status::Success)
            {
                CLOG_ERROR_GLOBAL(TestEngine, "echo connect fail idx:%d, err:%d", idx, connected._errCode);
                co_await cleanup();
                co_return connected._errCode;
            }
            if((connected._sessionId == 0) || !uniqueSessionIds.insert(connected._sessionId).second)
            {
                CLOG_ERROR_GLOBAL(TestEngine, "echo connect returned duplicate/invalid session idx:%d, id:%llu", idx, connected._sessionId);
                co_await cleanup();
                co_return Status::Error;
            }
            sessionIds.push_back(connected._sessionId);
        }

        // 7.全部连接建立后再统一发送, 保证16个 Session 的请求同时在途; 每个回显按 sessionId 去重计数
        for(UInt64 sessionId : sessionIds)
        {
            if(!client->SendEcho(sessionId, "net-engine-echo"))
            {
                co_await cleanup();
                co_return Status::Error;
            }
        }

        for(Int32 idx = 0; idx < 5000 && (client->GetEchoedSessionCount() < sessionIds.size()); ++idx)
            co_await KERNEL_NS::CoDelay(KERNEL_NS::TimeSlice::FromMilliSeconds(1));

        // 8.必须每个 Session 都收到且只按自身计数; 任一丢失、串话或重复都不能被视为整体通过
        const UInt64 echoedCount = client->GetEchoedSessionCount();
        if(echoedCount != sessionIds.size())
            CLOG_ERROR_GLOBAL(TestEngine, "multi-session echo incomplete expected:%llu actual:%llu", static_cast<UInt64>(sessionIds.size()), echoedCount);
        const Int32 result = (echoedCount == sessionIds.size()) ? Status::Success : Status::CoTaskTimeout;
        co_await cleanup();
        co_return result;
    }
}

// 独立 NetEngine 回归入口: 在专用事件线程中创建并销毁 PollerMgr,
// 主线程只做限时等待, 避免业务应用、数据库或其他组件参与网络验证
void TestEngine::Run()
{
    std::printf("========== NetEngine test begin ==========\n");
    s_failCount = 0;

    // 1.创建专用事件线程并等待其 Poller 就绪, 所有网络对象随后都在该线程创建和销毁
    auto *thread = new KERNEL_NS::LibEventLoopThread([]() {}, "TestNetEngineCaller");
    thread->Start();
    KERNEL_NS::Poller *poller = NULL;
    for(Int32 idx = 0; idx < 10000 && !poller; ++idx)
    {
        poller = thread->GetPollerNoAsync();
        if(!poller)
            KERNEL_NS::SystemUtil::ThreadSleep(1);
    }

    std::atomic_bool done{false};
    if(poller)
    {
        // 2.向 owner Poller 投递初始化任务, 保证 PollerMgr、桥接器和协议栈的线程归属一致
        poller->Push([&done, poller]()
        {
            KERNEL_NS::SocketUtil::InitSocketEnv();
            auto *factory = KERNEL_NS::PollerMgrFactory::FactoryCreate();
            auto *pollerMgr = factory->Create()->CastTo<KERNEL_NS::IPollerMgr>();
            factory->Release();
            KERNEL_NS::NetConfig netConfig;
            netConfig.Linker.Count = 1;
            netConfig.DataTransfer.Count = 2;
            netConfig.MaxSendBytesPerFrame = 1024;
            pollerMgr->SetConfig(netConfig);
            Int32 err = pollerMgr->OnCreated();
            if(err == Status::Success)
                err = pollerMgr->Init();
            if(err == Status::Success)
                err = pollerMgr->Start();
            if(err != Status::Success)
            {
                CheckNet(false, "create net engine test poller manager");
                pollerMgr->Release();
                done.store(true, std::memory_order_release);
                return;
            }

            // 3.协程执行完整回显流程; 完成后再销毁 PollerMgr, 最后通过原子标记唤醒主线程
            KERNEL_NS::RunRightNow([poller, pollerMgr, &done]() -> KERNEL_NS::CoTask<void>
            {
                const Int32 err = co_await RunEchoTest(poller, pollerMgr);
                CheckNet(err == Status::Success, "crystal protocol 16-session concurrent echo and close");
                pollerMgr->WillClose();
                pollerMgr->Close();
                pollerMgr->Release();
                done.store(true, std::memory_order_release);
            });
        });
    }
    else
    {
        CheckNet(false, "create net engine test caller poller");
        done.store(true, std::memory_order_release);
    }

    // 4.主线程只做限时等待, 防止异常用例无限挂起; 超时也必须进入线程清理
    const Int64 deadlineMs = KERNEL_NS::LibTime::NowMilliTimestamp() + 15000;
    while(!done.load(std::memory_order_acquire) && (KERNEL_NS::LibTime::NowMilliTimestamp() < deadlineMs))
        KERNEL_NS::SystemUtil::ThreadSleep(1);
    CheckNet(done.load(std::memory_order_acquire), "net engine tests completed before timeout");

    // 5.最后关闭事件线程并汇总结果, 确保没有跨测试残留的 Poller 工作线程
    thread->Close();
    thread->Release();
    std::printf("========== NetEngine test end, fail:%d ==========\n", s_failCount);
}
