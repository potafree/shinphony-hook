# Screen host for macOS

Swift package with the macOS screen host of the Hook App
([protocol](../../docs/screen-protocol.md), [CLI handoff](../../docs/screen-host.md)).

- `ShinphonyScreenHost`: capture (ScreenCaptureKit), encoder (VideoToolbox), input (CGEvent), the loopback
  server on 47310-47319, the ticket watcher and `ScreenHostController`.
- `ShinphonyScreenClient`: a reference client (decoder included), used by the tests and benches.

macOS 12.3 or later.

## In the Hook App

```swift
import ShinphonyScreenHost

// stateDirectory: the Hook state dir the CLI reports.
let host = ScreenHostController(stateDirectory: stateDirectory)
host.start()                 // at launch: restores the user's switch, takes tickets, writes status.json
host.setEnabled(true)        // the user's switch
host.refresh()               // after the permission guide or on activation
host.shutdown()              // at quit
MacScreenHostPermissions.requestScreenRecording()   // only from the user's own action
MacScreenHostPermissions.requestAccessibility()
```

The app is signed with a Developer ID, hardened runtime and the stable bundle id `net.potafree.shinphony.hook`, so
the Screen Recording and Accessibility grants survive updates.

## Tests

```sh
swift test
```

The real-host checks in `RealScreenHostTests` are skipped unless asked for: they need a running Hook App with the
screen host on and `SHINPHONY_SH_STATE_DIR` naming its state dir, plus one of `SHINPHONY_SH_REAL_SECONDS`,
`SHINPHONY_SH_REAL_REGION`, `SHINPHONY_SH_REAL_CARET` or `SHINPHONY_SH_REAL_TEXT`. They send no input except the
text check, which types only into its own bench window (`swift Bench/bench_text.swift <dir>`).

## End-to-end target

`swift run e2e_target --work-dir DIR [--windowed WxH] [--set-clipboard TEXT]`
opens an AppKit window that paints a 60 Hz frame counter, six colour swatches
and click targets, has a plain text field, and records what reaches it in DIR
(`ready.json`, `lost`, `events.jsonl`, `typed.txt`, `status.json`), the same
files the Linux and Windows targets write. It reads nothing and sends nothing.
`native/screen-host-core/tools/run_screen_e2e.py` judges the files. Its
recorder and command line are the `ShinphonyE2ETarget` library, tested by
`swift test --filter ShinphonyE2ETargetTests`.
