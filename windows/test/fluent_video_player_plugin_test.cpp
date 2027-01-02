// Copyright (c) 2026 CHERRY SOFTWARES LLC.
// Licensed under the MIT License. See LICENSE in the project root.

#include <gtest/gtest.h>
#include <mfapi.h>
#include <wrl/client.h>

#include "fluent_video_player_plugin.h"
#include "winhttp_byte_stream.h"

namespace fluent_video_player {
namespace test {

TEST(FluentVideoPlayerPluginTest, EarlyTeardownOnWmDestroyIsIdempotent) {
  std::shared_ptr<std::atomic<bool>> alive_token;
  {
    FluentVideoPlayerPlugin plugin(/*messenger=*/nullptr,
                                   /*texture_registrar=*/nullptr,
                                   /*graphics_adapter=*/nullptr);
    alive_token = plugin.alive_token();
    ASSERT_NE(alive_token, nullptr);
    EXPECT_TRUE(alive_token->load());
    EXPECT_FALSE(plugin.is_shutting_down());

    // Non-destroy window messages must pass through untouched.
    EXPECT_FALSE(
        plugin.HandleWindowMessage(nullptr, WM_SIZE, 0, 0).has_value());
    EXPECT_FALSE(plugin.is_shutting_down());

    // WM_DESTROY triggers early teardown and still returns std::nullopt so
    // Flutter and other plugins receive WM_DESTROY normally.
    EXPECT_FALSE(
        plugin.HandleWindowMessage(nullptr, WM_DESTROY, 0, 0).has_value());
    EXPECT_TRUE(plugin.is_shutting_down());

    // Repeated shutdown calls must be safe no-ops.
    plugin.ShutdownPlayersAndWindow();
    EXPECT_TRUE(plugin.is_shutting_down());
  }
  EXPECT_FALSE(alive_token->load());
}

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
