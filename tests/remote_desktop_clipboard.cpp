#include "dbus/clipboard.h"
#include "dbus/remote_desktop.h"
#include "dbus/request.h"
#include "loop/loop.h"
#include "wayland/data_control.h"
#include "wayland/wayland.h"

#include <array>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ext-data-control-v1-server-protocol.h>
#include <fcntl.h>
#include <libei.h>
#include <nlohmann/json.hpp>
#include <poll.h>
#include <print>
#include <sdbus-c++/sdbus-c++.h>
#include <stdexcept>
#include <string>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>
#include <virtual-keyboard-unstable-v1-server-protocol.h>
#include <wayland-server-protocol.h>
#include <wayland-server.h>
#include <wlr-virtual-pointer-unstable-v1-server-protocol.h>
#include <xkbcommon/xkbcommon.h>

namespace {
  using Json = nlohmann::json;
  using Dict = xdpu::PortalResults;

  constexpr auto kBackend = "org.freedesktop.impl.portal.desktop.umbriel";
  constexpr auto kFrontend = "org.freedesktop.portal.Desktop";
  constexpr auto kDesktop = "/org/freedesktop/portal/desktop";
  constexpr auto kRdIface = "org.freedesktop.impl.portal.RemoteDesktop";
  constexpr auto kClipIface = "org.freedesktop.impl.portal.Clipboard";
  constexpr auto kSessionIface = "org.freedesktop.impl.portal.Session";

  void require(bool condition, const char* message) {
    if (!condition) {
      throw std::runtime_error(message);
    }
  }

  void writeAll(int fd, const void* data, size_t size) {
    const auto* ptr = static_cast<const char*>(data);
    size_t offset = 0;
    while (offset < size) {
      const ssize_t n = ::write(fd, ptr + offset, size - offset);
      if (n < 0 && errno == EINTR) {
        continue;
      }
      require(n > 0, "writeAll failed");
      offset += static_cast<size_t>(n);
    }
  }

  std::string readAll(int fd) {
    std::string out;
    std::array<char, 256> buf{};
    while (true) {
      const ssize_t n = ::read(fd, buf.data(), buf.size());
      if (n < 0 && errno == EINTR) {
        continue;
      }
      if (n <= 0) {
        break;
      }
      out.append(buf.data(), static_cast<size_t>(n));
    }
    return out;
  }

  void writeJson(int fd, const Json& value) {
    const std::string line = value.dump() + "\n";
    writeAll(fd, line.data(), line.size());
  }

  std::string buildKeymapString() {
    auto* ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    require(ctx != nullptr, "xkb_context_new failed");
    xkb_rule_names names{.rules = "evdev", .model = "pc105", .layout = "us", .variant = "", .options = ""};
    auto* km = xkb_keymap_new_from_names(ctx, &names, XKB_KEYMAP_COMPILE_NO_FLAGS);
    require(km != nullptr, "xkb_keymap_new_from_names failed");
    char* str = xkb_keymap_get_as_string(km, XKB_KEYMAP_FORMAT_TEXT_V1);
    require(str != nullptr, "xkb_keymap_get_as_string failed");
    std::string result{str};
    std::free(str);
    xkb_keymap_unref(km);
    xkb_context_unref(ctx);
    return result;
  }

  struct MockServer {
    wl_display* display = wl_display_create();
    wl_global* seatGlobal = nullptr;
    wl_global* vpGlobal = nullptr;
    wl_global* vkGlobal = nullptr;
    wl_global* dcGlobal = nullptr;
    wl_resource* dcDevice = nullptr;
    wl_resource* currentSource = nullptr;
    int controlFd;
    std::string input;
    std::string keymap = buildKeymapString();
    int sourceSendPipeRead = -1;

    uint32_t vpMotionCount = 0;
    uint32_t vpButtonCount = 0;
    uint32_t vpFrameCount = 0;
    uint32_t vkKeyCount = 0;
    uint32_t vkModCount = 0;
    bool sourceSet = false;
    std::string receivedSelectionData;

    MockServer(int waylandFd, int controlFd) : controlFd(controlFd) {
      require(display != nullptr && wl_client_create(display, waylandFd) != nullptr, "mock server setup failed");
      seatGlobal = wl_global_create(display, &wl_seat_interface, 5, this, bindSeat);
      vpGlobal = wl_global_create(display, &zwlr_virtual_pointer_manager_v1_interface, 2, this, bindVpManager);
      vkGlobal = wl_global_create(display, &zwp_virtual_keyboard_manager_v1_interface, 1, this, bindVkManager);
      dcGlobal = wl_global_create(display, &ext_data_control_manager_v1_interface, 1, this, bindDcManager);
      require(
          seatGlobal != nullptr && vpGlobal != nullptr && vkGlobal != nullptr && dcGlobal != nullptr,
          "mock globals creation failed"
      );
      require(
          wl_event_loop_add_fd(wl_display_get_event_loop(display), controlFd, WL_EVENT_READABLE, onControl, this)
              != nullptr,
          "control fd registration failed"
      );
    }

    ~MockServer() {
      if (sourceSendPipeRead >= 0) {
        ::close(sourceSendPipeRead);
      }
      wl_display_destroy_clients(display);
      if (seatGlobal != nullptr) {
        wl_global_destroy(seatGlobal);
      }
      if (vpGlobal != nullptr) {
        wl_global_destroy(vpGlobal);
      }
      if (vkGlobal != nullptr) {
        wl_global_destroy(vkGlobal);
      }
      if (dcGlobal != nullptr) {
        wl_global_destroy(dcGlobal);
      }
      wl_display_destroy(display);
    }

    static void destroyResource(wl_client*, wl_resource* res) { wl_resource_destroy(res); }

    static void bindSeat(wl_client* client, void* data, uint32_t version, uint32_t id) {
      auto& s = *static_cast<MockServer*>(data);
      static const struct wl_seat_interface kSeat{
          .get_pointer = [](wl_client*, wl_resource*, uint32_t) {},
          .get_keyboard =
              [](wl_client* c, wl_resource* res, uint32_t kbId) {
                auto& srv = *static_cast<MockServer*>(wl_resource_get_user_data(res));
                static const struct wl_keyboard_interface kKb{.release = destroyResource};
                auto* kb = wl_resource_create(c, &wl_keyboard_interface, wl_resource_get_version(res), kbId);
                wl_resource_set_implementation(kb, &kKb, &srv, nullptr);
                const size_t sz = srv.keymap.size() + 1;
                const int fd = memfd_create("mock-keymap", MFD_CLOEXEC);
                if (fd >= 0) {
                  writeAll(fd, srv.keymap.c_str(), sz);
                  lseek(fd, 0, SEEK_SET);
                  wl_keyboard_send_keymap(kb, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd, static_cast<uint32_t>(sz));
                  ::close(fd);
                }
              },
          .get_touch = [](wl_client*, wl_resource*, uint32_t) {},
          .release = destroyResource,
      };
      auto* res = wl_resource_create(client, &wl_seat_interface, static_cast<int>(version), id);
      wl_resource_set_implementation(res, &kSeat, &s, nullptr);
      wl_seat_send_capabilities(res, WL_SEAT_CAPABILITY_KEYBOARD | WL_SEAT_CAPABILITY_POINTER);
    }

    static void bindVpManager(wl_client* client, void* data, uint32_t version, uint32_t id) {
      auto& s = *static_cast<MockServer*>(data);
      static const struct zwlr_virtual_pointer_v1_interface kVp{
          .motion = [](wl_client*, wl_resource* r, uint32_t, wl_fixed_t,
                       wl_fixed_t) { static_cast<MockServer*>(wl_resource_get_user_data(r))->vpMotionCount++; },
          .motion_absolute = [](wl_client*, wl_resource* r, uint32_t, uint32_t, uint32_t, uint32_t,
                                uint32_t) { static_cast<MockServer*>(wl_resource_get_user_data(r))->vpMotionCount++; },
          .button = [](wl_client*, wl_resource* r, uint32_t, uint32_t,
                       uint32_t) { static_cast<MockServer*>(wl_resource_get_user_data(r))->vpButtonCount++; },
          .axis = [](wl_client*, wl_resource*, uint32_t, uint32_t, wl_fixed_t) {},
          .frame = [](wl_client*,
                      wl_resource* r) { static_cast<MockServer*>(wl_resource_get_user_data(r))->vpFrameCount++; },
          .axis_source = [](wl_client*, wl_resource*, uint32_t) {},
          .axis_stop = [](wl_client*, wl_resource*, uint32_t, uint32_t) {},
          .axis_discrete = [](wl_client*, wl_resource*, uint32_t, uint32_t, wl_fixed_t, int32_t) {},
          .destroy = destroyResource,
      };
      static const struct zwlr_virtual_pointer_manager_v1_interface kMgr{
          .create_virtual_pointer =
              [](wl_client* c, wl_resource* r, wl_resource*, uint32_t pid) {
                auto* res = wl_resource_create(c, &zwlr_virtual_pointer_v1_interface, wl_resource_get_version(r), pid);
                wl_resource_set_implementation(res, &kVp, wl_resource_get_user_data(r), nullptr);
              },
          .destroy = destroyResource,
          .create_virtual_pointer_with_output =
              [](wl_client* c, wl_resource* r, wl_resource*, wl_resource*, uint32_t pid) {
                auto* res = wl_resource_create(c, &zwlr_virtual_pointer_v1_interface, wl_resource_get_version(r), pid);
                wl_resource_set_implementation(res, &kVp, wl_resource_get_user_data(r), nullptr);
              },
      };
      auto* res = wl_resource_create(client, &zwlr_virtual_pointer_manager_v1_interface, static_cast<int>(version), id);
      wl_resource_set_implementation(res, &kMgr, &s, nullptr);
    }

    static void bindVkManager(wl_client* client, void* data, uint32_t version, uint32_t id) {
      auto& s = *static_cast<MockServer*>(data);
      static const struct zwp_virtual_keyboard_v1_interface kVk{
          .keymap = [](wl_client*, wl_resource*, uint32_t, int32_t fd, uint32_t) { ::close(fd); },
          .key = [](wl_client*, wl_resource* r, uint32_t, uint32_t,
                    uint32_t) { static_cast<MockServer*>(wl_resource_get_user_data(r))->vkKeyCount++; },
          .modifiers = [](wl_client*, wl_resource* r, uint32_t, uint32_t, uint32_t,
                          uint32_t) { static_cast<MockServer*>(wl_resource_get_user_data(r))->vkModCount++; },
          .destroy = destroyResource,
      };
      static const struct zwp_virtual_keyboard_manager_v1_interface kMgr{
          .create_virtual_keyboard = [](wl_client* c, wl_resource* r, wl_resource*, uint32_t kid) {
            auto* res = wl_resource_create(c, &zwp_virtual_keyboard_v1_interface, wl_resource_get_version(r), kid);
            wl_resource_set_implementation(res, &kVk, wl_resource_get_user_data(r), nullptr);
          },
      };
      auto* res = wl_resource_create(client, &zwp_virtual_keyboard_manager_v1_interface, static_cast<int>(version), id);
      wl_resource_set_implementation(res, &kMgr, &s, nullptr);
    }

    static void bindDcManager(wl_client* client, void* data, uint32_t version, uint32_t id) {
      auto& s = *static_cast<MockServer*>(data);
      static const struct ext_data_control_source_v1_interface kSource{
          .offer = [](wl_client*, wl_resource*, const char*) {},
          .destroy =
              [](wl_client*, wl_resource* r) {
                auto& srv = *static_cast<MockServer*>(wl_resource_get_user_data(r));
                if (srv.currentSource == r) {
                  srv.currentSource = nullptr;
                }
                wl_resource_destroy(r);
              },
      };
      static const struct ext_data_control_device_v1_interface kDevice{
          .set_selection =
              [](wl_client*, wl_resource* r, wl_resource* source) {
                auto& srv = *static_cast<MockServer*>(wl_resource_get_user_data(r));
                srv.currentSource = source;
                srv.sourceSet = (source != nullptr);
              },
          .destroy =
              [](wl_client*, wl_resource* r) {
                auto& srv = *static_cast<MockServer*>(wl_resource_get_user_data(r));
                if (srv.dcDevice == r) {
                  srv.dcDevice = nullptr;
                }
                wl_resource_destroy(r);
              },
          .set_primary_selection = [](wl_client*, wl_resource*, wl_resource*) {},
      };
      static const struct ext_data_control_manager_v1_interface kMgr{
          .create_data_source =
              [](wl_client* c, wl_resource* r, uint32_t sid) {
                auto* res = wl_resource_create(c, &ext_data_control_source_v1_interface, 1, sid);
                wl_resource_set_implementation(res, &kSource, wl_resource_get_user_data(r), nullptr);
              },
          .get_data_device =
              [](wl_client* c, wl_resource* r, uint32_t did, wl_resource*) {
                auto& srv = *static_cast<MockServer*>(wl_resource_get_user_data(r));
                auto* res = wl_resource_create(c, &ext_data_control_device_v1_interface, 1, did);
                wl_resource_set_implementation(res, &kDevice, &srv, nullptr);
                srv.dcDevice = res;
              },
          .destroy = destroyResource,
      };
      auto* res = wl_resource_create(client, &ext_data_control_manager_v1_interface, static_cast<int>(version), id);
      wl_resource_set_implementation(res, &kMgr, &s, nullptr);
    }

    static int onControl(int fd, uint32_t, void* data) {
      auto& s = *static_cast<MockServer*>(data);
      std::array<char, 512> buf{};
      const ssize_t n = ::recv(fd, buf.data(), buf.size(), 0);
      if (n <= 0) {
        wl_display_terminate(s.display);
        return 0;
      }
      s.input.append(buf.data(), static_cast<size_t>(n));
      size_t nl = 0;
      while ((nl = s.input.find('\n')) != std::string::npos) {
        const auto msg = Json::parse(s.input.substr(0, nl));
        s.input.erase(0, nl + 1);
        s.handleCommand(msg);
      }
      return 0;
    }

    void handleCommand(const Json& msg) {
      const std::string cmd = msg.at("cmd");
      if (cmd == "state") {
        writeJson(
            controlFd,
            {
                {"vpMotion", vpMotionCount},
                {"vpButton", vpButtonCount},
                {"vpFrame", vpFrameCount},
                {"vkKey", vkKeyCount},
                {"vkMod", vkModCount},
                {"sourceSet", sourceSet},
            }
        );
      } else if (cmd == "trigger_send") {
        require(currentSource != nullptr, "no current source for trigger_send");
        std::array<int, 2> fds{-1, -1};
        require(pipe2(fds.data(), O_CLOEXEC) == 0, "pipe2 failed");
        sourceSendPipeRead = fds[0];
        ext_data_control_source_v1_send_send(currentSource, "text/plain", fds[1]);
        ::close(fds[1]);
        wl_display_flush_clients(display);
        writeJson(controlFd, {{"ok", true}});
      } else if (cmd == "read_sent") {
        require(sourceSendPipeRead >= 0, "no sent pipe");
        receivedSelectionData = readAll(sourceSendPipeRead);
        ::close(sourceSendPipeRead);
        sourceSendPipeRead = -1;
        writeJson(controlFd, {{"data", receivedSelectionData}});
      } else if (cmd == "publish_offer") {
        require(dcDevice != nullptr, "no data control device");
        static const struct ext_data_control_offer_v1_interface kOffer{
            .receive =
                [](wl_client*, wl_resource*, const char*, int32_t fd) {
                  const std::string_view payload = "world";
                  writeAll(fd, payload.data(), payload.size());
                  ::close(fd);
                },
            .destroy = destroyResource,
        };
        auto* offer = wl_resource_create(wl_resource_get_client(dcDevice), &ext_data_control_offer_v1_interface, 1, 0);
        wl_resource_set_implementation(offer, &kOffer, this, nullptr);
        ext_data_control_device_v1_send_data_offer(dcDevice, offer);
        ext_data_control_offer_v1_send_offer(offer, "text/plain");
        ext_data_control_device_v1_send_selection(dcDevice, offer);
        wl_display_flush_clients(display);
        writeJson(controlFd, {{"ok", true}});
      } else if (cmd == "quit") {
        writeJson(controlFd, {{"ok", true}});
        wl_display_terminate(display);
      }
    }
  };

  struct Transport {
    int controlFd = -1;
    pid_t pid = -1;
    std::unique_ptr<xdpu::Loop> loop;
    std::unique_ptr<xdpu::WaylandContext> wayland;

    Transport() {
      std::array<int, 2> wlSocks{-1, -1};
      std::array<int, 2> ctlSocks{-1, -1};
      require(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, wlSocks.data()) == 0, "wl socketpair failed");
      require(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ctlSocks.data()) == 0, "ctl socketpair failed");
      pid = fork();
      require(pid >= 0, "fork failed");
      if (pid == 0) {
        ::close(wlSocks[0]);
        ::close(ctlSocks[0]);
        try {
          MockServer server(wlSocks[1], ctlSocks[1]);
          wl_display_run(server.display);
        } catch (const std::exception& e) {
          std::println(stderr, "mock server error: {}", e.what());
          _exit(1);
        }
        _exit(0);
      }
      ::close(wlSocks[1]);
      ::close(ctlSocks[1]);
      controlFd = ctlSocks[0];
      setenv("WAYLAND_SOCKET", std::to_string(wlSocks[0]).c_str(), 1);
      loop = std::make_unique<xdpu::Loop>();
      wayland = std::make_unique<xdpu::WaylandContext>(*loop);
      require(wayland->connected(), "wayland client failed to connect");
    }

    ~Transport() {
      if (controlFd >= 0) {
        try {
          (void)command({{"cmd", "quit"}});
        } catch (...) {
        }
      }
      wayland.reset();
      loop.reset();
      if (controlFd >= 0) {
        ::close(controlFd);
      }
      if (pid > 0) {
        int status = 0;
        waitpid(pid, &status, 0);
      }
    }

    Json command(const Json& msg) {
      writeJson(controlFd, msg);
      std::string line;
      char c = 0;
      while (true) {
        const ssize_t n = ::recv(controlFd, &c, 1, 0);
        if (n < 0 && errno == EINTR) {
          continue;
        }
        require(n == 1, "control recv failed");
        if (c == '\n') {
          break;
        }
        line.push_back(c);
      }
      return Json::parse(line);
    }
  };

  void pump(sdbus::IConnection& a, sdbus::IConnection& b, xdpu::WaylandContext& wl, int ms = 30) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < end) {
      while (a.processPendingEvent()) {
      }
      while (b.processPendingEvent()) {
      }
      wl.roundtrip();
      usleep(1000);
    }
  }
} // namespace

int main() {
  Transport transport;
  auto frontend = sdbus::createSessionBusConnection(sdbus::ServiceName{kFrontend});
  auto backend = sdbus::createSessionBusConnection(sdbus::ServiceName{kBackend});
  auto desktop = sdbus::createObject(*backend, sdbus::ObjectPath{kDesktop});
  xdpu::DataControl dataControl(*transport.wayland);
  xdpu::ClipboardPortal clipboard(*transport.loop, *backend, *desktop, dataControl);
  xdpu::RemoteDesktopPortal rd(*transport.loop, *backend, *desktop, *transport.wayland, clipboard);

  auto proxy = sdbus::createProxy(*frontend, sdbus::ServiceName{kBackend}, sdbus::ObjectPath{kDesktop});

  // Track Clipboard signals.
  bool gotTransfer = false;
  uint32_t transferSerial = 0;
  std::string transferMime;
  bool gotOwnerChanged = false;
  std::vector<std::string> ownerMimes;

  proxy->uponSignal("SelectionTransfer")
      .onInterface(kClipIface)
      .call([&](const sdbus::ObjectPath&, const std::string& mime, uint32_t serial) {
        gotTransfer = true;
        transferMime = mime;
        transferSerial = serial;
      });
  proxy->uponSignal("SelectionOwnerChanged")
      .onInterface(kClipIface)
      .call([&](const sdbus::ObjectPath&, const Dict& opts) {
        gotOwnerChanged = true;
        if (const auto it = opts.find("mime_types"); it != opts.end()) {
          ownerMimes = it->second.get<std::vector<std::string>>();
        }
      });

  auto getProp = [&](const char* iface, const char* prop) {
    sdbus::Variant value;
    bool done = false;
    auto m = proxy->createMethodCall(sdbus::InterfaceName{"org.freedesktop.DBus.Properties"}, sdbus::MethodName{"Get"});
    m << std::string{iface} << std::string{prop};
    proxy->callMethodAsync(m, [&](sdbus::MethodReply reply, std::optional<sdbus::Error> err) {
      require(!err.has_value(), err ? err->getMessage().c_str() : "getProp failed");
      reply >> value;
      done = true;
    });
    while (!done) {
      backend->processPendingEvent();
      frontend->processPendingEvent();
      usleep(500);
    }
    return value;
  };

  // 1. Check versions & device types.
  require(getProp(kRdIface, "version").get<uint32_t>() == 2, "RemoteDesktop version != 2");
  require(getProp(kRdIface, "AvailableDeviceTypes").get<uint32_t>() == 3, "AvailableDeviceTypes != 3");
  require(getProp(kClipIface, "version").get<uint32_t>() == 1, "Clipboard version != 1");

  // 2. CreateSession -> SelectDevices -> RequestClipboard -> Start.
  const sdbus::ObjectPath sessionPath{"/org/freedesktop/portal/desktop/session/1_1/rdtest"};
  const sdbus::ObjectPath req1{"/org/freedesktop/portal/desktop/request/1_1/r1"};
  const sdbus::ObjectPath req2{"/org/freedesktop/portal/desktop/request/1_1/r2"};
  const sdbus::ObjectPath req3{"/org/freedesktop/portal/desktop/request/1_1/r3"};

  auto callAsync = [&](const char* iface, const char* method, auto&& setup) {
    uint32_t status = 99;
    Dict results;
    bool done = false;
    auto m = proxy->createMethodCall(sdbus::InterfaceName{iface}, sdbus::MethodName{method});
    setup(m);
    proxy->callMethodAsync(m, [&](sdbus::MethodReply reply, std::optional<sdbus::Error> err) {
      require(!err.has_value(), err ? err->getMessage().c_str() : "error");
      reply >> status >> results;
      done = true;
    });
    while (!done) {
      backend->processPendingEvent();
      frontend->processPendingEvent();
      usleep(500);
    }
    return std::pair{status, results};
  };

  // 1b. Non-frontend caller must be rejected.
  {
    auto other = sdbus::createSessionBusConnection();
    auto otherProxy = sdbus::createProxy(*other, sdbus::ServiceName{kBackend}, sdbus::ObjectPath{kDesktop});
    auto m = otherProxy->createMethodCall(sdbus::InterfaceName{kRdIface}, sdbus::MethodName{"CreateSession"});
    m << req1 << sessionPath << std::string{"evil.app"} << Dict{};
    bool gotError = false;
    otherProxy->callMethodAsync(m, [&](const sdbus::MethodReply&, const std::optional<sdbus::Error>& err) {
      gotError = err.has_value() && err->getName() == "org.freedesktop.portal.Error.NotAllowed";
    });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!gotError && std::chrono::steady_clock::now() < deadline) {
      backend->processPendingEvent();
      other->processPendingEvent();
      usleep(500);
    }
    require(gotError, "non-frontend CreateSession was not rejected");
  }

  auto [s1, r1] = callAsync(kRdIface, "CreateSession", [&](sdbus::MethodCall& m) {
    m << req1 << sessionPath << std::string{"test.app"} << Dict{};
  });
  require(s1 == 0, "CreateSession failed");

  auto [s2, r2] = callAsync(kRdIface, "SelectDevices", [&](sdbus::MethodCall& m) {
    Dict opts;
    opts.emplace("types", sdbus::Variant{uint32_t{3}});
    opts.emplace("persist_mode", sdbus::Variant{uint32_t{2}});
    m << req2 << sessionPath << std::string{"test.app"} << opts;
  });
  require(s2 == 0, "SelectDevices failed");

  {
    auto m = proxy->createMethodCall(sdbus::InterfaceName{kClipIface}, sdbus::MethodName{"RequestClipboard"});
    m << sessionPath << Dict{};
    bool done = false;
    proxy->callMethodAsync(m, [&](const sdbus::MethodReply&, const std::optional<sdbus::Error>& err) {
      require(!err.has_value(), err ? err->getMessage().c_str() : "RequestClipboard failed");
      done = true;
    });
    while (!done) {
      backend->processPendingEvent();
      frontend->processPendingEvent();
      usleep(500);
    }
  }

  auto [s3, r3] = callAsync(kRdIface, "Start", [&](sdbus::MethodCall& m) {
    m << req3 << sessionPath << std::string{"test.app"} << std::string{} << Dict{};
  });
  require(s3 == 0, "Start failed");
  require(r3.at("devices").get<uint32_t>() == 3, "granted devices != 3");
  require(r3.at("clipboard_enabled").get<bool>(), "clipboard_enabled != true");
  require(!r3.contains("restore_data"), "restore_data must not be returned without consent");

  // 3. ConnectToEIS and send pointer + keyboard events via libei.
  sdbus::UnixFd eisFd;
  {
    auto m = proxy->createMethodCall(sdbus::InterfaceName{kRdIface}, sdbus::MethodName{"ConnectToEIS"});
    m << sessionPath << std::string{"test.app"} << Dict{};
    bool done = false;
    proxy->callMethodAsync(m, [&](sdbus::MethodReply reply, std::optional<sdbus::Error> err) {
      require(!err.has_value(), err ? err->getMessage().c_str() : "ConnectToEIS failed");
      reply >> eisFd;
      done = true;
    });
    while (!done) {
      backend->processPendingEvent();
      frontend->processPendingEvent();
      usleep(500);
    }
  }
  require(eisFd.get() >= 0, "ConnectToEIS returned invalid fd");

  auto* ei = ei_new_sender(nullptr);
  require(ei != nullptr, "ei_new_sender failed");
  ei_configure_name(ei, "rd-test-client");
  require(ei_setup_backend_fd(ei, dup(eisFd.get())) == 0, "ei_setup_backend_fd failed");

  struct ei_device* eiPtr = nullptr;
  struct ei_device* eiKb = nullptr;
  bool connected = false;

  // Drive the test state machine via Loop timer so Loop owns the EIS fd watch.
  int stage = 0;
  int timerId = 0;
  auto nextTimer = std::function<void()>{};
  auto runStep = [&] {
    while (backend->processPendingEvent()) {
    }
    while (frontend->processPendingEvent()) {
    }
    transport.wayland->roundtrip();
    ei_dispatch(ei);
    while (auto* ev = ei_get_event(ei)) {
      switch (ei_event_get_type(ev)) {
      case EI_EVENT_CONNECT:
        connected = true;
        break;
      case EI_EVENT_SEAT_ADDED: {
        auto* seat = ei_event_get_seat(ev);
        ei_seat_bind_capabilities(
            seat, EI_DEVICE_CAP_POINTER, EI_DEVICE_CAP_POINTER_ABSOLUTE, EI_DEVICE_CAP_BUTTON, EI_DEVICE_CAP_SCROLL,
            EI_DEVICE_CAP_KEYBOARD, nullptr
        );
        break;
      }
      case EI_EVENT_DEVICE_ADDED: {
        auto* dev = ei_event_get_device(ev);
        if (ei_device_has_capability(dev, EI_DEVICE_CAP_POINTER) && eiPtr == nullptr) {
          eiPtr = ei_device_ref(dev);
        }
        if (ei_device_has_capability(dev, EI_DEVICE_CAP_KEYBOARD) && eiKb == nullptr) {
          eiKb = ei_device_ref(dev);
        }
        break;
      }
      default:
        break;
      }
      ei_event_unref(ev);
    }

    if (stage == 0 && connected && eiPtr != nullptr && eiKb != nullptr) {
      ei_device_start_emulating(eiPtr, 1);
      ei_device_pointer_motion(eiPtr, 10.0, 20.0);
      ei_device_button_button(eiPtr, 272, true);
      ei_device_button_button(eiPtr, 272, false);
      ei_device_frame(eiPtr, ei_now(ei));
      ei_device_stop_emulating(eiPtr);

      ei_device_start_emulating(eiKb, 2);
      ei_device_keyboard_key(eiKb, 30, true);
      ei_device_keyboard_key(eiKb, 30, false);
      ei_device_frame(eiKb, ei_now(ei));
      ei_device_stop_emulating(eiKb);
      stage = 1;
    } else if (stage == 1) {
      const auto st = transport.command({{"cmd", "state"}});
      if (st.at("vpMotion").get<uint32_t>() >= 1
          && st.at("vpButton").get<uint32_t>() >= 2
          && st.at("vkKey").get<uint32_t>() >= 2) {
        stage = 2;
        transport.loop->quit();
        return;
      }
    }
    timerId = transport.loop->addTimer(10, nextTimer);
  };
  nextTimer = runStep;
  timerId = transport.loop->addTimer(10, nextTimer);
  // Safety timeout.
  const int killTimer = transport.loop->addTimer(5000, [&] { transport.loop->quit(); });
  transport.loop->run();
  transport.loop->removeTimer(killTimer);
  (void)timerId;

  if (eiPtr != nullptr) {
    ei_device_unref(eiPtr);
  }
  if (eiKb != nullptr) {
    ei_device_unref(eiKb);
  }
  ei_unref(ei);
  require(stage == 2, "EIS pointer/keyboard events did not reach mock Wayland server");

  // 4. Test direct Notify* D-Bus methods.
  const auto before = transport.command({{"cmd", "state"}});
  {
    auto callVoid = [&](const char* iface, const char* method, auto&& setup) {
      auto m = proxy->createMethodCall(sdbus::InterfaceName{iface}, sdbus::MethodName{method});
      setup(m);
      bool done = false;
      proxy->callMethodAsync(m, [&](const sdbus::MethodReply&, const std::optional<sdbus::Error>& err) {
        require(!err.has_value(), err ? err->getMessage().c_str() : "void call failed");
        done = true;
      });
      while (!done) {
        backend->processPendingEvent();
        frontend->processPendingEvent();
        usleep(500);
      }
    };
    callVoid(kRdIface, "NotifyPointerMotion", [&](sdbus::MethodCall& m) { m << sessionPath << Dict{} << 5.0 << -3.0; });
    callVoid(kRdIface, "NotifyPointerButton", [&](sdbus::MethodCall& m) {
      m << sessionPath << Dict{} << int32_t{272} << uint32_t{1};
    });
    callVoid(kRdIface, "NotifyKeyboardKeycode", [&](sdbus::MethodCall& m) {
      m << sessionPath << Dict{} << int32_t{31} << uint32_t{1};
    });
  }
  pump(*backend, *frontend, *transport.wayland);
  const auto after = transport.command({{"cmd", "state"}});
  require(after.at("vpMotion").get<uint32_t>() > before.at("vpMotion").get<uint32_t>(), "NotifyPointerMotion failed");
  require(after.at("vpButton").get<uint32_t>() > before.at("vpButton").get<uint32_t>(), "NotifyPointerButton failed");
  require(after.at("vkKey").get<uint32_t>() > before.at("vkKey").get<uint32_t>(), "NotifyKeyboardKeycode failed");

  // 4b. Negative keycode must be rejected.
  {
    auto m = proxy->createMethodCall(sdbus::InterfaceName{kRdIface}, sdbus::MethodName{"NotifyKeyboardKeycode"});
    m << sessionPath << Dict{} << int32_t{-1} << uint32_t{1};
    bool done = false;
    bool gotError = false;
    proxy->callMethodAsync(m, [&](const sdbus::MethodReply&, const std::optional<sdbus::Error>& err) {
      gotError = err.has_value();
      done = true;
    });
    while (!done) {
      backend->processPendingEvent();
      frontend->processPendingEvent();
      usleep(500);
    }
    require(gotError, "negative keycode was not rejected");
  }

  // 5. Test Clipboard SetSelection -> SelectionTransfer -> SelectionWrite -> SelectionWriteDone.
  {
    auto m = proxy->createMethodCall(sdbus::InterfaceName{kClipIface}, sdbus::MethodName{"SetSelection"});
    Dict opts;
    opts.emplace("mime_types", sdbus::Variant{std::vector<std::string>{"text/plain"}});
    m << sessionPath << opts;
    bool done = false;
    proxy->callMethodAsync(m, [&](const sdbus::MethodReply&, const std::optional<sdbus::Error>& err) {
      require(!err.has_value(), err ? err->getMessage().c_str() : "SetSelection failed");
      done = true;
    });
    while (!done) {
      backend->processPendingEvent();
      frontend->processPendingEvent();
      usleep(500);
    }
  }
  pump(*backend, *frontend, *transport.wayland);
  require(transport.command({{"cmd", "state"}}).at("sourceSet").get<bool>(), "SetSelection did not set source");
  (void)transport.command({{"cmd", "trigger_send"}});
  pump(*backend, *frontend, *transport.wayland);
  require(gotTransfer && transferMime == "text/plain", "SelectionTransfer signal not received");

  {
    sdbus::UnixFd writeFd;
    auto m = proxy->createMethodCall(sdbus::InterfaceName{kClipIface}, sdbus::MethodName{"SelectionWrite"});
    m << sessionPath << transferSerial;
    bool done = false;
    proxy->callMethodAsync(m, [&](sdbus::MethodReply reply, std::optional<sdbus::Error> err) {
      require(!err.has_value(), err ? err->getMessage().c_str() : "SelectionWrite failed");
      reply >> writeFd;
      done = true;
    });
    while (!done) {
      backend->processPendingEvent();
      frontend->processPendingEvent();
      usleep(500);
    }
    writeAll(writeFd.get(), "hello", 5);
  }
  // Double SelectionWrite on the same serial must fail.
  {
    auto m = proxy->createMethodCall(sdbus::InterfaceName{kClipIface}, sdbus::MethodName{"SelectionWrite"});
    m << sessionPath << transferSerial;
    bool done = false;
    bool gotError = false;
    proxy->callMethodAsync(m, [&](const sdbus::MethodReply&, const std::optional<sdbus::Error>& err) {
      gotError = err.has_value();
      done = true;
    });
    while (!done) {
      backend->processPendingEvent();
      frontend->processPendingEvent();
      usleep(500);
    }
    require(gotError, "duplicate SelectionWrite was not rejected");
  }
  {
    auto m = proxy->createMethodCall(sdbus::InterfaceName{kClipIface}, sdbus::MethodName{"SelectionWriteDone"});
    m << sessionPath << transferSerial << true;
    bool done = false;
    proxy->callMethodAsync(m, [&](const sdbus::MethodReply&, const std::optional<sdbus::Error>& err) {
      require(!err.has_value(), err ? err->getMessage().c_str() : "SelectionWriteDone failed");
      done = true;
    });
    while (!done) {
      backend->processPendingEvent();
      frontend->processPendingEvent();
      usleep(500);
    }
  }
  const auto sent = transport.command({{"cmd", "read_sent"}});
  require(sent.at("data").get<std::string>() == "hello", "Clipboard write payload mismatch");

  // 6. Test incoming Clipboard offer -> SelectionOwnerChanged -> SelectionRead.
  (void)transport.command({{"cmd", "publish_offer"}});
  pump(*backend, *frontend, *transport.wayland);
  require(gotOwnerChanged && !ownerMimes.empty() && ownerMimes[0] == "text/plain", "SelectionOwnerChanged missing");

  sdbus::UnixFd readFd;
  {
    auto m = proxy->createMethodCall(sdbus::InterfaceName{kClipIface}, sdbus::MethodName{"SelectionRead"});
    m << sessionPath << std::string{"text/plain"};
    bool done = false;
    proxy->callMethodAsync(m, [&](sdbus::MethodReply reply, std::optional<sdbus::Error> err) {
      require(!err.has_value(), err ? err->getMessage().c_str() : "SelectionRead failed");
      reply >> readFd;
      done = true;
    });
    while (!done) {
      backend->processPendingEvent();
      frontend->processPendingEvent();
      usleep(500);
    }
  }
  transport.wayland->roundtrip();
  require(readAll(readFd.get()) == "world", "Clipboard read payload mismatch");

  // 7. Close session cleanly and verify held button 272 and key 31 are released.
  const auto beforeClose = transport.command({{"cmd", "state"}});
  {
    auto sessionProxy = sdbus::createProxy(*frontend, sdbus::ServiceName{kBackend}, sessionPath);
    auto m = sessionProxy->createMethodCall(sdbus::InterfaceName{kSessionIface}, sdbus::MethodName{"Close"});
    bool done = false;
    sessionProxy->callMethodAsync(m, [&](const sdbus::MethodReply&, const std::optional<sdbus::Error>& err) {
      require(!err.has_value(), err ? err->getMessage().c_str() : "Session.Close failed");
      done = true;
    });
    while (!done) {
      backend->processPendingEvent();
      frontend->processPendingEvent();
      usleep(500);
    }
  }
  pump(*backend, *frontend, *transport.wayland);
  const auto afterClose = transport.command({{"cmd", "state"}});
  require(
      afterClose.at("vpButton").get<uint32_t>() > beforeClose.at("vpButton").get<uint32_t>(),
      "Session.Close did not release held pointer button"
  );
  require(
      afterClose.at("vkKey").get<uint32_t>() > beforeClose.at("vkKey").get<uint32_t>(),
      "Session.Close did not release held key"
  );
  return 0;
}
