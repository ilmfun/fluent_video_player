# fluent_video_player

Native Windows implementation of Flutter's [`video_player`](https://pub.dev/packages/video_player) plugin powered by **Windows Media Foundation (`IMFMediaEngine` / `IMFMediaEngineEx`)** and **Direct3D 11** hardware-accelerated textures.

Built as a lightweight, zero-FFmpeg Windows companion to [`video_player_android`](https://pub.dev/packages/video_player_android) (AndroidX Media3) and [`video_player_avfoundation`](https://pub.dev/packages/video_player_avfoundation) (`AVPlayer` on iOS & macOS).

## Features

- **Federated `video_player` Plugin:** Automatically endorses and registers itself on Windows via `dartPluginClass` — use the standard `VideoPlayerController` and `VideoPlayer` widgets with zero platform boilerplate.
- **Hardware-Accelerated Direct3D 11 Textures:** Decodes with Windows Media Foundation (`IMFMediaEngine`) and presents frames zero-copy over DXGI shared GPU surfaces (`kFlutterDesktopGpuSurfaceTypeDxgiSharedHandle`) on hardware adapters, with an automatic pixel-buffer fallback for WARP / software adapters.
- **Zero Third-Party Native Blobs:** Links only built-in Windows SDK libraries (`d3d11`, `dxgi`, `mfplat`, `mfuuid`, `winhttp`, `ole32`, `oleaut32`) — no bundled FFmpeg, MPV, VLC, or LGPL/GPL runtime DLLs. Supports **Windows x64** and **Windows ARM64**.
- **Full Data Source Support:**
  - **Network streams (`VideoPlayerController.networkUrl`)**: Progressive MP4/MOV/M4V/WebM/MKV and native Windows HLS (`.m3u8`), plus **custom `httpHeaders`** via a WinHTTP-backed `IMFByteStream` supporting HTTP byte-range seeking, Schannel TLS, and automatic Windows proxy/PAC/WPAD resolution.
  - **Local files (`VideoPlayerController.file`)**: Opened directly via `MFCreateFile` + `IMFMediaEngineEx::SetSourceFromByteStream` so spaces, `#`, `?`, and full Unicode paths always work reliably.
  - **Flutter assets (`VideoPlayerController.asset`)**: Resolves bundled app and package assets cleanly.
- **Full Playback Controls & Events:** `play`, `pause`, `seekTo`, `setVolume`, `setLooping`, `setPlaybackSpeed`, `getPosition`, buffering state/ranges, playback completion, and structured `PlatformException` error reporting.
- **Audio Track Selection:** Enumerate and switch multi-language audio streams via `IMFMediaEngineEx` (`getAudioTracks` / `selectAudioTrack`).
- **Display Sleep Prevention:** Native ref-counted `SetThreadExecutionState` handling wired to `VideoPlayerOptions.preventsDisplaySleepDuringVideoPlayback` and `setPreventsDisplaySleepDuringVideoPlayback`.

## Installation

Add both `video_player` and `fluent_video_player` to your `pubspec.yaml`:

```yaml
dependencies:
  video_player: ^2.14.1
  fluent_video_player: ^0.1.0
```

`fluent_video_player` only builds and registers its native code when targeting **Windows**, so it can remain safely in `dependencies:` of cross-platform Flutter apps targeting Android, iOS, macOS, Linux, and Web.

## Usage

No Windows-specific initialization code is required — use `video_player` normally:

```dart
import 'package:flutter/material.dart';
import 'package:video_player/video_player.dart';

class SamplePlayer extends StatefulWidget {
  const SamplePlayer({super.key});

  @override
  State<SamplePlayer> createState() => _SamplePlayerState();
}

class _SamplePlayerState extends State<SamplePlayer> {
  late final VideoPlayerController _controller;

  @override
  void initState() {
    super.initState();
    _controller = VideoPlayerController.networkUrl(
      Uri.parse('https://example.com/sample.mp4'),
      httpHeaders: const <String, String>{
        'Authorization': 'Bearer your-token',
      },
    )..initialize().then((_) {
        if (mounted) {
          setState(() {});
          _controller.play();
        }
      });
  }

  @override
  void dispose() {
    _controller.dispose();
    super.dispose();
  }

  @override
  Widget build(BuildContext context) {
    if (!_controller.value.isInitialized) {
      return const Center(child: CircularProgressIndicator());
    }
    return AspectRatio(
      aspectRatio: _controller.value.aspectRatio,
      child: VideoPlayer(_controller),
    );
  }
}
```

## Codec Support

Because `fluent_video_player` delegates decoding to Windows Media Foundation, codec availability follows Windows' built-in and installed Media Foundation extensions:

- **Out of the box on Windows 10 & 11:** H.264 (AVC), AAC, MP3, MP4, M4V, MOV, WMV, WAV, FLAC, and HLS (`.m3u8`).
- **Via Microsoft Store / OEM Windows extensions (when installed):** HEVC (H.265), VP9, and AV1.

## License & Disclaimer

Licensed under the [MIT License](LICENSE). Copyright (c) 2026 CHERRY SOFTWARES LLC. Published under `gilos.org`.

*Not affiliated with or endorsed by Microsoft Corporation. Windows, Fluent, Direct3D, and Media Foundation are trademarks of Microsoft Corporation.*
