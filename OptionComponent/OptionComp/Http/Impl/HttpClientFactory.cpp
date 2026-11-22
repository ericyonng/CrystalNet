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
 * Author: CrystalNet
 * Description: HTTP客户端组件工厂实现
*/

#include <pch.h>
#include <OptionComp/Http/Impl/HttpClientFactory.h>
#include <OptionComp/Http/Impl/HttpClient.h>
#include <kernel/comp/Utils/RttiUtil.h>

KERNEL_BEGIN

CompFactory *HttpClientFactory::FactoryCreate() { return new HttpClientFactory(); }
void HttpClientFactory::Release() { CRYSTAL_DELETE(this); }

CompObject *HttpClientFactory::Create() const
{
    auto *client = new HttpClient();
    client->SetInterfaceTypeId(KERNEL_NS::RttiUtil::GetTypeId<IHttpClient>());
    return client;
}

KERNEL_END
