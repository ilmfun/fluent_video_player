// Copyright (c) 2026 CHERRY SOFTWARES LLC.
// Licensed under the MIT License. See LICENSE in the project root.

import 'package:fluent_video_player_example/main.dart';
import 'package:flutter_test/flutter_test.dart';

void main() {
  testWidgets('renders example shell cleanly', (WidgetTester tester) async {
    await tester.pumpWidget(const FluentVideoPlayerExampleApp());
    expect(find.text('fluent_video_player'), findsOneWidget);
    expect(find.text('Load'), findsOneWidget);
  });
}
