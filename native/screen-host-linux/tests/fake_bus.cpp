#include "fake_bus.h"

#include <gio/gio.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <mutex>
#include <thread>

extern char** environ;

namespace shs_test {

PrivateBus::PrivateBus() {
  int out[2];
  if (pipe(out) != 0) return;
  posix_spawn_file_actions_t fa;
  posix_spawn_file_actions_init(&fa);
  posix_spawn_file_actions_adddup2(&fa, out[1], 1);
  posix_spawn_file_actions_addclose(&fa, out[0]);
  char a0[] = "dbus-daemon", a1[] = "--session", a2[] = "--nofork", a3[] = "--print-address=1";
  char* argv[] = {a0, a1, a2, a3, nullptr};
  pid_t pid = -1;
  const int r = posix_spawnp(&pid, "dbus-daemon", &fa, nullptr, argv, environ);
  posix_spawn_file_actions_destroy(&fa);
  close(out[1]);
  if (r != 0) {
    close(out[0]);
    return;
  }
  pid_ = pid;
  std::string line;
  char c;
  while (read(out[0], &c, 1) == 1 && c != '\n') line += c;
  close(out[0]);
  address_ = line;
}

PrivateBus::~PrivateBus() {
  if (pid_ > 0) {
    kill(pid_, SIGTERM);
    waitpid(pid_, nullptr, 0);
  }
}

struct FakeService::Impl {
  GMainContext* context = nullptr;
  std::atomic<bool> stop{false};
  bool running = false;
  std::thread thread;
  std::mutex mu;
  std::map<std::string, Method> methods;
  std::map<std::string, GVariant*> props;
  std::vector<GDBusNodeInfo*> nodes;
  std::vector<guint> regs;
};

namespace {

void OnCall(GDBusConnection*, const gchar*, const gchar* path, const gchar* iface, const gchar* method,
            GVariant* params, GDBusMethodInvocation* inv, gpointer user) {
  auto* im = static_cast<FakeService::Impl*>(user);
  FakeService::Method m;
  {
    std::lock_guard<std::mutex> lock(im->mu);
    auto it = im->methods.find(std::string(iface) + "." + method);
    if (it != im->methods.end()) m = it->second;
  }
  if (!m) {
    g_dbus_method_invocation_return_dbus_error(inv, "org.freedesktop.DBus.Error.UnknownMethod", "not faked");
    return;
  }
  g_dbus_method_invocation_return_value(inv, m(path, params));
}

GVariant* OnGet(GDBusConnection*, const gchar*, const gchar* path, const gchar* iface, const gchar* name, GError** e,
                gpointer user) {
  auto* im = static_cast<FakeService::Impl*>(user);
  std::lock_guard<std::mutex> lock(im->mu);
  auto it = im->props.find(std::string(path) + " " + iface + " " + name);
  if (it == im->props.end()) {
    g_set_error(e, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_PROPERTY, "no %s", name);
    return nullptr;
  }
  return g_variant_ref(it->second);
}

const GDBusInterfaceVTable kVTable = {OnCall, OnGet, nullptr, {nullptr}};

}  // namespace

FakeService::FakeService(const std::string& address, const std::vector<std::string>& names)
    : impl_(std::make_unique<Impl>()) {
  if (address.empty()) return;
  impl_->context = g_main_context_new();
  g_main_context_push_thread_default(impl_->context);
  bus_ = g_dbus_connection_new_for_address_sync(
      address.c_str(),
      static_cast<GDBusConnectionFlags>(G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
                                        G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION),
      nullptr, nullptr, nullptr);
  g_main_context_pop_thread_default(impl_->context);
  if (!bus_) return;
  for (const std::string& n : names) {
    GVariant* r = g_dbus_connection_call_sync(bus_, "org.freedesktop.DBus", "/org/freedesktop/DBus",
                                              "org.freedesktop.DBus", "RequestName", g_variant_new("(su)", n.c_str(), 4u),
                                              G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, 2000, nullptr, nullptr);
    if (!r) return;
    g_variant_unref(r);
  }
  ok_ = true;
}

void FakeService::Run() {
  if (!ok_ || impl_->running) return;
  impl_->running = true;
  Impl* raw = impl_.get();
  impl_->thread = std::thread([raw] {
    g_main_context_push_thread_default(raw->context);
    while (!raw->stop) g_main_context_iteration(raw->context, TRUE);
    g_main_context_pop_thread_default(raw->context);
  });
}

FakeService::~FakeService() {
  if (impl_->running) {
    impl_->stop = true;
    g_main_context_wakeup(impl_->context);
    impl_->thread.join();
  }
  for (guint r : impl_->regs) g_dbus_connection_unregister_object(bus_, r);
  for (GDBusNodeInfo* n : impl_->nodes) g_dbus_node_info_unref(n);
  for (auto& p : impl_->props) g_variant_unref(p.second);
  if (bus_) {
    g_dbus_connection_close_sync(bus_, nullptr, nullptr);
    g_object_unref(bus_);
  }
  if (impl_->context) g_main_context_unref(impl_->context);
}

void FakeService::Add(const std::string& path, const std::string& xml) {
  GDBusNodeInfo* node = g_dbus_node_info_new_for_xml(("<node>" + xml + "</node>").c_str(), nullptr);
  if (!node) return;
  impl_->nodes.push_back(node);
  // Registered from the service's context: calls are dispatched there.
  g_main_context_push_thread_default(impl_->context);
  const guint id = g_dbus_connection_register_object(bus_, path.c_str(), node->interfaces[0], &kVTable, impl_.get(),
                                                     nullptr, nullptr);
  g_main_context_pop_thread_default(impl_->context);
  if (id) impl_->regs.push_back(id);
}

void FakeService::SetMethod(const std::string& key, Method m) {
  std::lock_guard<std::mutex> lock(impl_->mu);
  impl_->methods[key] = std::move(m);
}

void FakeService::SetProperty(const std::string& path, const std::string& iface, const std::string& name,
                              GVariant* value) {
  std::lock_guard<std::mutex> lock(impl_->mu);
  const std::string key = path + " " + iface + " " + name;
  auto it = impl_->props.find(key);
  if (it != impl_->props.end()) g_variant_unref(it->second);
  impl_->props[key] = g_variant_ref_sink(value);
}

void FakeService::Emit(const std::string& path, const std::string& iface, const std::string& signal, GVariant* params) {
  g_dbus_connection_emit_signal(bus_, nullptr, path.c_str(), iface.c_str(), signal.c_str(), params, nullptr);
  g_dbus_connection_flush_sync(bus_, nullptr, nullptr);
}

void FakeService::Change(const std::string& path, const std::string& iface, const std::string& name, GVariant* value) {
  g_variant_ref_sink(value);
  SetProperty(path, iface, name, value);
  GVariantBuilder b;
  g_variant_builder_init(&b, G_VARIANT_TYPE_VARDICT);
  g_variant_builder_add(&b, "{sv}", name.c_str(), value);
  Emit(path, "org.freedesktop.DBus.Properties", "PropertiesChanged",
       g_variant_new("(sa{sv}as)", iface.c_str(), &b, nullptr));
  g_variant_unref(value);
}

}  // namespace shs_test
