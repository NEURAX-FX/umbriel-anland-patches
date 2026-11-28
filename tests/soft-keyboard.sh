#!/usr/bin/env bash
# Run on the ARM target. No production sockets, service manager, or Linux IME.
set -euo pipefail
[[ $# == 1 ]] || { echo 'usage: soft-keyboard.sh BUNDLE' >&2; exit 2; }
bin=$(realpath "$1")
run_case() (
    local mode=$1 run p status
    run=$(mktemp -d "${TMPDIR:-/tmp}/usk.XXXXXX")
    printf '%s logs: %s\n' "$mode" "$run"
    export XDG_RUNTIME_DIR=$run HOME=$run/home XDG_CONFIG_HOME=$run/config XDG_STATE_HOME=$run/state
    export XDG_CACHE_HOME=$run/cache ANLAND_SOCKET=$run/anland.sock WLR_BACKENDS=anland
    export DBUS_SESSION_BUS_ADDRESS=unix:path=$run/no-bus DBUS_SYSTEM_BUS_ADDRESS=unix:path=$run/no-system-bus
    export WAYLAND_DISPLAY=unused-private-parent LD_LIBRARY_PATH="$bin/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
    unset DISPLAY WAYLAND_SOCKET NOTIFY_SOCKET SYSTEMD_EXEC_PID UMBRIEL_SOCKET UMBRIEL_DINIT_READY_FD
    mkdir -p "$HOME" "$XDG_CONFIG_HOME" "$XDG_STATE_HOME" "$XDG_CACHE_HOME"
    cat > "$run/config.toml" <<'TOML'
[general]
xwayland = false
show_cheatsheet = false
autostart = []
TOML
    local -a pids=()
    cleanup() {
        status=$?
        for p in "${pids[@]}"; do kill -KILL "$p" 2>/dev/null || :; done
        for p in "${pids[@]}"; do wait "$p" 2>/dev/null || :; done
        if (( status )); then tail -n 30 "$run"/*.log >&2; fi
    }
    trap cleanup EXIT
    wait_socket() {
        local i
        for ((i=0; i<200; i++)); do
            [[ -S $1 ]] && return 0
            kill -0 "$2" || return 1
            sleep .05
        done
        echo "timed out waiting for $1" >&2; return 1
    }
    "$bin/display_daemon" "$ANLAND_SOCKET" >"$run/daemon.log" 2>&1 & pids+=("$!")
    wait_socket "$ANLAND_SOCKET" "${pids[0]}"
    "$bin/umbriel" -c "$run/config.toml" >"$run/umbriel.log" 2>&1 & pids+=("$!")
    export UMBRIEL_SOCKET=$run/umbriel-wayland-0.sock
    wait_socket "$UMBRIEL_SOCKET" "${pids[1]}"
    "$bin/soft-keyboard-consumer" "$mode" "$run" >"$run/consumer.log" 2>&1 & local consumer=$!; pids+=("$consumer")
    # The first consumer creates the output; don't map an xdg surface before then.
    local found=0 i
    for ((i=0; i<160; i++)); do
        if timeout -k 1 1 "$bin/umbriel" outputs >"$run/outputs.log" && grep -Fq ANLAND-1 "$run/outputs.log"; then found=1; break; fi
        kill -0 "$consumer" || return 1
        sleep .05
    done
    (( found )) || { echo 'no private Anland output' >&2; return 1; }
    WAYLAND_DISPLAY="$run/wayland-0" "$bin/soft-keyboard-client" "$mode" "$run" >"$run/client.log" 2>&1 & local client=$!; pids+=("$client")
    timeout 25 tail --pid="$client" --pid="$consumer" -f -s .1 /dev/null
    wait "$client"; wait "$consumer"
    pids=("${pids[@]:0:2}")
    cat "$run/client.log" "$run/consumer.log"
)
run_case native
run_case fallback
printf 'PASS: native text-input-v3 and wl_keyboard fallback\n'
