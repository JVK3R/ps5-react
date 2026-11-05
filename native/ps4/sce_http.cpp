// Copyright (C) 2026 half144 and PS5 React contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// Additional attribution term: see LICENSE-ATTRIBUTION.
#include "sce_http.hpp"
#include "app_config.hpp"
#include "ps4_log.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cctype>
#include <cstring>
#include <iterator>
#include <mutex>
#include <string_view>


// Sony's own signatures: the toolchain's Http.h declares several of these without parameters.
extern "C" {
int sceSysmoduleLoadModuleInternal(std::uint32_t id);
int sceNetInit(void);
int sceNetPoolCreate(const char* name, int size, int flags);
int sceNetPoolDestroy(int id);
int sceSslInit(std::size_t pool);
int sceSslTerm(int id);
int sceHttpInit(int net, int ssl, std::size_t pool);
int sceHttpTerm(int id);
int sceHttpCreateTemplate(int context, const char* agent, int version, int auto_proxy);
int sceHttpDeleteTemplate(int id);
int sceHttpCreateConnectionWithURL(int template_id, const char* url, int keep_alive);
int sceHttpDeleteConnection(int id);
int sceHttpCreateRequestWithURL(int connection, int method, const char* url, std::uint64_t length);
int sceHttpCreateRequestWithURL2(int connection, const char* method, const char* url, std::uint64_t length);
int sceHttpDeleteRequest(int id);
int sceHttpAddRequestHeader(int id, const char* name, const char* value, int mode);
int sceHttpSendRequest(int id, const void* data, std::size_t size);
int sceHttpGetStatusCode(int id, int* status);
int sceHttpGetAllResponseHeaders(int id, char** header, std::size_t* size);
int sceHttpGetResponseContentLength(int id, int* result, std::uint64_t* length);
int sceHttpReadData(int id, void* data, std::size_t size);
int sceHttpAbortRequest(int id);
int sceHttpSetConnectTimeOut(int id, std::uint32_t usec);
int sceHttpSetSendTimeOut(int id, std::uint32_t usec);
int sceHttpSetRecvTimeOut(int id, std::uint32_t usec);
int sceHttpSetResolveTimeOut(int id, std::uint32_t usec);
int sceHttpSetResolveRetry(int id, int retry);
int sceHttpSetAutoRedirect(int id, int enable);
int sceHttpSetAcceptEncodingGZIPEnabled(int id, int enable);
int sceHttpSetInflateGZIPEnabled(int id, int enable);
int sceHttpSetResponseHeaderMaxSize(int id, std::size_t size);
int sceHttpsEnableOption(int id, std::uint32_t flags);
int sceHttpsLoadCert(int http, int count, const void* const* ca_list, const void* cert, const void* key);
}

namespace sce_http {
namespace {
// ORBIS_SYSMODULE_INTERNAL_*: libSceNet, libSceSsl and libSceHttp, loaded in that order (each uses the one before).
constexpr std::uint32_t kNetModule = 0x8000001C, kSslModule = 0x8000000B, kHttpModule = 0x8000000A;
// SCE_HTTPS_FLAG_SNI: the host name in the handshake, without which Cloudflare and GitHub refuse it.
constexpr std::uint32_t kHttpsSni = 0x80;
constexpr int kHttpVersion11 = 2;
constexpr int kHeaderOverwrite = 0;
constexpr int kContentLengthExists = 0;
constexpr std::size_t kReadSize = 64 * 1024;
// At most two kept open a thread: ten threads hold twenty sockets at most.
constexpr std::size_t kConnectionsPerClient = 2;
constexpr std::uint32_t kAborted = 0x80431080u;
// As many redirects as curl follows on the PS5, and as much of a redirect's own body as is read off to keep its
// connection.
constexpr int kRedirects = 5;
constexpr std::uint64_t kRedirectBody = 64 * 1024;

// A certificate as libSceSsl takes it (SceSslData).
struct SslData {
  const char* ptr;
  std::size_t size;
};

// PS4 Beta 4: roots the console's own list lacks, for the hosts that need them. 1fichier's chain ends at GlobalSign
// Root R46 (2019), which firmware 11.00 does not trust ("SSL certificate not trusted"), so its pages never loaded; the
// free download (app state/download-sources.js) reads them. Real-Debrid's ends at DigiCert Global Root G2, not known
// to be on the list either. They are loaded into an HTTP context of their own that only those hosts use: whether
// sceHttpsLoadCert adds to the console's list or replaces it, every other host keeps the console's. With them, two
// roots those hosts' download servers may use. From curl's Mozilla bundle (cacert-2026-09-25.pem, the PS4 curl
// build's), by SHA-256.
struct Root {
  const char* name;
  const char* pem;
};
constexpr Root kExtraRoots[] = {
    // GlobalSign Root R46, 4FA3126D8D3A11D1C4855A4F807CBAD6CF919D3A5A88B03BEA2C6372D93C40C9
    {"GlobalSign Root R46",
     "-----BEGIN CERTIFICATE-----\n"
     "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\n"
     "QEUxeCp6\n"
     "-----END CERTIFICATE-----\n"},
    // DigiCert Global Root G2, CB3CCBB76031E5E0138F8DD39A23F9DE47FFC35E43C1144CEA27D46A5AB1CB5F
    {"DigiCert Global Root G2",
     "-----BEGIN CERTIFICATE-----\n"
     "MIIDjjCCAnagAwIBAgIQAzrx5qcRqaC7KGSxHQn65TANBgkqhkiG9w0BAQsFADBhMQswCQYDVQQG\n"
     "EwJVUzEVMBMGA1UEChMMRGlnaUNlcnQgSW5jMRkwFwYDVQQLExB3d3cuZGlnaWNlcnQuY29tMSAw\n"
     "HgYDVQQDExdEaWdpQ2VydCBHbG9iYWwgUm9vdCBHMjAeFw0xMzA4MDExMjAwMDBaFw0zODAxMTUx\n"
     "MjAwMDBaMGExCzAJBgNVBAYTAlVTMRUwEwYDVQQKEwxEaWdpQ2VydCBJbmMxGTAXBgNVBAsTEHd3\n"
     "dy5kaWdpY2VydC5jb20xIDAeBgNVBAMTF0RpZ2lDZXJ0IEdsb2JhbCBSb290IEcyMIIBIjANBgkq\n"
     "hkiG9w0BAQEFAAOCAQ8AMIIBCgKCAQEAuzfNNNx7a8myaJCtSnX/RrohCgiN9RlUyfuI2/Ou8jqJ\n"
     "kTx65qsGGmvPrC3oXgkkRLpimn7Wo6h+4FR1IAWsULecYxpsMNzaHxmx1x7e/dfgy5SDN67sH0NO\n"
     "3Xss0r0upS/kqbitOtSZpLYl6ZtrAGCSYP9PIUkY92eQq2EGnI/yuum06ZIya7XzV+hdG82MHauV\n"
     "BJVJ8zUtluNJbd134/tJS7SsVQepj5WztCO7TG1F8PapspUwtP1MVYwnSlcUfIKdzXOS0xZKBgyM\n"
     "UNGPHgm+F6HmIcr9g+UQvIOlCsRnKPZzFBQ9RnbDhxSJITRNrw9FDKZJobq7nMWxM4MphQIDAQAB\n"
     "o0IwQDAPBgNVHRMBAf8EBTADAQH/MA4GA1UdDwEB/wQEAwIBhjAdBgNVHQ4EFgQUTiJUIBiV5uNu\n"
     "5g/6+rkS7QYXjzkwDQYJKoZIhvcNAQELBQADggEBAGBnKJRvDkhj6zHd6mcY1Yl9PMWLSn/pvtsr\n"
     "F9+wX3N3KjITOYFnQoQj8kVnNeyIv/iPsGEMNKSuIEyExtv4NeF22d+mQrvHRAiGfzZ0JFrabA0U\n"
     "WTW98kndth/Jsw1HKj2ZL7tcu7XUIOGZX1NGFdtom/DzMNU+MeKNhJ7jitralj41E6Vf8PlwUHBH\n"
     "QRFXGU7Aj64GxJUTFy8bJZ918rGOmaFvE7FBcf6IKshPECBV1/MUReXgRPTqh5Uykw7+U0b6LJ3/\n"
     "iyK5S9kJRaTepLiaWN0bfVKfjllDiIGknibVb63dDcY3fe0Dkhvld1927jyNxF1WW6LZZm6zNTfl\n"
     "MrY=\n"
     "-----END CERTIFICATE-----\n"},
    // ISRG Root X1, 96BCEC06264976F37460779ACF28C5A7CFE8A3C0AAE11A8FFCEE05C0BDDF08C6
    {"ISRG Root X1",
     "-----BEGIN CERTIFICATE-----\n"
     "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\n"
     "m+kXQ99b21/+jh5Xos1AnX5iItreGCc=\n"
     "-----END CERTIFICATE-----\n"},
    // USERTrust RSA Certification Authority, E793C9B02FD8AA13E21C31228ACCB08119643B749C898964B1746D46C3D4CBD2
    {"USERTrust RSA Certification Authority",
     "-----BEGIN CERTIFICATE-----\n"
     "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\n"
     "Q+6IHdfGjjxDah2nGN59PRbxYvnKkKj9\n"
     "-----END CERTIFICATE-----\n"}
};
bool extra_roots_host(const std::string& url) {
  const std::size_t scheme = url.find("://");
  const std::size_t start = scheme == std::string::npos ? 0 : scheme + 3;
  std::string host = url.substr(start, url.find_first_of(":/?#", start) - start);
  for (char& c : host) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  const auto under = [&](const char* domain) {
    const std::size_t n = std::strlen(domain);
    return host == domain || (host.size() > n + 1 && host.compare(host.size() - n, n, domain) == 0 && host[host.size() - n - 1] == '.');
  };
  return under("1fichier.com") || under("real-debrid.com");
}

std::mutex mutex;
bool started = false;
int net_pool = -1, ssl_context = -1, http_context = -1;
// The context with the extra roots, or -1 (then those hosts go through http_context, and fail as before).
int extra_context = -1;
// app.json's userAgent, saying which console asks.
std::string agent;

bool resolver_error(std::uint32_t c) { return (c & 0xFFFFF000u) == 0x80436000u; }

// Connection-level failures: the network, a timeout, the server closing or a handshake cut short.
bool transient(int code) {
  const auto c = static_cast<std::uint32_t>(code);
  if (resolver_error(c)) return c != 0x80436007u && c != 0x8043600Au; // "no such host" stays
  if ((c & 0xFFFF0000u) == 0x80410000u) return true; // libSceNet's errno
  switch (c) {
    case 0x80431022u: // out of memory
    case 0x80431063u: // network
    case 0x80431064u: // bad response
    case 0x80431065u: // before send
    case 0x80431066u: // after send
    case 0x80431068u: // timeout
    case 0x80431082u: // EAGAIN
    case 0x80431085u: // broken connection
    case 0x80435061u: // TLS handshake
    case 0x80435062u: // TLS I/O
      return true;
    default:
      return false;
  }
}

std::string origin_of(const std::string& url) {
  const std::size_t scheme = url.find("://");
  if (scheme == std::string::npos) return url;
  const std::size_t end = url.find_first_of("/?#", scheme + 3);
  return url.substr(0, end);
}

// An address as a URI may carry it: Sony's parser takes an address as written, and servers write characters a URI
// escapes into theirs (archive.org's file names carry [ and ], in its links and in its redirects). Those are escaped
// after the host; what is escaped already stays as it is.
std::string escaped(const std::string& url) {
  static constexpr char kHex[] = "0123456789ABCDEF";
  const std::size_t scheme = url.find("://");
  const std::size_t path = scheme == std::string::npos ? 0 : std::min(url.size(), url.find_first_of("/?#", scheme + 3));
  std::string out = url.substr(0, path);
  for (std::size_t i = path; i < url.size(); ++i) {
    const auto c = static_cast<unsigned char>(url[i]);
    if (c > 0x20 && c < 0x7F && !std::strchr("\"<>[\\]^`{|}", c)) {
      out.push_back(static_cast<char>(c));
    } else {
      out.push_back('%');
      out.push_back(kHex[c >> 4]);
      out.push_back(kHex[c & 15]);
    }
  }
  return out;
}

std::string lower(std::string text) {
  for (char& c : text) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  return text;
}

std::string trim(std::string_view text) {
  while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) text.remove_prefix(1);
  while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r' || text.back() == '\n'))
    text.remove_suffix(1);
  return std::string(text);
}

// The method numbers sceHttpCreateRequestWithURL takes; others go by name.
// Where a redirect points from `base`: an address of its own, one on the same scheme ("//host/..."), on the same
// server ("/..."), or beside the current one.
std::string resolved(const std::string& base, const std::string& location) {
  const std::string start = lower(location.substr(0, 8));
  if (start.starts_with("http://") || start.starts_with("https://")) return location;
  if (location.starts_with("//")) return base.substr(0, base.find("://") + 1) + location;
  const std::string origin = origin_of(base);
  if (location.starts_with("/")) return origin + location;
  const std::string path = base.substr(origin.size(), base.find_first_of("?#", origin.size()) - origin.size());
  return origin + (path.empty() ? "/" : path.substr(0, path.rfind('/') + 1)) + location;
}

int method_number(const std::string& method) {
  static constexpr const char* kMethods[] = {"GET", "POST", "HEAD", "OPTIONS", "PUT", "DELETE"};
  for (int i = 0; i < static_cast<int>(std::size(kMethods)); ++i)
    if (method == kMethods[i]) return i;
  return -1;
}

int init_libraries(std::size_t ssl_pool, std::size_t http_pool, std::string& error) {
  ssl_context = sceSslInit(ssl_pool);
  if (ssl_context < 0) {
    error = "sceSslInit failed: " + describe(ssl_context);
    return ssl_context;
  }
  http_context = sceHttpInit(net_pool, ssl_context, http_pool);
  if (http_context < 0) {
    error = "sceHttpInit failed: " + describe(http_context);
    sceSslTerm(ssl_context);
    ssl_context = -1;
    return http_context;
  }
  return 0;
}
} // namespace

const std::string& Exchange::header(const char* name) const {
  static const std::string none;
  for (const auto& [key, value] : response_headers) if (key == name) return value;
  return none;
}

std::string describe(int code) {
  const auto c = static_cast<std::uint32_t>(code);
  const char* words = nullptr;
  switch (c) {
    case 0x80431022u: words = "HTTP library out of memory"; break;
    case 0x80431060u: case 0x80433060u: words = "invalid URL"; break;
    case 0x80431061u: words = "unsupported URL scheme"; break;
    case 0x80431063u: words = "network error, could not connect"; break;
    case 0x80431064u: words = "bad response from the server"; break;
    case 0x80431065u: words = "could not connect"; break;
    case 0x80431066u: words = "connection lost after sending"; break;
    case 0x80431068u: words = "connection timed out"; break;
    case 0x80431073u: words = "response headers too large"; break;
    case 0x80431075u: words = "SSL error"; break;
    case kAborted: words = "aborted"; break;
    case 0x80431082u: words = "network busy, could not connect"; break;
    case 0x80431085u: words = "connection broken while receiving data"; break;
    case 0x80435060u: words = "SSL certificate not trusted"; break;
    case 0x80435061u: words = "SSL handshake failed"; break;
    case 0x80435062u: words = "SSL connection error while receiving data"; break;
    case 0x80435063u: words = "SSL internal error"; break;
    default: break;
  }
  if (!words && resolver_error(c))
    words = c == 0x80436007u || c == 0x8043600Au ? "could not resolve host (no such name)" : "could not resolve host";
  if (!words && (c & 0xFFFF0000u) == 0x80410000u) words = "network error, could not connect";
  if (!words && (c & 0xFFFFF000u) == 0x80435000u) words = "SSL error";
  // libSceSsl's own codes (0x8095xxxx): the secure connection itself failed (Beta 1 testers saw 0x8095f00c and
  // 0x8095177f, both from archive.org's servers).
  if (!words && (c & 0xFFFF0000u) == 0x80950000u) words = "SSL error";
  char hex[16];
  std::snprintf(hex, sizeof hex, "0x%08x", c);
  return std::string(words ? words : "HTTP library error") + " (" + hex + ")";
}

// A PEM's base64 body, decoded.
static std::vector<unsigned char> der_of(const char* pem) {
  std::string body(pem);
  body = body.substr(body.find('\n') + 1);
  body = body.substr(0, body.find("-----END"));
  std::vector<unsigned char> der;
  unsigned bits = 0;
  int have = 0;
  for (const char c : body) {
    const char* table = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    const char* at = c ? std::strchr(table, c) : nullptr;
    if (!at) continue;
    bits = bits << 6 | static_cast<unsigned>(at - table);
    if ((have += 6) >= 8) der.push_back(static_cast<unsigned char>(bits >> (have -= 8)));
  }
  return der;
}

// The context for extra_roots_host's hosts, with kExtraRoots loaded: the first as PEM (with and without its closing NUL,
// as Sony's samples differ), else as DER, and the others in the form it took. Each attempt is logged; if the first
// takes in no form, those hosts stay on http_context.
static void load_extra_roots() {
  extra_context = sceHttpInit(net_pool, ssl_context, 1 << 20);
  if (extra_context < 0) {
    ps4_log::write("[PS4-REACT] http: no context for the extra roots: %s", describe(extra_context).c_str());
    extra_context = -1;
    return;
  }
  const char* names[] = {"PEM", "PEM with its NUL", "DER"};
  int form = -1;
  for (const Root& root : kExtraRoots) {
    const std::vector<unsigned char> der = der_of(root.pem);
    const std::size_t pem = std::strlen(root.pem);
    const SslData forms[] = {{root.pem, pem}, {root.pem, pem + 1}, {reinterpret_cast<const char*>(der.data()), der.size()}};
    for (int i = form < 0 ? 0 : form; i < static_cast<int>(std::size(forms)); ++i) {
      const SslData* list[] = {&forms[i]};
      const int rc = sceHttpsLoadCert(extra_context, 1, reinterpret_cast<const void* const*>(list), nullptr, nullptr);
      ps4_log::write("[PS4-REACT] http: extra root %s as %s (%zu bytes): 0x%08x", root.name, names[i], forms[i].size,
                     static_cast<unsigned>(rc));
      if (rc >= 0) {
        form = i;
        break;
      }
      if (form >= 0) break;
    }
    if (form < 0) break;
  }
  if (form >= 0) return;
  sceHttpTerm(extra_context);
  extra_context = -1;
}

bool start(std::string& error) {
  std::lock_guard lock(mutex);
  if (started) return true;
  // Each is already loaded in some titles: a failure here is logged, and the init below says whether it matters.
  for (const auto& [name, id] : {std::pair{"libSceNet", kNetModule}, {"libSceSsl", kSslModule}, {"libSceHttp", kHttpModule}}) {
    const int rc = sceSysmoduleLoadModuleInternal(id);
    ps4_log::write("[PS4-REACT] http: load %s 0x%08x", name, static_cast<unsigned>(rc));
  }
  const int net = sceNetInit();
  // The resolver's memory, for every connection looking up its host at once; less if the system refuses it.
  for (const int size : {1024 * 1024, 64 * 1024})
    if ((net_pool = sceNetPoolCreate("ps4-react-http", size, 0)) >= 0) break;
  ps4_log::write("[PS4-REACT] http: sceNetInit 0x%08x, pool %d", static_cast<unsigned>(net), net_pool);
  if (net_pool < 0) {
    error = "sceNetPoolCreate failed: " + describe(net_pool);
    return false;
  }
  // Room for the thirty or so connections the app keeps open (pictures, requests, downloads), and since PS4 Beta 4 an
  // Archive.org download's 24 (network_sce.cpp); smaller pools if the system refuses, down to about Sony's sample's.
  static constexpr std::pair<std::size_t, std::size_t> kPools[] = {{12 << 20, 12 << 20}, {6 << 20, 6 << 20}, {2 << 20, 4 << 20}, {304 << 10, 512 << 10}};
  int rc = -1;
  for (const auto& [ssl_pool, http_pool] : kPools) {
    if ((rc = init_libraries(ssl_pool, http_pool, error)) >= 0) {
      ps4_log::write("[PS4-REACT] http: pools ssl %zu KiB, http %zu KiB", ssl_pool >> 10, http_pool >> 10);
      break;
    }
    ps4_log::write("[PS4-REACT] http: %s", error.c_str());
  }
  if (rc < 0) {
    sceNetPoolDestroy(net_pool);
    net_pool = -1;
    return false;
  }
  error.clear();
  load_extra_roots();
  agent = PS5_REACT_USER_AGENT;
  if (const std::size_t ps5 = agent.find("(PS5)"); ps5 != std::string::npos) agent.replace(ps5, 5, "(PS4)");
  else agent += " (PS4)";
  ps4_log::write("[PS4-REACT] http: ssl %d, http %d, agent %s", ssl_context, http_context, agent.c_str());
  started = true;
  return true;
}

void stop() {
  std::lock_guard lock(mutex);
  if (!started) return;
  if (extra_context >= 0) sceHttpTerm(extra_context);
  extra_context = -1;
  sceHttpTerm(http_context);
  sceSslTerm(ssl_context);
  sceNetPoolDestroy(net_pool);
  http_context = ssl_context = net_pool = -1;
  started = false;
}

bool running() {
  std::lock_guard lock(mutex);
  return started;
}

void abort(int request) {
  if (request > 0) sceHttpAbortRequest(request);
}

Client::~Client() {
  for (const Connection& c : connections_) sceHttpDeleteConnection(c.id);
  if (template_ > 0) sceHttpDeleteTemplate(template_);
  if (extra_template_ > 0) sceHttpDeleteTemplate(extra_template_);
}

// A keep-alive connection to the URL's origin: one this client opened before, or a new one (the least recently used
// goes when there are too many). Negative is Sony's error code.
// A template on `context`, set up as every request wants it; negative is Sony's error code.
static int make_template(int context) {
  const int made = sceHttpCreateTemplate(context, agent.c_str(), kHttpVersion11, 1);
  if (made < 0) return made;
  sceHttpSetConnectTimeOut(made, 15 * 1000 * 1000);
  sceHttpSetSendTimeOut(made, 30 * 1000 * 1000);
  sceHttpSetResolveTimeOut(made, 10 * 1000 * 1000);
  sceHttpSetResolveRetry(made, 2);
  // The bytes as the server sent them: downloads write the file itself, and ranges count raw bytes.
  sceHttpSetAcceptEncodingGZIPEnabled(made, 0);
  sceHttpSetInflateGZIPEnabled(made, 0);
  sceHttpSetResponseHeaderMaxSize(made, 64 * 1024);
  // On in Sony's defaults; said again, since without it no request to Cloudflare or GitHub gets past the handshake.
  if (const int rc = sceHttpsEnableOption(made, kHttpsSni); rc < 0)
    ps4_log::write("[PS4-REACT] http: SNI option 0x%08x", static_cast<unsigned>(rc));
  return made;
}

int Client::connection(const std::string& url, bool& reused) {
  reused = false;
  // PS4 Beta 4: a host that needs a root the console lacks goes through the context that has it (load_extra_roots).
  const bool extra = extra_context >= 0 && extra_roots_host(url);
  int& chosen = extra ? extra_template_ : template_;
  if (chosen <= 0) {
    chosen = make_template(extra ? extra_context : http_context);
    if (chosen < 0) {
      const int code = chosen;
      chosen = 0;
      return code;
    }
  }
  const int template_id = chosen;
  const std::string origin = origin_of(url);
  for (Connection& c : connections_)
    if (c.origin == origin) {
      c.used = ++clock_;
      reused = true;
      return c.id;
    }
  if (connections_.size() >= kConnectionsPerClient) {
    auto oldest = std::min_element(connections_.begin(), connections_.end(),
                                   [](const Connection& a, const Connection& b) { return a.used < b.used; });
    drop(oldest->id);
  }
  const int id = sceHttpCreateConnectionWithURL(template_id, url.c_str(), 1);
  if (id < 0) return id;
  connections_.push_back({origin, id, ++clock_});
  return id;
}

void Client::drop(int id) {
  for (auto it = connections_.begin(); it != connections_.end(); ++it)
    if (it->id == id) {
      sceHttpDeleteConnection(id);
      connections_.erase(it);
      return;
    }
}

bool Client::perform(Exchange& x, const Sink& sink, const std::atomic<bool>* abort, const Head& head) {
  x.status = 0;
  x.response_headers.clear();
  x.content_length = 0;
  x.length_known = x.transient = x.stopped = false;
  x.error.clear();
  if (buffer_.empty()) buffer_.resize(kReadSize);
  x.url = escaped(x.url);
  const auto fail = [&](int code) {
    x.error = describe(code);
    x.transient = transient(code) && static_cast<std::uint32_t>(code) != kAborted;
    return false;
  };
  // Where the time goes, for the first requests and any slow one: until the answer (on a new connection, the name
  // lookup, the connection and the TLS handshake as well) and the whole. The host only: paths can carry a token.
  static std::atomic<int> timed{0};
  const auto began = std::chrono::steady_clock::now();
  const auto since = [&] {
    return static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began).count());
  };
  long long answered_ms = -1;
  std::uint64_t received = 0;
  // A keep-alive connection the server has since closed fails at once: the request goes again on a new one.
  int redirects = 0;
  for (int attempt = 0;; ++attempt) {
    bool reused = false;
    const int connection_id = connection(x.url, reused);
    if (connection_id < 0) return fail(connection_id);
    const int method = method_number(x.method);
    const std::uint64_t length = x.body ? x.body->size() : 0;
    const int request = method >= 0 ? sceHttpCreateRequestWithURL(connection_id, method, x.url.c_str(), length)
                                    : sceHttpCreateRequestWithURL2(connection_id, x.method.c_str(), x.url.c_str(), length);
    if (request < 0) {
      drop(connection_id);
      return fail(request);
    }
    current = request;
    const auto finish = [&](bool keep) {
      current = 0;
      sceHttpDeleteRequest(request);
      if (!keep) drop(connection_id);
    };
    // Redirects are followed below, where the new address is escaped as the first was.
    sceHttpSetAutoRedirect(request, 0);
    sceHttpSetRecvTimeOut(request, std::max(1u, x.timeout_seconds) * 1000u * 1000u);
    for (const std::string& line : x.headers) {
      const std::size_t colon = line.find(':');
      if (colon == std::string::npos) continue;
      const std::string name = trim(std::string_view(line).substr(0, colon)), value = trim(std::string_view(line).substr(colon + 1));
      sceHttpAddRequestHeader(request, name.c_str(), value.c_str(), kHeaderOverwrite);
    }
    if (abort && abort->load()) {
      finish(true);
      x.stopped = true;
      return true;
    }
    int rc = sceHttpSendRequest(request, x.body ? x.body->data() : nullptr, x.body ? x.body->size() : 0);
    if (rc < 0) {
      finish(false);
      if (reused && attempt == 0 && static_cast<std::uint32_t>(rc) != kAborted && !(abort && abort->load())) continue;
      return fail(rc);
    }
    answered_ms = since();
    if ((rc = sceHttpGetStatusCode(request, &x.status)) < 0) {
      finish(false);
      return fail(rc);
    }
    char* raw = nullptr;
    std::size_t raw_size = 0;
    if (sceHttpGetAllResponseHeaders(request, &raw, &raw_size) >= 0 && raw) {
      // Name: value lines; the status line, if the block starts with one, is not a header.
      std::string_view text(raw, raw_size);
      while (!text.empty() && x.response_headers.size() < 64) {
        const std::size_t end = text.find('\n');
        const std::string_view line = text.substr(0, end);
        text = end == std::string_view::npos ? std::string_view() : text.substr(end + 1);
        const std::size_t colon = line.find(':');
        if (colon == std::string_view::npos || line.starts_with("HTTP/")) continue;
        x.response_headers.emplace_back(lower(trim(line.substr(0, colon))), trim(line.substr(colon + 1)));
      }
    }
    int kind = -1;
    std::uint64_t announced = 0;
    if (sceHttpGetResponseContentLength(request, &kind, &announced) >= 0 && kind == kContentLengthExists) {
      x.content_length = announced;
      x.length_known = true;
    }
    const bool moved = x.status == 301 || x.status == 302 || x.status == 303 || x.status == 307 || x.status == 308;
    if (const std::string location = x.header("location"); moved && x.follow_redirects && !location.empty()) {
      if (++redirects > kRedirects) {
        finish(false);
        x.error = "too many redirects";
        return false;
      }
      std::uint64_t drained = 0;
      int count = 0;
      while (drained < kRedirectBody && (count = sceHttpReadData(request, buffer_.data(), buffer_.size())) > 0) drained += count;
      finish(count == 0);
      x.url = escaped(resolved(x.url, location));
      // A 303, and a 301 or 302 answering a POST, are fetched with GET, as browsers and curl do.
      if (x.status == 303 || (x.status < 307 && x.method == "POST")) {
        x.method = "GET";
        x.body = nullptr;
      }
      x.response_headers.clear();
      x.content_length = 0;
      x.length_known = false;
      attempt = -1;
      continue;
    }
    if (head && !head()) {
      finish(false);
      x.stopped = true;
      return true;
    }
    if (x.method == "HEAD") {
      finish(true);
      return true;
    }
    for (;;) {
      if (abort && abort->load()) {
        finish(false);
        x.stopped = true;
        return true;
      }
      const int count = sceHttpReadData(request, buffer_.data(), buffer_.size());
      if (count < 0) {
        finish(false);
        return fail(count);
      }
      if (count == 0) break;
      received += static_cast<std::uint64_t>(count);
      if (!sink(buffer_.data(), static_cast<std::size_t>(count))) {
        finish(false);
        x.stopped = true;
        return true;
      }
    }
    finish(true);
    if (const long long whole = since(); timed.fetch_add(1) < 24 || whole > 3000) {
      const std::size_t start = x.url.find("://") == std::string::npos ? 0 : x.url.find("://") + 3;
      std::string host = x.url.substr(start, x.url.find_first_of("/?#", start) - start);
      if (const std::size_t at = host.rfind('@'); at != std::string::npos) host.erase(0, at + 1);
      ps4_log::write("[PS4-REACT] http: %s on a %s connection, answered in %lld ms, whole %lld ms, %llu KiB, HTTP %d",
                     host.c_str(), reused ? "kept" : "new", answered_ms, whole, static_cast<unsigned long long>(received >> 10), x.status);
    }
    return true;
  }
}
} // namespace sce_http
