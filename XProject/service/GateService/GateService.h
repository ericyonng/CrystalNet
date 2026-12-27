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
 * Date: 2026-09-10 00:08:47
 * Author: Eric Yonng
 * Description: 
*/


#pragma once

#include <service/common/UnifiedService.h>
#include <kernel/comp/FileMonitor/FileMonitor.h>
#include <kernel/comp/FileMonitor/YamlDeserializer.h>
#include <service/common/Configs/StorageOptions.h>
#include <GateService/GateServiceNs.h>

GATE_SERVICE_BEGIN

class GateService : public SERVICE_NS::UnifiedService
{
    POOL_CREATE_OBJ_DEFAULT_P1(UnifiedService, GateService);

public:
    GateService(KERNEL_NS::IServiceProxy *proxy);
    ~GateService() override;
    void Release() override;
    
    KERNEL_NS::SmartPtr<SERVICE_NS::StorageOptions, KERNEL_NS::AutoDelMethods::Release> GetStorageOption() const;

protected:
    virtual void _OnUnifiedServiceClear() final;
    
    // 注册组件
    virtual void _OnUnifiedServiceRegisterComps() final;
    
    virtual Int32 _OnUnifiedServiceInit() final;
    
    virtual Int32 _OnUnifiedServiceCompsCreated() final;
    
    virtual void _OnEventLoopStart() final;
private:
    KERNEL_NS::FileMonitor<SERVICE_NS::StorageOptions, KERNEL_NS::YamlDeserializer> *_storageOptions;
};

GATE_SERVICE_END