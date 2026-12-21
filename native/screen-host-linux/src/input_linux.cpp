#include "screen_host/input_linux.h"

namespace shs {

std::unique_ptr<InputBackend> MakePortalNotifyBackend(GDBusConnection*, const std::string&, uint32_t, int, int,
                                                      std::unique_ptr<XkbKeymap>) {
  return nullptr;
}
void InputLink::Publish(std::shared_ptr<PortalSession> portal, int videoW, int videoH, int streamW, int streamH) {
  std::lock_guard<std::mutex> lock(mu_);
  s_.portal = std::move(portal);
  s_.videoW = videoW;
  s_.videoH = videoH;
  s_.streamW = streamW;
  s_.streamH = streamH;
  ++s_.generation;
}
InputLink::Snapshot InputLink::Get() {
  std::lock_guard<std::mutex> lock(mu_);
  return s_;
}
InputConnector PortalInputConnector(std::function<void(std::string)>) {
  return [](const InputLink::Snapshot&) { return InputParts{}; };
}
LinuxInput::LinuxInput(std::shared_ptr<InputLink> link, InputConnector connect, std::function<void(bool)> blocked)
    : link_(std::move(link)), connect_(std::move(connect)), blocked_(std::move(blocked)) {}
LinuxInput::~LinuxInput() = default;
void LinuxInput::Pointer(int, int, uint8_t) {}
void LinuxInput::Scroll(int, int, int, int) {}
void LinuxInput::Key(uint32_t, bool) {}
void LinuxInput::Text(const std::string&) {}
void LinuxInput::Clipboard(const std::string&) {}
void LinuxInput::ReleaseAll() {}
void LinuxInput::Drain() {}
std::string LinuxInput::backendName() { return {}; }

}  // namespace shs
