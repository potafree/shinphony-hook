#include "screen_host/clipboard_linux.h"

#include <fcntl.h>
#include <gio/gio.h>
#include <gio/gunixfdlist.h>
#include <poll.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>

#include "screen_host/clock.h"
#include "screen_host/session.h"

namespace shs {

namespace {

constexpr const char* kBusName = "org.freedesktop.portal.Desktop";
constexpr const char* kObject = "/org/freedesktop/portal/desktop";
constexpr const char* kClipboard = "org.freedesktop.portal.Clipboard";
constexpr size_t kMaxText = Session::kMaxHostClipboardBytes;

uint32_t Hash(const std::string& s) { return Fnv1a(std::vector<uint8_t>(s.begin(), s.end())); }

int RemainingMs(std::chrono::steady_clock::time_point deadline) {
  const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
  return static_cast<int>(std::max<int64_t>(0, left.count()));
}

}  // namespace

const std::vector<std::string>& TextMimeTypes() {
  static const std::vector<std::string> types = {"text/plain;charset=utf-8", "text/plain", "UTF8_STRING", "STRING",
                                                 "TEXT"};
  return types;
}

std::string PickTextMime(const std::vector<std::string>& offered) {
  static const std::vector<std::string> order = {"text/plain;charset=utf-8", "UTF8_STRING", "text/plain", "STRING",
                                                 "TEXT"};
  for (const std::string& want : order) {
    for (const std::string& o : offered) {
      if (o == want) return o;
    }
  }
  return {};
}

std::optional<std::string> ReadSelectionFd(int fd, size_t max, int timeoutMs) {
  std::string out;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
  char buf[16384];
  for (;;) {
    pollfd p{fd, POLLIN, 0};
    const int left = RemainingMs(deadline);
    const int r = poll(&p, 1, left);
    if (r < 0 && errno == EINTR) continue;
    if (r <= 0) return std::nullopt;  // timeout or error
    const ssize_t n = read(fd, buf, sizeof buf);
    if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
    if (n < 0) return std::nullopt;
    if (n == 0) return out;
    if (out.size() + static_cast<size_t>(n) > max) return std::nullopt;
    out.append(buf, static_cast<size_t>(n));
  }
}

bool WriteSelectionFd(int fd, const std::string& data, int timeoutMs) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
  size_t off = 0;
  while (off < data.size()) {
    pollfd p{fd, POLLOUT, 0};
    const int r = poll(&p, 1, RemainingMs(deadline));
    if (r < 0 && errno == EINTR) continue;
    if (r <= 0) return false;
    const ssize_t n = write(fd, data.data() + off, data.size() - off);
    if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
    if (n <= 0) return false;
    off += static_cast<size_t>(n);
  }
  return true;
}

void ClipboardGuard::NoteOurs(const std::string& text, int64_t now) {
  const uint32_t h = Hash(text);
  while (!ours_.empty() && (now - ours_.front().second > kOursMicros || ours_.size() >= 16)) ours_.pop_front();
  ours_.emplace_back(h, now);
  // The client has it or should not get it: the same text again is no news.
  last_ = h;
  haveLast_ = true;
}

bool ClipboardGuard::ShouldForward(const std::string& text, int64_t now) {
  if (text.empty()) return false;
  const uint32_t h = Hash(text);
  while (!ours_.empty() && now - ours_.front().second > kOursMicros) ours_.pop_front();
  for (const auto& o : ours_) {
    if (o.first == h) return false;
  }
  if (haveLast_ && h == last_) return false;
  last_ = h;
  haveLast_ = true;
  return true;
}

ClipboardCore::ClipboardCore(std::function<void()> own, std::function<void(std::string)> toClient)
    : own_(std::move(own)), toClient_(std::move(toClient)) {}

void ClipboardCore::SetFromClient(const std::string& text, int64_t now) {
  {
    std::lock_guard<std::mutex> lock(mu_);
    guard_.NoteOurs(text, now);
    offer_ = text;
    known_ = text;
    pasting_ = false;
    saved_.reset();
    restoreAt_ = -1;  // the client's text wins over a pending restore
  }
  if (own_) own_();
}

void ClipboardCore::BeginPaste(const std::string& run, int64_t now) {
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (!pasting_ && restoreAt_ < 0) saved_ = known_;
    pasting_ = true;
    restoreAt_ = -1;
    guard_.NoteOurs(run, now);
    offer_ = run;
  }
  if (own_) own_();
}

void ClipboardCore::EndPaste(int64_t now) {
  std::lock_guard<std::mutex> lock(mu_);
  if (!pasting_) return;
  pasting_ = false;
  restoreAt_ = now + kRestoreMicros;
}

void ClipboardCore::Poll(int64_t now) {
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (restoreAt_ < 0 || now < restoreAt_) return;
    restoreAt_ = -1;
    if (!saved_) return;  // nothing known was there: the run stays
    guard_.NoteOurs(*saved_, now);
    offer_ = *saved_;
    known_ = saved_;
    saved_.reset();
  }
  if (own_) own_();
}

void ClipboardCore::ReadFromOther(const std::string& text, int64_t now) {
  bool send;
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (pasting_ || restoreAt_ >= 0) {
      // An app took the selection during a paste: that is what to restore.
      saved_ = text;
    } else {
      known_ = text;
    }
    send = text.size() <= kMaxText && guard_.ShouldForward(text, now);
  }
  if (send && toClient_) toClient_(text);
}

std::string ClipboardCore::Offer() {
  std::lock_guard<std::mutex> lock(mu_);
  return offer_;
}

void ClipboardCore::Served() {
  std::lock_guard<std::mutex> lock(mu_);
  ++served_;
}

uint64_t ClipboardCore::served() {
  std::lock_guard<std::mutex> lock(mu_);
  return served_;
}

std::optional<std::string> ClipboardCore::known() {
  std::lock_guard<std::mutex> lock(mu_);
  return known_;
}

struct PortalClipboard::Impl {
  GDBusConnection* bus = nullptr;
  std::string session;
  GMainContext* context = nullptr;
  std::atomic<bool> stop{false};
  std::thread thread;
  guint ownerSub = 0, transferSub = 0;
  std::unique_ptr<ClipboardCore> core;
  std::mutex servedMu;
  std::condition_variable servedCv;

  ~Impl() {
    if (thread.joinable()) {
      // A quit before the loop ran would be lost: a flag and a wakeup.
      stop = true;
      g_main_context_wakeup(context);
      thread.join();
    }
    if (ownerSub) g_dbus_connection_signal_unsubscribe(bus, ownerSub);
    if (transferSub) g_dbus_connection_signal_unsubscribe(bus, transferSub);
    if (context) g_main_context_unref(context);
    if (bus) g_object_unref(bus);
  }

  void Own() {
    GVariantBuilder types;
    g_variant_builder_init(&types, G_VARIANT_TYPE("as"));
    for (const std::string& t : TextMimeTypes()) g_variant_builder_add(&types, "s", t.c_str());
    GVariantBuilder opts;
    g_variant_builder_init(&opts, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&opts, "{sv}", "mime_types", g_variant_builder_end(&types));
    GVariant* r = g_dbus_connection_call_sync(bus, kBusName, kObject, kClipboard, "SetSelection",
                                              g_variant_new("(oa{sv})", session.c_str(), &opts), nullptr,
                                              G_DBUS_CALL_FLAGS_NONE, 2000, nullptr, nullptr);
    if (r) g_variant_unref(r);
  }

  void OnOwnerChanged(GVariant* params) {
    const gchar* path = nullptr;
    GVariant* options = nullptr;
    g_variant_get(params, "(&o@a{sv})", &path, &options);
    const bool mine = path && session == path;
    gboolean ours = FALSE;
    std::vector<std::string> types;
    if (options) {
      g_variant_lookup(options, "session_is_owner", "b", &ours);
      GVariant* mt = g_variant_lookup_value(options, "mime_types", G_VARIANT_TYPE("as"));
      if (mt) {
        GVariantIter it;
        g_variant_iter_init(&it, mt);
        const gchar* s = nullptr;
        while (g_variant_iter_next(&it, "&s", &s)) types.emplace_back(s);
        g_variant_unref(mt);
      }
      g_variant_unref(options);
    }
    if (!mine || ours) return;
    const std::string mime = PickTextMime(types);
    if (mime.empty()) return;
    GUnixFDList* fds = nullptr;
    GVariant* r = g_dbus_connection_call_with_unix_fd_list_sync(
        bus, kBusName, kObject, kClipboard, "SelectionRead", g_variant_new("(os)", session.c_str(), mime.c_str()),
        G_VARIANT_TYPE("(h)"), G_DBUS_CALL_FLAGS_NONE, 2000, nullptr, &fds, nullptr, nullptr);
    if (!r) return;
    gint32 index = -1;
    g_variant_get(r, "(h)", &index);
    g_variant_unref(r);
    const int fd = fds ? g_unix_fd_list_get(fds, index, nullptr) : -1;
    if (fds) g_object_unref(fds);
    if (fd < 0) return;
    std::optional<std::string> text = ReadSelectionFd(fd, kMaxText, 1000);
    close(fd);
    if (text && !text->empty()) core->ReadFromOther(*text, NowMicros());
  }

  void OnTransfer(GVariant* params) {
    const gchar* path = nullptr;
    const gchar* mime = nullptr;
    guint32 serial = 0;
    g_variant_get(params, "(&o&su)", &path, &mime, &serial);
    if (!path || session != path) return;
    GUnixFDList* fds = nullptr;
    GVariant* r = g_dbus_connection_call_with_unix_fd_list_sync(
        bus, kBusName, kObject, kClipboard, "SelectionWrite", g_variant_new("(ou)", session.c_str(), serial),
        G_VARIANT_TYPE("(h)"), G_DBUS_CALL_FLAGS_NONE, 2000, nullptr, &fds, nullptr, nullptr);
    bool ok = false;
    if (r) {
      gint32 index = -1;
      g_variant_get(r, "(h)", &index);
      g_variant_unref(r);
      const int fd = fds ? g_unix_fd_list_get(fds, index, nullptr) : -1;
      if (fd >= 0) {
        ok = WriteSelectionFd(fd, core->Offer(), 1000);
        close(fd);
      }
    }
    if (fds) g_object_unref(fds);
    GVariant* d = g_dbus_connection_call_sync(bus, kBusName, kObject, kClipboard, "SelectionWriteDone",
                                              g_variant_new("(oub)", session.c_str(), serial, ok ? TRUE : FALSE),
                                              nullptr, G_DBUS_CALL_FLAGS_NONE, 2000, nullptr, nullptr);
    if (d) g_variant_unref(d);
    {
      std::lock_guard<std::mutex> lock(servedMu);
      core->Served();
    }
    servedCv.notify_all();
  }
};

namespace {

void OnSignal(GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar* signal, GVariant* params,
              gpointer user) {
  auto* im = static_cast<PortalClipboard::Impl*>(user);
  if (g_strcmp0(signal, "SelectionOwnerChanged") == 0) im->OnOwnerChanged(params);
  else if (g_strcmp0(signal, "SelectionTransfer") == 0) im->OnTransfer(params);
}

gboolean OnPoll(gpointer user) {
  static_cast<PortalClipboard::Impl*>(user)->core->Poll(NowMicros());
  return G_SOURCE_CONTINUE;
}

}  // namespace

std::unique_ptr<PortalClipboard> PortalClipboard::Start(GDBusConnection* bus, const std::string& session,
                                                        std::function<void(std::string)> toClient) {
  if (!bus || session.empty()) return nullptr;
  std::unique_ptr<PortalClipboard> c(new PortalClipboard());
  c->impl_ = std::make_unique<Impl>();
  Impl& im = *c->impl_;
  im.bus = G_DBUS_CONNECTION(g_object_ref(bus));
  im.session = session;
  Impl* raw = &im;
  im.core = std::make_unique<ClipboardCore>([raw] { raw->Own(); }, std::move(toClient));
  im.context = g_main_context_new();
  // Signals are delivered in the thread-default context at subscription.
  g_main_context_push_thread_default(im.context);
  im.ownerSub = g_dbus_connection_signal_subscribe(bus, kBusName, kClipboard, "SelectionOwnerChanged", kObject,
                                                   nullptr, G_DBUS_SIGNAL_FLAGS_NONE, OnSignal, raw, nullptr);
  im.transferSub = g_dbus_connection_signal_subscribe(bus, kBusName, kClipboard, "SelectionTransfer", kObject,
                                                      nullptr, G_DBUS_SIGNAL_FLAGS_NONE, OnSignal, raw, nullptr);
  g_main_context_pop_thread_default(im.context);
  GSource* timer = g_timeout_source_new(50);
  g_source_set_callback(timer, OnPoll, raw, nullptr);
  g_source_attach(timer, im.context);
  g_source_unref(timer);
  im.thread = std::thread([raw] {
    g_main_context_push_thread_default(raw->context);
    while (!raw->stop) g_main_context_iteration(raw->context, TRUE);
    g_main_context_pop_thread_default(raw->context);
  });
  return c;
}

PortalClipboard::~PortalClipboard() = default;

void PortalClipboard::SetFromClient(const std::string& text) { impl_->core->SetFromClient(text, NowMicros()); }

uint64_t PortalClipboard::BeginPaste(const std::string& run) {
  const uint64_t before = impl_->core->served();
  impl_->core->BeginPaste(run, NowMicros());
  return before;
}

bool PortalClipboard::WaitServed(uint64_t before, int timeoutMs) {
  std::unique_lock<std::mutex> lock(impl_->servedMu);
  return impl_->servedCv.wait_for(lock, std::chrono::milliseconds(timeoutMs),
                                  [&] { return impl_->core->served() > before; });
}

void PortalClipboard::EndPaste() { impl_->core->EndPaste(NowMicros()); }

}  // namespace shs
