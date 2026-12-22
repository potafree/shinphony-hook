import 'dart:io';

import 'hook_model.dart';
import 'login_item.dart';
import 'views/remote_screen_view.dart';

/// `shinphony-hook screen prompt-permissions` opens the app with this flag (no
/// `--background`): in front, on the Remote screen tab, asking for the grants.
/// An app that already runs is told through [showPermissionsRequestName]
/// in `<state>/screen-host/`.
const showPermissionsFlag = '--show-permissions';
const showPermissionsRequestName = 'show-permissions';

bool showPermissionsRequested(List<String> args) => args.contains(showPermissionsFlag);

/// The Remote screen tab (the rail's second item) when asked for permissions.
int initialTabFor(List<String> args) => showPermissionsRequested(args) ? 1 : 0;

/// Started at login or by the CLI without a window, unless a permission guide
/// was asked for.
bool startsHidden(List<String> args) => launchedInBackground(args) && !showPermissionsRequested(args);

/// True once per request file the CLI left in the state directory.
Future<bool> consumeShowPermissionsRequest(String stateDir) async {
  final f = File('$stateDir${Platform.pathSeparator}screen-host${Platform.pathSeparator}$showPermissionsRequestName');
  try {
    if (!f.existsSync()) return false;
    await f.delete();
    return true;
  } on FileSystemException {
    return false;
  }
}

/// Asks for the screen grant once and then watches for the user to give it.
///
/// macOS: registers the app in the Screen Recording list, opens that pane, and
/// when the user turns it on restarts the app once (a grant only applies to a
/// process started after it) so status.json reports it with no manual quit.
/// Linux: asks the desktop portal, whose dialog is the grant.
class PermissionGuide {
  final HookModel model;
  final UrlOpener openUrl;
  final Future<void> Function() relaunch;
  bool _started = false;
  bool _relaunched = false;
  bool _grantedAtStart = false;

  PermissionGuide({required this.model, required this.openUrl, required this.relaunch});

  bool get _granted => model.macos
      ? model.screen.screenPermission
      : model.screen.screenPermission && model.screen.inputPermission;

  /// Done: nothing left to ask or watch.
  bool get finished => !model.host.available || _relaunched || (_started && _granted);

  Future<void> start() async {
    if (_started || !model.host.available) return;
    _started = true;
    await model.refresh();
    _grantedAtStart = _granted;
    if (_grantedAtStart) return;
    await model.requestGrant(screen: true);
    if (model.macos) await openUrl(macScreenRecordingPane);
  }

  /// One watch step (1 Hz): re-reads the grants.
  Future<void> tick() async {
    if (!_started || _relaunched || _grantedAtStart || !model.host.available) return;
    await model.refresh();
    if (model.macos && model.screen.screenPermission) {
      _relaunched = true;
      await relaunch();
    }
  }
}

/// macOS: starts this app again from its bundle once the running one has had
/// a second to quit, with the same state directory.
Future<void> relaunchMacApp(String stateDir) async {
  final exe = Platform.resolvedExecutable; // <bundle>/Contents/MacOS/<name>
  final i = exe.indexOf('.app/Contents/MacOS/');
  if (i < 0) return;
  final bundle = exe.substring(0, i + 4);
  await Process.start('/bin/sh', ['-c', 'sleep 1; exec /usr/bin/open -a "\$0" --args --state-dir "\$1"', bundle, stateDir],
      mode: ProcessStartMode.detached);
}
