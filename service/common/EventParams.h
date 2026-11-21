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
 * Date: 2022-09-18 18:16:10
 * Author: Eric Yonng
 * Description: 
 * 注意：往后追加参数 不指定枚举值，使用自增，防止枚举值冲突，导致逻辑很难追踪
*/

#pragma once

#include <service/common/macro.h>
#include <kernel/comp/CommonEventParams.h>

namespace EventParams
{
    enum EventParamsEnums : Int32
    {
        ServiceParamsBegin = EventParams::CommonEventParamsMax,
        
        VAR_HANDLER,        // 处理函数
        VAR_COUNTER,        // 计数
        VAR_LOGIC,          // logic参数
        VAR_ERROR_INFO,     // VarErrInfoList
        VAR_MSG_QUEUE,      // 放一个消息队列

        USER_OBJ,           // 用户对象 IUser *
        USER_ID,            // 用户id

        COMMON_MAX_ENUM,
    };
}

