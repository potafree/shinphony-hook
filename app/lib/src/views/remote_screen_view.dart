import 'dart:io';

import 'package:flutter/material.dart';

import '../hook_model.dart';
import '../models.dart';
import '../tokens.dart';

/// macOS System Settings panes for the two grants (public Apple URL scheme).
const macScreenRecordingPane = 'x-apple.systempreferences:com.apple.preference.security?Privacy_ScreenCapture';
const macAccessibilityPane = 'x-apple.systempreferences:com.apple.preference.security?Privacy_Accessibility';

typedef UrlOpener = Future<void> Function(String url);

Future<void> openWithSystem(String url) async {
  if (Platform.isMacOS) await Process.run('open', [url]);
}

class RemoteScreenView extends StatelessWidget {
  final HookModel model;
  final UrlOpener openUrl;
  const RemoteScreenView({super.key, required this.model, this.openUrl = openWithSystem});

  (String, Color) _state(ScreenStatus s) {
    if (!s.installed) return ('Hook does not see this app yet', Tok.text3);
    if (!s.enabled) return ('Off', Tok.text3);
    if (s.desktop == DesktopState.none) return ('No one signed in', Tok.warning);
    if (s.desktop == DesktopState.locked) return ('Desktop locked', Tok.warning);
    if (!s.screenPermission) return ('Needs permission', Tok.warning);
    if (s.running && s.ports.isNotEmpty) return ('Ready', Tok.success);
    return ('Not running', Tok.text3);
  }

  @override
  Widget build(BuildContext context) {
    if (model.screenUnsupported && !model.screenFromHost) {
      return ListView(padding: const EdgeInsets.all(Tok.xl), children: [
        const Text('Remote screen', style: Tok.pageTitle),
        const SizedBox(height: Tok.lg),
        UpdateHookCard(version: model.hookVersionLabel),
      ]);
    }
    final s = model.screen;
    final (label, color) = _state(s);
    return ListView(
      padding: const EdgeInsets.all(Tok.xl),
      children: [
        const Text('Remote screen', style: Tok.pageTitle),
        const SizedBox(height: Tok.xs),
        const Text('Lets your paired phone see and control this desktop over SSH.', style: Tok.secondary),
        if (model.screenError != null) ...[
          const SizedBox(height: Tok.lg),
          Text('Could not read the screen status: ${model.screenError}', style: Tok.secondary.copyWith(color: Tok.danger)),
        ],
        if (model.screenFromHost && model.screenUnsupported) ...[
          const SizedBox(height: Tok.lg),
          Text(
            'Your phone can connect once you update Hook on this computer '
            '(installed: ${model.hookVersionLabel ?? 'unknown'}, needs hook-v$firstScreenRelease or later).',
            style: Tok.secondary.copyWith(color: Tok.warning),
          ),
        ],
        if (model.hostError != null) ...[
          const SizedBox(height: Tok.lg),
          Text('The screen host did not do that: ${model.hostError}', style: Tok.secondary.copyWith(color: Tok.danger)),
        ],
        const SizedBox(height: Tok.lg),
        TokCard(
          child: Row(children: [
            Expanded(
              child: Column(crossAxisAlignment: CrossAxisAlignment.start, children: [
                const Text('Allow remote screen', style: Tok.title),
                const SizedBox(height: Tok.xs),
                Row(children: [StatusDot(color), const SizedBox(width: Tok.sm), Text(label, style: Tok.secondary)]),
                if (s.running && s.ports.isNotEmpty) ...[
                  const SizedBox(height: Tok.xs),
                  Text('Listening on port ${s.ports.join(', ')}, this computer only', style: Tok.caption),
                ],
                if (!model.host.available) ...[
                  const SizedBox(height: Tok.xs),
                  const Text('The screen host is not part of this build.', style: Tok.caption),
                ],
              ]),
            ),
            Switch(
              value: s.enabled,
              onChanged: model.host.available ? model.setScreenEnabled : null,
            ),
          ]),
        ),
        const SectionLabel('Permissions'),
        if (model.linux) ..._linuxGrant(s) else TokCard(
          child: Column(children: [
            _grant(model.macos ? 'Screen Recording' : 'Screen capture', s.screenPermission, macScreenRecordingPane, screen: true),
            const Divider(height: Tok.xl),
            _grant(model.macos ? 'Accessibility' : 'Input control', s.inputPermission, macAccessibilityPane, screen: false),
          ]),
        ),
        if (model.macos && !(s.screenPermission && s.inputPermission))
          const Padding(
            padding: EdgeInsets.only(top: Tok.sm),
            child: Text('Turn on Shinphony Hook in each list, then come back here.', style: Tok.caption),
          ),
        const SectionLabel('Desktop'),
        TokCard(
          child: Column(crossAxisAlignment: CrossAxisAlignment.start, children: [
            Text(_desktop(s.desktop), style: Tok.body),
            if (model.linux) ...[
              const SizedBox(height: Tok.xs),
              Text(_session(model.sessionType), style: Tok.caption),
            ],
          ]),
        ),
      ],
    );
  }

  String _desktop(DesktopState d) => switch (d) {
        DesktopState.active => 'Signed in and unlocked',
        DesktopState.locked => 'Signed in, screen locked. Unlock it to share the screen.',
        DesktopState.none => model.linux
            ? 'No graphical session for this user at this computer (only SSH, or someone else is in front)'
            : 'No one is signed in at this computer',
        DesktopState.unknown => 'Unknown',
      };

  String _session(String? type) => switch (type?.toLowerCase()) {
        'wayland' => 'Wayland session: the desktop portal shares the screen and passes input.',
        'x11' => 'X11 session: remote screen is made for Wayland. If Allow does not work here, '
            'sign in with a Wayland session (KDE Plasma or GNOME).',
        _ => 'Session type unknown (XDG_SESSION_TYPE is not set).',
      };

  /// Linux: one grant from the desktop portal covers the screen and input
  /// (RemoteDesktop + ScreenCast); the desktop remembers it.
  List<Widget> _linuxGrant(ScreenStatus s) {
    final granted = s.screenPermission && s.inputPermission;
    return [
      TokCard(
        child: Row(children: [
          StatusDot(granted ? Tok.success : Tok.warning),
          const SizedBox(width: Tok.md),
          const Expanded(child: Text('Desktop Portal (Screen & Input)', style: Tok.body)),
          if (granted)
            const Text('Granted', style: Tok.secondary)
          else if (model.host.available)
            TextButton(
              key: const Key('allow-portal'),
              style: TextButton.styleFrom(foregroundColor: Tok.accent),
              onPressed: () => model.requestGrant(screen: true),
              child: const Text('Allow'),
            )
          else
            const Text('Missing', style: Tok.secondary),
        ]),
      ),
      if (!granted && model.host.available)
        const Padding(
          padding: EdgeInsets.only(top: Tok.sm),
          child: Text(
            "Allow opens your desktop's dialog once: pick the screen and allow remote control. "
            'Your desktop remembers the choice.',
            style: Tok.caption,
          ),
        ),
    ];
  }

  Widget _grant(String name, bool granted, String pane, {required bool screen}) => Row(children: [
        StatusDot(granted ? Tok.success : Tok.warning),
        const SizedBox(width: Tok.md),
        Expanded(child: Text(name, style: Tok.body)),
        if (granted)
          const Text('Granted', style: Tok.secondary)
        else if (model.macos) ...[
          if (model.host.available)
            TextButton(
              key: Key(screen ? 'allow-screen' : 'allow-input'),
              style: TextButton.styleFrom(foregroundColor: Tok.accent),
              onPressed: () => model.requestGrant(screen: screen),
              child: const Text('Allow'),
            ),
          TextButton(
            style: TextButton.styleFrom(foregroundColor: Tok.accent),
            onPressed: () => openUrl(pane),
            child: const Text('Open System Settings'),
          ),
        ] else
          const Text('Missing', style: Tok.secondary),
      ]);
}
