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
 * Date: 2023-07-29 19:16:00
 * Author: Eric Yonng
 * Description: 
*/

#include <pch.h>
#include <GateService/Comps/Test/Impl/TestMgr.h>
#include <GateService/Comps/Test/Impl/TestMgrStorage.h>
#include <GateService/Comps/Test/Impl/TestMgrStorageFactory.h>

#include "kernel/comp/memory/ObjPoolWrap.h"

GATE_SERVICE_BEGIN

KERNEL_NS::CompFactory *TestMgrStorageFactory::FactoryCreate()
{
    return kernel::ObjPoolWrap<TestMgrStorageFactory>::NewByAdapter(_buildType.V);
}

void TestMgrStorageFactory::Release()
{
    KERNEL_NS::ObjPoolWrap<TestMgrStorageFactory>::DeleteByAdapter(_buildType.V, this);
}
    
KERNEL_NS::CompObject *TestMgrStorageFactory::Create() const
{
    return TestMgrStorage::NewByAdapter_TestMgrStorage(_buildType.V);
}


GATE_SERVICE_END
