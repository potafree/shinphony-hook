import 'package:flutter/foundation.dart';
import 'package:flutter/material.dart';

import 'hook_model.dart';
import 'tokens.dart';
import 'views/about_view.dart';
import 'views/remote_screen_view.dart';
import 'views/status_view.dart';

class HookApp extends StatelessWidget {
  final HookModel model;
  final int initialTab;

  /// A later request to show another tab (the CLI asking for permissions).
  final ValueListenable<int?>? tabRequests;
  const HookApp({super.key, required this.model, this.initialTab = 0, this.tabRequests});

  @override
  Widget build(BuildContext context) => MaterialApp(
        title: 'Shinphony Hook',
        debugShowCheckedModeBanner: false,
        theme: Tok.theme(),
        home: HookShell(model: model, initialTab: initialTab, tabRequests: tabRequests),
      );
}

class HookShell extends StatefulWidget {
  final HookModel model;
  final int initialTab;
  final ValueListenable<int?>? tabRequests;
  const HookShell({super.key, required this.model, this.initialTab = 0, this.tabRequests});
  @override
  State<HookShell> createState() => _HookShellState();
}

class _HookShellState extends State<HookShell> {
  late int tab = widget.initialTab;

  @override
  void initState() {
    super.initState();
    widget.tabRequests?.addListener(_tabRequested);
  }

  @override
  void dispose() {
    widget.tabRequests?.removeListener(_tabRequested);
    super.dispose();
  }

  void _tabRequested() {
    final t = widget.tabRequests?.value;
    if (t != null && t != tab) setState(() => tab = t);
  }

  static const _tabs = [
    (Icons.monitor_heart_outlined, 'Status'),
    (Icons.desktop_windows_outlined, 'Remote screen'),
    (Icons.info_outline, 'About'),
  ];

  @override
  Widget build(BuildContext context) {
    return Scaffold(
      body: ListenableBuilder(
        listenable: widget.model,
        builder: (context, _) {
          final m = widget.model;
          return Row(children: [
            Container(
              width: 200,
              color: Tok.frame,
              padding: const EdgeInsets.all(Tok.md),
              child: Column(crossAxisAlignment: CrossAxisAlignment.stretch, children: [
                const Padding(
                  padding: EdgeInsets.fromLTRB(Tok.sm, Tok.lg, Tok.sm, Tok.lg),
                  child: Text('Shinphony Hook', style: Tok.title),
                ),
                for (final (i, t) in _tabs.indexed) _railItem(i, t.$1, t.$2),
                const Spacer(),
                Align(
                  alignment: Alignment.centerLeft,
                  child: IconButton(
                    tooltip: 'Refresh',
                    color: Tok.text2,
                    icon: const Icon(Icons.refresh, size: 20),
                    onPressed: m.refresh,
                  ),
                ),
              ]),
            ),
            Expanded(
              child: !m.hookInstalled
                  ? const _NoHook()
                  : switch (tab) {
                      0 => StatusView(model: m),
                      1 => RemoteScreenView(model: m),
                      _ => AboutView(model: m),
                    },
            ),
          ]);
        },
      ),
    );
  }

  Widget _railItem(int i, IconData icon, String label) {
    final active = i == tab;
    return Padding(
      padding: const EdgeInsets.only(bottom: Tok.xs),
      child: Material(
        color: active ? Color.alphaBlend(Tok.text.withValues(alpha: 0.08), Tok.raised) : Colors.transparent,
        borderRadius: BorderRadius.circular(999),
        child: InkWell(
          borderRadius: BorderRadius.circular(999),
          onTap: () => setState(() => tab = i),
          child: SizedBox(
            height: 36,
            child: Row(children: [
              const SizedBox(width: Tok.md),
              Icon(icon, size: 18, color: active ? Tok.text : Tok.text2),
              const SizedBox(width: Tok.md),
              Expanded(
                child: Text(label,
                    maxLines: 1,
                    overflow: TextOverflow.ellipsis,
                    style: Tok.secondary.copyWith(color: active ? Tok.text : Tok.text2)),
              ),
            ]),
          ),
        ),
      ),
    );
  }
}

class _NoHook extends StatelessWidget {
  const _NoHook();
  @override
  Widget build(BuildContext context) => const Padding(
        padding: EdgeInsets.all(Tok.xl),
        child: Column(crossAxisAlignment: CrossAxisAlignment.start, children: [
          Text('Hook is not installed on this computer', style: Tok.pageTitle),
          SizedBox(height: Tok.sm),
          Text('Install Hook from the Shinphony app (server settings), then reopen this window.', style: Tok.secondary),
        ]),
      );
}
