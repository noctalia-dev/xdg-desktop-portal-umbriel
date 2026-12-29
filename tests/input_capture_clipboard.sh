#!/usr/bin/env bash
# Clipboard sharing with an InputCapture session, through the real portal frontend. Uses a private bus and an isolated
# Umbriel whose physical input is scripted, so nothing on the host changes. Needs wl-clipboard.
set -euo pipefail
umask 077

readonly BUILD=$(realpath "${1:?usage: input_capture_clipboard.sh UMBRIEL_BUILD PORTAL_BUILD [XDG_DESKTOP_PORTAL]}")
readonly PORTAL_BUILD=$(realpath "${2:?portal build directory required}")
readonly FRONTEND=${3:-/usr/lib/xdg-desktop-portal}
readonly REPO=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
if [[ ! -x $FRONTEND ]]; then
  echo "Pass the xdg-desktop-portal executable as the third argument."
  exit 2
fi
RUNTIME=$(mktemp -d "${TMPDIR:-/tmp}/xdpu-clipboard.XXXXXXXX")
readonly RUNTIME
PIDS=()
SUCCESS=0
cleanup() {
  local pid
  # A failure may leave the compositor stopped, and a stopped process does not end on SIGTERM.
  for pid in "${PIDS[@]}"; do kill "$pid" 2> /dev/null && kill -CONT "$pid" 2> /dev/null || true; done
  for pid in "${PIDS[@]}"; do wait "$pid" 2> /dev/null || true; done
  if ((SUCCESS)); then rm -rf "$RUNTIME"; else echo "logs retained in $RUNTIME"; fi
}
trap cleanup EXIT

export XDG_RUNTIME_DIR=$RUNTIME XDG_CONFIG_HOME=$RUNTIME/config XDG_DATA_HOME=$RUNTIME/data-home
export XDG_CACHE_HOME=$RUNTIME/cache XDG_STATE_HOME=$RUNTIME/state XDG_DATA_DIRS=$RUNTIME/data
export XDG_CONFIG_DIRS=$RUNTIME/config-dirs XDG_CURRENT_DESKTOP=umbriel XDG_SESSION_TYPE=wayland
export XDG_DESKTOP_PORTAL_DIR=$RUNTIME/portals GSETTINGS_BACKEND=memory NO_AT_BRIDGE=1
export DBUS_SESSION_BUS_ADDRESS=unix:path=$RUNTIME/bus DBUS_SYSTEM_BUS_ADDRESS=unix:path=$RUNTIME/no-system-bus
# The frontend aborts without installed schemas, and the private data directories hide them.
export GSETTINGS_SCHEMA_DIR=${GSETTINGS_SCHEMA_DIR:-/usr/share/glib-2.0/schemas}
unset DISPLAY WAYLAND_SOCKET NOTIFY_SOCKET SYSTEMD_EXEC_PID
mkdir -p "$XDG_CONFIG_HOME/xdg-desktop-portal" "$RUNTIME/portals" "$RUNTIME/data" "$XDG_DATA_HOME"
cp "$REPO/data/umbriel.portal" "$RUNTIME/portals/"
printf '[preferred]\ndefault=umbriel\n' > "$XDG_CONFIG_HOME/xdg-desktop-portal/portals.conf"
cat > "$RUNTIME/config.toml" << 'CONFIG'
[general]
xwayland = false
show_cheatsheet = false
autostart = []
[animation]
enabled = false
CONFIG

# await FILE PREFIX COUNT WHAT: waits until COUNT lines of FILE start with PREFIX.
await() {
  for _ in $(seq 200); do
    (($(grep -c "^$2" "$1" 2> /dev/null || true) >= $3)) && return 0
    sleep 0.025
  done
  echo "timed out waiting for $4: $(cat "$1")"
  return 1
}
await_name() {
  for _ in $(seq 200); do
    dbus-send --session --print-reply --dest=org.freedesktop.DBus /org/freedesktop/DBus \
      org.freedesktop.DBus.NameHasOwner "string:$1" 2> /dev/null | grep -q 'boolean true' && return 0
    sleep 0.025
  done
  echo "$1 did not appear on the private bus"
  return 1
}

dbus-daemon --session --nofork --address="$DBUS_SESSION_BUS_ADDRESS" > "$RUNTIME/bus.log" 2>&1 &
PIDS+=("$!")
for _ in $(seq 100); do [[ -S $RUNTIME/bus ]] && break; sleep 0.025; done

readonly COMPOSITOR_LOG=$RUNTIME/compositor.log
mkfifo "$RUNTIME/physical.fifo"
exec {PHYSICAL_FD}<> "$RUNTIME/physical.fifo"
WAYLAND_DISPLAY=isolated-parent WLR_BACKENDS=headless WLR_HEADLESS_OUTPUTS=1 \
  "$BUILD/tests/input-capture-compositor" "$RUNTIME/config.toml" <&"$PHYSICAL_FD" > "$COMPOSITOR_LOG" 2>&1 &
readonly COMPOSITOR_PID=$!
PIDS+=("$COMPOSITOR_PID")
await "$COMPOSITOR_LOG" 'ready display=' 1 "the isolated compositor"
WAYLAND_DISPLAY=$(sed -n 's/^ready display=\([^ ]*\).*/\1/p' "$COMPOSITOR_LOG" | head -1)
UMBRIEL_SOCKET=$(sed -n 's/^ready .*socket=\([^ ]*\).*/\1/p' "$COMPOSITOR_LOG" | head -1)
export WAYLAND_DISPLAY UMBRIEL_SOCKET

# Key codes that answer the prompt: allow once, and remember.
readonly ENTER=28 REMEMBER=19
physical() { printf '%s\n' "$@" >&"$PHYSICAL_FD"; }
# approve KEY CLIPBOARD: answers the capture prompt, which must name the clipboard exactly when CLIPBOARD is 1.
approve() {
  local previous prompts
  previous=$(grep -c '^status confirmation=1' "$COMPOSITOR_LOG" || true)
  for _ in $(seq 100); do
    physical status
    sleep 0.025
    if (($(grep -c '^status confirmation=1' "$COMPOSITOR_LOG" || true) > previous)); then
      prompts=$(grep -c '^prompt ' "$COMPOSITOR_LOG" || true)
      physical prompt-status
      await "$COMPOSITOR_LOG" 'prompt ' "$((prompts + 1))" "the prompt contents"
      if [[ $(grep '^prompt ' "$COMPOSITOR_LOG" | tail -1) != "prompt visible=1 clipboard=$2" ]]; then
        echo "unexpected prompt, wanted clipboard=$2: $(grep '^prompt ' "$COMPOSITOR_LOG" | tail -1)"
        return 1
      fi
      physical "tap $1"
      return 0
    fi
  done
  echo "the capture prompt did not appear"
  return 1
}
copy() {
  wl-copy --foreground --type "$TYPE" -- "$1" > /dev/null 2>&1 &
  PIDS+=("$!")
}
await_paste() {
  local pasted
  for _ in $(seq 100); do
    pasted=$(timeout 5 wl-paste --no-newline --type "$TYPE" 2>&1 || true)
    [[ $pasted == "$1" ]] && return 0
    sleep 0.025
  done
  echo "$2: expected '$1' on the clipboard, got '$pasted'"
  return 1
}

# The frontend keeps restore tokens there.
"$(dirname "$(realpath "$FRONTEND")")/xdg-permission-store" > "$RUNTIME/permission-store.log" 2>&1 &
PIDS+=("$!")
await_name org.freedesktop.impl.portal.PermissionStore
"$PORTAL_BUILD/xdg-desktop-portal-umbriel" > "$RUNTIME/portal.log" 2>&1 &
PIDS+=("$!")
await_name org.freedesktop.impl.portal.desktop.umbriel
"$FRONTEND" > "$RUNTIME/frontend.log" 2>&1 &
PIDS+=("$!")
await_name org.freedesktop.portal.Desktop

readonly TYPE='text/plain;charset=utf-8'
start_client() {
  LOG=$RUNTIME/$1.log
  mkfifo "$RUNTIME/$1.fifo"
  exec {CLIENT_FD}<> "$RUNTIME/$1.fifo"
  "$PORTAL_BUILD/input-capture-test-client" <&"$CLIENT_FD" > "$LOG" 2>&1 &
  PIDS+=("$!")
  await "$LOG" ready 1 "the $1 session"
}
send() { printf '%s\n' "$@" >&"$CLIENT_FD"; }

# The selection made before Start reaches the session once the clipboard is enabled.
copy 'copied before start'
await_paste 'copied before start' "the first local copy"
start_client sharing
send request-clipboard
await "$LOG" 'requested clipboard' 1 "RequestClipboard"
send start
approve "$ENTER" 1
await "$LOG" 'started .*clipboard=1' 1 "Start with the clipboard"
await "$LOG" "clipboard-owner-changed owner=0 mime_types=.*$TYPE" 1 "the selection from before Start"

send zones
await "$LOG" 'zone x=' 1 "the output zone"
read -r x y w h < <(sed -n 's/^zone x=\(-*[0-9]*\) y=\(-*[0-9]*\) width=\([0-9]*\) height=\([0-9]*\)$/\1 \2 \3 \4/p' "$LOG")
send "barrier 1 $((x + w)) $y $((x + w)) $((y + h - 1))" connect
await "$LOG" ei-device-ready 2 "the EI devices"
send enable
await "$LOG" 'requested enable' 1 "Enable"
physical "at $((x + w - 1)) $((y + h / 2))" 'move 20 0'
await "$LOG" activated 1 "capture activation"

send "clipboard-read $TYPE"
await "$LOG" "clipboard-content mime_type=$TYPE text=copied before start" 1 "reading the local selection"
send "clipboard-set $TYPE copied remotely"
await "$LOG" 'clipboard-owner-changed owner=1' 1 "owning the selection"
await_paste 'copied remotely' "the session's selection"

# Replacing its own selection keeps the session the owner, with no change to another owner in between.
owned=$(grep -c '^clipboard-owner-changed owner=1' "$LOG")
lost=$(grep -c '^clipboard-owner-changed owner=0' "$LOG")
send "clipboard-set $TYPE first of two" "clipboard-set $TYPE second of two"
await "$LOG" 'clipboard-owner-changed owner=1' "$((owned + 2))" "owning both selections"
await_paste 'second of two' "the replaced selection"
if (($(grep -c '^clipboard-owner-changed owner=0' "$LOG") != lost)); then
  echo "replacing its own selection cost the session the ownership: $(cat "$LOG")"
  exit 1
fi

changes=$(grep -c '^clipboard-owner-changed owner=0' "$LOG")
copy 'copied again'
await "$LOG" 'clipboard-owner-changed owner=0' "$((changes + 1))" "a local copy replacing the session's selection"
send "clipboard-read $TYPE"
await "$LOG" "clipboard-content mime_type=$TYPE text=copied again" 1 "reading the new local selection"

# Until the compositor has announced a new selection, a read must not return the replaced one.
kill -STOP "$COMPOSITOR_PID"
send "clipboard-set $TYPE replaced" "clipboard-read $TYPE"
await "$LOG" 'rejected clipboard-read' 1 "refusing to read a replaced selection"
kill -CONT "$COMPOSITOR_PID"
await_paste 'replaced' "the selection set while the compositor was busy"

# A closing session takes its own selection with it.
send "clipboard-set $TYPE gone with the session"
await_paste 'gone with the session' "the session's last selection"
send close
await_paste 'Nothing is copied' "closing the session"
send quit

# Capture consent alone does not share the clipboard.
start_client capture-only
send start
approve "$ENTER" 0
await "$LOG" 'started .*clipboard=0' 1 "Start without the clipboard"
copy 'not shared'
await_paste 'not shared' "a local copy"
send 'mark done'
await "$LOG" '.*done' 1 "the client roundtrip"
if grep -q '^clipboard-owner-changed' "$LOG"; then
  echo "a session without the clipboard learned about a selection: $(cat "$LOG")"
  exit 1
fi
send quit

# A grant remembered for input alone never restores the clipboard. Asking for it prompts again, and only the grant that
# includes the clipboard restores it silently.
readonly TOKEN=$RUNTIME/restore.token
start_client remember-input
send 'start 3 2'
approve "$REMEMBER" 0
await "$LOG" 'started .*restore=1 clipboard=0' 1 "remembering input alone"
send "save-token $TOKEN" close quit
await "$LOG" restore-token-saved 1 "the input grant"
start_client restore-input
send "load-token $TOKEN" 'start 3 2'
await "$LOG" 'started .*restore=1 clipboard=0' 1 "restoring input alone without a prompt"
send "save-token $TOKEN" close quit
await "$LOG" restore-token-saved 1 "the rotated input grant"
start_client upgrade
send "load-token $TOKEN" request-clipboard 'start 3 2'
approve "$REMEMBER" 1
await "$LOG" 'started .*restore=1 clipboard=1' 1 "approving the clipboard as well"
send "save-token $TOKEN" close quit
await "$LOG" restore-token-saved 1 "the grant with the clipboard"
prompts=$(grep -c '^prompt ' "$COMPOSITOR_LOG")
start_client restore-both
send "load-token $TOKEN" request-clipboard 'start 3 2'
await "$LOG" 'started .*restore=1 clipboard=1' 1 "restoring the clipboard without a prompt"
physical prompt-status
await "$COMPOSITOR_LOG" 'prompt ' "$((prompts + 1))" "the state after restoring"
if [[ $(grep '^prompt ' "$COMPOSITOR_LOG" | tail -1) != 'prompt visible=0 clipboard=0' ]]; then
  echo "restoring a grant with the clipboard left a prompt open"
  exit 1
fi
send close quit

# Denying the prompt starts nothing.
start_client denied
send request-clipboard start
approve 1 1
await "$LOG" 'response Start status=1' 1 "denying input and clipboard"
send quit

SUCCESS=1
echo "InputCapture sessions share the clipboard only when they asked for it and the user approved it"
