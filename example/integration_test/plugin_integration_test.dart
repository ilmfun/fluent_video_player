// Copyright (c) 2026 CHERRY SOFTWARES LLC.
// Licensed under the MIT License. See LICENSE in the project root.

import 'dart:io';
import 'dart:typed_data';
import 'dart:ui' as ui;

import 'package:fluent_video_player/fluent_video_player.dart';
// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter/rendering.dart';
import 'package:flutter_test/flutter_test.dart';
import 'package:integration_test/integration_test.dart';
import 'package:video_player/video_player.dart';
import 'package:video_player_platform_interface/video_player_platform_interface.dart'
    show VideoPlayerPlatform;

const String _kTestMediaDir = String.fromEnvironment('TEST_MEDIA_DIR');

Future<({int r, int g, int b, int a})> _capturePixelAt(
  GlobalKey boundaryKey, {
  double dxFraction = 0.5,
  double dyFraction = 0.5,
}) async {
  final RenderRepaintBoundary boundary =
      boundaryKey.currentContext!.findRenderObject()! as RenderRepaintBoundary;
  final ui.Image image = await boundary.toImage(pixelRatio: 1.0);
  try {
    final ByteData? byteData = await image.toByteData(
      format: ui.ImageByteFormat.rawRgba,
    );
    expect(byteData, isNotNull);
    final Uint8List bytes = byteData!.buffer.asUint8List();
    final int x = (image.width * dxFraction).clamp(0, image.width - 1).toInt();
    final int y = (image.height * dyFraction)
        .clamp(0, image.height - 1)
        .toInt();
    final int offset = (y * image.width + x) * 4;
    return (
      r: bytes[offset],
      g: bytes[offset + 1],
      b: bytes[offset + 2],
      a: bytes[offset + 3],
    );
  } finally {
    image.dispose();
  }
}

void main() {
  IntegrationTestWidgetsFlutterBinding.ensureInitialized();

  testWidgets('auto-registers FluentVideoPlayer as VideoPlayerPlatform', (
    WidgetTester tester,
  ) async {
    expect(VideoPlayerPlatform.instance, isA<FluentVideoPlayer>());
  });

  testWidgets('local green MP4 renders non-black visible GPU video frames', (
    WidgetTester tester,
  ) async {
    if (_kTestMediaDir.isEmpty) return;
    final File greenFile = File('$_kTestMediaDir\\green_test.mp4');
    expect(greenFile.existsSync(), isTrue);

    final VideoPlayerController controller = VideoPlayerController.file(
      greenFile,
    );
    await controller.initialize();
    expect(controller.value.isInitialized, isTrue);
    expect(controller.value.size, const Size(640, 360));
    expect(controller.value.duration.inMilliseconds, greaterThan(1500));

    final GlobalKey boundaryKey = GlobalKey();
    await tester.pumpWidget(
      MaterialApp(
        home: Scaffold(
          backgroundColor: Colors.black,
          body: Center(
            child: RepaintBoundary(
              key: boundaryKey,
              child: SizedBox(
                width: 320,
                height: 180,
                child: VideoPlayer(controller),
              ),
            ),
          ),
        ),
      ),
    );

    await controller.setVolume(0.0);
    await controller.play();
    for (int i = 0; i < 20; i++) {
      await tester.pump(const Duration(milliseconds: 50));
    }

    final ({int r, int g, int b, int a}) px = await _capturePixelAt(
      boundaryKey,
    );
    debugPrint(
      '[LIVE-TEST] Local green_test.mp4 center RGBA=(${px.r}, ${px.g}, ${px.b}, ${px.a})',
    );
    expect(px.a, greaterThan(240), reason: 'Video frame must be opaque');
    expect(
      px.g,
      greaterThan(180),
      reason: 'Green channel must be bright (got RGBA=$px — black video bug!)',
    );
    expect(px.r, lessThan(80), reason: 'Red channel should be low');
    expect(px.b, lessThan(80), reason: 'Blue channel should be low');

    final Duration pos = (await controller.position) ?? Duration.zero;
    expect(pos.inMilliseconds, greaterThan(100));

    await controller.pause();
    await controller.seekTo(const Duration(milliseconds: 900));
    await tester.pump(const Duration(milliseconds: 100));
    final Duration afterSeek = (await controller.position) ?? Duration.zero;
    expect(afterSeek.inMilliseconds, greaterThanOrEqualTo(700));

    await controller.dispose();
  });

  testWidgets(
    'network MP4 sends custom HTTP headers and renders visible frames',
    (WidgetTester tester) async {
      if (_kTestMediaDir.isEmpty) return;
      final File greenFile = File('$_kTestMediaDir\\green_test.mp4');
      final Uint8List videoBytes = await greenFile.readAsBytes();

      String? receivedAuth;
      String? receivedCustom;
      bool receivedRange = false;

      final HttpServer server = await HttpServer.bind(
        InternetAddress.loopbackIPv4,
        0,
      );
      server.listen((HttpRequest req) async {
        receivedAuth = req.headers.value('authorization');
        receivedCustom = req.headers.value('x-fluent-test');
        if (receivedAuth != 'Bearer secret-token-99' ||
            receivedCustom != 'winhttp-stream') {
          req.response.statusCode = HttpStatus.forbidden;
          await req.response.close();
          return;
        }

        req.response.headers.set(HttpHeaders.contentTypeHeader, 'video/mp4');
        req.response.headers.set(HttpHeaders.acceptRangesHeader, 'bytes');
        final String? rangeHeader = req.headers.value(HttpHeaders.rangeHeader);
        if (rangeHeader != null && rangeHeader.startsWith('bytes=')) {
          receivedRange = true;
          final List<String> parts = rangeHeader.substring(6).split('-');
          final int start = int.parse(parts[0]);
          final int end = (parts.length > 1 && parts[1].isNotEmpty)
              ? int.parse(parts[1])
              : videoBytes.length - 1;
          req.response.statusCode = HttpStatus.partialContent;
          req.response.headers.set(
            HttpHeaders.contentRangeHeader,
            'bytes $start-$end/${videoBytes.length}',
          );
          req.response.contentLength = end - start + 1;
          req.response.add(videoBytes.sublist(start, end + 1));
        } else {
          req.response.statusCode = HttpStatus.ok;
          req.response.contentLength = videoBytes.length;
          req.response.add(videoBytes);
        }
        await req.response.close();
      });

      try {
        final Uri url = Uri.parse('http://127.0.0.1:${server.port}/sample.mp4');
        final VideoPlayerController controller =
            VideoPlayerController.networkUrl(
              url,
              httpHeaders: const <String, String>{
                'Authorization': 'Bearer secret-token-99',
                'X-Fluent-Test': 'winhttp-stream',
              },
            );
        await controller.initialize();
        expect(controller.value.isInitialized, isTrue);
        expect(receivedAuth, 'Bearer secret-token-99');
        expect(receivedCustom, 'winhttp-stream');
        expect(receivedRange, isTrue);

        final GlobalKey boundaryKey = GlobalKey();
        await tester.pumpWidget(
          MaterialApp(
            home: Scaffold(
              backgroundColor: Colors.black,
              body: Center(
                child: RepaintBoundary(
                  key: boundaryKey,
                  child: SizedBox(
                    width: 320,
                    height: 180,
                    child: VideoPlayer(controller),
                  ),
                ),
              ),
            ),
          ),
        );

        await controller.setVolume(0.0);
        await controller.play();
        for (int i = 0; i < 20; i++) {
          await tester.pump(const Duration(milliseconds: 50));
        }

        final ({int r, int g, int b, int a}) px = await _capturePixelAt(
          boundaryKey,
        );
        debugPrint(
          '[LIVE-TEST] Network custom-header MP4 center RGBA=(${px.r}, ${px.g}, ${px.b}, ${px.a})',
        );
        expect(px.g, greaterThan(180));
        expect(px.r, lessThan(80));
        expect(px.b, lessThan(80));

        await controller.dispose();
      } finally {
        await server.close(force: true);
      }
    },
  );

  testWidgets('dual-audio MP4 enumerates and switches audio tracks', (
    WidgetTester tester,
  ) async {
    if (_kTestMediaDir.isEmpty) return;
    final File dualFile = File('$_kTestMediaDir\\dual_audio_test.mp4');
    expect(dualFile.existsSync(), isTrue);

    final VideoPlayerController controller = VideoPlayerController.file(
      dualFile,
    );
    await controller.initialize();
    final List<VideoAudioTrack> tracks = await controller.getAudioTracks();
    debugPrint('[LIVE-TEST] Audio tracks: $tracks');
    expect(tracks.length, 2);

    final VideoAudioTrack unselected = tracks.firstWhere(
      (VideoAudioTrack t) => !t.isSelected,
      orElse: () => tracks.last,
    );
    await controller.selectAudioTrack(unselected.id);
    final List<VideoAudioTrack> after = await controller.getAudioTracks();
    debugPrint('[LIVE-TEST] Audio tracks after switch: $after');
    expect(
      after.firstWhere((VideoAudioTrack t) => t.id == unselected.id).isSelected,
      isTrue,
    );

    await controller.dispose();
  });

  testWidgets('rotated 90-degree MP4 metadata and pixel orientation check', (
    WidgetTester tester,
  ) async {
    if (_kTestMediaDir.isEmpty) return;
    final File rotFile = File('$_kTestMediaDir\\rotated_90_test.mp4');
    expect(rotFile.existsSync(), isTrue);

    final VideoPlayerController controller = VideoPlayerController.file(
      rotFile,
    );
    await controller.initialize();
    debugPrint(
      '[LIVE-TEST] rotated_90_test.mp4 size=${controller.value.size} '
      'rotationCorrection=${controller.value.rotationCorrection}',
    );

    final GlobalKey boundaryKey = GlobalKey();
    await tester.pumpWidget(
      MaterialApp(
        home: Scaffold(
          backgroundColor: Colors.black,
          body: Center(
            child: RepaintBoundary(
              key: boundaryKey,
              child: SizedBox(
                width: 240,
                height: 240,
                child: AspectRatio(
                  aspectRatio: controller.value.aspectRatio,
                  child: VideoPlayer(controller),
                ),
              ),
            ),
          ),
        ),
      ),
    );

    await controller.play();
    for (int i = 0; i < 15; i++) {
      await tester.pump(const Duration(milliseconds: 50));
    }

    final ({int r, int g, int b, int a}) topPx = await _capturePixelAt(
      boundaryKey,
      dxFraction: 0.5,
      dyFraction: 0.2,
    );
    final ({int r, int g, int b, int a}) bottomPx = await _capturePixelAt(
      boundaryKey,
      dxFraction: 0.5,
      dyFraction: 0.8,
    );
    final ({int r, int g, int b, int a}) leftPx = await _capturePixelAt(
      boundaryKey,
      dxFraction: 0.2,
      dyFraction: 0.5,
    );
    final ({int r, int g, int b, int a}) rightPx = await _capturePixelAt(
      boundaryKey,
      dxFraction: 0.8,
      dyFraction: 0.5,
    );
    debugPrint(
      '[LIVE-TEST] rotated_90 pixels: top=$topPx bottom=$bottomPx left=$leftPx right=$rightPx',
    );
    expect(controller.value.size, const Size(360, 640));
    expect(controller.value.rotationCorrection, 0);
    expect(leftPx.r, greaterThan(180));
    expect(rightPx.b, greaterThan(180));
    await controller.dispose();
  });

  testWidgets('local file with Unicode, spaces, and # plays cleanly', (
    WidgetTester tester,
  ) async {
    if (_kTestMediaDir.isEmpty) return;
    final File src = File('$_kTestMediaDir\\green_test.mp4');
    final File unicodeCopy = File(
      "$_kTestMediaDir\\O'zbek video #1 (тест).mp4",
    );
    await src.copy(unicodeCopy.path);
    try {
      final VideoPlayerController controller = VideoPlayerController.file(
        unicodeCopy,
      );
      await controller.initialize();
      expect(controller.value.isInitialized, isTrue);
      expect(controller.value.size, const Size(640, 360));
      await controller.setPlaybackSpeed(1.5);
      await controller.setLooping(true);
      await controller.setPreventsDisplaySleepDuringVideoPlayback(false);
      await controller.setPreventsDisplaySleepDuringVideoPlayback(true);
      await controller.dispose();
    } finally {
      if (unicodeCopy.existsSync()) {
        await unicodeCopy.delete();
      }
    }
  });

  testWidgets('nonexistent local file throws PlatformException cleanly', (
    WidgetTester tester,
  ) async {
    final VideoPlayerController controller = VideoPlayerController.file(
      File(r'C:\nonexistent_fluent_video_player_dir\missing.mp4'),
    );
    await expectLater(controller.initialize(), throwsException);
    await controller.dispose();
  });
}
