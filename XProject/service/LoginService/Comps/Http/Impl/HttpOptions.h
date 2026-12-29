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
// Date: 2026-12-29 23:12:56
// Author: Eric Yonng
// Description:


#pragma once

#include <kernel/common/BaseMacro.h>
#include <kernel/common/BaseType.h>
#include <kernel/kernel_export.h>
#include <yaml-cpp/yaml.h>
#include <kernel/comp/memory/ObjPoolMacro.h>
#include <kernel/comp/LibString.h>
#include <kernel/comp/LibStringYaml.h>

#include "LoginService/LoginServiceNs.h"

LOGIN_SERVICE_BEGIN

class HttpOptions
{
    POOL_CREATE_OBJ_DEFAULT(HttpOptions);
    
public:
    // 创建自己
    static HttpOptions *CreateNewObj(HttpOptions &&cfg)
    {
        return HttpOptions::New_HttpOptions(std::move(cfg));
    }

    // 释放自己
    void Release()
    {
        HttpOptions::Delete_HttpOptions(this);
    }
    
    // 监听的url
    KERNEL_NS::LibString Url;
};

LOGIN_SERVICE_END

namespace YAML
{
    // 网络单元定义
    template<>
    struct convert<LOGIN_SERVICE_NS::HttpOptions>
    {
        static Node encode(const LOGIN_SERVICE_NS::HttpOptions& rhs)
        {
            Node node;
            node["Url"] = rhs.Url;
            return node;
        }

        static bool decode(const Node& node,  LOGIN_SERVICE_NS::HttpOptions& rhs)
        {
            if(!node.IsMap())
            {
                return false;
            }
            
            rhs.Url = node["Url"].as<KERNEL_NS::LibString>();

            return true;
        }
    };
}