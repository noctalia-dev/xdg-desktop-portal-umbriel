#include "dbus/screencast.h"

#include "config/config.h"
#include "dbus/request.h"
#include "dbus/session.h"
#include "loop/loop.h"
#include "pipewire/pipewire.h"
#include "umbriel/ipc.h"
#include "wayland/wayland.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <format>
#include <iomanip>
#include <nlohmann/json.hpp>
#include <optional>
#include <print>
#include <random>
#include <sdbus-c++/sdbus-c++.h>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

namespace xdpu {

  namespace {

    constexpr char kInterface[] = "org.freedesktop.impl.portal.ScreenCast";
    constexpr uint32_t kSourceMonitor = 1;
    constexpr uint32_t kSourceWindow = 2;
    constexpr uint32_t kAvailableSourceTypes = kSourceMonitor | kSourceWindow;
    constexpr uint32_t kCursorHidden = 1;
    constexpr uint32_t kCursorEmbedded = 2;
    constexpr uint32_t kCursorMetadata = 4;
    constexpr uint32_t kAvailableCursorModes = kCursorHidden | kCursorEmbedded | kCursorMetadata;

    using StreamTuple = sdbus::Struct<uint32_t, PortalResults>;
    using RestoreTuple = sdbus::Struct<std::string, uint32_t, sdbus::Variant>;

    std::string firstLine(std::string_view text) {
      const size_t begin = text.find_first_not_of(" \t\r\n");
      if (begin == std::string_view::npos) {
        return {};
      }
      const size_t end = text.find_first_of("\r\n", begin);
      const std::string_view line =
          text.substr(begin, end == std::string_view::npos ? std::string_view::npos : end - begin);
      const size_t trimmedEnd = line.find_last_not_of(" \t");
      if (trimmedEnd == std::string_view::npos) {
        return {};
      }
      return std::string(line.substr(0, trimmedEnd + 1));
    }

    template <typename T> std::optional<T> optionValue(const PortalResults& options, const std::string& key) {
      const auto it = options.find(key);
      if (it == options.end() || !it->second.containsValueOfType<T>()) {
        return std::nullopt;
      }
      try {
        return it->second.get<T>();
      } catch (const std::exception&) {
        return std::nullopt;
      }
    }

    std::optional<std::string> dictString(const PortalResults& dict, const std::string& key) {
      const auto it = dict.find(key);
      if (it == dict.end() || !it->second.containsValueOfType<std::string>()) {
        return std::nullopt;
      }
      try {
        return it->second.get<std::string>();
      } catch (const std::exception&) {
        return std::nullopt;
      }
    }

    const OutputInfo* findOutput(const WaylandContext& wayland, const std::string& name) {
      const auto& outputs = wayland.outputs();
      const auto it = std::ranges::find_if(outputs, [&](const OutputInfo& output) { return output.name == name; });
      return it == outputs.end() ? nullptr : &*it;
    }

    const ToplevelInfo* findToplevelByIdentifier(const WaylandContext& wayland, const std::string& identifier) {
      const auto& toplevels = wayland.toplevels();
      const auto it = std::ranges::find_if(toplevels, [&](const ToplevelInfo& toplevel) {
        return toplevel.identifier == identifier;
      });
      return it == toplevels.end() ? nullptr : &*it;
    }

    Session::Selection selectionForOutput(const OutputInfo& output) {
      Session::Selection selection;
      selection.kind = Session::SourceKind::Monitor;
      selection.output = output.name;
      selection.title = output.description;
      // The portal reports stream position and size in compositor (logical)
      // coordinates.  Without xdg-output, fall back to the wl_output geometry.
      const bool logical = output.logicalWidth > 0 && output.logicalHeight > 0;
      selection.x = logical ? output.logicalX : output.x;
      selection.y = logical ? output.logicalY : output.y;
      selection.width = logical ? output.logicalWidth : output.width;
      selection.height = logical ? output.logicalHeight : output.height;
      return selection;
    }

    Session::Selection selectionForToplevel(const ToplevelInfo& toplevel) {
      Session::Selection selection;
      selection.kind = Session::SourceKind::Window;
      selection.identifier = toplevel.identifier;
      selection.appId = toplevel.appId;
      selection.title = toplevel.title;
      return selection;
    }

    std::optional<Session::Selection> parseWindowEntry(const PortalResults& entry, RestoreDataVersion version) {
      switch (version) {
      case RestoreDataVersion::AppIdOnly:
        // v1 identified windows by app_id, which names an application, not a window; prompt.
        return std::nullopt;

      case RestoreDataVersion::Identifier: {
        // The protocol guarantees a nonempty identifier, not a nonempty app_id.
        const auto identifier = dictString(entry, "identifier");
        if (!identifier || identifier->empty()) {
          return std::nullopt;
        }
        Session::Selection selection;
        selection.kind = Session::SourceKind::Window;
        selection.identifier = *identifier;
        selection.appId = dictString(entry, "app_id").value_or(std::string{});
        selection.title = dictString(entry, "title").value_or(std::string{});
        return selection;
      }
      }
      return std::nullopt;
    }

    std::optional<Session::Selection> parseMonitorEntry(const PortalResults& entry) {
      const auto output = dictString(entry, "output");
      if (!output || output->empty()) {
        return std::nullopt;
      }
      Session::Selection selection;
      selection.kind = Session::SourceKind::Monitor;
      selection.output = *output;
      selection.title = dictString(entry, "title").value_or(std::string{});
      return selection;
    }

    std::optional<Session::Selection> parseEntry(const PortalResults& entry, RestoreDataVersion version) {
      const auto kind = dictString(entry, "kind");
      if (!kind) {
        return std::nullopt;
      }
      if (*kind == "monitor") {
        return parseMonitorEntry(entry);
      }
      if (*kind == "window") {
        return parseWindowEntry(entry, version);
      }
      return std::nullopt;
    }

    struct SelectionRequest {
      std::vector<Session::Selection> selections;
      // The user opted this share into Umbriel's target-changing actions.
      bool dynamic = false;
    };

    SelectionRequest parseRestoreData(const PortalResults& options) {
      const auto it = options.find("restore_data");
      if (it == options.end() || !it->second.containsValueOfType<RestoreTuple>()) {
        return {};
      }

      RestoreTuple restore;
      try {
        restore = it->second.get<RestoreTuple>();
      } catch (const std::exception&) {
        return {};
      }

      const auto version = restoreDataVersionFromWire(std::get<1>(restore));
      if (std::get<0>(restore) != "umbriel" || !version) {
        return {};
      }

      std::vector<PortalResults> entries;
      try {
        if (!std::get<2>(restore).containsValueOfType<std::vector<PortalResults>>()) {
          return {};
        }
        entries = std::get<2>(restore).get<std::vector<PortalResults>>();
      } catch (const std::exception&) {
        return {};
      }

      SelectionRequest request;
      request.selections.reserve(entries.size());
      for (const PortalResults& entry : entries) {
        const auto selection = parseEntry(entry, *version);
        if (!selection) {
          return {};
        }
        request.selections.push_back(*selection);
      }
      // Only a lone source can follow target actions; older records never carry the key and restore fixed.
      request.dynamic = request.selections.size() == 1 && optionValue<bool>(entries.front(), "dynamic").value_or(false);
      return request;
    }

    std::optional<Session::Selection>
    resolveSelection(const WaylandContext& wayland, const Session::Selection& stored) {
      switch (stored.kind) {
      case Session::SourceKind::Monitor:
        if (const OutputInfo* output = findOutput(wayland, stored.output)) {
          return selectionForOutput(*output);
        }
        return std::nullopt;

      case Session::SourceKind::Window:
        if (const ToplevelInfo* toplevel = findToplevelByIdentifier(wayland, stored.identifier)) {
          return selectionForToplevel(*toplevel);
        }
        return std::nullopt;
      }
      return std::nullopt;
    }

    // Refused whole rather than narrowed: dropping a source the user chose is a
    // silent substitution, and which one got dropped would depend on entry order.
    std::vector<Session::Selection> resolveRestoreSelections(
        const WaylandContext& wayland, const std::vector<Session::Selection>& restore, bool multiple,
        uint32_t sourceTypes
    ) {
      if (restore.empty() || (!multiple && restore.size() > 1)) {
        return {};
      }
      // A source of a type the session did not request is refused like any unresolvable one.
      if (std::ranges::any_of(restore, [&](const Session::Selection& stored) {
            const uint32_t sourceType = stored.kind == Session::SourceKind::Monitor ? kSourceMonitor : kSourceWindow;
            return (sourceTypes & sourceType) == 0;
          })) {
        return {};
      }

      std::vector<Session::Selection> matches;
      matches.reserve(restore.size());
      for (const Session::Selection& stored : restore) {
        const auto live = resolveSelection(wayland, stored);
        if (!live) {
          return {};
        }
        matches.push_back(*live);
      }
      return matches;
    }

    // A chooser region names its output and gives the rectangle in that output's logical coordinates. It is
    // clipped to the output.
    std::optional<Session::Selection> selectionForRegion(const WaylandContext& wayland, const nlohmann::json& value) {
      const OutputInfo* output = findOutput(wayland, value.value("output", ""));
      if (output == nullptr || output->logicalWidth <= 0 || output->logicalHeight <= 0) {
        return std::nullopt;
      }
      const int32_t x = value.value("x", 0);
      const int32_t y = value.value("y", 0);
      const int32_t width = value.value("width", 0);
      const int32_t height = value.value("height", 0);
      if (width <= 0 || height <= 0) {
        return std::nullopt;
      }
      const int32_t left = std::clamp(x, 0, output->logicalWidth);
      const int32_t top = std::clamp(y, 0, output->logicalHeight);
      const auto right = static_cast<int32_t>(std::min<int64_t>(static_cast<int64_t>(x) + width, output->logicalWidth));
      const auto bottom =
          static_cast<int32_t>(std::min<int64_t>(static_cast<int64_t>(y) + height, output->logicalHeight));
      if (right <= left || bottom <= top) {
        return std::nullopt;
      }

      Session::Selection selection = selectionForOutput(*output);
      selection.title = std::format("{} region", output->name);
      selection.x = output->logicalX + left;
      selection.y = output->logicalY + top;
      selection.width = right - left;
      selection.height = bottom - top;
      selection.region = CaptureRegion{
          .x = left,
          .y = top,
          .width = selection.width,
          .height = selection.height,
      };
      return selection;
    }

    SelectionRequest parseChooserSelections(const WaylandContext& wayland, std::string_view output, bool multiple) {
      const std::string line = firstLine(output);
      if (line.empty()) {
        return {};
      }

      SelectionRequest request;
      auto& selections = request.selections;
      try {
        const auto json = nlohmann::json::parse(line);
        const auto values = json.value("selections", nlohmann::json::array());
        if (!values.is_array()) {
          return {};
        }
        for (const auto& value : values) {
          if (!value.is_object()) {
            continue;
          }
          const std::string kind = value.value("kind", "");
          if (kind == "monitor") {
            if (const OutputInfo* outputInfo = findOutput(wayland, value.value("output", ""))) {
              selections.push_back(selectionForOutput(*outputInfo));
            }
          } else if (kind == "window") {
            if (const ToplevelInfo* toplevel = findToplevelByIdentifier(wayland, value.value("identifier", ""))) {
              selections.push_back(selectionForToplevel(*toplevel));
            }
          } else if (kind == "region") {
            if (auto region = selectionForRegion(wayland, value)) {
              selections.push_back(std::move(*region));
            }
          }

          if (!multiple && !selections.empty()) {
            break;
          }
        }
        // A chooser that does not ask for a changeable share gets a fixed one.
        const auto dynamic = json.find("dynamic");
        // A region is fixed: target actions replace whole outputs or windows.
        request.dynamic = selections.size() == 1
            && !selections.front().region
            && dynamic != json.end()
            && dynamic->is_boolean()
            && dynamic->get<bool>();
      } catch (const std::exception& error) {
        std::println(stderr, "screencast: chooser returned invalid JSON: {}", error.what());
      }

      return request;
    }

    std::string makeUuid() {
      std::random_device random;
      std::uniform_int_distribution<uint32_t> dist(0, 255);
      std::array<uint8_t, 16> bytes{};
      for (uint8_t& byte : bytes) {
        byte = static_cast<uint8_t>(dist(random));
      }
      bytes[6] = static_cast<uint8_t>((bytes[6] & 0x0f) | 0x40);
      bytes[8] = static_cast<uint8_t>((bytes[8] & 0x3f) | 0x80);

      std::ostringstream out;
      out << std::hex << std::setfill('0');
      for (size_t i = 0; i < bytes.size(); ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10) {
          out << '-';
        }
        out << std::setw(2) << static_cast<int>(bytes[i]);
      }
      return out.str();
    }

  } // namespace

  struct ScreenCastPortal::Impl {
    struct DynamicGrant {
      uint64_t serial = 0;
      Session::DynamicMode mode = Session::DynamicMode::Manual;
      std::chrono::steady_clock::time_point createdAt;
    };

    struct PendingCapture {
      Session::Selection selection;
      std::unique_ptr<WaylandContext::CaptureSession> capture;
      CaptureConstraints constraints;
      bool hasConstraints = false;
      Session::DynamicMode dynamicMode = Session::DynamicMode::Static;
    };

    Loop& loop;
    sdbus::IConnection& connection;
    sdbus::IObject& object;
    Config config;
    WaylandContext& wayland;
    PipeWireContext& pipewire;
    Frontend frontend;
    std::map<std::string, std::shared_ptr<Session>> sessions;
    std::map<std::string, DynamicGrant> dynamicGrants;
    ScreenCastCommand screenCastCommand;
    std::optional<Session::Selection> manualTarget;
    std::optional<std::string> focusedWindow;
    std::optional<std::string> focusedOutput;
    std::function<void(bool)> activeChangedHandler;
    bool reportedActive = false;

    static constexpr auto kDynamicGrantLifetime = std::chrono::seconds(2);

    Impl(
        Loop& loop, sdbus::IConnection& connection, sdbus::IObject& object, Config config, WaylandContext& wayland,
        PipeWireContext& pipewire
    )
        : loop(loop), connection(connection), object(object), config(std::move(config)), wayland(wayland),
          pipewire(pipewire), frontend(connection) {
      object
          .addVTable(
              sdbus::registerMethod("CreateSession")
                  .implementedAs([this](
                                     PortalResponse&& result, const sdbus::ObjectPath& handle,
                                     const sdbus::ObjectPath& sessionHandle, const std::string& appId,
                                     const PortalResults& options
                                 ) {
                    (void)options;
                    frontend.require("screen casts");
                    createSession(std::move(result), std::string(handle), std::string(sessionHandle), appId);
                  })
                  .withInputParamNames("handle", "session_handle", "app_id", "options")
                  .withOutputParamNames("response", "results"),
              sdbus::registerMethod("SelectSources")
                  .implementedAs([this](
                                     PortalResponse&& result, const sdbus::ObjectPath& handle,
                                     const sdbus::ObjectPath& sessionHandle, const std::string& appId,
                                     const PortalResults& options
                                 ) {
                    (void)appId;
                    frontend.require("screen casts");
                    selectSources(std::move(result), std::string(handle), std::string(sessionHandle), options);
                  })
                  .withInputParamNames("handle", "session_handle", "app_id", "options")
                  .withOutputParamNames("response", "results"),
              sdbus::registerMethod("Start")
                  .implementedAs([this](
                                     PortalResponse&& result, const sdbus::ObjectPath& handle,
                                     const sdbus::ObjectPath& sessionHandle, const std::string& appId,
                                     const std::string& parentWindow, const PortalResults& options
                                 ) {
                    (void)appId;
                    (void)parentWindow;
                    (void)options;
                    frontend.require("screen casts");
                    start(std::move(result), std::string(handle), std::string(sessionHandle));
                  })
                  .withInputParamNames("handle", "session_handle", "app_id", "parent_window", "options")
                  .withOutputParamNames("response", "results"),
              sdbus::registerProperty("AvailableSourceTypes").withGetter([] { return kAvailableSourceTypes; }),
              sdbus::registerProperty("AvailableCursorModes").withGetter([] { return kAvailableCursorModes; }),
              sdbus::registerProperty("version").withGetter([] { return uint32_t{4}; })
          )
          .forInterface(kInterface);
    }

    void reportActive(bool force = false) {
      const bool active =
          std::ranges::any_of(sessions, [](const auto& entry) { return entry.second->hasDynamicStreams(); });
      if (!force && active == reportedActive) {
        return;
      }
      reportedActive = active;
      if (activeChangedHandler) {
        activeChangedHandler(active);
      }
    }

    // Only erase the closed session itself; a replacement may already own the same path.
    void deferEraseSession(const std::string& path) {
      const auto found = sessions.find(path);
      if (found == sessions.end()) {
        return;
      }
      const auto operations = inflight;
      for (const auto& operation : operations) {
        if (operation->session == found->second) {
          operation->cancel();
        }
      }
      loop.addTimer(0, [this, path, session = std::weak_ptr<Session>(found->second)] {
        if (const auto current = sessions.find(path); current != sessions.end() && current->second == session.lock()) {
          sessions.erase(current);
        }
        reportActive();
      });
    }

    void createSession(
        PortalResponse&& result, const std::string& handle, const std::string& sessionPath, const std::string& appId
    ) {
      auto request = std::make_shared<Request>(connection, frontend, handle, [] {});
      if (auto existing = sessions.find(sessionPath); existing != sessions.end()) {
        existing->second->close();
        sessions.erase(existing);
        reportActive();
      }

      sessions.emplace(
          sessionPath, std::make_shared<Session>(connection, frontend, sessionPath, appId, [this, sessionPath] {
            deferEraseSession(sessionPath);
          })
      );
      result.returnResults(uint32_t{0}, PortalResults{});
      loop.addTimer(0, [request = std::move(request)] mutable { request.reset(); });
    }

    void selectSources(
        PortalResponse&& result, const std::string& handle, const std::string& sessionPath, const PortalResults& options
    ) {
      auto request = std::make_shared<Request>(connection, frontend, handle, [] {});
      const auto sessionIt = sessions.find(sessionPath);
      if (sessionIt == sessions.end() || sessionIt->second->closed()) {
        result.returnResults(uint32_t{2}, PortalResults{});
        loop.addTimer(0, [request = std::move(request)] mutable { request.reset(); });
        return;
      }

      const uint32_t types = optionValue<uint32_t>(options, "types").value_or(kSourceMonitor);
      const bool multiple = optionValue<bool>(options, "multiple").value_or(false);
      const uint32_t cursorMode = optionValue<uint32_t>(options, "cursor_mode").value_or(kCursorHidden);
      if (cursorMode != kCursorHidden && cursorMode != kCursorEmbedded && cursorMode != kCursorMetadata) {
        std::println(stderr, "screencast: unsupported cursor mode {}", cursorMode);
        sessionIt->second->closeByBackend();
        result.returnResults(uint32_t{2}, PortalResults{});
        loop.addTimer(0, [request = std::move(request)] mutable { request.reset(); });
        return;
      }
      const uint32_t persistMode = optionValue<uint32_t>(options, "persist_mode").value_or(0);
      auto restore = parseRestoreData(options);
      sessionIt->second->setSelectionOptions(
          types, multiple, cursorMode, persistMode, std::move(restore.selections), restore.dynamic
      );

      result.returnResults(uint32_t{0}, PortalResults{});
      loop.addTimer(0, [request = std::move(request)] mutable { request.reset(); });
    }

    struct StartOperation : public std::enable_shared_from_this<StartOperation> {
      Impl& portal;
      PortalResponse result;
      std::shared_ptr<Request> request;
      std::shared_ptr<AsyncProcess> process;
      std::shared_ptr<Session> session;
      std::vector<PendingCapture> pending;
      int timeoutTimer = 0;
      int readinessTimer = 0;
      bool done = false;
      std::optional<Session::DynamicMode> waitingMode;
      std::optional<Session::DynamicMode> requestedDynamicMode;
      uint64_t screenCastSerial = 0;
      CaptureCursorMode captureCursorMode = CaptureCursorMode::Hidden;

      StartOperation(Impl& portal, PortalResponse&& result, std::shared_ptr<Session> session)
          : portal(portal), result(std::move(result)), session(std::move(session)) {}

      void start(const std::string& handle) {
        attachRequest(handle);
        const auto restored = resolveRestoreSelections(
            portal.wayland, session->restoreSelections(), session->multiple(), session->sourceTypes()
        );
        if (!restored.empty()) {
          startCaptures({restored, session->restoreDynamic()});
          return;
        }
        if (const auto mode = joinDynamicMode()) {
          startDynamic(std::nullopt, *mode);
          return;
        }
        runChooser();
      }

      // Only the short handoff after a changeable share joins it without a chooser. A concurrent share from the
      // same application, such as a second OBS source, is an independent request and always prompts.
      std::optional<Session::DynamicMode> joinDynamicMode() const {
        if (session->appId().empty()) {
          return std::nullopt;
        }
        if (const auto mode = portal.recentDynamicMode(session->appId())) {
          return mode;
        }
        const auto operation = std::ranges::find_if(portal.inflight, [this](const auto& candidate) {
          const auto& operation = candidate;
          return operation.get() != this
              && operation->requestedDynamicMode.has_value()
              && operation->session->appId() == session->appId();
        });
        return operation == portal.inflight.end() ? std::nullopt : (*operation)->requestedDynamicMode;
      }

      void attachRequest(const std::string& handle) {
        std::weak_ptr<StartOperation> weak = shared_from_this();
        request = std::make_shared<Request>(portal.connection, portal.frontend, handle, [weak] {
          if (auto op = weak.lock()) {
            op->cancel();
          }
        });
      }

      void deferRequestDestroy() {
        if (!request) {
          return;
        }
        auto doomed = std::move(request);
        portal.loop.addTimer(0, [doomed = std::move(doomed)] mutable { doomed.reset(); });
      }

      void finish(uint32_t response, const PortalResults& results = {}) {
        if (done) {
          return;
        }
        done = true;
        if (readinessTimer != 0) {
          const int timer = readinessTimer;
          readinessTimer = 0;
          portal.loop.removeTimer(timer);
        }
        if (timeoutTimer != 0) {
          const int timer = timeoutTimer;
          timeoutTimer = 0;
          portal.loop.removeTimer(timer);
        }
        if (response != 0 && session) {
          session->clearStreams();
        }
        result.returnResults(response, results);
        deferRequestDestroy();
        process.reset();
        pending.clear();
        // Prevent erase from destroying `this` while we're in finish().
        auto prevent = shared_from_this();
        portal.inflight.erase(prevent);
      }

      void cancel() {
        if (done) {
          return;
        }
        if (process) {
          process->terminate();
        }
        if (session) {
          session->clearStreams();
        }
        finish(1, {});
      }

      void runChooser() {
        if (portal.config.screencast.chooserCmd.empty()) {
          std::println(stderr, "screencast: no chooser command configured; cancelling");
          finish(1, {});
          return;
        }

        auto self = shared_from_this();
        std::string input = portal.wayland.buildChooserJson(
            session->sourceTypes(), session->multiple(), portal.config.screencast.defaultMonitors
        );
        input.push_back('\n');
        process = AsyncProcess::start(
            portal.loop, portal.config.screencast.chooserCmd, std::move(input), [self](const ProcessResult& child) {
              if (self->done) {
                return;
              }
              if (child.commandNotFound()) {
                std::println(
                    stderr, "screencast: chooser command not found ({}); cancelling",
                    self->portal.config.screencast.chooserCmd
                );
                self->finish(1, {});
                return;
              }
              if (!child.success()) {
                std::println(
                    stderr, "screencast: chooser exited unsuccessfully (status={}, signal={})", child.exitStatus,
                    child.termSignal
                );
                self->finish(1, {});
                return;
              }

              auto request = parseChooserSelections(self->portal.wayland, child.output, self->session->multiple());
              if (request.selections.empty()) {
                std::println(stderr, "screencast: chooser returned no valid selections: {}", firstLine(child.output));
                self->finish(1, {});
                return;
              }
              self->startCaptures(std::move(request));
            }
        );
      }

      // Fixed unless the user opted this lone source into target-changing actions; only those shares follow and
      // update Umbriel's shared dynamic target.
      void startCaptures(SelectionRequest request) {
        auto& selections = request.selections;
        if (selections.empty()) {
          finish(1, {});
          return;
        }
        if (!session->multiple() && selections.size() > 1) {
          selections.resize(1);
        }
        if (request.dynamic && selections.size() == 1) {
          startDynamic(std::move(selections.front()), Session::DynamicMode::Manual);
          return;
        }
        startResolvedCaptures(std::move(selections), Session::DynamicMode::Static);
      }

      void startDynamic(std::optional<Session::Selection> initial, Session::DynamicMode mode) {
        requestedDynamicMode = mode;
        std::optional<Session::Selection> target;
        if (initial) {
          session->setSelections({*initial});
          target = *initial;
          if (mode == Session::DynamicMode::Manual) {
            portal.manualTarget = target;
          }
        } else {
          target = portal.targetForMode(mode);
          if (target) {
            session->setSelections({*target});
          }
        }
        if (target) {
          startResolvedCaptures({std::move(*target)}, mode);
          return;
        }
        waitingMode = mode;
        screenCastSerial = portal.screenCastCommand.serial;
      }

      void startResolvedCaptures(std::vector<Session::Selection> selections, Session::DynamicMode mode) {
        if (selections.empty()) {
          finish(2, {});
          return;
        }
        if (mode == Session::DynamicMode::Static) {
          session->setSelections(selections);
        } else if (session->selections().empty()) {
          session->setSelections({selections.front()});
        }

        pending.clear();
        pending.reserve(selections.size());
        auto self = shared_from_this();
        std::weak_ptr<StartOperation> weakSelf = self;
        captureCursorMode = CaptureCursorMode::Hidden;
        if (session->cursorMode() == kCursorEmbedded) {
          captureCursorMode = CaptureCursorMode::Embedded;
        } else if (session->cursorMode() == kCursorMetadata) {
          if (portal.pipewire.supportsCursorMetadata()) {
            captureCursorMode = CaptureCursorMode::Metadata;
          } else {
            // Do not silently burn the cursor into the image when the caller
            // requested a separate metadata stream.  Hidden is the only
            // degradation that keeps the captured pixels cursor-free.
            std::println(stderr, "screencast: PipeWire 1.4.8 is required for cursor metadata; hiding cursor");
          }
        }

        for (const Session::Selection& selection : selections) {
          const size_t index = pending.size();
          pending.push_back(PendingCapture{selection, nullptr, {}, false, mode});
          ConstraintsCallback callback = [weakSelf, index](const CaptureConstraints& constraints) {
            auto self = weakSelf.lock();
            if (!self || self->done) {
              return;
            }
            self->constraintsReady(index, constraints);
          };

          if (selection.region) {
            pending[index].capture = portal.wayland.createOutputRegionCapture(
                selection.output, *selection.region, captureCursorMode, std::move(callback)
            );
          } else if (selection.kind == Session::SourceKind::Monitor) {
            pending[index].capture =
                portal.wayland.createOutputCapture(selection.output, captureCursorMode, std::move(callback));
          } else {
            pending[index].capture =
                portal.wayland.createToplevelCapture(selection.identifier, captureCursorMode, std::move(callback));
          }

          if (!pending[index].capture) {
            std::println(
                stderr, "screencast: unable to create capture for {}",
                selection.kind == Session::SourceKind::Monitor ? selection.output.c_str() : selection.identifier.c_str()
            );
            finish(2, {});
            return;
          }
        }

        timeoutTimer = portal.loop.addTimer(5000, [weakSelf] {
          auto self = weakSelf.lock();
          if (!self || self->done) {
            return;
          }
          self->timeoutTimer = 0;
          std::println(stderr, "screencast: timed out waiting for capture setup");
          self->finish(2, {});
        });
        if (timeoutTimer == 0) {
          finish(2, {});
          return;
        }
        maybeCompleteCaptures();
      }

      void screenCastCommandChanged(const ScreenCastCommand& command) {
        if (done || !waitingMode || command.serial <= screenCastSerial) {
          return;
        }
        screenCastSerial = command.serial;
        if (command.kind == ScreenCastCommand::Kind::Clear) {
          waitingMode = Session::DynamicMode::Manual;
          return;
        }
        if (command.kind == ScreenCastCommand::Kind::FollowStop) {
          waitingMode = Session::DynamicMode::Manual;
          return;
        }
        const Session::DynamicMode mode = command.kind == ScreenCastCommand::Kind::FollowWindow
            ? Session::DynamicMode::FollowWindow
            : command.kind == ScreenCastCommand::Kind::FollowOutput ? Session::DynamicMode::FollowOutput
                                                                    : Session::DynamicMode::Manual;
        const auto selection = portal.targetForMode(mode);
        if (!selection) {
          waitingMode = mode;
          return;
        }
        waitingMode.reset();
        startResolvedCaptures({*selection}, mode);
      }

      void followTargetChanged(Session::DynamicMode mode, const std::optional<Session::Selection>& target) {
        if (done || waitingMode != mode || !target) {
          return;
        }
        waitingMode.reset();
        startResolvedCaptures({*target}, mode);
      }

      void constraintsReady(size_t index, const CaptureConstraints& constraints) {
        if (done || index >= pending.size()) {
          return;
        }
        pending[index].constraints = constraints;
        pending[index].hasConstraints = true;
        maybeCompleteCaptures();
      }

      void maybeCompleteCaptures() {
        if (done || pending.empty()) {
          return;
        }
        for (const PendingCapture& item : pending) {
          if (!item.capture || !item.hasConstraints) {
            return;
          }
        }

        for (PendingCapture& item : pending) {
          const uint32_t width = item.constraints.bufferWidth;
          const uint32_t height = item.constraints.bufferHeight;
          if (width == 0 || height == 0) {
            std::println(stderr, "screencast: capture reported empty buffer size");
            finish(2, {});
            return;
          }

          auto stream = portal.pipewire.createStream(
              width, height, item.constraints, static_cast<uint32_t>(std::max(0, portal.config.screencast.maxFps)),
              item.capture->hasCursorMetadata()
          );
          if (!stream) {
            std::println(stderr, "screencast: unable to create PipeWire stream");
            finish(2, {});
            return;
          }
          std::weak_ptr<StartOperation> weak = shared_from_this();
          stream->onStateChanged = [weak] {
            if (auto operation = weak.lock()) {
              operation->scheduleReadinessCheck();
            }
          };

          // Clear constraintsCb before transfer to break the reference cycle
          // (callback may hold a weak_ptr whose closure captured other state).
          item.capture->constraintsCb = nullptr;

          const std::string sessionPath = session->path();
          Impl* portalPtr = &portal;
          if (!session->addStream(
                  portal.loop, portal.wayland, std::move(item.capture), std::move(stream), item.constraints,
                  item.selection, captureCursorMode,
                  static_cast<uint32_t>(std::max(0, portal.config.screencast.maxFps)), item.dynamicMode,
                  [portalPtr, sessionPath] {
                    const auto it = portalPtr->sessions.find(sessionPath);
                    if (it != portalPtr->sessions.end()) {
                      it->second->closeByBackend();
                    }
                  }
              )) {
            finish(2, {});
            return;
          }
        }

        pending.clear();
        completeStreams();
      }

      void scheduleReadinessCheck() {
        if (done || readinessTimer != 0) {
          return;
        }
        // Stream destruction must happen after the PipeWire state callback returns.
        std::weak_ptr<StartOperation> weak = shared_from_this();
        readinessTimer = portal.loop.addTimer(0, [weak] {
          if (auto operation = weak.lock()) {
            operation->readinessTimer = 0;
            operation->completeStreams();
          }
        });
      }

      void completeStreams() {
        if (done) {
          return;
        }
        if (session->streamsFailed()) {
          finish(2, {});
          return;
        }
        if (!session->streamsReady()) {
          return;
        }
        portal.reportActive();
        finish(0, buildResults());
      }

      PortalResults buildResults() {
        PortalResults results;
        std::vector<StreamTuple> streams;
        for (const Session::StreamResult& stream : session->streamResults()) {
          PortalResults properties;
          properties.emplace("size", sdbus::Variant{sdbus::Struct<int32_t, int32_t>{stream.width, stream.height}});
          properties.emplace("source_type", sdbus::Variant{stream.sourceType});
          if (stream.sourceType == kSourceMonitor) {
            properties.emplace("position", sdbus::Variant{sdbus::Struct<int32_t, int32_t>{stream.x, stream.y}});
          }
          if (!stream.mappingId.empty()) {
            properties.emplace("mapping_id", sdbus::Variant{stream.mappingId});
          }
          streams.emplace_back(stream.nodeId, std::move(properties));
        }
        results.emplace("streams", sdbus::Variant{streams});

        // Restore data records whole outputs, so a region share is never persisted: restoring it would share
        // the full output.
        const bool hasRegion = std::ranges::any_of(session->selections(), [](const Session::Selection& selection) {
          return selection.region.has_value();
        });
        if (session->persistMode() > 0 && !hasRegion) {
          const std::string token = makeUuid();
          results.emplace("persist_mode", sdbus::Variant{session->persistMode()});
          results.emplace("restore_data", session->restoreDataVariant(token));
        }
        if (session->hasDynamicStreams()) {
          if (const auto mode = session->dynamicMode()) {
            portal.rememberDynamicGrant(session->appId(), *mode);
          }
        }

        return results;
      }
    };

    std::set<std::shared_ptr<StartOperation>> inflight;

    void rememberDynamicGrant(const std::string& appId, Session::DynamicMode mode) {
      if (appId.empty() || mode == Session::DynamicMode::Static) {
        return;
      }
      dynamicGrants[appId] = DynamicGrant{screenCastCommand.serial, mode, std::chrono::steady_clock::now()};
    }

    std::optional<Session::DynamicMode> recentDynamicMode(const std::string& appId) {
      const auto grant = dynamicGrants.find(appId);
      if (grant == dynamicGrants.end()) {
        return std::nullopt;
      }
      const auto now = std::chrono::steady_clock::now();
      if (grant->second.serial != screenCastCommand.serial || now - grant->second.createdAt > kDynamicGrantLifetime) {
        dynamicGrants.erase(grant);
        return std::nullopt;
      }
      return grant->second.mode;
    }

    std::optional<Session::Selection> targetForMode(Session::DynamicMode mode) const {
      if (mode == Session::DynamicMode::Manual) {
        return manualTarget;
      }
      if (mode == Session::DynamicMode::FollowWindow && focusedWindow) {
        if (const ToplevelInfo* toplevel = findToplevelByIdentifier(wayland, *focusedWindow)) {
          return selectionForToplevel(*toplevel);
        }
      }
      if (mode == Session::DynamicMode::FollowOutput && focusedOutput) {
        if (const OutputInfo* output = findOutput(wayland, *focusedOutput)) {
          return selectionForOutput(*output);
        }
      }
      return std::nullopt;
    }

    void setScreenCastCommand(const ScreenCastCommand& command) {
      if (command.serial <= screenCastCommand.serial) {
        return;
      }
      screenCastCommand = command;

      Session::DynamicMode mode = Session::DynamicMode::Manual;
      std::optional<Session::Selection> selection;
      if (command.kind == ScreenCastCommand::Kind::Window) {
        if (const ToplevelInfo* toplevel = findToplevelByIdentifier(wayland, command.value)) {
          selection = selectionForToplevel(*toplevel);
        }
        manualTarget = selection;
      } else if (command.kind == ScreenCastCommand::Kind::Output) {
        if (const OutputInfo* output = findOutput(wayland, command.value)) {
          selection = selectionForOutput(*output);
        }
        manualTarget = selection;
      } else if (command.kind == ScreenCastCommand::Kind::FollowWindow) {
        mode = Session::DynamicMode::FollowWindow;
        selection = targetForMode(mode);
      } else if (command.kind == ScreenCastCommand::Kind::FollowOutput) {
        mode = Session::DynamicMode::FollowOutput;
        selection = targetForMode(mode);
      } else if (command.kind == ScreenCastCommand::Kind::Clear) {
        manualTarget.reset();
      } else if (command.kind == ScreenCastCommand::Kind::FollowStop) {
        for (const auto& [path, session] : sessions) {
          (void)path;
          const auto currentMode = session->dynamicMode();
          if (currentMode == Session::DynamicMode::FollowWindow || currentMode == Session::DynamicMode::FollowOutput) {
            manualTarget = targetForMode(*currentMode);
            break;
          }
        }
      }

      for (const auto& [path, session] : sessions) {
        (void)path;
        if (command.kind == ScreenCastCommand::Kind::FollowStop) {
          session->setDynamicMode(Session::DynamicMode::Manual);
          if (session->hasDynamicStreams()) {
            rememberDynamicGrant(session->appId(), Session::DynamicMode::Manual);
          }
          continue;
        }
        session->setDynamicMode(mode);
        session->setDynamicTarget(selection);
        if (selection && session->hasDynamicStreams()) {
          rememberDynamicGrant(session->appId(), mode);
        }
      }
      const auto operations = inflight;
      for (const auto& operation : operations) {
        operation->screenCastCommandChanged(command);
      }
    }

    void setFocusedWindow(const std::optional<std::string>& identifier) {
      if (focusedWindow == identifier) {
        return;
      }
      focusedWindow = identifier;
      const auto target = targetForMode(Session::DynamicMode::FollowWindow);
      for (const auto& [path, session] : sessions) {
        (void)path;
        session->setFollowTarget(Session::DynamicMode::FollowWindow, target);
      }
      const auto operations = inflight;
      for (const auto& operation : operations) {
        operation->followTargetChanged(Session::DynamicMode::FollowWindow, target);
      }
    }

    void setFocusedOutput(const std::optional<std::string>& output) {
      if (focusedOutput == output) {
        return;
      }
      focusedOutput = output;
      const auto target = targetForMode(Session::DynamicMode::FollowOutput);
      for (const auto& [path, session] : sessions) {
        (void)path;
        session->setFollowTarget(Session::DynamicMode::FollowOutput, target);
      }
      const auto operations = inflight;
      for (const auto& operation : operations) {
        operation->followTargetChanged(Session::DynamicMode::FollowOutput, target);
      }
    }

    void start(PortalResponse&& result, const std::string& handle, const std::string& sessionPath) {
      const auto sessionIt = sessions.find(sessionPath);
      if (sessionIt == sessions.end() || sessionIt->second->closed()) {
        auto request = std::make_shared<Request>(connection, frontend, handle, [] {});
        result.returnResults(uint32_t{2}, PortalResults{});
        loop.addTimer(0, [request = std::move(request)] mutable { request.reset(); });
        return;
      }

      auto op = std::make_shared<StartOperation>(*this, std::move(result), sessionIt->second);
      inflight.insert(op);
      op->start(handle);
    }
  };

  ScreenCastPortal::ScreenCastPortal(
      Loop& loop, sdbus::IConnection& connection, sdbus::IObject& object, const Config& config, WaylandContext& wayland,
      PipeWireContext& pipewire
  )
      : m_impl(std::make_unique<Impl>(loop, connection, object, config, wayland, pipewire)) {}

  ScreenCastPortal::~ScreenCastPortal() = default;

  void ScreenCastPortal::onConfigChanged(const Config&, const Config& newCfg) { m_impl->config = newCfg; }

  void ScreenCastPortal::onScreenCastCommand(const ScreenCastCommand& command) {
    m_impl->setScreenCastCommand(command);
  }

  void ScreenCastPortal::onFocusedWindowChanged(const std::optional<std::string>& identifier) {
    m_impl->setFocusedWindow(identifier);
  }

  void ScreenCastPortal::onFocusedOutputChanged(const std::optional<std::string>& output) {
    m_impl->setFocusedOutput(output);
  }

  void ScreenCastPortal::setActiveChangedHandler(std::function<void(bool)> handler) {
    m_impl->activeChangedHandler = std::move(handler);
    m_impl->reportActive(true);
  }

} // namespace xdpu
