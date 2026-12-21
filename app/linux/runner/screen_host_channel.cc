#include "screen_host_channel.h"

// Before any X11 header: X.h defines macros (ClientMessage, KeyPress, ...)
// that clash with the host's names.
#include "screen_host/host_linux.h"

#include <gdk/gdk.h>
#ifdef GDK_WINDOWING_X11
#include <gdk/gdkx.h>
// Xlib's "#define Status int" would rename ScreenHost::Status().
#undef Status
#endif
#ifdef GDK_WINDOWING_WAYLAND
#include <gdk/gdkwayland.h>
#endif

#include <cstdlib>
#include <cstring>
#include <memory>
#include <thread>

struct _ScreenHostChannel {
  // Shared with a grant in flight: the portal's dialog may outlive the window.
  std::shared_ptr<shs::ScreenHost> host;
  FlMethodChannel* channel = nullptr;
  GtkWindow* window = nullptr;
  bool granting = false;
  bool exported = false;  // a Wayland handle for the dialog's parent
  std::shared_ptr<bool> alive = std::make_shared<bool>(true);
};

namespace {

FlValue* StatusMap(shs::ScreenHost& host) {
  const shs::HostStatus s = host.Status();
  FlValue* permissions = fl_value_new_map();
  fl_value_set_string_take(permissions, "screen", fl_value_new_bool(s.screenPermission));
  fl_value_set_string_take(permissions, "input", fl_value_new_bool(s.inputPermission));
  FlValue* m = fl_value_new_map();
  fl_value_set_string_take(m, "v", fl_value_new_int(1));
  fl_value_set_string_take(m, "pid", fl_value_new_int(s.pid));
  fl_value_set_string_take(m, "startedAt", fl_value_new_int(s.startedAtMs));
  fl_value_set_string_take(m, "enabled", fl_value_new_bool(s.enabled));
  fl_value_set_string_take(m, "listening", fl_value_new_bool(s.listening));
  fl_value_set_string_take(m, "port", fl_value_new_int(s.port));
  fl_value_set_string_take(m, "permissions", permissions);
  fl_value_set_string_take(m, "desktop", fl_value_new_string(s.desktop.c_str()));
  fl_value_set_string_take(m, "session", fl_value_new_bool(s.session));
  return m;
}

void RespondStatus(FlMethodCall* call, shs::ScreenHost& host) {
  g_autoptr(FlValue) status = StatusMap(host);
  fl_method_call_respond_success(call, status, nullptr);
}

// What the user reads when the portal gave no grant.
const char* GrantMessage(shs::PortalResult r) {
  switch (r) {
    case shs::PortalResult::kDenied:
      return "The desktop's dialog was cancelled.";
    case shs::PortalResult::kUnavailable:
      return "This desktop has no portal for screen sharing and remote input "
             "(xdg-desktop-portal with RemoteDesktop and ScreenCast, in a Wayland session).";
    default:
      return "The desktop portal did not grant access.";
  }
}

struct GrantJob {
  ScreenHostChannel* self;
  std::shared_ptr<bool> alive;
  std::shared_ptr<shs::ScreenHost> host;
  FlMethodCall* call;
  std::string parent;
  shs::PortalResult result = shs::PortalResult::kFailed;
};

// Back on the main thread: answer the call with the outcome.
gboolean GrantDone(gpointer data) {
  std::unique_ptr<GrantJob> job(static_cast<GrantJob*>(data));
  if (*job->alive) {
    ScreenHostChannel* self = job->self;
    self->granting = false;
#ifdef GDK_WINDOWING_WAYLAND
    if (self->exported) {
      GdkWindow* w = gtk_widget_get_window(GTK_WIDGET(self->window));
      if (w != nullptr && GDK_IS_WAYLAND_WINDOW(w)) gdk_wayland_window_unexport_handle(w);
      self->exported = false;
    }
#endif
  }
  if (job->result == shs::PortalResult::kOk) {
    RespondStatus(job->call, *job->host);
  } else {
    fl_method_call_respond_error(job->call, shs::PortalResultName(job->result), GrantMessage(job->result),
                                 nullptr, nullptr);
  }
  g_object_unref(job->call);
  return G_SOURCE_REMOVE;
}

// The portal's dialog blocks until the user answers (up to two minutes):
// on its own thread, so the window stays responsive.
void StartGrant(GrantJob* job) {
  std::thread([job] {
    std::string error;
    job->result = job->host->RequestGrant(job->parent, &error);
    if (!error.empty()) g_message("screen host grant: %s", error.c_str());
    g_idle_add(GrantDone, job);
  }).detach();
}

#ifdef GDK_WINDOWING_WAYLAND
void OnExported(GdkWindow*, const char* handle, gpointer data) {
  auto* job = static_cast<GrantJob*>(data);
  if (handle != nullptr) job->parent = std::string("wayland:") + handle;
  StartGrant(job);
}
#endif

void RequestGrant(ScreenHostChannel* self, FlMethodCall* call) {
  if (self->granting) {
    fl_method_call_respond_error(call, "grant-pending", "The desktop's dialog is already open.", nullptr, nullptr);
    return;
  }
  self->granting = true;
  auto* job = new GrantJob{self, self->alive, self->host, FL_METHOD_CALL(g_object_ref(call)), ""};
  GdkWindow* w = self->window ? gtk_widget_get_window(GTK_WIDGET(self->window)) : nullptr;
#ifdef GDK_WINDOWING_X11
  if (w != nullptr && GDK_IS_X11_WINDOW(w)) {
    g_autofree gchar* parent = g_strdup_printf("x11:%lx", static_cast<unsigned long>(gdk_x11_window_get_xid(w)));
    job->parent = parent;
  }
#endif
#ifdef GDK_WINDOWING_WAYLAND
  // xdg-foreign: the dialog is placed over this window.
  if (w != nullptr && GDK_IS_WAYLAND_WINDOW(w) &&
      gdk_wayland_window_export_handle(w, OnExported, job, nullptr)) {
    self->exported = true;
    return;
  }
#endif
  StartGrant(job);
}

void MethodCall(FlMethodChannel*, FlMethodCall* call, gpointer user_data) {
  auto* self = static_cast<ScreenHostChannel*>(user_data);
  const gchar* method = fl_method_call_get_name(call);
  const bool grant = strcmp(method, "requestScreenRecording") == 0 || strcmp(method, "requestAccessibility") == 0;
  if (strcmp(method, "setEnabled") != 0 && strcmp(method, "refresh") != 0 && !grant) {
    fl_method_call_respond_not_implemented(call, nullptr);
    return;
  }
  if (!self->host) {
    fl_method_call_respond_error(call, "host-unavailable", "the screen host could not use the Hook state folder",
                                 nullptr, nullptr);
    return;
  }
  if (strcmp(method, "setEnabled") == 0) {
    FlValue* on = fl_method_call_get_args(call);
    if (on == nullptr || fl_value_get_type(on) != FL_VALUE_TYPE_BOOL) {
      fl_method_call_respond_error(call, "bad-arguments", method, nullptr, nullptr);
      return;
    }
    self->host->SetEnabled(fl_value_get_bool(on));
  } else if (strcmp(method, "refresh") == 0) {
    self->host->Refresh();
  } else {
    // One portal grant covers the screen cast and input.
    RequestGrant(self, call);
    return;
  }
  RespondStatus(call, *self->host);
}

}  // namespace

std::string screen_host_state_dir(char** arguments) {
  std::vector<std::string> args;
  for (char** a = arguments; a != nullptr && *a != nullptr; ++a) args.emplace_back(*a);
  const char* env = getenv("SHINPHONY_HOOK_STATE_DIR");
  return shs::ResolveStateDir(args, env ? env : "", g_get_home_dir());
}

ScreenHostChannel* screen_host_channel_new(FlBinaryMessenger* messenger, GtkWindow* window,
                                           const std::string& state_dir) {
  auto* self = new ScreenHostChannel;
  self->window = window;
  if (!state_dir.empty()) {
    shs::ScreenHost::Options options;
    options.stateDir = state_dir;
    self->host = std::make_shared<shs::ScreenHost>(std::move(options));
    // The switch as the user left it; a ticket already waiting (the CLI
    // starts the app for one) is answered with it applied.
    if (!self->host->Start(shs::ReadSavedSwitch(state_dir))) self->host.reset();
  }
  g_autoptr(FlStandardMethodCodec) codec = fl_standard_method_codec_new();
  self->channel = fl_method_channel_new(messenger, "net.potafree.shinphony.hook/screen-host", FL_METHOD_CODEC(codec));
  fl_method_channel_set_method_call_handler(self->channel, MethodCall, self, nullptr);
  return self;
}

void screen_host_channel_free(ScreenHostChannel* self) {
  if (self == nullptr) return;
  *self->alive = false;
  fl_method_channel_set_method_call_handler(self->channel, nullptr, nullptr, nullptr);
  g_object_unref(self->channel);
  if (self->host) self->host->Stop();
  delete self;
}
