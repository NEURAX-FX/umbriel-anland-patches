# Umbriel on Anland

Downstream patches for [Umbriel](https://github.com/noctalia-dev/umbriel) to run as an [Anland](https://github.com/sjszero/anland) v5 display producer. This repository contains the patch, build recipe and on-device probe, not a fork of Mesa or a full copy of either upstream. `sources.env` pins the two source revisions; `series` is the patch application order.

## Local AArch64 cross-build (Fedora glibc)

On the build host, provide Git, CMake, pkg-config, Meson ≥1.3, Ninja, native `wayland-scanner` and an `aarch64-linux-gnu` C/C++23 toolchain. `SYSROOT` must be a matching **target development sysroot**, not just a collection of target runtime libraries. The recipe expects Fedora's `usr/lib64`, matching GCC/libstdc++ development headers and linker files, and target `.pc` files. It uses stock wlroots **0.20.1–0.20.x**, the [Umbriel build dependencies](https://github.com/noctalia-dev/umbriel/blob/aee3ca28f0f35aa1999330338d52827fff51f59f/PACKAGING.md#build-and-link-dependencies), and PipeWire development files for `display-producer`. The wlroots version in the target runtime must match the sysroot: Umbriel's renderer uses wlroots' private layouts.

```sh
SYSROOT=/path/to/fedora-aarch64-sysroot JOBS=4 ./scripts/build-aarch64.sh
```

The script fetches the pinned sources, builds `libdisplay_producer` and Umbriel on the host, and writes `work/dist/`. Set `WORK` to use a different build directory. Nothing is compiled or installed on the target. For a checkout that already has `display-producer.pc`, apply the patches in `series` order at the Umbriel revision in `sources.env` with `git am`, then use the normal Meson build with `-Danland=enabled`.

## Run

Copy `work/dist/` to the target. For a private hardware smoke test, run `./smoke.sh "$PWD"` from that directory. It needs a working EGL/GBM render node and `/dev/dma_heap/system`. One private compositor and fullscreen Wayland client survive three successive consumers on a private daemon socket. The test checks the original `wl_output` and active workspace, held-key release on disconnect, changed pixels on the first same-size resume, and all three padded DMA-BUFs at the new geometry. It does **not** measure Android panel scanout or latency.

Run `./background-effect.sh "$PWD"` to test the [Wayland background-effect protocol](https://wayland.app/protocols/ext-background-effect-v1). It compares real output slots to a checkerboard behind a transparent synchronized subsurface, including two separate blur regions, a hole, and pixels outside the surface. It also toggles blur by reloading only the private compositor's config.

For an actual session, have the Anland daemon and Android consumer running, and stop any producer already using that daemon. Connecting a second producer can evict the first. Use a valid private `XDG_RUNTIME_DIR` and the graphics environment normally used by the container. From the bundle directory:

```sh
LD_LIBRARY_PATH="$PWD/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
  WLR_BACKENDS=anland ANLAND_SOCKET=/run/display.sock \
  ANLAND_DRM_DEVICE=/dev/dri/renderD128 ./umbriel -c /path/to/config.toml
```

`WLR_BACKENDS=anland` explicitly selects the backend. Without it, normal Umbriel backend selection is unchanged. The two `ANLAND_*` values shown above are defaults. No session service, system driver, wlroots library or kernel replacement is required.

### systemd user session

Run these commands as the **desktop user**, from the extracted bundle. Keep the distribution's `umbriel.service` and session targets: the Anland drop-in replaces only the launch command and environment, leaving `Type=notify` and graphical-session ordering intact. It uses the same patched binary as the smoke test; `/usr/bin/umbriel` is not replaced.

```sh
runtime="$HOME/.local/lib/umbriel-anland"
units="${XDG_CONFIG_HOME:-$HOME/.config}/systemd/user"
install -Dm755 umbriel "$runtime/umbriel"
install -Dm755 lib/libdisplay_producer.so "$runtime/lib/libdisplay_producer.so"
install -Dm644 systemd/user/umbriel.service.d/20-anland.conf "$units/umbriel.service.d/20-anland.conf"
install -m644 systemd/user/umbriel-anland.path "$units/"
# Only on systems without the upstream units, also install them from the bundle:
# install -m644 systemd/user/umbriel.service systemd/user/umbriel-*.target "$units/"
systemctl --user daemon-reload
systemd-analyze --user verify umbriel.service umbriel-anland.path
```

Installation does not start a compositor. Leave Niri's path unit disabled and stop any other producer before choosing **one** activation mode:

- Start manually: `systemctl --user start umbriel.service`.
- Start automatically when `/run/display.sock` exists: `systemctl --user enable --now umbriel-anland.path`. The socket belongs to Anland; this unit watches it, not listens on it. If you change `ANLAND_SOCKET`, update `PathExists` as well.
- Inspect: `systemctl --user status umbriel.service` or `journalctl --user -u umbriel.service -b`. An active service means Wayland is ready, not that an Android consumer has attached.

To stop, first `systemctl --user disable --now umbriel-anland.path` if enabled, then `systemctl --user stop umbriel.service`. Otherwise the existing socket can trigger the service again. To restore the distribution service, remove only `umbriel.service.d/20-anland.conf` and `umbriel-anland.path` from the user unit directory and run `systemctl --user daemon-reload`.

## Scope

- One SDR output, `ANLAND-1`. No fake monitor before the first writable slot. Once established, the output, workspace and seat survive a consumer disconnect. The backend stops sending frames, releases held input and drops the old pool and unconfirmed presentation feedback. Reconnection imports a fresh pool, repaints the current scene and applies mode changes to the existing output.
- Umbrielfx composites the scene and software cursor. New content is blitted on the GPU into the selected slot; unchanged slots can be returned without a copy. Render completion uses a native fence, or synchronous completion when fence export is unavailable. No X11/headless capture proxy or producer CPU readback.
- Wayland clients can request live background blur with `ext_background_effect_manager_v1` v1 without a window or layer rule. `[appearance.blur]` controls the effect: `enabled = false`, `passes = 0` or `radius = 0` removes the blur capability and stops rendering existing requests. Re-enabling restores committed regions without another client commit.
- Keyboard (evdev), absolute pointer, buttons, axis and touch feed the normal wlroots input path. This patch does not bridge clipboard, Android IME, relative pointer capture, tablet, audio or camera.
- Implements the **legacy v5 ready-eventfd transport**, not the optional Vulkan bidirectional slot-fence protocol. A consumer offering only the latter needs a legacy-compatible mode. Readiness and render completion are not physical presentation. A timestamped consumer report, when available, is associated with its submit serial; consumers without reports cannot confirm a displayed lock frame. No HDR, direct scanout, tearing or DPMS support is advertised by this backend.

## Verified on MT6989

The series applies to Umbriel `aee3ca28f0f3`. The compositor and both probe clients were cross-compiled on x86-64 for AArch64 with Fedora 45 and wlroots 0.20.2. On MT6989, `tests/smoke.sh` exited 0 on a private socket: the same fullscreen client and `wl_output` survived two disconnects, workspace `ANLAND-1:2` remained active, and three fresh pools displayed the expected pixels at 472×320@60, 472×320@120 and 320×472@90. The held C key was released on detach, and the first same-size resumed frame contained the client's new image. This run did not restart the production desktop or test final Android panel presentation.

`tests/background-effect.sh` exited 0 on the same device with Umbriel `55f9c7b09ebf`. All three output slots kept the checkerboard sharp outside the two requested regions and inside their hole; the regions themselves smoothed only after the synchronized child commit reached the parent. Reloading blur off and on changed both the advertised capability and the sampled pixels without another client commit. The probe also checked copied region state, deferred removal, and the two protocol errors on separate connections.
