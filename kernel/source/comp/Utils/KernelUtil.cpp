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
 * Date: 2021-09-11 17:51:27
 * Author: Eric Yonng
 * Description: 
*/

#include <pch.h>
#include <kernel/common/macro.h>

#include <atomic>

#include <kernel/comp/Delegate/IDelegate.h>
#include <kernel/comp/SmartPtr.h>
#include <kernel/comp/Utils/KernelUtil.h>
#include <kernel/comp/thread/thread.h>
#include <kernel/comp/Utils/SystemUtil.h>
#include <kernel/comp/Log/log.h>
#include <kernel/comp/Utils/SockErrorMsgUtil.h>
#include <kernel/comp/Cpu/cpu.h>
#include <kernel/comp/Endian/LibEndian.h>
#include <kernel/comp/Utils/DirectoryUtil.h>
#include <kernel/comp/Utils/BackTraceUtil.h>
#include <kernel/comp/Utils/SocketUtil.h>
#include <kernel/comp/NetEngine/Poller/impl/Tcp/EpollTcpPoller.h>
#include <kernel/comp/NetEngine/Poller/impl/Tcp/IocpTcpPoller.h>
#include <kernel/comp/Utils/SignalHandleUtil.h>
#include <kernel/comp/memory/CenterMemoryCollector.h>
#include <kernel/comp/Coder/UrlCoder.h>
#include <kernel/comp/TimeSlice.h>
#include <kernel/comp/memory/GarbageThread.h>
#include <kernel/comp/Utils/ContainerUtil.h>
#include <curl/curl.h>
#include <kernel/common/rdtsc.h>
#include <kernel/comp/thread/LibEventLoopThreadPool.h>
#include <kernel/comp/FileMonitor/FileChangeManager.h>

#include "kernel/comp/Utils/BitUtil.h"

KERNEL_NS::LibCpuInfo *g_cpu = NULL;
// KERNEL_NS::CpuFeature *g_cpuFeature = NULL;
KERNEL_NS::MemoryMonitor *g_MemoryMonitor = NULL;
KERNEL_NS::LibString g_LogIniName;
KERNEL_NS::LibString g_LogIniRootPath;

static std::vector<KERNEL_NS::IDelegate<void> *> s_signalCloseHandler;


KERNEL_BEGIN

std::atomic_bool g_KernelInit{false};
std::atomic_bool s_KernelStart{false};
std::atomic_bool s_KernelDestroy{false};

Int32 KernelUtil::Init(ILogFactory *logFactory, const Byte8 *logIniName, const Byte8 *iniPath, YamlMemory *yamlMemory)
{
    if(g_KernelInit.exchange(true, std::memory_order_acq_rel))
    {
        CRYSTAL_TRACE("kernel is init before logIniName:%s iniPath:%s", logIniName ? logIniName:"NONE", iniPath ? iniPath:"NONE");
        return Status::Success;
    }

    s_KernelStart.store(false, std::memory_order_release);
    s_KernelDestroy.store(false, std::memory_order_release);

    KERNEL_NS::LibString rootDir = KERNEL_NS::SystemUtil::GetCurProgRootPath();

    // 设置主线程名
    // const auto &processName = KERNEL_NS::SystemUtil::GetCurProgramNameWithoutExt();
    // {
    //     KERNEL_NS::LibString err;
    //     if(!KERNEL_NS::SystemUtil::SetCurrentThreadName(KERNEL_NS::LibString().AppendFormat("Main%s", processName.c_str()), err))
    //     {
    //         CRYSTAL_TRACE("kernel set main thread name SetCurrentThreadName fail err:%s"
    //         , err.c_str());
    //     }
    // }
    
    // 标准输出,标准错误输出重定向到文件 TODO:版本发布情况下在外部开启,内核初始化不需要
    // auto stdiolog = rootDir + "stdio.log";
    // KERNEL_NS::SystemUtil::TurnDaemon(stdiolog, rootDir);

    // 系统大小端识别
    LibEndian::Init();

    // urlcoder
    KERNEL_NS::UrlCoder::Init();

    // 只支持小端系统
    if(LibEndian::GetLocalMachineEndianType() != LibEndianType::LittleEndian)
    {
        CRYSTAL_TRACE("system endian type:%s not little endian system, kernel only support little endian!", LibEndianType::ToString(LibEndian::GetLocalMachineEndianType()));
        return Status::SystemUtil_NotLittleEndian;
    }

    Int32 err = Status::Success;

    // ini 文件路径
    LibString iniRoot;
    if(!iniPath)
    {
        iniRoot = rootDir + ROOT_DIR_INI_SUB_DIR;
    }
    else
    {
        iniRoot = iniPath;
    }

    // 创建路径
    if(yamlMemory == NULL)
        KERNEL_NS::DirectoryUtil::CreateDir(iniRoot);

    // 初始化tls
    if(KERNEL_NS::TlsUtil::GetUtileTlsHandle() == INVALID_TLS_HANDLE)
    {
        CRYSTAL_TRACE("GetUtileTlsHandle fail.");
        return false;
    }

    // 变体类型识别初始化
    KERNEL_NS::VariantRtti::InitRttiTypeNames();
    // 初始化id
    const auto threadGlobalId = KERNEL_NS::LibThreadGlobalId::GenId();
    // 全局内存池 先于所有对象创建
    g_MemoryPool = KERNEL_NS::MemoryPool::GetDefaultInstance();
    err = g_MemoryPool->Init();
    if (err != Status::Success)
    {
        CRYSTAL_TRACE("memory pool init fail err = [%d]", err);
        return false;
    }

    // 主线程初始化
    const auto mainThreadId = SystemUtil::GetCurrentThreadId();

    // cpu frequancy
    InitTSCSupportFlags();
    LibCpuFrequency::InitFrequancy();

    // 初始化系统高性能时间
    TimeUtil::InitFastTime();

    // sock error init
    SockErrorMsgUtil::Init();

    ThreadTool::OnInit(NULL, NULL, mainThreadId, threadGlobalId, "main thread tls memory pool");

    // cpu信息
    g_cpu = KERNEL_NS::LibCpuInfo::GetInstance();
    if(!g_cpu->Initialize())
    {
        CRYSTAL_TRACE("cpu init fail.");
        return false;
    }

    // #endif

    // 正式启动
    ThreadTool::OnStart();

    // cpu 核心, 开cpuCount个线程, 挂起
    const auto cpuCount = g_cpu->GetCpuCoreCnt();

    // 低配机器特殊处理(easy数量是cpu数量的一半, heavy是4分之一)
    Int32 easyTaskCount = cpuCount;
    Int32 heavyTaskCount = cpuCount / 2;
    if(heavyTaskCount == 0)
        heavyTaskCount = 1;
    if(cpuCount < 8)
    {
        easyTaskCount = cpuCount / 2;
        if(easyTaskCount == 0)
            easyTaskCount = 1;

        heavyTaskCount = cpuCount / 4;
        if(heavyTaskCount == 0)
            heavyTaskCount = 1;
    }
    g_EventLoopEasyTaskThreadPool = new LibEventLoopThreadPool(easyTaskCount, easyTaskCount, "EventLoopEasyTaskThreadPool");
    err = g_EventLoopEasyTaskThreadPool->Start();
    if(err != Status::Success)
    {
        CRYSTAL_TRACE("start easy event loop thread pool fail err:%d", err);
        return err;
    }

    // Heavy工作线程随后立即用于文件监控和日志落盘, 首个线程必须在Init内同步创建并报告失败
    g_EventLoopHeavyTaskThreadPool = new LibEventLoopThreadPool(1, heavyTaskCount, "EventLoopHeavyTaskThreadPool");
    // 线程池
    err = g_EventLoopHeavyTaskThreadPool->Start();
    if(err != Status::Success)
    {
        CRYSTAL_TRACE("start heavy event loop thread pool fail err:%d", err);
        return err;
    }
    
    // 文件监控
    g_FileChangeManager = new FileChangeManager();
    err = g_FileChangeManager->Init();
    if(err != Status::Success)
    {
        CRYSTAL_TRACE("file change manager init fail err:%d", err);
        return err;
    }
    
    // cpu特性
//     g_cpuFeature = KERNEL_NS::CpuFeature::GetInstance();
//     g_cpuFeature->Init();

    // 日志初始化与启动
    auto log = logFactory->Create();
    if(!log->Init(logIniName, iniRoot.c_str(), yamlMemory))
    {
        // false与Status::Success同为0, 日志失败必须显式返回错误, 禁止上层继续使用空g_Log安装crash hook
        CRYSTAL_TRACE("fail init log log file name[%s], ini root dir[%s]", logIniName, iniRoot.c_str());
        return Status::Failed;
    }
    g_Log = log;

    g_LogIniName = logIniName;
    g_LogIniRootPath = iniRoot;

    // 内存监控
    g_MemoryMonitor = KERNEL_NS::MemoryMonitor::GetInstance();
    err = g_MemoryMonitor->Init(15 * 60 * 1000);
    // err = g_MemoryMonitor->Init(10*1000);
    if(err != Status::Success)
    {
        g_Log->Error(LOGFMT_NON_OBJ_TAG(KERNEL_NS::KernelUtil, "g_MemoryMonitor Init fail err=[%d]."), err);
        return err;
    }

    auto nowTimeBySystem = KERNEL_NS::TimeUtil::GetNanoTimestamp();
    auto nowFastTime = KERNEL_NS::TimeUtil::GetFastNanoTimestamp();
    const auto &slice = KERNEL_NS::TimeSlice::FromNanoSeconds(std::abs(nowFastTime - nowTimeBySystem));
    
    CLOG_SYS_GLOBAL(KernelUtil, "kernel inited root path:%s, system time nanostamp:%lld, fast time nanostamp:%lld diff:%s, IsSurpportRdtscp:%d, TscFreq:%llu, IsInVariantTsc:%d"
                , rootDir.c_str(), nowTimeBySystem, nowFastTime, slice.ToString().c_str()
                , IsSurportRdtscp, KERNEL_NS::CrystalGetCpuCounterFrequancy(), IsCurrentEnvSupportInvariantRdtsc());

    return Status::Success;
}

void KernelUtil::Start()
{
    if(s_KernelStart.exchange(true, std::memory_order_acq_rel))
    {
        CRYSTAL_TRACE("kernel start before.");
        return;
    }

    // 文件监控
    g_FileChangeManager->Start();
    
    // 日志启动
    g_Log->Start();
    // 启动垃圾回收线程
    KERNEL_NS::GarbageThread::GetInstence()->Start();
    // 启动内存监控
    g_MemoryMonitor->Start();
    // 启动中央内存收集器
    CenterMemoryCollector::GetInstance()->Start();

    g_Log->Sys(LOGFMT_NON_OBJ_TAG(KERNEL_NS::KernelUtil, "kernel started."));

    s_KernelDestroy.store(false, std::memory_order_release);
}

void KernelUtil::Destroy()
{
    if(s_KernelDestroy.exchange(true, std::memory_order_acq_rel))
    {
        CRYSTAL_TRACE("kernel destroy before.");
        return;
    }

    if(LIKELY(g_Log))
    {
        g_Log->Sys(LOGFMT_NON_OBJ_TAG(KERNEL_NS::KernelUtil, "will destroy kernel log addr:[%p], log IsStart[%d], memory pool addr:[%p], Statistics addr:[%p]...")
        , g_Log, g_Log->IsStart(), g_MemoryPool,  g_MemoryMonitor->GetStatistics());
    }

    // CRYSTAL_TRACE("will destroy kernel log addr:[%p], log IsStart[%d], memory pool addr:[%p], Statistics addr:[%p]..."
    // , g_Log, g_Log && g_Log->IsStart(), g_MemoryPool,  g_MemoryPool ? g_MemoryMonitor->GetStatistics() : NULL);


    // if(LIKELY(g_Log))
    //     g_Log->Sys(LOGFMT_NON_OBJ_TAG(KERNEL_NS::KernelUtil, "comp will destroy."));

    // 先关闭
    // CRYSTAL_TRACE("kernel will close memory monitor.");

    if (g_MemoryMonitor)
        g_MemoryMonitor->Close();
    g_MemoryMonitor = NULL;

    // CRYSTAL_TRACE("kernel will close log.");

    // 日志关闭
    if(LIKELY(g_Log))
    {
        g_Log->Close();
        // CRYSTAL_DELETE_SAFE(g_Log);
    }
    // g_Log = NULL;
    
    // CRYSTAL_TRACE("kernel will close gc.");

    g_FileChangeManager->WillClose();


    // 文件监控数据最后销毁, 避免数据出问题 战术性泄露
    // g_FileChangeManager->Release();
    // g_FileChangeManager = NULL;
    
    // gc停止
    auto beginTime = KERNEL_NS::LibTime::Now();
    CRYSTAL_TRACE("will release garbage thread time:%lld ...", beginTime.GetMilliTimestamp())
    KERNEL_NS::GarbageThread::GetInstence()->Close();
    auto endTime = KERNEL_NS::LibTime::Now();
    CRYSTAL_TRACE("release garbage thread time:%lld completed cost:%lld(ms).", endTime.GetMilliTimestamp(), (endTime - beginTime).GetTotalMilliSeconds())

    // CRYSTAL_TRACE("kernel will destroy main thread resource.");

    // 关闭中央收集器
    beginTime = KERNEL_NS::LibTime::Now();
    CRYSTAL_TRACE("will close center memory collector time:%lld ...", beginTime.GetMilliTimestamp())
    KERNEL_NS::CenterMemoryCollector::GetInstance()->WillClose();
    endTime = KERNEL_NS::LibTime::Now();
    CRYSTAL_TRACE("close center memory collector time:%lld completed cost:%lld(ms).", endTime.GetMilliTimestamp(), (endTime - beginTime).GetTotalMilliSeconds())
    
    beginTime = KERNEL_NS::LibTime::Now();
    CRYSTAL_TRACE("will release heavy thread pool time:%lld ...", beginTime.GetMilliTimestamp())
    if (g_EventLoopHeavyTaskThreadPool)
    {
        g_EventLoopHeavyTaskThreadPool->Close();
        g_EventLoopHeavyTaskThreadPool->Release();
        g_EventLoopHeavyTaskThreadPool = NULL;
    }
    endTime = KERNEL_NS::LibTime::Now();
    CRYSTAL_TRACE("will release heavy thread pool time:%lld completed cost:%lld(ms).", endTime.GetMilliTimestamp(), (endTime - beginTime).GetTotalMilliSeconds())

    beginTime = KERNEL_NS::LibTime::Now();
    CRYSTAL_TRACE("will release easy thread pool time:%lld ...", beginTime.GetMilliTimestamp())
    if (g_EventLoopEasyTaskThreadPool)
    {
        g_EventLoopEasyTaskThreadPool->Close();
        g_EventLoopEasyTaskThreadPool->Release();
        g_EventLoopEasyTaskThreadPool = NULL;
    }
    endTime = KERNEL_NS::LibTime::Now();
    CRYSTAL_TRACE("release easy thread pool time:%lld completed cost:%lld(ms).", endTime.GetMilliTimestamp(), (endTime - beginTime).GetTotalMilliSeconds())
    
    // 销毁资源
    beginTime = KERNEL_NS::LibTime::Now();
    CRYSTAL_TRACE("will release main thread resource time:%lld ...", beginTime.GetMilliTimestamp())
    ThreadTool::OnDestroy();
    endTime = KERNEL_NS::LibTime::Now();
    CRYSTAL_TRACE("release main thread resource time:%lld completed cost:%lld(ms).", endTime.GetMilliTimestamp(), (endTime - beginTime).GetTotalMilliSeconds())

    // CRYSTAL_TRACE("kernel will close center memory collector.");
    
    // CRYSTAL_TRACE("kernel will destroy memory pool.");

    // 关闭内存池全局内存池晚于所有对象销毁
    beginTime = KERNEL_NS::LibTime::Now();
    CRYSTAL_TRACE("will destroy memory pool time:%lld ...", beginTime.GetMilliTimestamp())
    if(g_MemoryPool)
        g_MemoryPool->Destroy();
    g_MemoryPool = NULL;
    endTime = KERNEL_NS::LibTime::Now();
    CRYSTAL_TRACE("destroy memory pool time:%lld completed cost:%lld(ms).", endTime.GetMilliTimestamp(), (endTime - beginTime).GetTotalMilliSeconds())

    // tls销毁
    beginTime = KERNEL_NS::LibTime::Now();
    CRYSTAL_TRACE("will destroy util tls handle time:%lld ...", beginTime.GetMilliTimestamp())
    KERNEL_NS::TlsUtil::DestroyUtilTlsHandle();
    endTime = KERNEL_NS::LibTime::Now();
    CRYSTAL_TRACE("destroy util tls handle time:%lld completed cost:%lld(ms).", endTime.GetMilliTimestamp(), (endTime - beginTime).GetTotalMilliSeconds())

    // CRYSTAL_TRACE("kernel close center memory collector.");

    beginTime = KERNEL_NS::LibTime::Now();
    CRYSTAL_TRACE("close center memory collector time:%lld ...", beginTime.GetMilliTimestamp())
    KERNEL_NS::CenterMemoryCollector::GetInstance()->Close();
    endTime = KERNEL_NS::LibTime::Now();
    CRYSTAL_TRACE("close center memory collector time:%lld completed cost:%lld(ms).", endTime.GetMilliTimestamp(), (endTime - beginTime).GetTotalMilliSeconds())

    g_KernelInit.store(false, std::memory_order_release);
    s_KernelStart.store(false, std::memory_order_release);

    // CRYSTAL_TRACE("kernel destroy finish.");
}

void KernelUtil::PrintWelcome(const LibString &content)
{
    printf("/****************************************************/!\n");
    printf("/*           Hello %s, built on the CrystalNet\t    */\n", content.c_str());
    printf("/****************************************************/!\n\n");
}


void KernelUtil::InstallSignalCloseHandler(IDelegate<void> *task)
{
    s_signalCloseHandler.push_back(task);
}

void KernelUtil::_OnSinalOccur()
{
    for (auto &delg : s_signalCloseHandler)
        delg->Invoke();
    ContainerUtil::DelContainer2(s_signalCloseHandler);
}

KERNEL_END