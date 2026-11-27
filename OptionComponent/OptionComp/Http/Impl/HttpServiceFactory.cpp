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
 * Description: HTTP服务器组件工厂实现
*/

#include <pch.h>
#include <OptionComp/Http/Impl/HttpServiceFactory.h>
#include <OptionComp/Http/Impl/HttpService.h>
#include <kernel/comp/Utils/RttiUtil.h>

KERNEL_BEGIN

CompFactory *HttpServiceFactory::FactoryCreate() { return new HttpServiceFactory(); }
void HttpServiceFactory::Release() { CRYSTAL_DELETE(this); }

CompObject *HttpServiceFactory::Create() const
{
    auto *service = new HttpService();
    service->SetInterfaceTypeId(KERNEL_NS::RttiUtil::GetTypeId<IHttpService>());
    return service;
}

KERNEL_END
