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
 * Date: 2026-11-22
 * Author: Eric Yonng
 * Description: HTTP URL解析实现
*/

#include <pch.h>
#include <OptionComp/Http/Impl/HttpUrl.h>
#include <kernel/comp/Utils/SocketUtil.h>
#include <cstdlib>
#include <cctype>

KERNEL_BEGIN

Int32 HttpUrl::Parse(const LibString &url, HttpUrl &out, bool listenUrl)
{
    out = HttpUrl();
    for(UInt64 idx = 0; idx < url.size(); ++idx)
    {
        const unsigned char ch = static_cast<unsigned char>(url[idx]);
        if((ch <= 0x20) || (ch == 0x7f))
            return Status::Http_BadUrl;
    }

    const auto schemeEnd = url.find("://");
    if(schemeEnd == LibString::npos)
        return Status::Http_BadUrl;

    out._scheme = LibString().AppendData(url.data(), static_cast<Int64>(schemeEnd)).tolower();
    if(out._scheme == "http")
    {
        out._isTls = false;
        out._port = 80;
    }
    else if(out._scheme == "https")
    {
        out._isTls = true;
        out._port = 443;
    }
    else
    {
        return Status::Http_BadUrl;
    }

    if(url.find('#') != LibString::npos)
        return Status::Http_BadUrl;

    const UInt64 authorityBegin = schemeEnd + 3;
    auto authorityEnd = url.find_first_of("/?", authorityBegin);
    if(authorityEnd == LibString::npos)
        authorityEnd = url.size();
    const LibString authority = url.substr(authorityBegin, authorityEnd - authorityBegin);
    if(authority.empty() || (authority.find('@') != LibString::npos))
        return Status::Http_BadUrl;

    LibString portText;
    if(authority[0] == '[')
    {
        const auto close = authority.find(']');
        if(close == LibString::npos || close <= 1)
            return Status::Http_BadUrl;
        out._host = authority.substr(1, close - 1);
        if(close + 1 < authority.size())
        {
            if(authority[close + 1] != ':')
                return Status::Http_BadUrl;
            portText = authority.substr(close + 2);
        }
    }
    else
    {
        const auto colon = authority.rfind(':');
        if(colon != LibString::npos)
        {
            if(authority.find(':') != colon)
                return Status::Http_BadUrl;
            out._host = authority.substr(0, colon);
            portText = authority.substr(colon + 1);
        }
        else
        {
            out._host = authority;
        }
    }

    if(out._host.empty())
        return Status::Http_BadUrl;

    if(!portText.empty())
    {
        for(UInt64 idx = 0; idx < portText.size(); ++idx)
        {
            if(!std::isdigit(static_cast<unsigned char>(portText[idx])))
                return Status::Http_BadUrl;
        }
        const unsigned long port = ::strtoul(portText.c_str(), NULL, 10);
        if(port == 0 || port > 65535)
            return Status::Http_BadUrl;
        out._port = static_cast<UInt16>(port);
    }
    else if((authority.back() == ':') || (authority[0] == '[' && authority.back() == ':'))
    {
        return Status::Http_BadUrl;
    }

    if(authorityEnd < url.size())
    {
        const auto queryPos = url.find('?', authorityEnd);
        if(queryPos == LibString::npos)
        {
            out._path = url.substr(authorityEnd);
        }
        else
        {
            if(queryPos > authorityEnd)
                out._path = url.substr(authorityEnd, queryPos - authorityEnd);
            out._query = url.substr(queryPos + 1);
        }
    }
    if(out._path.empty())
        out._path = "/";

    out._isHostName = !SocketUtil::IsIp(out._host);
    if(listenUrl && (out._isHostName || (out._path != "/") || !out._query.empty()))
        return Status::Http_BadUrl;

    return Status::Success;
}

AddrIpConfig HttpUrl::MakeAddrConfig() const
{
    AddrIpConfig config;
    config._ip = _host;
    config._isHostName = _isHostName;
    config._toIpv4 = false;
    config._mostSwitchIpCount = _isHostName ? 3 : 0;
    return config;
}

LibString HttpUrl::MakeHostHeader() const
{
    LibString host;
    if(_host.find(':') != LibString::npos)
        host.AppendData("[").AppendData(_host).AppendData("]");
    else
        host = _host;
    if(!IsDefaultPort())
        host.AppendFormat(":%hu", _port);
    return host;
}

bool HttpUrl::IsDefaultPort() const
{
    return (_isTls && _port == 443) || (!_isTls && _port == 80);
}

LibString HttpUrl::ToString() const
{
    return LibString().AppendFormat("%s:%hu path:%s, query:%s is tls:%d", _host.c_str(), _port, _path.c_str(), _query.empty() ? "" : "<redacted>", _isTls);
}


KERNEL_END
