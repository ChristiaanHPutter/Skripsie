// This is a basic Flutter widget test.
//
// To perform an interaction with a widget in your test, use the WidgetTester
// utility in the flutter_test package. For example, you can send tap and scroll
// gestures. You can also use WidgetTester to find child widgets in the widget
// tree, read text, and verify that the values of widget properties are correct.

import 'package:flutter/material.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:temp_controller_app/main.dart';

void main() {
  testWidgets('Sous-Vide app smoke test', (WidgetTester tester) async {
    // Build our app and trigger a frame.
    await tester.pumpWidget(SousVideControllerApp());

    // Verify that the app title is present
    expect(find.text('Sous-Vide Controller App'), findsOneWidget);

    // Verify that we can find the Bluetooth status section
    expect(find.text('Bluetooth Status'), findsOneWidget);

    // Verify initial state shows "Not connected"
    expect(find.text('Not connected'), findsOneWidget);

    // Verify chamber settings are visible
    expect(find.text('Chamber 1'), findsOneWidget);
    expect(find.text('Chamber 2'), findsOneWidget);
    expect(find.text('Chamber 3'), findsOneWidget);
  });
}