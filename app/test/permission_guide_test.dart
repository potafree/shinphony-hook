import 'dart:io';

import 'package:flutter_test/flutter_test.dart';
import 'package:shinphony_hook_app/src/hook_model.dart';
import 'package:shinphony_hook_app/src/models.dart';
import 'package:shinphony_hook_app/src/permission_guide.dart';
import 'package:shinphony_hook_app/src/screen_host.dart';

/// A host whose Screen Recording grant the test flips.
class FakeHost implements ScreenHostControl {
  bool screenGranted = false;
  int screenRequests = 0;
  int refreshes = 0;
  @override
  bool get available => true;
  @override
  Future<void> setEnabled(bool on) async {}
  @override
  Future<ScreenStatus?> refresh() async {
    refreshes++;
    return ScreenStatus(
        known: true, installed: true, running: true, enabled: true, screenPermission: screenGranted,
        desktop: DesktopState.active);
  }

  @override
  Future<void> requestScreenRecording() async => screenRequests++;
  @override
  Future<void> requestAccessibility() async {}
}

void main() {
  test('--show-permissions is its own flag, not --background', () {
    expect(showPermissionsRequested(['--show-permissions', '--state-dir', '/x']), isTrue);
    expect(showPermissionsRequested(['--background', '--state-dir', '/x']), isFalse);
    expect(showPermissionsRequested(const []), isFalse);
  });

  test('--show-permissions opens on the Remote screen tab, nothing else on Status', () {
    expect(initialTabFor(['--show-permissions']), 1);
    expect(initialTabFor(['--background']), 0);
    expect(initialTabFor(const []), 0);
  });

  test('--show-permissions shows the window even with --background', () {
    expect(startsHidden(['--background']), isTrue);
    expect(startsHidden(['--background', '--show-permissions']), isFalse);
    expect(startsHidden(['--show-permissions']), isFalse);
    expect(startsHidden(const []), isFalse);
  });

  test('a request file from the CLI is consumed once', () async {
    final dir = Directory.systemTemp.createTempSync('guide');
    addTearDown(() => dir.deleteSync(recursive: true));
    expect(await consumeShowPermissionsRequest(dir.path), isFalse);
    Directory('${dir.path}/screen-host').createSync();
    File('${dir.path}/screen-host/show-permissions').writeAsStringSync('');
    expect(await consumeShowPermissionsRequest(dir.path), isTrue);
    expect(await consumeShowPermissionsRequest(dir.path), isFalse);
  });

  test('macOS: asks for Screen Recording once, opens the pane once', () async {
    final host = FakeHost();
    final opened = <String>[];
    var relaunched = 0;
    final guide = PermissionGuide(
        model: HookModel(null, host: host, macos: true),
        openUrl: (u) async => opened.add(u),
        relaunch: () async => relaunched++);
    await guide.start();
    await guide.start(); // a second request while the guide is up does not ask again
    expect(host.screenRequests, 1);
    expect(opened, ['x-apple.systempreferences:com.apple.preference.security?Privacy_ScreenCapture']);
    expect(relaunched, 0);
  });

  test('macOS: relaunches once when the user turns Screen Recording on', () async {
    final host = FakeHost();
    var relaunched = 0;
    final guide = PermissionGuide(
        model: HookModel(null, host: host, macos: true), openUrl: (_) async {}, relaunch: () async => relaunched++);
    await guide.start();
    await guide.tick();
    await guide.tick();
    expect(relaunched, 0, reason: 'still not granted');
    host.screenGranted = true;
    await guide.tick();
    await guide.tick();
    expect(relaunched, 1);
  });

  test('macOS: already granted at the start needs no relaunch', () async {
    final host = FakeHost()..screenGranted = true;
    var relaunched = 0;
    final guide = PermissionGuide(
        model: HookModel(null, host: host, macos: true), openUrl: (_) async {}, relaunch: () async => relaunched++);
    await guide.start();
    await guide.tick();
    expect(relaunched, 0);
  });

  test('Linux: asks the portal, opens no settings pane, never relaunches', () async {
    final host = FakeHost();
    final opened = <String>[];
    var relaunched = 0;
    final guide = PermissionGuide(
        model: HookModel(null, host: host, linux: true),
        openUrl: (u) async => opened.add(u),
        relaunch: () async => relaunched++);
    await guide.start();
    host.screenGranted = true;
    await guide.tick();
    expect(host.screenRequests, 1);
    expect(opened, isEmpty);
    expect(relaunched, 0);
  });

  test('a host that is not in this build asks for nothing', () async {
    final guide = PermissionGuide(
        model: HookModel(null, macos: true), openUrl: (_) async => fail('opened'), relaunch: () async => fail('relaunched'));
    await guide.start();
    await guide.tick();
  });
}
