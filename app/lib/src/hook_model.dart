import 'package:flutter/foundation.dart';

import 'hook_cli.dart';
import 'login_item.dart';
import 'models.dart';
import 'screen_host.dart';
import 'updates.dart';

/// The app's view of Hook, refreshed from the CLI.
class HookModel extends ChangeNotifier {
  HookSource? source;
  final Updates? updates;
  final ScreenHostControl host;
  final bool macos;

  /// Linux: the one desktop portal grant (screen and input); [sessionType] is
  /// XDG_SESSION_TYPE (wayland, x11, ...), null when not set.
  final bool linux;
  final String? sessionType;
  final LoginItem? login;
  LoginItemState loginState = LoginItemState.unsupported;
  String? loginError;

  String? version;
  BuildInfo? build;
  ScreenStatus screen = const ScreenStatus();
  List<Pairing> pairings = const [];
  String? screenError;
  /// The installed Hook predates these commands: the view asks for an update.
  bool screenUnsupported = false;
  bool pairingsUnsupported = false;
  String? hostError;

  /// The screen status came from the host in this app, not from the CLI.
  bool screenFromHost = false;
  String? pairingsError;
  String? retireError;
  bool loaded = false;

  HookModel(this.source, {this.host = const UnavailableScreenHost(), this.login, this.updates, this.macos = false, this.linux = false, this.sessionType});

  /// After an update the CLI may live at a new path.
  void replaceSource(HookSource s) {
    source = s;
    refresh();
  }

  bool get hookInstalled => source != null;

  /// The one Hook version every view shows: the release of the binary in use
  /// (build-info), the version string only for a development build.
  String? get hookVersionLabel =>
      build?.release ?? (version == null ? null : '$version (development build)');

  Future<void> refresh() async {
    ScreenStatus? fromHost;
    if (host.available) {
      try {
        // Re-checks the grants (the user may have just given one) and, from
        // a current runner, answers with the host's own status.
        fromHost = await host.refresh();
      } catch (e) {
        hostError = '$e';
      }
    }
    screenFromHost = fromHost != null;
    if (fromHost != null) {
      screen = fromHost;
      screenError = null;
    }
    final s = source;
    if (s != null) {
      try {
        version = await s.version();
      } catch (_) {
        version = null;
      }
      try {
        build = await s.buildInfo();
      } catch (_) {
        build = null;
      }
      // With the host in this app the CLI's answer only tells whether this
      // Hook can hand a phone over to it (`screen arm`).
      try {
        final cli = await s.screenStatus();
        if (!screenFromHost) {
          screen = cli;
          screenError = null;
        }
        screenUnsupported = false;
      } on CliUnsupported {
        if (!screenFromHost) screenError = null;
        screenUnsupported = true;
      } catch (e) {
        if (!screenFromHost) screenError = '$e';
      }
      try {
        pairings = await s.pairings();
        pairingsError = null;
        pairingsUnsupported = false;
      } on CliUnsupported {
        pairingsError = null;
        pairingsUnsupported = true;
      } catch (e) {
        pairingsError = '$e';
      }
    }
    final l = login;
    if (l != null) {
      try {
        loginState = await l.status();
      } catch (_) {
        loginState = LoginItemState.unsupported;
      }
    }
    loaded = true;
    notifyListeners();
  }

  /// The user's Allow button: ask the host for a grant, then re-read.
  Future<void> requestGrant({required bool screen}) async {
    if (!host.available) return;
    try {
      await (screen ? host.requestScreenRecording() : host.requestAccessibility());
      hostError = null;
    } catch (e) {
      hostError = '$e';
    }
    await refresh();
  }

  /// Retires a pairing; the caller has asked the user first.
  Future<void> retirePairing(String profile) async {
    final s = source;
    if (s == null) return;
    try {
      await s.retirePairing(profile);
      retireError = null;
    } catch (e) {
      retireError = 'Could not retire $profile: $e';
      notifyListeners();
      return;
    }
    await refresh();
  }

  Future<void> setOpenAtLogin(bool on) async {
    final l = login;
    if (l == null) return;
    try {
      await l.setEnabled(on);
      loginError = null;
      loginState = await l.status();
    } catch (e) {
      loginError = '$e';
    }
    notifyListeners();
  }

  Future<void> setScreenEnabled(bool on) async {
    if (!host.available) return;
    try {
      await host.setEnabled(on);
      hostError = null;
    } catch (e) {
      hostError = '$e';
      notifyListeners();
      return;
    }
    await refresh();
  }
}
