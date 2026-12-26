#include "include/fluent_video_player/fluent_video_player_plugin_c_api.h"

#include <flutter/plugin_registrar_windows.h>

#include "fluent_video_player_plugin.h"

void FluentVideoPlayerPluginCApiRegisterWithRegistrar(
    FlutterDesktopPluginRegistrarRef registrar) {
  fluent_video_player::FluentVideoPlayerPlugin::RegisterWithRegistrar(
      flutter::PluginRegistrarManager::GetInstance()
          ->GetRegistrar<flutter::PluginRegistrarWindows>(registrar));
}
