// The 0.5-style tray/window API, kept by these packages as a bridge.
// ignore_for_file: deprecated_member_use
import 'dart:async';
import 'dart:io';

import 'package:flutter/material.dart';
import 'package:tray_manager/legacy.dart';
import 'package:window_manager/legacy.dart';

import 'src/app.dart';
import 'src/app_quit.dart';
import 'src/cli_locator.dart';
import 'src/hook_cli.dart';
import 'src/hook_model.dart';
import 'src/login_item.dart';
import 'src/permission_guide.dart';
import 'src/screen_host.dart';
import 'src/state_dir.dart';
import 'src/updates.dart';
import 'src/views/remote_screen_view.dart' show openWithSystem;

/// How often the window's numbers are refreshed from the CLI.
const refreshEvery = Duration(seconds: 10);

Future<void> main(List<String> args) async {
  WidgetsFlutterBinding.ensureInitialized();
  await windowManager.ensureInitialized();

  final stateDir = resolveStateDir(args, Platform.environment, platformHome(), windows: Platform.isWindows);

  String? findCli() => locateHookCli(
      env: Platform.environment,
      stateDir: stateDir,
      windows: Platform.isWindows,
      serviceDefinition: platformServiceDefinition);
  final cli = findCli();
  final host = await MethodChannelScreenHost.connect();
  final hookCli = cli == null ? null : HookCli(cli, stateDir: stateDir);
  late final HookModel model;
  final updates = hookCli == null
      ? null
      : Updates(hookCli, onUpdated: () {
          // The updated Hook names its new binary in cli.json.
          final path = findCli();
          if (path != null && path != model.source?.cliPath) {
            final next = HookCli(path, stateDir: stateDir);
            model.updates?.cli = next;
            model.replaceSource(next);
          }
        });
  model = HookModel(hookCli, host: host, login: platformLoginItem(), updates: updates, macos: Platform.isMacOS,
      linux: Platform.isLinux, sessionType: Platform.environment['XDG_SESSION_TYPE']);
  if (updates != null) unawaited(updates.load());
  unawaited(model.refresh());
  Timer.periodic(refreshEvery, (_) => model.refresh());

  final tabRequests = ValueNotifier<int?>(null);
  PermissionGuide? guide;
  Timer? guideWatch;
  // The permission guide: in front, on Remote screen, asking for the grant, then
  // watching (1 Hz) for the user to give it.
  Future<void> showPermissions() async {
    tabRequests.value = null;
    tabRequests.value = initialTabFor(const [showPermissionsFlag]);
    await windowManager.show();
    await windowManager.focus();
    final g = guide ??= PermissionGuide(
        model: model,
        openUrl: openWithSystem,
        relaunch: () async {
          if (stateDir != null) await relaunchMacApp(stateDir);
          await _quitApp();
        });
    await g.start();
    guideWatch ??= Timer.periodic(const Duration(seconds: 1), (t) async {
      await g.tick();
      if (g.finished) {
        t.cancel();
        guideWatch = null;
        guide = null;
      }
    });
  }

  await windowManager.waitUntilReadyToShow(
    const WindowOptions(
      size: Size(760, 520),
      minimumSize: Size(620, 420),
      title: 'Shinphony Hook',
      center: true,
      skipTaskbar: false,
    ),
    () async {
      // Closing the window keeps the app in the menu bar / tray.
      await windowManager.setPreventClose(true);
      // Started at login: only the menu bar / tray icon.
      if (startsHidden(args)) return;
      await windowManager.show();
      await windowManager.focus();
      if (showPermissionsRequested(args)) unawaited(showPermissions());
    },
  );
  await _Tray(model).install();
  // `screen prompt-permissions` while this app already runs.
  if (stateDir != null) {
    Timer.periodic(const Duration(seconds: 1), (_) async {
      if (await consumeShowPermissionsRequest(stateDir)) unawaited(showPermissions());
    });
  }
  runApp(HookApp(model: model, initialTab: initialTabFor(args), tabRequests: tabRequests));
}

Future<void> _quitApp() => AppQuit(
      macos: Platform.isMacOS,
      removeTray: trayManager.destroy,
      closeWindow: () async {
        await windowManager.setPreventClose(false);
        await windowManager.destroy();
      },
      hardExit: () => exit(0),
    ).quit();

class _Tray with TrayListener, WindowListener {
  final HookModel model;
  _Tray(this.model);

  Future<void> install() async {
    await trayManager.setIcon(
      Platform.isMacOS
          ? 'assets/tray/tray_template.png'
          : Platform.isWindows
              ? 'assets/tray/tray.ico'
              : 'assets/tray/tray.png',
      isTemplate: Platform.isMacOS,
    );
    await trayManager.setToolTip('Shinphony Hook');
    await trayManager.setContextMenu(Menu(items: [
      MenuItem(key: 'open', label: 'Open Shinphony Hook', onClick: (_) => _show()),
      MenuItem.separator(),
      MenuItem(key: 'quit', label: 'Quit', onClick: (_) => _quit()),
    ]));
    trayManager.addListener(this);
    windowManager.addListener(this);
  }

  Future<void> _show() async {
    await windowManager.show();
    await windowManager.focus();
    unawaited(model.refresh());
  }

  Future<void> _quit() => _quitApp();

  @override
  void onTrayIconMouseDown() => trayManager.popUpContextMenu();

  @override
  void onTrayIconRightMouseDown() => trayManager.popUpContextMenu();

  @override
  void onWindowClose() => windowManager.hide();
}
