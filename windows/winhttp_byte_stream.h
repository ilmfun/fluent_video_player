// Copyright (c) 2026 CHERRY SOFTWARES LLC.
// Licensed under the MIT License. See LICENSE in the project root.

#ifndef FLUTTER_PLUGIN_FLUENT_VIDEO_PLAYER_WINHTTP_BYTE_STREAM_H_
#define FLUTTER_PLUGIN_FLUENT_VIDEO_PLAYER_WINHTTP_BYTE_STREAM_H_

#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <winhttp.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace fluent_video_player {

// WinHTTP-backed IMFByteStream + IMFAttributes implementation enabling custom
// HTTP request headers, Windows automatic proxy/PAC/WPAD resolution, Schannel
// TLS, and HTTP byte-range seeking for IMFMediaEngineEx::SetSourceFromByteStream.
class WinHttpByteStream final : public IMFByteStream, public IMFAttributes {
 public:
  using HeaderList = std::vector<std::pair<std::wstring, std::wstring>>;

  static HRESULT Create(const std::wstring& url,
                        const HeaderList& headers,
                        IMFByteStream** out_stream);

  // IUnknown
  STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override;
  STDMETHODIMP_(ULONG) AddRef() override;
  STDMETHODIMP_(ULONG) Release() override;

  // IMFByteStream
  STDMETHODIMP GetCapabilities(DWORD* pdwCapabilities) override;
  STDMETHODIMP GetLength(QWORD* pqwLength) override;
  STDMETHODIMP SetLength(QWORD qwLength) override;
  STDMETHODIMP GetCurrentPosition(QWORD* pqwPosition) override;
  STDMETHODIMP SetCurrentPosition(QWORD qwPosition) override;
  STDMETHODIMP IsEndOfStream(BOOL* pfEndOfStream) override;
  STDMETHODIMP Read(BYTE* pb, ULONG cb, ULONG* pcbRead) override;
  STDMETHODIMP BeginRead(BYTE* pb,
                         ULONG cb,
                         IMFAsyncCallback* pCallback,
                         IUnknown* punkState) override;
  STDMETHODIMP EndRead(IMFAsyncResult* pResult, ULONG* pcbRead) override;
  STDMETHODIMP Write(const BYTE* pb, ULONG cb, ULONG* pcbWritten) override;
  STDMETHODIMP BeginWrite(const BYTE* pb,
                          ULONG cb,
                          IMFAsyncCallback* pCallback,
                          IUnknown* punkState) override;
  STDMETHODIMP EndWrite(IMFAsyncResult* pResult, ULONG* pcbWritten) override;
  STDMETHODIMP Seek(MFBYTESTREAM_SEEK_ORIGIN SeekOrigin,
                    LONGLONG llSeekOffset,
                    DWORD dwSeekFlags,
                    QWORD* pqwCurrentPosition) override;
  STDMETHODIMP Flush() override;
  STDMETHODIMP Close() override;

  // IMFAttributes (delegated to internal MF attributes store)
  STDMETHODIMP GetItem(REFGUID guidKey, PROPVARIANT* pValue) override;
  STDMETHODIMP GetItemType(REFGUID guidKey, MF_ATTRIBUTE_TYPE* pType) override;
  STDMETHODIMP CompareItem(REFGUID guidKey,
                           REFPROPVARIANT Value,
                           BOOL* pbResult) override;
  STDMETHODIMP Compare(IMFAttributes* pTheirs,
                       MF_ATTRIBUTES_MATCH_TYPE MatchType,
                       BOOL* pbResult) override;
  STDMETHODIMP GetUINT32(REFGUID guidKey, UINT32* punValue) override;
  STDMETHODIMP GetUINT64(REFGUID guidKey, UINT64* punValue) override;
  STDMETHODIMP GetDouble(REFGUID guidKey, double* pfValue) override;
  STDMETHODIMP GetGUID(REFGUID guidKey, GUID* pguidValue) override;
  STDMETHODIMP GetStringLength(REFGUID guidKey, UINT32* pcchLength) override;
  STDMETHODIMP GetString(REFGUID guidKey,
                         LPWSTR pwszValue,
                         UINT32 cchBufSize,
                         UINT32* pcchLength) override;
  STDMETHODIMP GetAllocatedString(REFGUID guidKey,
                                  LPWSTR* ppwszValue,
                                  UINT32* pcchLength) override;
  STDMETHODIMP GetBlobSize(REFGUID guidKey, UINT32* pcbBlobSize) override;
  STDMETHODIMP GetBlob(REFGUID guidKey,
                       UINT8* pBuf,
                       UINT32 cbBufSize,
                       UINT32* pcbBlobSize) override;
  STDMETHODIMP GetAllocatedBlob(REFGUID guidKey,
                                UINT8** ppBuf,
                                UINT32* pcbSize) override;
  STDMETHODIMP GetUnknown(REFGUID guidKey, REFIID riid, LPVOID* ppv) override;
  STDMETHODIMP SetItem(REFGUID guidKey, REFPROPVARIANT Value) override;
  STDMETHODIMP DeleteItem(REFGUID guidKey) override;
  STDMETHODIMP DeleteAllItems() override;
  STDMETHODIMP SetUINT32(REFGUID guidKey, UINT32 unValue) override;
  STDMETHODIMP SetUINT64(REFGUID guidKey, UINT64 unValue) override;
  STDMETHODIMP SetDouble(REFGUID guidKey, double fValue) override;
  STDMETHODIMP SetGUID(REFGUID guidKey, REFGUID guidValue) override;
  STDMETHODIMP SetString(REFGUID guidKey, LPCWSTR wszValue) override;
  STDMETHODIMP SetBlob(REFGUID guidKey,
                       const UINT8* pBuf,
                       UINT32 cbBufSize) override;
  STDMETHODIMP SetUnknown(REFGUID guidKey, IUnknown* pUnknown) override;
  STDMETHODIMP LockStore() override;
  STDMETHODIMP UnlockStore() override;
  STDMETHODIMP GetCount(UINT32* pcItems) override;
  STDMETHODIMP GetItemByIndex(UINT32 unIndex,
                              GUID* pguidKey,
                              PROPVARIANT* pValue) override;
  STDMETHODIMP CopyAllItems(IMFAttributes* pDest) override;

 private:
  class ReadOp;
  class ReadWorkCallback;

  WinHttpByteStream();
  ~WinHttpByteStream();

  HRESULT Initialize(const std::wstring& url, const HeaderList& headers);
  HRESULT EnsureOpenedAtLocked(QWORD target_offset);
  HRESULT OpenRangeRequestLocked(QWORD offset, bool send_range_header);
  void CloseActiveRequest();
  void CloseAllHandles();

  std::atomic<LONG> ref_count_{1};
  std::atomic<bool> closed_{false};

  Microsoft::WRL::ComPtr<IMFAttributes> attributes_;

  std::wstring url_;
  std::wstring host_;
  std::wstring path_and_query_;
  std::wstring user_agent_;
  std::wstring sanitized_headers_block_;
  INTERNET_PORT port_ = INTERNET_DEFAULT_HTTPS_PORT;
  bool is_https_ = true;

  // Protects I/O state and serializes WinHTTP read/seek operations.
  std::mutex io_mutex_;
  // Separate lightweight lock protecting WinHTTP handle lifetime so Close()
  // can immediately abort an in-flight WinHttpReceiveResponse / WinHttpReadData.
  std::mutex handle_mutex_;
  HINTERNET session_ = nullptr;
  HINTERNET connection_ = nullptr;
  HINTERNET request_ = nullptr;

  bool opened_once_ = false;
  bool has_known_length_ = false;
  bool is_seekable_ = true;
  bool is_eof_ = false;
  QWORD total_length_ = 0;
  QWORD logical_position_ = 0;
  QWORD stream_position_ = 0;
};

}  // namespace fluent_video_player

#endif  // FLUTTER_PLUGIN_FLUENT_VIDEO_PLAYER_WINHTTP_BYTE_STREAM_H_
