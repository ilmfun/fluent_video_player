// Copyright (c) 2026 CHERRY SOFTWARES LLC.
// Licensed under the MIT License. See LICENSE in the project root.

#ifndef FLUTTER_PLUGIN_FLUENT_VIDEO_PLAYER_PLUGIN_H_
#define FLUTTER_PLUGIN_FLUENT_VIDEO_PLAYER_PLUGIN_H_

#include <windows.h>
#include <dxgi.h>

#include <flutter/encodable_value.h>
#include <flutter/method_channel.h>
#include <flutter/plugin_registrar_windows.h>

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>

#include "media_engine_player.h"

namespace fluent_video_player {

class FluentVideoPlayerPlugin final : public flutter::Plugin {
 public:
  static void RegisterWithRegistrar(flutter::PluginRegistrarWindows* registrar);

  FluentVideoPlayerPlugin(flutter::BinaryMessenger* messenger,
                          flutter::TextureRegistrar* texture_registrar,
                          IDXGIAdapter* graphics_adapter);
  ~FluentVideoPlayerPlugin() override;

  FluentVideoPlayerPlugin(const FluentVideoPlayerPlugin&) = delete;
  FluentVideoPlayerPlugin& operator=(const FluentVideoPlayerPlugin&) = delete;

  // Handles top-level window messages forwarded by PluginRegistrarWindows so
  // active Media Foundation render threads are stopped and joined on WM_DESTROY
  // while TextureRegistrar and BinaryMessenger are still alive.
  std::optional<LRESULT> HandleWindowMessage(HWND hwnd,
                                             UINT message,
                                             WPARAM wparam,
                                             LPARAM lparam);
  void ShutdownPlayersAndWindow();
  bool is_shutting_down() const { return shutting_down_.load(); }
  std::shared_ptr<std::atomic<bool>> alive_token() const {
    return alive_token_;
  }

 private:
  void CreateMessageWindow();
  void DestroyMessageWindow();
  void PostToUiThread(std::function<void()> task);
  void DrainUiTasks();
  static LRESULT CALLBACK MessageWndProc(HWND hwnd,
                                         UINT msg,
                                         WPARAM wparam,
                                         LPARAM lparam);

  void HandleMethodCall(
      const flutter::MethodCall<flutter::EncodableValue>& call,
      std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result);

  void DisposeAllPlayers(bool unregister_textures = true);
  void EmitEventOnUiThread(int64_t player_id,
                           const std::string& event_name,
                           flutter::EncodableMap payload);
  void UpdateDisplaySleepLockOnUiThread();

  flutter::TextureRegistrar* texture_registrar_ = nullptr;
  IDXGIAdapter* graphics_adapter_ = nullptr;
  std::unique_ptr<flutter::MethodChannel<flutter::EncodableValue>> channel_;

  bool mf_started_ = false;
  bool display_sleep_prevented_ = false;
  HWND msg_hwnd_ = nullptr;

  std::atomic<bool> shutting_down_{false};
  std::shared_ptr<std::atomic<bool>> alive_token_ =
      std::make_shared<std::atomic<bool>>(true);

  std::mutex ui_tasks_mutex_;
  bool ui_detached_ = false;
  std::deque<std::function<void()>> ui_tasks_;

  std::mutex players_mutex_;
  std::unordered_map<int64_t, std::shared_ptr<MediaEnginePlayer>> players_;
};

}  // namespace fluent_video_player

#endif  // FLUTTER_PLUGIN_FLUENT_VIDEO_PLAYER_PLUGIN_H_
