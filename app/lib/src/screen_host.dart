import 'package:flutter/services.dart';

import 'models.dart';

/// The channel the macOS / Windows / Linux runner answers when it links the screen
/// host: `setEnabled(bool)` switches it (returns null); `refresh()` re-checks
/// the grants and desktop, rewrites status.json and returns that status as a
/// map (an older runner returns null).
const screenHostChannelName = 'net.potafree.shinphony.hook/screen-host';

class ScreenHostFailure implements Exception {
  final String message;
  const ScreenHostFailure(this.message);
  @override
  String toString() => message;
}

/// The screen host linked into this app. Without one the switch is shown but
/// cannot be changed.
abstract interface class ScreenHostControl {
  bool get available;
  Future<void> setEnabled(bool on);

  /// The host's own status, or null when it does not give one.
  Future<ScreenStatus?> refresh();

  /// Ask for the grant: macOS lists the app in System Settings; on Linux both
  /// open the desktop portal's dialog for the one screen and input grant.
  /// Only ever sent from the user's own button.
  Future<void> requestScreenRecording();
  Future<void> requestAccessibility();
}

class UnavailableScreenHost implements ScreenHostControl {
  const UnavailableScreenHost();
  @override
  bool get available => false;
  @override
  Future<void> setEnabled(bool on) async {}
  @override
  Future<ScreenStatus?> refresh() async => null;
  @override
  Future<void> requestScreenRecording() async {}
  @override
  Future<void> requestAccessibility() async {}
}

class MethodChannelScreenHost implements ScreenHostControl {
  static const _channel = MethodChannel(screenHostChannelName);
  @override
  final bool available;
  MethodChannelScreenHost._(this.available);

  /// Asks the runner once; a runner without the host has no handler.
  static Future<MethodChannelScreenHost> connect() async {
    try {
      await _channel.invokeMethod<void>('refresh');
      return MethodChannelScreenHost._(true);
    } on MissingPluginException {
      return MethodChannelScreenHost._(false);
    } on PlatformException {
      return MethodChannelScreenHost._(true); // there, but refresh failed
    }
  }

  Future<void> _call(String method, [Object? args]) async {
    if (!available) return;
    try {
      await _channel.invokeMethod<void>(method, args);
    } on PlatformException catch (e) {
      throw ScreenHostFailure(e.message ?? e.code);
    }
  }

  @override
  Future<void> setEnabled(bool on) => _call('setEnabled', on);
  @override
  Future<ScreenStatus?> refresh() async {
    if (!available) return null;
    try {
      final m = await _channel.invokeMethod<Object?>('refresh');
      if (m is! Map) return null;
      final s = ScreenStatus.fromHost(m);
      return s.known ? s : null;
    } on PlatformException catch (e) {
      throw ScreenHostFailure(e.message ?? e.code);
    }
  }
  @override
  Future<void> requestScreenRecording() => _call('requestScreenRecording');
  @override
  Future<void> requestAccessibility() => _call('requestAccessibility');
}
