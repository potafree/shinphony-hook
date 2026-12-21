// The end-to-end target: a GTK 3 window (Wayland, or X11) for automated
// checks of the Linux host. It paints a frame counter that changes every
// frame (the display's rate, 60 Hz on most), colour swatches of known
// values and click targets, and records what reaches it (clicks, drags,
// scrolls, keys, the text field's committed text, the clipboard) in a work
// folder: see e2e_record.h.
//
// GTK is LGPL-2.1 and linked dynamically; this tool is a test aid, not part
// of the host.
#include <gtk/gtk.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <set>
#include <iterator>
#include <string>
#include <vector>

#include "e2e_record.h"

namespace {

using shs::e2e::Point;
using shs::e2e::PointerResult;

constexpr const char* kUsage =
    "usage: e2e_target --work-dir DIR [--windowed WxH] [--set-clipboard TEXT]\n"
    "  Fullscreen unless --windowed. Writes ready.json, lost, events.jsonl,\n"
    "  typed.txt and status.json to DIR (created when missing).\n";

struct Swatch {
  const char* rgb;
  double r, g, b;
};
constexpr Swatch kSwatches[] = {{"#ff0000", 1, 0, 0}, {"#00ff00", 0, 1, 0}, {"#0000ff", 0, 0, 1},
                                {"#ffffff", 1, 1, 1}, {"#000000", 0, 0, 0}, {"#808080", 128 / 255.0, 128 / 255.0, 128 / 255.0}};
constexpr int kSwatchSide = 96;
constexpr int kTargetInset = 40;

struct App {
  shs::e2e::Recorder* rec = nullptr;
  GtkWidget* window = nullptr;
  GtkWidget* area = nullptr;
  GtkWidget* entry = nullptr;
  shs::e2e::PointerTracker pointer;
  std::set<std::string> heldMods;
  std::string mode = "fullscreen";
  std::string setClipboard;
  bool ready = false;
};

int64_t Now() { return g_get_monotonic_time(); }

bool IsModifier(guint keyval) {
  switch (keyval) {
    case GDK_KEY_Shift_L: case GDK_KEY_Shift_R: case GDK_KEY_Control_L: case GDK_KEY_Control_R:
    case GDK_KEY_Alt_L: case GDK_KEY_Alt_R: case GDK_KEY_Super_L: case GDK_KEY_Super_R:
    case GDK_KEY_Meta_L: case GDK_KEY_Meta_R: case GDK_KEY_ISO_Level3_Shift:
      return true;
    default:
      return false;
  }
}

std::string KeyName(GdkEventKey* e) {
  std::string out;
  if (!IsModifier(e->keyval)) {
    if (e->state & GDK_CONTROL_MASK) out += "Control+";
    if (e->state & GDK_MOD1_MASK) out += "Alt+";
    if (e->state & GDK_SUPER_MASK) out += "Super+";
  }
  // With Control, the key's own name ("Control+c", not "Control+C").
  const guint kv = (e->state & GDK_CONTROL_MASK) ? gdk_keyval_to_lower(e->keyval) : e->keyval;
  const char* n = gdk_keyval_name(kv);
  return out + (n ? n : "unknown");
}

struct Layout {
  int w = 0, h = 0;
  Point tl, tr, bl, br, center, dragFrom, dragTo, textBox;
  int swatchX = 0, swatchY = 0;
};

Layout LayoutFor(int w, int h) {
  Layout l;
  l.w = w;
  l.h = h;
  l.tl = {kTargetInset, kTargetInset};
  l.tr = {w - kTargetInset - 1.0, kTargetInset};
  l.bl = {kTargetInset, h - kTargetInset - 1.0};
  l.br = {w - kTargetInset - 1.0, h - kTargetInset - 1.0};
  l.center = {w / 2.0, h / 2.0};
  l.dragFrom = {w * 0.25, h * 0.8};
  l.dragTo = {w * 0.75, h * 0.8};
  l.textBox = {w / 2.0, h * 0.65};
  const int n = static_cast<int>(std::size(kSwatches));
  l.swatchX = (w - n * kSwatchSide) / 2;
  l.swatchY = kTargetInset * 3;
  return l;
}

void Cross(cairo_t* cr, Point p) {
  cairo_set_source_rgb(cr, 1, 0.5, 0);
  cairo_set_line_width(cr, 2);
  cairo_move_to(cr, p.x - 16, p.y + 0.5);
  cairo_line_to(cr, p.x + 16, p.y + 0.5);
  cairo_move_to(cr, p.x + 0.5, p.y - 16);
  cairo_line_to(cr, p.x + 0.5, p.y + 16);
  cairo_stroke(cr);
}

void WriteReady(App* app) {
  const int w = gtk_widget_get_allocated_width(app->area), h = gtk_widget_get_allocated_height(app->area);
  const Layout l = LayoutFor(w, h);
  shs::e2e::ReadyInfo i;
  i.pid = getpid();
  i.mode = app->mode;
  GdkWindow* gw = gtk_widget_get_window(app->window);
  GdkMonitor* mon = gw ? gdk_display_get_monitor_at_window(gdk_display_get_default(), gw) : nullptr;
  if (mon) {
    GdkRectangle g;
    gdk_monitor_get_geometry(mon, &g);
    i.displayW = g.width;
    i.displayH = g.height;
    i.scale = gdk_monitor_get_scale_factor(mon);
  }
  i.windowW = w;
  i.windowH = h;
  i.tl = l.tl, i.tr = l.tr, i.bl = l.bl, i.br = l.br, i.center = l.center;
  i.dragFrom = l.dragFrom, i.dragTo = l.dragTo, i.textBox = l.textBox;
  int k = 0;
  for (const Swatch& s : kSwatches) {
    i.swatches.push_back({s.rgb, l.swatchX + k * kSwatchSide, l.swatchY, kSwatchSide, kSwatchSide});
    ++k;
  }
  app->rec->Ready(i);
  // Wayland takes a selection only from a focused window: set it now.
  if (!app->setClipboard.empty()) {
    gtk_clipboard_set_text(gtk_clipboard_get(GDK_SELECTION_CLIPBOARD), app->setClipboard.c_str(),
                           static_cast<gint>(app->setClipboard.size()));
  }
}

gboolean OnDraw(GtkWidget* w, cairo_t* cr, gpointer data) {
  auto* app = static_cast<App*>(data);
  const Layout l = LayoutFor(gtk_widget_get_allocated_width(w), gtk_widget_get_allocated_height(w));
  app->rec->Frame();
  cairo_set_source_rgb(cr, 0.12, 0.12, 0.16);
  cairo_paint(cr);
  int k = 0;
  for (const Swatch& s : kSwatches) {
    cairo_set_source_rgb(cr, s.r, s.g, s.b);
    cairo_rectangle(cr, l.swatchX + k * kSwatchSide, l.swatchY, kSwatchSide, kSwatchSide);
    cairo_fill(cr);
    ++k;
  }
  for (Point p : {l.tl, l.tr, l.bl, l.br, l.center}) Cross(cr, p);
  cairo_set_source_rgb(cr, 0.4, 0.4, 0.5);
  cairo_set_line_width(cr, 4);
  cairo_move_to(cr, l.dragFrom.x, l.dragFrom.y);
  cairo_line_to(cr, l.dragTo.x, l.dragTo.y);
  cairo_stroke(cr);

  // The counter, and a bar that moves every frame.
  const uint64_t f = app->rec->frames();
  char text[64];
  std::snprintf(text, sizeof text, "frame %llu", static_cast<unsigned long long>(f));
  cairo_set_source_rgb(cr, 1, 1, 1);
  cairo_select_font_face(cr, "monospace", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
  cairo_set_font_size(cr, 48);
  cairo_move_to(cr, l.w / 2.0 - 160, l.h * 0.45);
  cairo_show_text(cr, text);
  const double span = std::max(1, l.w - 2 * kTargetInset - 40);
  cairo_set_source_rgb(cr, 0, 0.8, 1);
  cairo_rectangle(cr, kTargetInset + static_cast<double>(f % 120) / 120 * span, l.h * 0.5, 40, 16);
  cairo_fill(cr);

  if (!app->ready && gtk_window_is_active(GTK_WINDOW(app->window))) {
    app->ready = true;
    WriteReady(app);
  }
  return FALSE;
}

gboolean OnTick(GtkWidget* w, GdkFrameClock*, gpointer) {
  gtk_widget_queue_draw(w);
  return G_SOURCE_CONTINUE;
}

gboolean OnPress(GtkWidget*, GdkEventButton* e, gpointer data) {
  if (e->type != GDK_BUTTON_PRESS) return FALSE;  // not the double-click extras
  static_cast<App*>(data)->pointer.Press(static_cast<int>(e->button), Point{e->x, e->y});
  return TRUE;
}

gboolean OnMotion(GtkWidget*, GdkEventMotion* e, gpointer data) {
  static_cast<App*>(data)->pointer.Motion(Point{e->x, e->y});
  return FALSE;
}

gboolean OnRelease(GtkWidget*, GdkEventButton* e, gpointer data) {
  auto* app = static_cast<App*>(data);
  const PointerResult r = app->pointer.Release(static_cast<int>(e->button), Point{e->x, e->y});
  if (r.kind == PointerResult::kClick) app->rec->Click(Now(), r.button, r.to);
  if (r.kind == PointerResult::kDrag) app->rec->DragEnd(Now(), r.button, r.from, r.to, r.steps);
  gtk_widget_grab_focus(app->entry);
  return TRUE;
}

gboolean OnScroll(GtkWidget*, GdkEventScroll* e, gpointer data) {
  int dx = 0, dy = 0;
  switch (e->direction) {
    case GDK_SCROLL_UP: dy = -1; break;
    case GDK_SCROLL_DOWN: dy = 1; break;
    case GDK_SCROLL_LEFT: dx = -1; break;
    case GDK_SCROLL_RIGHT: dx = 1; break;
    default: {
      double x = 0, y = 0;
      gdk_event_get_scroll_deltas(reinterpret_cast<GdkEvent*>(e), &x, &y);
      dx = x > 0 ? 1 : x < 0 ? -1 : 0;
      dy = y > 0 ? 1 : y < 0 ? -1 : 0;
    }
  }
  if (dx || dy) static_cast<App*>(data)->rec->Scroll(Now(), dx, dy);
  return TRUE;
}

gboolean OnKeyPress(GtkWidget*, GdkEventKey* e, gpointer data) {
  auto* app = static_cast<App*>(data);
  const char* n = gdk_keyval_name(e->keyval);
  if (IsModifier(e->keyval) && n) app->heldMods.insert(n);
  app->rec->Key(Now(), KeyName(e), std::vector<std::string>(app->heldMods.begin(), app->heldMods.end()));
  return FALSE;  // on to the text field
}

gboolean OnKeyRelease(GtkWidget*, GdkEventKey* e, gpointer data) {
  const char* n = gdk_keyval_name(e->keyval);
  if (n) static_cast<App*>(data)->heldMods.erase(n);
  return FALSE;
}

gboolean OnFocusOut(GtkWidget*, GdkEventFocus*, gpointer data) {
  auto* app = static_cast<App*>(data);
  if (app->ready) app->rec->Lost();
  return FALSE;
}

void OnTextChanged(GtkEditable* e, gpointer data) {
  gchar* t = gtk_editable_get_chars(e, 0, -1);
  static_cast<App*>(data)->rec->Typed(Now(), t ? t : "");
  g_free(t);
}

void OnClipboardText(GtkClipboard*, const gchar* text, gpointer data) {
  if (text) static_cast<App*>(data)->rec->Clipboard(Now(), text);
}

void OnOwnerChange(GtkClipboard* c, GdkEvent*, gpointer data) { gtk_clipboard_request_text(c, OnClipboardText, data); }

gboolean OnChildPosition(GtkOverlay*, GtkWidget* child, GdkRectangle* r, gpointer data) {
  auto* app = static_cast<App*>(data);
  if (child != app->entry) return FALSE;
  const Layout l = LayoutFor(gtk_widget_get_allocated_width(app->area), gtk_widget_get_allocated_height(app->area));
  GtkRequisition nat;
  gtk_widget_get_preferred_size(child, nullptr, &nat);
  r->width = nat.width;
  r->height = nat.height;
  r->x = static_cast<int>(l.textBox.x) - nat.width / 2;
  r->y = static_cast<int>(l.textBox.y) - nat.height / 2;
  return TRUE;
}

}  // namespace

int main(int argc, char** argv) {
  std::string workDir;
  int winW = 0, winH = 0;
  App app;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "--help" || a == "-h") {
      std::fputs(kUsage, stdout);
      return 0;
    }
    if (a == "--work-dir" && i + 1 < argc) {
      workDir = argv[++i];
    } else if (a == "--windowed" && i + 1 < argc) {
      if (std::sscanf(argv[++i], "%dx%d", &winW, &winH) != 2 || winW < 320 || winH < 240) {
        std::fputs(kUsage, stderr);
        return 2;
      }
      app.mode = "windowed";
    } else if (a == "--set-clipboard" && i + 1 < argc) {
      app.setClipboard = argv[++i];
    } else {
      std::fputs(kUsage, stderr);
      return 2;
    }
  }
  if (workDir.empty()) {
    std::fputs(kUsage, stderr);
    return 2;
  }
  shs::e2e::Recorder rec(workDir);
  if (!rec.ok()) {
    std::fprintf(stderr, "e2e_target: cannot write to %s\n", workDir.c_str());
    return 1;
  }
  app.rec = &rec;
  if (!gtk_init_check(&argc, &argv)) {
    std::fputs("e2e_target: no display\n", stderr);
    return 1;
  }

  app.window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
  gtk_window_set_title(GTK_WINDOW(app.window), "Screen host E2E target");
  GtkWidget* overlay = gtk_overlay_new();
  app.area = gtk_drawing_area_new();
  gtk_widget_add_events(app.area, GDK_BUTTON_PRESS_MASK | GDK_BUTTON_RELEASE_MASK | GDK_POINTER_MOTION_MASK |
                                      GDK_SCROLL_MASK | GDK_SMOOTH_SCROLL_MASK);
  app.entry = gtk_entry_new();
  gtk_entry_set_width_chars(GTK_ENTRY(app.entry), 40);
  gtk_container_add(GTK_CONTAINER(overlay), app.area);
  gtk_overlay_add_overlay(GTK_OVERLAY(overlay), app.entry);
  gtk_container_add(GTK_CONTAINER(app.window), overlay);

  g_signal_connect(app.window, "destroy", G_CALLBACK(gtk_main_quit), nullptr);
  g_signal_connect(app.window, "key-press-event", G_CALLBACK(OnKeyPress), &app);
  g_signal_connect(app.window, "key-release-event", G_CALLBACK(OnKeyRelease), &app);
  g_signal_connect(app.window, "focus-out-event", G_CALLBACK(OnFocusOut), &app);
  g_signal_connect(app.area, "draw", G_CALLBACK(OnDraw), &app);
  g_signal_connect(app.area, "button-press-event", G_CALLBACK(OnPress), &app);
  g_signal_connect(app.area, "button-release-event", G_CALLBACK(OnRelease), &app);
  g_signal_connect(app.area, "motion-notify-event", G_CALLBACK(OnMotion), &app);
  g_signal_connect(app.area, "scroll-event", G_CALLBACK(OnScroll), &app);
  g_signal_connect(app.entry, "changed", G_CALLBACK(OnTextChanged), &app);
  g_signal_connect(gtk_clipboard_get(GDK_SELECTION_CLIPBOARD), "owner-change", G_CALLBACK(OnOwnerChange), &app);
  gtk_widget_add_tick_callback(app.area, OnTick, &app, nullptr);

  // The text field sits centred on ready.json's textBox.
  g_signal_connect(overlay, "get-child-position", G_CALLBACK(OnChildPosition), &app);

  if (winW > 0) {
    gtk_window_set_default_size(GTK_WINDOW(app.window), winW, winH);
  } else {
    gtk_window_fullscreen(GTK_WINDOW(app.window));
  }
  gtk_widget_show_all(app.window);
  gtk_widget_grab_focus(app.entry);
  gtk_main();
  return 0;
}
