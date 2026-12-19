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
 * Author: Eric Yonng
 * Date: 2024-08-24 22:00:54
 * Description: 
*/

#ifndef __CRYSTAL_NET_KERNEL_INCLUDE_KERNEL_COMP_NET_ENGINE_DEFS_ADDR_IP_CONFIG_H__
#define __CRYSTAL_NET_KERNEL_INCLUDE_KERNEL_COMP_NET_ENGINE_DEFS_ADDR_IP_CONFIG_H__

#pragma once

#include <kernel/comp/memory/ObjPoolMacro.h>
#include <kernel/comp/LibString.h>
#include <set>

KERNEL_BEGIN

struct KERNEL_EXPORT AddrIpConfig
{
    POOL_CREATE_OBJ_DEFAULT(AddrIpConfig);

    // 域名解析的地址族策略(IP字面量忽略该策略)
    enum IpPreference : Int32
    {
        Ipv6First = 0,      // 优先AAAA, 解析不到回退A(默认)
        Ipv4First = 1,      // 优先A, 解析不到回退AAAA
        Ipv4Only = 2,       // 仅A
        Ipv6Only = 3,       // 仅AAAA
    };

    // ip或者域名(因为域名对应的ip可能不同时间不一样, 此时必须实时的解析ip,不能预解析)
    KERNEL_NS::LibString _ip;
    
    // 是否域名
    bool _isHostName = false;

    // 如果是域名是否转成ipv4(兼容旧配置语义: true表示严格ipv4)
    bool _toIpv4 = false;

    // 域名解析地址族策略(仅在_toIpv4为false时生效)
    IpPreference _ipPreference = Ipv6First;

    // 最多解析多少次新地址(连接失败最多多少次尝试)
    Int32 _mostSwitchIpCount = 0;

    // 可选连接总预算(毫秒), 覆盖所有候选IP与重试; 0=不启用并保持原有逐次period/retry行为
    Int64 _totalTimeoutMs = 0;

    KERNEL_NS::LibString ToString() const;

    // 首选族, 仅作为解析前的地址族提示(连接实际地址族以解析结果为准)
    Int32 GetAf() const;

    // 按策略解析目标地址(域名按首选族解析, 解析不到再试备选族)
    // 返回: Status::Success成功, 其他为错误码
    Int32 ResolveIp(const std::set<KERNEL_NS::LibString> &filter, KERNEL_NS::LibString &ipOut) const;
};

// 包配置
struct PacketOptions
{
    // 每个包是否设置接收上限
    bool PacketRecvBytesLimitSwitch = true;
    // 每个包是否设置发送上限
    bool PacketSendBytesLimitSwitch = true;
    // 包速率限制开关
    bool PacketSpeedLimitSwitch = true;
};

KERNEL_END

#endif
