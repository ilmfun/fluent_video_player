// Copyright (c) 2026 CHERRY SOFTWARES LLC.
// Licensed under the MIT License. See LICENSE in the project root.

#include "fluent_video_player_plugin.h"

#include <mfapi.h>

#include <flutter/standard_method_codec.h>

#include <algorithm>
#include <utility>
#include <vector>

namespace fluent_video_player {

namespace {

constexpr char kMethodChannelName[] = "org.gilos.fluent_video_player/methods";
constexpr wchar_t kMessageWindowClassName[] =
    L"FluentVideoPlayerMessageWindowClass";
constexpr UINT kWmDrainUiTasks = WM_APP + 1;

std::wstring Utf8ToWide(const std::string& utf8) {
  if (utf8.empty()) {
    return L"";
  }
  const int wlen = ::MultiByteToWideChar(
      CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
  if (wlen <= 0) {
    return L"";
  }
  std::wstring out(static_cast<size_t>(wlen), L'\0');
  ::MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()),
                        out.data(), wlen);
  return out;
}

std::wstring ResolveExecutableDirectory() {
  std::vector<wchar_t> buf(MAX_PATH, L'\0');
  DWORD len = 0;
  for (;;) {
    len = ::GetModuleFileNameW(nullptr, buf.data(),
                               static_cast<DWORD>(buf.size()));
    if (len == 0) return L"";
    if (len < buf.size() - 1) break;
    if (buf.size() >= 32768) return L"";
    buf.resize(buf.size() * 2, L'\0');
  }
  std::wstring path(buf.data(), len);
  const size_t sep = path.find_last_of(L"\\/");
  if (sep == std::wstring::npos) {
    return L"";
  }
  return path.substr(0, sep);
}

int64_t ReadInt64Arg(const flutter::EncodableMap& map,
                     const char* key,
                     int64_t fallback = 0) {
  auto it = map.find(flutter::EncodableValue(key));
  if (it == map.end()) return fallback;
  if (const auto* v64 = std::get_if<int64_t>(&it->second)) return *v64;
  if (const auto* v32 = std::get_if<int32_t>(&it->second)) {
    return static_cast<int64_t>(*v32);
  }
  return fallback;
}

double ReadDoubleArg(const flutter::EncodableMap& map,
                     const char* key,
                     double fallback = 0.0) {
  auto it = map.find(flutter::EncodableValue(key));
  if (it == map.end()) return fallback;
  if (const auto* vd = std::get_if<double>(&it->second)) return *vd;
  if (const auto* v64 = std::get_if<int64_t>(&it->second)) {
    return static_cast<double>(*v64);
  }
  if (const auto* v32 = std::get_if<int32_t>(&it->second)) {
    return static_cast<double>(*v32);
  }
  return fallback;
}

bool ReadBoolArg(const flutter::EncodableMap& map,
                 const char* key,
                 bool fallback = false) {
  auto it = map.find(flutter::EncodableValue(key));
  if (it == map.end()) return fallback;
  if (const auto* vb = std::get_if<bool>(&it->second)) return *vb;
  return fallback;
}

std::string ReadStringArg(const flutter::EncodableMap& map,
                          const char* key,
                          const std::string& fallback = "") {
  auto it = map.find(flutter::EncodableValue(key));
  if (it == map.end()) return fallback;
  if (const auto* vs = std::get_if<std::string>(&it->second)) return *vs;
  return fallback;
}

WinHttpByteStream::HeaderList ReadHeadersArg(const flutter::EncodableMap& map) {
  WinHttpByteStream::HeaderList headers;
  auto it = map.find(flutter::EncodableValue("httpHeaders"));
  if (it == map.end()) return headers;
  const auto* hdr_map = std::get_if<flutter::EncodableMap>(&it->second);
  if (hdr_map == nullptr) return headers;
  for (const auto& entry : *hdr_map) {
    const auto* k = std::get_if<std::string>(&entry.first);
    const auto* v = std::get_if<std::string>(&entry.second);
    if (k != nullptr && v != nullptr && !k->empty()) {
      headers.emplace_back(Utf8ToWide(*k), Utf8ToWide(*v));
    }
  }
  return headers;
}

}  // namespace

// static
void FluentVideoPlayerPlugin::RegisterWithRegistrar(
    flutter::PluginRegistrarWindows* registrar) {
  IDXGIAdapter* adapter = nullptr;
  registrar->GetGraphicsAdapter(&adapter);
  auto plugin = std::make_unique<FluentVideoPlayerPlugin>(
      registrar->messenger(), registrar->texture_registrar(), adapter);
  if (adapter != nullptr) {
    adapter->Release();
  }
  auto* plugin_raw = plugin.get();
  auto alive_token = plugin->alive_token();
  registrar->RegisterTopLevelWindowProcDelegate(
      [plugin_raw, alive_token = std::move(alive_token)](
          HWND hwnd, UINT message, WPARAM wparam,
          LPARAM lparam) -> std::optional<LRESULT> {
        if (!alive_token || !alive_token->load(std::memory_order_acquire)) {
          return std::nullopt;
        }
        return plugin_raw->HandleWindowMessage(hwnd, message, wparam, lparam);
      });
  registrar->AddPlugin(std::move(plugin));
}

FluentVideoPlayerPlugin::FluentVideoPlayerPlugin(
    flutter::BinaryMessenger* messenger,
    flutter::TextureRegistrar* texture_registrar,
    IDXGIAdapter* graphics_adapter)
    : texture_registrar_(texture_registrar),
      graphics_adapter_(graphics_adapter) {
  if (graphics_adapter_ != nullptr) {
    graphics_adapter_->AddRef();
  }

  if (SUCCEEDED(::MFStartup(MF_VERSION, MFSTARTUP_FULL))) {
    mf_started_ = true;
  }

  CreateMessageWindow();

  if (messenger != nullptr) {
    channel_ = std::make_unique<flutter::MethodChannel<flutter::EncodableValue>>(
        messenger, kMethodChannelName,
        &flutter::StandardMethodCodec::GetInstance());
    channel_->SetMethodCallHandler(
        [this](const flutter::MethodCall<flutter::EncodableValue>& call,
               std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>>
                   result) { HandleMethodCall(call, std::move(result)); });
  }
}

std::optional<LRESULT> FluentVideoPlayerPlugin::HandleWindowMessage(
    HWND /*hwnd*/,
    UINT message,
    WPARAM /*wparam*/,
    LPARAM /*lparam*/) {
  if (message == WM_DESTROY) {
    ShutdownPlayersAndWindow();
  }
  // Always pass WM_DESTROY through to Flutter and other plugins.
  return std::nullopt;
}

void FluentVideoPlayerPlugin::ShutdownPlayersAndWindow() {
  if (shutting_down_.exchange(true)) {
    return;
  }

  {
    std::lock_guard<std::mutex> lock(ui_tasks_mutex_);
    ui_detached_ = true;
    ui_tasks_.clear();
  }

  // Destroy the hidden message window before tearing down Media Foundation
  // players so STA message pumping inside IMFMediaEngine::Shutdown() can
  // never re-enter DrainUiTasks() after teardown starts.
  DestroyMessageWindow();

  // Stop and join all background MediaEnginePlayer render threads and shut down
  // IMFMediaEngine instances before FlutterDesktopViewControllerDestroy tears
  // down BinaryMessenger and TextureRegistrar. Skip UnregisterTexture() since
  // the host view/engine is shutting down.
  DisposeAllPlayers(/*unregister_textures=*/false);

  if (display_sleep_prevented_) {
    ::SetThreadExecutionState(ES_CONTINUOUS);
    display_sleep_prevented_ = false;
  }
}

FluentVideoPlayerPlugin::~FluentVideoPlayerPlugin() {
  if (alive_token_) {
    alive_token_->store(false, std::memory_order_release);
  }

  // Idempotent fallback if the host tears down FlutterDesktopViewController
  // directly without dispatching WM_DESTROY through HandleTopLevelWindowProc.
  ShutdownPlayersAndWindow();

  // During FlutterWindowsEngine shutdown (FlutterDesktopViewControllerDestroy),
  // the engine has already torn down its BinaryMessenger before destroying
  // registered plugins. Do not call SetMethodCallHandler(nullptr) or
  // UnregisterTopLevelWindowProcDelegate() from the plugin destructor.
  channel_.reset();

  if (graphics_adapter_ != nullptr) {
    graphics_adapter_->Release();
    graphics_adapter_ = nullptr;
  }

  if (mf_started_) {
    ::MFShutdown();
    mf_started_ = false;
  }
}

void FluentVideoPlayerPlugin::CreateMessageWindow() {
  HINSTANCE hinst = ::GetModuleHandleW(nullptr);
  WNDCLASSEXW wc = {};
  wc.cbSize = sizeof(WNDCLASSEXW);
  wc.lpfnWndProc = &FluentVideoPlayerPlugin::MessageWndProc;
  wc.hInstance = hinst;
  wc.lpszClassName = kMessageWindowClassName;
  ::RegisterClassExW(&wc);

  msg_hwnd_ = ::CreateWindowExW(0, kMessageWindowClassName, L"", 0, 0, 0, 0, 0,
                                HWND_MESSAGE, nullptr, hinst, this);
}

void FluentVideoPlayerPlugin::DestroyMessageWindow() {
  if (msg_hwnd_ != nullptr) {
    ::SetWindowLongPtrW(msg_hwnd_, GWLP_USERDATA, 0);
    ::DestroyWindow(msg_hwnd_);
    msg_hwnd_ = nullptr;
  }
}

void FluentVideoPlayerPlugin::PostToUiThread(std::function<void()> task) {
  if (!task) return;
  HWND target_hwnd = nullptr;
  {
    std::lock_guard<std::mutex> lock(ui_tasks_mutex_);
    if (ui_detached_ || msg_hwnd_ == nullptr) {
      return;
    }
    ui_tasks_.push_back(std::move(task));
    target_hwnd = msg_hwnd_;
  }
  ::PostMessageW(target_hwnd, kWmDrainUiTasks, 0, 0);
}

void FluentVideoPlayerPlugin::DrainUiTasks() {
  std::deque<std::function<void()>> batch;
  {
    std::lock_guard<std::mutex> lock(ui_tasks_mutex_);
    if (ui_detached_) {
      ui_tasks_.clear();
      return;
    }
    batch.swap(ui_tasks_);
  }
  for (auto& fn : batch) {
    if (fn) {
      fn();
    }
  }
}

// static
LRESULT CALLBACK FluentVideoPlayerPlugin::MessageWndProc(HWND hwnd,
                                                         UINT msg,
                                                         WPARAM wparam,
                                                         LPARAM lparam) {
  if (msg == WM_NCCREATE) {
    const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lparam);
    if (cs != nullptr && cs->lpCreateParams != nullptr) {
      ::SetWindowLongPtrW(hwnd, GWLP_USERDATA,
                          reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
    }
    return TRUE;
  }

  auto* self = reinterpret_cast<FluentVideoPlayerPlugin*>(
      ::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  if (self != nullptr && msg == kWmDrainUiTasks) {
    self->DrainUiTasks();
    return 0;
  }
  return ::DefWindowProcW(hwnd, msg, wparam, lparam);
}

void FluentVideoPlayerPlugin::DisposeAllPlayers(bool unregister_textures) {
  std::unordered_map<int64_t, std::shared_ptr<MediaEnginePlayer>> local;
  {
    std::lock_guard<std::mutex> lock(players_mutex_);
    local.swap(players_);
  }
  for (auto& kv : local) {
    if (kv.second) {
      kv.second->Dispose(unregister_textures);
    }
  }
  UpdateDisplaySleepLockOnUiThread();
}

void FluentVideoPlayerPlugin::UpdateDisplaySleepLockOnUiThread() {
  bool should_prevent = false;
  {
    std::lock_guard<std::mutex> lock(players_mutex_);
    for (const auto& kv : players_) {
      if (kv.second && kv.second->is_playing() &&
          kv.second->prevents_display_sleep()) {
        should_prevent = true;
        break;
      }
    }
  }

  if (should_prevent && !display_sleep_prevented_) {
    ::SetThreadExecutionState(ES_CONTINUOUS | ES_DISPLAY_REQUIRED |
                              ES_SYSTEM_REQUIRED);
    display_sleep_prevented_ = true;
  } else if (!should_prevent && display_sleep_prevented_) {
    ::SetThreadExecutionState(ES_CONTINUOUS);
    display_sleep_prevented_ = false;
  }
}

void FluentVideoPlayerPlugin::EmitEventOnUiThread(
    int64_t player_id,
    const std::string& event_name,
    flutter::EncodableMap payload) {
  if (player_id < 0) return;
  payload[flutter::EncodableValue("playerId")] =
      flutter::EncodableValue(player_id);
  payload[flutter::EncodableValue("event")] =
      flutter::EncodableValue(event_name);

  PostToUiThread([this, data = std::move(payload)]() mutable {
    if (!channel_) return;
    channel_->InvokeMethod(
        "onVideoEvent",
        std::make_unique<flutter::EncodableValue>(std::move(data)));
  });
}

void FluentVideoPlayerPlugin::HandleMethodCall(
    const flutter::MethodCall<flutter::EncodableValue>& call,
    std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result) {
  const std::string& method = call.method_name();

  if (shutting_down_.load()) {
    if (method == "create") {
      result->Error("PLUGIN_SHUTDOWN", "Video player plugin is shutting down");
    } else if (method == "getPosition") {
      result->Success(flutter::EncodableValue(static_cast<int64_t>(0)));
    } else if (method == "getAudioTracks") {
      result->Success(flutter::EncodableValue(flutter::EncodableList()));
    } else {
      result->Success(flutter::EncodableValue());
    }
    return;
  }

  if (method == "init") {
    DisposeAllPlayers();
    result->Success(flutter::EncodableValue());
    return;
  }

  if (method == "setMixWithOthers" || method == "setAllowBackgroundPlayback") {
    // Windows WASAPI shared mode natively mixes audio streams, and
    // VideoPlayerController handles app-lifecycle pausing in Dart.
    result->Success(flutter::EncodableValue());
    return;
  }

  const auto* args = std::get_if<flutter::EncodableMap>(call.arguments());

  if (method == "create") {
    if (args == nullptr) {
      result->Error("INVALID_ARGS", "Missing arguments for create");
      return;
    }
    if (!mf_started_) {
      if (SUCCEEDED(::MFStartup(MF_VERSION, MFSTARTUP_FULL))) {
        mf_started_ = true;
      } else {
        result->Error("MF_INIT_FAILED",
                      "Windows Media Foundation failed to initialize");
        return;
      }
    }

    const std::string source_type = ReadStringArg(*args, "sourceType");
    MediaSourceSpec spec;

    if (source_type == "asset") {
      const std::string asset = ReadStringArg(*args, "asset");
      const std::string pkg = ReadStringArg(*args, "package");
      const std::wstring exe_dir = ResolveExecutableDirectory();
      if (exe_dir.empty() || asset.empty()) {
        result->Error("ASSET_NOT_FOUND", "Unable to resolve video asset path");
        return;
      }
      std::string rel = "data/flutter_assets/";
      if (!pkg.empty()) {
        rel += "packages/" + pkg + "/";
      }
      rel += asset;
      std::wstring full_path = exe_dir + L"\\" + Utf8ToWide(rel);
      std::replace(full_path.begin(), full_path.end(), L'/', L'\\');
      spec.is_local_file = true;
      spec.source = std::move(full_path);
    } else if (source_type == "file") {
      const std::string path = ReadStringArg(*args, "filePath");
      const std::string fallback_uri = ReadStringArg(*args, "uri");
      const std::string raw = !path.empty() ? path : fallback_uri;
      if (raw.empty()) {
        result->Error("INVALID_URI", "Video file path cannot be empty");
        return;
      }
      spec.is_local_file = true;
      spec.source = Utf8ToWide(raw);
    } else if (source_type == "network") {
      const std::string uri = ReadStringArg(*args, "uri");
      if (uri.empty()) {
        result->Error("INVALID_URI", "Video URL cannot be empty");
        return;
      }
      spec.is_local_file = false;
      spec.source = Utf8ToWide(uri);
      spec.http_headers = ReadHeadersArg(*args);
    } else {
      result->Error("UNSUPPORTED_SOURCE",
                    "Unsupported video source type on Windows: " + source_type);
      return;
    }

    const bool prevents_sleep =
        ReadBoolArg(*args, "preventsDisplaySleep", true);

    auto player = std::make_shared<MediaEnginePlayer>(
        texture_registrar_, graphics_adapter_,
        [this](int64_t pid, const std::string& evt,
               flutter::EncodableMap data) {
          EmitEventOnUiThread(pid, evt, std::move(data));
        },
        [this](int64_t /*pid*/, bool /*playing*/) {
          PostToUiThread([this]() { UpdateDisplaySleepLockOnUiThread(); });
        });
    player->SetPreventsDisplaySleep(prevents_sleep);

    std::string err_code;
    std::string err_msg;
    if (!player->Initialize(spec, &err_code, &err_msg)) {
      player->Dispose();
      result->Error(err_code.empty() ? "CREATE_FAILED" : err_code,
                    err_msg.empty() ? "Failed to create video player"
                                    : err_msg);
      return;
    }

    const int64_t player_id = player->texture_id();
    {
      std::lock_guard<std::mutex> lock(players_mutex_);
      players_[player_id] = std::move(player);
    }
    result->Success(flutter::EncodableValue(player_id));
    return;
  }

  if (args == nullptr) {
    result->Error("INVALID_ARGS", "Missing playerId argument");
    return;
  }

  const int64_t player_id = ReadInt64Arg(*args, "playerId", -1);
  if (method == "dispose") {
    std::shared_ptr<MediaEnginePlayer> player;
    {
      std::lock_guard<std::mutex> lock(players_mutex_);
      auto it = players_.find(player_id);
      if (it != players_.end()) {
        player = std::move(it->second);
        players_.erase(it);
      }
    }
    if (player) {
      player->Dispose();
    }
    UpdateDisplaySleepLockOnUiThread();
    result->Success(flutter::EncodableValue());
    return;
  }

  std::shared_ptr<MediaEnginePlayer> player;
  {
    std::lock_guard<std::mutex> lock(players_mutex_);
    auto it = players_.find(player_id);
    if (it != players_.end()) {
      player = it->second;
    }
  }
  if (!player) {
    if (method == "getPosition") {
      result->Success(flutter::EncodableValue(static_cast<int64_t>(0)));
    } else if (method == "getAudioTracks") {
      result->Success(flutter::EncodableValue(flutter::EncodableList()));
    } else {
      result->Success(flutter::EncodableValue());
    }
    return;
  }

  if (method == "play") {
    player->Play();
    UpdateDisplaySleepLockOnUiThread();
    result->Success(flutter::EncodableValue());
  } else if (method == "pause") {
    player->Pause();
    UpdateDisplaySleepLockOnUiThread();
    result->Success(flutter::EncodableValue());
  } else if (method == "seekTo") {
    const int64_t pos_ms = ReadInt64Arg(*args, "positionMs", 0);
    player->SeekTo(pos_ms);
    result->Success(flutter::EncodableValue());
  } else if (method == "setVolume") {
    const double volume = ReadDoubleArg(*args, "volume", 1.0);
    player->SetVolume(volume);
    result->Success(flutter::EncodableValue());
  } else if (method == "setLooping") {
    const bool looping = ReadBoolArg(*args, "looping", false);
    player->SetLooping(looping);
    result->Success(flutter::EncodableValue());
  } else if (method == "setPlaybackSpeed") {
    const double speed = ReadDoubleArg(*args, "speed", 1.0);
    player->SetPlaybackSpeed(speed);
    result->Success(flutter::EncodableValue());
  } else if (method == "getPosition") {
    result->Success(flutter::EncodableValue(player->GetPositionMs()));
  } else if (method == "setPreventsDisplaySleep") {
    const bool prevent = ReadBoolArg(*args, "prevent", true);
    player->SetPreventsDisplaySleep(prevent);
    UpdateDisplaySleepLockOnUiThread();
    result->Success(flutter::EncodableValue());
  } else if (method == "getAudioTracks") {
    const auto tracks = player->GetAudioTracks();
    flutter::EncodableList list;
    list.reserve(tracks.size());
    for (const auto& t : tracks) {
      flutter::EncodableMap entry;
      entry[flutter::EncodableValue("id")] = flutter::EncodableValue(t.id);
      if (!t.label.empty()) {
        entry[flutter::EncodableValue("label")] =
            flutter::EncodableValue(t.label);
      }
      if (!t.language.empty()) {
        entry[flutter::EncodableValue("language")] =
            flutter::EncodableValue(t.language);
      }
      entry[flutter::EncodableValue("isSelected")] =
          flutter::EncodableValue(t.is_selected);
      if (t.bitrate > 0) {
        entry[flutter::EncodableValue("bitrate")] =
            flutter::EncodableValue(t.bitrate);
      }
      if (t.sample_rate > 0) {
        entry[flutter::EncodableValue("sampleRate")] =
            flutter::EncodableValue(t.sample_rate);
      }
      if (t.channel_count > 0) {
        entry[flutter::EncodableValue("channelCount")] =
            flutter::EncodableValue(t.channel_count);
      }
      if (!t.codec.empty()) {
        entry[flutter::EncodableValue("codec")] =
            flutter::EncodableValue(t.codec);
      }
      list.push_back(flutter::EncodableValue(std::move(entry)));
    }
    result->Success(flutter::EncodableValue(std::move(list)));
  } else if (method == "selectAudioTrack") {
    const std::string track_id = ReadStringArg(*args, "trackId");
    std::string err;
    if (!player->SelectAudioTrack(track_id, &err)) {
      result->Error("AUDIO_TRACK_ERROR",
                    err.empty() ? "Failed to select audio track" : err);
      return;
    }
    result->Success(flutter::EncodableValue());
  } else {
    result->NotImplemented();
  }
}

}  // namespace fluent_video_player
