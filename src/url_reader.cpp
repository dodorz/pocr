// pocr - HTTP/HTTPS image download via WinHTTP (Win32 API, no external deps)
#include "url_reader.h"

#include <windows.h>
#include <winhttp.h>

#include <cstdint>
#include <string>
#include <vector>

#ifndef POCR_VERSION
#define POCR_VERSION "dev"
#endif

namespace {

// Refuse absurd downloads instead of exhausting memory on a hostile URL.
constexpr size_t kMaxImageBytes = 256ull * 1024ull * 1024ull;

class WinHttpHandle {
 public:
  WinHttpHandle() = default;
  explicit WinHttpHandle(HINTERNET handle) : handle_(handle) {}
  ~WinHttpHandle() {
    if (handle_ != nullptr) WinHttpCloseHandle(handle_);
  }
  WinHttpHandle(const WinHttpHandle &) = delete;
  WinHttpHandle &operator=(const WinHttpHandle &) = delete;

  HINTERNET get() const { return handle_; }
  explicit operator bool() const { return handle_ != nullptr; }

 private:
  HINTERNET handle_ = nullptr;
};

std::wstring Utf8ToWide(const std::string &text) {
  if (text.empty()) return std::wstring();
  const int length = MultiByteToWideChar(
      CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0);
  if (length <= 0) return std::wstring();
  std::wstring wide(static_cast<size_t>(length), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()),
                      wide.data(), length);
  return wide;
}

std::string WideToUtf8(const std::wstring &wide) {
  if (wide.empty()) return std::string();
  const int length = WideCharToMultiByte(CP_UTF8, 0, wide.c_str(),
                                         static_cast<int>(wide.size()), nullptr,
                                         0, nullptr, nullptr);
  if (length <= 0) return std::string();
  std::string text(static_cast<size_t>(length), '\0');
  WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), static_cast<int>(wide.size()),
                      text.data(), length, nullptr, nullptr);
  return text;
}

// Must be called immediately after the failing WinHTTP call: GetLastError()
// is captured before anything else runs.
std::string LastErrorText(const char *action) {
  const DWORD code = GetLastError();
  std::string text = action;
  text += " (Windows error ";
  text += std::to_string(code);
  wchar_t buffer[512] = {};
  const DWORD length = FormatMessageW(
      FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, code,
      MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT), buffer,
      static_cast<DWORD>(sizeof(buffer) / sizeof(buffer[0])), nullptr);
  if (length > 0) {
    std::wstring message(buffer, length);
    while (!message.empty() && (message.back() == L'\r' ||
                                message.back() == L'\n' ||
                                message.back() == L' ')) {
      message.pop_back();
    }
    if (!message.empty()) text += ": " + WideToUtf8(message);
  }
  text += ")";
  return text;
}

}  // namespace

bool UrlDownloadImage(const std::string &url, cv::Mat &out_img,
                      std::string *error) {
  out_img = cv::Mat();
  auto fail = [error](const std::string &message) {
    if (error != nullptr) *error = message;
    return false;
  };

  const std::wstring wide_url = Utf8ToWide(url);
  if (wide_url.empty()) return fail("invalid URL");

  // Split the URL into the components WinHttpConnect/OpenRequest need. The
  // lpsz* members point into wide_url, so it must stay alive until here.
  URL_COMPONENTS components{};
  components.dwStructSize = sizeof(components);
  components.dwSchemeLength = static_cast<DWORD>(-1);
  components.dwHostNameLength = static_cast<DWORD>(-1);
  components.dwUrlPathLength = static_cast<DWORD>(-1);
  components.dwExtraInfoLength = static_cast<DWORD>(-1);
  if (!WinHttpCrackUrl(wide_url.c_str(), static_cast<DWORD>(wide_url.size()), 0,
                       &components)) {
    return fail(LastErrorText("cannot parse URL"));
  }
  if (components.nScheme != INTERNET_SCHEME_HTTP &&
      components.nScheme != INTERNET_SCHEME_HTTPS) {
    return fail("unsupported URL scheme (only http:// and https:// work)");
  }
  const bool secure = components.nScheme == INTERNET_SCHEME_HTTPS;
  if (components.lpszHostName == nullptr || components.dwHostNameLength == 0) {
    return fail("URL has no host name");
  }
  const std::wstring host(components.lpszHostName,
                          components.dwHostNameLength);

  std::wstring object_name;
  if (components.lpszUrlPath != nullptr && components.dwUrlPathLength > 0) {
    object_name.assign(components.lpszUrlPath, components.dwUrlPathLength);
  }
  // Query strings belong in the request target; URL fragments must not be
  // sent to the server.
  if (components.lpszExtraInfo != nullptr &&
      components.dwExtraInfoLength > 0) {
    const std::wstring extra(components.lpszExtraInfo,
                             components.dwExtraInfoLength);
    if (!extra.empty() && extra.front() == L'?') object_name += extra;
  }
  if (object_name.empty()) object_name = L"/";

  const std::wstring user_agent = L"pocr/" + Utf8ToWide(POCR_VERSION);
  WinHttpHandle session(WinHttpOpen(user_agent.c_str(),
                                    WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                    WINHTTP_NO_PROXY_NAME,
                                    WINHTTP_NO_PROXY_BYPASS, 0));
  if (!session) return fail(LastErrorText("cannot initialize WinHTTP"));
  WinHttpSetTimeouts(session.get(), 15000, 15000, 30000, 60000);

  WinHttpHandle connection(
      WinHttpConnect(session.get(), host.c_str(), components.nPort, 0));
  if (!connection) return fail(LastErrorText("cannot connect to the server"));

  WinHttpHandle request(WinHttpOpenRequest(
      connection.get(), L"GET", object_name.c_str(), nullptr,
      WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
      secure ? WINHTTP_FLAG_SECURE : 0));
  if (!request) return fail(LastErrorText("cannot create the HTTP request"));

  // Image URLs commonly bounce through a CDN or http -> https redirect.
  // The default policy follows them but refuses HTTPS -> HTTP downgrades.
  DWORD redirect_policy = WINHTTP_OPTION_REDIRECT_POLICY_DEFAULT;
  if (!WinHttpSetOption(request.get(), WINHTTP_OPTION_REDIRECT_POLICY,
                        &redirect_policy, sizeof(redirect_policy))) {
    return fail(LastErrorText("cannot enable HTTP redirects"));
  }

  if (!WinHttpSendRequest(request.get(), WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                          WINHTTP_NO_REQUEST_DATA, 0, 0, 0)) {
    return fail(LastErrorText("HTTP request failed"));
  }
  if (!WinHttpReceiveResponse(request.get(), nullptr)) {
    return fail(LastErrorText("no HTTP response"));
  }

  DWORD status = 0;
  DWORD status_size = sizeof(status);
  if (!WinHttpQueryHeaders(request.get(),
                           WINHTTP_QUERY_STATUS_CODE |
                               WINHTTP_QUERY_FLAG_NUMBER,
                           WINHTTP_HEADER_NAME_BY_INDEX, &status,
                           &status_size, WINHTTP_NO_HEADER_INDEX)) {
    return fail(LastErrorText("cannot read the HTTP status code"));
  }
  if (status < 200 || status >= 300) {
    return fail("HTTP status " + std::to_string(status));
  }

  std::vector<uint8_t> body;
  for (;;) {
    DWORD available = 0;
    if (!WinHttpQueryDataAvailable(request.get(), &available)) {
      return fail(LastErrorText("cannot read the response body"));
    }
    if (available == 0) break;
    if (body.size() + available > kMaxImageBytes) {
      return fail("image is too large (limit: 256 MB)");
    }
    const size_t offset = body.size();
    body.resize(offset + available);
    DWORD read = 0;
    if (!WinHttpReadData(request.get(), body.data() + offset, available,
                         &read)) {
      return fail(LastErrorText("cannot read the response body"));
    }
    body.resize(offset + read);
    if (read == 0) break;  // avoid spinning on a stalled connection
  }
  if (body.empty()) return fail("the server returned an empty response");

  out_img = cv::imdecode(body, cv::IMREAD_COLOR);
  if (out_img.empty()) {
    return fail("the downloaded file is not a supported image");
  }
  return true;
}
