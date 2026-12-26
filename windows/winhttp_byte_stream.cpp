// Copyright (c) 2026 CHERRY SOFTWARES LLC.
// Licensed under the MIT License. See LICENSE in the project root.

#include "winhttp_byte_stream.h"

#include <mferror.h>

#include <algorithm>
#include <cwctype>
#include <limits>
#include <vector>

namespace fluent_video_player {

using Microsoft::WRL::ComPtr;

namespace {

constexpr DWORD kResolveTimeoutMs = 15000;
constexpr DWORD kConnectTimeoutMs = 15000;
constexpr DWORD kSendTimeoutMs = 30000;
constexpr DWORD kReceiveTimeoutMs = 30000;
constexpr QWORD kMaxInlineSkipBytes = 65536;
constexpr wchar_t kDefaultUserAgent[] = L"fluent_video_player/0.1 (Windows)";

bool EqualsIgnoreCase(const std::wstring& a, const wchar_t* b) {
  return _wcsicmp(a.c_str(), b) == 0;
}

std::wstring SanitizeHeaderPiece(const std::wstring& raw) {
  std::wstring out;
  out.reserve(raw.size());
  for (wchar_t ch : raw) {
    if (ch == L'\r' || ch == L'\n' || ch == L'\0') {
      continue;
    }
    out.push_back(ch);
  }
  return out;
}

std::wstring TrimWide(const std::wstring& s) {
  size_t start = 0;
  while (start < s.size() && std::iswspace(s[start])) {
    ++start;
  }
  size_t end = s.size();
  while (end > start && std::iswspace(s[end - 1])) {
    --end;
  }
  return s.substr(start, end - start);
}

bool ParseContentRangeTotal(const std::wstring& header, QWORD* total_out) {
  // Expected format: "bytes 0-1234/5678" or "bytes */5678"
  const size_t slash = header.find(L'/');
  if (slash == std::wstring::npos || slash + 1 >= header.size()) {
    return false;
  }
  const std::wstring total_str = TrimWide(header.substr(slash + 1));
  if (total_str.empty() || total_str == L"*") {
    return false;
  }
  wchar_t* end_ptr = nullptr;
  const unsigned long long val = std::wcstoull(total_str.c_str(), &end_ptr, 10);
  if (end_ptr == total_str.c_str() || val == 0) {
    return false;
  }
  *total_out = static_cast<QWORD>(val);
  return true;
}

std::wstring QueryResponseHeaderString(HINTERNET request,
                                       DWORD info_level,
                                       LPCWSTR custom_name = nullptr) {
  DWORD bytes = 0;
  ::WinHttpQueryHeaders(request, info_level, custom_name,
                        WINHTTP_NO_OUTPUT_BUFFER, &bytes,
                        WINHTTP_NO_HEADER_INDEX);
  if (::GetLastError() != ERROR_INSUFFICIENT_BUFFER || bytes < sizeof(wchar_t)) {
    return L"";
  }
  std::wstring value(bytes / sizeof(wchar_t), L'\0');
  if (!::WinHttpQueryHeaders(request, info_level, custom_name, value.data(),
                             &bytes, WINHTTP_NO_HEADER_INDEX)) {
    return L"";
  }
  while (!value.empty() && value.back() == L'\0') {
    value.pop_back();
  }
  return value;
}

}  // namespace

class WinHttpByteStream::ReadOp final : public IUnknown {
 public:
  ReadOp(BYTE* buffer, ULONG requested)
      : buffer_(buffer), requested_(requested) {}

  STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
    if (ppv == nullptr) return E_POINTER;
    if (riid == __uuidof(IUnknown)) {
      *ppv = static_cast<IUnknown*>(this);
      AddRef();
      return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
  }

  STDMETHODIMP_(ULONG) AddRef() override {
    return static_cast<ULONG>(ref_count_.fetch_add(1) + 1);
  }

  STDMETHODIMP_(ULONG) Release() override {
    const LONG remaining = ref_count_.fetch_sub(1) - 1;
    if (remaining == 0) {
      delete this;
    }
    return static_cast<ULONG>(remaining);
  }

  BYTE* buffer() const { return buffer_; }
  ULONG requested() const { return requested_; }
  ULONG bytes_read() const { return bytes_read_; }
  void set_bytes_read(ULONG n) { bytes_read_ = n; }

 private:
  ~ReadOp() = default;

  std::atomic<LONG> ref_count_{1};
  BYTE* buffer_ = nullptr;
  ULONG requested_ = 0;
  ULONG bytes_read_ = 0;
};

class WinHttpByteStream::ReadWorkCallback final : public IMFAsyncCallback {
 public:
  explicit ReadWorkCallback(WinHttpByteStream* owner) : owner_(owner) {
    if (owner_ != nullptr) {
      owner_->AddRef();
    }
  }

  STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
    if (ppv == nullptr) return E_POINTER;
    if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFAsyncCallback)) {
      *ppv = static_cast<IMFAsyncCallback*>(this);
      AddRef();
      return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
  }

  STDMETHODIMP_(ULONG) AddRef() override {
    return static_cast<ULONG>(ref_count_.fetch_add(1) + 1);
  }

  STDMETHODIMP_(ULONG) Release() override {
    const LONG remaining = ref_count_.fetch_sub(1) - 1;
    if (remaining == 0) {
      delete this;
    }
    return static_cast<ULONG>(remaining);
  }

  STDMETHODIMP GetParameters(DWORD* pdwFlags, DWORD* pdwQueue) override {
    if (pdwFlags == nullptr || pdwQueue == nullptr) return E_POINTER;
    *pdwFlags = 0;
    *pdwQueue = MFASYNC_CALLBACK_QUEUE_MULTITHREADED;
    return S_OK;
  }

  STDMETHODIMP Invoke(IMFAsyncResult* pAsyncResult) override {
    if (pAsyncResult == nullptr) return E_INVALIDARG;
    ComPtr<IUnknown> state_unk;
    HRESULT hr = pAsyncResult->GetState(&state_unk);
    if (FAILED(hr) || !state_unk) {
      return hr;
    }
    ComPtr<IMFAsyncResult> caller_result;
    hr = state_unk.As(&caller_result);
    if (FAILED(hr) || !caller_result) {
      return hr;
    }

    ComPtr<IUnknown> op_unk;
    hr = caller_result->GetObject(&op_unk);
    if (FAILED(hr) || !op_unk) {
      caller_result->SetStatus(E_FAIL);
      ::MFInvokeCallback(caller_result.Get());
      return S_OK;
    }

    auto* op = static_cast<ReadOp*>(op_unk.Get());
    ULONG bytes_read = 0;
    const HRESULT read_hr =
        owner_->Read(op->buffer(), op->requested(), &bytes_read);
    op->set_bytes_read(bytes_read);
    caller_result->SetStatus(read_hr);
    ::MFInvokeCallback(caller_result.Get());
    return S_OK;
  }

 private:
  ~ReadWorkCallback() {
    if (owner_ != nullptr) {
      owner_->Release();
      owner_ = nullptr;
    }
  }

  std::atomic<LONG> ref_count_{1};
  WinHttpByteStream* owner_ = nullptr;
};

// static
HRESULT WinHttpByteStream::Create(const std::wstring& url,
                                  const HeaderList& headers,
                                  IMFByteStream** out_stream) {
  if (out_stream == nullptr) return E_POINTER;
  *out_stream = nullptr;

  auto* raw = new WinHttpByteStream();
  const HRESULT hr = raw->Initialize(url, headers);
  if (FAILED(hr)) {
    raw->Release();
    return hr;
  }
  *out_stream = static_cast<IMFByteStream*>(raw);
  return S_OK;
}

WinHttpByteStream::WinHttpByteStream() = default;

WinHttpByteStream::~WinHttpByteStream() { CloseAllHandles(); }

HRESULT WinHttpByteStream::Initialize(const std::wstring& url,
                                      const HeaderList& headers) {
  HRESULT hr = ::MFCreateAttributes(&attributes_, 4);
  if (FAILED(hr) || !attributes_) {
    return hr;
  }

  URL_COMPONENTS uc = {};
  uc.dwStructSize = sizeof(URL_COMPONENTS);
  uc.dwSchemeLength = static_cast<DWORD>(-1);
  uc.dwHostNameLength = static_cast<DWORD>(-1);
  uc.dwUrlPathLength = static_cast<DWORD>(-1);
  uc.dwExtraInfoLength = static_cast<DWORD>(-1);

  if (!::WinHttpCrackUrl(url.c_str(), static_cast<DWORD>(url.size()), 0, &uc)) {
    return E_INVALIDARG;
  }
  if (uc.nScheme != INTERNET_SCHEME_HTTP &&
      uc.nScheme != INTERNET_SCHEME_HTTPS) {
    return E_INVALIDARG;
  }
  if (uc.lpszHostName == nullptr || uc.dwHostNameLength == 0) {
    return E_INVALIDARG;
  }

  url_ = url;
  is_https_ = (uc.nScheme == INTERNET_SCHEME_HTTPS);
  port_ = uc.nPort;
  host_.assign(uc.lpszHostName, uc.dwHostNameLength);
  if (uc.lpszUrlPath != nullptr && uc.dwUrlPathLength > 0) {
    path_and_query_.assign(uc.lpszUrlPath, uc.dwUrlPathLength);
  } else {
    path_and_query_ = L"/";
  }
  if (uc.lpszExtraInfo != nullptr && uc.dwExtraInfoLength > 0) {
    path_and_query_.append(uc.lpszExtraInfo, uc.dwExtraInfoLength);
  }

  user_agent_ = kDefaultUserAgent;
  sanitized_headers_block_.clear();
  for (const auto& kv : headers) {
    const std::wstring name = TrimWide(SanitizeHeaderPiece(kv.first));
    const std::wstring value = TrimWide(SanitizeHeaderPiece(kv.second));
    if (name.empty()) continue;
    if (EqualsIgnoreCase(name, L"User-Agent")) {
      if (!value.empty()) {
        user_agent_ = value;
      }
      continue;
    }
    if (EqualsIgnoreCase(name, L"Host") || EqualsIgnoreCase(name, L"Range")) {
      continue;
    }
    sanitized_headers_block_ += name + L": " + value + L"\r\n";
  }

  // Provide the URL as origin name immediately so MF's source resolver can
  // inspect file extensions before opening network I/O.
  attributes_->SetString(MF_BYTESTREAM_ORIGIN_NAME, url_.c_str());

  HINTERNET session = ::WinHttpOpen(
      user_agent_.c_str(), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
      WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
  if (session == nullptr) {
    session = ::WinHttpOpen(user_agent_.c_str(), WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                            WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
  }
  if (session == nullptr) {
    return HRESULT_FROM_WIN32(::GetLastError());
  }

  ::WinHttpSetTimeouts(session, kResolveTimeoutMs, kConnectTimeoutMs,
                       kSendTimeoutMs, kReceiveTimeoutMs);

  // Enable HTTP/2 when supported by Windows.
  DWORD http2_flag = WINHTTP_PROTOCOL_FLAG_HTTP2;
  ::WinHttpSetOption(session, WINHTTP_OPTION_ENABLE_HTTP_PROTOCOL, &http2_flag,
                     sizeof(http2_flag));

  HINTERNET conn = ::WinHttpConnect(session, host_.c_str(), port_, 0);
  if (conn == nullptr) {
    const DWORD err = ::GetLastError();
    ::WinHttpCloseHandle(session);
    return HRESULT_FROM_WIN32(err);
  }

  {
    std::lock_guard<std::mutex> lock(handle_mutex_);
    session_ = session;
    connection_ = conn;
  }
  return S_OK;
}

void WinHttpByteStream::CloseActiveRequest() {
  HINTERNET req = nullptr;
  {
    std::lock_guard<std::mutex> lock(handle_mutex_);
    req = request_;
    request_ = nullptr;
  }
  if (req != nullptr) {
    ::WinHttpCloseHandle(req);
  }
}

void WinHttpByteStream::CloseAllHandles() {
  HINTERNET req = nullptr;
  HINTERNET conn = nullptr;
  HINTERNET sess = nullptr;
  {
    std::lock_guard<std::mutex> lock(handle_mutex_);
    req = request_;
    conn = connection_;
    sess = session_;
    request_ = nullptr;
    connection_ = nullptr;
    session_ = nullptr;
  }
  if (req != nullptr) ::WinHttpCloseHandle(req);
  if (conn != nullptr) ::WinHttpCloseHandle(conn);
  if (sess != nullptr) ::WinHttpCloseHandle(sess);
}

HRESULT WinHttpByteStream::OpenRangeRequestLocked(QWORD offset,
                                                  bool send_range_header) {
  if (closed_.load()) {
    return MF_E_SHUTDOWN;
  }
  CloseActiveRequest();

  HINTERNET conn = nullptr;
  {
    std::lock_guard<std::mutex> lock(handle_mutex_);
    conn = connection_;
  }
  if (conn == nullptr || closed_.load()) {
    return MF_E_SHUTDOWN;
  }

  const DWORD flags = is_https_ ? WINHTTP_FLAG_SECURE : 0;
  HINTERNET req = ::WinHttpOpenRequest(
      conn, L"GET", path_and_query_.c_str(), nullptr, WINHTTP_NO_REFERER,
      WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
  if (req == nullptr) {
    return HRESULT_FROM_WIN32(::GetLastError());
  }

  {
    std::lock_guard<std::mutex> lock(handle_mutex_);
    if (closed_.load()) {
      ::WinHttpCloseHandle(req);
      return MF_E_SHUTDOWN;
    }
    request_ = req;
  }

  if (!sanitized_headers_block_.empty()) {
    ::WinHttpAddRequestHeaders(
        req, sanitized_headers_block_.c_str(),
        static_cast<DWORD>(sanitized_headers_block_.size()),
        WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
  }

  if (send_range_header) {
    const std::wstring range_hdr =
        L"Range: bytes=" + std::to_wstring(offset) + L"-\r\n";
    ::WinHttpAddRequestHeaders(
        req, range_hdr.c_str(), static_cast<DWORD>(range_hdr.size()),
        WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
  }

  if (!::WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                            WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
      !::WinHttpReceiveResponse(req, nullptr)) {
    const DWORD err = ::GetLastError();
    CloseActiveRequest();
    if (closed_.load()) return MF_E_SHUTDOWN;
    return err != 0 ? HRESULT_FROM_WIN32(err) : MF_E_NET_READ;
  }

  DWORD status_code = 0;
  DWORD status_size = sizeof(status_code);
  if (!::WinHttpQueryHeaders(
          req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
          WINHTTP_HEADER_NAME_BY_INDEX, &status_code, &status_size,
          WINHTTP_NO_HEADER_INDEX)) {
    CloseActiveRequest();
    return MF_E_NET_READ;
  }

  // Some servers reject Range requests with 416/501 even at offset 0.
  if (send_range_header && offset == 0 &&
      (status_code == 416 || status_code == 501)) {
    is_seekable_ = false;
    return OpenRangeRequestLocked(0, /*send_range_header=*/false);
  }

  if (status_code != 200 && status_code != 206) {
    CloseActiveRequest();
    if (status_code == 416 && has_known_length_ && offset >= total_length_) {
      is_eof_ = true;
      stream_position_ = total_length_;
      return S_OK;
    }
    return MF_E_NET_READ;
  }

  const std::wstring content_type =
      QueryResponseHeaderString(req, WINHTTP_QUERY_CONTENT_TYPE);
  if (!content_type.empty()) {
    const size_t semi = content_type.find(L';');
    const std::wstring mime =
        TrimWide(semi == std::wstring::npos ? content_type
                                            : content_type.substr(0, semi));
    if (!mime.empty()) {
      attributes_->SetString(MF_BYTESTREAM_CONTENT_TYPE, mime.c_str());
    }
  }

  if (status_code == 206) {
    is_seekable_ = true;
    const std::wstring content_range =
        QueryResponseHeaderString(req, WINHTTP_QUERY_CONTENT_RANGE);
    QWORD total = 0;
    if (ParseContentRangeTotal(content_range, &total)) {
      total_length_ = total;
      has_known_length_ = true;
    }
    stream_position_ = offset;
  } else {
    // 200 OK always starts at offset 0.
    const std::wstring accept_ranges =
        QueryResponseHeaderString(req, WINHTTP_QUERY_ACCEPT_RANGES);
    if (EqualsIgnoreCase(TrimWide(accept_ranges), L"bytes")) {
      is_seekable_ = true;
    } else if (offset > 0 || EqualsIgnoreCase(TrimWide(accept_ranges), L"none")) {
      is_seekable_ = false;
    }

    const std::wstring content_len =
        QueryResponseHeaderString(req, WINHTTP_QUERY_CONTENT_LENGTH);
    if (!content_len.empty()) {
      wchar_t* end_ptr = nullptr;
      const unsigned long long len =
          std::wcstoull(content_len.c_str(), &end_ptr, 10);
      if (end_ptr != content_len.c_str() && len > 0) {
        total_length_ = static_cast<QWORD>(len);
        has_known_length_ = true;
      }
    }

    stream_position_ = 0;
    // If server ignored Range and returned 200 OK while seeking forward,
    // advance by discarding up to the requested offset.
    if (offset > 0) {
      std::vector<BYTE> discard(16384);
      while (stream_position_ < offset && !closed_.load()) {
        const DWORD chunk = static_cast<DWORD>(
            std::min<QWORD>(discard.size(), offset - stream_position_));
        DWORD got = 0;
        if (!::WinHttpReadData(req, discard.data(), chunk, &got) || got == 0) {
          CloseActiveRequest();
          return closed_.load() ? MF_E_SHUTDOWN : MF_E_NET_READ;
        }
        stream_position_ += got;
      }
    }
  }

  opened_once_ = true;
  is_eof_ = false;
  return S_OK;
}

HRESULT WinHttpByteStream::EnsureOpenedAtLocked(QWORD target_offset) {
  if (closed_.load()) {
    return MF_E_SHUTDOWN;
  }
  if (has_known_length_ && target_offset >= total_length_) {
    is_eof_ = true;
    return S_OK;
  }

  HINTERNET active_req = nullptr;
  {
    std::lock_guard<std::mutex> lock(handle_mutex_);
    active_req = request_;
  }

  if (active_req != nullptr && target_offset == stream_position_) {
    return S_OK;
  }

  // For tiny forward skips (common when parsing MP4 box headers), read and
  // discard inline to avoid spinning up a brand-new HTTP request.
  if (active_req != nullptr && target_offset > stream_position_ &&
      (target_offset - stream_position_) <= kMaxInlineSkipBytes) {
    std::vector<BYTE> discard(8192);
    while (stream_position_ < target_offset && !closed_.load()) {
      const DWORD chunk = static_cast<DWORD>(
          std::min<QWORD>(discard.size(), target_offset - stream_position_));
      DWORD got = 0;
      if (!::WinHttpReadData(active_req, discard.data(), chunk, &got) ||
          got == 0) {
        break;
      }
      stream_position_ += got;
    }
    if (stream_position_ == target_offset) {
      return S_OK;
    }
  }

  const bool send_range = (target_offset > 0) || !opened_once_;
  return OpenRangeRequestLocked(target_offset, send_range);
}

// IUnknown

STDMETHODIMP WinHttpByteStream::QueryInterface(REFIID riid, void** ppv) {
  if (ppv == nullptr) return E_POINTER;
  if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFByteStream)) {
    *ppv = static_cast<IMFByteStream*>(this);
    AddRef();
    return S_OK;
  }
  if (riid == __uuidof(IMFAttributes)) {
    *ppv = static_cast<IMFAttributes*>(this);
    AddRef();
    return S_OK;
  }
  *ppv = nullptr;
  return E_NOINTERFACE;
}

STDMETHODIMP_(ULONG) WinHttpByteStream::AddRef() {
  return static_cast<ULONG>(ref_count_.fetch_add(1) + 1);
}

STDMETHODIMP_(ULONG) WinHttpByteStream::Release() {
  const LONG remaining = ref_count_.fetch_sub(1) - 1;
  if (remaining == 0) {
    delete this;
  }
  return static_cast<ULONG>(remaining);
}

// IMFByteStream

STDMETHODIMP WinHttpByteStream::GetCapabilities(DWORD* pdwCapabilities) {
  if (pdwCapabilities == nullptr) return E_POINTER;
  DWORD caps = MFBYTESTREAM_IS_READABLE;
  if (is_seekable_) {
    caps |= MFBYTESTREAM_IS_SEEKABLE | MFBYTESTREAM_HAS_SLOW_SEEK;
  }
  *pdwCapabilities = caps;
  return S_OK;
}

STDMETHODIMP WinHttpByteStream::GetLength(QWORD* pqwLength) {
  if (pqwLength == nullptr) return E_POINTER;
  std::lock_guard<std::mutex> lock(io_mutex_);
  if (closed_.load()) return MF_E_SHUTDOWN;
  if (!opened_once_) {
    const HRESULT hr = EnsureOpenedAtLocked(logical_position_);
    if (FAILED(hr)) return hr;
  }
  if (!has_known_length_) {
    return MF_E_BYTESTREAM_UNKNOWN_LENGTH;
  }
  *pqwLength = total_length_;
  return S_OK;
}

STDMETHODIMP WinHttpByteStream::SetLength(QWORD /*qwLength*/) {
  return E_NOTIMPL;
}

STDMETHODIMP WinHttpByteStream::GetCurrentPosition(QWORD* pqwPosition) {
  if (pqwPosition == nullptr) return E_POINTER;
  std::lock_guard<std::mutex> lock(io_mutex_);
  *pqwPosition = logical_position_;
  return S_OK;
}

STDMETHODIMP WinHttpByteStream::SetCurrentPosition(QWORD qwPosition) {
  std::lock_guard<std::mutex> lock(io_mutex_);
  if (closed_.load()) return MF_E_SHUTDOWN;
  if (has_known_length_ && qwPosition > total_length_) {
    qwPosition = total_length_;
  }
  logical_position_ = qwPosition;
  is_eof_ = (has_known_length_ && logical_position_ >= total_length_);
  return S_OK;
}

STDMETHODIMP WinHttpByteStream::IsEndOfStream(BOOL* pfEndOfStream) {
  if (pfEndOfStream == nullptr) return E_POINTER;
  std::lock_guard<std::mutex> lock(io_mutex_);
  *pfEndOfStream = is_eof_ ? TRUE : FALSE;
  return S_OK;
}

STDMETHODIMP WinHttpByteStream::Read(BYTE* pb, ULONG cb, ULONG* pcbRead) {
  if (pb == nullptr || pcbRead == nullptr) return E_POINTER;
  *pcbRead = 0;
  if (cb == 0) return S_OK;

  std::lock_guard<std::mutex> lock(io_mutex_);
  if (closed_.load()) return MF_E_SHUTDOWN;

  const HRESULT open_hr = EnsureOpenedAtLocked(logical_position_);
  if (FAILED(open_hr)) {
    return open_hr;
  }
  if (is_eof_) {
    return S_OK;
  }

  HINTERNET req = nullptr;
  {
    std::lock_guard<std::mutex> hlock(handle_mutex_);
    req = request_;
  }
  if (req == nullptr || closed_.load()) {
    return MF_E_SHUTDOWN;
  }

  ULONG total_read = 0;
  while (total_read < cb && !closed_.load()) {
    DWORD got = 0;
    const BOOL ok = ::WinHttpReadData(req, pb + total_read,
                                      cb - total_read, &got);
    if (!ok) {
      if (closed_.load()) return MF_E_SHUTDOWN;
      if (total_read > 0) {
        break;
      }
      const DWORD err = ::GetLastError();
      CloseActiveRequest();
      return err != 0 ? HRESULT_FROM_WIN32(err) : MF_E_NET_READ;
    }
    if (got == 0) {
      is_eof_ = true;
      break;
    }
    total_read += got;
    stream_position_ += got;
    logical_position_ += got;
    if (has_known_length_ && logical_position_ >= total_length_) {
      is_eof_ = true;
      break;
    }
  }

  *pcbRead = total_read;
  return S_OK;
}

STDMETHODIMP WinHttpByteStream::BeginRead(BYTE* pb,
                                          ULONG cb,
                                          IMFAsyncCallback* pCallback,
                                          IUnknown* punkState) {
  if (pb == nullptr || pCallback == nullptr) return E_POINTER;
  if (closed_.load()) return MF_E_SHUTDOWN;

  ComPtr<ReadOp> op;
  op.Attach(new ReadOp(pb, cb));

  ComPtr<IMFAsyncResult> caller_result;
  HRESULT hr =
      ::MFCreateAsyncResult(op.Get(), pCallback, punkState, &caller_result);
  if (FAILED(hr)) {
    return hr;
  }

  ComPtr<ReadWorkCallback> work_cb;
  work_cb.Attach(new ReadWorkCallback(this));
  return ::MFPutWorkItem2(MFASYNC_CALLBACK_QUEUE_MULTITHREADED, 0,
                          work_cb.Get(), caller_result.Get());
}

STDMETHODIMP WinHttpByteStream::EndRead(IMFAsyncResult* pResult,
                                        ULONG* pcbRead) {
  if (pResult == nullptr || pcbRead == nullptr) return E_POINTER;
  *pcbRead = 0;
  const HRESULT status = pResult->GetStatus();
  if (FAILED(status)) {
    return status;
  }
  ComPtr<IUnknown> op_unk;
  const HRESULT hr = pResult->GetObject(&op_unk);
  if (FAILED(hr) || !op_unk) {
    return hr;
  }
  auto* op = static_cast<ReadOp*>(op_unk.Get());
  *pcbRead = op->bytes_read();
  return S_OK;
}

STDMETHODIMP WinHttpByteStream::Write(const BYTE* /*pb*/,
                                      ULONG /*cb*/,
                                      ULONG* /*pcbWritten*/) {
  return E_NOTIMPL;
}

STDMETHODIMP WinHttpByteStream::BeginWrite(const BYTE* /*pb*/,
                                           ULONG /*cb*/,
                                           IMFAsyncCallback* /*pCallback*/,
                                           IUnknown* /*punkState*/) {
  return E_NOTIMPL;
}

STDMETHODIMP WinHttpByteStream::EndWrite(IMFAsyncResult* /*pResult*/,
                                         ULONG* /*pcbWritten*/) {
  return E_NOTIMPL;
}

STDMETHODIMP WinHttpByteStream::Seek(MFBYTESTREAM_SEEK_ORIGIN SeekOrigin,
                                     LONGLONG llSeekOffset,
                                     DWORD /*dwSeekFlags*/,
                                     QWORD* pqwCurrentPosition) {
  std::lock_guard<std::mutex> lock(io_mutex_);
  if (closed_.load()) return MF_E_SHUTDOWN;

  LONGLONG base = 0;
  if (SeekOrigin == msoBegin) {
    base = 0;
  } else if (SeekOrigin == msoCurrent) {
    base = static_cast<LONGLONG>(logical_position_);
  } else {
    return E_INVALIDARG;
  }

  const LONGLONG next = base + llSeekOffset;
  if (next < 0) {
    return E_INVALIDARG;
  }
  QWORD clamped = static_cast<QWORD>(next);
  if (has_known_length_ && clamped > total_length_) {
    clamped = total_length_;
  }
  logical_position_ = clamped;
  is_eof_ = (has_known_length_ && logical_position_ >= total_length_);
  if (pqwCurrentPosition != nullptr) {
    *pqwCurrentPosition = logical_position_;
  }
  return S_OK;
}

STDMETHODIMP WinHttpByteStream::Flush() { return S_OK; }

STDMETHODIMP WinHttpByteStream::Close() {
  closed_.store(true);
  CloseAllHandles();
  return S_OK;
}

// IMFAttributes forwarding

STDMETHODIMP WinHttpByteStream::GetItem(REFGUID guidKey, PROPVARIANT* pValue) {
  return attributes_->GetItem(guidKey, pValue);
}
STDMETHODIMP WinHttpByteStream::GetItemType(REFGUID guidKey,
                                            MF_ATTRIBUTE_TYPE* pType) {
  return attributes_->GetItemType(guidKey, pType);
}
STDMETHODIMP WinHttpByteStream::CompareItem(REFGUID guidKey,
                                            REFPROPVARIANT Value,
                                            BOOL* pbResult) {
  return attributes_->CompareItem(guidKey, Value, pbResult);
}
STDMETHODIMP WinHttpByteStream::Compare(IMFAttributes* pTheirs,
                                        MF_ATTRIBUTES_MATCH_TYPE MatchType,
                                        BOOL* pbResult) {
  return attributes_->Compare(pTheirs, MatchType, pbResult);
}
STDMETHODIMP WinHttpByteStream::GetUINT32(REFGUID guidKey, UINT32* punValue) {
  return attributes_->GetUINT32(guidKey, punValue);
}
STDMETHODIMP WinHttpByteStream::GetUINT64(REFGUID guidKey, UINT64* punValue) {
  return attributes_->GetUINT64(guidKey, punValue);
}
STDMETHODIMP WinHttpByteStream::GetDouble(REFGUID guidKey, double* pfValue) {
  return attributes_->GetDouble(guidKey, pfValue);
}
STDMETHODIMP WinHttpByteStream::GetGUID(REFGUID guidKey, GUID* pguidValue) {
  return attributes_->GetGUID(guidKey, pguidValue);
}
STDMETHODIMP WinHttpByteStream::GetStringLength(REFGUID guidKey,
                                                UINT32* pcchLength) {
  return attributes_->GetStringLength(guidKey, pcchLength);
}
STDMETHODIMP WinHttpByteStream::GetString(REFGUID guidKey,
                                          LPWSTR pwszValue,
                                          UINT32 cchBufSize,
                                          UINT32* pcchLength) {
  return attributes_->GetString(guidKey, pwszValue, cchBufSize, pcchLength);
}
STDMETHODIMP WinHttpByteStream::GetAllocatedString(REFGUID guidKey,
                                                   LPWSTR* ppwszValue,
                                                   UINT32* pcchLength) {
  return attributes_->GetAllocatedString(guidKey, ppwszValue, pcchLength);
}
STDMETHODIMP WinHttpByteStream::GetBlobSize(REFGUID guidKey,
                                            UINT32* pcbBlobSize) {
  return attributes_->GetBlobSize(guidKey, pcbBlobSize);
}
STDMETHODIMP WinHttpByteStream::GetBlob(REFGUID guidKey,
                                        UINT8* pBuf,
                                        UINT32 cbBufSize,
                                        UINT32* pcbBlobSize) {
  return attributes_->GetBlob(guidKey, pBuf, cbBufSize, pcbBlobSize);
}
STDMETHODIMP WinHttpByteStream::GetAllocatedBlob(REFGUID guidKey,
                                                 UINT8** ppBuf,
                                                 UINT32* pcbSize) {
  return attributes_->GetAllocatedBlob(guidKey, ppBuf, pcbSize);
}
STDMETHODIMP WinHttpByteStream::GetUnknown(REFGUID guidKey,
                                           REFIID riid,
                                           LPVOID* ppv) {
  return attributes_->GetUnknown(guidKey, riid, ppv);
}
STDMETHODIMP WinHttpByteStream::SetItem(REFGUID guidKey,
                                        REFPROPVARIANT Value) {
  return attributes_->SetItem(guidKey, Value);
}
STDMETHODIMP WinHttpByteStream::DeleteItem(REFGUID guidKey) {
  return attributes_->DeleteItem(guidKey);
}
STDMETHODIMP WinHttpByteStream::DeleteAllItems() {
  return attributes_->DeleteAllItems();
}
STDMETHODIMP WinHttpByteStream::SetUINT32(REFGUID guidKey, UINT32 unValue) {
  return attributes_->SetUINT32(guidKey, unValue);
}
STDMETHODIMP WinHttpByteStream::SetUINT64(REFGUID guidKey, UINT64 unValue) {
  return attributes_->SetUINT64(guidKey, unValue);
}
STDMETHODIMP WinHttpByteStream::SetDouble(REFGUID guidKey, double fValue) {
  return attributes_->SetDouble(guidKey, fValue);
}
STDMETHODIMP WinHttpByteStream::SetGUID(REFGUID guidKey, REFGUID guidValue) {
  return attributes_->SetGUID(guidKey, guidValue);
}
STDMETHODIMP WinHttpByteStream::SetString(REFGUID guidKey, LPCWSTR wszValue) {
  return attributes_->SetString(guidKey, wszValue);
}
STDMETHODIMP WinHttpByteStream::SetBlob(REFGUID guidKey,
                                        const UINT8* pBuf,
                                        UINT32 cbBufSize) {
  return attributes_->SetBlob(guidKey, pBuf, cbBufSize);
}
STDMETHODIMP WinHttpByteStream::SetUnknown(REFGUID guidKey,
                                           IUnknown* pUnknown) {
  return attributes_->SetUnknown(guidKey, pUnknown);
}
STDMETHODIMP WinHttpByteStream::LockStore() { return attributes_->LockStore(); }
STDMETHODIMP WinHttpByteStream::UnlockStore() {
  return attributes_->UnlockStore();
}
STDMETHODIMP WinHttpByteStream::GetCount(UINT32* pcItems) {
  return attributes_->GetCount(pcItems);
}
STDMETHODIMP WinHttpByteStream::GetItemByIndex(UINT32 unIndex,
                                               GUID* pguidKey,
                                               PROPVARIANT* pValue) {
  return attributes_->GetItemByIndex(unIndex, pguidKey, pValue);
}
STDMETHODIMP WinHttpByteStream::CopyAllItems(IMFAttributes* pDest) {
  return attributes_->CopyAllItems(pDest);
}

}  // namespace fluent_video_player
