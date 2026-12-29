# Contributing

xdg-desktop-portal-umbriel shares its conventions with [Umbriel](https://github.com/noctalia-dev/umbriel/blob/main/CONTRIBUTING.md): same code style, clang-format and clang-tidy configuration, contribution rules, and commit format. If in doubt, match what Umbriel does.

## Development Commands

The README covers routine builds and installation. Contributor checks use:

| Command                 | Purpose                                                                                      |
| ----------------------- | -------------------------------------------------------------------------------------------- |
| `just configure <mode>` | Create or reconfigure a build directory and symlink `compile_commands.json` to it            |
| `just test`             | Build and run the Meson test suite                                                           |
| `just lint [file ...]`  | Build, then run clang-tidy on `src` and `tests` or only the given files; warnings are errors |
| `just format`           | Format C++ sources and tests                                                                 |
| `just warnings`         | Optimized build of everything, tests included, with warnings as errors                       |

CI runs the format, build and test, and lint checks on Arch Linux with clang 23. `.clang-format` and `.clang-tidy` are copies of Umbriel's; change them in Umbriel first and copy them here.

Run `lefthook install` to install the pre-commit hook. It runs `just format` when C++ files are staged.

## Releases and signing

`VERSION` is the canonical build version and Meson reads it directly. The release tag must be `v` followed by that exact version. Release tags must be annotated OpenPGP-signed tags made by a maintainer in [MAINTAINERS.md](MAINTAINERS.md). Valid signing subkeys bound to a listed primary fingerprint are accepted. A signed commit with a lightweight tag does not satisfy this policy.

Merge the release workflow, verifier and signing policy into the default branch before releasing. After committing the intended version, create, verify and push the signed tag locally:

```sh
version=$(<VERSION)
git -c gpg.format=openpgp tag -s "v$version" -m "xdg-desktop-portal-umbriel v$version"
git verify-tag "v$version"
git push origin "v$version"
```

The verification job reads `MAINTAINERS.md`, `.github/release_keys/` and the verifier from the default branch, independently of the tagged source. It checks the signature, tag name, version and triggering commit before publication. The publication job checks out that verified commit and refuses a changed remote tag object before creating the GitHub release with generated notes. The workflow never creates or moves tags. The `gh release create --verify-tag` option checks tag existence; the separate verification job checks the OpenPGP signature.

Store exactly one armored public key per maintainer at `.github/release_keys/<lowercase-primary-fingerprint>.asc`. Public-key fingerprints must match the full primary fingerprints in `MAINTAINERS.md`. Verification uses a temporary keyring, requires no maintainer private key in CI and retrieves no keys from a keyserver. Invalid, missing, expired, revoked or unapproved tag signatures stop publication. The Release signing checks workflow validates the public-key policy on pull requests and pushes to main or master, including Markdown-only policy changes.

To add, rotate or remove a key, update the maintainer table and public key files together. Sign that change's commit with a previously approved key as required by `MAINTAINERS.md`, and have reviewers check it against the previous list. A newly added key cannot authorize its own addition. Current default-branch policy also governs reruns of older releases.

Run the public-key check locally with Python 3 and GnuPG:

```sh
python3 .github/workflows/scripts/verify_release_tag.py check-policy --policy .
```

This step enforces tag signatures. Archive signing remains separate under the policy in `MAINTAINERS.md`.

## Code Style

Formatting uses [clang-format](https://clang.llvm.org/docs/ClangFormat.html) (LLVM base, 2-space indent, 120 columns, left pointer alignment, regrouped includes, braces around every control statement body). Run `just format` before committing.

Static analysis uses [clang-tidy](https://clang.llvm.org/extra/clang-tidy/). Run `just lint` (warnings are errors). Prefer the modern idioms the checks enforce: `auto`, ranges, `std::print`/`std::format`, `make_unique`, scoped locks, no C-style casts, uppercase literal suffixes (`1.0F`).

Domain-oriented C++23: one domain per directory under `src/` (`dbus/`, `wayland/`, `pipewire/`, `picker/`, ...), headers beside their sources, and `src/` as the include root. Headers use `#pragma once`.

### Code shared with noctalia-shell

`lib/` (noctalia-ui: controls, renderer, Wayland surfaces, core helpers, used by the share picker) is a copy of [noctalia-shell](https://github.com/noctalia-dev/noctalia)'s `lib/`; do not edit it here. Make fixes there first, then refresh the copy with `tools/sync-lib.sh [path/to/noctalia-shell]` (default `../noctalia-shell`). Formatting and lint cover only `src/` and `tests/`.

### Naming Conventions

|                        | Convention           | Example                        |
| ---------------------- | -------------------- | ------------------------------ |
| Files                  | snake_case           | `input_capture.cpp`            |
| Directories            | snake_case           | `dbus/`, `pipewire/`           |
| Types / Classes        | PascalCase           | `ScreenCastPortal`             |
| Functions / Methods    | camelCase            | `startCaptures()`              |
| Variables / Parameters | camelCase            | `chooserCmd`                   |
| Private members        | m_camelCase          | `m_impl`                       |
| Constants              | k-prefixed constexpr | `kRestoreDataVersion`          |
| Enumerators            | PascalCase           | `Session::DynamicMode::Manual` |
| Macros                 | SCREAMING_SNAKE_CASE | `XDPU_DEFAULT_CHOOSER_CMD`     |

clang-format inserts braces around every control statement body, and clang-tidy enforces the naming table for enumerators and private members.

Scoped enums (`enum class`) use an explicit `std::uint8_t` underlying type where it makes sense.

Getters are the noun, without a `get` prefix: `appId()`, `selections()`, `dynamicMode()`.

Use `[[nodiscard]]` only where ignoring the result is likely a bug: a call with side effects that reports failure or hands back something the caller must own, consume or keep. Getters and pure functions go without it.

### Configuration vocabulary

|                                     | Convention | Example                              |
| ----------------------------------- | ---------- | ------------------------------------ |
| TOML keys                           | snake_case | `chooser_cmd`, `max_fps`             |
| Identifiers owned by another system | verbatim   | output `DP-1`, `app_id`, D-Bus names |

### Comments and documentation

Comments and documentation explain what the code currently does and any non-obvious constraint a reader needs. Do not narrate history, migrations, or rejected alternatives; git holds that.

## Tests

Unit tests are Meson tests in `tests/` and run with `just test`. They cover pure logic such as capture transforms and PipeWire buffer parameters. The GlobalShortcuts portal test uses `dbus-run-session` and a private Wayland server, so it needs no running desktop.

`global-shortcuts-test-client [APPLICATION_ID]` drives the public frontend. It registers the host test application through `org.freedesktop.host.portal.Registry`, so give it a matching desktop entry in the private data directory. Run `global-shortcuts-test-client --help` for JSON commands. Each stdout line is one JSON event; request IDs, session labels, and optional `tag` values identify asynchronous replies. Wait for a successful create response before using a session. Closing a request emits `cancelled`; the public API may suppress its response signal. EOF and `quit` disconnect the peer without explicitly closing sessions, allowing the runner to check frontend cleanup.

In a private test bus, `--probe-session SESSION_HANDLE [REQUEST_HANDLE]` checks that an unrelated peer cannot list, bind, close the session, or cancel the pending backend request. After stopping the frontend, `--probe-replacement SESSION_HANDLE` claims its service name and checks that the old backend session is unavailable. Both modes exit unsuccessfully if an expected rejection is missing. Request events include `request_handle` for these checks.

Behaviour that needs a running compositor is covered by integration scripts that take an Umbriel build directory and this repository's build directory:

```sh
tests/screencast_transform.sh ../umbriel/build-debug build-debug
tests/screencast_pipewire_restart.sh ../umbriel/build-debug build-debug
tests/input_capture_clipboard.sh ../umbriel/build-debug build-debug
```

Each starts an isolated headless Umbriel, a private D-Bus session and PipeWire daemon, and the portal, with a scripted chooser in place of the share picker. The clipboard check needs no PipeWire or chooser; it needs an Umbriel build with version 3 of `umbriel_input_capture_v1`, runs the installed `xdg-desktop-portal` frontend (or the one given as third argument) with the `xdg-permission-store` beside it, and uses `wl-clipboard`. The other InputCapture and GlobalShortcuts checks live in the Umbriel repository; see [InputCapture verification](README.md#inputcapture-verification) and [GlobalShortcuts verification](README.md#globalshortcuts-verification).

## Share chooser protocol

`screencast.chooser_cmd` receives the available sources as one JSON object on stdin and answers with one line of JSON on stdout:

```json
{ "selections": [{ "kind": "monitor", "output": "DP-1" }], "dynamic": false }
```

For interactive screenshots the request includes `"screenshot": true`. Return one monitor or region. The picker omits the option to change sources for a still image.

A window selection is `{"kind": "window", "identifier": "<ext-foreign-toplevel identifier>"}`. When the request has `"region": true`, a region selection `{"kind": "region", "output": "DP-1", "x": 0, "y": 0, "width": 640, "height": 480}` shares that rectangle of the output, in its logical coordinates; it is never changeable or restored. `dynamic` is optional and only honoured for a single selection; see [Changeable screencast targets](README.md#changeable-screencast-targets). A non-zero exit cancels the request.
