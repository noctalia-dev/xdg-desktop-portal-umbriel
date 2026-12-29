#include "dbus/dbus.h"

#include "config/config.h"
#include "dbus/clipboard.h"
#include "dbus/global_shortcuts.h"
#include "dbus/inhibit.h"
#include "dbus/input_capture.h"
#include "dbus/remote_desktop.h"
#include "dbus/screencast.h"
#include "dbus/screenshot.h"
#include "loop/loop.h"
#include "pipewire/pipewire.h"
#include "umbriel/ipc.h"
#include "wayland/data_control.h"
#include "wayland/wayland.h"

#include <csignal>
#include <cstdio>
#include <exception>
#include <poll.h>
#include <print>
#include <sdbus-c++/sdbus-c++.h>
#include <sys/epoll.h>
#include <utility>

namespace xdpu {

  namespace {

    constexpr char kBusName[] = "org.freedesktop.impl.portal.desktop.umbriel";
    constexpr char kDesktopPath[] = "/org/freedesktop/portal/desktop";

    uint32_t pollEventsToEpoll(short events) {
      uint32_t epollEvents = 0;
      if ((events & POLLIN) != 0) {
        epollEvents |= EPOLLIN;
      }
      if ((events & POLLOUT) != 0) {
        epollEvents |= EPOLLOUT;
      }
      if ((events & POLLPRI) != 0) {
        epollEvents |= EPOLLPRI;
      }
      if ((events & POLLERR) != 0) {
        epollEvents |= EPOLLERR;
      }
      if ((events & POLLHUP) != 0) {
        epollEvents |= EPOLLHUP;
      }
      return epollEvents;
    }

  } // namespace

  struct DbusPortal::Impl {
    Loop& loop;
    Config config;
    WaylandContext& wayland;
    PipeWireContext& pipewire;
    std::unique_ptr<sdbus::IConnection> connection;
    std::unique_ptr<sdbus::IObject> desktopObject;
    std::unique_ptr<ScreenshotPortal> screenshot;
    std::unique_ptr<ScreenCastPortal> screencast;
    std::unique_ptr<InhibitPortal> inhibit;
    std::unique_ptr<DataControl> dataControl;
    std::unique_ptr<ClipboardPortal> clipboard;
    std::unique_ptr<InputCapturePortal> inputCapture;
    std::unique_ptr<RemoteDesktopPortal> remoteDesktop;
    std::unique_ptr<GlobalShortcutsPortal> globalShortcuts;
    int busFd = -1;
    int busFdWatch = 0;
    int eventFd = -1;
    int eventFdWatch = 0;
    int timeoutTimer = 0;

    Impl(Loop& loop, Config config, WaylandContext& wayland, PipeWireContext& pipewire)
        : loop(loop), config(std::move(config)), wayland(wayland), pipewire(pipewire) {
      std::signal(SIGPIPE, SIG_IGN);
      connection = sdbus::createSessionBusConnection(sdbus::ServiceName{kBusName});
      desktopObject = sdbus::createObject(*connection, sdbus::ObjectPath{kDesktopPath});

      screenshot = std::make_unique<ScreenshotPortal>(loop, *connection, *desktopObject, this->config, wayland);
      screencast =
          std::make_unique<ScreenCastPortal>(loop, *connection, *desktopObject, this->config, wayland, pipewire);

      inhibit = std::make_unique<InhibitPortal>(loop, *connection, *desktopObject);
      dataControl = std::make_unique<DataControl>(wayland);
      clipboard = std::make_unique<ClipboardPortal>(loop, *connection, *desktopObject, *dataControl);
      inputCapture = std::make_unique<InputCapturePortal>(loop, *connection, *desktopObject, wayland, *clipboard);
      remoteDesktop = std::make_unique<RemoteDesktopPortal>(loop, *connection, *desktopObject, wayland, *clipboard);
      globalShortcuts = std::make_unique<GlobalShortcutsPortal>(loop, *connection, *desktopObject, wayland);

      refreshPollData();
      drain();
    }

    ~Impl() {
      if (timeoutTimer != 0) {
        loop.removeTimer(timeoutTimer);
        timeoutTimer = 0;
      }
      if (busFdWatch != 0) {
        loop.removeFd(busFdWatch);
        busFdWatch = 0;
      }
      if (eventFdWatch != 0) {
        loop.removeFd(eventFdWatch);
        eventFdWatch = 0;
      }
      globalShortcuts.reset();
      remoteDesktop.reset();
      inputCapture.reset();
      clipboard.reset();
      dataControl.reset();
      inhibit.reset();
      screencast.reset();
      screenshot.reset();
      desktopObject.reset();
      connection.reset();
    }

    void updateWatchedFd(int fd, uint32_t events, int& currentFd, int& watchId) {
      if (fd < 0 || events == 0) {
        if (watchId != 0) {
          loop.removeFd(watchId);
          watchId = 0;
        }
        currentFd = -1;
        return;
      }

      if (watchId != 0 && fd != currentFd) {
        loop.removeFd(watchId);
        watchId = 0;
        currentFd = -1;
      }

      auto callback = [this](uint32_t) { drain(); };
      if (watchId == 0) {
        watchId = loop.addFd(fd, events, std::move(callback));
        if (watchId == 0) {
          std::println(stderr, "dbus: failed to register bus fd {} with event loop", fd);
          return;
        }
        currentFd = fd;
      } else {
        loop.updateFd(watchId, events);
      }
    }

    void refreshPollData() {
      if (!connection) {
        return;
      }

      sdbus::IConnection::PollData pollData{};
      try {
        pollData = connection->getEventLoopPollData();
      } catch (const std::exception& error) {
        std::println(stderr, "dbus: getEventLoopPollData failed: {}", error.what());
        return;
      }

      updateWatchedFd(pollData.fd, pollEventsToEpoll(pollData.events), busFd, busFdWatch);
      updateWatchedFd(pollData.eventFd, EPOLLIN, eventFd, eventFdWatch);

      if (timeoutTimer != 0) {
        loop.removeTimer(timeoutTimer);
        timeoutTimer = 0;
      }
      const int timeoutMs = pollData.getPollTimeout();
      if (timeoutMs >= 0) {
        timeoutTimer = loop.addTimer(timeoutMs, [this] { drain(); });
      }
    }

    void drain() {
      if (!connection) {
        return;
      }
      try {
        while (connection->processPendingEvent()) {
        }
      } catch (const std::exception& error) {
        std::println(stderr, "dbus: processPendingEvent failed: {}", error.what());
      }
      refreshPollData();
    }
  };

  DbusPortal::DbusPortal(Loop& loop, const Config& config, WaylandContext& wayland, PipeWireContext& pipewire)
      : m_impl(std::make_unique<Impl>(loop, config, wayland, pipewire)) {}

  DbusPortal::~DbusPortal() = default;

  void DbusPortal::onConfigChanged(const Config& oldCfg, const Config& newCfg) {
    m_impl->config = newCfg;
    if (m_impl->screenshot) {
      m_impl->screenshot->onConfigChanged(oldCfg, newCfg);
    }
    if (m_impl->screencast) {
      m_impl->screencast->onConfigChanged(oldCfg, newCfg);
    }
  }

  void DbusPortal::onScreenCastCommand(const ScreenCastCommand& command) {
    if (m_impl->screencast) {
      m_impl->screencast->onScreenCastCommand(command);
    }
  }

  void DbusPortal::onFocusedWindowChanged(const std::optional<std::string>& identifier) {
    if (m_impl->screencast) {
      m_impl->screencast->onFocusedWindowChanged(identifier);
    }
  }

  void DbusPortal::onFocusedOutputChanged(const std::optional<std::string>& output) {
    m_impl->wayland.setFocusedOutput(output);
    if (m_impl->screencast) {
      m_impl->screencast->onFocusedOutputChanged(output);
    }
  }

  void DbusPortal::setScreenCastActiveHandler(std::function<void(bool)> handler) {
    if (m_impl->screencast) {
      m_impl->screencast->setActiveChangedHandler(std::move(handler));
    }
  }

} // namespace xdpu
