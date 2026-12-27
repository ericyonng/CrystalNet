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

#pragma once

#include <OptionComp/storage/MongoDB/Impl/IMongodbStorageInfo.h>
#include <service/common/macro.h>
#include <LoginService/LoginServiceNs.h>


LOGIN_SERVICE_BEGIN

class TestMgrStorage : public KERNEL_NS::IMongodbStorageInfo
{
    POOL_CREATE_OBJ_DEFAULT_P1(IMongodbStorageInfo, TestMgrStorage);

public:
    TestMgrStorage();
    ~TestMgrStorage() override;

    void Release() override;
    virtual Int32 _OnHostInit() override;

    /** 字段名 **/
    static constexpr const Byte8 *KeyName = "TestId";
    static constexpr const Byte8 *ValueName = "TestMgrData";
};

LOGIN_SERVICE_END
