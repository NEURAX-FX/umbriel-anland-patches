#!/usr/bin/env bash
# Usage: tests/smoke.sh /absolute/path/to/probe-bundle
# Start only private processes; no production socket, system service, or VT.
set -euo pipefail
bin=$(realpath "${1:?provide probe bundle}")
run=$(mktemp -d "${TMPDIR:-/tmp}/uax.XXXXXX")
printf 'Logs: %s\n' "$run"
export XDG_RUNTIME_DIR=$run HOME=$run/home XDG_CONFIG_HOME=$run/config XDG_STATE_HOME=$run/state
export XDG_CACHE_HOME=$run/cache ANLAND_SOCKET=$run/anland.sock WLR_BACKENDS=anland
export DBUS_SESSION_BUS_ADDRESS=unix:path=$run/no-bus DBUS_SYSTEM_BUS_ADDRESS=unix:path=$run/no-system-bus
# Explicit backend selection ignores this nonexistent parent. Set it to keep
# Umbriel's session-manager environment export out of an isolated test.
export WAYLAND_DISPLAY=unused-private-parent
unset DISPLAY WAYLAND_SOCKET NOTIFY_SOCKET SYSTEMD_EXEC_PID UMBRIEL_SOCKET UMBRIEL_DINIT_READY_FD
export LD_LIBRARY_PATH="$bin/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
mkdir -p "$HOME" "$XDG_CONFIG_HOME" "$XDG_STATE_HOME" "$XDG_CACHE_HOME"
cat > "$run/config.toml" <<'TOML'
[general]
xwayland = false
show_cheatsheet = false
autostart = []
[output.ANLAND-1]
workspaces = 2
TOML
pids=()
cleanup() {
    local status=$? p
    for p in "${pids[@]}"; do kill "$p" 2>/dev/null || :; done
    for p in "${pids[@]}"; do wait "$p" 2>/dev/null || :; done
    if ((status)); then for f in "$run"/*.log; do echo "== $f ==" >&2; tail -25 "$f" >&2; done; fi
}
trap cleanup EXIT
"$bin/display_daemon" "$ANLAND_SOCKET" >"$run/daemon.log" 2>&1 & pids+=("$!")
for ((i=0; i<100; i++)); do [[ -S $ANLAND_SOCKET ]] && break; sleep .05; done
[[ -S $ANLAND_SOCKET ]]
"$bin/umbriel" -c "$run/config.toml" >"$run/umbriel.log" 2>&1 & u=$!; pids+=("$u")
export UMBRIEL_SOCKET="$run/umbriel-wayland-0.sock"
for ((i=0; i<200; i++)); do [[ -S $UMBRIEL_SOCKET ]] && break; sleep .05; done
"$bin/umbriel" outputs >"$run/no-consumer.log"
if grep -Fq ANLAND-1 "$run/no-consumer.log"; then echo 'unexpected output before first consumer' >&2; exit 1; fi
"$bin/consumer" "$ANLAND_SOCKET" >"$run/consumer.log" 2>&1 & c=$!; pids+=("$c")
for ((i=0; i<300; i++)); do
    if [[ -S $run/umbriel-wayland-0.sock ]] && "$bin/umbriel" outputs 2>/dev/null | grep -Fq ANLAND-1; then break; fi
    if ! kill -0 "$u" || ! kill -0 "$c"; then break; fi
    sleep .05
done
if ! "$bin/umbriel" outputs >"$run/outputs.log" 2>&1 || ! grep -Fq ANLAND-1 "$run/outputs.log"; then
    tail -40 "$run/umbriel.log" >&2; cat "$run/consumer.log" >&2; exit 1
fi
"$bin/umbriel" msg workspace-switch 2 >/dev/null
"$bin/pattern" "$run/wayland-0" >"$run/pattern.log" 2>&1 & p=$!; pids+=("$p")
wait "$c"
# Wait for the client to draw new content in response to loss of the held key.
for ((i=0; i<150; i++)); do
    grep -Fq 'held key released during disconnect' "$run/pattern.log" && break
    kill -0 "$p" || break
    sleep .05
done
grep -Fq 'held key released during disconnect' "$run/pattern.log"
check_output() {
    "$bin/umbriel" outputs >"$run/outputs.log"
    grep -Fq 'Active workspace: ANLAND-1:2' "$run/outputs.log" && grep -Fq "$1" "$run/outputs.log"
}
check_output '472x320 @ 60.000 Hz (current)'
"$bin/consumer" "$ANLAND_SOCKET" resume >"$run/resume.log" 2>&1
check_output '472x320 @ 120.000 Hz (current)'
"$bin/consumer" "$ANLAND_SOCKET" resize >"$run/resize.log" 2>&1
check_output '320x472 @ 90.000 Hz (current)'
kill -TERM "$u"
wait "$u"
wait "$p"
pids=("${pids[0]}")
cat "$run/outputs.log" "$run/consumer.log" "$run/resume.log" "$run/resize.log" "$run/pattern.log"
printf 'PASS: persistent output, workspace, input and rendered pixels across both reconnects\n'
