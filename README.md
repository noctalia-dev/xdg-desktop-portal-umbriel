> [!IMPORTANT]
> **The Umbriel portal has moved to [Pollen](https://github.com/noctalia-dev/pollen/tree/main/portal).** This repository no longer receives changes and will be archived. Existing releases stay available and keep working. Report bugs and share ideas in [Pollen Discussions](https://github.com/noctalia-dev/pollen/discussions). [Read the announcement](https://github.com/noctalia-dev/pollen/discussions/16).

# xdg-desktop-portal-umbriel

An [xdg-desktop-portal](https://github.com/flatpak/xdg-desktop-portal) backend for the [Umbriel](https://github.com/noctalia-dev/umbriel) compositor.

## Supported interfaces

- `org.freedesktop.impl.portal.GlobalShortcuts` (version 2 when the shortcut editor is installed)
- `org.freedesktop.impl.portal.Clipboard` (for InputCapture sessions)
- `org.freedesktop.impl.portal.InputCapture` (version 2)
- `org.freedesktop.impl.portal.RemoteDesktop` (version 2, draft — pending compositor consent design)
- `org.freedesktop.impl.portal.ScreenCast`
- `org.freedesktop.impl.portal.Screenshot`
- `org.freedesktop.impl.portal.Inhibit`

## Global shortcuts

The GlobalShortcuts backend supports keyboard shortcut registration, listing, activation and release signals, and notifications when bindings change. Applications use [org.freedesktop.portal.GlobalShortcuts](https://flatpak.github.io/xdg-desktop-portal/docs/doc-org.freedesktop.portal.GlobalShortcuts.html) through `xdg-desktop-portal`. With the graphical editor installed, the backend supports version 2 `ConfigureShortcuts`. An editor opens after approval of newly registered unassigned shortcuts. Run `umbriel global-shortcuts-configure` to manage approved shortcuts grouped by application. Review proposed changes in the compositor before they are saved.

Requires an Umbriel build providing version 1 of `umbriel_global_shortcuts_manager_v1`. The graphical editor additionally requires the `global-shortcuts-configure` and `global-shortcuts-edit` IPC commands. This private bridge version is independent of the D-Bus interface version. On compositor builds without this bridge, GlobalShortcuts requests fail while the other portal interfaces remain available.

Umbriel asks for physical approval before registering new shortcut IDs. Review the application label, shortcut IDs, descriptions, and candidate chords; the application label is unverified. Press Enter on a physical keyboard to advance through review pages, then press Enter again on the final page to approve and remember the request. Another non-modifier physical key or a pointer click cancels. Virtual keyboards and emulated input cannot approve. Each session allows one bind attempt, so retry with a new session after cancellation or failure.

For overrides that take precedence over the graphical editor, use **Umbriel's configuration file**:

```toml
[global_shortcuts."org.example.App"]
"push-to-talk" = "Mod+Shift+M"
"toggle-overlay" = ""
```

Use the exact application and shortcut IDs from `umbriel global-shortcuts --json`. An empty value disables a shortcut. Overrides take priority over remembered and application-preferred triggers; removing an override restores the remembered preference. New shortcut IDs still require approval. Plain or Shift-only printable preferred triggers are left unassigned; explicit overrides can assign them. Mouse buttons, wheel events, modifier-only chords, and multi-chord sequences are unsupported.

Configured keybinds in the default submap, Ctrl+Alt+Escape, and VT-switch chords remain reserved. Other live shortcut conflicts follow registration order. Disabled, unassigned, and conflicting shortcuts are omitted from bound results. Shortcuts respect the focused application's shortcut inhibition and pause during input capture, locking, confirmation panels, active submaps, and session inactivity. Configuration reloads update affected bindings and stop held activations whose binding changed.

Approval records and preferences belong to Umbriel, in `$XDG_STATE_HOME/umbriel/global-shortcuts.json`. The backend keeps only opaque credentials keyed by application in `$XDG_STATE_HOME/xdg-desktop-portal-umbriel/global-shortcuts-credentials.json`, using an owned 0700 directory and atomic 0600 file updates. Both paths default under `~/.local/state`. Credentials stay out of portal replies, IPC listings, and logs. Missing or revoked credentials require fresh approval; failure to save a replacement fails the request and closes its new registration.

Inspect shortcuts and revoke remembered approval with:

```sh
umbriel global-shortcuts --json
umbriel global-shortcuts-revoke org.example.App
umbriel global-shortcuts-revoke all
```

Revocation closes matching live sessions and cancels pending review. Later requests require fresh approval. TOML overrides remain in place.

## Input capture

InputCapture version 2 supports keyboard and pointer capture for input-sharing applications. The application creates a session with `CreateSession2()`, requests permission with `Start()`, connects to EIS, obtains logical output zones, sets screen-edge barriers, and enables the session. Crossing an accepted barrier starts capture. Umbriel sends captured input directly to the application through EI while suppressing local delivery of the captured capabilities.

| Feature                                         | Support                                                                     |
| ----------------------------------------------- | --------------------------------------------------------------------------- |
| Keyboard                                        | Supported, capability `1`, including keymaps and modifiers                  |
| Pointer                                         | Supported, capability `2`, including motion, buttons, and scrolling         |
| Keyboard and pointer together                   | Supported, capability mask `3`                                              |
| Logical output zones and exterior edge barriers | Supported, including negative coordinates and mixed output scales           |
| Permission approval                             | Required unless a valid remembered grant is restored                        |
| Permission persistence and restore tokens       | Supported, with explicit consent for application-lifetime or durable grants |
| Clipboard sharing                               | Supported through `org.freedesktop.portal.Clipboard`, see below             |
| Touchscreen, tablet, and gesture capture        | Unsupported                                                                 |
| RemoteDesktop input injection                   | Supported via `org.freedesktop.impl.portal.RemoteDesktop`                   |

Permission is enforced by Umbriel. Press Enter on a physical keyboard to allow one capture session. When the application requests persistence, physical **R** remembers approval for the lifetime shown: while the application runs, or until revoked. Another non-modifier key or a pointer click denies it. The displayed application label is a claim rather than a verified identity. Restore tokens work for any compatible application, including empty application identifiers; names alone never restore access. Press **Ctrl+Alt+Escape** on a physical keyboard to stop active capture and restore local control. Session close, application or portal failure, locking, and session deactivation also stop capture.

A matching Umbriel build providing version 2 of `umbriel_input_capture_manager_v1` is required; clipboard sharing needs version 3, and sessions start without the clipboard on version 2. This private bridge version is independent of the public InputCapture API version. The backend accepts control calls only from the desktop portal frontend's current D-Bus owner; applications should use `org.freedesktop.portal.InputCapture` through `xdg-desktop-portal`.

The application must request persistence and retain its portal restore token. Expired, revoked, malformed, or expanded grants require fresh physical approval. Manage remembered grants with `umbriel input-capture-permissions` and `umbriel input-capture-revoke <id>` or `umbriel input-capture-revoke all`. Durable credentials remain in the compositor's private state store; permission listings do not expose them.

A session that calls `RequestClipboard()` between `CreateSession2()` and `Start()` also asks the user for the clipboard. The clipboard is a separate capability of the grant: Umbriel's prompt names it, and a grant remembered for input alone asks again instead of sharing it. `Start()` reports the result as `clipboard_enabled`. The backend reads and sets the seat's regular clipboard through `ext-data-control-v1`, so the compositor must offer that global. The frontend limits `SetSelection()` and `SelectionRead()` to times when capture is active. Selection changes reach the session as `SelectionOwnerChanged`. When the session closes, a selection it still owns is dropped.

## Inhibit

The Inhibit backend supports best-effort inhibition of suspend and idle behavior. Applications use [org.freedesktop.portal.Inhibit](https://flatpak.github.io/xdg-desktop-portal/docs/doc-org.freedesktop.portal.Inhibit.html) through `xdg-desktop-portal`.

| Inhibition     | Support     | Implementation                                                |
| -------------- | ----------- | --------------------------------------------------------------|
| Suspend        | Supported   | Uses a `sleep` inhibitor lock through `org.freedesktop.login1`|
| Idle           | Supported   | Uses a logind `idle` lock and `org.freedesktop.ScreenSaver.Inhibit` (falls back to screensaver-only if logind fails) |
| Logout         | Unsupported | Ignored when combined with a supported inhibition             |
| User switching | Unsupported | Ignored when combined with a supported inhibition             |

Requests containing at least one supported inhibition are handled on a best-effort basis. Unsupported Logout and User Switch flags are ignored when a supported flag is also requested. Requests containing no supported flags are rejected rather than succeeding without providing any inhibition.

Inhibitor resources are held for the lifetime of their associated portal request and released when the request is closed. When both Suspend and Idle are requested, the backend acquires a single `sleep:idle` lock from `org.freedesktop.login1` and asynchronously calls `org.freedesktop.ScreenSaver.Inhibit`. If `logind` fails for a request that includes Idle, it falls back synchronously to the screensaver service; if the screensaver service fails when `logind` succeeded, the `logind` lock remains active. If the screensaver service restarts, active idle inhibitions are automatically re-inhibited on the new owner without affecting `logind` locks.

The backend also supports `CreateMonitor` for monitoring screensaver state. Monitor sessions receive `StateChanged` signals with `session-state` set to running and, when available, `screensaver-active`. If `GetActive` fails, the last `ActiveChanged` value is used. Cached screensaver state is cleared if the screensaver service restarts. Subsequent screensaver state changes are forwarded to active monitor sessions.

Logout inhibition, user-switch inhibition, and logout-related session transitions are not implemented.

## Building

Requires Meson >= 1.3 and a C++23 compiler.

### Dependencies

- sdbus-c++ >= 2.0
- libpipewire-0.3
- wayland-client
- wayland-protocols >= 1.39
- libdrm
- gbm
- cairo
- tomlplusplus
- For the share picker (`-Dpicker=false` omits it): EGL, GLESv2, wayland-egl, freetype2, fontconfig, cairo-ft, pango (>= 1.50), harfbuzz, xkbcommon, glib-2.0, nlohmann_json, and the `stb/stb_image_resize2.h` header
- libei >= 1.3 (pkg-config `libeis-1.0` for the daemon RemoteDesktop EIS backend, `libei-1.0` for tests)
- xkbcommon

Pass `-Dtests=false` to Meson to omit test helpers and the test-only `libei-1.0` dependency. The Nix package includes `libei` for the daemon RemoteDesktop EIS backend and integration checks.

### With just

```sh
just configure
just build
```

Modes: `debug` (default), `release`, `asan`.

```sh
just build release
just install        # release build + sudo meson install
just uninstall      # remove files installed by just install
```

Tests, lint, and formatting commands are in [CONTRIBUTING.md](CONTRIBUTING.md).

### Manual

```sh
meson setup build
meson compile -C build
sudo meson install -C build
```

### Nix

```sh
nix build
```

A dev shell is also available via `nix develop`.

## Share picker

The picker shows screen and window thumbnails in a responsive grid. Click a card and choose **Share**. For single-source screencasts that allow monitors, the picker preselects the configured `screencast.default_monitor` if available, otherwise Umbriel's focused screen (or the only screen if focus is unknown). Interactive screenshots ignore `default_monitor` and start from the focused screen. Requests that allow multiple sources start with nothing selected. Click cards across tabs or press Space on a focused card to toggle selection. Enter shares the selection and Escape cancels.

The picker draws with [noctalia-ui](https://github.com/noctalia-dev/noctalia), Noctalia's native Wayland and OpenGL ES toolkit, copied into `lib/`. It asks Umbriel for server-side decorations, so Umbriel owns the title bar, border, and corner clipping. Colors and corner radius follow Umbriel's live `[colors]` and `appearance.corner_radius` over its IPC socket; without the socket the picker uses Noctalia's default dark palette. The glyph font is installed to `share/xdg-desktop-portal-umbriel/assets`; `UMBRIEL_PICKER_ASSETS_DIR` overrides the location, for example `lib/assets` when running from the build tree.

Screen and window previews are snapshots taken as cards become visible using the same Wayland image capture protocols as screencasting. Hidden tabs and offscreen cards are deferred: captures start when a card is scrolled or switched into view, and each finished thumbnail is handed to the UI on the main loop. Each capture session is destroyed and its cleanup acknowledged before the worker goes idle. Snapshots load asynchronously, remain in memory, and are discarded when the picker closes. Sources without a supported preview remain selectable with a placeholder. Window capture requires Umbriel's fix for output membership and frame pacing across the desktop and capture scenes. Older compositor builds can leave applications waiting for frame callbacks after a window capture ends.

## Configuration

The config file lives at `$XDG_CONFIG_HOME/xdg-desktop-portal-umbriel/config.toml` (or the system-installed default).

```toml
[screencast]
chooser_cmd = "/usr/local/libexec/umbriel-share-picker"
max_fps = 0
default_monitor = ""

[screenshot]
cmd = ""
color_pick_cmd = ""
```

`default_monitor` takes a Wayland output name (such as `"DP-1"`) or a priority list (such as `["DP-2", "DP-4"]`). The first connected output in the list gets `"default": true` in the chooser JSON. `"focused"` still reports compositor focus. An empty string disables the preference. Changes apply the next time the picker opens.

To skip the picker, set `chooser_cmd` to a shell command (run via `sh -c`) that returns a fixed selection:

```toml
[screencast]
chooser_cmd = "echo '{\"selections\":[{\"kind\":\"monitor\",\"output\":\"DP-1\"}]}'"
```

**Warning:** This command selects the entire monitor without prompting, even for window-only requests. It also replaces the picker for interactive screenshots when `screenshot.cmd` is empty. If `DP-1` is disconnected, the screencast request is cancelled.

## Screencast cursor modes

Applications can request hidden, embedded, or metadata cursors for a screencast. Metadata cursors are published through PipeWire when version 1.4.8 or newer is available. If cursor metadata is unavailable, the cursor remains hidden so that a metadata request never burns it into the captured pixels.

## Changeable screencast targets

A share with exactly one selected screen or window can be made changeable by enabling **Allow changing the source with Umbriel actions** in the share picker. Other shares are fixed to the source the user picked, so several shares from one application, such as separate OBS sources, each keep their own screen or window and are not moved by Umbriel actions. The selected source starts sharing immediately. Shares containing several selected sources are always fixed because one target action cannot unambiguously identify which stream to replace.

All changeable shares follow one Umbriel target. A custom `chooser_cmd` opts in by adding `"dynamic": true` next to `"selections"` in its output; without it the share is fixed.

The first set or follow action while a changeable share is active opens a confirmation panel in Umbriel. Dismissing the panel cancels that action and asks again the next time. After confirmation, later target changes are immediate until the share ends. This protection can be disabled with Umbriel's `screencast.disable_dynamic_confirmation` setting. Following lasts only for the active portal session. Window following can expose any application you focus, so use it only when every window you may visit is safe to share.

Configure any of these Umbriel actions as keybinds or event actions:

- `screencast-set-window` selects the focused window and switches to manual mode.
- `screencast-set-window <window-id>` selects a window by its IPC identifier and switches to manual mode.
- `screencast-set-output` selects the focused output and switches to manual mode.
- `screencast-set-output <output>` selects a named output and switches to manual mode.
- `screencast-follow-window` follows the focused window.
- `screencast-follow-output` follows the focused output.
- `screencast-follow-stop` stops following while keeping the current target.
- `screencast-clear` stops following and pauses the stream.

Selecting another target replaces only the Wayland capture source. The PipeWire node remains the same, so applications keep the original share without opening another chooser. Window and output targets are interchangeable on that stream. Applications can restore the selected source without reopening the chooser; restore data records whether the share was changeable, and restore data written before this choice existed restores a fixed share. A new session from the same application started within two seconds of a changeable share being granted or retargeted reuses its mode and target, including when that short-lived request closes during handoff. The grant is invalidated when the target changes or clears. Any other request, including a second concurrent share from the same application, opens the picker.

## GlobalShortcuts verification

The integration checks live in the Umbriel repository. They use private D-Bus, config, data, and state directories, an isolated headless compositor, and backend-boundary input devices. They require `jq`, `dbus-daemon`, `dbus-send`, and an `xdg-desktop-portal` executable with `xdg-permission-store` beside it. The frontend used for verification was version 1.22.1.

With both debug builds configured with tests enabled and Umbriel's harness clients available, run from this repository:

```sh
meson compile -C ../umbriel/build-debug umbriel harness-clients
meson compile -C build-debug
bash ../umbriel/tests/global_shortcuts.sh ../umbriel/build-debug
bash ../umbriel/tests/global_shortcuts_portal.sh ../umbriel/build-debug build-debug /path/to/xdg-desktop-portal
```

The first check covers the private bridge's approval flow, including pagination, cancellation, virtual input rejection, and capture handoff. The second uses the real portal frontend and backend: version 1 properties, session creation, binding and listing, activation pairs, change snapshots, concurrent ownership and promotion, cancellation, peer and frontend failure, credential rotation across service and compositor restarts, failed cache writes, revocation, and fresh approval after a stale credential is rejected. A successful bind may return an empty list when another session owns the requested chord.

Both checks leave the host compositor and session services unchanged. Failed runs retain their private runtime directories and print the log path; set `UMBRIEL_SHORTCUTS_KEEP_LOGS=1` to retain successful runs too. For an additional visual check in a nested desktop, focus its window in the parent compositor before approving or exercising shortcuts.

## InputCapture verification

The receiver helper is built when Meson's `tests` option is enabled. The complete integration check lives in the Umbriel repository and uses a private D-Bus session, an isolated headless compositor, and backend-boundary input devices. It requires `dbus-daemon` and `dbus-send` from the `dbus` package, plus an `xdg-desktop-portal` frontend executable; the frontend path is supplied explicitly. The frontend used for verification was version 1.22.1. Persistence checks also start `xdg-permission-store` from that existing frontend package, with a private data directory.

After building both repositories with their harness clients, run from this repository:

```sh
bash ../umbriel/tests/input_capture.sh ../umbriel/build-debug ./build-debug /path/to/xdg-desktop-portal
```

The check exercises v2 session creation, physical approval and denial, unauthorized cancellation, key and pointer capture, local event suppression, held-input cleanup, emergency release, session locking, output changes, disconnects, and fresh permission requests. It leaves the host compositor and session services unchanged.

## License

MIT License. See [LICENSE](LICENSE) for details.

See [MAINTAINERS.md](MAINTAINERS.md) for trusted release signers and the signature policy.
