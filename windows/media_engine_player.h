// Copyright (c) 2026 CHERRY SOFTWARES LLC.
// Licensed under the MIT License. See LICENSE in the project root.

#ifndef FLUTTER_PLUGIN_FLUENT_VIDEO_PLAYER_MEDIA_ENGINE_PLAYER_H_
#define FLUTTER_PLUGIN_FLUENT_VIDEO_PLAYER_MEDIA_ENGINE_PLAYER_H_

#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <mfapi.h>
#include <mfmediaengine.h>
#include <wrl/client.h>

#include <flutter/encodable_value.h>
#include <flutter/texture_registrar.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "winhttp_byte_stream.h"

namespace fluent_video_player {

struct AudioTrackInfo {
  std::string id;
  std::string label;
  std::string language;
  bool is_selected = false;
  int64_t bitrate = 0;
  int64_t sample_rate = 0;
  int64_t channel_count = 0;
  std::string codec;
};

struct MediaSourceSpec {
  // True if source is a local filesystem path (file or resolved Flutter asset).
  bool is_local_file = false;
  // Local filesystem path (when is_local_file == true) or HTTP(S)/URI URL.
  std::wstring source;
  // Custom HTTP headers for network sources (empty if none).
  WinHttpByteStream::HeaderList http_headers;
};

// Native Windows video player backed by Windows Media Foundation
// (IMFMediaEngine / IMFMediaEngineEx) and Direct3D 11 GPU textures.
class MediaEnginePlayer
    : public std::enable_shared_from_this<MediaEnginePlayer> {
 public:
  using EventCallback = std::function<void(int64_t player_id,
                                           const std::string& event_name,
                                           flutter::EncodableMap payload)>;
  using PlayingStateCallback =
      std::function<void(int64_t player_id, bool is_playing)>;

  MediaEnginePlayer(flutter::TextureRegistrar* texture_registrar,
                    IDXGIAdapter* graphics_adapter,
                    EventCallback emit_event,
                    PlayingStateCallback on_playing_changed);
  ~MediaEnginePlayer();

  MediaEnginePlayer(const MediaEnginePlayer&) = delete;
  MediaEnginePlayer& operator=(const MediaEnginePlayer&) = delete;

  int64_t texture_id() const { return texture_id_; }
  bool is_playing() const { return is_playing_.load(); }
  bool prevents_display_sleep() const { return prevents_display_sleep_.load(); }

  void SetPreventsDisplaySleep(bool prevent) {
    prevents_display_sleep_.store(prevent);
  }

  bool Initialize(const MediaSourceSpec& spec,
                  std::string* error_code_out,
                  std::string* error_message_out);
  void Dispose(bool unregister_texture = true);

  void Play();
  void Pause();
  void SeekTo(int64_t position_ms);
  void SetVolume(double volume);
  void SetLooping(bool looping);
  void SetPlaybackSpeed(double speed);
  int64_t GetPositionMs();

  std::vector<AudioTrackInfo> GetAudioTracks();
  bool SelectAudioTrack(const std::string& track_id, std::string* error_out);

  void OnMediaEngineEvent(DWORD event, DWORD_PTR param1, DWORD param2);

 private:
  struct SharedGpuSurface;
  class GpuSurfaceHub;
  class FramePool;

  bool CreateD3dDevice();
  bool CreateOpaqueBlitPipeline();
  bool EnsureSharedGpuSurfacesLocked(DWORD width, DWORD height);
  bool EnsureFallbackTargetsLocked(DWORD target_width, DWORD target_height);
  void BlitOpaqueToSharedSurfaceLocked(const SharedGpuSurface& dst);
  void StartRenderThread();
  void StopRenderThread();
  void RenderThreadMain();
  bool TransferVideoFrameLocked();
  void WakeRenderThread(bool force_frame);
  void MaybeEmitInitialized();
  void EmitBufferedRanges(bool force);
  int64_t QueryVideoRotationDegrees(IMFMediaEngine* engine);
  void NotifyPlayingState(bool playing);

  flutter::TextureRegistrar* texture_registrar_ = nullptr;
  IDXGIAdapter* graphics_adapter_ = nullptr;
  EventCallback emit_event_;
  PlayingStateCallback on_playing_changed_;

  bool use_gpu_surface_ = false;
  std::shared_ptr<GpuSurfaceHub> gpu_surface_hub_;
  std::shared_ptr<FramePool> frame_pool_;
  std::shared_ptr<flutter::TextureVariant> texture_variant_;
  int64_t texture_id_ = -1;

  Microsoft::WRL::ComPtr<ID3D11Device> d3d_device_;
  Microsoft::WRL::ComPtr<ID3D11DeviceContext> d3d_context_;
  Microsoft::WRL::ComPtr<IMFDXGIDeviceManager> dxgi_manager_;
  HANDLE dxgi_device_handle_ = nullptr;

  Microsoft::WRL::ComPtr<ID3D11VertexShader> blit_vs_;
  Microsoft::WRL::ComPtr<ID3D11PixelShader> blit_ps_;
  Microsoft::WRL::ComPtr<ID3D11SamplerState> blit_sampler_;
  Microsoft::WRL::ComPtr<ID3D11RasterizerState> blit_rasterizer_;

  Microsoft::WRL::ComPtr<ID3D11Texture2D> mf_tex_;
  Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> mf_srv_;

  std::shared_ptr<SharedGpuSurface> gpu_surface_;
  DWORD gpu_surface_width_ = 0;
  DWORD gpu_surface_height_ = 0;

  Microsoft::WRL::ComPtr<ID3D11Texture2D> fallback_render_tex_;
  Microsoft::WRL::ComPtr<ID3D11Texture2D> fallback_staging_tex_;
  DWORD fallback_width_ = 0;
  DWORD fallback_height_ = 0;

  Microsoft::WRL::ComPtr<IMFMediaEngine> media_engine_;
  Microsoft::WRL::ComPtr<IMFMediaEngineEx> media_engine_ex_;
  Microsoft::WRL::ComPtr<IMFByteStream> owned_byte_stream_;
  Microsoft::WRL::ComPtr<IMFMediaEngineNotify> notify_;

  std::mutex engine_mutex_;
  std::mutex render_mutex_;
  HANDLE wake_event_ = nullptr;
  HANDLE pace_timer_ = nullptr;
  std::thread render_thread_;

  std::atomic<bool> disposed_{false};
  std::atomic<bool> stop_thread_{false};
  std::atomic<bool> is_playing_{false};
  std::atomic<bool> prevents_display_sleep_{true};
  std::atomic<bool> force_frame_requested_{false};
  std::atomic<bool> initialized_emitted_{false};
  std::atomic<bool> ended_emitted_{false};
  std::atomic<double> playback_speed_{1.0};
  std::atomic<bool> is_looping_{false};

  std::mutex buffered_mutex_;
  std::vector<std::pair<int64_t, int64_t>> last_buffered_;
  ULONGLONG last_buffered_emit_tick_ = 0;
};

}  // namespace fluent_video_player

#endif  // FLUTTER_PLUGIN_FLUENT_VIDEO_PLAYER_MEDIA_ENGINE_PLAYER_H_
