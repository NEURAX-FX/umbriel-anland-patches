#!/usr/bin/env bash
# Usage: background-effect.sh /absolute/path/to/probe-bundle
set -euo pipefail
[[ $# == 1 && $1 == /* ]] || { echo "usage: $0 /absolute/probe-bundle" >&2; exit 2; }
bin=$(realpath -- "$1")
umask 077
run=$(mktemp -d /tmp/uafx.XXXXXX)
pids=()
cleanup() {
    local status=$? p
    trap - EXIT INT TERM HUP
    for p in "${pids[@]}"; do kill "$p" 2>/dev/null || :; done
    for p in "${pids[@]}"; do wait "$p" 2>/dev/null || :; done
    if ((status)); then
        for f in "$run"/*.log; do [[ -f $f ]] && { echo "== $f =="; tail -30 "$f"; }; done >&2
    fi
    rm -rf -- "$run"
    exit "$status"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
trap 'exit 129' HUP
export XDG_RUNTIME_DIR=$run HOME=$run/home XDG_CONFIG_HOME=$run/config XDG_STATE_HOME=$run/state
export XDG_CACHE_HOME=$run/cache XDG_DATA_HOME=$run/data XDG_CONFIG_DIRS=$run/config
export ANLAND_SOCKET=$run/anland.sock WLR_BACKENDS=anland WAYLAND_DISPLAY=unused-private-parent
export DBUS_SESSION_BUS_ADDRESS=unix:path=$run/no-bus DBUS_SYSTEM_BUS_ADDRESS=unix:path=$run/no-system-bus
unset DISPLAY WAYLAND_SOCKET NOTIFY_SOCKET SYSTEMD_EXEC_PID UMBRIEL_SOCKET UMBRIEL_DINIT_READY_FD
export LD_LIBRARY_PATH="$bin/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
mkdir -p "$HOME" "$XDG_CONFIG_HOME" "$XDG_STATE_HOME" "$XDG_CACHE_HOME" "$XDG_DATA_HOME"
config() {
    cat >"$run/next.toml" <<TOML
[general]
xwayland = false
show_cheatsheet = false
autostart = []
[animation]
enabled = false
[appearance.blur]
enabled = $1
optimized = false
passes = 2
radius = 5
noise = 0.0
brightness = 1.0
contrast = 1.0
saturation = 1.0
TOML
    if [[ ${2:-} == popup ]]; then
        cat >>"$run/next.toml" <<'TOML'
[[window_rule]]
match.title = "^Anland background effect probe$"
blur_popups = true
blur_ignore_alpha = 0.004
TOML
    fi
    mv "$run/next.toml" "$run/config.toml"
}
wait_socket() {
    local i
    for ((i=0; i<200; i++)); do [[ -S $1 ]] && return; kill -0 "$2" || return 1; sleep .05; done
    echo "socket did not appear: $1" >&2; return 1
}
config true
"$bin/display_daemon" "$ANLAND_SOCKET" >"$run/daemon.log" 2>&1 & pids+=("$!")
wait_socket "$ANLAND_SOCKET" "${pids[0]}"
"$bin/umbriel" -c "$run/config.toml" >"$run/umbriel.log" 2>&1 & u=$!; pids+=("$u")
export UMBRIEL_SOCKET=$run/umbriel-wayland-0.sock
wait_socket "$UMBRIEL_SOCKET" "$u"

# Separate request/reply streams. RDWR on the shell side avoids FIFO open
# deadlocks during startup/failure; all responses have a bounded deadline.
mkfifo "$run"/{pixels.in,pixels.out,scene.in,scene.out}
exec 3<>"$run/pixels.in" 4<>"$run/pixels.out" 5<>"$run/scene.in" 6<>"$run/scene.out"
expect() {
    local line
    if ! IFS= read -r -t 15 -u "$1" line || [[ $line != "$2" ]]; then
        echo "${stage:-startup}: expected $2 on fd $1, got '${line:-timeout}'" >&2; exit 1
    fi
}
"$bin/effect-consumer" "$ANLAND_SOCKET" <&3 >&4 3>&- 4>&- 5>&- 6>&- 2>"$run/consumer.log" & pids+=("$!")
expect 4 READY
for ((i=0; i<200; i++)); do
    if "$bin/umbriel" outputs >"$run/outputs.log" && grep -Fq ANLAND-1 "$run/outputs.log"; then break; fi
    sleep .05
done
grep -Fq ANLAND-1 "$run/outputs.log"
"$bin/effect-client" "$run/wayland-0" <&5 >&6 3>&- 4>&- 5>&- 6>&- 2>"$run/client.log" & pids+=("$!")
expect 6 READY
scene() { stage="scene: $*"; printf '%s\n' "$*" >&5; expect 6 OK; }
pixels() { stage="pixels: $*"; printf '%s\n' "$*" >&3; expect 4 OK; }
epoch=0
sample() {
    epoch=$((epoch+1))
    scene stamp "$epoch"  # unrelated desynchronized sibling; never flushes target state
    pixels "$1" "$epoch"
}
sample sharp             # new effect has empty region
scene set; sample sharp  # request is pending
scene child; sample sharp  # synchronized child commit is still cached
scene null               # a later pending request must not overwrite the cached commit
scene parent; sample blur

# No stamp or other surface commit across either reload. Require a new
# capability event and a visible transition with the same scene epoch.
config false; "$bin/umbriel" msg config-reload >/dev/null
scene disabled; pixels sharp "$epoch"
config true; "$bin/umbriel" msg config-reload >/dev/null
scene enabled; pixels blur "$epoch"

scene null; sample blur
scene child; sample blur
scene parent; sample sharp
scene set; scene child; scene parent; sample blur
scene destroy; scene recreate; scene set  # release uniqueness immediately, not at clear-on-commit
scene child; scene parent; sample blur
scene destroy; sample blur
scene child; sample blur
scene parent; sample sharp
scene recreate; sample sharp
scene errors

# Masked rule covers the right half; protocol requests the top half. If a
# second blur is drawn, the upper left checker cannot match the reference.
config true popup; "$bin/umbriel" msg config-reload >/dev/null
scene popup; sample rule-only
scene popup-request; sample rule-client
config true; "$bin/umbriel" msg config-reload >/dev/null
scene popup-commit  # refresh popup rule options; do not re-send its region
sample restored
scene quit; pixels quit
printf 'PASS: Anland pixels, synchronized effect state, config capabilities, protocol errors and rule precedence\n'
