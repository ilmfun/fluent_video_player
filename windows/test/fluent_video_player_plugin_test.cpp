// Copyright (c) 2026 CHERRY SOFTWARES LLC.
// Licensed under the MIT License. See LICENSE in the project root.

#include <gtest/gtest.h>
#include <mfapi.h>
#include <wrl/client.h>

#include "winhttp_byte_stream.h"

namespace fluent_video_player {
namespace test {

TEST(WinHttpByteStreamTest, RejectsInvalidScheme) {
  ASSERT_TRUE(SUCCEEDED(::MFStartup(MF_VERSION, MFSTARTUP_FULL)));
  Microsoft::WRL::ComPtr<IMFByteStream> stream;
  const HRESULT hr =
      WinHttpByteStream::Create(L"ftp://example.com/video.mp4", {}, &stream);
  EXPECT_TRUE(FAILED(hr));
  EXPECT_EQ(stream.Get(), nullptr);
  ::MFShutdown();
}

TEST(WinHttpByteStreamTest, SetsOriginNameAndCapabilities) {
  ASSERT_TRUE(SUCCEEDED(::MFStartup(MF_VERSION, MFSTARTUP_FULL)));
  Microsoft::WRL::ComPtr<IMFByteStream> stream;
  const HRESULT hr = WinHttpByteStream::Create(
      L"https://example.com/sample.mp4",
      {{L"Authorization", L"Bearer test-token"}, {L"X-Custom", L"value"}},
      &stream);
  ASSERT_TRUE(SUCCEEDED(hr));
  ASSERT_NE(stream.Get(), nullptr);

  DWORD caps = 0;
  ASSERT_TRUE(SUCCEEDED(stream->GetCapabilities(&caps)));
  EXPECT_NE(caps & MFBYTESTREAM_IS_READABLE, 0u);
  EXPECT_NE(caps & MFBYTESTREAM_IS_SEEKABLE, 0u);

  Microsoft::WRL::ComPtr<IMFAttributes> attrs;
  ASSERT_TRUE(SUCCEEDED(stream.As(&attrs)));
  wchar_t origin[256] = {};
  UINT32 len = 0;
  ASSERT_TRUE(SUCCEEDED(attrs->GetString(MF_BYTESTREAM_ORIGIN_NAME, origin,
                                         ARRAYSIZE(origin), &len)));
  EXPECT_STREQ(origin, L"https://example.com/sample.mp4");

  EXPECT_TRUE(SUCCEEDED(stream->Close()));
  ::MFShutdown();
}

}  // namespace test
}  // namespace fluent_video_player
