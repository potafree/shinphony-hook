// A private D-Bus daemon (dbus-daemon --session, killed afterwards) and
// fake logind / screen saver / portal services on it, for tests that must
// not touch the real buses.
#pragma once

#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

typedef struct _GDBusConnection GDBusConnection;
typedef struct _GVariant GVariant;

namespace shs_test {

class PrivateBus {
 public:
  PrivateBus();  // address() empty when dbus-daemon could not start
  ~PrivateBus();
  const std::string& address() const { return address_; }

 private:
  int pid_ = -1;
  std::string address_;
};

// Objects on a bus, served from their own thread. Methods answer with a
// GVariant tuple (or nullptr for no reply values); properties are read
// from props[path + " " + interface + " " + name].
class FakeService {
 public:
  using Method = std::function<GVariant*(const std::string& path, GVariant* params)>;
  FakeService(const std::string& address, const std::vector<std::string>& names);
  ~FakeService();
  bool ok() const { return ok_; }
  // xml: one <interface>; methods keyed "interface.Method". Objects are
  // added before Run(), which starts serving them.
  void Run();
  void Add(const std::string& path, const std::string& xml);
  void SetMethod(const std::string& key, Method m);
  void SetProperty(const std::string& path, const std::string& iface, const std::string& name, GVariant* value);
  void Emit(const std::string& path, const std::string& iface, const std::string& signal, GVariant* params);
  // Emits PropertiesChanged for one property (and updates it).
  void Change(const std::string& path, const std::string& iface, const std::string& name, GVariant* value);
  GDBusConnection* connection() const { return bus_; }

  struct Impl;

 private:
  bool ok_ = false;
  GDBusConnection* bus_ = nullptr;
  std::unique_ptr<Impl> impl_;
};

}  // namespace shs_test
