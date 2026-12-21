// The end-to-end target: an AppKit window for automated checks of the macOS
// host. It paints a frame counter that changes every frame (60 Hz), colour
// swatches of known values and click targets, has a plain-text field, and
// records what reaches it (clicks, drags, scrolls, keys, the field's text, the
// clipboard) in a work folder. Same contract as the Linux and Windows
// targets (see ShinphonyE2ETarget/E2ERecorder.swift).
//
//   e2e_target --work-dir DIR [--windowed WxH] [--set-clipboard TEXT]
//
// It reads nothing and sends nothing; it stops when its window closes.
import AppKit
import Foundation
import ShinphonyE2ETarget

let options: E2EOptions
switch E2EOptions.parse(Array(CommandLine.arguments.dropFirst())) {
case .help:
  print(E2EOptions.usage, terminator: "")
  exit(0)
case .usage(let u):
  FileHandle.standardError.write(Data(u.utf8))
  exit(2)
case .run(let o):
  options = o
}

let recorder = E2ERecorder(workDir: options.workDir)
guard recorder.ok else {
  FileHandle.standardError.write(Data("e2e_target: cannot write to \(options.workDir)\n".utf8))
  exit(1)
}

struct Swatch {
  let rgb: String
  let r: CGFloat, g: CGFloat, b: CGFloat
}
let swatches = [
  Swatch(rgb: "#ff0000", r: 1, g: 0, b: 0), Swatch(rgb: "#00ff00", r: 0, g: 1, b: 0),
  Swatch(rgb: "#0000ff", r: 0, g: 0, b: 1), Swatch(rgb: "#ffffff", r: 1, g: 1, b: 1),
  Swatch(rgb: "#000000", r: 0, g: 0, b: 0), Swatch(rgb: "#808080", r: 128 / 255, g: 128 / 255, b: 128 / 255),
]
let swatchSide = 96
let targetInset = 40.0
let fieldWidth = 420.0

struct Layout {
  let w: Double, h: Double
  var tl: E2EPoint { E2EPoint(x: targetInset, y: targetInset) }
  var tr: E2EPoint { E2EPoint(x: w - targetInset - 1, y: targetInset) }
  var bl: E2EPoint { E2EPoint(x: targetInset, y: h - targetInset - 1) }
  var br: E2EPoint { E2EPoint(x: w - targetInset - 1, y: h - targetInset - 1) }
  var center: E2EPoint { E2EPoint(x: w / 2, y: h / 2) }
  var dragFrom: E2EPoint { E2EPoint(x: w * 0.25, y: h * 0.8) }
  var dragTo: E2EPoint { E2EPoint(x: w * 0.75, y: h * 0.8) }
  var textBox: E2EPoint { E2EPoint(x: w / 2, y: h * 0.65) }
  var swatchX: Int { (Int(w) - swatches.count * swatchSide) / 2 }
  var swatchY: Int { Int(targetInset) * 3 }
}

func nowUs() -> Int64 { Int64(DispatchTime.now().uptimeNanoseconds / 1000) }

/// The device-dependent modifier bits of an NSEvent (left/right keys).
enum ModBit {
  static let lShift: UInt = 0x2, rShift: UInt = 0x4, lCtl: UInt = 0x1, rCtl: UInt = 0x2000
  static let lAlt: UInt = 0x20, rAlt: UInt = 0x40, lCmd: UInt = 0x8, rCmd: UInt = 0x10
}
let modifierKeys: [UInt16: (name: String, bit: UInt)] = [
  56: ("Shift_L", ModBit.lShift), 60: ("Shift_R", ModBit.rShift),
  59: ("Control_L", ModBit.lCtl), 62: ("Control_R", ModBit.rCtl),
  58: ("Alt_L", ModBit.lAlt), 61: ("Alt_R", ModBit.rAlt),
  55: ("Super_L", ModBit.lCmd), 54: ("Super_R", ModBit.rCmd),
]
let namedKeys: [UInt16: String] = [
  36: "Return", 76: "Return", 53: "Escape", 51: "BackSpace", 48: "Tab", 49: "space", 117: "Delete",
  123: "Left", 124: "Right", 125: "Down", 126: "Up", 115: "Home", 119: "End", 116: "Page_Up", 121: "Page_Down",
]

final class TargetView: NSView {
  let pointer = E2EPointerTracker()
  weak var field: NSTextField?
  override var isFlipped: Bool { true }
  override var acceptsFirstResponder: Bool { true }

  func point(_ e: NSEvent) -> E2EPoint {
    let p = convert(e.locationInWindow, from: nil)
    return E2EPoint(x: Double(p.x), y: Double(p.y))
  }

  func down(_ e: NSEvent, _ button: Int) { pointer.press(button: button, at: point(e)) }

  func up(_ e: NSEvent, _ button: Int) {
    let r = pointer.release(button: button, at: point(e))
    if r.kind == .click { recorder.click(tUs: nowUs(), button: r.button, at: r.to) }
    if r.kind == .drag { recorder.dragEnd(tUs: nowUs(), button: r.button, from: r.from, to: r.to, steps: r.steps) }
    if let f = field { window?.makeFirstResponder(f) }
  }

  override func mouseDown(with e: NSEvent) { down(e, 1) }
  override func mouseUp(with e: NSEvent) { up(e, 1) }
  override func mouseDragged(with e: NSEvent) { pointer.motion(to: point(e)) }
  override func rightMouseDown(with e: NSEvent) { down(e, 3) }
  override func rightMouseUp(with e: NSEvent) { up(e, 3) }
  override func rightMouseDragged(with e: NSEvent) { pointer.motion(to: point(e)) }
  override func otherMouseDown(with e: NSEvent) { down(e, 2) }
  override func otherMouseUp(with e: NSEvent) { up(e, 2) }
  override func otherMouseDragged(with e: NSEvent) { pointer.motion(to: point(e)) }

  override func scrollWheel(with e: NSEvent) {
    // Up and left are negative, as for the other targets.
    let inv = e.isDirectionInvertedFromDevice
    let rawY = inv ? -e.scrollingDeltaY : e.scrollingDeltaY
    let rawX = inv ? -e.scrollingDeltaX : e.scrollingDeltaX
    let dy = rawY > 0 ? -1 : rawY < 0 ? 1 : 0
    let dx = rawX > 0 ? -1 : rawX < 0 ? 1 : 0
    if dx != 0 || dy != 0 { recorder.scroll(tUs: nowUs(), dx: dx, dy: dy) }
  }

  func paint(_ ctx: CGContext, _ l: Layout) {
    let rgb = CGColorSpaceCreateDeviceRGB()  // unmanaged: the values reach the display as they are
    func fill(_ r: CGRect, _ c: [CGFloat]) {
      ctx.setFillColor(CGColor(colorSpace: rgb, components: c + [1])!)
      ctx.fill(r)
    }
    fill(bounds, [0.12, 0.12, 0.16])
    for (k, s) in swatches.enumerated() {
      fill(CGRect(x: l.swatchX + k * swatchSide, y: l.swatchY, width: swatchSide, height: swatchSide), [s.r, s.g, s.b])
    }
    ctx.setStrokeColor(CGColor(colorSpace: rgb, components: [1, 0.5, 0, 1])!)
    ctx.setLineWidth(2)
    for p in [l.tl, l.tr, l.bl, l.br, l.center] {
      ctx.move(to: CGPoint(x: p.x - 16, y: p.y + 0.5))
      ctx.addLine(to: CGPoint(x: p.x + 16, y: p.y + 0.5))
      ctx.move(to: CGPoint(x: p.x + 0.5, y: p.y - 16))
      ctx.addLine(to: CGPoint(x: p.x + 0.5, y: p.y + 16))
      ctx.strokePath()
    }
    ctx.setStrokeColor(CGColor(colorSpace: rgb, components: [0.4, 0.4, 0.5, 1])!)
    ctx.setLineWidth(4)
    ctx.move(to: CGPoint(x: l.dragFrom.x, y: l.dragFrom.y))
    ctx.addLine(to: CGPoint(x: l.dragTo.x, y: l.dragTo.y))
    ctx.strokePath()

    // The counter, and a bar that moves every frame.
    let f = recorder.frames
    let text = "frame \(f)" as NSString
    text.draw(
      at: NSPoint(x: l.w / 2 - 160, y: l.h * 0.45 - 48),
      withAttributes: [
        .font: NSFont.monospacedSystemFont(ofSize: 48, weight: .bold),
        .foregroundColor: NSColor(deviceWhite: 1, alpha: 1),
      ])
    let span = max(1, l.w - 2 * targetInset - 40)
    fill(CGRect(x: targetInset + Double(f % 120) / 120 * span, y: l.h * 0.5, width: 40, height: 16), [0, 0.8, 1])
  }

  override func draw(_ dirtyRect: NSRect) {
    guard let ctx = NSGraphicsContext.current?.cgContext else { return }
    recorder.frame()
    paint(ctx, Layout(w: Double(bounds.width), h: Double(bounds.height)))
  }
}

final class TargetWindow: NSWindow {
  override var canBecomeKey: Bool { true }
  override var canBecomeMain: Bool { true }
}

final class Delegate: NSObject, NSApplicationDelegate, NSWindowDelegate, NSTextFieldDelegate {
  var window: TargetWindow!
  var view: TargetView!
  var field: NSTextField!
  var ready = false
  var changeCount = NSPasteboard.general.changeCount

  func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool { true }

  func windowDidResignKey(_ notification: Notification) { if ready { recorder.lost() } }

  func controlTextDidBeginEditing(_ obj: Notification) {
    // A plain field: no smart quotes, dashes, replacements or spelling changes.
    if let tv = obj.userInfo?["NSFieldEditor"] as? NSTextView {
      tv.isAutomaticQuoteSubstitutionEnabled = false
      tv.isAutomaticDashSubstitutionEnabled = false
      tv.isAutomaticTextReplacementEnabled = false
      tv.isAutomaticSpellingCorrectionEnabled = false
      tv.isAutomaticTextCompletionEnabled = false
    }
  }

  func controlTextDidChange(_ obj: Notification) { recorder.typed(tUs: nowUs(), text: field.stringValue) }

  func layoutField() {
    let l = Layout(w: Double(view.bounds.width), h: Double(view.bounds.height))
    field.frame = NSRect(x: l.textBox.x - fieldWidth / 2, y: l.textBox.y - 14, width: fieldWidth, height: 28)
  }

  func writeReady() {
    let b = view.bounds
    let l = Layout(w: Double(b.width), h: Double(b.height))
    var i = E2EReadyInfo()
    i.pid = Int64(ProcessInfo.processInfo.processIdentifier)
    i.mode = options.windowW > 0 ? "windowed" : "fullscreen"
    let screen = window.screen ?? NSScreen.main
    i.displayW = Int(screen?.frame.width ?? 0)
    i.displayH = Int(screen?.frame.height ?? 0)
    i.scale = Double(window.backingScaleFactor)
    // The content view's top-left in global points, origin top-left of the main display.
    let content = window.contentView!.convert(window.contentView!.bounds, to: nil)
    let onScreen = window.convertToScreen(content)
    let primaryH = NSScreen.screens.first?.frame.height ?? 0
    i.windowX = Int(onScreen.minX)
    i.windowY = Int(primaryH - onScreen.maxY)
    i.windowW = Int(b.width)
    i.windowH = Int(b.height)
    i.tl = l.tl; i.tr = l.tr; i.bl = l.bl; i.br = l.br; i.center = l.center
    i.dragFrom = l.dragFrom; i.dragTo = l.dragTo; i.textBox = l.textBox
    i.swatches = swatches.enumerated().map {
      E2ESwatch(rgb: $0.element.rgb, x: l.swatchX + $0.offset * swatchSide, y: l.swatchY, w: swatchSide, h: swatchSide)
    }
    recorder.ready(i)
    if !options.setClipboard.isEmpty {
      NSPasteboard.general.clearContents()
      NSPasteboard.general.setString(options.setClipboard, forType: .string)
    }
  }

  func tick() {
    view.display()
    let pb = NSPasteboard.general
    if pb.changeCount != changeCount {
      changeCount = pb.changeCount
      if let s = pb.string(forType: .string) { recorder.clipboard(tUs: nowUs(), text: s) }
    }
    if !ready, recorder.frames >= 2, window.isKeyWindow, NSApp.isActive {
      ready = true
      writeReady()
    }
  }

  func applicationDidFinishLaunching(_ n: Notification) {
    let screen = NSScreen.main ?? NSScreen.screens[0]
    if options.windowW > 0 {
      window = TargetWindow(
        contentRect: NSRect(x: 80, y: 80, width: options.windowW, height: options.windowH),
        styleMask: [.titled, .closable], backing: .buffered, defer: false)
    } else {
      window = TargetWindow(contentRect: screen.frame, styleMask: [.borderless], backing: .buffered, defer: false)
      window.level = .statusBar
    }
    window.title = "Screen host E2E target"
    window.delegate = self
    window.isReleasedWhenClosed = false
    view = TargetView(frame: window.contentView!.bounds)
    view.autoresizingMask = [.width, .height]
    field = NSTextField(frame: .zero)
    field.isEditable = true
    field.isBezeled = true
    field.font = NSFont.systemFont(ofSize: 18)
    field.delegate = self
    view.field = field
    view.addSubview(field)
    window.contentView = view
    layoutField()
    window.makeKeyAndOrderFront(nil)
    window.makeFirstResponder(field)
    NSApp.activate(ignoringOtherApps: true)

    NSEvent.addLocalMonitorForEvents(matching: [.keyDown, .keyUp, .flagsChanged]) { [weak self] e in
      self?.onKey(e)
      return e
    }
    let t = Timer(timeInterval: 1.0 / 60, repeats: true) { [weak self] _ in self?.tick() }
    RunLoop.main.add(t, forMode: .common)
  }

  var held = Set<String>()

  func onKey(_ e: NSEvent) {
    func heldList() -> [String] { held.sorted() }
    switch e.type {
    case .flagsChanged:
      guard let m = modifierKeys[e.keyCode] else { return }
      if e.modifierFlags.rawValue & m.bit != 0 {
        held.insert(m.name)
        recorder.key(tUs: nowUs(), sym: m.name, held: heldList())
      } else {
        held.remove(m.name)
      }
    case .keyDown:
      if e.isARepeat { return }
      var prefix = ""
      let f = e.modifierFlags
      if f.contains(.control) { prefix += "Control+" }
      if f.contains(.option) { prefix += "Alt+" }
      if f.contains(.command) { prefix += "Super+" }
      let name =
        namedKeys[e.keyCode]
        ?? (f.contains(.control) ? e.charactersIgnoringModifiers : e.characters)
        ?? String(format: "keycode0x%02x", e.keyCode)
      recorder.key(tUs: nowUs(), sym: prefix + name, held: heldList())
    default:
      break
    }
  }
}

let app = NSApplication.shared
app.setActivationPolicy(.regular)
let delegate = Delegate()
app.delegate = delegate
app.run()
