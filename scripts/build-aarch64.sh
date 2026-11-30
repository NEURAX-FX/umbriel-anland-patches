#!/usr/bin/env bash
# Run on the build host. Nothing is installed outside WORK or on the target.
set -euo pipefail
root=$(cd -- "$(dirname -- "$0")/.." && pwd)
source "$root/sources.env"
sysroot=$(realpath "${SYSROOT:?set SYSROOT to an AArch64 Fedora development sysroot}")
work=$(realpath -m "${WORK:-$root/work}")
jobs=${JOBS:-4}
mkdir -p "$work"

# --soft-keyboard-only updates an existing WORK/dist without touching either
# source checkout or rebuilding the compositor, daemon, or Anland libraries.
build_soft_keyboard() {
    local xml="$sysroot/usr/share/wayland-protocols/unstable/text-input/text-input-unstable-v3.xml"
    local probes="$work/probes" dest="$work/dist" cc=${CC:-aarch64-linux-gnu-gcc}
    local flags=(--sysroot="$sysroot" -O2 -Wall -Wextra
        "-L$sysroot/usr/lib/gcc/aarch64-redhat-linux/$($cc -dumpversion | cut -d. -f1)")
    wayland-scanner client-header "$xml" "$probes/text-input-unstable-v3-client-protocol.h"
    wayland-scanner private-code "$xml" "$probes/text-input-unstable-v3-protocol.c"
    "$cc" "${flags[@]}" -I"$probes" "$root/tests/soft-keyboard-client.c" "$probes/xdg-shell-protocol.c" \
        "$probes/text-input-unstable-v3-protocol.c" -lwayland-client -lxkbcommon -o "$dest/soft-keyboard-client"
    "$cc" "${flags[@]}" -I"$work/anland" "$root/tests/soft-keyboard-consumer.c" \
        -L"$work/anland-build" -ldisplay_consumer -o "$dest/soft-keyboard-consumer"
    install -m755 "$root/tests/soft-keyboard.sh" "$dest/"
}
if [[ $# == 1 && $1 == --soft-keyboard-only ]]; then
    build_soft_keyboard
    exit 0
elif (( $# )); then
    echo 'usage: build-aarch64.sh [--soft-keyboard-only]' >&2; exit 2
fi

checkout() {
    local dir=$1 url=$2 rev=$3
    if [[ ! -e $dir ]]; then
        git init -q "$dir"
        git -C "$dir" fetch -q --depth=1 "$url" "$rev"
        git -C "$dir" checkout -q --detach FETCH_HEAD
    fi
    [[ $(git -C "$dir" rev-parse HEAD) == "$rev" ]] || { echo "wrong revision: $dir" >&2; exit 1; }
    [[ -z $(git -C "$dir" status --porcelain --untracked-files=all) ]] || { echo "dirty source: $dir" >&2; exit 1; }
}
checkout "$work/umbriel-base" "$UMBRIEL_URL" "$UMBRIEL_REV"
checkout "$work/anland" "$ANLAND_URL" "$ANLAND_REV"
# Keep the clean base separate from the patched copy. Never reset a caller's tree.
buildsrc=$(mktemp -d "$work/umbriel-src.XXXXXX")
git -C "$work/umbriel-base" worktree add -q --detach "$buildsrc" "$UMBRIEL_REV"
while IFS= read -r patch; do git -C "$buildsrc" apply "$root/$patch"; done < "$root/series"

cc=${CC:-aarch64-linux-gnu-gcc}
cxx=${CXX:-aarch64-linux-gnu-g++}
target=$($cc -dumpmachine)
[[ $target == aarch64*-linux-* ]] || { echo "not an AArch64 Linux compiler: $cc ($target)" >&2; exit 1; }
major=$($cxx -dumpversion | cut -d. -f1)
gccdir=$sysroot/usr/lib/gcc/aarch64-redhat-linux/$major
cppinc=$sysroot/usr/include/c++/$major
export PKG_CONFIG_SYSROOT_DIR=$sysroot PKG_CONFIG_LIBDIR=$sysroot/usr/lib64/pkgconfig:$sysroot/usr/share/pkgconfig
unset PKG_CONFIG_PATH
# Install the ARM64 producer SDK under WORK, not into the caller's sysroot.
stage=$work/anland-stage
cmake -G Ninja -S "$work/anland" -B "$work/anland-build" -DCMAKE_SYSTEM_NAME=Linux \
    -DCMAKE_SYSTEM_PROCESSOR=aarch64 -DCMAKE_C_COMPILER="$cc" -DCMAKE_SYSROOT="$sysroot" \
    -DCMAKE_C_FLAGS="-L$gccdir" -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF \
    -DCMAKE_INSTALL_PREFIX=/usr -DCMAKE_INSTALL_LIBDIR=lib64
cmake --build "$work/anland-build" --parallel "$jobs"
DESTDIR="$stage" cmake --install "$work/anland-build"
# This one development package lives outside the compiler sysroot.
mkdir -p "$work/pkgconfig"
cat > "$work/pkgconfig/display-producer.pc" <<'PC'
Name: display-producer
Description: Private Anland v5 producer SDK
Version: 5.0.0
Cflags: -I${pcfiledir}/../anland-stage/usr/include/display-producer
Libs: -L${pcfiledir}/../anland-stage/usr/lib64 -ldisplay_producer
PC
# All other pkg-config lookups keep Meson's target sysroot settings.
cat > "$work/target-pkg-config" <<'WRAPPER'
#!/usr/bin/env bash
set -eu
for arg in "$@"; do
    if [[ $arg == display-producer ]]; then
        here=$(cd "$(dirname "$0")" && pwd)
        exec env -u PKG_CONFIG_SYSROOT_DIR PKG_CONFIG_PATH= PKG_CONFIG_LIBDIR="$here/pkgconfig" pkg-config "$@"
    fi
done
exec pkg-config "$@"
WRAPPER
chmod +x "$work/target-pkg-config"
cat > "$work/aarch64.ini" <<EOF
[binaries]
c = '$cc'
cpp = '$cxx'
ar = 'aarch64-linux-gnu-ar'
strip = 'aarch64-linux-gnu-strip'
pkg-config = '$work/target-pkg-config'
wayland-scanner = '/usr/bin/wayland-scanner'
[host_machine]
system = 'linux'
cpu_family = 'aarch64'
cpu = 'aarch64'
endian = 'little'
[properties]
sys_root = '$sysroot'
needs_exe_wrapper = true
pkg_config_libdir = ['$sysroot/usr/lib64/pkgconfig', '$sysroot/usr/share/pkgconfig']
[built-in options]
c_args = ['--sysroot=$sysroot']
cpp_args = ['--sysroot=$sysroot', '-isystem$cppinc', '-isystem$cppinc/aarch64-redhat-linux', '-isystem$cppinc/backward']
c_link_args = ['--sysroot=$sysroot', '-L$gccdir']
cpp_link_args = ['--sysroot=$sysroot', '-L$gccdir']
EOF
build=$buildsrc/build
meson setup "$build" "$buildsrc" --cross-file "$work/aarch64.ini" --buildtype=release --prefix=/usr \
    -Danland=enabled -Dtests=enabled -Dharness=disabled
# The standalone wl_touch observer uses public Wayland APIs. Only build this
# client alongside the release compositor, which keeps harness IPC disabled.
meson compile -C "$build" -j "$jobs" umbriel seat-log-client
out=$work/dist
mkdir -p "$out/lib"
# Install (not just strip) so Meson removes the build host's SDK RPATH.
meson install -C "$build" --no-rebuild --tags runtime --strip --destdir "$work/umbriel-stage"
install -m755 "$work/umbriel-stage/usr/bin/umbriel" "$out/umbriel"
install -m 755 "$stage/usr/lib64/libdisplay_producer.so" "$out/lib/"
units=$out/systemd/user
install -Dm644 "$root/systemd/user/umbriel.service.d/20-anland.conf" "$units/umbriel.service.d/20-anland.conf"
install -m644 "$build/umbriel.service" "$buildsrc/data/umbriel-session.target" "$buildsrc/data/umbriel-shutdown.target" \
    "$root/systemd/user/umbriel-anland.path" "$units/"
# Ship the private GPU smoke tools beside the runtime; no toolchain is
# required on the target. The tests use the same Anland ABI as the backend.
testbuild=$work/probes
mkdir -p "$testbuild"
protocol="$sysroot/usr/share/wayland-protocols/stable/xdg-shell/xdg-shell.xml"
wayland-scanner client-header "$protocol" "$testbuild/xdg-shell-client-protocol.h"
wayland-scanner private-code "$protocol" "$testbuild/xdg-shell-protocol.c"
effect_xml="$sysroot/usr/share/wayland-protocols/staging/ext-background-effect/ext-background-effect-v1.xml"
wayland-scanner client-header "$effect_xml" "$testbuild/ext-background-effect-v1-client-protocol.h"
wayland-scanner private-code "$effect_xml" "$testbuild/ext-background-effect-v1-protocol.c"
flags=(--sysroot="$sysroot" -O2 -Wall -Wextra "-L$gccdir")
"$cc" "${flags[@]}" -I"$work/anland" "$root/tests/consumer.c" -L"$work/anland-build" -ldisplay_consumer -o "$out/consumer"
"$cc" "${flags[@]}" -I"$testbuild" "$root/tests/pattern.c" "$testbuild/xdg-shell-protocol.c" -lwayland-client -o "$out/pattern"
"$cc" "${flags[@]}" -I"$testbuild" "$root/tests/effect-client.c" "$testbuild/xdg-shell-protocol.c" \
    "$testbuild/ext-background-effect-v1-protocol.c" -lwayland-client -o "$out/effect-client"
"$cc" "${flags[@]}" -I"$work/anland" "$root/tests/effect-consumer.c" -L"$work/anland-build" -ldisplay_consumer -o "$out/effect-consumer"
install -m755 "$work/anland-build/display_daemon" "$root/tests/smoke.sh" "$root/tests/background-effect.sh" "$out/"
install -m755 "$work/anland-build/libdisplay_consumer.so" "$out/lib/"
install -m755 "$build/tests/seat-log-client" "$buildsrc/tests/harness/anland_touch.py" "$out/"
install -m755 "$root/tests/clipboard.py" "$out/"
build_soft_keyboard
printf 'ARM64 runtime: %s (private producer library: %s/lib)\n' "$out/umbriel" "$out"
