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

#include <pch.h>
#include <kernel/comp/NetEngine/Defs/AddrIpConfig.h>
#include <kernel/comp/Utils/SocketUtil.h>
#include <kernel/comp/Utils/IPUtil.h>
#include <kernel/common/status.h>

KERNEL_BEGIN

namespace
{
    const Byte8 *GetIpPreferenceName(Int32 preference)
    {
        switch(preference)
        {
        case AddrIpConfig::Ipv6First:
            return "ipv6 first";
        case AddrIpConfig::Ipv4First:
            return "ipv4 first";
        case AddrIpConfig::Ipv4Only:
            return "ipv4 only";
        case AddrIpConfig::Ipv6Only:
            return "ipv6 only";
        default:
            break;
        }

        return "unknown";
    }
}

KERNEL_NS::LibString AddrIpConfig::ToString() const
{
    return KERNEL_NS::LibString().AppendFormat("%s, toipv4:%s, preference:%s, most switch ip count:%d"
        , _ip.c_str(), _toIpv4?"true":"false", GetIpPreferenceName(_ipPreference), _mostSwitchIpCount);
}

Int32 AddrIpConfig::GetAf() const
{
    if(_isHostName)
    {
        // 兼容旧语义: _toIpv4为true时严格ipv4
        if(_toIpv4 || (_ipPreference == Ipv4First) || (_ipPreference == Ipv4Only))
            return AF_INET;

        return AF_INET6;
    }

    return KERNEL_NS::SocketUtil::IsIpv4(_ip) ? AF_INET : AF_INET6;
}

Int32 AddrIpConfig::ResolveIp(const std::set<KERNEL_NS::LibString> &filter, KERNEL_NS::LibString &ipOut) const
{
    // ip字面量直接使用, 只做重复过滤
    if(!_isHostName)
    {
        if(filter.find(_ip) != filter.end())
            return Status::IPUtil_NotFound;

        ipOut = _ip;
        return Status::Success;
    }

    // 兼容旧语义: _toIpv4为true时严格ipv4
    const Int32 preference = _toIpv4 ? static_cast<Int32>(Ipv4Only) : static_cast<Int32>(_ipPreference);
    switch(preference)
    {
    case Ipv4Only:
        return KERNEL_NS::IPUtil::GetIpByHostName(_ip, ipOut, filter, 0, false, true, true);

    case Ipv6Only:
        return KERNEL_NS::IPUtil::GetIpByHostName(_ip, ipOut, filter, 0, false, true, false);

    case Ipv4First:
        {
            const Int32 err = KERNEL_NS::IPUtil::GetIpByHostName(_ip, ipOut, filter, 0, false, true, true);
            if(err == Status::Success)
                return err;

            return KERNEL_NS::IPUtil::GetIpByHostName(_ip, ipOut, filter, 0, false, true, false);
        }

    case Ipv6First:
    default:
        {
            const Int32 err = KERNEL_NS::IPUtil::GetIpByHostName(_ip, ipOut, filter, 0, false, true, false);
            if(err == Status::Success)
                return err;

            return KERNEL_NS::IPUtil::GetIpByHostName(_ip, ipOut, filter, 0, false, true, true);
        }
    }
}

KERNEL_END
