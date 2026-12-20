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
 * Date: 2022-06-26 19:05:01
 * Author: Eric Yonng
 * Description: 
*/

#pragma once

#include <service_common/ServiceCommon.h>
#include <service/common/common.h>
#include <service/common/UnifiedService.h>

#include "Comps/User/impl/UserOptions.h"

KERNEL_BEGIN
    struct PollerConfig;

KERNEL_END

SERVICE_BEGIN

struct ServiceConfig;

class MyTestService : public SERVICE_NS::UnifiedService
{
    POOL_CREATE_OBJ_DEFAULT_P1(IService, MyTestService);

public:
    MyTestService(KERNEL_NS::IServiceProxy *proxy);
    ~MyTestService();
    void Release() override;

    // 派生接口
protected:
    // 清理数据
    virtual void _OnUnifiedServiceClear() final;
    // 注册组件
    virtual void _OnUnifiedServiceRegisterComps() final;
    // 服务初始化 配置
    virtual Int32 _OnUnifiedServiceInit() final;
    virtual Int32 _OnServicePriorityLevelCompsCreated() override;

    // 服务组件创建完成
    virtual Int32 _OnUnifiedServiceCompsCreated() final;

    virtual void _OnEventLoopStart() override;

private:
    void _Clear();
    
private:
    KERNEL_NS::FileMonitor<UserOptions, KERNEL_NS::YamlDeserializer> *_userOptions;

};


SERVICE_END
