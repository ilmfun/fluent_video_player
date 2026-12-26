## 0.1.0

- Initial release of `fluent_video_player`, a native Windows federated implementation of Flutter's `video_player` plugin powered by Windows Media Foundation (`IMFMediaEngine` / `IMFMediaEngineEx`) and Direct3D 11 GPU textures.
- Implemented zero-copy DXGI shared GPU surface presentation (`kFlutterDesktopGpuSurfaceTypeDxgiSharedHandle`) with a precompiled opaque-alpha GPU blit pass and automatic software pixel-buffer fallback for WARP/non-shared adapters.
- Supported network streams (including HLS `.m3u8` and custom HTTP headers via a native WinHTTP-backed `IMFByteStream` with range seeking and Windows automatic proxy support), local files (including Unicode, spaces, and special characters via `MFCreateFile`), and Flutter assets (including package assets).
- Implemented full playback controls (`play`, `pause`, `seekTo`, `setVolume`, `setLooping`, `setPlaybackSpeed`, `getPosition`), buffering events, multi-track audio enumeration and switching (`getAudioTracks`, `selectAudioTrack`), ref-counted display sleep prevention (`setPreventsDisplaySleepDuringVideoPlayback`), and hot-restart cleanup (`init`).
