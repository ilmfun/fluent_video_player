## 0.1.2

- Registered a `PluginRegistrarWindows` top-level `WindowProc` delegate to stop and join active `MediaEnginePlayer` render threads and shut down `IMFMediaEngine` instances early on `WM_DESTROY` while `TextureRegistrar` and `BinaryMessenger` are still alive, eliminating a shutdown race when closing a window during active video playback.
- Made plugin teardown idempotent (retaining the safe destructor fallback when `FlutterDesktopViewControllerDestroy` runs without `WM_DESTROY`) and guarded incoming method calls after teardown begins.

## 0.1.1

- Fixed a fatal Windows shutdown access violation (`EXCEPTION_ACCESS_VIOLATION_READ / 0x1e8` in `FlutterDesktopMessengerSetCallback`) during `FlutterDesktopViewControllerDestroy` caused by `~FluentVideoPlayerPlugin()` invoking `MethodChannel::SetMethodCallHandler(nullptr)` after `FlutterWindowsEngine` had already torn down its messenger.
- Skipped `TextureRegistrar::UnregisterTexture()` during plugin destructor teardown (preserving texture unregistration for runtime `dispose` and hot-restart `init`) and destroyed the hidden message window before Media Foundation player shutdown to prevent COM STA re-entrancy.

## 0.1.0

- Initial release of `fluent_video_player`, a native Windows federated implementation of Flutter's `video_player` plugin powered by Windows Media Foundation (`IMFMediaEngine` / `IMFMediaEngineEx`) and Direct3D 11 GPU textures.
- Implemented zero-copy DXGI shared GPU surface presentation (`kFlutterDesktopGpuSurfaceTypeDxgiSharedHandle`) with a precompiled opaque-alpha GPU blit pass and automatic software pixel-buffer fallback for WARP/non-shared adapters.
- Supported network streams (including HLS `.m3u8` and custom HTTP headers via a native WinHTTP-backed `IMFByteStream` with range seeking and Windows automatic proxy support), local files (including Unicode, spaces, and special characters via `MFCreateFile`), and Flutter assets (including package assets).
- Implemented full playback controls (`play`, `pause`, `seekTo`, `setVolume`, `setLooping`, `setPlaybackSpeed`, `getPosition`), buffering events, multi-track audio enumeration and switching (`getAudioTracks`, `selectAudioTrack`), ref-counted display sleep prevention (`setPreventsDisplaySleepDuringVideoPlayback`), and hot-restart cleanup (`init`).
