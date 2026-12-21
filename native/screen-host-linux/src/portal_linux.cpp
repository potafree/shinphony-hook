#include "screen_host/portal_linux.h"

#include <gio/gio.h>
#include <gio/gunixfdlist.h>
#include <unistd.h>

#include <atomic>
#include <chrono>

namespace shs {

namespace {

constexpr const char* kBusName = "org.freedesktop.portal.Desktop";
constexpr const char* kObject = "/org/freedesktop/portal/desktop";
constexpr const char* kRemoteDesktop = "org.freedesktop.portal.RemoteDesktop";
constexpr const char* kScreenCast = "org.freedesktop.portal.ScreenCast";
constexpr const char* kClipboard = "org.freedesktop.portal.Clipboard";

// RemoteDesktop device types and ScreenCast source types / cursor modes.
constexpr uint32_t kDevicesAll = 1 | 2 | 4;  // keyboard, pointer, touchscreen
constexpr uint32_t kSourceMonitor = 1;
constexpr uint32_t kCursorEmbedded = 2, kCursorMetadata = 4;
constexpr uint32_t kPersistUntilRevoked = 2;

std::string NextToken() {
  static std::atomic<unsigned> n{0};
  return "shs" + std::to_string(getpid()) + "_" + std::to_string(n++);
}

struct Waiter {
  bool done = false;
  uint32_t response = 2;
  GVariant* results = nullptr;
};

void OnResponse(GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar*, GVariant* params,
                gpointer user) {
  auto* w = static_cast<Waiter*>(user);
  if (w->done) return;
  g_variant_get(params, "(u@a{sv})", &w->response, &w->results);
  w->done = true;
}

gboolean OnTimeout(gpointer user) {
  *static_cast<bool*>(user) = true;
  return G_SOURCE_REMOVE;
}

std::string ErrorText(GError* e) {
  std::string s = e && e->message ? e->message : "unknown error";
  if (e) g_error_free(e);
  return s;
}

}  // namespace

struct PortalSession::Impl {
  GDBusConnection* bus = nullptr;
  GMainContext* context = nullptr;
  std::string sender;  // the unique name as request paths spell it
  std::string session;  // the session object path
  bool closed = false;

  ~Impl() {
    CloseSession();
    if (bus) g_object_unref(bus);
    if (context) g_main_context_unref(context);
  }

  void CloseSession() {
    if (closed || session.empty() || !bus) return;
    closed = true;
    GVariant* r = g_dbus_connection_call_sync(bus, kBusName, session.c_str(), "org.freedesktop.portal.Session", "Close",
                                              nullptr, nullptr, G_DBUS_CALL_FLAGS_NONE, 2000, nullptr, nullptr);
    if (r) g_variant_unref(r);
  }

  bool Connect(std::string* error) {
    GError* e = nullptr;
    bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &e);
    if (!bus) {
      *error = "session bus: " + ErrorText(e);
      return false;
    }
    std::string name = g_dbus_connection_get_unique_name(bus);
    if (!name.empty() && name[0] == ':') name.erase(0, 1);
    for (char& c : name) {
      if (c == '.') c = '_';
    }
    sender = name;
    context = g_main_context_new();
    return true;
  }

  GVariant* Property(const char* iface, const char* name) {
    GVariant* r = g_dbus_connection_call_sync(bus, kBusName, kObject, "org.freedesktop.DBus.Properties", "Get",
                                              g_variant_new("(ss)", iface, name), G_VARIANT_TYPE("(v)"),
                                              G_DBUS_CALL_FLAGS_NONE, 2000, nullptr, nullptr);
    if (!r) return nullptr;
    GVariant* v = nullptr;
    g_variant_get(r, "(v)", &v);
    g_variant_unref(r);
    return v;
  }

  uint32_t U32Property(const char* iface, const char* name, uint32_t fallback) {
    GVariant* v = Property(iface, name);
    if (!v) return fallback;
    const uint32_t out = g_variant_is_of_type(v, G_VARIANT_TYPE_UINT32) ? g_variant_get_uint32(v) : fallback;
    g_variant_unref(v);
    return out;
  }

  // Calls a portal method that answers through a Request object and waits
  // for its Response. options gets handle_token added; *timedOut is set
  // when no answer came in timeoutMs (the request is closed then).
  bool Request(const char* iface, const char* method, GVariant* leading, GVariantBuilder* options, int timeoutMs,
               uint32_t* response, GVariant** results, bool* timedOut, std::string* error) {
    const std::string token = NextToken();
    g_variant_builder_add(options, "{sv}", "handle_token", g_variant_new_string(token.c_str()));
    std::string path = "/org/freedesktop/portal/desktop/request/" + sender + "/" + token;
    Waiter waiter;
    g_main_context_push_thread_default(context);
    guint sub = g_dbus_connection_signal_subscribe(bus, kBusName, "org.freedesktop.portal.Request", "Response",
                                                   path.c_str(), nullptr, G_DBUS_SIGNAL_FLAGS_NONE, OnResponse,
                                                   &waiter, nullptr);
    GVariant* params = nullptr;
    GVariant* opts = g_variant_builder_end(options);
    if (leading) {
      g_variant_ref_sink(leading);
      // (o session [, s parent], a{sv})
      const gsize n = g_variant_n_children(leading);
      std::vector<GVariant*> children;
      for (gsize i = 0; i < n; ++i) children.push_back(g_variant_get_child_value(leading, i));
      children.push_back(opts);
      params = g_variant_new_tuple(children.data(), children.size());
      for (gsize i = 0; i < n; ++i) g_variant_unref(children[i]);
      g_variant_unref(leading);
    } else {
      params = g_variant_new_tuple(&opts, 1);
    }
    GError* e = nullptr;
    GVariant* r = g_dbus_connection_call_sync(bus, kBusName, kObject, iface, method, params, G_VARIANT_TYPE("(o)"),
                                              G_DBUS_CALL_FLAGS_NONE, 5000, nullptr, &e);
    bool ok = r != nullptr;
    if (!ok) *error = std::string(method) + ": " + ErrorText(e);
    if (r) {
      const gchar* handle = nullptr;
      g_variant_get(r, "(&o)", &handle);
      if (handle && path != handle) {
        // An older portal picked its own path: listen there.
        g_dbus_connection_signal_unsubscribe(bus, sub);
        path = handle;
        sub = g_dbus_connection_signal_subscribe(bus, kBusName, "org.freedesktop.portal.Request", "Response",
                                                 path.c_str(), nullptr, G_DBUS_SIGNAL_FLAGS_NONE, OnResponse, &waiter,
                                                 nullptr);
      }
      g_variant_unref(r);
    }
    bool expired = false;
    if (ok) {
      GSource* timer = g_timeout_source_new(static_cast<guint>(timeoutMs));
      g_source_set_callback(timer, OnTimeout, &expired, nullptr);
      g_source_attach(timer, context);
      while (!waiter.done && !expired) g_main_context_iteration(context, TRUE);
      g_source_destroy(timer);
      g_source_unref(timer);
    }
    g_dbus_connection_signal_unsubscribe(bus, sub);
    // Drop what the unsubscribe left queued.
    while (g_main_context_iteration(context, FALSE)) {
    }
    g_main_context_pop_thread_default(context);
    if (ok && !waiter.done) {
      // Closing the request takes its dialog down with it.
      GVariant* c = g_dbus_connection_call_sync(bus, kBusName, path.c_str(), "org.freedesktop.portal.Request", "Close",
                                                nullptr, nullptr, G_DBUS_CALL_FLAGS_NONE, 1000, nullptr, nullptr);
      if (c) g_variant_unref(c);
      *timedOut = true;
      *error = std::string(method) + ": no answer in " + std::to_string(timeoutMs) + " ms";
      return false;
    }
    *timedOut = false;
    if (!ok) return false;
    *response = waiter.response;
    if (results) *results = waiter.results;
    else if (waiter.results) g_variant_unref(waiter.results);
    if (waiter.response != 0) {
      *error = std::string(method) + (waiter.response == 1 ? ": cancelled" : ": refused");
      return false;
    }
    return true;
  }
};

std::unique_ptr<PortalSession> PortalSession::Open(const PortalOptions& o, PortalResult* result, std::string* error) {
  std::string why;
  PortalResult res = PortalResult::kFailed;
  auto fail = [&](PortalResult r, const std::string& w) -> std::unique_ptr<PortalSession> {
    if (result) *result = r;
    if (error) *error = w;
    return nullptr;
  };
  const std::optional<std::string> saved = ReadPortalToken(o.stateDir);
  if (!o.interactive && !saved) return fail(PortalResult::kNoToken, "portal grant needed on Linux desktop");

  std::unique_ptr<PortalSession> s(new PortalSession());
  s->impl_ = std::make_unique<Impl>();
  Impl& im = *s->impl_;
  if (!im.Connect(&why)) return fail(PortalResult::kUnavailable, why);
  const uint32_t rdVersion = im.U32Property(kRemoteDesktop, "version", 0);
  const uint32_t scVersion = im.U32Property(kScreenCast, "version", 0);
  if (rdVersion == 0 || scVersion == 0) return fail(PortalResult::kUnavailable, "no RemoteDesktop or ScreenCast portal");
  s->remoteDesktopVersion_ = rdVersion;
  const int stepMs = o.interactive ? 30000 : o.nonInteractiveTimeoutMs;
  bool timedOut = false;
  uint32_t response = 0;
  // A non-interactive step that fails or would wait for the user: the token
  // no longer works.
  auto stale = [&](const std::string& w) {
    s->Close();
    if (!o.interactive) {
      ClearPortalToken(o.stateDir);
      return fail(PortalResult::kNeedsUser, "portal grant needed on Linux desktop (" + w + ")");
    }
    return fail(response == 1 ? PortalResult::kDenied : PortalResult::kFailed, w);
  };

  // CreateSession.
  {
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE_VARDICT);
    const std::string st = NextToken();
    g_variant_builder_add(&b, "{sv}", "session_handle_token", g_variant_new_string(st.c_str()));
    GVariant* results = nullptr;
    if (!im.Request(kRemoteDesktop, "CreateSession", nullptr, &b, stepMs, &response, &results, &timedOut, &why)) {
      return timedOut ? stale(why) : fail(PortalResult::kFailed, why);
    }
    const gchar* handle = nullptr;
    if (results) g_variant_lookup(results, "session_handle", "&s", &handle);
    if (handle) im.session = handle;
    if (results) g_variant_unref(results);
    if (im.session.empty()) return fail(PortalResult::kFailed, "CreateSession: no session handle");
  }
  // SelectDevices, with the restore token (RemoteDesktop v2 persists the
  // whole session: devices and screen cast sources).
  {
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE_VARDICT);
    uint32_t types = im.U32Property(kRemoteDesktop, "AvailableDeviceTypes", kDevicesAll) & kDevicesAll;
    g_variant_builder_add(&b, "{sv}", "types", g_variant_new_uint32(types ? types : kDevicesAll));
    if (rdVersion >= 2) {
      g_variant_builder_add(&b, "{sv}", "persist_mode", g_variant_new_uint32(kPersistUntilRevoked));
      if (saved) g_variant_builder_add(&b, "{sv}", "restore_token", g_variant_new_string(saved->c_str()));
    }
    if (!im.Request(kRemoteDesktop, "SelectDevices", g_variant_new("(o)", im.session.c_str()), &b, stepMs, &response,
                    nullptr, &timedOut, &why)) {
      return stale(why);
    }
  }
  // SelectSources: one monitor; the cursor as metadata when offered.
  {
    const uint32_t modes = im.U32Property(kScreenCast, "AvailableCursorModes", 0);
    const uint32_t cursor = (modes & kCursorMetadata) ? kCursorMetadata : (modes & kCursorEmbedded) ? kCursorEmbedded : 0;
    s->cursorMetadata_ = cursor == kCursorMetadata;
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&b, "{sv}", "types", g_variant_new_uint32(kSourceMonitor));
    g_variant_builder_add(&b, "{sv}", "multiple", g_variant_new_boolean(FALSE));
    if (cursor) g_variant_builder_add(&b, "{sv}", "cursor_mode", g_variant_new_uint32(cursor));
    if (!im.Request(kScreenCast, "SelectSources", g_variant_new("(o)", im.session.c_str()), &b, stepMs, &response,
                    nullptr, &timedOut, &why)) {
      return stale(why);
    }
  }
  // RequestClipboard (before Start; no Request object). Optional.
  if (o.clipboard && im.U32Property(kClipboard, "version", 0) > 0) {
    GVariant* r = g_dbus_connection_call_sync(im.bus, kBusName, kObject, kClipboard, "RequestClipboard",
                                              g_variant_new("(o@a{sv})", im.session.c_str(),
                                                            g_variant_new_array(G_VARIANT_TYPE("{sv}"), nullptr, 0)),
                                              nullptr, G_DBUS_CALL_FLAGS_NONE, 2000, nullptr, nullptr);
    if (r) g_variant_unref(r);
  }
  // Start: with a valid token the portal answers without a dialog.
  {
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE_VARDICT);
    GVariant* results = nullptr;
    const int startMs = o.interactive ? o.interactiveTimeoutMs : o.nonInteractiveTimeoutMs;
    if (!im.Request(kRemoteDesktop, "Start", g_variant_new("(os)", im.session.c_str(), o.parentWindow.c_str()), &b,
                    startMs, &response, &results, &timedOut, &why)) {
      return stale(why);
    }
    uint32_t devices = 0;
    g_variant_lookup(results, "devices", "u", &devices);
    s->devices_ = devices;
    gboolean clip = FALSE;
    if (g_variant_lookup(results, "clipboard_enabled", "b", &clip)) s->clipboard_ = clip;
    const gchar* token = nullptr;
    if (g_variant_lookup(results, "restore_token", "&s", &token) && token) {
      // Single use: the new one replaces the old one right away.
      WritePortalToken(o.stateDir, token);
    }
    GVariant* streams = g_variant_lookup_value(results, "streams", G_VARIANT_TYPE("a(ua{sv})"));
    if (streams) {
      GVariantIter it;
      g_variant_iter_init(&it, streams);
      guint32 node = 0;
      GVariant* props = nullptr;
      while (g_variant_iter_next(&it, "(u@a{sv})", &node, &props)) {
        PortalStream ps;
        ps.nodeId = node;
        g_variant_lookup(props, "position", "(ii)", &ps.x, &ps.y);
        g_variant_lookup(props, "size", "(ii)", &ps.width, &ps.height);
        const gchar* mapping = nullptr;
        if (g_variant_lookup(props, "mapping_id", "&s", &mapping) && mapping) ps.mappingId = mapping;
        s->streams_.push_back(ps);
        g_variant_unref(props);
      }
      g_variant_unref(streams);
    }
    g_variant_unref(results);
    if (s->streams_.empty()) return stale("Start: no screen cast stream");
  }
  // OpenPipeWireRemote.
  {
    GUnixFDList* fds = nullptr;
    GError* e = nullptr;
    GVariant* r = g_dbus_connection_call_with_unix_fd_list_sync(
        im.bus, kBusName, kObject, kScreenCast, "OpenPipeWireRemote",
        g_variant_new("(o@a{sv})", im.session.c_str(), g_variant_new_array(G_VARIANT_TYPE("{sv}"), nullptr, 0)),
        G_VARIANT_TYPE("(h)"), G_DBUS_CALL_FLAGS_NONE, 5000, nullptr, &fds, nullptr, &e);
    if (!r) return fail(PortalResult::kFailed, "OpenPipeWireRemote: " + ErrorText(e));
    gint32 index = -1;
    g_variant_get(r, "(h)", &index);
    g_variant_unref(r);
    s->pipewireFd_ = fds ? g_unix_fd_list_get(fds, index, nullptr) : -1;
    if (fds) g_object_unref(fds);
    if (s->pipewireFd_ < 0) return fail(PortalResult::kFailed, "OpenPipeWireRemote: no descriptor");
  }
  if (result) *result = PortalResult::kOk;
  (void)res;
  return s;
}

PortalSession::~PortalSession() { Close(); }

void PortalSession::Close() {
  if (pipewireFd_ >= 0) close(pipewireFd_);
  pipewireFd_ = -1;
  if (impl_) impl_->CloseSession();
}

GDBusConnection* PortalSession::connection() const { return impl_ ? impl_->bus : nullptr; }

const std::string& PortalSession::handle() const {
  static const std::string none;
  return impl_ ? impl_->session : none;
}

int PortalSession::ConnectToEIS(std::string* error) {
  if (!impl_ || !impl_->bus || impl_->session.empty() || impl_->closed) {
    if (error) *error = "no portal session";
    return -1;
  }
  if (remoteDesktopVersion_ < 2) {
    if (error) *error = "RemoteDesktop v" + std::to_string(remoteDesktopVersion_) + " has no ConnectToEIS";
    return -1;
  }
  GUnixFDList* fds = nullptr;
  GError* e = nullptr;
  GVariant* r = g_dbus_connection_call_with_unix_fd_list_sync(
      impl_->bus, kBusName, kObject, kRemoteDesktop, "ConnectToEIS",
      g_variant_new("(o@a{sv})", impl_->session.c_str(), g_variant_new_array(G_VARIANT_TYPE("{sv}"), nullptr, 0)),
      G_VARIANT_TYPE("(h)"), G_DBUS_CALL_FLAGS_NONE, 5000, nullptr, &fds, nullptr, &e);
  if (!r) {
    if (error) *error = "ConnectToEIS: " + ErrorText(e);
    return -1;
  }
  gint32 index = -1;
  g_variant_get(r, "(h)", &index);
  g_variant_unref(r);
  const int fd = fds ? g_unix_fd_list_get(fds, index, nullptr) : -1;
  if (fds) g_object_unref(fds);
  if (fd < 0 && error) *error = "ConnectToEIS: no descriptor";
  return fd;
}

int PortalSession::TakePipeWireFd() {
  const int fd = pipewireFd_;
  pipewireFd_ = -1;
  return fd;
}

PortalResult RequestPortalGrant(const PortalOptions& options, std::string* error) {
  PortalOptions o = options;
  o.interactive = true;
  PortalResult r = PortalResult::kFailed;
  auto s = PortalSession::Open(o, &r, error);
  if (s) s->Close();
  return r;
}

}  // namespace shs
