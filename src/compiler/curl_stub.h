// curl_stub.h — GMF-safe curl stubs when <curl/curl.h> is absent.
#pragma once
#ifndef AURA_CURL_STUB_H
#define AURA_CURL_STUB_H
typedef void CURL;
struct curl_slist {};
using CURLcode = int;
using CURLoption = int;
constexpr CURLoption CURLOPT_URL = 10002;
constexpr CURLoption CURLOPT_HTTPGET = 80;
constexpr CURLoption CURLOPT_NOBODY = 44;
constexpr CURLoption CURLOPT_CUSTOMREQUEST = 10036;
constexpr CURLoption CURLOPT_HEADERFUNCTION = 20079;
constexpr CURLoption CURLOPT_HEADERDATA = 10029;
constexpr CURLoption CURLOPT_POST = 47;
constexpr CURLoption CURLOPT_POSTFIELDS = 10015;
constexpr CURLoption CURLOPT_POSTFIELDSIZE = 60;
constexpr CURLoption CURLOPT_HTTPHEADER = 10023;
constexpr CURLoption CURLOPT_WRITEFUNCTION = 20011;
constexpr CURLoption CURLOPT_WRITEDATA = 10001;
constexpr CURLoption CURLOPT_TIMEOUT = 13;
constexpr CURLoption CURLOPT_CONNECTTIMEOUT = 78;
constexpr CURLoption CURLOPT_NOSIGNAL = 99;
constexpr CURLoption CURLOPT_SSL_VERIFYPEER = 64;
constexpr CURLoption CURLOPT_SSL_VERIFYHOST = 81;
constexpr CURLoption CURLOPT_USERAGENT = 10018;
constexpr CURLoption CURLOPT_FOLLOWLOCATION = 52;
#ifndef CURLOPT_PROTOCOLS
constexpr CURLoption CURLOPT_PROTOCOLS = 181;
#endif
#ifndef CURLOPT_REDIR_PROTOCOLS
constexpr CURLoption CURLOPT_REDIR_PROTOCOLS = 182;
#endif
#ifndef CURLPROTO_HTTP
constexpr long CURLPROTO_HTTP = 1L;
#endif
#ifndef CURLPROTO_HTTPS
constexpr long CURLPROTO_HTTPS = 2L;
#endif
constexpr CURLcode CURLE_OK = 0;
constexpr CURLcode CURLE_OPERATION_TIMEDOUT = 28;
#endif
