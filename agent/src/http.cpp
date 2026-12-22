#include "agent/http.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winhttp.h>
#else
#include <curl/curl.h>
#endif

namespace agent {

namespace {

thread_local std::string g_lastError;
thread_local HttpResponse g_lastResponse;

std::string lowerAscii(std::string s) {
  for (char& c : s) c = (char)std::tolower((unsigned char)c);
  return s;
}

std::string trim(std::string s) {
  size_t b = 0, e = s.size();
  while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) b++;
  while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) e--;
  return s.substr(b, e - b);
}

bool startsWithNoCase(std::string const& s, char const* prefix) {
  size_t n = std::strlen(prefix);
  if (s.size() < n) return false;
  for (size_t i = 0; i < n; i++)
    if (std::tolower((unsigned char)s[i]) != std::tolower((unsigned char)prefix[i])) return false;
  return true;
}

struct Url {
  std::string scheme;
  std::string host;  // IPv6 literals keep their brackets
  std::string path;  // starts with '/', includes the query string
  std::string userinfo;
  int port = 0;
  bool secure = false;
};

bool parseUrl(std::string const& url, Url& u) {
  size_t p = url.find("://");
  if (p == std::string::npos) return false;
  u.scheme = lowerAscii(url.substr(0, p));
  if (u.scheme != "http" && u.scheme != "https") return false;
  u.secure = (u.scheme == "https");

  size_t start = p + 3;
  size_t pathStart = url.find_first_of("/?#", start);
  std::string authority = url.substr(start, pathStart == std::string::npos ? std::string::npos
                                                                          : pathStart - start);
  std::string rest = pathStart == std::string::npos ? std::string() : url.substr(pathStart);
  if (rest.empty() || rest[0] == '?' || rest[0] == '#') rest = "/" + rest;
  size_t hash = rest.find('#');
  if (hash != std::string::npos) rest.erase(hash);
  u.path = rest;

  if (authority.empty()) return false;
  size_t at = authority.rfind('@');
  if (at != std::string::npos) {
    u.userinfo = authority.substr(0, at);
    authority.erase(0, at + 1);
  }
  if (authority.empty()) return false;
  if (authority[0] == '[') {
    size_t close = authority.find(']');
    if (close == std::string::npos) return false;
    u.host = authority.substr(0, close + 1);
    if (close + 1 < authority.size() && authority[close + 1] == ':')
      u.port = std::atoi(authority.c_str() + close + 2);
  } else {
    size_t colon = authority.rfind(':');
    bool portLike = colon != std::string::npos && colon + 1 < authority.size();
    if (portLike) {
      for (size_t i = colon + 1; i < authority.size(); i++) {
        if (!std::isdigit((unsigned char)authority[i])) { portLike = false; break; }
      }
    }
    if (portLike) {
      u.port = std::atoi(authority.c_str() + colon + 1);
      u.host = authority.substr(0, colon);
    } else {
      u.host = authority;
    }
  }
  if (u.host.empty()) return false;
  if (u.port <= 0) u.port = u.secure ? 443 : 80;
  return true;
}

std::string authorityOf(Url const& u) {
  bool defaultPort = (u.secure && u.port == 443) || (!u.secure && u.port == 80);
  return defaultPort ? u.host : u.host + ":" + std::to_string(u.port);
}

std::string normalizePath(std::string const& path) {
  std::vector<std::string> parts;
  bool leading = !path.empty() && path[0] == '/';
  size_t i = 0;
  while (i < path.size()) {
    size_t j = path.find('/', i);
    std::string seg = path.substr(i, j == std::string::npos ? std::string::npos : j - i);
    i = (j == std::string::npos) ? path.size() : j + 1;
    if (seg.empty() || seg == ".") continue;
    if (seg == "..") {
      if (!parts.empty()) parts.pop_back();
      continue;
    }
    parts.push_back(std::move(seg));
  }
  std::string out = leading ? "/" : "";
  for (size_t k = 0; k < parts.size(); k++) {
    if (k) out += '/';
    out += parts[k];
  }
  if (out.empty()) out = "/";
  return out;
}

// Resolve a Location header against the URL that produced it. Returns an
// empty string when the value cannot be resolved.
std::string resolveRedirect(std::string const& baseUrl, std::string const& location) {
  std::string loc = trim(location);
  if (loc.empty()) return {};
  if (startsWithNoCase(loc, "http://") || startsWithNoCase(loc, "https://")) return loc;
  Url base;
  if (!parseUrl(baseUrl, base)) return {};
  if (loc.size() >= 2 && loc[0] == '/' && loc[1] == '/') return base.scheme + ":" + loc;
  if (loc[0] == '/') return base.scheme + "://" + authorityOf(base) + loc;

  std::string dir = base.path;
  size_t q = dir.find('?');
  if (q != std::string::npos) dir.erase(q);
  size_t slash = dir.rfind('/');
  dir = (slash == std::string::npos) ? "/" : dir.substr(0, slash + 1);
  return base.scheme + "://" + authorityOf(base) + normalizePath(dir + loc);
}

std::string headerValue(std::vector<std::pair<std::string, std::string>> const& hs,
                        std::string const& name) {
  std::string want = lowerAscii(name);
  for (auto const& h : hs)
    if (lowerAscii(h.first) == want) return h.second;
  return {};
}

void removeHeader(std::vector<std::pair<std::string, std::string>>& hs, std::string const& name) {
  std::string want = lowerAscii(name);
  hs.erase(std::remove_if(hs.begin(), hs.end(),
                          [&](auto const& h) { return lowerAscii(h.first) == want; }),
           hs.end());
}

bool isRedirectStatus(int status) {
  return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
}

// Follow curl's long-standing behaviour: 301/302/303 turn a POST into a GET
// and drop the body; 307/308 preserve both.
void applyRedirectMethod(int status, std::string& method, std::string& body) {
  if (status != 301 && status != 302 && status != 303) return;
  std::string m = lowerAscii(method);
  if (m != "get" && m != "head") {
    method = "GET";
    body.clear();
  }
}

void finishResult(HttpResponse& resp) {
  if (resp.error == NetError::None && resp.status >= 400) resp.error = NetError::Http;
  if (resp.error != NetError::None && resp.errorDetail.empty())
    resp.errorDetail = std::string(netErrorName(resp.error));
  if (resp.error != NetError::None)
    g_lastError = resp.errorDetail;
  g_lastResponse = resp;
}

}  // namespace

char const* netErrorName(NetError e) {
  switch (e) {
    case NetError::None: return "none";
    case NetError::InvalidUrl: return "invalid-url";
    case NetError::Dns: return "dns";
    case NetError::Connect: return "connect";
    case NetError::Timeout: return "timeout";
    case NetError::Tls: return "tls";
    case NetError::Proxy: return "proxy";
    case NetError::Protocol: return "protocol";
    case NetError::Truncated: return "truncated";
    case NetError::Cancelled: return "cancelled";
    case NetError::Http: return "http";
    case NetError::Unknown: return "unknown";
  }
  return "unknown";
}

#ifdef _WIN32

namespace {

std::wstring toWide(std::string const& s) {
  if (s.empty()) return L"";
  int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
  std::wstring out((size_t)n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &out[0], n);
  return out;
}

std::string fromWide(std::wstring const& s) {
  if (s.empty()) return {};
  int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0, nullptr, nullptr);
  std::string out((size_t)n, '\0');
  WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), &out[0], n, nullptr, nullptr);
  return out;
}

std::string envGet(char const* name) {
  char buf[1024];
  DWORD n = GetEnvironmentVariableA(name, buf, (DWORD)sizeof(buf));
  if (n == 0 || n >= sizeof(buf)) return {};
  return buf;
}

// Best-effort proxy from environment variables (http_proxy/https_proxy,
// lowercase and uppercase; no_proxy to exempt hosts). Many VPN/proxy tools
// publish their local proxy there; WinHTTP's own registry config often does
// not match the machine's real network.
std::string envProxyFor(bool secure, std::string const& host, bool& bypass) {
  bypass = false;
  std::string proxy = envGet(secure ? "https_proxy" : "http_proxy");
  if (proxy.empty()) proxy = envGet(secure ? "HTTPS_PROXY" : "HTTP_PROXY");
  if (proxy.empty()) return {};
  std::string noProxy = envGet("no_proxy");
  if (noProxy.empty()) noProxy = envGet("NO_PROXY");
  if (!noProxy.empty()) {
    size_t pos = 0;
    while (pos <= noProxy.size()) {
      size_t comma = noProxy.find(',', pos);
      std::string entry = noProxy.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
      entry = trim(entry);
      if (entry == "*") { bypass = true; return {}; }
      if (host == entry ||
          (!entry.empty() && entry[0] == '.' && host.size() > entry.size() &&
           host.compare(host.size() - entry.size(), entry.size(), entry) == 0)) {
        bypass = true;
        return {};
      }
      if (comma == std::string::npos) break;
      pos = comma + 1;
    }
  }
  if (host == "localhost" || host == "127.0.0.1" || host == "::1" || host == "[::1]") {
    bypass = true;
    return {};
  }
  return proxy;
}

struct ProxyParts {
  std::string host;
  std::string user;
  std::string pass;
};

ProxyParts parseProxy(std::string proxy) {
  ProxyParts p;
  auto scheme = proxy.find("://");
  if (scheme != std::string::npos) proxy.erase(0, scheme + 3);
  auto slash = proxy.find('/');
  if (slash != std::string::npos) proxy.erase(slash);
  auto at = proxy.rfind('@');
  if (at != std::string::npos) {
    std::string info = proxy.substr(0, at);
    proxy.erase(0, at + 1);
    auto colon = info.find(':');
    p.user = info.substr(0, colon);
    if (colon != std::string::npos) p.pass = info.substr(colon + 1);
  }
  p.host = proxy;
  return p;
}

std::string winErrorText(DWORD err) {
  wchar_t wbuf[512] = {0};
  DWORD n = FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, err,
                           0, wbuf, (DWORD)512, nullptr);
  while (n > 0 && (wbuf[n - 1] == L'\r' || wbuf[n - 1] == L'\n')) wbuf[--n] = 0;
  std::string mb = fromWide(std::wstring(wbuf, n));
  return mb;
}

std::string winErrorDetail(char const* ctx, DWORD err) {
  std::string text = winErrorText(err);
  std::string out = std::string(ctx) + " (WinHTTP error " + std::to_string(err) + ")";
  if (!text.empty()) out += ": " + text;
  return out;
}

NetError mapWinError(DWORD err, bool midBody) {
  switch (err) {
    case ERROR_WINHTTP_TIMEOUT: return NetError::Timeout;
    case ERROR_WINHTTP_NAME_NOT_RESOLVED: return NetError::Dns;
    case ERROR_WINHTTP_CANNOT_CONNECT: return NetError::Connect;
    case ERROR_WINHTTP_SECURE_FAILURE:
    case ERROR_WINHTTP_CLIENT_AUTH_CERT_NEEDED: return NetError::Tls;
    case ERROR_WINHTTP_OPERATION_CANCELLED: return NetError::Cancelled;
    case ERROR_WINHTTP_INVALID_URL:
    case ERROR_WINHTTP_UNRECOGNIZED_SCHEME: return NetError::InvalidUrl;
    case ERROR_WINHTTP_CONNECTION_ERROR:
    case ERROR_WINHTTP_INVALID_SERVER_RESPONSE:
    case ERROR_WINHTTP_CHUNKED_ENCODING_HEADER_SIZE_OVERFLOW:
      return midBody ? NetError::Truncated : NetError::Connect;
    default: return NetError::Unknown;
  }
}

// One WinHTTP session per thread, reused across requests so that WinHTTP can
// pool TCP/TLS connections. Reopened only when the proxy configuration
// changes.
struct SessionSlot {
  HINTERNET h = nullptr;
  std::string key;
  ~SessionSlot() {
    if (h) WinHttpCloseHandle(h);
  }
};

thread_local SessionSlot t_session;

HINTERNET sessionFor(std::string const& key, std::function<HINTERNET()> const& open) {
  if (t_session.h && t_session.key == key) return t_session.h;
  if (t_session.h) {
    WinHttpCloseHandle(t_session.h);
    t_session.h = nullptr;
  }
  HINTERNET h = open();
  if (h) {
    t_session.h = h;
    t_session.key = key;
  }
  return h;
}

#ifndef WINHTTP_OPTION_DECOMPRESSION
#define WINHTTP_OPTION_DECOMPRESSION 118
#endif
#ifndef WINHTTP_DECOMPRESSION_FLAG_ALL
#define WINHTTP_DECOMPRESSION_FLAG_ALL 3
#endif

bool queryRawHeaders(HINTERNET h, std::vector<std::pair<std::string, std::string>>& out) {
  DWORD sz = 0;
  WinHttpQueryHeaders(h, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX,
                      WINHTTP_NO_OUTPUT_BUFFER, &sz, WINHTTP_NO_HEADER_INDEX);
  if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || sz == 0) return false;
  std::wstring buf(sz / sizeof(wchar_t) + 1, L'\0');
  if (!WinHttpQueryHeaders(h, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX,
                           &buf[0], &sz, WINHTTP_NO_HEADER_INDEX))
    return false;
  std::string raw = fromWide(std::wstring(buf.c_str()));
  size_t pos = 0;
  bool first = true;
  while (pos < raw.size()) {
    size_t eol = raw.find("\r\n", pos);
    std::string line = raw.substr(pos, eol == std::string::npos ? std::string::npos : eol - pos);
    pos = (eol == std::string::npos) ? raw.size() : eol + 2;
    if (first) { first = false; continue; }  // status line
    if (line.empty()) continue;
    size_t colon = line.find(':');
    if (colon == std::string::npos) continue;
    out.emplace_back(trim(line.substr(0, colon)), trim(line.substr(colon + 1)));
  }
  return true;
}

}  // namespace

HttpResponse httpPerform(HttpRequest const& req, std::function<bool(char const*, size_t)> onChunk) {
  HttpResponse resp;
  g_lastError.clear();

  Url parsed;
  if (!parseUrl(req.url, parsed)) {
    resp.error = NetError::InvalidUrl;
    resp.errorDetail = "invalid URL: " + req.url;
    finishResult(resp);
    return resp;
  }

  int connectSec = req.timeoutSec > 0 ? req.timeoutSec : req.connectTimeoutSec;
  int idleSec = req.timeoutSec > 0 ? req.timeoutSec : req.idleTimeoutSec;
  int totalSec = req.timeoutSec > 0 ? req.timeoutSec : req.totalTimeoutSec;
  if (connectSec <= 0) connectSec = 10;
  if (idleSec <= 0) idleSec = 60;

  std::string currentUrl = req.url;
  std::string method = req.method;
  std::string body = req.body;
  auto headers = req.headers;
  int redirects = 0;

  auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(totalSec > 0 ? totalSec : 0);
  bool hasDeadline = totalSec > 0;

  for (;;) {
    Url u;
    if (!parseUrl(currentUrl, u)) {
      resp.error = NetError::InvalidUrl;
      resp.errorDetail = "invalid URL: " + currentUrl;
      break;
    }
    if (req.cancel && req.cancel->load()) {
      resp.error = NetError::Cancelled;
      resp.errorDetail = "cancelled before request";
      break;
    }

    bool bypass = false;
    std::string proxyUrl = envProxyFor(u.secure, u.host, bypass);
    ProxyParts proxy = parseProxy(proxyUrl);
    std::string sessionKey =
        std::to_string(bypass ? 0 : (proxy.host.empty() ? 1 : 2)) + "|" + proxy.host;
    HINTERNET hSession = sessionFor(sessionKey, [&]() -> HINTERNET {
      if (bypass)
        return WinHttpOpen(L"ember/0.11", WINHTTP_ACCESS_TYPE_NO_PROXY, WINHTTP_NO_PROXY_NAME,
                           WINHTTP_NO_PROXY_BYPASS, 0);
      if (!proxy.host.empty()) {
        std::wstring wp = toWide(proxy.host);
        return WinHttpOpen(L"ember/0.11", WINHTTP_ACCESS_TYPE_NAMED_PROXY, wp.c_str(),
                           WINHTTP_NO_PROXY_BYPASS, 0);
      }
      return WinHttpOpen(L"ember/0.11", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
                         WINHTTP_NO_PROXY_BYPASS, 0);
    });
    if (!hSession) {
      DWORD err = GetLastError();
      resp.error = mapWinError(err, false);
      resp.errorDetail = winErrorDetail("WinHttpOpen", err);
      break;
    }

    // Timeouts are also set on the session: some WinHTTP builds ignore them on
    // the request handle until the first byte arrives, which defeats the
    // receive timeout for servers that accept and then stall.
    WinHttpSetTimeouts(hSession, connectSec * 1000, connectSec * 1000, idleSec * 1000,
                       idleSec * 1000);
    HINTERNET hConnect = WinHttpConnect(hSession, toWide(u.host).c_str(), (INTERNET_PORT)u.port, 0);
    if (!hConnect) {
      DWORD err = GetLastError();
      resp.error = mapWinError(err, false);
      resp.errorDetail = winErrorDetail("WinHttpConnect", err);
      break;
    }

    std::wstring wMethod = toWide(method);
    std::wstring wPath = toWide(u.path);
    HINTERNET hRequest =
        WinHttpOpenRequest(hConnect, wMethod.c_str(), wPath.c_str(), nullptr, WINHTTP_NO_REFERER,
                           WINHTTP_DEFAULT_ACCEPT_TYPES, u.secure ? WINHTTP_FLAG_SECURE : 0);
    if (!hRequest) {
      DWORD err = GetLastError();
      resp.error = mapWinError(err, false);
      resp.errorDetail = winErrorDetail("WinHttpOpenRequest", err);
      WinHttpCloseHandle(hConnect);
      break;
    }

    // WinHTTP follows redirects on its own by default (and fails with 12156
    // once its internal limit is hit), which would bypass our policy checks.
    DWORD disable = WINHTTP_DISABLE_REDIRECTS;
    WinHttpSetOption(hRequest, WINHTTP_OPTION_DISABLE_FEATURE, &disable, sizeof(disable));

    std::wstring hdr;
    for (auto const& h : headers) {
      hdr += toWide(h.first);
      hdr += L": ";
      hdr += toWide(h.second);
      hdr += L"\r\n";
    }
    LPCWSTR wHdr = hdr.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : hdr.c_str();
    DWORD hdrLen = hdr.empty() ? 0 : (DWORD)hdr.size();

    int connMs = connectSec * 1000;
    int idleMs = idleSec * 1000;
    WinHttpSetTimeouts(hRequest, connMs, connMs, idleMs, idleMs);
    WinHttpSetOption(hRequest, WINHTTP_OPTION_CONNECT_TIMEOUT, &connMs, sizeof(connMs));
    WinHttpSetOption(hRequest, WINHTTP_OPTION_SEND_TIMEOUT, &idleMs, sizeof(idleMs));
    WinHttpSetOption(hRequest, WINHTTP_OPTION_RECEIVE_TIMEOUT, &idleMs, sizeof(idleMs));
#ifdef WINHTTP_OPTION_RECEIVE_RESPONSE_TIMEOUT
    WinHttpSetOption(hRequest, WINHTTP_OPTION_RECEIVE_RESPONSE_TIMEOUT, &idleMs, sizeof(idleMs));
#endif
    if (req.decompress) {
      DWORD flags = WINHTTP_DECOMPRESSION_FLAG_ALL;
      WinHttpSetOption(hRequest, WINHTTP_OPTION_DECOMPRESSION, &flags, sizeof(flags));
    }
    if (!proxy.user.empty()) {
      WinHttpSetCredentials(hRequest, WINHTTP_AUTH_TARGET_PROXY, WINHTTP_AUTH_SCHEME_BASIC,
                            toWide(proxy.user).c_str(), toWide(proxy.pass).c_str(), nullptr);
    }

    BOOL sent = WinHttpSendRequest(
        hRequest, wHdr, hdrLen,
        body.empty() ? WINHTTP_NO_REQUEST_DATA : (LPVOID)body.data(), (DWORD)body.size(),
        (DWORD)body.size(), 0);
    if (!sent) {
      DWORD err = GetLastError();
      resp.error = mapWinError(err, false);
      resp.errorDetail = winErrorDetail("WinHttpSendRequest", err);
      WinHttpCloseHandle(hRequest);
      WinHttpCloseHandle(hConnect);
      break;
    }
    if (!WinHttpReceiveResponse(hRequest, nullptr)) {
      DWORD err = GetLastError();
      resp.error = mapWinError(err, false);
      resp.errorDetail = winErrorDetail("WinHttpReceiveResponse", err);
      WinHttpCloseHandle(hRequest);
      WinHttpCloseHandle(hConnect);
      break;
    }

    DWORD status = 0;
    DWORD sz = sizeof(status);
    if (!WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz,
                             WINHTTP_NO_HEADER_INDEX)) {
      DWORD err = GetLastError();
      resp.error = NetError::Protocol;
      resp.errorDetail = winErrorDetail("WinHttpQueryHeaders(status)", err);
      WinHttpCloseHandle(hRequest);
      WinHttpCloseHandle(hConnect);
      break;
    }
    resp.status = (int)status;

    std::vector<std::pair<std::string, std::string>> hdrs;
    queryRawHeaders(hRequest, hdrs);

    if (resp.status == 407 && proxy.user.empty()) {
      resp.error = NetError::Proxy;
      resp.errorDetail = "proxy authentication required (407) for " + currentUrl;
      WinHttpCloseHandle(hRequest);
      WinHttpCloseHandle(hConnect);
      break;
    }

    if (isRedirectStatus(resp.status) && req.followRedirects && redirects < req.maxRedirects) {
      std::string location = headerValue(hdrs, "Location");
      std::string next = resolveRedirect(currentUrl, location);
      if (!next.empty()) {
        Url nu;
        if (parseUrl(next, nu)) {
          if (u.secure && !nu.secure) {
            resp.error = NetError::Protocol;
            resp.errorDetail = "refusing https -> http redirect to " + next;
            WinHttpCloseHandle(hRequest);
            WinHttpCloseHandle(hConnect);
            break;
          }
          if (lowerAscii(nu.host) != lowerAscii(u.host)) {
            removeHeader(headers, "Authorization");
            removeHeader(headers, "Cookie");
          }
          applyRedirectMethod(resp.status, method, body);
          currentUrl = next;
          redirects++;
          WinHttpCloseHandle(hRequest);
          WinHttpCloseHandle(hConnect);
          continue;
        }
      }
    }

    if (hasDeadline && std::chrono::steady_clock::now() > deadline) {
      resp.error = NetError::Timeout;
      resp.errorDetail = "total timeout after " + std::to_string(totalSec) + "s";
      resp.truncated = resp.bytes > 0;
      WinHttpCloseHandle(hRequest);
      WinHttpCloseHandle(hConnect);
      break;
    }

    BYTE buf[16384];
    bool done = false;
    while (!done) {
      if (req.cancel && req.cancel->load()) {
        resp.error = NetError::Cancelled;
        resp.errorDetail = "cancelled by user";
        break;
      }
      if (hasDeadline && std::chrono::steady_clock::now() > deadline) {
        resp.error = NetError::Timeout;
        resp.errorDetail = "total timeout after " + std::to_string(totalSec) + "s";
        resp.truncated = true;
        break;
      }
      DWORD read = 0;
      if (!WinHttpReadData(hRequest, buf, sizeof(buf), &read)) {
        DWORD err = GetLastError();
        resp.error = mapWinError(err, resp.bytes > 0);
        resp.errorDetail = winErrorDetail("WinHttpReadData", err);
        resp.truncated = true;
        break;
      }
      if (read == 0) break;  // clean end of body
      resp.bytes += read;
      if (onChunk && !onChunk((char const*)buf, read)) {
        resp.error = NetError::Cancelled;
        resp.errorDetail = "cancelled by consumer";
        break;
      }
    }

    // A clean read loop that ended short of Content-Length is a truncated
    // response, not a success. Skipped when decompression rewrites lengths.
    std::string contentEncoding = headerValue(hdrs, "Content-Encoding");
    bool encoded = !contentEncoding.empty() && lowerAscii(contentEncoding) != "identity";
    if (resp.error == NetError::None && !encoded) {
      std::string cl = headerValue(hdrs, "Content-Length");
      if (!cl.empty()) {
        unsigned long long want = std::strtoull(cl.c_str(), nullptr, 10);
        if (want > 0 && resp.bytes < (size_t)want) {
          resp.error = NetError::Truncated;
          resp.errorDetail = "short body: received " + std::to_string(resp.bytes) + " of " +
                             std::to_string(want) + " bytes";
          resp.truncated = true;
        }
      }
    }

    if (req.captureHeaders) resp.headers = hdrs;
    WinHttpCloseHandle(hRequest);
    WinHttpCloseHandle(hConnect);
    break;
  }

  finishResult(resp);
  return resp;
}

#else  // POSIX / libcurl

namespace {

std::once_flag g_curlOnce;

void ensureCurl() {
  std::call_once(g_curlOnce, []() { curl_global_init(CURL_GLOBAL_DEFAULT); });
}

struct CurlSlot {
  CURL* h = nullptr;
  ~CurlSlot() {
    if (h) curl_easy_cleanup(h);
  }
};

thread_local CurlSlot t_curl;

struct CurlSink {
  std::function<bool(char const*, size_t)> cb;
  std::shared_ptr<std::atomic<bool>> cancel;
  bool aborted = false;
  size_t bytes = 0;
};

size_t curlWrite(char* ptr, size_t size, size_t nmemb, void* userdata) {
  auto* sink = (CurlSink*)userdata;
  size_t n = size * nmemb;
  if (sink->cancel && sink->cancel->load()) {
    sink->aborted = true;
    return 0;
  }
  if (sink->cb && !sink->cb(ptr, n)) {
    sink->aborted = true;
    return 0;
  }
  sink->bytes += n;
  return n;
}

size_t curlHeader(char* ptr, size_t size, size_t nmemb, void* userdata) {
  auto* hs = (std::vector<std::pair<std::string, std::string>>*)userdata;
  size_t n = size * nmemb;
  std::string line(ptr, n);
  while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
  if (line.empty()) return n;
  if (line.rfind("HTTP/", 0) == 0) {
    hs->clear();  // new response (e.g. after a redirect)
    return n;
  }
  size_t colon = line.find(':');
  if (colon != std::string::npos)
    hs->emplace_back(trim(line.substr(0, colon)), trim(line.substr(colon + 1)));
  return n;
}

int curlProgress(void* userdata, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
  auto* sink = (CurlSink*)userdata;
  return (sink->cancel && sink->cancel->load()) ? 1 : 0;
}

NetError mapCurl(CURLcode rc, bool aborted, bool midBody) {
  if (aborted) return NetError::Cancelled;
  switch (rc) {
    case CURLE_OK: return NetError::None;
    case CURLE_UNSUPPORTED_PROTOCOL:
    case CURLE_URL_MALFORMAT: return NetError::InvalidUrl;
    case CURLE_COULDNT_RESOLVE_PROXY:
    case CURLE_COULDNT_RESOLVE_HOST: return NetError::Dns;
    case CURLE_COULDNT_CONNECT: return NetError::Connect;
    case CURLE_OPERATION_TIMEDOUT: return NetError::Timeout;
    case CURLE_SSL_CONNECT_ERROR:
    case CURLE_PEER_FAILED_VERIFICATION:
    case CURLE_SSL_CERTPROBLEM:
    case CURLE_SSL_CIPHER:
    case CURLE_SSL_CACERT_BADFILE: return NetError::Tls;
    case CURLE_TOO_MANY_REDIRECTS: return NetError::Protocol;
    case CURLE_GOT_NOTHING:
    case CURLE_RECV_ERROR:
    case CURLE_PARTIAL_FILE:
    case CURLE_HTTP2: return midBody ? NetError::Truncated : NetError::Connect;
    default: return NetError::Unknown;
  }
}

}  // namespace

HttpResponse httpPerform(HttpRequest const& req, std::function<bool(char const*, size_t)> onChunk) {
  HttpResponse resp;
  g_lastError.clear();
  ensureCurl();
  if (!t_curl.h) t_curl.h = curl_easy_init();
  if (!t_curl.h) {
    resp.error = NetError::Unknown;
    resp.errorDetail = "curl_easy_init failed";
    finishResult(resp);
    return resp;
  }

  int connectSec = req.timeoutSec > 0 ? req.timeoutSec : req.connectTimeoutSec;
  int idleSec = req.timeoutSec > 0 ? req.timeoutSec : req.idleTimeoutSec;
  int totalSec = req.timeoutSec > 0 ? req.timeoutSec : req.totalTimeoutSec;
  if (connectSec <= 0) connectSec = 10;
  if (idleSec <= 0) idleSec = 60;

  std::string currentUrl = req.url;
  std::string method = req.method;
  std::string body = req.body;
  auto headers = req.headers;
  int redirects = 0;

  for (;;) {
    Url u;
    if (!parseUrl(currentUrl, u)) {
      resp.error = NetError::InvalidUrl;
      resp.errorDetail = "invalid URL: " + currentUrl;
      break;
    }
    if (req.cancel && req.cancel->load()) {
      resp.error = NetError::Cancelled;
      resp.errorDetail = "cancelled before request";
      break;
    }

    curl_easy_reset(t_curl.h);
    CurlSink sink;
    sink.cb = onChunk;
    sink.cancel = req.cancel;
    std::vector<std::pair<std::string, std::string>> hdrs;

    curl_slist* hlist = nullptr;
    for (auto const& h : headers) {
      std::string line = h.first + ": " + h.second;
      hlist = curl_slist_append(hlist, line.c_str());
    }

    curl_easy_setopt(t_curl.h, CURLOPT_URL, currentUrl.c_str());
    curl_easy_setopt(t_curl.h, CURLOPT_CUSTOMREQUEST, method.c_str());
    if (!body.empty()) {
      curl_easy_setopt(t_curl.h, CURLOPT_POSTFIELDS, body.data());
      curl_easy_setopt(t_curl.h, CURLOPT_POSTFIELDSIZE, (long)body.size());
    } else if (lowerAscii(method) != "get" && lowerAscii(method) != "head") {
      curl_easy_setopt(t_curl.h, CURLOPT_POSTFIELDSIZE, 0L);
    }
    if (hlist) curl_easy_setopt(t_curl.h, CURLOPT_HTTPHEADER, hlist);
    curl_easy_setopt(t_curl.h, CURLOPT_WRITEFUNCTION, curlWrite);
    curl_easy_setopt(t_curl.h, CURLOPT_WRITEDATA, &sink);
    curl_easy_setopt(t_curl.h, CURLOPT_HEADERFUNCTION, curlHeader);
    curl_easy_setopt(t_curl.h, CURLOPT_HEADERDATA, &hdrs);
    curl_easy_setopt(t_curl.h, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(t_curl.h, CURLOPT_CONNECTTIMEOUT, (long)connectSec);
    curl_easy_setopt(t_curl.h, CURLOPT_TIMEOUT, (long)(totalSec > 0 ? totalSec : 0));
    curl_easy_setopt(t_curl.h, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(t_curl.h, CURLOPT_LOW_SPEED_TIME, (long)idleSec);
    curl_easy_setopt(t_curl.h, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(t_curl.h, CURLOPT_XFERINFOFUNCTION, curlProgress);
    curl_easy_setopt(t_curl.h, CURLOPT_XFERINFODATA, &sink);
    curl_easy_setopt(t_curl.h, CURLOPT_FOLLOWLOCATION, 0L);
    if (req.decompress) curl_easy_setopt(t_curl.h, CURLOPT_ACCEPT_ENCODING, "");

    CURLcode rc = curl_easy_perform(t_curl.h);
    long status = 0;
    curl_easy_getinfo(t_curl.h, CURLINFO_RESPONSE_CODE, &status);
    if (rc == CURLE_OK) {
      resp.status = (int)status;
      resp.bytes = sink.bytes;
    } else {
      resp.status = (int)status;
      resp.error = mapCurl(rc, sink.aborted, sink.bytes > 0);
      resp.errorDetail = std::string("curl: ") + curl_easy_strerror(rc) + " (" +
                         std::to_string((int)rc) + ") while requesting " + currentUrl;
      if (resp.error == NetError::Truncated) resp.truncated = true;
    }
    if (req.captureHeaders) resp.headers = hdrs;

    if (rc == CURLE_OK && isRedirectStatus(resp.status) && req.followRedirects &&
        redirects < req.maxRedirects) {
      char* redirectUrl = nullptr;
      curl_easy_getinfo(t_curl.h, CURLINFO_REDIRECT_URL, &redirectUrl);
      std::string next = redirectUrl ? std::string(redirectUrl) : std::string();
      if (next.empty()) next = resolveRedirect(currentUrl, headerValue(hdrs, "Location"));
      if (!next.empty()) {
        Url nu;
        if (parseUrl(next, nu)) {
          if (u.secure && !nu.secure) {
            resp.error = NetError::Protocol;
            resp.errorDetail = "refusing https -> http redirect to " + next;
            if (hlist) curl_slist_free_all(hlist);
            break;
          }
          if (lowerAscii(nu.host) != lowerAscii(u.host)) {
            removeHeader(headers, "Authorization");
            removeHeader(headers, "Cookie");
          }
          applyRedirectMethod(resp.status, method, body);
          currentUrl = next;
          redirects++;
          resp.bytes = 0;
          resp.status = -1;
          if (hlist) curl_slist_free_all(hlist);
          continue;
        }
      }
    }

    std::string contentEncoding = headerValue(hdrs, "Content-Encoding");
    bool encoded = !contentEncoding.empty() && lowerAscii(contentEncoding) != "identity";
    if (rc == CURLE_OK && !encoded) {
      std::string cl = headerValue(hdrs, "Content-Length");
      if (!cl.empty()) {
        unsigned long long want = std::strtoull(cl.c_str(), nullptr, 10);
        if (want > 0 && resp.bytes < (size_t)want) {
          resp.error = NetError::Truncated;
          resp.errorDetail = "short body: received " + std::to_string(resp.bytes) + " of " +
                             std::to_string(want) + " bytes";
          resp.truncated = true;
        }
      }
    }

    if (hlist) curl_slist_free_all(hlist);
    break;
  }

  finishResult(resp);
  return resp;
}

#endif  // _WIN32

int httpRequest(HttpRequest const& req, std::function<void(char const*, size_t)> onChunk) {
  HttpResponse resp = httpPerform(req, [&](char const* p, size_t n) {
    if (onChunk) onChunk(p, n);
    return true;
  });
  if (resp.error == NetError::Cancelled) return -1;
  if (resp.status < 0) return -1;
  return resp.status;
}

std::string httpLastErrorDetail() { return g_lastError; }

HttpResponse httpLastResponse() { return g_lastResponse; }

}  // namespace agent
