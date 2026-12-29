#include "dbus/remote_desktop.h"

#include "dbus/clipboard.h"
#include "dbus/frontend.h"
#include "dbus/request.h"
#include "loop/loop.h"
#include "wayland/wayland.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <functional>
#include <libeis.h>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <sdbus-c++/sdbus-c++.h>
#include <set>
#include <string>
#include <string_view>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <tuple>
#include <unistd.h>
#include <utility>
#include <vector>
#include <virtual-keyboard-unstable-v1-client-protocol.h>
#include <wayland-client.h>
#include <wlr-virtual-pointer-unstable-v1-client-protocol.h>
#include <xkbcommon/xkbcommon.h>

namespace xdpu {

  namespace {
    constexpr char kInterface[] = "org.freedesktop.impl.portal.RemoteDesktop";
    constexpr char kSessionInterface[] = "org.freedesktop.impl.portal.Session";
    constexpr std::string_view kSessionPrefix = "/org/freedesktop/portal/desktop/session/";
    constexpr size_t kSessionLimit = 64;
    constexpr double kMaxWlFixed = 8388607.0;

    constexpr uint32_t kDeviceKeyboard = 1U;
    constexpr uint32_t kDevicePointer = 2U;

    wl_fixed_t toWlFixed(double value) { return wl_fixed_from_double(std::clamp(value, -kMaxWlFixed, kMaxWlFixed)); }

    template <typename T> std::optional<T> option(const PortalResults& options, const char* key) {
      const auto found = options.find(key);
      if (found == options.end() || !found->second.containsValueOfType<T>()) {
        return std::nullopt;
      }
      return found->second.get<T>();
    }

    sdbus::Error failure(const char* message) {
      return sdbus::Error{sdbus::Error::Name{"org.freedesktop.portal.Error.Failed"}, message};
    }

    uint32_t nowMs() {
      const auto ms =
          std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
              .count();
      return static_cast<uint32_t>(ms);
    }

    int createKeymapMemfd(const std::string& keymap) {
      if (keymap.empty()) {
        return -1;
      }
      const int fd = memfd_create("umbriel-rd-keymap", MFD_CLOEXEC);
      if (fd < 0) {
        return -1;
      }
      size_t written = 0;
      while (written < keymap.size()) {
        const ssize_t n = ::write(fd, keymap.data() + written, keymap.size() - written);
        if (n < 0) {
          if (errno == EINTR) {
            continue;
          }
          ::close(fd);
          return -1;
        }
        written += static_cast<size_t>(n);
      }
      if (lseek(fd, 0, SEEK_SET) < 0) {
        ::close(fd);
        return -1;
      }
      return fd;
    }

    struct DesktopBounds {
      int32_t minX = 0;
      int32_t minY = 0;
      uint32_t width = 1;
      uint32_t height = 1;
    };

    DesktopBounds computeBounds(const std::vector<OutputInfo>& outputs) {
      if (outputs.empty()) {
        return {};
      }
      int32_t minX = std::numeric_limits<int32_t>::max();
      int32_t minY = std::numeric_limits<int32_t>::max();
      int32_t maxX = std::numeric_limits<int32_t>::min();
      int32_t maxY = std::numeric_limits<int32_t>::min();
      for (const auto& out : outputs) {
        const int32_t w = out.logicalWidth > 0 ? out.logicalWidth : out.width;
        const int32_t h = out.logicalHeight > 0 ? out.logicalHeight : out.height;
        const int32_t x = out.logicalWidth > 0 ? out.logicalX : out.x;
        const int32_t y = out.logicalHeight > 0 ? out.logicalY : out.y;
        if (w <= 0 || h <= 0) {
          continue;
        }
        minX = std::min(minX, x);
        minY = std::min(minY, y);
        maxX = std::max(maxX, x + w);
        maxY = std::max(maxY, y + h);
      }
      if (minX >= maxX || minY >= maxY) {
        return {};
      }
      return DesktopBounds{
          .minX = minX,
          .minY = minY,
          .width = static_cast<uint32_t>(maxX - minX),
          .height = static_cast<uint32_t>(maxY - minY),
      };
    }

    struct KeysymMatch {
      uint32_t evdevKeycode = 0;
      xkb_level_index_t level = 0;
      bool found = false;
    };

    KeysymMatch findKeycodeForKeysym(xkb_keymap* keymap, xkb_keysym_t target) {
      if (keymap == nullptr) {
        return {};
      }
      const xkb_keycode_t minCode = xkb_keymap_min_keycode(keymap);
      const xkb_keycode_t maxCode = xkb_keymap_max_keycode(keymap);
      for (xkb_level_index_t level = 0; level < 4; ++level) {
        for (xkb_keycode_t code = minCode; code <= maxCode; ++code) {
          if (code < 8) {
            continue;
          }
          const xkb_keysym_t* syms = nullptr;
          const int count = xkb_keymap_key_get_syms_by_level(keymap, code, 0, level, &syms);
          for (int i = 0; i < count; ++i) {
            if (syms[i] == target) {
              return KeysymMatch{.evdevKeycode = code - 8, .level = level, .found = true};
            }
          }
        }
      }
      return {};
    }
  } // namespace

  struct RemoteDesktopPortal::Impl {
    struct Session : std::enable_shared_from_this<Session> {
      Impl& portal;
      std::string path;
      std::string appId;
      std::string sender;
      std::unique_ptr<sdbus::IObject> object;

      uint32_t requestedTypes = kDeviceKeyboard | kDevicePointer;
      uint32_t grantedDevices = 0;
      bool devicesSelected = false;
      bool started = false;
      bool closed = false;

      zwlr_virtual_pointer_v1* virtualPointer = nullptr;
      zwp_virtual_keyboard_v1* virtualKeyboard = nullptr;
      xkb_state* xkbState = nullptr;
      bool pointerFrameDirty = false;
      std::set<uint32_t> pressedButtons;
      std::set<uint32_t> pressedKeys;

      struct eis* eisCtx = nullptr;
      struct eis_client* eisClient = nullptr;
      struct eis_seat* eisSeat = nullptr;
      struct eis_device* eisPointer = nullptr;
      struct eis_device* eisKeyboard = nullptr;
      int eisWatchId = 0;

      Session(Impl& portal, std::string path, std::string appId, std::string sender)
          : portal(portal), path(std::move(path)), appId(std::move(appId)), sender(std::move(sender)) {}

      ~Session() { teardown(); }

      void initialize() {
        object = sdbus::createObject(portal.connection, sdbus::ObjectPath{path});
        object
            ->addVTable(
                sdbus::registerMethod("Close").implementedAs([this] {
                  portal.requireFrontend();
                  if (portal.caller() != sender) {
                    throw failure("Remote desktop session belongs to another caller");
                  }
                  close(false);
                }),
                sdbus::registerSignal("Closed").withParameters(),
                sdbus::registerProperty("version").withGetter([] { return uint32_t{1}; })
            )
            .forInterface(kSessionInterface);
      }

      bool releaseHeldButtons(uint32_t time) {
        if (virtualPointer == nullptr || pressedButtons.empty()) {
          return false;
        }
        for (const uint32_t button : pressedButtons) {
          zwlr_virtual_pointer_v1_button(virtualPointer, time, button, WL_POINTER_BUTTON_STATE_RELEASED);
        }
        pressedButtons.clear();
        zwlr_virtual_pointer_v1_frame(virtualPointer);
        pointerFrameDirty = false;
        return true;
      }

      bool releaseHeldKeys(uint32_t time) {
        if (virtualKeyboard == nullptr || pressedKeys.empty()) {
          return false;
        }
        const auto keys = pressedKeys;
        pressedKeys.clear();
        for (const uint32_t keycode : keys) {
          zwp_virtual_keyboard_v1_key(virtualKeyboard, time, keycode, WL_KEYBOARD_KEY_STATE_RELEASED);
          if (xkbState != nullptr) {
            xkb_state_update_key(xkbState, keycode + 8, XKB_KEY_UP);
          }
        }
        syncModifiers();
        return true;
      }

      void releaseHeldInputs() {
        const uint32_t time = nowMs();
        const bool flushedButtons = releaseHeldButtons(time);
        const bool flushedKeys = releaseHeldKeys(time);
        if (flushedButtons || flushedKeys) {
          portal.wayland.flush();
        }
      }

      void teardownEis() {
        if (eisWatchId != 0) {
          portal.loop.removeFd(eisWatchId);
          eisWatchId = 0;
        }
        if (eisPointer != nullptr) {
          eis_device_remove(eisPointer);
          eis_device_unref(eisPointer);
          eisPointer = nullptr;
        }
        if (eisKeyboard != nullptr) {
          eis_device_remove(eisKeyboard);
          eis_device_unref(eisKeyboard);
          eisKeyboard = nullptr;
        }
        if (eisSeat != nullptr) {
          eis_seat_remove(eisSeat);
          eis_seat_unref(eisSeat);
          eisSeat = nullptr;
        }
        if (eisClient != nullptr) {
          eis_client_disconnect(eisClient);
          eis_client_unref(eisClient);
          eisClient = nullptr;
        }
        if (eisCtx != nullptr) {
          eis_unref(eisCtx);
          eisCtx = nullptr;
        }
      }

      void teardown() {
        releaseHeldInputs();
        teardownEis();
        if (virtualPointer != nullptr) {
          zwlr_virtual_pointer_v1_destroy(virtualPointer);
          virtualPointer = nullptr;
        }
        if (virtualKeyboard != nullptr) {
          zwp_virtual_keyboard_v1_destroy(virtualKeyboard);
          virtualKeyboard = nullptr;
        }
        if (xkbState != nullptr) {
          xkb_state_unref(xkbState);
          xkbState = nullptr;
        }
      }

      void close(bool backend) {
        if (std::exchange(closed, true)) {
          return;
        }
        portal.clipboard.remove(path);
        teardown();
        portal.wayland.flush();
        if (backend && object) {
          try {
            object->emitSignal("Closed").onInterface(kSessionInterface).withArguments();
          } catch (const sdbus::Error&) {
          }
        }
        const std::string sessionPath = path;
        portal.defer([owner = &portal, sessionPath] { owner->sessions.erase(sessionPath); });
      }

      void ensureDevices() {
        if ((grantedDevices & kDevicePointer) != 0 && virtualPointer == nullptr && portal.pointerManager != nullptr) {
          virtualPointer = zwlr_virtual_pointer_manager_v1_create_virtual_pointer(portal.pointerManager, portal.seat);
        }
        if ((grantedDevices & kDeviceKeyboard) != 0
            && virtualKeyboard == nullptr
            && portal.keyboardManager != nullptr
            && portal.seat != nullptr) {
          virtualKeyboard =
              zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(portal.keyboardManager, portal.seat);
          if (virtualKeyboard != nullptr) {
            sendKeyboardKeymap();
          }
          if (xkbState == nullptr && portal.xkbKeymap != nullptr) {
            xkbState = xkb_state_new(portal.xkbKeymap);
          }
        }
        portal.wayland.flush();
      }

      void sendKeyboardKeymap() {
        if (virtualKeyboard == nullptr || portal.keymapData.empty()) {
          return;
        }
        const int fd = createKeymapMemfd(portal.keymapData);
        if (fd < 0) {
          return;
        }
        zwp_virtual_keyboard_v1_keymap(
            virtualKeyboard, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd, static_cast<uint32_t>(portal.keymapData.size())
        );
        ::close(fd);
      }

      void syncModifiers() {
        if (virtualKeyboard == nullptr || xkbState == nullptr) {
          return;
        }
        const xkb_mod_mask_t depressed = xkb_state_serialize_mods(xkbState, XKB_STATE_MODS_DEPRESSED);
        const xkb_mod_mask_t latched = xkb_state_serialize_mods(xkbState, XKB_STATE_MODS_LATCHED);
        const xkb_mod_mask_t locked = xkb_state_serialize_mods(xkbState, XKB_STATE_MODS_LOCKED);
        const xkb_layout_index_t group = xkb_state_serialize_layout(xkbState, XKB_STATE_LAYOUT_EFFECTIVE);
        zwp_virtual_keyboard_v1_modifiers(virtualKeyboard, depressed, latched, locked, group);
      }

      void injectMotion(double dx, double dy, bool flushNow) {
        if (virtualPointer == nullptr || !std::isfinite(dx) || !std::isfinite(dy)) {
          return;
        }
        zwlr_virtual_pointer_v1_motion(virtualPointer, nowMs(), toWlFixed(dx), toWlFixed(dy));
        pointerFrameDirty = true;
        if (flushNow) {
          flushPointerFrame();
        }
      }

      void injectMotionAbsolute(double x, double y, bool applyBoundsOffset, bool flushNow) {
        if (virtualPointer == nullptr || !std::isfinite(x) || !std::isfinite(y)) {
          return;
        }
        const DesktopBounds bounds = computeBounds(portal.wayland.outputs());
        const double shiftedX = applyBoundsOffset ? (x - bounds.minX) : x;
        const double shiftedY = applyBoundsOffset ? (y - bounds.minY) : y;
        const double clampedX = std::clamp(shiftedX, 0.0, static_cast<double>(bounds.width));
        const double clampedY = std::clamp(shiftedY, 0.0, static_cast<double>(bounds.height));
        zwlr_virtual_pointer_v1_motion_absolute(
            virtualPointer, nowMs(), static_cast<uint32_t>(std::llround(clampedX)),
            static_cast<uint32_t>(std::llround(clampedY)), bounds.width, bounds.height
        );
        pointerFrameDirty = true;
        if (flushNow) {
          flushPointerFrame();
        }
      }

      void injectButton(uint32_t button, bool pressed, bool flushNow) {
        if (virtualPointer == nullptr) {
          return;
        }
        if (pressed) {
          pressedButtons.insert(button);
        } else {
          pressedButtons.erase(button);
        }
        zwlr_virtual_pointer_v1_button(
            virtualPointer, nowMs(), button,
            pressed ? WL_POINTER_BUTTON_STATE_PRESSED : WL_POINTER_BUTTON_STATE_RELEASED
        );
        pointerFrameDirty = true;
        if (flushNow) {
          flushPointerFrame();
        }
      }

      void injectAxis(double dx, double dy, bool finish, bool flushNow) {
        if (virtualPointer == nullptr || !std::isfinite(dx) || !std::isfinite(dy)) {
          return;
        }
        const uint32_t time = nowMs();
        zwlr_virtual_pointer_v1_axis_source(virtualPointer, WL_POINTER_AXIS_SOURCE_CONTINUOUS);
        if (dx != 0.0) {
          zwlr_virtual_pointer_v1_axis(virtualPointer, time, WL_POINTER_AXIS_HORIZONTAL_SCROLL, toWlFixed(dx));
          pointerFrameDirty = true;
        }
        if (dy != 0.0) {
          zwlr_virtual_pointer_v1_axis(virtualPointer, time, WL_POINTER_AXIS_VERTICAL_SCROLL, toWlFixed(dy));
          pointerFrameDirty = true;
        }
        if (finish) {
          zwlr_virtual_pointer_v1_axis_stop(virtualPointer, time, WL_POINTER_AXIS_HORIZONTAL_SCROLL);
          zwlr_virtual_pointer_v1_axis_stop(virtualPointer, time, WL_POINTER_AXIS_VERTICAL_SCROLL);
          pointerFrameDirty = true;
        }
        if (flushNow) {
          flushPointerFrame();
        }
      }

      void injectAxisDiscrete(uint32_t axis, int32_t steps, bool flushNow) {
        if (virtualPointer == nullptr || steps == 0) {
          return;
        }
        const uint32_t time = nowMs();
        zwlr_virtual_pointer_v1_axis_source(virtualPointer, WL_POINTER_AXIS_SOURCE_WHEEL);
        const uint32_t wlAxis = axis == 1U ? WL_POINTER_AXIS_HORIZONTAL_SCROLL : WL_POINTER_AXIS_VERTICAL_SCROLL;
        zwlr_virtual_pointer_v1_axis_discrete(
            virtualPointer, time, wlAxis, toWlFixed(static_cast<double>(steps) * 15.0), steps
        );
        pointerFrameDirty = true;
        if (flushNow) {
          flushPointerFrame();
        }
      }

      void injectKeycode(uint32_t keycode, bool pressed, bool flushNow) {
        if (virtualKeyboard == nullptr) {
          return;
        }
        if (pressed) {
          pressedKeys.insert(keycode);
        } else {
          pressedKeys.erase(keycode);
        }
        zwp_virtual_keyboard_v1_key(
            virtualKeyboard, nowMs(), keycode, pressed ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED
        );
        if (xkbState != nullptr) {
          xkb_state_update_key(xkbState, keycode + 8, pressed ? XKB_KEY_DOWN : XKB_KEY_UP);
          syncModifiers();
        }
        if (flushNow) {
          portal.wayland.flush();
        }
      }

      void injectKeysym(xkb_keysym_t keysym, bool pressed) {
        const KeysymMatch match = findKeycodeForKeysym(portal.xkbKeymap, keysym);
        if (!match.found) {
          return;
        }
        injectKeycode(match.evdevKeycode, pressed, true);
      }

      void flushPointerFrame() {
        if (virtualPointer != nullptr && pointerFrameDirty) {
          zwlr_virtual_pointer_v1_frame(virtualPointer);
          pointerFrameDirty = false;
        }
        portal.wayland.flush();
      }

      void createEisPointerDevice() {
        if (eisSeat == nullptr || eisPointer != nullptr) {
          return;
        }
        eisPointer = eis_seat_new_device(eisSeat);
        if (eisPointer == nullptr) {
          return;
        }
        eis_device_configure_name(eisPointer, "umbriel-remote-pointer");
        eis_device_configure_type(eisPointer, EIS_DEVICE_TYPE_VIRTUAL);
        eis_device_configure_capability(eisPointer, EIS_DEVICE_CAP_POINTER);
        eis_device_configure_capability(eisPointer, EIS_DEVICE_CAP_POINTER_ABSOLUTE);
        eis_device_configure_capability(eisPointer, EIS_DEVICE_CAP_BUTTON);
        eis_device_configure_capability(eisPointer, EIS_DEVICE_CAP_SCROLL);
        const DesktopBounds bounds = computeBounds(portal.wayland.outputs());
        for (const auto& out : portal.wayland.outputs()) {
          const int32_t w = out.logicalWidth > 0 ? out.logicalWidth : out.width;
          const int32_t h = out.logicalHeight > 0 ? out.logicalHeight : out.height;
          const int32_t x = out.logicalWidth > 0 ? out.logicalX : out.x;
          const int32_t y = out.logicalHeight > 0 ? out.logicalY : out.y;
          if (w <= 0 || h <= 0) {
            continue;
          }
          struct eis_region* region = eis_device_new_region(eisPointer);
          if (region != nullptr) {
            eis_region_set_offset(
                region, static_cast<uint32_t>(std::max(0, x - bounds.minX)),
                static_cast<uint32_t>(std::max(0, y - bounds.minY))
            );
            eis_region_set_size(region, static_cast<uint32_t>(w), static_cast<uint32_t>(h));
            eis_region_add(region);
            eis_region_unref(region);
          }
        }
        eis_device_add(eisPointer);
        eis_device_resume(eisPointer);
      }

      void createEisKeyboardDevice() {
        if (eisSeat == nullptr || eisKeyboard != nullptr) {
          return;
        }
        eisKeyboard = eis_seat_new_device(eisSeat);
        if (eisKeyboard == nullptr) {
          return;
        }
        eis_device_configure_name(eisKeyboard, "umbriel-remote-keyboard");
        eis_device_configure_type(eisKeyboard, EIS_DEVICE_TYPE_VIRTUAL);
        eis_device_configure_capability(eisKeyboard, EIS_DEVICE_CAP_KEYBOARD);
        const int fd = createKeymapMemfd(portal.keymapData);
        if (fd >= 0) {
          struct eis_keymap* km = eis_device_new_keymap(eisKeyboard, EIS_KEYMAP_TYPE_XKB, fd, portal.keymapData.size());
          if (km != nullptr) {
            eis_keymap_add(km);
            eis_keymap_unref(km);
          }
          ::close(fd);
        }
        eis_device_add(eisKeyboard);
        eis_device_resume(eisKeyboard);
      }

      void handleEisEvents() {
        if (eisCtx == nullptr) {
          return;
        }
        eis_dispatch(eisCtx);
        while (struct eis_event* event = eis_get_event(eisCtx)) {
          const enum eis_event_type type = eis_event_get_type(event);
          switch (type) {
          case EIS_EVENT_CLIENT_CONNECT: {
            struct eis_client* client = eis_event_get_client(event);
            if (!eis_client_is_sender(client) || eisClient != nullptr) {
              eis_client_disconnect(client);
              break;
            }
            eisClient = eis_client_ref(client);
            eis_client_connect(client);
            eisSeat = eis_client_new_seat(client, "default");
            if (eisSeat != nullptr) {
              if ((grantedDevices & kDevicePointer) != 0) {
                eis_seat_configure_capability(eisSeat, EIS_DEVICE_CAP_POINTER);
                eis_seat_configure_capability(eisSeat, EIS_DEVICE_CAP_POINTER_ABSOLUTE);
                eis_seat_configure_capability(eisSeat, EIS_DEVICE_CAP_BUTTON);
                eis_seat_configure_capability(eisSeat, EIS_DEVICE_CAP_SCROLL);
              }
              if ((grantedDevices & kDeviceKeyboard) != 0) {
                eis_seat_configure_capability(eisSeat, EIS_DEVICE_CAP_KEYBOARD);
              }
              eis_seat_add(eisSeat);
            }
            break;
          }
          case EIS_EVENT_CLIENT_DISCONNECT:
            releaseHeldInputs();
            if (eisPointer != nullptr) {
              eis_device_remove(eisPointer);
              eis_device_unref(eisPointer);
              eisPointer = nullptr;
            }
            if (eisKeyboard != nullptr) {
              eis_device_remove(eisKeyboard);
              eis_device_unref(eisKeyboard);
              eisKeyboard = nullptr;
            }
            if (eisSeat != nullptr) {
              eis_seat_remove(eisSeat);
              eis_seat_unref(eisSeat);
              eisSeat = nullptr;
            }
            if (eisClient != nullptr) {
              eis_client_unref(eisClient);
              eisClient = nullptr;
            }
            break;
          case EIS_EVENT_SEAT_BIND: {
            const bool wantsPointer = eis_event_seat_has_capability(event, EIS_DEVICE_CAP_POINTER)
                || eis_event_seat_has_capability(event, EIS_DEVICE_CAP_POINTER_ABSOLUTE)
                || eis_event_seat_has_capability(event, EIS_DEVICE_CAP_BUTTON)
                || eis_event_seat_has_capability(event, EIS_DEVICE_CAP_SCROLL);
            const bool wantsKeyboard = eis_event_seat_has_capability(event, EIS_DEVICE_CAP_KEYBOARD);
            if (wantsPointer && (grantedDevices & kDevicePointer) != 0) {
              createEisPointerDevice();
            }
            if (wantsKeyboard && (grantedDevices & kDeviceKeyboard) != 0) {
              createEisKeyboardDevice();
            }
            break;
          }
          case EIS_EVENT_DEVICE_CLOSED:
          case EIS_EVENT_DEVICE_STOP_EMULATING: {
            struct eis_device* dev = eis_event_get_device(event);
            const uint32_t time = nowMs();
            bool flushed = false;
            if (dev == eisPointer) {
              flushed = releaseHeldButtons(time);
            } else if (dev == eisKeyboard) {
              flushed = releaseHeldKeys(time);
            }
            if (flushed) {
              portal.wayland.flush();
            }
            break;
          }
          case EIS_EVENT_POINTER_MOTION:
            injectMotion(eis_event_pointer_get_dx(event), eis_event_pointer_get_dy(event), false);
            break;
          case EIS_EVENT_POINTER_MOTION_ABSOLUTE:
            injectMotionAbsolute(
                eis_event_pointer_get_absolute_x(event), eis_event_pointer_get_absolute_y(event), false, false
            );
            break;
          case EIS_EVENT_BUTTON_BUTTON:
            injectButton(eis_event_button_get_button(event), eis_event_button_get_is_press(event), false);
            break;
          case EIS_EVENT_SCROLL_DELTA:
            injectAxis(eis_event_scroll_get_dx(event), eis_event_scroll_get_dy(event), false, false);
            break;
          case EIS_EVENT_SCROLL_DISCRETE: {
            const int32_t dx = eis_event_scroll_get_discrete_dx(event);
            const int32_t dy = eis_event_scroll_get_discrete_dy(event);
            auto toSteps = [](int32_t v) -> int32_t {
              if (v == 0) {
                return 0;
              }
              const int32_t s = v / 120;
              return s != 0 ? s : (v > 0 ? 1 : -1);
            };
            if (dx != 0) {
              injectAxisDiscrete(1, toSteps(dx), false);
            }
            if (dy != 0) {
              injectAxisDiscrete(0, toSteps(dy), false);
            }
            break;
          }
          case EIS_EVENT_SCROLL_STOP:
          case EIS_EVENT_SCROLL_CANCEL:
            if (virtualPointer != nullptr) {
              const uint32_t time = nowMs();
              if (eis_event_scroll_get_stop_x(event)) {
                zwlr_virtual_pointer_v1_axis_stop(virtualPointer, time, WL_POINTER_AXIS_HORIZONTAL_SCROLL);
                pointerFrameDirty = true;
              }
              if (eis_event_scroll_get_stop_y(event)) {
                zwlr_virtual_pointer_v1_axis_stop(virtualPointer, time, WL_POINTER_AXIS_VERTICAL_SCROLL);
                pointerFrameDirty = true;
              }
            }
            break;
          case EIS_EVENT_KEYBOARD_KEY:
            injectKeycode(eis_event_keyboard_get_key(event), eis_event_keyboard_get_key_is_press(event), false);
            break;
          case EIS_EVENT_FRAME:
            flushPointerFrame();
            break;
          default:
            break;
          }
          eis_event_unref(event);
        }
        portal.wayland.flush();
      }

      sdbus::UnixFd connectToEis() {
        ensureDevices();
        releaseHeldInputs();
        teardownEis();
        eisCtx = eis_new(this);
        if (eisCtx == nullptr) {
          throw failure("Failed to create EIS context");
        }
        if (eis_setup_backend_fd(eisCtx) != 0) {
          eis_unref(eisCtx);
          eisCtx = nullptr;
          throw failure("Failed to initialize EIS fd backend");
        }
        const int clientFd = eis_backend_fd_add_client(eisCtx);
        if (clientFd < 0) {
          eis_unref(eisCtx);
          eisCtx = nullptr;
          throw failure("Failed to add EIS client");
        }
        const int eisFd = eis_get_fd(eisCtx);
        const std::weak_ptr<Session> weak = shared_from_this();
        eisWatchId = portal.loop.addFd(eisFd, EPOLLIN | EPOLLERR | EPOLLHUP, [weak](uint32_t events) {
          if (const auto self = weak.lock()) {
            if ((events & (EPOLLERR | EPOLLHUP)) != 0) {
              self->portal.defer([weak] {
                if (const auto s = weak.lock()) {
                  s->releaseHeldInputs();
                  s->teardownEis();
                }
              });
              return;
            }
            self->handleEisEvents();
          }
        });
        return sdbus::UnixFd{clientFd, sdbus::adopt_fd};
      }
    };

    Loop& loop;
    sdbus::IConnection& connection;
    sdbus::IObject& object;
    WaylandContext& wayland;
    ClipboardPortal& clipboard;
    Frontend frontend;

    wl_registry* registry = nullptr;
    wl_seat* seat = nullptr;
    wl_keyboard* keyboard = nullptr;
    uint32_t seatName = 0;
    zwlr_virtual_pointer_manager_v1* pointerManager = nullptr;
    uint32_t pointerManagerName = 0;
    zwp_virtual_keyboard_manager_v1* keyboardManager = nullptr;
    uint32_t keyboardManagerName = 0;

    xkb_context* xkbCtx = nullptr;
    xkb_keymap* xkbKeymap = nullptr;
    std::string keymapData;

    std::map<std::string, std::shared_ptr<Session>> sessions;
    std::vector<int> deferred;

    Impl(
        Loop& loop, sdbus::IConnection& connection, sdbus::IObject& object, WaylandContext& wayland,
        ClipboardPortal& clipboard
    )
        : loop(loop), connection(connection), object(object), wayland(wayland), clipboard(clipboard),
          frontend(connection, [this](const std::string&, const std::string&, bool changed) {
            if (changed) {
              closeAll();
            }
          }) {
      xkbCtx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
      registry = wl_display_get_registry(wayland.display());
      static constexpr wl_registry_listener listener{.global = onGlobal, .global_remove = onGlobalRemove};
      wl_registry_add_listener(registry, &listener, this);
      wayland.roundtrip();
      // Second roundtrip receives wl_seat.capabilities (binding wl_keyboard);
      // third receives wl_keyboard.keymap.
      wayland.roundtrip();
      wayland.roundtrip();
      registerInterface();
    }

    ~Impl() {
      closeAll();
      for (const int timer : deferred) {
        loop.removeTimer(timer);
      }
      deferred.clear();
      sessions.clear();
      if (keyboard != nullptr) {
        if (wl_proxy_get_version(reinterpret_cast<wl_proxy*>(keyboard)) >= WL_KEYBOARD_RELEASE_SINCE_VERSION) {
          wl_keyboard_release(keyboard);
        } else {
          wl_keyboard_destroy(keyboard);
        }
        keyboard = nullptr;
      }
      if (pointerManager != nullptr) {
        if (wl_proxy_get_version(reinterpret_cast<wl_proxy*>(pointerManager)) >= 2U) {
          zwlr_virtual_pointer_manager_v1_destroy(pointerManager);
        } else {
          wl_proxy_destroy(reinterpret_cast<wl_proxy*>(pointerManager));
        }
        pointerManager = nullptr;
      }
      if (keyboardManager != nullptr) {
        zwp_virtual_keyboard_manager_v1_destroy(keyboardManager);
        keyboardManager = nullptr;
      }
      if (seat != nullptr) {
        if (wl_proxy_get_version(reinterpret_cast<wl_proxy*>(seat)) >= WL_SEAT_RELEASE_SINCE_VERSION) {
          wl_seat_release(seat);
        } else {
          wl_seat_destroy(seat);
        }
        seat = nullptr;
      }
      if (registry != nullptr) {
        wl_registry_destroy(registry);
        registry = nullptr;
      }
      if (xkbKeymap != nullptr) {
        xkb_keymap_unref(xkbKeymap);
        xkbKeymap = nullptr;
      }
      if (xkbCtx != nullptr) {
        xkb_context_unref(xkbCtx);
        xkbCtx = nullptr;
      }
      wayland.flush();
    }

    void defer(std::function<void()> callback) {
      const auto id = std::make_shared<int>(0);
      *id = loop.addTimer(0, [this, id, callback = std::move(callback)] {
        std::erase(deferred, *id);
        callback();
      });
      if (*id != 0) {
        deferred.push_back(*id);
      }
    }

    uint32_t availableDeviceTypes() const {
      uint32_t types = 0U;
      if (keyboardManager != nullptr && seat != nullptr && !keymapData.empty() && xkbKeymap != nullptr) {
        types |= kDeviceKeyboard;
      }
      if (pointerManager != nullptr) {
        types |= kDevicePointer;
      }
      return types;
    }

    std::string caller() const { return frontend.caller(); }
    void requireFrontend() const { frontend.require("remote desktop"); }

    void closeAll() {
      for (const auto& [path, session] : sessions) {
        (void)path;
        session->close(true);
      }
    }

    std::shared_ptr<Session>
    lookup(const sdbus::ObjectPath& path, bool requireStarted, const std::optional<std::string>& appId = std::nullopt) {
      requireFrontend();
      const auto found = sessions.find(path);
      if (found == sessions.end()
          || found->second->closed
          || found->second->sender != caller()
          || (appId.has_value() && found->second->appId != *appId)
          || (requireStarted && !found->second->started)) {
        throw failure("Invalid remote desktop session or state");
      }
      return found->second;
    }

    static void onKeyboardKeymap(void* data, wl_keyboard*, uint32_t format, int32_t fd, uint32_t size) {
      auto& impl = *static_cast<Impl*>(data);
      if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 || size == 0U) {
        ::close(fd);
        return;
      }
      struct stat st{};
      if (fstat(fd, &st) != 0 || st.st_size < static_cast<off_t>(size)) {
        ::close(fd);
        return;
      }
      void* map = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
      if (map != MAP_FAILED) {
        const char* str = static_cast<const char*>(map);
        const size_t strLen = strnlen(str, size);
        impl.keymapData.assign(str, strLen + (strLen < size ? 1 : 0));
        if (impl.xkbCtx != nullptr) {
          xkb_keymap* km = xkb_keymap_new_from_string(
              impl.xkbCtx, impl.keymapData.c_str(), XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS
          );
          if (km != nullptr) {
            if (impl.xkbKeymap != nullptr) {
              xkb_keymap_unref(impl.xkbKeymap);
            }
            impl.xkbKeymap = km;
          }
        }
        munmap(map, size);
      }
      ::close(fd);
    }

    static void onKeyboardEnter(void*, wl_keyboard*, uint32_t, wl_surface*, wl_array*) {}
    static void onKeyboardLeave(void*, wl_keyboard*, uint32_t, wl_surface*) {}
    static void onKeyboardKey(void*, wl_keyboard*, uint32_t, uint32_t, uint32_t, uint32_t) {}
    static void onKeyboardModifiers(void*, wl_keyboard*, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) {}
    static void onKeyboardRepeatInfo(void*, wl_keyboard*, int32_t, int32_t) {}

    static void onSeatCapabilities(void* data, wl_seat* seat, uint32_t capabilities) {
      auto& impl = *static_cast<Impl*>(data);
      const bool hasKeyboard = (capabilities & WL_SEAT_CAPABILITY_KEYBOARD) != 0;
      if (hasKeyboard && impl.keyboard == nullptr) {
        impl.keyboard = wl_seat_get_keyboard(seat);
        static constexpr wl_keyboard_listener listener{
            .keymap = onKeyboardKeymap,
            .enter = onKeyboardEnter,
            .leave = onKeyboardLeave,
            .key = onKeyboardKey,
            .modifiers = onKeyboardModifiers,
            .repeat_info = onKeyboardRepeatInfo,
        };
        wl_keyboard_add_listener(impl.keyboard, &listener, data);
      } else if (!hasKeyboard && impl.keyboard != nullptr) {
        if (wl_proxy_get_version(reinterpret_cast<wl_proxy*>(impl.keyboard)) >= WL_KEYBOARD_RELEASE_SINCE_VERSION) {
          wl_keyboard_release(impl.keyboard);
        } else {
          wl_keyboard_destroy(impl.keyboard);
        }
        impl.keyboard = nullptr;
      }
    }

    static void onSeatName(void*, wl_seat*, const char*) {}

    static void onGlobal(void* data, wl_registry* registry, uint32_t name, const char* interface, uint32_t version) {
      auto& impl = *static_cast<Impl*>(data);
      const std::string_view iface{interface};
      if (iface == zwlr_virtual_pointer_manager_v1_interface.name && impl.pointerManager == nullptr) {
        impl.pointerManager = static_cast<zwlr_virtual_pointer_manager_v1*>(
            wl_registry_bind(registry, name, &zwlr_virtual_pointer_manager_v1_interface, std::min(version, 2U))
        );
        impl.pointerManagerName = name;
      } else if (iface == zwp_virtual_keyboard_manager_v1_interface.name && impl.keyboardManager == nullptr) {
        impl.keyboardManager = static_cast<zwp_virtual_keyboard_manager_v1*>(
            wl_registry_bind(registry, name, &zwp_virtual_keyboard_manager_v1_interface, 1U)
        );
        impl.keyboardManagerName = name;
      } else if (iface == wl_seat_interface.name && impl.seat == nullptr) {
        impl.seat = static_cast<wl_seat*>(wl_registry_bind(registry, name, &wl_seat_interface, std::min(version, 5U)));
        impl.seatName = name;
        static constexpr wl_seat_listener listener{.capabilities = onSeatCapabilities, .name = onSeatName};
        wl_seat_add_listener(impl.seat, &listener, data);
      }
    }

    static void onGlobalRemove(void* data, wl_registry*, uint32_t name) {
      auto& impl = *static_cast<Impl*>(data);
      if (name == impl.pointerManagerName && impl.pointerManager != nullptr) {
        if (wl_proxy_get_version(reinterpret_cast<wl_proxy*>(impl.pointerManager)) >= 2U) {
          zwlr_virtual_pointer_manager_v1_destroy(impl.pointerManager);
        } else {
          wl_proxy_destroy(reinterpret_cast<wl_proxy*>(impl.pointerManager));
        }
        impl.pointerManager = nullptr;
        impl.pointerManagerName = 0;
      } else if (name == impl.keyboardManagerName && impl.keyboardManager != nullptr) {
        zwp_virtual_keyboard_manager_v1_destroy(impl.keyboardManager);
        impl.keyboardManager = nullptr;
        impl.keyboardManagerName = 0;
      } else if (name == impl.seatName && impl.seat != nullptr) {
        if (impl.keyboard != nullptr) {
          if (wl_proxy_get_version(reinterpret_cast<wl_proxy*>(impl.keyboard)) >= WL_KEYBOARD_RELEASE_SINCE_VERSION) {
            wl_keyboard_release(impl.keyboard);
          } else {
            wl_keyboard_destroy(impl.keyboard);
          }
          impl.keyboard = nullptr;
        }
        if (wl_proxy_get_version(reinterpret_cast<wl_proxy*>(impl.seat)) >= WL_SEAT_RELEASE_SINCE_VERSION) {
          wl_seat_release(impl.seat);
        } else {
          wl_seat_destroy(impl.seat);
        }
        impl.seat = nullptr;
        impl.seatName = 0;
      }
    }

    void registerInterface() {
      object
          .addVTable(
              sdbus::registerMethod("CreateSession")
                  .withInputParamNames("handle", "session_handle", "app_id", "options")
                  .withOutputParamNames("response", "results")
                  .implementedAs([this](
                                     const sdbus::ObjectPath&, const sdbus::ObjectPath& sessionHandle,
                                     const std::string& appId, const PortalResults&
                                 ) {
                    requireFrontend();
                    const std::string& path = sessionHandle;
                    if (availableDeviceTypes() == 0U || !wayland.connected()) {
                      return std::tuple<uint32_t, PortalResults>{2U, {}};
                    }
                    if (sessions.size() >= kSessionLimit
                        || sessions.contains(path)
                        || appId.size() > 256
                        || !path.starts_with(kSessionPrefix)) {
                      return std::tuple<uint32_t, PortalResults>{2U, {}};
                    }
                    auto session = std::make_shared<Session>(*this, path, appId, caller());
                    sessions.emplace(path, session);
                    try {
                      session->initialize();
                    } catch (...) {
                      sessions.erase(path);
                      throw;
                    }
                    clipboard.add(path);
                    return std::tuple<uint32_t, PortalResults>{0U, {}};
                  }),
              sdbus::registerMethod("SelectDevices")
                  .withInputParamNames("handle", "session_handle", "app_id", "options")
                  .withOutputParamNames("response", "results")
                  .implementedAs([this](
                                     const sdbus::ObjectPath&, const sdbus::ObjectPath& sessionHandle,
                                     const std::string& appId, const PortalResults& options
                                 ) {
                    const auto session = lookup(sessionHandle, false, appId);
                    if (session->started) {
                      return std::tuple<uint32_t, PortalResults>{2U, {}};
                    }
                    const uint32_t avail = availableDeviceTypes();
                    const uint32_t requested = option<uint32_t>(options, "types").value_or(avail);
                    session->requestedTypes = requested & avail;
                    session->devicesSelected = true;
                    return std::tuple<uint32_t, PortalResults>{0U, {}};
                  }),
              sdbus::registerMethod("Start")
                  .withInputParamNames("handle", "session_handle", "app_id", "parent_window", "options")
                  .withOutputParamNames("response", "results")
                  .implementedAs([this](
                                     const sdbus::ObjectPath&, const sdbus::ObjectPath& sessionHandle,
                                     const std::string& appId, const std::string&, const PortalResults&
                                 ) {
                    const auto session = lookup(sessionHandle, false, appId);
                    if (session->started) {
                      return std::tuple<uint32_t, PortalResults>{2U, {}};
                    }
                    const uint32_t avail = availableDeviceTypes();
                    session->grantedDevices = session->devicesSelected ? (session->requestedTypes & avail) : avail;
                    if (session->grantedDevices == 0U) {
                      return std::tuple<uint32_t, PortalResults>{2U, {}};
                    }
                    session->ensureDevices();
                    session->started = true;
                    const bool wantClipboard = clipboard.endRequests(session->path);
                    const bool clipboardEnabled = wantClipboard && clipboard.enable(session->path);
                    PortalResults results;
                    results.emplace("devices", sdbus::Variant{session->grantedDevices});
                    results.emplace("clipboard_enabled", sdbus::Variant{clipboardEnabled});
                    if (clipboardEnabled) {
                      // Deferred past the Start response: the frontend drops clipboard signals until it has seen it.
                      defer([this, path = session->path] { clipboard.announce(path); });
                    }
                    return std::tuple<uint32_t, PortalResults>{0U, std::move(results)};
                  }),
              sdbus::registerMethod("ConnectToEIS")
                  .withInputParamNames("session_handle", "app_id", "options")
                  .withOutputParamNames("fd")
                  .implementedAs(
                      [this](const sdbus::ObjectPath& sessionHandle, const std::string& appId, const PortalResults&) {
                        const auto session = lookup(sessionHandle, true, appId);
                        return session->connectToEis();
                      }
                  ),
              sdbus::registerMethod("NotifyPointerMotion")
                  .withInputParamNames("session_handle", "options", "dx", "dy")
                  .implementedAs([this](
                                     const sdbus::ObjectPath& sessionHandle, const PortalResults&, double dx, double dy
                                 ) { lookup(sessionHandle, true)->injectMotion(dx, dy, true); }),
              sdbus::registerMethod("NotifyPointerMotionAbsolute")
                  .withInputParamNames("session_handle", "options", "stream", "x", "y")
                  .implementedAs([this](
                                     const sdbus::ObjectPath& sessionHandle, const PortalResults&, uint32_t, double x,
                                     double y
                                 ) { lookup(sessionHandle, true)->injectMotionAbsolute(x, y, true, true); }),
              sdbus::registerMethod("NotifyPointerButton")
                  .withInputParamNames("session_handle", "options", "button", "state")
                  .implementedAs([this](
                                     const sdbus::ObjectPath& sessionHandle, const PortalResults&, int32_t button,
                                     uint32_t state
                                 ) {
                    const auto session = lookup(sessionHandle, true);
                    if (button < 0) {
                      throw failure("Invalid pointer button");
                    }
                    session->injectButton(static_cast<uint32_t>(button), state != 0U, true);
                  }),
              sdbus::registerMethod("NotifyPointerAxis")
                  .withInputParamNames("session_handle", "options", "dx", "dy")
                  .implementedAs([this](
                                     const sdbus::ObjectPath& sessionHandle, const PortalResults& options, double dx,
                                     double dy
                                 ) {
                    const bool finish = option<bool>(options, "finish").value_or(false);
                    lookup(sessionHandle, true)->injectAxis(dx, dy, finish, true);
                  }),
              sdbus::registerMethod("NotifyPointerAxisDiscrete")
                  .withInputParamNames("session_handle", "options", "axis", "steps")
                  .implementedAs([this](
                                     const sdbus::ObjectPath& sessionHandle, const PortalResults&, uint32_t axis,
                                     int32_t steps
                                 ) { lookup(sessionHandle, true)->injectAxisDiscrete(axis, steps, true); }),
              sdbus::registerMethod("NotifyKeyboardKeycode")
                  .withInputParamNames("session_handle", "options", "keycode", "state")
                  .implementedAs([this](
                                     const sdbus::ObjectPath& sessionHandle, const PortalResults&, int32_t keycode,
                                     uint32_t state
                                 ) {
                    const auto session = lookup(sessionHandle, true);
                    if (keycode < 0) {
                      throw failure("Invalid keycode");
                    }
                    session->injectKeycode(static_cast<uint32_t>(keycode), state != 0U, true);
                  }),
              sdbus::registerMethod("NotifyKeyboardKeysym")
                  .withInputParamNames("session_handle", "options", "keysym", "state")
                  .implementedAs([this](
                                     const sdbus::ObjectPath& sessionHandle, const PortalResults&, int32_t keysym,
                                     uint32_t state
                                 ) {
                    const auto session = lookup(sessionHandle, true);
                    if (keysym < 0) {
                      throw failure("Invalid keysym");
                    }
                    session->injectKeysym(static_cast<xkb_keysym_t>(keysym), state != 0U);
                  }),
              sdbus::registerMethod("NotifyTouchDown")
                  .withInputParamNames("session_handle", "options", "stream", "slot", "x", "y")
                  .implementedAs(
                      [this](const sdbus::ObjectPath&, const PortalResults&, uint32_t, uint32_t, double, double) {
                        requireFrontend();
                        throw failure("Touchscreen input is not supported");
                      }
                  ),
              sdbus::registerMethod("NotifyTouchMotion")
                  .withInputParamNames("session_handle", "options", "stream", "slot", "x", "y")
                  .implementedAs(
                      [this](const sdbus::ObjectPath&, const PortalResults&, uint32_t, uint32_t, double, double) {
                        requireFrontend();
                        throw failure("Touchscreen input is not supported");
                      }
                  ),
              sdbus::registerMethod("NotifyTouchUp")
                  .withInputParamNames("session_handle", "options", "slot")
                  .implementedAs([this](const sdbus::ObjectPath&, const PortalResults&, uint32_t) {
                    requireFrontend();
                    throw failure("Touchscreen input is not supported");
                  }),
              sdbus::registerProperty("AvailableDeviceTypes").withGetter([this] { return availableDeviceTypes(); }),
              sdbus::registerProperty("version").withGetter([] { return uint32_t{2U}; })
          )
          .forInterface(kInterface);
    }
  };

  RemoteDesktopPortal::RemoteDesktopPortal(
      Loop& loop, sdbus::IConnection& connection, sdbus::IObject& object, WaylandContext& wayland,
      ClipboardPortal& clipboard
  )
      : m_impl(std::make_unique<Impl>(loop, connection, object, wayland, clipboard)) {}

  RemoteDesktopPortal::~RemoteDesktopPortal() = default;

} // namespace xdpu
