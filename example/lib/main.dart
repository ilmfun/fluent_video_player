// Copyright (c) 2026 CHERRY SOFTWARES LLC.
// Licensed under the MIT License. See LICENSE in the project root.

import 'dart:async';
import 'dart:io';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:video_player/video_player.dart';

void main() {
  runApp(const FluentVideoPlayerExampleApp());
}

class FluentVideoPlayerExampleApp extends StatelessWidget {
  const FluentVideoPlayerExampleApp({super.key});

  @override
  Widget build(BuildContext context) {
    return MaterialApp(
      title: 'fluent_video_player example',
      theme: ThemeData.dark(useMaterial3: true),
      home: const ExampleHomePage(),
    );
  }
}

class ExampleHomePage extends StatefulWidget {
  const ExampleHomePage({super.key});

  @override
  State<ExampleHomePage> createState() => _ExampleHomePageState();
}

class _ExampleHomePageState extends State<ExampleHomePage> {
  final TextEditingController _urlController = TextEditingController(
    text:
        'https://commondatastorage.googleapis.com/gtv-videos-bucket/sample/BigBuckBunny.mp4',
  );
  VideoPlayerController? _controller;
  List<VideoAudioTrack> _audioTracks = const <VideoAudioTrack>[];
  String? _error;
  bool _loading = false;

  @override
  void dispose() {
    unawaited(_controller?.dispose());
    _urlController.dispose();
    super.dispose();
  }

  Future<void> _openSource(String raw) async {
    final String input = raw.trim();
    if (input.isEmpty) return;

    setState(() {
      _loading = true;
      _error = null;
      _audioTracks = const <VideoAudioTrack>[];
    });

    final VideoPlayerController? prev = _controller;
    _controller = null;
    await prev?.dispose();

    final VideoPlayerController next;
    final Uri? parsed = Uri.tryParse(input);
    if (parsed != null &&
        (parsed.scheme == 'http' || parsed.scheme == 'https')) {
      next = VideoPlayerController.networkUrl(parsed);
    } else {
      next = VideoPlayerController.file(File(input));
    }

    try {
      await next.initialize();
      final List<VideoAudioTrack> tracks = await next.getAudioTracks();
      if (!mounted) {
        await next.dispose();
        return;
      }
      setState(() {
        _controller = next;
        _audioTracks = tracks;
        _loading = false;
      });
      await next.play();
    } catch (e) {
      await next.dispose();
      if (!mounted) return;
      setState(() {
        _error = e.toString();
        _loading = false;
      });
    }
  }

  @override
  Widget build(BuildContext context) {
    final VideoPlayerController? controller = _controller;
    return Scaffold(
      appBar: AppBar(title: const Text('fluent_video_player')),
      body: Padding(
        padding: const EdgeInsets.all(16),
        child: Column(
          children: <Widget>[
            Row(
              children: <Widget>[
                Expanded(
                  child: TextField(
                    controller: _urlController,
                    decoration: const InputDecoration(
                      hintText: 'Enter HTTP(S) URL or local Windows file path',
                    ),
                    onSubmitted: _openSource,
                  ),
                ),
                const SizedBox(width: 12),
                FilledButton(
                  onPressed: _loading
                      ? null
                      : () => _openSource(_urlController.text),
                  child: const Text('Load'),
                ),
              ],
            ),
            const SizedBox(height: 16),
            Expanded(
              child: Center(
                child: _loading
                    ? const CircularProgressIndicator()
                    : _error != null
                    ? Text(_error!, style: const TextStyle(color: Colors.red))
                    : controller == null || !controller.value.isInitialized
                    ? const Text('Enter a video URL or file path to begin.')
                    : AspectRatio(
                        aspectRatio: controller.value.aspectRatio,
                        child: VideoPlayer(controller),
                      ),
              ),
            ),
            if (controller != null && controller.value.isInitialized)
              ValueListenableBuilder<VideoPlayerValue>(
                valueListenable: controller,
                builder:
                    (BuildContext context, VideoPlayerValue value, Widget? _) {
                      return Column(
                        children: <Widget>[
                          VideoProgressIndicator(
                            controller,
                            allowScrubbing: true,
                          ),
                          const SizedBox(height: 8),
                          Wrap(
                            spacing: 8,
                            crossAxisAlignment: WrapCrossAlignment.center,
                            children: <Widget>[
                              IconButton(
                                icon: Icon(
                                  value.isPlaying
                                      ? Icons.pause
                                      : Icons.play_arrow,
                                ),
                                onPressed: () => value.isPlaying
                                    ? controller.pause()
                                    : controller.play(),
                              ),
                              Text(
                                '${value.position.inSeconds}s / '
                                '${value.duration.inSeconds}s',
                              ),
                              IconButton(
                                icon: Icon(
                                  value.isLooping
                                      ? Icons.repeat_one
                                      : Icons.repeat,
                                ),
                                onPressed: () =>
                                    controller.setLooping(!value.isLooping),
                              ),
                              if (_audioTracks.length > 1)
                                DropdownButton<String>(
                                  value: _audioTracks
                                      .firstWhere(
                                        (VideoAudioTrack t) => t.isSelected,
                                        orElse: () => _audioTracks.first,
                                      )
                                      .id,
                                  items: _audioTracks
                                      .map(
                                        (VideoAudioTrack t) =>
                                            DropdownMenuItem<String>(
                                              value: t.id,
                                              child: Text(
                                                t.label ?? t.language ?? t.id,
                                              ),
                                            ),
                                      )
                                      .toList(),
                                  onChanged: (String? id) async {
                                    if (id == null) return;
                                    await controller.selectAudioTrack(id);
                                    final List<VideoAudioTrack> refreshed =
                                        await controller.getAudioTracks();
                                    if (mounted) {
                                      setState(() => _audioTracks = refreshed);
                                    }
                                  },
                                ),
                            ],
                          ),
                        ],
                      );
                    },
              ),
          ],
        ),
      ),
    );
  }
}
