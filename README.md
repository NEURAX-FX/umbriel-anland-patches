# Umbriel on Anland

Downstream patches for [Umbriel](https://github.com/noctalia-dev/umbriel) to run as an [Anland](https://github.com/sjszero/anland) v5 display producer. This repository contains the patch, build recipe and on-device probe, not a fork of Mesa or a full copy of either upstream. `sources.env` pins the two source revisions; `series` is the patch application order.

## Local AArch64 cross-build (Fedora glibc)

On the build host, provide Git, CMake, pkg-config, Meson ≥1.3, Ninja, native `wayland-scanner` and an `aarch64-linux-gnu` C/C++23 toolchain. `SYSROOT` must be a matching **target development sysroot**, not just a collection of target runtime libraries. The recipe expects Fedora's `usr/lib64`, matching GCC/libstdc++ development headers and linker files, and target `.pc` files. It uses stock wlroots **0.20.1–0.20.x**, the [Umbriel build dependencies](https://github.com/noctalia-dev/umbriel/blob/aee3ca28f0f35aa1999330338d52827fff51f59f/PACKAGING.md#build-and-link-dependencies), and PipeWire development files for `display-producer`. The wlroots version in the target runtime must match the sysroot: Umbriel's renderer uses wlroots' private layouts.

```sh
SYSROOT=/path/to/fedora-aarch64-sysroot JOBS=4 ./scripts/build-aarch64.sh
```

The script fetches the pinned sources, builds `libdisplay_producer` and Umbriel on the host, and writes `work/dist/`. Set `WORK` to use a different build directory. Nothing is compiled or installed on the target. The [pinned Anland SDK](https://github.com/NEURAX-FX/anland/commit/d0e2769f4ba2f3f6b382de0b9ee6cde60c2e678b) supplies both the legacy transport and the optional GPU staging API; an older v5 `.pc` file alone is insufficient. If that SDK is already installed, apply `series` with `git am` at the Umbriel revision in `sources.env` and build with `-Danland=enabled`.

## Run

Copy `work/dist/` to the target. For a private hardware smoke test, run `./smoke.sh "$PWD"` from that directory. It needs a working EGL/GBM render node and `/dev/dma_heap/system`. One private compositor and fullscreen Wayland client survive three successive consumers on a private daemon socket. The test checks the original `wl_output` and active workspace, held-key release on disconnect, changed pixels on the first same-size resume, and all three padded DMA-BUFs at the new geometry. It does **not** measure Android panel scanout or latency.

For the single-slot staging path, run `ANLAND_PANVK_ICD=/opt/panvk/current/lib64/libvulkan_panfrost.so ./smoke.sh "$PWD" --gpu-staging` in the same Zink/PanVK graphics environment. The test requires a vgem `card1` to create a manually gated sync_file on a **separate** private buffer. It checks callback-only frames, changed pixels, and fence ordering on the dma-heap slot; it refuses a legacy fallback.

Run `./background-effect.sh "$PWD"` to check the [Wayland background-effect protocol](https://wayland.app/protocols/ext-background-effect-v1). It samples three rotating slots, including holes in a synchronized child's requested region and a 16×16 changing stamp. On a popup it compares an active blur rule alone to the same rule plus a client request, then removes the rule and checks the committed client region.

Run `./soft-keyboard.sh "$PWD"` to check Android IME text delivery on a private socket. It sends `中文🙂` over the v5 consumer API without a Linux input method. The probe also sends invalid UTF-8 and an embedded NUL, then disconnects during an unfinished commit and checks the next ordinary key after reconnect.

Run `python3 clipboard.py "$PWD"` with `wl-clipboard` installed to check text clipboard sync on a private Anland and Wayland session. It compares exact UTF-8 bytes in both directions, including emoji and copies larger than 64 KiB. It also checks that an Android copy does not echo back to Android, and that a Wayland client offering an empty selection sends nothing and leaves the compositor running.

From the bundle directory, run `python3 anland_touch.py "$PWD" "$PWD/seat-log-client"` to exercise `[[input.touch.gestures]]`. The probe starts a private daemon and compositor, sends Anland touch frames, records Wayland events in two clients, and samples completed DMA-BUF pixels while contacts move and reverse. It prints the private log directory at startup.

On Android, open **Settings → Touchpad & Mouse** and turn **Touchpad Mode (relative movement)** **off** for absolute multitouch. The consumer forwards each finger's coordinates and ID, then sends a touch frame. With the switch on, one finger drives the pointer and two-finger scrolling produces scroll events. Start gestures on the desktop outside HUD controls. Android can intercept system gestures before the app receives them. The optional root-backed immersive input source **Anland takes the devices (direct)** can grab the touchscreen. While grabbed, switching off **Touch HUD controls in immersive mode** sends touches over the HUD to the desktop as well. See the [Anland settings guide](https://github.com/NEURAX-FX/anland/blob/d0e2769f4ba2f3f6b382de0b9ee6cde60c2e678b/doc/UserManual/anland_settings_guide.md#touchpad-mode).

For an actual session, have the Anland daemon and Android consumer running, and stop any producer already using that daemon. Connecting a second producer can evict the first. Use a valid private `XDG_RUNTIME_DIR` and the graphics environment normally used by the container. From the bundle directory:

```sh
LD_LIBRARY_PATH="$PWD/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
  WLR_BACKENDS=anland ANLAND_SOCKET=/run/display.sock \
  ANLAND_DRM_DEVICE=/dev/dri/renderD128 ./umbriel -c /path/to/config.toml
```

`WLR_BACKENDS=anland` explicitly selects the backend. Without it, normal Umbriel backend selection is unchanged. The two `ANLAND_*` values shown above are defaults. No session service, system driver, wlroots library or kernel replacement is required.

For an Android consumer offering GPU staging, set `ANLAND_PANVK_ICD` to the absolute path of the patched PanVK **shared library Zink already loads**, not the Vulkan JSON manifest. This does not select a driver: an unavailable hook or missing EGL native-fence support leaves legacy mode available instead. The shipped systemd drop-in names the MT6989 path shown above. A legacy consumer does not require this variable or the hook. On attach, the compositor logs `GPU staging` or `legacy`; on detach it counts submitted draws and unchanged handoffs separately. Neither counter is a GPU utilization measurement.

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
- The selected Android DMA-BUF is the scene's output target, including the software cursor. The damage ring repairs changes since **that slot** was last used; a new pool starts with unknown contents. A current slot can be handed back without a render pass, including when a client only needs a frame callback. Effects may still need intermediate render targets: the eliminated step is the backend's unconditional full-output copy, not every internal effect pass.
- Wayland clients can request live blur with `ext_background_effect_manager_v1` v1 without a window or layer rule. An active geometric rule on the same surface wins; the committed request remains available when the rule stops applying. Descendants are independent. `[appearance.blur]` controls capability and rendering: disabling it, `passes = 0`, or `radius = 0` stops client blur; re-enabling restores committed regions.
- Keyboard (evdev), absolute pointer, buttons, axis and touch use the normal wlroots input path. To type with the Android system IME, focus a field and open the system keyboard from the Anland HUD or its configured toggle key. An enabled `text-input-v3` client receives committed UTF-8. A focused keyboard-only client receives Unicode keysyms without changing the clipboard or invoking compositor shortcuts. A focus change or disconnect cancels unfinished delivery. Composition, candidates and keyboard visibility stay on Android. Relative pointer capture, tablet, audio and camera are outside the bridge's scope.
- Android and Wayland share the regular copy/paste clipboard for nonempty UTF-8 text up to 1 MiB while the Anland consumer is connected. Copy on either side, then paste on the other using the target application's normal Paste action. The clipboard keeps its last value; one side clearing it does not clear the other.
- Both legacy v5 ready-eventfd and negotiated one-slot GPU staging are supported. A staging draw queues the consumer's release fence on the producer GPU before writing and exports render completion; a no-write handoff forwards the original dependency. A staging import or sync failure retires the session instead of publishing ambiguous pixels. Only legacy permits synchronous render completion. Readiness and render completion are not physical presentation. Only a timestamped consumer report confirms presentation for its submit serial. No HDR, direct scanout, tearing or DPMS is advertised.

## Verified on MT6989

Patch 0009: `clipboard.py`, `anland_touch.py` and `soft-keyboard.sh` passed on MT6989 with one private Anland consumer. `wl-paste` returned the exact Anland bytes for 54- and 138154-byte selections, and Anland received the exact 195498-byte `wl-copy` selection. Replacing an Android selection from either side produced no echo. A `wl-copy` selection that offered `text/plain` and transferred no bytes sent nothing to Anland, and the compositor then accepted the next Anland selection. Tested `umbriel` SHA-256: `4260b2c45ffb1ae1230b6886d7542a8046b75c4e1ddad1bfb4fdde3655bab735`. The probe injected clipboard records at the v5 protocol boundary and used `wl-copy`/`wl-paste`; it does not exercise the Android clipboard UI or system keyboard.

That empty transfer is a regression case. Before the fix the compositor wrote through a null pointer at end of transfer; a host program repeating the same `g_utf8_validate` check and store crashed with SIGSEGV and survives with the fix. The unfixed compositor was not crashed on the device.

Patch 0008 passed `anland_touch.py` on MT6989 using a private Anland consumer. A one-finger drag delivered down, motion and up. Below threshold, the client kept its touch stream. After takeover, each affected Wayland client received one cancel and no later motion or up. Completed 512×320 DMA-BUF frames showed the floating window moving from x=40 to 104 and back to 78 while held, then rolling back to 40 or committing to 200. The workspace reversed before release. The Overview card narrowed from 180 to 144 pixels, widened to 162 on reversal, and settled at 90 on release. Pinch, rotate and timed hold each switched workspaces. The probe injected contacts at the Anland v5 protocol boundary. Tested compositor SHA-256 `c5ae2eb62f0cd75fe3bf5e24b72797650d05608b77a111600056e881cc3278e3`.

Patch 0007: `soft-keyboard.sh` passed on MT6989 in both modes. The native client received `中文🙂` once, as `commit_string` followed by `done`. The keyboard-only client decoded all three code points and received the following `KEY_A` with its original keymap. Both clients rejected malformed input and survived a disconnect during a partial record. This verifies the consumer protocol through Wayland delivery, not the Android keyboard UI. Tested `umbriel` SHA-256: `b537ec0427ba655ad11dca1aa4b2223375ee9fb0b97bb09e834a23e11af7749f`.

Patches 0004–0006 were cross-built for AArch64 Fedora glibc and tested with Zink/PanVK on Mali-G720-Immortalis MC12. `smoke.sh` passed the three legacy pools, including disconnect, input release and rotation. `smoke.sh --gpu-staging` passed with the GPU-uncached import confirmed: a pending vgem dependency stayed pending for 100 ms on both the no-write handoff and the changed frame. The new pixels were verified after signalling it. The run recorded 21 draws and 7 unchanged handoffs while the client also requested callbacks without damage.

`background-effect.sh` passed three consecutive runs with the final binary. The previous compositor failed the new popup comparison: the client requested blur where the rule's alpha mask left the checker sharp. A pre-final build also caught a rotating-slot issue on blur reload: the first slot recorded a complete repaint locally, while another slot used partial damage from before the shared target was rebuilt. Patch 0006 retains the full transition in the ring; the normal 16×16 stamp update does not require full damage. Final `umbriel` SHA-256: `39969ec6d15663c1a32984b2af59b0714a24a4ed2d6dd26cda4359cb3dacf0c0`. These private tests do not measure desktop GPU frequency, utilization, or Android panel presentation.

### Earlier series

The series applies to Umbriel `aee3ca28f0f3`. The compositor and both probe clients were cross-compiled on x86-64 for AArch64 with Fedora 45 and wlroots 0.20.2. On MT6989, `tests/smoke.sh` exited 0 on a private socket: the same fullscreen client and `wl_output` survived two disconnects, workspace `ANLAND-1:2` remained active, and three fresh pools displayed the expected pixels at 472×320@60, 472×320@120 and 320×472@90. The held C key was released on detach, and the first same-size resumed frame contained the client's new image. This run did not restart the production desktop or test final Android panel presentation.

`tests/background-effect.sh` exited 0 on the same device with Umbriel `55f9c7b09ebf`. All three output slots kept the checkerboard sharp outside the two requested regions and inside their hole; the regions themselves smoothed only after the synchronized child commit reached the parent. Reloading blur off and on changed both the advertised capability and the sampled pixels without another client commit. The probe also checked copied region state, deferred removal, and the two protocol errors on separate connections.
