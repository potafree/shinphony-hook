#include "screen_host/desktop_state_linux.h"

#include <gio/gio.h>
#include <unistd.h>

#include <atomic>
#include <mutex>
#include <thread>

namespace shs {

DesktopState DesktopFromLinux(bool lockedHint, bool screenSaverActive) {
  return lockedHint || screenSaverActive ? DesktopState::kLocked : DesktopState::kActive;
}

std::optional<DesktopState> DesktopTracker::Changed() {
  const DesktopState s = state();
  if (reported_ && s == last_) return std::nullopt;
  reported_ = true;
  last_ = s;
  return s;
}

std::optional<DesktopState> DesktopTracker::SetLockedHint(bool locked) {
  locked_ = locked;
  return Changed();
}

std::optional<DesktopState> DesktopTracker::SetScreenSaverActive(bool active) {
  saver_ = active;
  return Changed();
}

bool InputBlockedFrom(uint32_t portalDevices, EisState eis) {
  if ((portalDevices & (kPortalKeyboard | kPortalPointer)) == 0) return true;
  return eis == EisState::kRevoked;
}

std::optional<bool> InputBlockedTracker::Update(uint32_t portalDevices, EisState eis) {
  const bool b = InputBlockedFrom(portalDevices, eis);
  if (b == blocked_) return std::nullopt;
  blocked_ = b;
  return b;
}

namespace {

constexpr const char* kLogin1 = "org.freedesktop.login1";
constexpr const char* kSessionIface = "org.freedesktop.login1.Session";
constexpr const char* kSaverIface = "org.freedesktop.ScreenSaver";

GDBusConnection* Connect(const std::string& address, GBusType type) {
  if (address.empty()) return g_bus_get_sync(type, nullptr, nullptr);
  return g_dbus_connection_new_for_address_sync(
      address.c_str(),
      static_cast<GDBusConnectionFlags>(G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
                                        G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION),
      nullptr, nullptr, nullptr);
}

// A property's value; nullptr when it cannot be read.
GVariant* GetProperty(GDBusConnection* bus, const char* name, const char* path, const char* iface, const char* prop) {
  GVariant* r = g_dbus_connection_call_sync(bus, name, path, "org.freedesktop.DBus.Properties", "Get",
                                            g_variant_new("(ss)", iface, prop), G_VARIANT_TYPE("(v)"),
                                            G_DBUS_CALL_FLAGS_NONE, 2000, nullptr, nullptr);
  if (!r) return nullptr;
  GVariant* v = nullptr;
  g_variant_get(r, "(v)", &v);
  g_variant_unref(r);
  return v;
}

std::string StringProperty(GDBusConnection* bus, const char* path, const char* prop) {
  GVariant* v = GetProperty(bus, kLogin1, path, kSessionIface, prop);
  std::string out = v && g_variant_is_of_type(v, G_VARIANT_TYPE_STRING) ? g_variant_get_string(v, nullptr) : "";
  if (v) g_variant_unref(v);
  return out;
}

bool Graphical(const std::string& type) { return type == "wayland" || type == "x11" || type == "mir"; }

}  // namespace

struct DesktopMonitor::Impl {
  GDBusConnection* system = nullptr;
  GDBusConnection* session = nullptr;
  GMainContext* context = nullptr;
  std::atomic<bool> stop{false};
  std::thread thread;
  guint lockSub = 0, saverSub = 0;
  std::string sessionPath;
  std::mutex mu;
  DesktopTracker tracker;
  std::function<void(DesktopState)> changed;

  ~Impl() {
    if (thread.joinable()) {
      // A quit before the loop ran would be lost: a flag and a wakeup.
      stop = true;
      g_main_context_wakeup(context);
      thread.join();
    }
    if (lockSub && system) g_dbus_connection_signal_unsubscribe(system, lockSub);
    if (saverSub && session) g_dbus_connection_signal_unsubscribe(session, saverSub);
    if (context) g_main_context_unref(context);
    if (system) g_object_unref(system);
    if (session) g_object_unref(session);
  }

  void Report(std::optional<DesktopState> s) {
    if (s && changed) changed(*s);
  }

  void SetLocked(bool v) {
    std::optional<DesktopState> s;
    {
      std::lock_guard<std::mutex> lock(mu);
      s = tracker.SetLockedHint(v);
    }
    Report(s);
  }

  void SetSaver(bool v) {
    std::optional<DesktopState> s;
    {
      std::lock_guard<std::mutex> lock(mu);
      s = tracker.SetScreenSaverActive(v);
    }
    Report(s);
  }

  // The graphical logind session: ours, else the user's display.
  std::string FindSession(uint32_t pid, uint32_t uid) {
    GVariant* r = g_dbus_connection_call_sync(system, kLogin1, "/org/freedesktop/login1",
                                              "org.freedesktop.login1.Manager", "GetSessionByPID",
                                              g_variant_new("(u)", pid), G_VARIANT_TYPE("(o)"),
                                              G_DBUS_CALL_FLAGS_NONE, 2000, nullptr, nullptr);
    if (r) {
      const gchar* path = nullptr;
      g_variant_get(r, "(&o)", &path);
      std::string p = path ? path : "";
      g_variant_unref(r);
      if (!p.empty() && Graphical(StringProperty(system, p.c_str(), "Type"))) return p;
    }
    r = g_dbus_connection_call_sync(system, kLogin1, "/org/freedesktop/login1", "org.freedesktop.login1.Manager",
                                    "GetUser", g_variant_new("(u)", uid), G_VARIANT_TYPE("(o)"),
                                    G_DBUS_CALL_FLAGS_NONE, 2000, nullptr, nullptr);
    if (!r) return {};
    const gchar* user = nullptr;
    g_variant_get(r, "(&o)", &user);
    std::string userPath = user ? user : "";
    g_variant_unref(r);
    GVariant* d = GetProperty(system, kLogin1, userPath.c_str(), "org.freedesktop.login1.User", "Display");
    std::string out;
    if (d && g_variant_is_of_type(d, G_VARIANT_TYPE("(so)"))) {
      const gchar* id = nullptr;
      const gchar* path = nullptr;
      g_variant_get(d, "(&s&o)", &id, &path);
      if (path && std::string(path) != "/") out = path;
    }
    if (d) g_variant_unref(d);
    return out;
  }

  bool SaverActiveNow() {
    for (const char* path : {"/org/freedesktop/ScreenSaver", "/ScreenSaver"}) {
      GVariant* r = g_dbus_connection_call_sync(session, kSaverIface, path, kSaverIface, "GetActive", nullptr,
                                                G_VARIANT_TYPE("(b)"), G_DBUS_CALL_FLAGS_NONE, 1000, nullptr,
                                                nullptr);
      if (r) {
        gboolean b = FALSE;
        g_variant_get(r, "(b)", &b);
        g_variant_unref(r);
        return b;
      }
    }
    return false;
  }
};

namespace {

void OnLockProps(GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar*, GVariant* params,
                 gpointer user) {
  const gchar* iface = nullptr;
  GVariant* changed = nullptr;
  GVariant* invalidated = nullptr;
  g_variant_get(params, "(&s@a{sv}@as)", &iface, &changed, &invalidated);
  if (iface && g_strcmp0(iface, kSessionIface) == 0 && changed) {
    gboolean locked = FALSE;
    if (g_variant_lookup(changed, "LockedHint", "b", &locked)) {
      static_cast<DesktopMonitor::Impl*>(user)->SetLocked(locked);
    }
  }
  if (changed) g_variant_unref(changed);
  if (invalidated) g_variant_unref(invalidated);
}

void OnSaver(GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar*, GVariant* params,
             gpointer user) {
  if (!g_variant_is_of_type(params, G_VARIANT_TYPE("(b)"))) return;
  gboolean active = FALSE;
  g_variant_get(params, "(b)", &active);
  static_cast<DesktopMonitor::Impl*>(user)->SetSaver(active);
}

}  // namespace

std::unique_ptr<DesktopMonitor> DesktopMonitor::Start(const Options& o, std::function<void(DesktopState)> changed) {
  std::unique_ptr<DesktopMonitor> m(new DesktopMonitor());
  m->impl_ = std::make_unique<Impl>();
  Impl& im = *m->impl_;
  im.system = Connect(o.systemBus, G_BUS_TYPE_SYSTEM);
  im.session = Connect(o.sessionBus, G_BUS_TYPE_SESSION);
  im.context = g_main_context_new();
  Impl* raw = &im;
  g_main_context_push_thread_default(im.context);
  if (im.system) {
    im.sessionPath = im.FindSession(o.pid ? o.pid : static_cast<uint32_t>(getpid()),
                                    o.uid ? o.uid : static_cast<uint32_t>(getuid()));
    if (!im.sessionPath.empty()) {
      im.lockSub = g_dbus_connection_signal_subscribe(im.system, kLogin1, "org.freedesktop.DBus.Properties",
                                                      "PropertiesChanged", im.sessionPath.c_str(), kSessionIface,
                                                      G_DBUS_SIGNAL_FLAGS_NONE, OnLockProps, raw, nullptr);
    }
  }
  if (im.session) {
    im.saverSub = g_dbus_connection_signal_subscribe(im.session, nullptr, kSaverIface, "ActiveChanged", nullptr,
                                                     nullptr, G_DBUS_SIGNAL_FLAGS_NONE, OnSaver, raw, nullptr);
  }
  g_main_context_pop_thread_default(im.context);
  // The state now (after subscribing: a change in between is not lost).
  bool locked = false, saver = false;
  if (im.system && !im.sessionPath.empty()) {
    GVariant* v = GetProperty(im.system, kLogin1, im.sessionPath.c_str(), kSessionIface, "LockedHint");
    if (v && g_variant_is_of_type(v, G_VARIANT_TYPE_BOOLEAN)) locked = g_variant_get_boolean(v);
    if (v) g_variant_unref(v);
  }
  if (im.session) saver = im.SaverActiveNow();
  {
    std::lock_guard<std::mutex> lock(im.mu);
    im.tracker.SetLockedHint(locked);
    im.tracker.SetScreenSaverActive(saver);
  }
  im.changed = std::move(changed);
  im.thread = std::thread([raw] {
    g_main_context_push_thread_default(raw->context);
    while (!raw->stop) g_main_context_iteration(raw->context, TRUE);
    g_main_context_pop_thread_default(raw->context);
  });
  return m;
}

DesktopMonitor::~DesktopMonitor() = default;

DesktopState DesktopMonitor::state() {
  std::lock_guard<std::mutex> lock(impl_->mu);
  return impl_->tracker.state();
}

std::string DesktopMonitor::sessionPath() { return impl_->sessionPath; }

}  // namespace shs
