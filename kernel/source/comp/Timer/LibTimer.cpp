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
 * Date: 2021-03-17 14:39:09
 * Description: 
*/

#include <pch.h>
#include <kernel/comp/Timer/LibTimer.h>
#include <kernel/comp/Timer/TimerMgr.h>
#include <kernel/comp/Variant/variant_inc.h>
#include <kernel/comp/LibTime.h>
#include <kernel/comp/Utils/TlsUtil.h>
#include <kernel/comp/Log/log.h>
#include <kernel/comp/Tls/Tls.h>
#include <kernel/comp/Poller/Poller.h>

KERNEL_BEGIN


LibTimer::LibTimer(TimerMgr *mgr)
    :_data(NULL)
    ,_timeroutHandler(NULL)
    ,_cancelHandler(NULL)
{
    _mgr = mgr;
    if(!_mgr)
    {
        auto tlsDef = KERNEL_NS::TlsUtil::GetDefTls();
        auto poller = tlsDef->_tlsComps->GetPoller();
        _mgr = poller->GetTimerMgr();

        if(UNLIKELY(!_mgr))
        {// 若为空则使用线程本地存储的定时管理器
            if (g_Log)
                g_Log->Error(LOGFMT_OBJ_TAG("poller timer mgr is null please check poller:%s"), poller->ToString().c_str());
        }
    }

    _data = _mgr->NewTimeData(this);
}

LibTimer::~LibTimer()
{
    if(LIKELY(_data))
        _mgr->OnTimerDestroy(_data);
    _data = NULL;
    _mgr = NULL;

    CRYSTAL_DELETE_SAFE(_cancelHandler);
    CRYSTAL_DELETE_SAFE(_timeroutHandler);
}

void LibTimer::Release()
{
    LibTimer::DeleteThreadLocal_LibTimer(this);
}

void LibTimer::Cancel()
{
    if(LIKELY(_data->_isScheduing))
    {
        _mgr->UnRegister(_data);

        _data->_isScheduing = false;

        if(_cancelHandler)
            _cancelHandler->Invoke(this);
    }
}

// void LibTimer::Schedule(Int64 startTime, Int64 milliSecPeriod)
// {
//     Int64 newPeriod = milliSecPeriod * TimeDefs::NANO_SECOND_PER_MILLI_SECOND;

//     // 保证过期时间不小于当前时间
//     const auto curTime = TimeUtil::GetFastNanoTimestamp();
//     Int64 expiredTime = (startTime + newPeriod);
//     expiredTime = expiredTime < curTime ? curTime : expiredTime;

//     // 在定时中先取消定时
//     if(_data->_isScheduing)
//         Cancel();

//     // 重新加入定时
//     _mgr->Register(_data, expiredTime, newPeriod);
// }

void LibTimer::ScheduleNano(Int64 startTime, Int64 nanoSecPeriod)
{
    // 保证过期时间不小于当前时间
    const auto curTime = TimeUtil::GetFastNanoTimestamp();
    Int64 expiredTime = startTime + nanoSecPeriod;
    expiredTime = expiredTime < curTime ? curTime : expiredTime;

    // 在定时中先取消定时
    if(_data->_isScheduing)
        Cancel();

    // 重新加入定时
    _mgr->Register(_data, expiredTime, nanoSecPeriod);
}

LibString LibTimer::ToString() const
{
    LibString info;
    info.AppendFormat("_mgr[%p], _data[%s], _timeroutHandler:[%p, owner:%s, callback:%s], _cancelHandler[%p]"
    , _mgr, _data ? _data->ToString().c_str() : "", _timeroutHandler, _timeroutHandler ? _timeroutHandler->GetOwnerRtti().c_str() : "", _timeroutHandler ? _timeroutHandler->GetCallbackRtti().c_str() : "",  _cancelHandler);

    return info;
}

void LibTimer::ClearParams()
{
    _data->_params->BecomeNil();
}

KERNEL_END
