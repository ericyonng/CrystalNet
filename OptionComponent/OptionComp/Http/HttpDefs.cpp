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
 * Description: HTTP公共类型实现
*/

#include <pch.h>
#include <OptionComp/Http/HttpDefs.h>
#include <cstring>

KERNEL_BEGIN

const Byte8 *HttpMethodType::ToString(Int32 method)
{
    switch(method)
    {
    case Get: return "GET";
    case Post: return "POST";
    case Head: return "HEAD";
    case Put: return "PUT";
    case Delete: return "DELETE";
    case Options: return "OPTIONS";
    case Patch: return "PATCH";
    default: return "UNKNOWN";
    }
}

Int32 HttpMethodType::FromString(const Byte8 *method, UInt64 len)
{
    if(!method)
        return Unknown;
    if(len == 3)
    {
        if(::strncmp(method, "GET", 3) == 0) return Get;
        if(::strncmp(method, "PUT", 3) == 0) return Put;
    }
    else if(len == 4)
    {
        if(::strncmp(method, "POST", 4) == 0) return Post;
        if(::strncmp(method, "HEAD", 4) == 0) return Head;
    }
    else if(len == 5 && ::strncmp(method, "PATCH", 5) == 0) return Patch;
    else if(len == 6 && ::strncmp(method, "DELETE", 6) == 0) return Delete;
    else if(len == 7 && ::strncmp(method, "OPTIONS", 7) == 0) return Options;
    return Unknown;
}

const Byte8 *HttpStatusCode::Reason(Int32 statusCode)
{
    switch(statusCode)
    {
    case Continue: return "Continue";
    case SwitchingProtocols: return "Switching Protocols";
    case Ok: return "OK";
    case Created: return "Created";
    case Accepted: return "Accepted";
    case NoContent: return "No Content";
    case MovedPermanently: return "Moved Permanently";
    case Found: return "Found";
    case NotModified: return "Not Modified";
    case BadRequest: return "Bad Request";
    case Unauthorized: return "Unauthorized";
    case Forbidden: return "Forbidden";
    case NotFound: return "Not Found";
    case MethodNotAllowed: return "Method Not Allowed";
    case RequestTimeout: return "Request Timeout";
    case LengthRequired: return "Length Required";
    case PayloadTooLarge: return "Payload Too Large";
    case InternalServerError: return "Internal Server Error";
    case NotImplemented: return "Not Implemented";
    case BadGateway: return "Bad Gateway";
    case ServiceUnavailable: return "Service Unavailable";
    case GatewayTimeout: return "Gateway Timeout";
    default: return "Unknown";
    }
}

KERNEL_END
