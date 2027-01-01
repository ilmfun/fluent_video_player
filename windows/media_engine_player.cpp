// Copyright (c) 2026 CHERRY SOFTWARES LLC.
// Licensed under the MIT License. See LICENSE in the project root.

#include "media_engine_player.h"

#include <audiosessiontypes.h>
#include <mferror.h>
#include <oleauto.h>
#include <propvarutil.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iomanip>
#include <sstream>

#include "d3d11_blit_shaders.h"

namespace fluent_video_player {

using Microsoft::WRL::ComPtr;

namespace {

constexpr DWORD kMaxFallbackRenderEdge = 1920;
constexpr size_t kMaxRecycledFrames = 3;
// 4ms high-resolution frame-tick cadence while playing.
// OnVideoStreamTick() is an inexpensive timestamp check returning S_FALSE
// whenever no new presentation timestamp is due.
constexpr LONGLONG kPlayingPollInterval100Ns = -40000LL;
constexpr LONGLONG kPausedSettleInterval100Ns = -300000LL;  // 30ms
constexpr ULONGLONG kBufferedEmitMinIntervalMs = 500ULL;

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

std::string FormatHresultHex(HRESULT hr) {
  std::ostringstream oss;
  oss << "0x" << std::hex << std::uppercase << std::setw(8) << std::setfill('0')
      << static_cast<uint32_t>(hr);
  return oss.str();
}

std::string WideToUtf8(const wchar_t* wstr) {
  if (wstr == nullptr || wstr[0] == L'\0') {
    return "";
  }
  const int wlen = static_cast<int>(std::wcslen(wstr));
  const int utf8_len = ::WideCharToMultiByte(CP_UTF8, 0, wstr, wlen, nullptr, 0,
                                             nullptr, nullptr);
  if (utf8_len <= 0) {
    return "";
  }
  std::string out(static_cast<size_t>(utf8_len), '\0');
  ::WideCharToMultiByte(CP_UTF8, 0, wstr, wlen, out.data(), utf8_len, nullptr,
                        nullptr);
  return out;
}

bool EndsWithIgnoreCase(const std::wstring& str, const wchar_t* suffix) {
  const size_t suffix_len = std::wcslen(suffix);
  if (str.size() < suffix_len) return false;
  return _wcsicmp(str.c_str() + (str.size() - suffix_len), suffix) == 0;
}

bool IsHlsManifestUrl(const std::wstring& url) {
  const size_t q = url.find_first_of(L"?#");
  const std::wstring path_only =
      (q == std::wstring::npos) ? url : url.substr(0, q);
  return EndsWithIgnoreCase(path_only, L".m3u8") ||
         EndsWithIgnoreCase(path_only, L".m3u");
}

std::string AudioSubtypeToCodecName(const GUID& subtype) {
  if (subtype == MFAudioFormat_AAC) return "aac";
  if (subtype == MFAudioFormat_MP3) return "mp3";
  if (subtype == MFAudioFormat_MPEG) return "mpeg";
  if (subtype == MFAudioFormat_Dolby_AC3) return "ac3";
  if (subtype == MFAudioFormat_Dolby_DDPlus) return "eac3";
  if (subtype == MFAudioFormat_Opus) return "opus";
  if (subtype == MFAudioFormat_FLAC) return "flac";
  if (subtype == MFAudioFormat_ALAC) return "alac";
  if (subtype == MFAudioFormat_PCM || subtype == MFAudioFormat_Float) {
    return "pcm";
  }
  if (subtype == MFAudioFormat_WMAudioV8 ||
      subtype == MFAudioFormat_WMAudioV9 ||
      subtype == MFAudioFormat_WMAudio_Lossless) {
    return "wma";
  }
  return "";
}

// Fast 32-bit word BGRA8 -> opaque RGBA8 conversion for software fallback.
void ConvertBgraRowToOpaqueRgba(const uint8_t* src,
                                uint8_t* dst,
                                size_t pixel_count) {
  const auto* src32 = reinterpret_cast<const uint32_t*>(src);
  auto* dst32 = reinterpret_cast<uint32_t*>(dst);
  for (size_t x = 0; x < pixel_count; ++x) {
    const uint32_t p = src32[x];
    dst32[x] = ((p & 0x00FF0000U) >> 16) | (p & 0x0000FF00U) |
               ((p & 0x000000FFU) << 16) | 0xFF000000U;
  }
}

class ScopedDxgiDeviceLock {
 public:
  ScopedDxgiDeviceLock(IMFDXGIDeviceManager* mgr, HANDLE handle)
      : mgr_(mgr), handle_(handle) {
    if (mgr_ != nullptr && handle_ != nullptr) {
      ComPtr<ID3D11Device> dev;
      if (SUCCEEDED(mgr_->LockDevice(handle_, IID_PPV_ARGS(&dev), TRUE))) {
        locked_ = true;
      }
    }
  }

  ~ScopedDxgiDeviceLock() {
    if (locked_ && mgr_ != nullptr && handle_ != nullptr) {
      mgr_->UnlockDevice(handle_, FALSE);
    }
  }

  ScopedDxgiDeviceLock(const ScopedDxgiDeviceLock&) = delete;
  ScopedDxgiDeviceLock& operator=(const ScopedDxgiDeviceLock&) = delete;

 private:
  IMFDXGIDeviceManager* mgr_ = nullptr;
  HANDLE handle_ = nullptr;
  bool locked_ = false;
};

class MediaEngineNotify final : public IMFMediaEngineNotify {
 public:
  explicit MediaEngineNotify(std::weak_ptr<MediaEnginePlayer> owner)
      : owner_(std::move(owner)) {}

  STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
    if (ppv == nullptr) return E_POINTER;
    if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFMediaEngineNotify)) {
      *ppv = static_cast<IMFMediaEngineNotify*>(this);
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

  STDMETHODIMP EventNotify(DWORD event,
                           DWORD_PTR param1,
                           DWORD param2) override {
    if (auto player = owner_.lock()) {
      player->OnMediaEngineEvent(event, param1, param2);
    }
    return S_OK;
  }

 private:
  ~MediaEngineNotify() = default;
  std::atomic<LONG> ref_count_{1};
  std::weak_ptr<MediaEnginePlayer> owner_;
};

}  // namespace

// -----------------------------------------------------------------------------
// Zero-copy DXGI shared GPU surface hub
// -----------------------------------------------------------------------------

struct MediaEnginePlayer::SharedGpuSurface {
  ComPtr<ID3D11Texture2D> texture;
  ComPtr<ID3D11RenderTargetView> rtv;
  HANDLE shared_handle = nullptr;
  DWORD width = 0;
  DWORD height = 0;
};

class MediaEnginePlayer::GpuSurfaceHub {
 public:
  void Publish(std::shared_ptr<SharedGpuSurface> surface) {
    std::lock_guard<std::mutex> lock(mutex_);
    front_ = std::move(surface);
  }

  void Clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    front_.reset();
  }

  const FlutterDesktopGpuSurfaceDescriptor* ObtainDescriptorForFlutter() {
    std::shared_ptr<SharedGpuSurface> surface;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      surface = front_;
    }
    if (!surface || surface->shared_handle == nullptr || surface->width == 0 ||
        surface->height == 0) {
      return nullptr;
    }

    auto* holder = new DescriptorHolder();
    holder->surface = std::move(surface);
    holder->descriptor.struct_size = sizeof(FlutterDesktopGpuSurfaceDescriptor);
    holder->descriptor.handle = holder->surface->shared_handle;
    holder->descriptor.width = holder->surface->width;
    holder->descriptor.height = holder->surface->height;
    holder->descriptor.visible_width = holder->surface->width;
    holder->descriptor.visible_height = holder->surface->height;
    holder->descriptor.format = kFlutterDesktopPixelFormatBGRA8888;
    holder->descriptor.release_context = holder;
    holder->descriptor.release_callback = [](void* ctx) {
      delete static_cast<DescriptorHolder*>(ctx);
    };
    return &holder->descriptor;
  }

 private:
  struct DescriptorHolder {
    FlutterDesktopGpuSurfaceDescriptor descriptor = {};
    std::shared_ptr<SharedGpuSurface> surface;
  };

  std::mutex mutex_;
  std::shared_ptr<SharedGpuSurface> front_;
};

// -----------------------------------------------------------------------------
// Software pixel buffer pool fallback (WARP / non-shared adapters)
// -----------------------------------------------------------------------------

struct VideoFrameBuffer {
  std::vector<uint8_t> rgba;
  size_t width = 0;
  size_t height = 0;
};

class MediaEnginePlayer::FramePool
    : public std::enable_shared_from_this<MediaEnginePlayer::FramePool> {
 public:
  std::shared_ptr<VideoFrameBuffer> Acquire(size_t width, size_t height) {
    std::shared_ptr<VideoFrameBuffer> frame;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!free_list_.empty()) {
        frame = std::move(free_list_.back());
        free_list_.pop_back();
      }
    }
    if (!frame) {
      frame = std::make_shared<VideoFrameBuffer>();
    }
    const size_t required = width * height * 4;
    if (frame->rgba.size() != required) {
      frame->rgba.resize(required);
    }
    frame->width = width;
    frame->height = height;
    return frame;
  }

  void Publish(std::shared_ptr<VideoFrameBuffer> frame) {
    std::shared_ptr<VideoFrameBuffer> previous;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      previous = std::move(front_);
      front_ = std::move(frame);
      if (previous && previous.use_count() == 1 &&
          free_list_.size() < kMaxRecycledFrames) {
        free_list_.push_back(std::move(previous));
      }
    }
  }

  void Recycle(std::shared_ptr<VideoFrameBuffer> frame) {
    if (!frame) return;
    std::lock_guard<std::mutex> lock(mutex_);
    if (free_list_.size() < kMaxRecycledFrames) {
      free_list_.push_back(std::move(frame));
    }
  }

  void Clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    front_.reset();
    free_list_.clear();
  }

  const FlutterDesktopPixelBuffer* CopyForFlutter() {
    std::shared_ptr<VideoFrameBuffer> frame;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      frame = front_;
    }
    if (!frame || frame->rgba.empty() || frame->width == 0 ||
        frame->height == 0) {
      return nullptr;
    }

    auto* holder = new PixelBufferHolder();
    holder->frame = std::move(frame);
    holder->pool = weak_from_this();
    holder->pixel_buffer.buffer = holder->frame->rgba.data();
    holder->pixel_buffer.width = holder->frame->width;
    holder->pixel_buffer.height = holder->frame->height;
    holder->pixel_buffer.release_context = holder;
    holder->pixel_buffer.release_callback = [](void* ctx) {
      auto* h = static_cast<PixelBufferHolder*>(ctx);
      if (auto p = h->pool.lock()) {
        p->Recycle(std::move(h->frame));
      }
      delete h;
    };
    return &holder->pixel_buffer;
  }

 private:
  struct PixelBufferHolder {
    FlutterDesktopPixelBuffer pixel_buffer = {};
    std::shared_ptr<VideoFrameBuffer> frame;
    std::weak_ptr<FramePool> pool;
  };

  std::mutex mutex_;
  std::shared_ptr<VideoFrameBuffer> front_;
  std::vector<std::shared_ptr<VideoFrameBuffer>> free_list_;
};

// -----------------------------------------------------------------------------
// MediaEnginePlayer
// -----------------------------------------------------------------------------

MediaEnginePlayer::MediaEnginePlayer(
    flutter::TextureRegistrar* texture_registrar,
    IDXGIAdapter* graphics_adapter,
    EventCallback emit_event,
    PlayingStateCallback on_playing_changed)
    : texture_registrar_(texture_registrar),
      graphics_adapter_(graphics_adapter),
      emit_event_(std::move(emit_event)),
      on_playing_changed_(std::move(on_playing_changed)),
      gpu_surface_hub_(std::make_shared<GpuSurfaceHub>()),
      frame_pool_(std::make_shared<FramePool>()) {
  if (graphics_adapter_ != nullptr) {
    graphics_adapter_->AddRef();
  }
}

MediaEnginePlayer::~MediaEnginePlayer() {
  Dispose();
  if (graphics_adapter_ != nullptr) {
    graphics_adapter_->Release();
    graphics_adapter_ = nullptr;
  }
}

bool MediaEnginePlayer::CreateOpaqueBlitPipeline() {
  if (!d3d_device_) return false;

  HRESULT hr = d3d_device_->CreateVertexShader(
      kBlitVertexShaderBytecode, sizeof(kBlitVertexShaderBytecode), nullptr,
      &blit_vs_);
  if (FAILED(hr) || !blit_vs_) {
    return false;
  }

  hr = d3d_device_->CreatePixelShader(kBlitPixelShaderBytecode,
                                      sizeof(kBlitPixelShaderBytecode), nullptr,
                                      &blit_ps_);
  if (FAILED(hr) || !blit_ps_) {
    return false;
  }

  D3D11_SAMPLER_DESC samp_desc = {};
  samp_desc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
  samp_desc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
  samp_desc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
  samp_desc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
  samp_desc.ComparisonFunc = D3D11_COMPARISON_NEVER;
  samp_desc.MaxLOD = D3D11_FLOAT32_MAX;
  hr = d3d_device_->CreateSamplerState(&samp_desc, &blit_sampler_);
  if (FAILED(hr) || !blit_sampler_) {
    return false;
  }

  D3D11_RASTERIZER_DESC rast_desc = {};
  rast_desc.FillMode = D3D11_FILL_SOLID;
  rast_desc.CullMode = D3D11_CULL_NONE;
  rast_desc.DepthClipEnable = FALSE;
  hr = d3d_device_->CreateRasterizerState(&rast_desc, &blit_rasterizer_);
  if (FAILED(hr) || !blit_rasterizer_) {
    return false;
  }

  return true;
}

bool MediaEnginePlayer::CreateD3dDevice() {
  const D3D_FEATURE_LEVEL levels[] = {
      D3D_FEATURE_LEVEL_11_1,
      D3D_FEATURE_LEVEL_11_0,
      D3D_FEATURE_LEVEL_10_1,
      D3D_FEATURE_LEVEL_10_0,
  };
  D3D_FEATURE_LEVEL created_level = D3D_FEATURE_LEVEL_11_0;
  HRESULT hr = E_FAIL;
  bool is_hardware = false;

  // Prefer Flutter's exact DXGI adapter so DXGI shared handles work zero-copy
  // even on multi-GPU laptops (Optimus / Switchable Graphics).
  if (graphics_adapter_ != nullptr) {
    hr = ::D3D11CreateDevice(
        graphics_adapter_, D3D_DRIVER_TYPE_UNKNOWN, nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
        levels, ARRAYSIZE(levels), D3D11_SDK_VERSION, &d3d_device_,
        &created_level, &d3d_context_);
    if (FAILED(hr)) {
      hr = ::D3D11CreateDevice(
          graphics_adapter_, D3D_DRIVER_TYPE_UNKNOWN, nullptr,
          D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, ARRAYSIZE(levels),
          D3D11_SDK_VERSION, &d3d_device_, &created_level, &d3d_context_);
    }
    is_hardware = SUCCEEDED(hr);
  }

  if (FAILED(hr)) {
    hr = ::D3D11CreateDevice(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
        levels, ARRAYSIZE(levels), D3D11_SDK_VERSION, &d3d_device_,
        &created_level, &d3d_context_);
    if (FAILED(hr)) {
      hr = ::D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                               D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels,
                               ARRAYSIZE(levels), D3D11_SDK_VERSION,
                               &d3d_device_, &created_level, &d3d_context_);
    }
    is_hardware = SUCCEEDED(hr);
  }

  if (FAILED(hr)) {
    hr = ::D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr,
                             D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels,
                             ARRAYSIZE(levels), D3D11_SDK_VERSION, &d3d_device_,
                             &created_level, &d3d_context_);
    is_hardware = false;
  }

  if (FAILED(hr) || !d3d_device_ || !d3d_context_) {
    return false;
  }

  ComPtr<ID3D10Multithread> multithread;
  if (SUCCEEDED(d3d_device_.As(&multithread)) && multithread) {
    multithread->SetMultithreadProtected(TRUE);
  }

  UINT reset_token = 0;
  hr = ::MFCreateDXGIDeviceManager(&reset_token, &dxgi_manager_);
  if (FAILED(hr) || !dxgi_manager_) {
    return false;
  }
  hr = dxgi_manager_->ResetDevice(d3d_device_.Get(), reset_token);
  if (FAILED(hr)) {
    return false;
  }
  dxgi_manager_->OpenDeviceHandle(&dxgi_device_handle_);

  use_gpu_surface_ = false;
  if (is_hardware && CreateOpaqueBlitPipeline()) {
    D3D11_TEXTURE2D_DESC probe_desc = {};
    probe_desc.Width = 16;
    probe_desc.Height = 16;
    probe_desc.MipLevels = 1;
    probe_desc.ArraySize = 1;
    probe_desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    probe_desc.SampleDesc.Count = 1;
    probe_desc.Usage = D3D11_USAGE_DEFAULT;
    probe_desc.BindFlags =
        D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    probe_desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED;

    ComPtr<ID3D11Texture2D> probe_tex;
    if (SUCCEEDED(d3d_device_->CreateTexture2D(&probe_desc, nullptr,
                                               &probe_tex)) &&
        probe_tex) {
      ComPtr<IDXGIResource> dxgi_res;
      HANDLE probe_handle = nullptr;
      if (SUCCEEDED(probe_tex.As(&dxgi_res)) && dxgi_res &&
          SUCCEEDED(dxgi_res->GetSharedHandle(&probe_handle)) &&
          probe_handle != nullptr) {
        use_gpu_surface_ = true;
      }
    }
  }

  return true;
}

bool MediaEnginePlayer::Initialize(const MediaSourceSpec& spec,
                                   std::string* error_code_out,
                                   std::string* error_message_out) {
  auto set_error = [&](const char* code, const std::string& msg) {
    if (error_code_out != nullptr) *error_code_out = code;
    if (error_message_out != nullptr) *error_message_out = msg;
  };

  if (texture_registrar_ == nullptr) {
    set_error("TEXTURE_UNAVAILABLE", "Flutter texture registrar is unavailable");
    return false;
  }

  if (!CreateD3dDevice()) {
    set_error("D3D11_INIT_FAILED", "Failed to initialize Direct3D 11 device");
    return false;
  }

  if (use_gpu_surface_) {
    auto hub = gpu_surface_hub_;
    texture_variant_ = std::make_shared<flutter::TextureVariant>(
        flutter::GpuSurfaceTexture(
            kFlutterDesktopGpuSurfaceTypeDxgiSharedHandle,
            [hub](size_t /*width*/,
                  size_t /*height*/) -> const FlutterDesktopGpuSurfaceDescriptor* {
              return hub->ObtainDescriptorForFlutter();
            }));
  } else {
    auto pool = frame_pool_;
    texture_variant_ = std::make_shared<flutter::TextureVariant>(
        flutter::PixelBufferTexture(
            [pool](size_t /*width*/,
                   size_t /*height*/) -> const FlutterDesktopPixelBuffer* {
              return pool->CopyForFlutter();
            }));
  }

  texture_id_ = texture_registrar_->RegisterTexture(texture_variant_.get());
  if (texture_id_ < 0) {
    texture_variant_.reset();
    set_error("TEXTURE_REGISTER_FAILED",
              "Failed to register Flutter external video texture");
    return false;
  }

  auto emit_deferred_error = [&](const char* code, const std::string& msg) {
    flutter::EncodableMap extra;
    extra[flutter::EncodableValue("code")] = flutter::EncodableValue(code);
    extra[flutter::EncodableValue("message")] = flutter::EncodableValue(msg);
    emit_event_(texture_id_, "error", std::move(extra));
  };

  if (spec.is_local_file) {
    const DWORD attrs = ::GetFileAttributesW(spec.source.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES ||
        (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
      // Deliver source-load errors via the player event stream (matching
      // video_player_android / video_player_avfoundation) so VideoPlayerController
      // finishes _creatingCompleter and dispose() never hangs after a failed
      // initialize().
      emit_deferred_error("FILE_NOT_FOUND",
                          "Video file does not exist or is unreadable");
      return true;
    }
  }

  ComPtr<IMFMediaEngineClassFactory> factory;
  HRESULT hr = ::CoCreateInstance(CLSID_MFMediaEngineClassFactory, nullptr,
                                  CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(&factory));
  if (FAILED(hr) || !factory) {
    set_error("MF_FACTORY_FAILED",
              "Failed to create MFMediaEngineClassFactory (" +
                  FormatHresultHex(hr) + ")");
    return false;
  }

  ComPtr<IMFAttributes> attributes;
  hr = ::MFCreateAttributes(&attributes, 4);
  if (FAILED(hr) || !attributes) {
    set_error("MF_ATTRIBUTES_FAILED",
              "Failed to create Media Foundation attributes (" +
                  FormatHresultHex(hr) + ")");
    return false;
  }

  notify_.Attach(new MediaEngineNotify(weak_from_this()));
  attributes->SetUnknown(MF_MEDIA_ENGINE_CALLBACK, notify_.Get());
  attributes->SetUINT32(MF_MEDIA_ENGINE_VIDEO_OUTPUT_FORMAT,
                        DXGI_FORMAT_B8G8R8A8_UNORM);
  attributes->SetUnknown(MF_MEDIA_ENGINE_DXGI_MANAGER, dxgi_manager_.Get());
  attributes->SetUINT32(MF_MEDIA_ENGINE_AUDIO_CATEGORY, AudioCategory_Media);

  hr = factory->CreateInstance(0, attributes.Get(), &media_engine_);
  if (FAILED(hr) || !media_engine_) {
    set_error("MF_ENGINE_FAILED",
              "Failed to create IMFMediaEngine (" + FormatHresultHex(hr) + ")");
    return false;
  }
  media_engine_.As(&media_engine_ex_);

  media_engine_->SetAutoPlay(FALSE);
  media_engine_->SetPreload(MF_MEDIA_ENGINE_PRELOAD_AUTOMATIC);

  BSTR bstr_url = ::SysAllocString(spec.source.c_str());
  if (bstr_url == nullptr) {
    set_error("OUT_OF_MEMORY", "Out of memory allocating media source URL");
    return false;
  }

  bool used_byte_stream = false;
  if (spec.is_local_file && media_engine_ex_) {
    // Opening local files through MFCreateFile + SetSourceFromByteStream
    // avoids URL parsing issues with spaces, '#', '?', and Unicode characters.
    hr = ::MFCreateFile(MF_ACCESSMODE_READ, MF_OPENMODE_FAIL_IF_NOT_EXIST,
                        MF_FILEFLAGS_NONE, spec.source.c_str(),
                        &owned_byte_stream_);
    if (SUCCEEDED(hr) && owned_byte_stream_) {
      hr = media_engine_ex_->SetSourceFromByteStream(owned_byte_stream_.Get(),
                                                     bstr_url);
      used_byte_stream = SUCCEEDED(hr);
    } else {
      hr = media_engine_->SetSource(bstr_url);
    }
  } else if (!spec.is_local_file && !spec.http_headers.empty() &&
             !IsHlsManifestUrl(spec.source) && media_engine_ex_) {
    hr = WinHttpByteStream::Create(spec.source, spec.http_headers,
                                   &owned_byte_stream_);
    if (SUCCEEDED(hr) && owned_byte_stream_) {
      hr = media_engine_ex_->SetSourceFromByteStream(owned_byte_stream_.Get(),
                                                     bstr_url);
      used_byte_stream = SUCCEEDED(hr);
    }
  } else {
    hr = media_engine_->SetSource(bstr_url);
  }

  ::SysFreeString(bstr_url);

  if (FAILED(hr)) {
    emit_deferred_error("SOURCE_REJECTED",
                        "Windows Media Foundation rejected media source (" +
                            FormatHresultHex(hr) + ")");
    return true;
  }

  // SetSourceFromByteStream initiates loading directly; invoking Load() after
  // it would re-run the HTML5 resource selection algorithm on bstr_url and
  // discard the custom byte stream.
  if (!used_byte_stream) {
    media_engine_->Load();
  }
  StartRenderThread();
  return true;
}

void MediaEnginePlayer::Dispose(bool unregister_texture) {
  if (disposed_.exchange(true)) {
    return;
  }

  NotifyPlayingState(false);
  StopRenderThread();

  ComPtr<IMFByteStream> stream_to_close;
  ComPtr<IMFMediaEngine> engine_to_shutdown;
  {
    std::lock_guard<std::mutex> lock(engine_mutex_);
    media_engine_ex_.Reset();
    engine_to_shutdown = std::move(media_engine_);
    stream_to_close = std::move(owned_byte_stream_);
  }

  // Close any custom HTTP byte stream first so in-flight network reads abort
  // immediately instead of stalling Shutdown().
  if (stream_to_close) {
    stream_to_close->Close();
  }
  if (engine_to_shutdown) {
    engine_to_shutdown->Pause();
    engine_to_shutdown->Shutdown();
    engine_to_shutdown.Reset();
  }
  stream_to_close.Reset();

  if (gpu_surface_hub_) {
    gpu_surface_hub_->Clear();
  }
  if (frame_pool_) {
    frame_pool_->Clear();
  }

  {
    std::lock_guard<std::mutex> lock(render_mutex_);
    gpu_surface_.reset();
    mf_srv_.Reset();
    mf_tex_.Reset();
    blit_rasterizer_.Reset();
    blit_sampler_.Reset();
    blit_ps_.Reset();
    blit_vs_.Reset();
    fallback_staging_tex_.Reset();
    fallback_render_tex_.Reset();
    if (dxgi_manager_ && dxgi_device_handle_ != nullptr) {
      dxgi_manager_->CloseDeviceHandle(dxgi_device_handle_);
      dxgi_device_handle_ = nullptr;
    }
    dxgi_manager_.Reset();
    d3d_context_.Reset();
    d3d_device_.Reset();
  }

  notify_.Reset();

  if (unregister_texture && texture_registrar_ != nullptr && texture_id_ >= 0) {
    const int64_t tid = texture_id_;
    texture_id_ = -1;
    // Keep TextureVariant alive until Flutter's raster thread finishes
    // unregistering the texture.
    auto variant_keepalive = std::move(texture_variant_);
    texture_registrar_->UnregisterTexture(
        tid, [variant = std::move(variant_keepalive)]() mutable {
          variant.reset();
        });
  } else {
    texture_id_ = -1;
    texture_variant_.reset();
  }
}

void MediaEnginePlayer::NotifyPlayingState(bool playing) {
  const bool prev = is_playing_.exchange(playing);
  if (prev != playing && on_playing_changed_ && texture_id_ >= 0) {
    on_playing_changed_(texture_id_, playing);
  }
}

void MediaEnginePlayer::Play() {
  if (disposed_.load()) return;
  ComPtr<IMFMediaEngine> engine;
  {
    std::lock_guard<std::mutex> lock(engine_mutex_);
    engine = media_engine_;
  }
  if (!engine) return;

  ended_emitted_.store(false);
  const double rate = playback_speed_.load();
  engine->SetDefaultPlaybackRate(rate);
  engine->SetPlaybackRate(rate);
  if (SUCCEEDED(engine->Play())) {
    NotifyPlayingState(true);
    WakeRenderThread(/*force_frame=*/true);
  }
}

void MediaEnginePlayer::Pause() {
  if (disposed_.load()) return;
  ComPtr<IMFMediaEngine> engine;
  {
    std::lock_guard<std::mutex> lock(engine_mutex_);
    engine = media_engine_;
  }
  if (!engine) return;

  NotifyPlayingState(false);
  engine->Pause();
  WakeRenderThread(/*force_frame=*/false);
}

void MediaEnginePlayer::SeekTo(int64_t position_ms) {
  if (disposed_.load()) return;
  ComPtr<IMFMediaEngine> engine;
  {
    std::lock_guard<std::mutex> lock(engine_mutex_);
    engine = media_engine_;
  }
  if (!engine) return;

  double target_sec = std::max(0.0, static_cast<double>(position_ms) / 1000.0);
  const double duration_sec = engine->GetDuration();
  if (std::isfinite(duration_sec) && duration_sec > 0.0) {
    target_sec = std::min(target_sec, duration_sec);
    if (target_sec < duration_sec - 0.05) {
      ended_emitted_.store(false);
    }
  } else {
    ended_emitted_.store(false);
  }
  engine->SetCurrentTime(target_sec);
  WakeRenderThread(/*force_frame=*/true);
}

void MediaEnginePlayer::SetVolume(double volume) {
  if (disposed_.load()) return;
  ComPtr<IMFMediaEngine> engine;
  {
    std::lock_guard<std::mutex> lock(engine_mutex_);
    engine = media_engine_;
  }
  if (!engine) return;

  const double clamped = std::clamp(volume, 0.0, 1.0);
  engine->SetVolume(clamped);
  engine->SetMuted(clamped <= 0.0001 ? TRUE : FALSE);
}

void MediaEnginePlayer::SetLooping(bool looping) {
  if (disposed_.load()) return;
  is_looping_.store(looping);
  ComPtr<IMFMediaEngine> engine;
  {
    std::lock_guard<std::mutex> lock(engine_mutex_);
    engine = media_engine_;
  }
  if (!engine) return;

  engine->SetLoop(looping ? TRUE : FALSE);
}

void MediaEnginePlayer::SetPlaybackSpeed(double speed) {
  if (disposed_.load()) return;
  const double clamped = std::clamp(speed, 0.0625, 8.0);
  playback_speed_.store(clamped);
  ComPtr<IMFMediaEngine> engine;
  {
    std::lock_guard<std::mutex> lock(engine_mutex_);
    engine = media_engine_;
  }
  if (!engine) return;

  engine->SetDefaultPlaybackRate(clamped);
  engine->SetPlaybackRate(clamped);
}

int64_t MediaEnginePlayer::GetPositionMs() {
  if (disposed_.load()) return 0;
  ComPtr<IMFMediaEngine> engine;
  {
    std::lock_guard<std::mutex> lock(engine_mutex_);
    engine = media_engine_;
  }
  if (!engine) return 0;

  const double sec = engine->GetCurrentTime();
  if (!std::isfinite(sec) || sec < 0.0) {
    return 0;
  }
  return static_cast<int64_t>(std::llround(sec * 1000.0));
}

std::vector<AudioTrackInfo> MediaEnginePlayer::GetAudioTracks() {
  std::vector<AudioTrackInfo> tracks;
  if (disposed_.load()) return tracks;

  ComPtr<IMFMediaEngineEx> engine_ex;
  {
    std::lock_guard<std::mutex> lock(engine_mutex_);
    engine_ex = media_engine_ex_;
  }
  if (!engine_ex) return tracks;

  DWORD stream_count = 0;
  if (FAILED(engine_ex->GetNumberOfStreams(&stream_count))) {
    return tracks;
  }

  for (DWORD i = 0; i < stream_count; ++i) {
    PROPVARIANT major_var;
    ::PropVariantInit(&major_var);
    const HRESULT major_hr =
        engine_ex->GetStreamAttribute(i, MF_MT_MAJOR_TYPE, &major_var);
    const bool is_audio =
        SUCCEEDED(major_hr) && major_var.vt == VT_CLSID &&
        major_var.puuid != nullptr && *major_var.puuid == MFMediaType_Audio;
    ::PropVariantClear(&major_var);
    if (!is_audio) {
      continue;
    }

    AudioTrackInfo info;
    info.id = std::to_string(i);

    BOOL selected = FALSE;
    if (SUCCEEDED(engine_ex->GetStreamSelection(i, &selected))) {
      info.is_selected = (selected != FALSE);
    }

    PROPVARIANT lang_var;
    ::PropVariantInit(&lang_var);
    if (SUCCEEDED(engine_ex->GetStreamAttribute(i, MF_SD_LANGUAGE, &lang_var)) &&
        lang_var.vt == VT_LPWSTR && lang_var.pwszVal != nullptr) {
      info.language = WideToUtf8(lang_var.pwszVal);
    }
    ::PropVariantClear(&lang_var);

    PROPVARIANT name_var;
    ::PropVariantInit(&name_var);
    if (SUCCEEDED(
            engine_ex->GetStreamAttribute(i, MF_SD_STREAM_NAME, &name_var)) &&
        name_var.vt == VT_LPWSTR && name_var.pwszVal != nullptr) {
      info.label = WideToUtf8(name_var.pwszVal);
    }
    ::PropVariantClear(&name_var);

    PROPVARIANT rate_var;
    ::PropVariantInit(&rate_var);
    if (SUCCEEDED(engine_ex->GetStreamAttribute(
            i, MF_MT_AUDIO_SAMPLES_PER_SECOND, &rate_var)) &&
        rate_var.vt == VT_UI4) {
      info.sample_rate = static_cast<int64_t>(rate_var.ulVal);
    }
    ::PropVariantClear(&rate_var);

    PROPVARIANT ch_var;
    ::PropVariantInit(&ch_var);
    if (SUCCEEDED(engine_ex->GetStreamAttribute(i, MF_MT_AUDIO_NUM_CHANNELS,
                                                &ch_var)) &&
        ch_var.vt == VT_UI4) {
      info.channel_count = static_cast<int64_t>(ch_var.ulVal);
    }
    ::PropVariantClear(&ch_var);

    PROPVARIANT bps_var;
    ::PropVariantInit(&bps_var);
    if (SUCCEEDED(engine_ex->GetStreamAttribute(
            i, MF_MT_AUDIO_AVG_BYTES_PER_SECOND, &bps_var)) &&
        bps_var.vt == VT_UI4) {
      info.bitrate = static_cast<int64_t>(bps_var.ulVal) * 8;
    }
    ::PropVariantClear(&bps_var);

    PROPVARIANT sub_var;
    ::PropVariantInit(&sub_var);
    if (SUCCEEDED(engine_ex->GetStreamAttribute(i, MF_MT_SUBTYPE, &sub_var)) &&
        sub_var.vt == VT_CLSID && sub_var.puuid != nullptr) {
      info.codec = AudioSubtypeToCodecName(*sub_var.puuid);
    }
    ::PropVariantClear(&sub_var);

    tracks.push_back(std::move(info));
  }

  return tracks;
}

bool MediaEnginePlayer::SelectAudioTrack(const std::string& track_id,
                                         std::string* error_out) {
  if (disposed_.load()) {
    if (error_out) *error_out = "Player has been disposed";
    return false;
  }

  ComPtr<IMFMediaEngineEx> engine_ex;
  {
    std::lock_guard<std::mutex> lock(engine_mutex_);
    engine_ex = media_engine_ex_;
  }
  if (!engine_ex) {
    if (error_out) *error_out = "IMFMediaEngineEx is not available";
    return false;
  }

  DWORD target_index = 0;
  try {
    size_t parsed = 0;
    const unsigned long val = std::stoul(track_id, &parsed, 10);
    if (parsed != track_id.size()) {
      if (error_out) *error_out = "Invalid audio track ID: " + track_id;
      return false;
    }
    target_index = static_cast<DWORD>(val);
  } catch (...) {
    if (error_out) *error_out = "Invalid audio track ID: " + track_id;
    return false;
  }

  DWORD stream_count = 0;
  if (FAILED(engine_ex->GetNumberOfStreams(&stream_count)) ||
      target_index >= stream_count) {
    if (error_out) *error_out = "Audio track index out of range: " + track_id;
    return false;
  }

  bool found_target_audio = false;
  for (DWORD i = 0; i < stream_count; ++i) {
    PROPVARIANT major_var;
    ::PropVariantInit(&major_var);
    const HRESULT major_hr =
        engine_ex->GetStreamAttribute(i, MF_MT_MAJOR_TYPE, &major_var);
    const bool is_audio =
        SUCCEEDED(major_hr) && major_var.vt == VT_CLSID &&
        major_var.puuid != nullptr && *major_var.puuid == MFMediaType_Audio;
    ::PropVariantClear(&major_var);
    if (!is_audio) continue;

    if (i == target_index) {
      found_target_audio = true;
    }
    engine_ex->SetStreamSelection(i, i == target_index ? TRUE : FALSE);
  }

  if (!found_target_audio) {
    if (error_out) *error_out = "Stream is not an audio track: " + track_id;
    return false;
  }

  const HRESULT hr = engine_ex->ApplyStreamSelections();
  if (FAILED(hr)) {
    if (error_out) {
      *error_out =
          "Failed to apply audio track selection (" + FormatHresultHex(hr) + ")";
    }
    return false;
  }
  return true;
}

int64_t MediaEnginePlayer::QueryVideoRotationDegrees(
    IMFMediaEngine* /*engine*/) {
  // IMFMediaEngine's internal DXVA/MFT pipeline automatically applies container
  // rotation metadata during TransferVideoFrame and reports post-rotation
  // dimensions from GetNativeVideoSize. Return 0 so Flutter does not rotate
  // twice.
  return 0;
}

bool MediaEnginePlayer::EnsureSharedGpuSurfacesLocked(DWORD width,
                                                      DWORD height) {
  if (width == 0 || height == 0 || !d3d_device_) {
    return false;
  }
  if (mf_tex_ && mf_srv_ && gpu_surface_ && gpu_surface_width_ == width &&
      gpu_surface_height_ == height) {
    return true;
  }

  mf_srv_.Reset();
  mf_tex_.Reset();
  gpu_surface_.reset();
  gpu_surface_width_ = 0;
  gpu_surface_height_ = 0;

  // 1. Private non-shared D3D11 surface for IMFMediaEngine::TransferVideoFrame.
  D3D11_TEXTURE2D_DESC mf_desc = {};
  mf_desc.Width = width;
  mf_desc.Height = height;
  mf_desc.MipLevels = 1;
  mf_desc.ArraySize = 1;
  mf_desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  mf_desc.SampleDesc.Count = 1;
  mf_desc.Usage = D3D11_USAGE_DEFAULT;
  mf_desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
  mf_desc.MiscFlags = 0;

  HRESULT hr = d3d_device_->CreateTexture2D(&mf_desc, nullptr, &mf_tex_);
  if (FAILED(hr) || !mf_tex_) {
    return false;
  }

  hr = d3d_device_->CreateShaderResourceView(mf_tex_.Get(), nullptr, &mf_srv_);
  if (FAILED(hr) || !mf_srv_) {
    mf_tex_.Reset();
    return false;
  }

  // 2. Persistent shared DXGI surface presented zero-copy to Flutter/ANGLE.
  D3D11_TEXTURE2D_DESC shared_desc = mf_desc;
  shared_desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED;

  auto surf = std::make_shared<SharedGpuSurface>();
  hr = d3d_device_->CreateTexture2D(&shared_desc, nullptr, &surf->texture);
  if (FAILED(hr) || !surf->texture) {
    mf_srv_.Reset();
    mf_tex_.Reset();
    return false;
  }
  hr = d3d_device_->CreateRenderTargetView(surf->texture.Get(), nullptr,
                                           &surf->rtv);
  if (FAILED(hr) || !surf->rtv) {
    mf_srv_.Reset();
    mf_tex_.Reset();
    return false;
  }

  ComPtr<IDXGIResource> dxgi_res;
  if (FAILED(surf->texture.As(&dxgi_res)) || !dxgi_res ||
      FAILED(dxgi_res->GetSharedHandle(&surf->shared_handle)) ||
      surf->shared_handle == nullptr) {
    mf_srv_.Reset();
    mf_tex_.Reset();
    return false;
  }

  surf->width = width;
  surf->height = height;
  gpu_surface_ = std::move(surf);
  gpu_surface_width_ = width;
  gpu_surface_height_ = height;
  return true;
}

void MediaEnginePlayer::BlitOpaqueToSharedSurfaceLocked(
    const SharedGpuSurface& dst) {
  D3D11_VIEWPORT vp = {};
  vp.TopLeftX = 0.0f;
  vp.TopLeftY = 0.0f;
  vp.Width = static_cast<FLOAT>(dst.width);
  vp.Height = static_cast<FLOAT>(dst.height);
  vp.MinDepth = 0.0f;
  vp.MaxDepth = 1.0f;

  ID3D11RenderTargetView* rtv = dst.rtv.Get();
  ID3D11ShaderResourceView* srv = mf_srv_.Get();
  ID3D11SamplerState* sampler = blit_sampler_.Get();

  d3d_context_->IASetInputLayout(nullptr);
  d3d_context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  d3d_context_->RSSetViewports(1, &vp);
  d3d_context_->RSSetScissorRects(0, nullptr);
  d3d_context_->RSSetState(blit_rasterizer_.Get());
  d3d_context_->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFU);
  d3d_context_->OMSetDepthStencilState(nullptr, 0);
  d3d_context_->OMSetRenderTargets(1, &rtv, nullptr);
  d3d_context_->VSSetShader(blit_vs_.Get(), nullptr, 0);
  d3d_context_->GSSetShader(nullptr, nullptr, 0);
  d3d_context_->HSSetShader(nullptr, nullptr, 0);
  d3d_context_->DSSetShader(nullptr, nullptr, 0);
  d3d_context_->PSSetShader(blit_ps_.Get(), nullptr, 0);
  d3d_context_->PSSetShaderResources(0, 1, &srv);
  d3d_context_->PSSetSamplers(0, 1, &sampler);
  d3d_context_->Draw(3, 0);

  // Explicitly unbind SRV and RTV so Media Foundation can write mf_tex_ on the
  // next frame without D3D11 resource hazard warnings.
  ID3D11ShaderResourceView* null_srv = nullptr;
  ID3D11RenderTargetView* null_rtv = nullptr;
  d3d_context_->PSSetShaderResources(0, 1, &null_srv);
  d3d_context_->OMSetRenderTargets(1, &null_rtv, nullptr);
}

bool MediaEnginePlayer::EnsureFallbackTargetsLocked(DWORD target_width,
                                                    DWORD target_height) {
  if (target_width == 0 || target_height == 0 || !d3d_device_) {
    return false;
  }
  if (fallback_render_tex_ && fallback_staging_tex_ &&
      fallback_width_ == target_width && fallback_height_ == target_height) {
    return true;
  }

  fallback_render_tex_.Reset();
  fallback_staging_tex_.Reset();
  fallback_width_ = 0;
  fallback_height_ = 0;

  D3D11_TEXTURE2D_DESC rt_desc = {};
  rt_desc.Width = target_width;
  rt_desc.Height = target_height;
  rt_desc.MipLevels = 1;
  rt_desc.ArraySize = 1;
  rt_desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  rt_desc.SampleDesc.Count = 1;
  rt_desc.Usage = D3D11_USAGE_DEFAULT;
  rt_desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

  HRESULT hr =
      d3d_device_->CreateTexture2D(&rt_desc, nullptr, &fallback_render_tex_);
  if (FAILED(hr) || !fallback_render_tex_) {
    return false;
  }

  D3D11_TEXTURE2D_DESC st_desc = rt_desc;
  st_desc.Usage = D3D11_USAGE_STAGING;
  st_desc.BindFlags = 0;
  st_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

  hr = d3d_device_->CreateTexture2D(&st_desc, nullptr, &fallback_staging_tex_);
  if (FAILED(hr) || !fallback_staging_tex_) {
    fallback_render_tex_.Reset();
    return false;
  }

  fallback_width_ = target_width;
  fallback_height_ = target_height;
  return true;
}

bool MediaEnginePlayer::TransferVideoFrameLocked() {
  if (disposed_.load() || !d3d_context_) {
    return false;
  }
  ComPtr<IMFMediaEngine> engine;
  {
    std::lock_guard<std::mutex> lock(engine_mutex_);
    engine = media_engine_;
  }
  if (!engine || !engine->HasVideo()) {
    return false;
  }

  LONGLONG pts = 0;
  if (engine->OnVideoStreamTick(&pts) != S_OK) {
    return false;
  }

  DWORD native_w = 0;
  DWORD native_h = 0;
  if (FAILED(engine->GetNativeVideoSize(&native_w, &native_h)) ||
      native_w == 0 || native_h == 0) {
    return false;
  }

  if (use_gpu_surface_) {
    if (!EnsureSharedGpuSurfacesLocked(native_w, native_h)) {
      return false;
    }

    RECT dst_rect = {0, 0, static_cast<LONG>(native_w),
                     static_cast<LONG>(native_h)};
    MFARGB border_color = {0, 0, 0, 255};
    HRESULT hr = engine->TransferVideoFrame(mf_tex_.Get(), nullptr, &dst_rect,
                                            &border_color);
    if (FAILED(hr)) {
      return false;
    }

    {
      ScopedDxgiDeviceLock dev_lock(dxgi_manager_.Get(), dxgi_device_handle_);
      BlitOpaqueToSharedSurfaceLocked(*gpu_surface_);
      d3d_context_->Flush();
    }

    gpu_surface_hub_->Publish(gpu_surface_);
    if (texture_registrar_ != nullptr && texture_id_ >= 0 &&
        !disposed_.load()) {
      texture_registrar_->MarkTextureFrameAvailable(texture_id_);
    }
    return true;
  }

  // Software pixel-buffer fallback (WARP / non-shared adapters).
  DWORD target_w = native_w;
  DWORD target_h = native_h;
  const DWORD max_edge = std::max(native_w, native_h);
  if (max_edge > kMaxFallbackRenderEdge) {
    const double scale = static_cast<double>(kMaxFallbackRenderEdge) /
                         static_cast<double>(max_edge);
    target_w = std::max<DWORD>(
        2, static_cast<DWORD>(std::llround(native_w * scale)) & ~1u);
    target_h = std::max<DWORD>(
        2, static_cast<DWORD>(std::llround(native_h * scale)) & ~1u);
  }

  if (!EnsureFallbackTargetsLocked(target_w, target_h)) {
    return false;
  }

  RECT dst_rect = {0, 0, static_cast<LONG>(target_w),
                   static_cast<LONG>(target_h)};
  MFARGB border_color = {0, 0, 0, 255};
  HRESULT hr = engine->TransferVideoFrame(fallback_render_tex_.Get(), nullptr,
                                          &dst_rect, &border_color);
  if (FAILED(hr)) {
    return false;
  }

  {
    ScopedDxgiDeviceLock dev_lock(dxgi_manager_.Get(), dxgi_device_handle_);
    d3d_context_->CopyResource(fallback_staging_tex_.Get(),
                               fallback_render_tex_.Get());

    D3D11_MAPPED_SUBRESOURCE mapped = {};
    hr = d3d_context_->Map(fallback_staging_tex_.Get(), 0, D3D11_MAP_READ, 0,
                           &mapped);
    if (FAILED(hr) || mapped.pData == nullptr) {
      return false;
    }

    auto frame = frame_pool_->Acquire(target_w, target_h);
    const auto* src_base = static_cast<const uint8_t*>(mapped.pData);
    uint8_t* dst_base = frame->rgba.data();
    const size_t dst_stride = static_cast<size_t>(target_w) * 4;
    for (DWORD y = 0; y < target_h; ++y) {
      const uint8_t* src_row =
          src_base + static_cast<size_t>(y) * mapped.RowPitch;
      uint8_t* dst_row = dst_base + static_cast<size_t>(y) * dst_stride;
      ConvertBgraRowToOpaqueRgba(src_row, dst_row, target_w);
    }

    d3d_context_->Unmap(fallback_staging_tex_.Get(), 0);
    frame_pool_->Publish(std::move(frame));
  }

  if (texture_registrar_ != nullptr && texture_id_ >= 0 && !disposed_.load()) {
    texture_registrar_->MarkTextureFrameAvailable(texture_id_);
  }
  return true;
}

void MediaEnginePlayer::StartRenderThread() {
  stop_thread_.store(false);
  wake_event_ = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
  pace_timer_ = ::CreateWaitableTimerExW(
      nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
      TIMER_ALL_ACCESS);
  if (pace_timer_ == nullptr) {
    pace_timer_ = ::CreateWaitableTimerW(nullptr, FALSE, nullptr);
  }
  render_thread_ = std::thread([this]() { RenderThreadMain(); });
}

void MediaEnginePlayer::StopRenderThread() {
  stop_thread_.store(true);
  if (wake_event_ != nullptr) {
    ::SetEvent(wake_event_);
  }
  if (render_thread_.joinable()) {
    render_thread_.join();
  }
  if (pace_timer_ != nullptr) {
    ::CloseHandle(pace_timer_);
    pace_timer_ = nullptr;
  }
  if (wake_event_ != nullptr) {
    ::CloseHandle(wake_event_);
    wake_event_ = nullptr;
  }
}

void MediaEnginePlayer::WakeRenderThread(bool force_frame) {
  if (force_frame) {
    force_frame_requested_.store(true);
  }
  if (wake_event_ != nullptr) {
    ::SetEvent(wake_event_);
  }
}

void MediaEnginePlayer::RenderThreadMain() {
  const HRESULT co_hr = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  HANDLE wait_handles[2] = {wake_event_, pace_timer_};

  while (!stop_thread_.load()) {
    const bool playing = is_playing_.load();
    const bool forced = force_frame_requested_.exchange(false);

    if (playing || forced) {
      {
        std::lock_guard<std::mutex> lock(render_mutex_);
        TransferVideoFrameLocked();
      }
      if (playing) {
        if (pace_timer_ != nullptr) {
          LARGE_INTEGER due = {};
          due.QuadPart = kPlayingPollInterval100Ns;
          ::SetWaitableTimer(pace_timer_, &due, 0, nullptr, nullptr, FALSE);
          ::WaitForMultipleObjects(2, wait_handles, FALSE, INFINITE);
        } else {
          ::WaitForSingleObject(wake_event_, 4);
        }
      } else {
        if (pace_timer_ != nullptr) {
          LARGE_INTEGER due = {};
          due.QuadPart = kPausedSettleInterval100Ns;
          ::SetWaitableTimer(pace_timer_, &due, 0, nullptr, nullptr, FALSE);
          ::WaitForMultipleObjects(2, wait_handles, FALSE, INFINITE);
        } else {
          ::WaitForSingleObject(wake_event_, 30);
        }
        if (!stop_thread_.load() && !is_playing_.load()) {
          std::lock_guard<std::mutex> lock(render_mutex_);
          TransferVideoFrameLocked();
        }
      }
    } else {
      if (pace_timer_ != nullptr) {
        ::CancelWaitableTimer(pace_timer_);
      }
      ::WaitForSingleObject(wake_event_, INFINITE);
    }
  }

  if (SUCCEEDED(co_hr)) {
    ::CoUninitialize();
  }
}

void MediaEnginePlayer::MaybeEmitInitialized() {
  if (disposed_.load() || initialized_emitted_.load()) {
    return;
  }

  ComPtr<IMFMediaEngine> engine;
  {
    std::lock_guard<std::mutex> lock(engine_mutex_);
    engine = media_engine_;
  }
  if (!engine) return;

  DWORD width = 0;
  DWORD height = 0;
  if (engine->HasVideo()) {
    engine->GetNativeVideoSize(&width, &height);
  }
  const double duration_sec = engine->GetDuration();
  const int64_t duration_ms =
      (std::isfinite(duration_sec) && duration_sec > 0.0)
          ? static_cast<int64_t>(std::llround(duration_sec * 1000.0))
          : 0;
  const int64_t rotation = QueryVideoRotationDegrees(engine.Get());

  if (initialized_emitted_.exchange(true)) {
    return;
  }

  flutter::EncodableMap extra;
  extra[flutter::EncodableValue("width")] =
      flutter::EncodableValue(static_cast<int64_t>(width));
  extra[flutter::EncodableValue("height")] =
      flutter::EncodableValue(static_cast<int64_t>(height));
  extra[flutter::EncodableValue("durationMs")] =
      flutter::EncodableValue(duration_ms);
  extra[flutter::EncodableValue("rotationCorrection")] =
      flutter::EncodableValue(rotation);
  emit_event_(texture_id_, "initialized", std::move(extra));
}

void MediaEnginePlayer::EmitBufferedRanges(bool force) {
  if (disposed_.load()) return;
  const ULONGLONG now = ::GetTickCount64();
  {
    std::lock_guard<std::mutex> lock(buffered_mutex_);
    if (!force &&
        (now - last_buffered_emit_tick_) < kBufferedEmitMinIntervalMs) {
      return;
    }
  }

  ComPtr<IMFMediaEngine> engine;
  {
    std::lock_guard<std::mutex> lock(engine_mutex_);
    engine = media_engine_;
  }
  if (!engine) return;

  ComPtr<IMFMediaTimeRange> ranges;
  if (FAILED(engine->GetBuffered(&ranges)) || !ranges) {
    return;
  }
  const DWORD count = ranges->GetLength();
  std::vector<std::pair<int64_t, int64_t>> current;
  current.reserve(count);
  for (DWORD i = 0; i < count; ++i) {
    double start_sec = 0.0;
    double end_sec = 0.0;
    if (SUCCEEDED(ranges->GetStart(i, &start_sec)) &&
        SUCCEEDED(ranges->GetEnd(i, &end_sec)) &&
        std::isfinite(start_sec) && std::isfinite(end_sec)) {
      const int64_t s_ms = std::max<int64_t>(
          0, static_cast<int64_t>(std::llround(start_sec * 1000.0)));
      const int64_t e_ms = std::max<int64_t>(
          s_ms, static_cast<int64_t>(std::llround(end_sec * 1000.0)));
      current.emplace_back(s_ms, e_ms);
    }
  }

  {
    std::lock_guard<std::mutex> lock(buffered_mutex_);
    last_buffered_emit_tick_ = now;
    if (current == last_buffered_) {
      return;
    }
    last_buffered_ = current;
  }

  flutter::EncodableList list;
  list.reserve(current.size());
  for (const auto& pair : current) {
    flutter::EncodableList range;
    range.push_back(flutter::EncodableValue(pair.first));
    range.push_back(flutter::EncodableValue(pair.second));
    list.push_back(flutter::EncodableValue(std::move(range)));
  }

  flutter::EncodableMap extra;
  extra[flutter::EncodableValue("buffered")] =
      flutter::EncodableValue(std::move(list));
  emit_event_(texture_id_, "bufferingUpdate", std::move(extra));
}

void MediaEnginePlayer::OnMediaEngineEvent(DWORD event,
                                           DWORD_PTR /*param1*/,
                                           DWORD param2) {
  if (disposed_.load()) return;

  switch (event) {
    case MF_MEDIA_ENGINE_EVENT_LOADEDMETADATA: {
      ComPtr<IMFMediaEngine> engine;
      {
        std::lock_guard<std::mutex> lock(engine_mutex_);
        engine = media_engine_;
      }
      if (engine) {
        DWORD w = 0;
        DWORD h = 0;
        if (!engine->HasVideo() ||
            (SUCCEEDED(engine->GetNativeVideoSize(&w, &h)) && w > 0 && h > 0)) {
          MaybeEmitInitialized();
        }
      }
      WakeRenderThread(/*force_frame=*/true);
      break;
    }

    case MF_MEDIA_ENGINE_EVENT_LOADEDDATA:
    case MF_MEDIA_ENGINE_EVENT_CANPLAY:
    case MF_MEDIA_ENGINE_EVENT_CANPLAYTHROUGH:
      MaybeEmitInitialized();
      emit_event_(texture_id_, "bufferingEnd", {});
      EmitBufferedRanges(/*force=*/true);
      WakeRenderThread(/*force_frame=*/true);
      break;

    case MF_MEDIA_ENGINE_EVENT_FIRSTFRAMEREADY:
    case MF_MEDIA_ENGINE_EVENT_SEEKED:
      WakeRenderThread(/*force_frame=*/true);
      EmitBufferedRanges(/*force=*/false);
      break;

    case MF_MEDIA_ENGINE_EVENT_WAITING:
      emit_event_(texture_id_, "bufferingStart", {});
      break;

    case MF_MEDIA_ENGINE_EVENT_PLAYING:
      MaybeEmitInitialized();
      NotifyPlayingState(true);
      ended_emitted_.store(false);
      emit_event_(texture_id_, "bufferingEnd", {});
      {
        flutter::EncodableMap extra;
        extra[flutter::EncodableValue("isPlaying")] =
            flutter::EncodableValue(true);
        emit_event_(texture_id_, "isPlayingStateUpdate", std::move(extra));
      }
      WakeRenderThread(/*force_frame=*/true);
      break;

    case MF_MEDIA_ENGINE_EVENT_PAUSE:
      NotifyPlayingState(false);
      {
        flutter::EncodableMap extra;
        extra[flutter::EncodableValue("isPlaying")] =
            flutter::EncodableValue(false);
        emit_event_(texture_id_, "isPlayingStateUpdate", std::move(extra));
      }
      WakeRenderThread(/*force_frame=*/false);
      break;

    case MF_MEDIA_ENGINE_EVENT_ENDED:
      if (!is_looping_.load()) {
        NotifyPlayingState(false);
        if (!ended_emitted_.exchange(true)) {
          emit_event_(texture_id_, "completed", {});
        }
      }
      break;

    case MF_MEDIA_ENGINE_EVENT_PROGRESS:
      EmitBufferedRanges(/*force=*/false);
      break;

    case MF_MEDIA_ENGINE_EVENT_ERROR: {
      NotifyPlayingState(false);
      std::string code = "MEDIA_ERR_UNKNOWN";
      std::string message = "Windows Media Foundation playback error";
      ComPtr<IMFMediaEngine> engine;
      {
        std::lock_guard<std::mutex> lock(engine_mutex_);
        engine = media_engine_;
      }
      if (engine) {
        ComPtr<IMFMediaError> err;
        if (SUCCEEDED(engine->GetError(&err)) && err) {
          const USHORT err_code = err->GetErrorCode();
          const HRESULT ext_hr = err->GetExtendedErrorCode();
          const HRESULT detail_hr =
              FAILED(ext_hr) ? ext_hr : static_cast<HRESULT>(param2);
          switch (err_code) {
            case MF_MEDIA_ENGINE_ERR_ABORTED:
              code = "MEDIA_ERR_ABORTED";
              message = "Video playback was aborted (" +
                        FormatHresultHex(detail_hr) + ")";
              break;
            case MF_MEDIA_ENGINE_ERR_NETWORK:
              code = "MEDIA_ERR_NETWORK";
              message = "Network error while loading video (" +
                        FormatHresultHex(detail_hr) + ")";
              break;
            case MF_MEDIA_ENGINE_ERR_DECODE:
              code = "MEDIA_ERR_DECODE";
              message = "Video codec decode error (" +
                        FormatHresultHex(detail_hr) + ")";
              break;
            case MF_MEDIA_ENGINE_ERR_SRC_NOT_SUPPORTED:
              code = "MEDIA_ERR_SRC_NOT_SUPPORTED";
              message = "Video format or codec is not supported (" +
                        FormatHresultHex(detail_hr) + ")";
              break;
            default:
              message = "Media playback error (" +
                        FormatHresultHex(detail_hr) + ")";
              break;
          }
        }
      }
      flutter::EncodableMap extra;
      extra[flutter::EncodableValue("code")] = flutter::EncodableValue(code);
      extra[flutter::EncodableValue("message")] =
          flutter::EncodableValue(message);
      emit_event_(texture_id_, "error", std::move(extra));
      break;
    }

    default:
      break;
  }
}

}  // namespace fluent_video_player
