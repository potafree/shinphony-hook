#include "screen_host/server_posix.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <deque>

#include "screen_host/clock.h"
#include "screen_host/udp_socket.h"

namespace shs {

namespace {

#ifdef MSG_NOSIGNAL
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;  // SO_NOSIGPIPE is set on the socket
#endif

void NoSigPipe(int s) {
#ifdef SO_NOSIGPIPE
  int on = 1;
  setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
#else
  (void)s;
#endif
}

bool SendAll(int s, const proto::Bytes& b) {
  size_t off = 0;
  while (off < b.size()) {
    const ssize_t n = send(s, b.data() + off, b.size() - off, kSendFlags);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return false;
    off += static_cast<size_t>(n);
  }
  return true;
}

// Sends Bye and closes, letting the bytes leave first.
void ByeAndClose(int s, proto::ByeReason reason, const std::string& detail) {
  SendAll(s, proto::Bye(reason, detail));
  shutdown(s, SHUT_WR);
  close(s);
}

}  // namespace

// One authenticated session: a strand thread runs the Session (tasks and a
// 16 ms tick), a reader decodes client messages, a writer sends.
class SessionRunner : public std::enable_shared_from_this<SessionRunner> {
 public:
  SessionRunner(int s, proto::Reader reader, std::vector<proto::ClientMessage> early, proto::Hello hello,
                DesktopState desktop, std::function<void(DesktopState)> desktopChanged,
                std::function<DesktopState()> desktopNow, std::function<void()> onEnd, UdpBinding udp)
      : socket_(s),
        reader_(std::move(reader)),
        early_(std::move(early)),
        hello_(std::move(hello)),
        desktop_(desktop),
        desktopChanged_(std::move(desktopChanged)),
        desktopNow_(std::move(desktopNow)),
        onEnd_(std::move(onEnd)),
        udp_(std::move(udp)) {}

  ~SessionRunner() { Join(); }

  void Start(const ScreenServer::DepsFactory& makeDeps) {
    std::weak_ptr<SessionRunner> weak = weak_from_this();
    PipelineEvents ev;
    ev.admit = [weak](int64_t t) {
      auto self = weak.lock();
      return self && self->session_ && self->session_->Admit(t);
    };
    ev.frame = [weak](EncodedUnit u) {
      if (auto self = weak.lock()) self->Post([self, u = std::move(u)] { self->session_->OnFrame(u, NowMicros()); });
    };
    ev.picture = [weak](double share) {
      if (auto self = weak.lock()) self->Post([self, share] { self->session_->OnPicture(share, NowMicros()); });
    };
    ev.cursor = [weak](int x, int y, bool visible) {
      if (auto self = weak.lock()) self->Post([self, x, y, visible] { self->session_->OnCursor(x, y, visible); });
    };
    ev.cursorImage = [weak](int hx, int hy, int w, int h, std::vector<uint8_t> png) {
      if (auto self = weak.lock()) {
        self->Post([self, hx, hy, w, h, png = std::move(png)] { self->session_->OnCursorImage(hx, hy, w, h, png); });
      }
    };
    ev.desktop = [weak](DesktopState d) {
      if (auto self = weak.lock()) self->Post([self, d] { self->session_->OnDesktop(d, NowMicros()); });
    };
    ev.inputBlocked = [weak](bool blocked) {
      if (auto self = weak.lock()) self->Post([self, blocked] { self->session_->OnInputBlocked(blocked); });
    };
    ev.clipboard = [weak](std::string text) {
      if (auto self = weak.lock()) {
        self->Post([self, text = std::move(text)] { self->session_->OnHostClipboard(text); });
      }
    };
    deps_ = makeDeps(ev);
    Session::Ports ports;
    ports.send = [this](proto::Bytes b) {
      std::lock_guard<std::mutex> lock(writeMu_);
      writeQueue_.push_back(std::move(b));
      writeCv_.notify_one();
    };
    ports.close = [this] {
      std::lock_guard<std::mutex> lock(writeMu_);
      closing_ = true;
      writeCv_.notify_one();
    };
    ports.video = deps_.video.get();
    ports.input = deps_.input.get();
    ports.desktopChanged = desktopChanged_;
    ports.desktopNow = desktopNow_;
    if (udp_.enabled()) {
      // The ticket's media socket (bindIp): datagrams go to the strand.
      ports.openUdp = [weak, binding = udp_]() -> std::unique_ptr<udp::UdpLink> {
        return udp::OpenUdpLink(binding, [weak](std::vector<uint8_t> d, udp::Endpoint from) {
          if (auto self = weak.lock()) {
            self->Post([self, d = std::move(d), from] {
              self->session_->OnDatagram(d.data(), d.size(), from, NowMicros());
            });
          }
        });
      };
    }
    session_ = std::make_unique<Session>(std::move(ports));

    auto self = shared_from_this();
    writer_ = std::thread([self] { self->WriterLoop(); });
    strand_ = std::thread([self] { self->StrandLoop(); });
    reader_thread_ = std::thread([self] { self->ReaderLoop(); });
  }

  // Ends the session from the host side with Bye(host stopped).
  void Stop() {
    Post([this] { EndWithBye(proto::ByeReason::kHostStopped, "host stopped"); });
  }

  bool done() const { return done_; }

  void Join() {
    for (std::thread* t : {&strand_, &writer_, &reader_thread_}) {
      if (t->joinable() && t->get_id() != std::this_thread::get_id()) t->join();
    }
  }

 private:
  void Post(std::function<void()> task) {
    std::lock_guard<std::mutex> lock(taskMu_);
    if (strandDone_) return;
    tasks_.push_back(std::move(task));
    taskCv_.notify_one();
  }

  void EndWithBye(proto::ByeReason reason, const std::string& detail) {
    if (session_->closed()) return;
    {
      std::lock_guard<std::mutex> lock(writeMu_);
      writeQueue_.push_back(proto::Bye(reason, detail));
    }
    session_->Close();
  }

  void StrandLoop() {
    session_->Begin(hello_, desktop_, NowMicros(), early_);
    early_.clear();
    auto nextTick = std::chrono::steady_clock::now();
    for (;;) {
      std::vector<std::function<void()>> batch;
      auto wake = nextTick;
      const int64_t now = NowMicros();
      for (const int64_t due : {session_->InputDueMicros(), session_->UdpDueMicros(now)}) {
        if (due < 0) continue;
        const auto wait = std::chrono::microseconds(std::max<int64_t>(0, due - now));
        wake = std::min(wake, std::chrono::steady_clock::now() + wait);
      }
      {
        std::unique_lock<std::mutex> lock(taskMu_);
        taskCv_.wait_until(lock, wake, [&] { return !tasks_.empty(); });
        batch.swap(tasks_);
      }
      for (auto& t : batch) {
        if (!session_->closed()) t();
      }
      if (!session_->closed()) session_->PumpInput(NowMicros());
      if (!session_->closed()) session_->PumpUdp(NowMicros());
      if (std::chrono::steady_clock::now() >= nextTick) {
        if (!session_->closed()) session_->Tick(NowMicros());
        nextTick = std::chrono::steady_clock::now() + std::chrono::milliseconds(16);
      }
      if (session_->closed()) break;
    }
    {
      std::lock_guard<std::mutex> lock(taskMu_);
      strandDone_ = true;
      tasks_.clear();
    }
    // Closing the session stopped the pipeline: free it now (the portal
    // session and the GPU), not when the next client comes.
    deps_ = SessionDeps{};
    {
      std::lock_guard<std::mutex> lock(writeMu_);
      closing_ = true;
      writeCv_.notify_one();
    }
  }

  void ReaderLoop() {
    reader_.set_max_payload(proto::kMaxPayload);
    uint8_t buf[16384];
    for (;;) {
      const ssize_t n = recv(socket_, buf, sizeof buf, 0);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) break;
      std::vector<proto::ClientMessage> msgs;
      const proto::ReadStatus st = reader_.Feed(buf, static_cast<size_t>(n), &msgs);
      for (auto& m : msgs) {
        Post([this, m = std::move(m)] { session_->OnMessage(m, NowMicros()); });
      }
      if (st != proto::ReadStatus::kOk) {
        Post([this] { EndWithBye(proto::ByeReason::kProtocolError, "protocol error"); });
        return;
      }
    }
    // The client left.
    Post([this] { session_->Close(); });
  }

  void WriterLoop() {
    for (;;) {
      proto::Bytes next;
      {
        std::unique_lock<std::mutex> lock(writeMu_);
        writeCv_.wait(lock, [&] { return !writeQueue_.empty() || closing_; });
        if (writeQueue_.empty()) break;  // closing and drained
        next = std::move(writeQueue_.front());
        writeQueue_.pop_front();
      }
      const size_t size = next.size();
      if (!SendAll(socket_, next)) {
        Post([this] { session_->Close(); });
        std::unique_lock<std::mutex> lock(writeMu_);
        writeCv_.wait(lock, [&] { return closing_; });
        break;
      }
      session_->OnSent(size, NowMicros());
    }
    // A graceful close: the client reads everything (Bye included) before
    // the end of the stream; shutdown also wakes the reader.
    shutdown(socket_, SHUT_RDWR);
    // The reader may still be in recv on this descriptor: close it only once
    // the reader is done (Join), so the number is not reused under it.
    done_ = true;
    if (onEnd_) onEnd_();
  }

 public:
  void CloseSocket() {
    if (socket_ >= 0) close(socket_);
    socket_ = -1;
  }

 private:
  int socket_;
  proto::Reader reader_;
  std::vector<proto::ClientMessage> early_;
  proto::Hello hello_;
  DesktopState desktop_;
  std::function<void(DesktopState)> desktopChanged_;
  std::function<DesktopState()> desktopNow_;
  std::function<void()> onEnd_;
  UdpBinding udp_;
  SessionDeps deps_;
  std::unique_ptr<Session> session_;

  std::mutex taskMu_;
  std::condition_variable taskCv_;
  std::vector<std::function<void()>> tasks_;
  bool strandDone_ = false;

  std::mutex writeMu_;
  std::condition_variable writeCv_;
  std::deque<proto::Bytes> writeQueue_;
  bool closing_ = false;

  std::atomic<bool> done_{false};
  std::thread strand_, writer_, reader_thread_;
};

namespace {

// Joins a finished session's threads and closes its socket.
void Retire(const std::shared_ptr<SessionRunner>& s) {
  if (!s) return;
  s->Join();
  s->CloseSocket();
}

}  // namespace

ScreenServer::ScreenServer(Config config, TokenGate* gate, DepsFactory makeDeps, std::function<DesktopState()> desktop,
                           std::function<void(DesktopState)> desktopChanged)
    : config_(config),
      gate_(gate),
      makeDeps_(std::move(makeDeps)),
      desktop_(std::move(desktop)),
      desktopChanged_(std::move(desktopChanged)) {}

ScreenServer::~ScreenServer() { Stop(); }

bool ScreenServer::Start() {
  if (listener_ >= 0) return true;
  stopping_ = false;
  if (pipe(wake_) != 0) return false;
  for (int fd : wake_) fcntl(fd, F_SETFD, FD_CLOEXEC);
  for (int port = config_.firstPort; port <= config_.lastPort; ++port) {
    const int s = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
    if (s < 0) break;
#ifdef __linux__
    // Linux refuses a bind next to any socket listening on the port, with
    // or without SO_REUSEADDR (unlike Windows, where it would share the
    // port); the option only lets a restart reuse a port whose old
    // connections are in TIME_WAIT.
    int on = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
#endif
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(static_cast<uint16_t>(port));
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(s, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0 && listen(s, 8) == 0) {
      listener_ = s;
      port_ = port;
      acceptThread_ = std::thread([this] { AcceptLoop(); });
      return true;
    }
    close(s);
  }
  for (int& fd : wake_) {
    close(fd);
    fd = -1;
  }
  return false;
}

void ScreenServer::Stop() {
  if (listener_ < 0) return;
  stopping_ = true;
  const char c = 1;
  (void)!write(wake_[1], &c, 1);
  if (acceptThread_.joinable()) acceptThread_.join();
  close(listener_);
  listener_ = -1;
  for (int& fd : wake_) {
    close(fd);
    fd = -1;
  }
  std::shared_ptr<SessionRunner> session;
  {
    std::unique_lock<std::mutex> lock(mu_);
    for (int s : pendingSockets_) shutdown(s, SHUT_RDWR);
    pendingDone_.wait(lock, [&] { return pending_ == 0; });
    session = std::move(session_);
  }
  if (session) {
    session->Stop();
    Retire(session);
  }
  port_ = 0;
}

bool ScreenServer::sessionActive() {
  std::lock_guard<std::mutex> lock(mu_);
  return session_ && !session_->done();
}

void ScreenServer::AcceptLoop() {
  for (;;) {
    pollfd fds[2] = {{listener_, POLLIN, 0}, {wake_[0], POLLIN, 0}};
    const int r = poll(fds, 2, -1);
    if (stopping_) return;
    if (r < 0 || !(fds[0].revents & POLLIN)) continue;
    const int s = accept(listener_, nullptr, nullptr);
    if (s < 0) continue;
    fcntl(s, F_SETFD, FD_CLOEXEC);
    NoSigPipe(s);
    int nodelay = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof nodelay);
    {
      std::lock_guard<std::mutex> lock(mu_);
      if (pending_ >= config_.maxPending) {
        ByeAndClose(s, proto::ByeReason::kBusy, "busy");
        continue;
      }
      ++pending_;
      pendingSockets_.push_back(s);
    }
    std::thread([this, s] { PreAuth(s); }).detach();
  }
}

void ScreenServer::PreAuth(int s) {
  auto finish = [&] {
    std::lock_guard<std::mutex> lock(mu_);
    pendingSockets_.erase(std::remove(pendingSockets_.begin(), pendingSockets_.end(), s), pendingSockets_.end());
    --pending_;
    pendingDone_.notify_all();
  };
  proto::Reader reader;
  reader.set_max_payload(proto::kMaxPreAuthPayload);
  std::vector<proto::ClientMessage> msgs;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(config_.helloTimeoutMs);
  proto::ReadStatus st = proto::ReadStatus::kOk;
  while (msgs.empty() && st == proto::ReadStatus::kOk) {
    const auto left =
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
    if (left <= 0 || stopping_) break;
    pollfd p{s, POLLIN, 0};
    const int r = poll(&p, 1, static_cast<int>(left));
    if (r < 0 && errno == EINTR) continue;
    if (r <= 0) break;
    uint8_t buf[4096];
    const ssize_t n = recv(s, buf, sizeof buf, 0);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) break;
    st = reader.Feed(buf, static_cast<size_t>(n), &msgs);
  }
  if (st != proto::ReadStatus::kOk) {
    ByeAndClose(s, proto::ByeReason::kProtocolError, "protocol error");
    finish();
    return;
  }
  const proto::Hello* hello = msgs.empty() ? nullptr : std::get_if<proto::Hello>(&msgs[0]);
  UdpBinding udp;
  if (!hello || !gate_->Consume(hello->token, NowMicros(), &udp)) {
    ByeAndClose(s, proto::ByeReason::kAuth, "auth");
    finish();
    return;
  }
  if (hello->version != proto::kVersion) {
    ByeAndClose(s, proto::ByeReason::kProtocolError, "version");
    finish();
    return;
  }
  std::shared_ptr<SessionRunner> previous;
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (stopping_) {
      ByeAndClose(s, proto::ByeReason::kHostStopped, "host stopped");
    } else if (session_ && !session_->done()) {
      ByeAndClose(s, proto::ByeReason::kBusy, "busy");
    } else {
      SendAll(s, proto::Accepted());
      previous = std::move(session_);
      std::vector<proto::ClientMessage> early(std::make_move_iterator(msgs.begin() + 1),
                                              std::make_move_iterator(msgs.end()));
      session_ = std::make_shared<SessionRunner>(s, std::move(reader), std::move(early), *hello,
                                                 desktop_ ? desktop_() : DesktopState::kActive, desktopChanged_, desktop_,
                                                 [this] {
                                                   if (sessionChanged_) sessionChanged_(false);
                                                 },
                                                 std::move(udp));
      if (sessionChanged_) sessionChanged_(true);
      session_->Start(makeDeps_);
    }
    pendingSockets_.erase(std::remove(pendingSockets_.begin(), pendingSockets_.end(), s), pendingSockets_.end());
    --pending_;
    pendingDone_.notify_all();
  }
  Retire(previous);  // a finished session's threads and socket
}

}  // namespace shs
