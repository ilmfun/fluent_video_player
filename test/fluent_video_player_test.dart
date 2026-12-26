// Copyright (c) 2026 CHERRY SOFTWARES LLC.
// Licensed under the MIT License. See LICENSE in the project root.

import 'dart:async';

import 'package:fluent_video_player/fluent_video_player.dart';
import 'package:flutter/services.dart';
import 'package:flutter/widgets.dart';
import 'package:flutter_test/flutter_test.dart';
import 'package:video_player_platform_interface/video_player_platform_interface.dart';

void main() {
  TestWidgetsFlutterBinding.ensureInitialized();

  const MethodChannel testChannel = MethodChannel(
    FluentVideoPlayer.channelName,
  );

  late List<MethodCall> log;
  late FluentVideoPlayer player;
  int nextPlayerId = 42;

  Future<void> emitNativeEvent(Map<String, Object?> payload) async {
    final ByteData encoded = const StandardMethodCodec().encodeMethodCall(
      MethodCall('onVideoEvent', payload),
    );
    await TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger
        .handlePlatformMessage(
          FluentVideoPlayer.channelName,
          encoded,
          (ByteData? _) {},
        );
  }

  setUp(() {
    log = <MethodCall>[];
    nextPlayerId = 42;
    TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger
        .setMockMethodCallHandler(testChannel, (MethodCall call) async {
          log.add(call);
          switch (call.method) {
            case 'create':
              return nextPlayerId++;
            case 'getPosition':
              return 12345;
            case 'getAudioTracks':
              return <Map<String, Object?>>[
                <String, Object?>{
                  'id': '1',
                  'label': 'English',
                  'language': 'eng',
                  'isSelected': true,
                  'bitrate': 128000,
                  'sampleRate': 48000,
                  'channelCount': 2,
                  'codec': 'aac',
                },
                <String, Object?>{
                  'id': '2',
                  'label': 'Uzbek',
                  'language': 'uzb',
                  'isSelected': false,
                  'bitrate': 128000,
                  'sampleRate': 48000,
                  'channelCount': 2,
                  'codec': 'aac',
                },
              ];
            default:
              return null;
          }
        });
    player = FluentVideoPlayer(channel: testChannel);
  });

  tearDown(() {
    TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger
        .setMockMethodCallHandler(testChannel, null);
  });

  test('registerWith sets VideoPlayerPlatform.instance', () {
    FluentVideoPlayer.registerWith();
    expect(VideoPlayerPlatform.instance, isA<FluentVideoPlayer>());
  });

  test('init invokes native init', () async {
    await player.init();
    expect(log.map((MethodCall c) => c.method), <String>['init']);
  });

  test(
    'createWithOptions passes network URL, headers, and sleep option',
    () async {
      final int? id = await player.createWithOptions(
        VideoCreationOptions(
          dataSource: DataSource(
            sourceType: DataSourceType.network,
            uri: 'https://cdn.example.com/video.mp4',
            httpHeaders: const <String, String>{
              'Authorization': 'Bearer token-123',
              'X-Test': 'ok',
            },
          ),
          viewType: VideoViewType.textureView,
          videoPlayerOptions: VideoPlayerOptions(
            preventsDisplaySleepDuringVideoPlayback: false,
          ),
        ),
      );

      expect(id, 42);
      expect(log.single.method, 'create');
      expect(log.single.arguments, <String, Object?>{
        'sourceType': 'network',
        'preventsDisplaySleep': false,
        'uri': 'https://cdn.example.com/video.mp4',
        'httpHeaders': <String, String>{
          'Authorization': 'Bearer token-123',
          'X-Test': 'ok',
        },
      });
    },
  );

  test(
    'createWithOptions resolves percent-encoded file:// URI to Windows path',
    () async {
      final int? id = await player.createWithOptions(
        VideoCreationOptions(
          dataSource: DataSource(
            sourceType: DataSourceType.file,
            uri: 'file:///C:/Users/O%27zbek/My%20Videos/clip%20%231.mp4',
          ),
          viewType: VideoViewType.textureView,
        ),
      );

      expect(id, 42);
      final Map<Object?, Object?> args =
          log.single.arguments as Map<Object?, Object?>;
      expect(args['sourceType'], 'file');
      expect(args['filePath'], r"C:\Users\O'zbek\My Videos\clip #1.mp4");
    },
  );

  test('createWithOptions forwards asset and package', () async {
    final int? id = await player.createWithOptions(
      VideoCreationOptions(
        dataSource: DataSource(
          sourceType: DataSourceType.asset,
          asset: 'assets/intro.mp4',
          package: 'my_pkg',
        ),
        viewType: VideoViewType.textureView,
      ),
    );

    expect(id, 42);
    expect(log.single.arguments, <String, Object?>{
      'sourceType': 'asset',
      'preventsDisplaySleep': true,
      'asset': 'assets/intro.mp4',
      'package': 'my_pkg',
    });
  });

  test('createWithOptions rejects contentUri on Windows', () async {
    await expectLater(
      () => player.createWithOptions(
        VideoCreationOptions(
          dataSource: DataSource(
            sourceType: DataSourceType.contentUri,
            uri: 'content://media/external/video/media/1',
          ),
          viewType: VideoViewType.textureView,
        ),
      ),
      throwsA(
        isA<PlatformException>().having(
          (PlatformException e) => e.code,
          'code',
          'UNSUPPORTED_SOURCE',
        ),
      ),
    );
  });

  test('playback control methods forward arguments and clamp values', () async {
    await player.play(7);
    await player.pause(7);
    await player.seekTo(7, const Duration(milliseconds: -250));
    await player.seekTo(7, const Duration(seconds: 15));
    await player.setVolume(7, 2.5);
    await player.setVolume(7, -0.5);
    await player.setLooping(7, true);
    await player.setPlaybackSpeed(7, 1.5);
    await player.setMixWithOthers(true);
    await player.setAllowBackgroundPlayback(true);
    await player.setPreventsDisplaySleepDuringVideoPlayback(7, false);
    final Duration pos = await player.getPosition(7);
    await player.dispose(7);

    expect(pos, const Duration(milliseconds: 12345));
    expect(
      log.map((MethodCall c) => '${c.method}:${c.arguments}').toList(),
      <String>[
        'play:{playerId: 7}',
        'pause:{playerId: 7}',
        'seekTo:{playerId: 7, positionMs: 0}',
        'seekTo:{playerId: 7, positionMs: 15000}',
        'setVolume:{playerId: 7, volume: 1.0}',
        'setVolume:{playerId: 7, volume: 0.0}',
        'setLooping:{playerId: 7, looping: true}',
        'setPlaybackSpeed:{playerId: 7, speed: 1.5}',
        'setMixWithOthers:{mixWithOthers: true}',
        'setAllowBackgroundPlayback:{allowBackgroundPlayback: true}',
        'setPreventsDisplaySleep:{playerId: 7, prevent: false}',
        'getPosition:{playerId: 7}',
        'dispose:{playerId: 7}',
      ],
    );
  });

  test(
    'buffers early native events until videoEventsFor is listened to and deduplicates initialized',
    () async {
      final int playerId = (await player.create(
        DataSource(
          sourceType: DataSourceType.network,
          uri: 'https://cdn.example.com/a.mp4',
        ),
      ))!;

      // Emit BEFORE subscribing (mirrors VideoPlayerController.initialize timing).
      await emitNativeEvent(<String, Object?>{
        'playerId': playerId,
        'event': 'initialized',
        'width': 1920,
        'height': 1080,
        'durationMs': 60000,
        'rotationCorrection': 0,
      });
      // Second initialized event must be suppressed to satisfy VideoPlayerController's assert.
      await emitNativeEvent(<String, Object?>{
        'playerId': playerId,
        'event': 'initialized',
        'width': 1920,
        'height': 1080,
        'durationMs': 60000,
        'rotationCorrection': 0,
      });
      await emitNativeEvent(<String, Object?>{
        'playerId': playerId,
        'event': 'bufferingUpdate',
        'buffered': <List<int>>[
          <int>[0, 15000],
        ],
      });

      final List<VideoEvent> received = <VideoEvent>[];
      final StreamSubscription<VideoEvent> sub = player
          .videoEventsFor(playerId)
          .listen(received.add);

      await emitNativeEvent(<String, Object?>{
        'playerId': playerId,
        'event': 'isPlayingStateUpdate',
        'isPlaying': true,
      });
      await emitNativeEvent(<String, Object?>{
        'playerId': playerId,
        'event': 'completed',
      });

      await Future<void>.delayed(Duration.zero);
      await sub.cancel();

      expect(received.length, 4);
      expect(received[0].eventType, VideoEventType.initialized);
      expect(received[0].size, const Size(1920, 1080));
      expect(received[0].duration, const Duration(minutes: 1));
      expect(received[1].eventType, VideoEventType.bufferingUpdate);
      expect(received[1].buffered, <DurationRange>[
        DurationRange(Duration.zero, const Duration(seconds: 15)),
      ]);
      expect(received[2].eventType, VideoEventType.isPlayingStateUpdate);
      expect(received[2].isPlaying, isTrue);
      expect(received[3].eventType, VideoEventType.completed);
    },
  );

  test(
    'emits native errors as PlatformException with non-null message',
    () async {
      final int playerId = (await player.create(
        DataSource(
          sourceType: DataSourceType.network,
          uri: 'https://cdn.example.com/broken.mp4',
        ),
      ))!;

      final Completer<Object> errCompleter = Completer<Object>();
      final StreamSubscription<VideoEvent> sub = player
          .videoEventsFor(playerId)
          .listen((VideoEvent _) {}, onError: errCompleter.complete);

      await emitNativeEvent(<String, Object?>{
        'playerId': playerId,
        'event': 'error',
        'code': 'MEDIA_ERR_DECODE',
        'message': '',
      });

      final Object error = await errCompleter.future;
      await sub.cancel();

      expect(error, isA<PlatformException>());
      final PlatformException pe = error as PlatformException;
      expect(pe.code, 'MEDIA_ERR_DECODE');
      expect(pe.message, isNotNull);
      expect(pe.message, isNotEmpty);
    },
  );

  test('supports audio track enumeration and selection', () async {
    expect(player.isAudioTrackSupportAvailable(), isTrue);

    final List<VideoAudioTrack> tracks = await player.getAudioTracks(99);
    expect(tracks.length, 2);
    expect(tracks[0].id, '1');
    expect(tracks[0].label, 'English');
    expect(tracks[0].language, 'eng');
    expect(tracks[0].isSelected, isTrue);
    expect(tracks[0].bitrate, 128000);
    expect(tracks[0].sampleRate, 48000);
    expect(tracks[0].channelCount, 2);
    expect(tracks[0].codec, 'aac');
    expect(tracks[1].id, '2');
    expect(tracks[1].isSelected, isFalse);

    await player.selectAudioTrack(99, '2');
    expect(log.last.method, 'selectAudioTrack');
    expect(log.last.arguments, <String, Object?>{
      'playerId': 99,
      'trackId': '2',
    });
  });

  test('buildViewWithOptions returns a Texture widget bound to playerId', () {
    final Widget widget = player.buildViewWithOptions(
      const VideoViewOptions(playerId: 77),
    );
    expect(widget, isA<Texture>());
    final Texture tex = widget as Texture;
    expect(tex.textureId, 77);
    expect(tex.filterQuality, FilterQuality.medium);
  });
}
