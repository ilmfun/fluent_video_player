// Copyright (c) 2026 CHERRY SOFTWARES LLC.
// Licensed under the MIT License. See LICENSE in the project root.

import 'dart:async';

import 'package:flutter/services.dart';
import 'package:flutter/widgets.dart';
import 'package:video_player_platform_interface/video_player_platform_interface.dart';

/// Native Windows implementation of [VideoPlayerPlatform] backed by Windows
/// Media Foundation (`IMFMediaEngine` / `IMFMediaEngineEx`) and Direct3D 11
/// hardware-accelerated external textures.
class FluentVideoPlayer extends VideoPlayerPlatform {
  /// Creates a [FluentVideoPlayer] platform instance.
  ///
  /// The optional [channel] parameter is intended for testing.
  FluentVideoPlayer({@visibleForTesting MethodChannel? channel})
    : _channel = channel ?? const MethodChannel(channelName);

  /// Method channel name used to communicate with the native Windows plugin.
  @visibleForTesting
  static const String channelName = 'org.gilos.fluent_video_player/methods';

  final MethodChannel _channel;
  final Map<int, _PlayerEventState> _eventStates = <int, _PlayerEventState>{};
  bool _handlerRegistered = false;

  void _ensureHandlerRegistered() {
    if (_handlerRegistered) return;
    _handlerRegistered = true;
    _channel.setMethodCallHandler(_handleNativeCall);
  }

  /// Registers [FluentVideoPlayer] as the default [VideoPlayerPlatform]
  /// implementation on Windows.
  static void registerWith() {
    VideoPlayerPlatform.instance = FluentVideoPlayer();
  }

  @override
  Future<void> init() async {
    _ensureHandlerRegistered();
    _clearAllEventStates();
    await _channel.invokeMethod<void>('init');
  }

  @override
  Future<void> dispose(int playerId) async {
    _ensureHandlerRegistered();
    final _PlayerEventState? state = _eventStates.remove(playerId);
    state?.close();
    await _channel.invokeMethod<void>('dispose', <String, Object?>{
      'playerId': playerId,
    });
  }

  @override
  Future<int?> create(DataSource dataSource) {
    return createWithOptions(
      VideoCreationOptions(
        dataSource: dataSource,
        viewType: VideoViewType.textureView,
      ),
    );
  }

  @override
  Future<int?> createWithOptions(VideoCreationOptions options) async {
    _ensureHandlerRegistered();
    final DataSource dataSource = options.dataSource;
    final bool preventsSleep =
        options.videoPlayerOptions?.preventsDisplaySleepDuringVideoPlayback ??
        true;

    final Map<String, Object?> args = <String, Object?>{
      'sourceType': dataSource.sourceType.name,
      'preventsDisplaySleep': preventsSleep,
    };

    switch (dataSource.sourceType) {
      case DataSourceType.asset:
        final String? asset = dataSource.asset;
        if (asset == null || asset.isEmpty) {
          throw ArgumentError(
            '"asset" must be non-null and non-empty for an asset data source.',
          );
        }
        args['asset'] = asset;
        if (dataSource.package != null && dataSource.package!.isNotEmpty) {
          args['package'] = dataSource.package;
        }
      case DataSourceType.file:
        final String? rawUri = dataSource.uri;
        if (rawUri == null || rawUri.isEmpty) {
          throw ArgumentError(
            '"uri" must be non-null and non-empty for a file data source.',
          );
        }
        args['uri'] = rawUri;
        args['filePath'] = resolveWindowsFilePath(rawUri);
      case DataSourceType.network:
        final String? rawUri = dataSource.uri;
        if (rawUri == null || rawUri.isEmpty) {
          throw ArgumentError(
            '"uri" must be non-null and non-empty for a network data source.',
          );
        }
        args['uri'] = rawUri;
        if (dataSource.httpHeaders.isNotEmpty) {
          args['httpHeaders'] = Map<String, String>.from(
            dataSource.httpHeaders,
          );
        }
      case DataSourceType.contentUri:
        throw PlatformException(
          code: 'UNSUPPORTED_SOURCE',
          message: 'contentUri data sources are only supported on Android.',
        );
    }

    final int? playerId = await _channel.invokeMethod<int>('create', args);
    if (playerId != null) {
      _eventStates.putIfAbsent(playerId, _PlayerEventState.new);
    }
    return playerId;
  }

  @override
  Stream<VideoEvent> videoEventsFor(int playerId) {
    _ensureHandlerRegistered();
    final _PlayerEventState state = _eventStates.putIfAbsent(
      playerId,
      _PlayerEventState.new,
    );
    return state.stream;
  }

  @override
  Future<void> setLooping(int playerId, bool looping) {
    return _channel.invokeMethod<void>('setLooping', <String, Object?>{
      'playerId': playerId,
      'looping': looping,
    });
  }

  @override
  Future<void> play(int playerId) {
    return _channel.invokeMethod<void>('play', <String, Object?>{
      'playerId': playerId,
    });
  }

  @override
  Future<void> pause(int playerId) {
    return _channel.invokeMethod<void>('pause', <String, Object?>{
      'playerId': playerId,
    });
  }

  @override
  Future<void> setVolume(int playerId, double volume) {
    return _channel.invokeMethod<void>('setVolume', <String, Object?>{
      'playerId': playerId,
      'volume': volume.clamp(0.0, 1.0),
    });
  }

  @override
  Future<void> seekTo(int playerId, Duration position) {
    return _channel.invokeMethod<void>('seekTo', <String, Object?>{
      'playerId': playerId,
      'positionMs': position.inMilliseconds < 0 ? 0 : position.inMilliseconds,
    });
  }

  @override
  Future<void> setPlaybackSpeed(int playerId, double speed) {
    assert(speed > 0, 'Playback speed must be positive.');
    return _channel.invokeMethod<void>('setPlaybackSpeed', <String, Object?>{
      'playerId': playerId,
      'speed': speed,
    });
  }

  @override
  Future<Duration> getPosition(int playerId) async {
    final int? ms = await _channel.invokeMethod<int>(
      'getPosition',
      <String, Object?>{'playerId': playerId},
    );
    return Duration(milliseconds: (ms ?? 0) < 0 ? 0 : (ms ?? 0));
  }

  @override
  Widget buildView(int playerId) {
    return buildViewWithOptions(VideoViewOptions(playerId: playerId));
  }

  @override
  Widget buildViewWithOptions(VideoViewOptions options) {
    return Texture(
      textureId: options.playerId,
      filterQuality: FilterQuality.medium,
    );
  }

  @override
  Future<void> setMixWithOthers(bool mixWithOthers) {
    return _channel.invokeMethod<void>('setMixWithOthers', <String, Object?>{
      'mixWithOthers': mixWithOthers,
    });
  }

  @override
  Future<void> setAllowBackgroundPlayback(bool allowBackgroundPlayback) {
    return _channel.invokeMethod<void>(
      'setAllowBackgroundPlayback',
      <String, Object?>{'allowBackgroundPlayback': allowBackgroundPlayback},
    );
  }

  @override
  Future<void> setPreventsDisplaySleepDuringVideoPlayback(
    int playerId,
    bool preventsDisplaySleepDuringVideoPlayback,
  ) {
    return _channel.invokeMethod<void>(
      'setPreventsDisplaySleep',
      <String, Object?>{
        'playerId': playerId,
        'prevent': preventsDisplaySleepDuringVideoPlayback,
      },
    );
  }

  @override
  bool isAudioTrackSupportAvailable() => true;

  @override
  Future<List<VideoAudioTrack>> getAudioTracks(int playerId) async {
    final List<Object?>? rawTracks = await _channel.invokeMethod<List<Object?>>(
      'getAudioTracks',
      <String, Object?>{'playerId': playerId},
    );
    if (rawTracks == null || rawTracks.isEmpty) {
      return const <VideoAudioTrack>[];
    }

    final List<VideoAudioTrack> result = <VideoAudioTrack>[];
    for (final Object? item in rawTracks) {
      if (item is! Map<Object?, Object?>) continue;
      final Object? rawId = item['id'];
      if (rawId == null) continue;
      result.add(
        VideoAudioTrack(
          id: rawId.toString(),
          label: item['label'] as String?,
          language: item['language'] as String?,
          isSelected: item['isSelected'] == true,
          bitrate: (item['bitrate'] as num?)?.toInt(),
          sampleRate: (item['sampleRate'] as num?)?.toInt(),
          channelCount: (item['channelCount'] as num?)?.toInt(),
          codec: item['codec'] as String?,
        ),
      );
    }
    return result;
  }

  @override
  Future<void> selectAudioTrack(int playerId, String trackId) {
    return _channel.invokeMethod<void>('selectAudioTrack', <String, Object?>{
      'playerId': playerId,
      'trackId': trackId,
    });
  }

  /// Resolves a `file://` URI (as constructed by `VideoPlayerController.file`)
  /// or raw Windows path into a decoded local Windows filesystem path.
  @visibleForTesting
  static String resolveWindowsFilePath(String rawUriOrPath) {
    final String trimmed = rawUriOrPath.trim();
    if (trimmed.isEmpty) return trimmed;
    if (trimmed.toLowerCase().startsWith('file:')) {
      try {
        final Uri parsed = Uri.parse(trimmed);
        if (parsed.scheme.toLowerCase() == 'file') {
          return parsed.toFilePath(windows: true);
        }
      } on FormatException {
        return trimmed;
      } on UnsupportedError {
        return trimmed;
      }
    }
    return trimmed;
  }

  Future<void> _handleNativeCall(MethodCall call) async {
    if (call.method != 'onVideoEvent') return;
    final Object? rawArgs = call.arguments;
    if (rawArgs is! Map<Object?, Object?>) return;

    final int? playerId = (rawArgs['playerId'] as num?)?.toInt();
    final String? eventName = rawArgs['event'] as String?;
    if (playerId == null || eventName == null) return;

    final _PlayerEventState state = _eventStates.putIfAbsent(
      playerId,
      _PlayerEventState.new,
    );

    switch (eventName) {
      case 'initialized':
        final double width = (rawArgs['width'] as num?)?.toDouble() ?? 0.0;
        final double height = (rawArgs['height'] as num?)?.toDouble() ?? 0.0;
        final int durationMs = (rawArgs['durationMs'] as num?)?.toInt() ?? 0;
        final int rotation =
            (rawArgs['rotationCorrection'] as num?)?.toInt() ?? 0;
        state.addInitialized(
          VideoEvent(
            eventType: VideoEventType.initialized,
            duration: Duration(milliseconds: durationMs < 0 ? 0 : durationMs),
            size: Size(width, height),
            rotationCorrection: rotation,
          ),
        );
      case 'completed':
        state.addEvent(VideoEvent(eventType: VideoEventType.completed));
      case 'bufferingStart':
        state.addEvent(VideoEvent(eventType: VideoEventType.bufferingStart));
      case 'bufferingEnd':
        state.addEvent(VideoEvent(eventType: VideoEventType.bufferingEnd));
      case 'bufferingUpdate':
        final List<DurationRange> ranges = <DurationRange>[];
        final Object? rawBuffered = rawArgs['buffered'];
        if (rawBuffered is List<Object?>) {
          for (final Object? entry in rawBuffered) {
            if (entry is List<Object?> && entry.length >= 2) {
              final int startMs = (entry[0] as num?)?.toInt() ?? 0;
              final int endMs = (entry[1] as num?)?.toInt() ?? startMs;
              ranges.add(
                DurationRange(
                  Duration(milliseconds: startMs < 0 ? 0 : startMs),
                  Duration(milliseconds: endMs < startMs ? startMs : endMs),
                ),
              );
            }
          }
        }
        state.addEvent(
          VideoEvent(
            eventType: VideoEventType.bufferingUpdate,
            buffered: ranges,
          ),
        );
      case 'isPlayingStateUpdate':
        state.addEvent(
          VideoEvent(
            eventType: VideoEventType.isPlayingStateUpdate,
            isPlaying: rawArgs['isPlaying'] == true,
          ),
        );
      case 'error':
        final String code = (rawArgs['code'] as String?) ?? 'MEDIA_ERR_UNKNOWN';
        final String rawMsg = (rawArgs['message'] as String?) ?? '';
        final String message = rawMsg.isNotEmpty
            ? rawMsg
            : 'Windows Media Foundation playback error ($code)';
        state.addError(PlatformException(code: code, message: message));
      default:
        state.addEvent(VideoEvent(eventType: VideoEventType.unknown));
    }
  }

  void _clearAllEventStates() {
    for (final _PlayerEventState state in _eventStates.values) {
      state.close();
    }
    _eventStates.clear();
  }
}

class _PlayerEventState {
  _PlayerEventState() {
    _controller = StreamController<VideoEvent>.broadcast(
      onListen: _flushPending,
    );
  }

  late final StreamController<VideoEvent> _controller;
  final List<_QueuedSignal> _pending = <_QueuedSignal>[];
  bool _initializedSent = false;
  bool _closed = false;

  Stream<VideoEvent> get stream => _controller.stream;

  void addInitialized(VideoEvent event) {
    if (_closed || _initializedSent) return;
    _initializedSent = true;
    addEvent(event);
  }

  void addEvent(VideoEvent event) {
    if (_closed) return;
    if (_controller.hasListener) {
      _controller.add(event);
    } else {
      _pending.add(_QueuedSignal.event(event));
    }
  }

  void addError(PlatformException error) {
    if (_closed) return;
    if (_controller.hasListener) {
      _controller.addError(error);
    } else {
      _pending.add(_QueuedSignal.error(error));
    }
  }

  void _flushPending() {
    if (_closed || _pending.isEmpty) return;
    final List<_QueuedSignal> copy = List<_QueuedSignal>.of(_pending);
    _pending.clear();
    for (final _QueuedSignal signal in copy) {
      if (_closed) break;
      if (signal.error != null) {
        _controller.addError(signal.error!);
      } else if (signal.event != null) {
        _controller.add(signal.event!);
      }
    }
  }

  void close() {
    if (_closed) return;
    _closed = true;
    _pending.clear();
    unawaited(_controller.close());
  }
}

class _QueuedSignal {
  const _QueuedSignal.event(this.event) : error = null;
  const _QueuedSignal.error(this.error) : event = null;

  final VideoEvent? event;
  final PlatformException? error;
}
