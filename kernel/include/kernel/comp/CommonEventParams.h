// MIT License
// 
// Copyright (c) 2020 ericyonng<120453674@qq.com>
// 
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
// 
// The above copyright notice and this permission notice shall be included in all
// copies or substantial portions of the Software.
// 
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.
// 
// Date: 2026-11-21 16:11:52
// Author: Eric Yonng
// Description:


#ifndef __CRYSTAL_NET_KERNEL_INCLUDE_KERNEL_COMP_COMMON_EVENT_PARAMS_H__
#define __CRYSTAL_NET_KERNEL_INCLUDE_KERNEL_COMP_COMMON_EVENT_PARAMS_H__

#pragma once

namespace EventParams
{
    enum CommonEventParams : int
    {
        UNKNOWN = 0,        // 未知
        SESSION_ID,     // 会话id UInt64
        LOCAL_ADDR,     // 本地地址 BriefSockAddr ptr
        REMOTE_ADDR,     // 远程地址 BriefSockAddr ptr
        PROTOCOL_TYPE,   // 协议类型（udp/tcp/quic等）ProtocolType Int32
        SESSION_POLLER_ID,  // 会话最终所在poller UInt64
        SERVICE_ID,         // 所属服务id UInt64
        STUB,               // 存根 UInt64
        IS_FROM_CONNECT,    // 是否来自connect操作 bool
        IS_LINKER,    // 是否来自listen监听 bool
        SESSION_CLOSE_REASON,    // 关闭原因, Int32
        PROTOCOL_STACK, // 协议栈类型
        LAST_TIME,           // 最后一次时间
        ERROR_CODE,           // 错误码 Int32
        FAMILY,             // AF UInt16
        
        PACKET,             // 数据包
        OPCODE,             // 协议号

        TARGET_ADDR_IP_CONFIG,  // 目标ip配置   
        TARGET_ADDR_FAILURE_IP_SET, // 连接失败后的ip集合
        TARGET_PACKET_OPTIONS,      // 包设置
        SESSION_BRIDGE,     // 会话所属的 ISessionBridge 对象指针

        CommonEventParamsMax,
    };
}


#endif