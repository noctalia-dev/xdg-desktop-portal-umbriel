#include "core/application_identity.h"
#include "core/files/resource_paths.h"
#include "core/input/key_chord.h"
#include "core/input/key_modifiers.h"
#include "core/input/key_symbols.h"
#include "core/input/keybind_matcher.h"
#include "core/log.h"
#include "core/ui_phase.h"
#include "defaults.h"
#include "picker/decoration.h"
#include "picker/main_loop.h"
#include "picker/theme.h"
#include "render/animation/animation_manager.h"
#include "render/gl_shared_context.h"
#include "render/render_context.h"
#include "render/scene/input_dispatcher.h"
#include "shortcuts/editor_ipc.h"
#include "ui/builders.h"
#include "ui/controls/button.h"
#include "ui/controls/input.h"
#include "ui/controls/keybind_recorder.h"
#include "ui/controls/label.h"
#include "ui/controls/scroll_view.h"
#include "ui/style.h"
#include "wayland/key_repeat_poll_source.h"
#include "wayland/toplevel_surface.h"
#include "wayland/wayland_connection.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <map>
#include <nlohmann/json.hpp>
#include <optional>
#include <print>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>
#include <xkbcommon/xkbcommon-keysyms.h>

using nlohmann::json;

namespace xdpu::shortcuts {
  namespace {
    volatile std::sig_atomic_t g_stop = 0;
    void stop(int) { g_stop = 1; }
    void plain(Label& label) { label.setUseMarkup(false); }
    std::string displayText(std::string value) {
      for (auto& c : value) {
        if (static_cast<unsigned char>(c) < 32 || c == 127) {
          c = ' ';
        }
      }
      return value;
    }
    std::optional<KeyChord> parseChord(const std::string& value) {
      try {
        return parseKeyChordSpec(value, true);
      } catch (const std::runtime_error&) {
        return std::nullopt;
      }
    }

    struct Row {
      std::string id;
      std::string description;
      std::string original;
      std::string value;
      std::string conflict;
      bool readOnly = false;
      bool manual = false;
      Button* mode = nullptr;
      Label* statusLabel = nullptr;
      Input* input = nullptr;
      KeybindRecorder* recorder = nullptr;
    };
    struct Application {
      std::string id;
      std::vector<Row> rows;
    };

    std::vector<Application> applications(const json& data, const json& filter) {
      const auto application = filter.value("application", std::string{});
      const auto ids = filter.value("ids", std::vector<std::string>{});
      std::vector<Application> result;
      for (const auto& app : data) {
        Application entry{.id = app.at("application").get<std::string>(), .rows = {}};
        if (!application.empty() && entry.id != application) {
          continue;
        }
        std::map<std::string, Row> rows;
        for (const auto& shortcut : app.at("shortcuts")) {
          const auto id = shortcut.at("id").get<std::string>();
          if (!ids.empty() && std::ranges::find(ids, id) == ids.end()) {
            continue;
          }
          const std::string chord =
              shortcut.at("candidate").is_string() ? shortcut.at("candidate").get<std::string>() : "";
          const bool readOnly = shortcut.at("pending").get<bool>() || shortcut.at("source") == "config";
          auto [it, inserted] = rows.try_emplace(
              id,
              Row{.id = id,
                  .description = shortcut.at("description").get<std::string>(),
                  .original = chord,
                  .value = chord,
                  .conflict = shortcut.at("conflict").get<std::string>(),
                  .readOnly = readOnly}
          );
          if (!inserted) {
            it->second.readOnly |= readOnly;
            if (it->second.value != chord) {
              it->second.conflict = "multiple assignments";
            }
          }
        }
        for (auto& [id, row] : rows) {
          entry.rows.push_back(std::move(row));
        }
        if (!entry.rows.empty()) {
          result.push_back(std::move(entry));
        }
      }
      return result;
    }

    std::string status(const Row& row) {
      if (row.readOnly) {
        return "Managed by configuration or awaiting approval";
      }
      if (row.value != row.original) {
        return !row.value.empty() && !parseChord(row.value) ? "Invalid chord" : "Pending review";
      }
      if (row.conflict == "none") {
        return "Assigned";
      }
      if (row.conflict == "reserved") {
        return "Reserved by compositor";
      }
      if (row.conflict == "in_use") {
        return "In use by another shortcut";
      }
      if (row.conflict == "unassigned") {
        return "Unassigned";
      }
      return row.conflict;
    }

    class Editor {
    public:
      Editor(
          std::vector<Application> apps, WaylandConnection& connection, RenderContext& renderer,
          AnimationManager& animations
      )
          : m_apps(std::move(apps)), m_renderer(renderer), m_animations(animations),
            m_surface(std::make_unique<ToplevelSurface>(connection)) {
        m_surface->setRenderContext(&renderer);
        m_surface->setAnimationManager(&animations);
        picker::requestServerSideDecoration(*m_surface, connection.extension<picker::DecorationManager>());
        m_surface->setClosedCallback([this] { m_done = true; });
        m_surface->setConfigureCallback([this](std::uint32_t, std::uint32_t) { m_surface->requestLayout(); });
        m_surface->setPrepareFrameCallback([this](bool, bool) { prepare(); });
        m_surface->setUpdateCallback([] {});
        m_dispatcher.setCursorShapeCallback([&connection](std::uint32_t serial, std::uint32_t shape) {
          connection.setCursorShape(serial, shape);
        });
        if (!m_surface->initialize(
                nullptr,
                {.width = 940,
                 .height = 640,
                 .minWidth = 700,
                 .minHeight = 400,
                 .title = "Global shortcuts",
                 .appId = "dev.noctalia.UmbrielShortcuts"}
            )) {
          throw std::runtime_error("Cannot create shortcut editor window");
        }
      }
      ~Editor() {
        m_dispatcher.setSceneRoot(nullptr);
        m_surface->setSceneRoot(nullptr);
        m_surface.reset();
      }
      bool done() const { return m_done; }
      void themeChanged(const picker::UmbrielTheme& theme) {
        if (picker::applyThemeGlobals(theme)) {
          m_rebuild = true;
        }
        m_surface->requestLayout();
      }
      void pointer(const PointerEvent& event) {
        if (event.surface != m_surface->wlSurface()) {
          return;
        }
        const auto x = static_cast<float>(event.sx);
        const auto y = static_cast<float>(event.sy);
        switch (event.type) {
        case PointerEvent::Type::Enter:
          m_dispatcher.pointerEnter(x, y, event.serial);
          break;
        case PointerEvent::Type::Leave:
          m_dispatcher.pointerLeave();
          break;
        case PointerEvent::Type::Motion:
          m_dispatcher.pointerMotion(x, y, event.serial);
          break;
        case PointerEvent::Type::Button:
          m_dispatcher.pointerButton(x, y, event.button, event.pressed, event.serial, event.time, event.touch);
          break;
        case PointerEvent::Type::Axis:
          m_dispatcher.pointerAxis(
              x, y, event.axis, event.axisSource, event.axisValue, event.axisDiscrete, event.axisValue120,
              event.axisLines, event.axisGestureSerial
          );
          break;
        }
        m_surface->requestUpdate();
      }
      void keyboard(const KeyboardEvent& event) {
        if (event.pressed && !event.repeat && KeySymbol::isEscape(event.sym)) {
          const bool recording = !m_apps.empty() && std::ranges::any_of(m_apps[m_selected].rows, [](const Row& row) {
            return row.recorder && row.recorder->isRecording();
          });
          if (!recording) {
            m_done = true;
            return;
          }
          m_dispatcher.setFocus(nullptr);
          m_surface->requestUpdate();
          return;
        }
        m_dispatcher.keyEvent(event.sym, event.utf32, event.modifiers, event.pressed, event.preedit);
        m_surface->requestUpdate();
      }

    private:
      bool dirty() const {
        return !m_apps.empty() && std::ranges::any_of(m_apps[m_selected].rows, [](const Row& row) {
          return !row.readOnly && row.value != row.original;
        });
      }
      void message(std::string text) {
        m_message = std::move(text);
        if (m_status) {
          m_status->setText(m_message);
        }
        m_surface->requestLayout();
      }
      void changed(Row& row) {
        if (row.statusLabel) {
          row.statusLabel->setText(status(row));
        }
        if (m_apply) {
          m_apply->setEnabled(dirty());
        }
        if (m_reset) {
          m_reset->setEnabled(dirty());
        }
      }
      void select(size_t index) {
        if (index == m_selected) {
          return;
        }
        if (dirty()) {
          message("Review or discard changes before switching applications.");
          return;
        }
        m_selected = index;
        m_message.clear();
        m_rebuild = true;
        m_surface->requestLayout();
      }
      void apply() {
        auto& app = m_apps[m_selected];
        std::vector<std::string> args{app.id};
        for (const auto& row : app.rows) {
          if (row.readOnly || row.value == row.original) {
            continue;
          }
          if (!row.value.empty() && !parseChord(row.value)) {
            message("Invalid chord for " + displayText(row.description));
            return;
          }
          args.push_back(row.id);
          args.push_back(row.value);
        }
        if (args.size() == 1) {
          return;
        }
        try {
          (void)request("global-shortcuts-edit", args);
          m_done = true;
        } catch (const std::exception& error) {
          message(error.what());
        }
      }
      void prepare() {
        if (m_surface->width() == 0 || m_surface->height() == 0 || !m_renderer.makeCurrent(m_surface->renderTarget())) {
          return;
        }
        UiPhaseScope phase(UiPhase::Layout);
        if (!m_root || m_rebuild) {
          build();
        }
        m_root->arrange(
            m_surface->renderTarget().renderer(),
            {.x = 0.0F,
             .y = 0.0F,
             .width = static_cast<float>(m_surface->width()),
             .height = static_cast<float>(m_surface->height())}
        );
      }
      void build() {
        m_rebuild = false;
        m_dispatcher.setSceneRoot(nullptr);
        m_surface->setSceneRoot(nullptr);
        for (auto& app : m_apps) {
          for (auto& row : app.rows) {
            row.input = nullptr;
            row.recorder = nullptr;
            row.mode = nullptr;
            row.statusLabel = nullptr;
          }
        }
        auto root = ui::column({.align = FlexAlign::Stretch, .fill = colorSpecFromRole(ColorRole::Surface)});
        root->setAnimationManager(&m_animations);
        root->addChild(
            ui::row(
                {.align = FlexAlign::Center, .gap = 16.0F, .paddingV = 20.0F, .paddingH = 24.0F},
                ui::glyph({.glyph = "keyboard", .glyphSize = 32.0F, .color = colorSpecFromRole(ColorRole::Primary)}),
                ui::column(
                    {.gap = 4.0F, .flexGrow = 1.0F},
                    ui::label(
                        {.text = "Global shortcuts", .fontSize = Style::fontSizeHeader, .fontWeight = FontWeight::Bold}
                    ),
                    ui::label(
                        {.text = "Assign keys to actions registered by your applications.",
                         .color = colorSpecFromRole(ColorRole::OnSurfaceVariant)}
                    )
                )
            )
        );
        root->addChild(ui::separator({}));
        auto body = ui::row({.align = FlexAlign::Stretch, .gap = 16.0F, .flexGrow = 1.0F});
        auto sidebar = ui::column(
            {.align = FlexAlign::Stretch,
             .gap = 10.0F,
             .padding = 16.0F,
             .fill = colorSpecFromRole(ColorRole::SurfaceContainer),
             .width = 230.0F}
        );
        sidebar->addChild(
            ui::label(
                {.text = "APPLICATIONS",
                 .fontSize = Style::fontSizeCaption,
                 .fontWeight = FontWeight::Bold,
                 .color = colorSpecFromRole(ColorRole::OnSurfaceVariant)}
            )
        );
        auto categories = ui::scrollView({.fillWidth = true, .flexGrow = 1.0F});
        categories->content()->setAlign(FlexAlign::Stretch);
        categories->content()->setGap(6.0F);
        for (size_t i = 0; i < m_apps.size(); ++i) {
          const auto& app = m_apps[i];
          categories->content()->addChild(
              ui::button(
                  {.text = displayText(app.id),
                   .contentAlign = ButtonContentAlign::Start,
                   .variant = i == m_selected ? ButtonVariant::Primary : ButtonVariant::Ghost,
                   .onClick = [this, i] { select(i); }}
              )
          );
        }
        sidebar->addChild(std::move(categories));
        body->addChild(std::move(sidebar));
        auto page = ui::column(
            {.align = FlexAlign::Stretch, .gap = 12.0F, .paddingV = 16.0F, .paddingH = 12.0F, .flexGrow = 1.0F}
        );
        if (m_apps.empty()) {
          page->addChild(
              ui::label(
                  {.text = "No registered shortcuts", .fontSize = Style::fontSizeHeader, .fontWeight = FontWeight::Bold}
              )
          );
          page->addChild(
              ui::label(
                  {.text = "Open an application that supports global shortcuts and approve its request.",
                   .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
                   .maxLines = 3}
              )
          );
        } else {
          auto& app = m_apps[m_selected];
          page->addChild(
              ui::label(
                  {.text = displayText(app.id),
                   .fontSize = Style::fontSizeHeader,
                   .fontWeight = FontWeight::Bold,
                   .maxLines = 1,
                   .ellipsize = TextEllipsize::End,
                   .configure = plain}
              )
          );
          page->addChild(
              ui::label(
                  {.text = "Click to record a shortcut. Use Type to enter one manually.",
                   .fontSize = Style::fontSizeCaption,
                   .color = colorSpecFromRole(ColorRole::OnSurfaceVariant)}
              )
          );
          auto list =
              ui::scrollView({.viewportPaddingH = 4.0F, .viewportPaddingV = 4.0F, .fillWidth = true, .flexGrow = 1.0F});
          list->content()->setAlign(FlexAlign::Stretch);
          list->content()->setGap(12.0F);
          for (auto& row : app.rows) {
            auto card = ui::column(
                {.align = FlexAlign::Stretch,
                 .gap = 8.0F,
                 .padding = 14.0F,
                 .fill = colorSpecFromRole(ColorRole::SurfaceContainer),
                 .radius = Style::scaledRadiusLg()}
            );
            card->addChild(
                ui::label(
                    {.text = displayText(row.description.empty() ? row.id : row.description),
                     .fontWeight = FontWeight::Bold,
                     .maxLines = 2,
                     .ellipsize = TextEllipsize::End,
                     .configure = plain}
                )
            );
            card->addChild(
                ui::label(
                    {.text = displayText(row.id),
                     .fontSize = Style::fontSizeCaption,
                     .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
                     .maxLines = 1,
                     .ellipsize = TextEllipsize::End,
                     .configure = plain}
                )
            );
            card->addChild(
                ui::row(
                    {.align = FlexAlign::Center, .gap = 8.0F},
                    ui::keybindRecorder(
                        {.out = &row.recorder,
                         .chord = parseChord(row.value),
                         .enabled = !row.readOnly,
                         .unsetPlaceholder = "Record shortcut",
                         .recordingPlaceholder = "Press keys…",
                         .modifierPolicy = ModifierPolicy::Optional,
                         .flexGrow = 1.0F,
                         .visible = !row.manual,
                         .participatesInLayout = !row.manual,
                         .onCommit =
                             [this, &row](KeyChord chord) {
                               row.value = keyChordToString(chord);
                               row.input->setValue(row.value);
                               changed(row);
                             },
                         .onReject = [this](
                                         KeybindRejection
                                     ) { message("Choose a valid key combination, or type it manually."); },
                         .configure = [](KeybindRecorder& recorder) { recorder.setAllowSuper(true); }}
                    ),
                    ui::input(
                        {.out = &row.input,
                         .value = row.value,
                         .placeholder = "Type chord…",
                         .enabled = !row.readOnly,
                         .flexGrow = 1.0F,
                         .visible = row.manual,
                         .participatesInLayout = row.manual,
                         .onChange =
                             [this, &row](const std::string& value) {
                               row.value = value;
                               row.recorder->setChord(parseChord(value));
                               changed(row);
                             }}
                    ),
                    ui::button(
                        {.out = &row.mode,
                         .text = row.manual ? "Record" : "Type",
                         .enabled = !row.readOnly,
                         .variant = ButtonVariant::Ghost,
                         .onClick =
                             [this, &row] {
                               row.manual = !row.manual;
                               row.recorder->setVisible(!row.manual);
                               row.recorder->setParticipatesInLayout(!row.manual);
                               row.input->setVisible(row.manual);
                               row.input->setParticipatesInLayout(row.manual);
                               row.mode->setText(row.manual ? "Record" : "Type");
                               m_surface->requestLayout();
                             }}
                    ),
                    ui::button(
                        {.text = "Clear",
                         .enabled = !row.readOnly,
                         .variant = ButtonVariant::Default,
                         .onClick = [this, &row] {
                           row.value.clear();
                           row.input->setValue("");
                           row.recorder->setChord(std::nullopt);
                           changed(row);
                         }}
                    )
                )
            );
            card->addChild(
                ui::label(
                    {.out = &row.statusLabel,
                     .text = status(row),
                     .fontSize = Style::fontSizeCaption,
                     .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
                     .configure = plain}
                )
            );
            list->content()->addChild(std::move(card));
          }
          page->addChild(std::move(list));
        }
        body->addChild(std::move(page));
        root->addChild(std::move(body));
        root->addChild(ui::separator({}));
        root->addChild(
            ui::column(
                {.align = FlexAlign::Stretch, .gap = 8.0F, .paddingV = 14.0F, .paddingH = 24.0F},
                ui::label(
                    {.out = &m_status,
                     .text = m_message.empty() ? "Umbriel will show a final confirmation before saving changes."
                                               : m_message,
                     .fontSize = Style::fontSizeCaption,
                     .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
                     .maxLines = 2,
                     .configure = plain}
                ),
                ui::row(
                    {.align = FlexAlign::Center, .gap = 10.0F}, ui::spacer(),
                    ui::button(
                        {.out = &m_reset,
                         .text = "Discard changes",
                         .enabled = dirty(),
                         .variant = ButtonVariant::Default,
                         .onClick =
                             [this] {
                               for (auto& row : m_apps[m_selected].rows) {
                                 row.value = row.original;
                               }
                               m_rebuild = true;
                               m_message.clear();
                               m_surface->requestLayout();
                             }}
                    ),
                    ui::button(
                        {.text = "Close", .variant = ButtonVariant::Default, .onClick = [this] { m_done = true; }}
                    ),
                    ui::button(
                        {.out = &m_apply,
                         .text = "Review & apply",
                         .enabled = dirty(),
                         .variant = ButtonVariant::Primary,
                         .onClick = [this] { apply(); }}
                    )
                )
            )
        );
        m_root = std::move(root);
        m_surface->setSceneRoot(m_root.get());
        m_dispatcher.setSceneRoot(m_root.get());
      }
      std::vector<Application> m_apps;
      RenderContext& m_renderer;
      AnimationManager& m_animations;
      std::unique_ptr<ToplevelSurface> m_surface;
      InputDispatcher m_dispatcher;
      std::unique_ptr<Node> m_root;
      Button* m_apply = nullptr;
      Button* m_reset = nullptr;
      Label* m_status = nullptr;
      std::string m_message;
      size_t m_selected = 0;
      bool m_done = false;
      bool m_rebuild = true;
    };

    void initializeKeys() {
      KeybindMatcher::setMatcher(KeybindAction::Cancel, [](std::uint32_t sym, std::uint32_t mods) {
        return sym == XKB_KEY_Escape && mods == 0;
      });
      KeybindMatcher::setMatcher(KeybindAction::TabNext, [](std::uint32_t sym, std::uint32_t mods) {
        return sym == XKB_KEY_Tab && mods == 0;
      });
      KeybindMatcher::setMatcher(KeybindAction::TabPrevious, [](std::uint32_t sym, std::uint32_t mods) {
        return KeySymbol::isTab(sym) && mods == KeyMod::Shift;
      });
      KeybindMatcher::setMatcher(KeybindAction::Validate, [](std::uint32_t sym, std::uint32_t mods) {
        return mods == 0 && KeySymbol::isEnterOrSpace(sym);
      });
    }

    void run(const json& filter) {
      auto apps = applications(request("global-shortcuts"), filter);
      setApplicationIdentity({.name = "umbriel-global-shortcuts-editor", .envPrefix = "UMBRIEL_PICKER"});
      initLogLevelFromEnvironment();
      const char* configured = std::getenv("UMBRIEL_PICKER_ASSETS_DIR");
      const std::filesystem::path assets = configured && *configured ? configured : XDPU_PICKER_ASSETS_DIR;
      paths::setAssetRoots({.application = assets, .library = assets});
      initializeKeys();
      WaylandConnection connection;
      if (!connection.connect()) {
        throw std::runtime_error("Cannot connect to Wayland");
      }
      GlSharedContext graphics;
      graphics.initialize(connection.display());
      RenderContext renderer;
      renderer.initialize(graphics);
      AnimationManager animations;
      picker::ThemeSubscription theme;
      picker::applyThemeGlobals(theme.waitForInitial(std::chrono::milliseconds(250)));
      {
        Editor editor(std::move(apps), connection, renderer, animations);
        connection.setPointerEventCallback([&](const PointerEvent& event) { editor.pointer(event); });
        connection.setKeyboardEventCallback([&](const KeyboardEvent& event) { editor.keyboard(event); });
        theme.setHandler([&](const picker::UmbrielTheme& next) { editor.themeChanged(next); });
        picker::DeferredCallPollSource deferred;
        picker::TimerPollSource timers;
        KeyRepeatPollSource repeat(connection);
        picker::MainLoop loop(connection, {&deferred, &timers, &repeat, &theme}, [&] {
          return !editor.done() && g_stop == 0;
        });
        loop.run();
        connection.setPointerEventCallback({});
        connection.setKeyboardEventCallback({});
        theme.setHandler({});
      }
      renderer.cleanup();
      graphics.cleanup();
    }
  } // namespace
} // namespace xdpu::shortcuts

int main(int argc, char** argv) {
  try {
    json filter = json::object();
    if (argc == 2 && std::string_view(argv[1]) == "--portal") {
      std::cin >> filter;
    } else if (argc != 1) {
      throw std::runtime_error("usage: umbriel-global-shortcuts-editor");
    }
    std::signal(SIGTERM, xdpu::shortcuts::stop);
    std::signal(SIGINT, xdpu::shortcuts::stop);
    xdpu::shortcuts::run(filter);
  } catch (const std::exception& error) {
    std::println(stderr, "umbriel-global-shortcuts-editor: {}", error.what());
    return EXIT_FAILURE;
  }
  return EXIT_SUCCESS;
}
