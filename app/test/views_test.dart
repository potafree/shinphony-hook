import 'package:flutter/material.dart';
import 'package:flutter_test/flutter_test.dart';
import 'package:shinphony_hook_app/src/app.dart';
import 'package:shinphony_hook_app/src/hook_cli.dart';
import 'package:shinphony_hook_app/src/hook_model.dart';
import 'package:shinphony_hook_app/src/login_item.dart';
import 'package:shinphony_hook_app/src/models.dart';
import 'package:shinphony_hook_app/src/screen_host.dart';

class FakeSource implements HookSource {
  ScreenStatus status;
  List<Pairing> list;
  String? failWith;
  bool oldHook = false;
  FakeSource(this.status, [this.list = const []]);
  @override
  String get cliPath => '/opt/hook/shinphony-hook';
  @override
  Future<String> version() async => '0.1.0-test';
  int sequence = 0;
  @override
  Future<BuildInfo> buildInfo() async => BuildInfo(sequence: sequence, platform: 'darwin-arm64');
  int screenCalls = 0;
  @override
  Future<ScreenStatus> screenStatus() async {
    screenCalls++;
    if (oldHook) throw const CliUnsupported('usage: shinphony-hook [flags] init|status');
    if (failWith != null) throw Exception(failWith);
    return status;
  }

  @override
  Future<List<Pairing>> pairings() async {
    if (oldHook) throw const CliUnsupported('pairings: unexpected output');
    return list;
  }

  final retired = <String>[];
  String? retireFails;
  @override
  Future<void> retirePairing(String profile) async {
    if (retireFails != null) throw Exception(retireFails);
    retired.add(profile);
    list = list.where((p) => p.profile != profile).toList();
  }
}

class FakeHost implements ScreenHostControl {
  @override
  bool get available => true;
  final toggles = <bool>[];
  @override
  Future<void> setEnabled(bool on) async {
    if (failWith != null) throw ScreenHostFailure(failWith!);
    toggles.add(on);
    final h = hostStatus;
    if (h != null) hostStatus = status(enabled: on, screen: h.screenPermission, input: h.inputPermission);
  }

  String? failWith;
  int refreshes = 0;
  ScreenStatus? hostStatus;
  @override
  Future<ScreenStatus?> refresh() async {
    refreshes++;
    return hostStatus;
  }
  final requests = <String>[];
  String? grantFails;
  @override
  Future<void> requestScreenRecording() async {
    if (grantFails != null) throw ScreenHostFailure(grantFails!);
    requests.add('screen');
  }
  @override
  Future<void> requestAccessibility() async => requests.add('input');
}

class FakeLogin implements LoginItem {
  LoginItemState state;
  final sets = <bool>[];
  FakeLogin(this.state);
  @override
  Future<LoginItemState> status() async => state;
  @override
  Future<void> setEnabled(bool on) async {
    sets.add(on);
    state = on ? LoginItemState.on : LoginItemState.off;
  }
}

ScreenStatus status({bool installed = true, bool running = true, bool enabled = true, bool screen = true,
        bool input = true, String desktop = 'active', List<int> ports = const [47310]}) =>
    ScreenStatus.fromJson({
      'v': 1, 'installed': installed, 'running': running, 'enabled': enabled,
      'permissions': {'screen': screen, 'input': input}, 'desktop': desktop, 'ports': ports,
    });

Future<HookModel> pump(WidgetTester t, HookSource? src,
    {ScreenHostControl? host, LoginItem? login, bool macos = true, bool linux = false, String? sessionType, int tab = 0}) async {
  final model = HookModel(src, host: host ?? const UnavailableScreenHost(), login: login, macos: macos && !linux,
      linux: linux, sessionType: sessionType);
  await model.refresh();
  t.view.physicalSize = const Size(900, 640);
  t.view.devicePixelRatio = 1;
  addTearDown(t.view.reset);
  await t.pumpWidget(HookApp(model: model, initialTab: tab));
  await t.pumpAndSettle();
  return model;
}

void main() {
  testWidgets('status shows the Hook version and paired phones', (t) async {
    final src = FakeSource(status(), [
      Pairing.fromJson({'profile': 'phone-a', 'lane': 'relay', 'private': false, 'created': '2026-11-30T10:00:00Z',
        'last': {'code': 'delivered', 'at': '2026-12-01T08:00:00Z'}}),
    ]);
    await pump(t, src);
    expect(find.textContaining('0.1.0-test'), findsOneWidget);
    expect(find.textContaining('phone-a'), findsOneWidget);
    expect(find.textContaining('delivered'), findsOneWidget);
  });

  testWidgets('no Hook on this computer', (t) async {
    await pump(t, null);
    expect(find.textContaining('Hook is not installed'), findsOneWidget);
  });

  testWidgets('remote screen: ready', (t) async {
    await pump(t, FakeSource(status()), tab: 1);
    expect(find.text('Ready'), findsOneWidget);
    expect(find.textContaining('47310'), findsOneWidget);
    expect(find.text('Open System Settings'), findsNothing);
  });

  testWidgets('remote screen: missing grants link to System Settings on macOS', (t) async {
    await pump(t, FakeSource(status(screen: false, input: false)), tab: 1);
    expect(find.text('Screen Recording'), findsOneWidget);
    expect(find.text('Accessibility'), findsOneWidget);
    expect(find.text('Open System Settings'), findsNWidgets(2));
  });

  testWidgets('remote screen: no macOS links elsewhere', (t) async {
    await pump(t, FakeSource(status(screen: false, input: false)), tab: 1, macos: false);
    expect(find.text('Open System Settings'), findsNothing);
  });

  testWidgets('remote screen: locked desktop', (t) async {
    await pump(t, FakeSource(status(desktop: 'locked')), tab: 1);
    expect(find.textContaining('locked'), findsWidgets);
  });

  testWidgets('remote screen: the switch drives the host', (t) async {
    final host = FakeHost();
    await pump(t, FakeSource(status(enabled: false)), tab: 1, host: host);
    await t.tap(find.byType(Switch));
    await t.pumpAndSettle();
    expect(host.toggles, [true]);
  });

  testWidgets('remote screen: a refresh asks the host to re-check first', (t) async {
    final host = FakeHost();
    await pump(t, FakeSource(status()), tab: 1, host: host);
    expect(host.refreshes, 1);
  });

  testWidgets('remote screen: a host refusal is shown', (t) async {
    final host = FakeHost()..failWith = 'no grant';
    await pump(t, FakeSource(status(enabled: false)), tab: 1, host: host);
    await t.tap(find.byType(Switch));
    await t.pumpAndSettle();
    expect(find.textContaining('no grant'), findsOneWidget);
  });

  testWidgets('remote screen: switch disabled without a host in this build', (t) async {
    await pump(t, FakeSource(status(enabled: false)), tab: 1);
    final sw = t.widget<Switch>(find.byType(Switch));
    expect(sw.onChanged, isNull);
  });

  testWidgets('a failing CLI shows the error, not a crash', (t) async {
    final src = FakeSource(status())..failWith = 'boom';
    await pump(t, src, tab: 1);
    expect(find.textContaining('boom'), findsOneWidget);
  });

  testWidgets('about names the CLI path and license', (t) async {
    await pump(t, FakeSource(status()), tab: 2);
    expect(find.text('/opt/hook/shinphony-hook'), findsOneWidget);
    expect(find.textContaining('Apache-2.0'), findsOneWidget);
  });

  testWidgets('status: open at login is off by default and switches on', (t) async {
    final login = FakeLogin(LoginItemState.off);
    await pump(t, FakeSource(status()), login: login);
    expect(find.text('Open at login'), findsOneWidget);
    final sw = find.byKey(const Key('login-item'));
    expect(t.widget<Switch>(sw).value, isFalse);
    await t.tap(sw);
    await t.pumpAndSettle();
    expect(login.sets, [true]);
    expect(t.widget<Switch>(sw).value, isTrue);
  });

  testWidgets('status: login item waiting for approval on macOS', (t) async {
    await pump(t, FakeSource(status()), login: FakeLogin(LoginItemState.needsApproval));
    expect(find.textContaining('Login Items'), findsWidgets);
  });

  testWidgets('status: no login switch where unsupported', (t) async {
    await pump(t, FakeSource(status()), login: FakeLogin(LoginItemState.unsupported));
    expect(find.text('Open at login'), findsNothing);
  });

  Pairing phone(String name) => Pairing.fromJson({'profile': name, 'lane': 'relay', 'created': '2026-11-30T10:00:00Z'});

  testWidgets('retire asks first; cancel keeps the pairing', (t) async {
    final src = FakeSource(status(), [phone('phone-a'), phone('phone-b')]);
    await pump(t, src);
    await t.tap(find.byKey(const Key('retire-phone-a')));
    await t.pumpAndSettle();
    expect(find.textContaining('Retire phone-a?'), findsOneWidget);
    await t.tap(find.text('Cancel'));
    await t.pumpAndSettle();
    expect(src.retired, isEmpty);
    expect(find.textContaining('phone-a'), findsOneWidget);
  });

  testWidgets('retire after confirming removes the phone from the list', (t) async {
    final src = FakeSource(status(), [phone('phone-a'), phone('phone-b')]);
    await pump(t, src);
    await t.tap(find.byKey(const Key('retire-phone-a')));
    await t.pumpAndSettle();
    await t.tap(find.widgetWithText(TextButton, 'Retire'));
    await t.pumpAndSettle();
    expect(src.retired, ['phone-a']);
    expect(find.textContaining('phone-a'), findsNothing);
    expect(find.textContaining('phone-b'), findsOneWidget);
  });

  testWidgets('a failed retire is shown and the list stays', (t) async {
    final src = FakeSource(status(), [phone('phone-a')])..retireFails = 'unknown_profile';
    await pump(t, src);
    await t.tap(find.byKey(const Key('retire-phone-a')));
    await t.pumpAndSettle();
    await t.tap(find.widgetWithText(TextButton, 'Retire'));
    await t.pumpAndSettle();
    expect(find.textContaining('unknown_profile'), findsOneWidget);
    expect(find.byKey(const Key('retire-phone-a')), findsOneWidget);
  });

  testWidgets('remote screen: Allow asks the host for each missing grant', (t) async {
    final host = FakeHost();
    await pump(t, FakeSource(status(screen: false, input: false)), tab: 1, host: host);
    expect(find.text('Allow'), findsNWidgets(2));
    await t.tap(find.byKey(const Key('allow-screen')));
    await t.pumpAndSettle();
    await t.tap(find.byKey(const Key('allow-input')));
    await t.pumpAndSettle();
    expect(host.requests, ['screen', 'input']);
    expect(host.refreshes, greaterThanOrEqualTo(3));
  });

  testWidgets('remote screen: no Allow without a host or outside macOS', (t) async {
    await pump(t, FakeSource(status(screen: false, input: false)), tab: 1);
    expect(find.text('Allow'), findsNothing);
    expect(find.text('Open System Settings'), findsNWidgets(2));
  });

  testWidgets('remote screen on Linux: one desktop portal grant, Allow opens its dialog', (t) async {
    final host = FakeHost();
    await pump(t, FakeSource(status(screen: false, input: false)), tab: 1, host: host, linux: true, sessionType: 'wayland');
    expect(find.text('Desktop Portal (Screen & Input)'), findsOneWidget);
    expect(find.text('Screen Recording'), findsNothing);
    expect(find.text('Accessibility'), findsNothing);
    expect(find.text('Open System Settings'), findsNothing);
    expect(find.text('Allow'), findsOneWidget);
    await t.tap(find.byKey(const Key('allow-portal')));
    await t.pumpAndSettle();
    expect(host.requests, ['screen']);
    expect(find.textContaining('Wayland session'), findsOneWidget);
  });

  testWidgets('remote screen on Linux: granted once covers screen and input', (t) async {
    await pump(t, FakeSource(status()), tab: 1, host: FakeHost(), linux: true, sessionType: 'wayland');
    expect(find.text('Desktop Portal (Screen & Input)'), findsOneWidget);
    expect(find.text('Granted'), findsOneWidget);
    expect(find.text('Allow'), findsNothing);
    expect(find.text('Ready'), findsOneWidget);
  });

  testWidgets('remote screen on Linux: a half grant still offers Allow', (t) async {
    await pump(t, FakeSource(status(input: false)), tab: 1, host: FakeHost(), linux: true, sessionType: 'wayland');
    expect(find.byKey(const Key('allow-portal')), findsOneWidget);
  });

  testWidgets('remote screen on Linux: without the host the grant reads missing', (t) async {
    await pump(t, FakeSource(status(screen: false, input: false)), tab: 1, linux: true, sessionType: 'wayland');
    expect(find.text('Allow'), findsNothing);
    expect(find.text('Missing'), findsOneWidget);
  });

  testWidgets('remote screen on Linux: X11 and unknown sessions say what works', (t) async {
    await pump(t, FakeSource(status(screen: false, input: false)), tab: 1, host: FakeHost(), linux: true, sessionType: 'x11');
    expect(find.textContaining('X11 session'), findsOneWidget);
    expect(find.textContaining('Wayland'), findsWidgets);
    await pump(t, FakeSource(status(screen: false, input: false)), tab: 1, host: FakeHost(), linux: true);
    expect(find.textContaining('Session type unknown'), findsOneWidget);
  });

  testWidgets('remote screen on Linux: a failed grant is shown', (t) async {
    final host = FakeHost()..grantFails = 'The desktop\'s dialog was cancelled.';
    await pump(t, FakeSource(status(screen: false, input: false)), tab: 1, host: host, linux: true, sessionType: 'wayland');
    await t.tap(find.byKey(const Key('allow-portal')));
    await t.pumpAndSettle();
    expect(find.textContaining('dialog was cancelled'), findsOneWidget);
  });

  testWidgets('remote screen on Linux: no one at the desktop', (t) async {
    await pump(t, FakeSource(status(desktop: 'none')), tab: 1, host: FakeHost(), linux: true, sessionType: 'wayland');
    expect(find.textContaining('No graphical session'), findsOneWidget);
  });

  testWidgets('older Hook: remote screen asks for an update, calmly', (t) async {
    await pump(t, FakeSource(status())..oldHook = true, tab: 1);
    expect(find.text('Update Hook to use this'), findsOneWidget);
    expect(find.textContaining('0.1.0-test'), findsOneWidget);
    expect(find.textContaining('usage'), findsNothing);
    expect(find.textContaining('Could not'), findsNothing);
    expect(find.byType(Switch), findsNothing);
  });

  testWidgets('older Hook: paired phones ask for an update, the version still shows', (t) async {
    await pump(t, FakeSource(status())..oldHook = true);
    expect(find.text('Update Hook to use this'), findsOneWidget);
    expect(find.textContaining('0.1.0-test'), findsWidgets);
    expect(find.textContaining('unexpected output'), findsNothing);
  });

  testWidgets('in-process host: the view uses its status, not the CLI', (t) async {
    final host = FakeHost()..hostStatus = ScreenStatus.fromHost({
      'v': 1, 'enabled': true, 'listening': true, 'port': 47310,
      'permissions': {'screen': true, 'input': true}, 'desktop': 'active'});
    final src = FakeSource(status(enabled: false, installed: false));
    await pump(t, src, tab: 1, host: host);
    // The CLI says off and not installed; the host's own word wins.
    expect(find.text('Ready'), findsOneWidget);
    expect(t.widget<Switch>(find.byType(Switch)).value, isTrue);
  });

  testWidgets('in-process host with an older Hook: still switchable, phone note shown', (t) async {
    final host = FakeHost()..hostStatus = ScreenStatus.fromHost({
      'v': 1, 'enabled': false, 'listening': false, 'port': 0,
      'permissions': {'screen': true, 'input': true}, 'desktop': 'active'});
    final src = FakeSource(status())..oldHook = true;
    await pump(t, src, tab: 1, host: host);
    expect(find.text('Update Hook to use this'), findsNothing);
    expect(find.textContaining('Hook does not see this app'), findsNothing);
    expect(find.textContaining('usage'), findsNothing);
    expect(find.textContaining('update Hook'), findsOneWidget);
    final sw = find.byType(Switch);
    expect(t.widget<Switch>(sw).onChanged, isNotNull);
    await t.tap(sw);
    await t.pumpAndSettle();
    expect(host.toggles, [true]);
    expect(t.widget<Switch>(sw).value, isTrue);
  });

  testWidgets('a host that answers no status (older runner) falls back to the CLI', (t) async {
    final host = FakeHost(); // refresh returns null
    final src = FakeSource(status());
    await pump(t, src, tab: 1, host: host);
    expect(src.screenCalls, greaterThan(0));
    expect(find.text('Ready'), findsOneWidget);
  });

  testWidgets('status: a release Hook shows its release and the binary in use', (t) async {
    final src = FakeSource(status())..sequence = 2026113001;
    await pump(t, src);
    expect(find.text('hook-v2026113001'), findsOneWidget);
    expect(find.textContaining('0.1.0-test'), findsNothing);
    expect(find.textContaining('shinphony-hook'), findsOneWidget); // the CLI path, shortened
  });

  testWidgets('status: a development build shows its version', (t) async {
    await pump(t, FakeSource(status()));
    expect(find.textContaining('0.1.0-test'), findsOneWidget);
  });

  testWidgets('pairing rows: no full 40-hex id, short id and paired date instead', (t) async {
    const id = '0123456789abcdef0123456789abcdef01234567';
    await pump(t, FakeSource(status(), [
      Pairing.fromJson({'profile': id, 'lane': 'relay', 'created': '2026-11-30T10:00:00Z',
        'last': {'code': 'accepted', 'at': '2026-12-01T08:00:00Z'}}),
    ]));
    expect(find.textContaining(id), findsNothing);
    expect(find.textContaining('01234567'), findsOneWidget);
    expect(find.textContaining('Phone paired'), findsOneWidget);
    expect(find.textContaining('Last: accepted'), findsOneWidget);
    expect(find.byKey(const Key('retire-$id')), findsOneWidget);
  });

  testWidgets('one Hook version everywhere: Status and Remote screen agree', (t) async {
    final host = FakeHost()..hostStatus = ScreenStatus.fromHost({
      'v': 1, 'enabled': false, 'listening': false, 'port': 0,
      'permissions': {'screen': true, 'input': true}, 'desktop': 'active'});
    final src = FakeSource(status())
      ..oldHook = true
      ..sequence = 2026113001;
    await pump(t, src, host: host);
    expect(find.text('hook-v2026113001'), findsOneWidget);
    await t.tap(find.text('Remote screen'));
    await t.pumpAndSettle();
    expect(find.textContaining('installed: hook-v2026113001, needs hook-v2026120301 or later'), findsOneWidget);
    expect(find.textContaining('0.1.0-test'), findsNothing);
  });

  testWidgets('one Hook version everywhere: the Update card too', (t) async {
    final src = FakeSource(status())
      ..oldHook = true
      ..sequence = 2026113001;
    await pump(t, src, tab: 1);
    expect(find.textContaining('hook-v2026113001'), findsOneWidget);
    expect(find.textContaining('0.1.0-test'), findsNothing);
  });

  testWidgets('never paired: a calm empty state with how to pair', (t) async {
    await pump(t, FakeSource(status(), []));
    expect(find.text('No phones paired yet'), findsOneWidget);
    expect(find.textContaining('Shinphony app > this computer > Notifications'), findsOneWidget);
    expect(find.textContaining('Could not'), findsNothing);
  });
}
