#!/usr/bin/env python3
"""Run on the Anland target with wl-clipboard installed: python3 clipboard.py BUNDLE."""
import ctypes as c
import os
from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile
import time
from contextlib import ExitStack

from anland_touch import Consumer, until

# Pinned Anland v5 InputEvent and OutputEvent both contain five packed u32s.
EVENT = struct.Struct('=II12x')
INPUT_TYPE_CLIPBOARD = 8
OUTPUT_TYPE_CLIPBOARD = 1
MIME = 'text/plain;charset=utf-8'


class ClipboardConsumer(Consumer):
    def __init__(self, lib, path, stack):
        super().__init__(lib, path, stack)
        ctx = c.c_void_p
        self.lib.push_input_event_with_length.argtypes = [ctx, ctx, ctx, c.c_size_t]
        self.lib.poll_output_event.argtypes = [ctx, ctx, c.c_int]
        self.lib.poll_output_event_extend_data.argtypes = [ctx, ctx, c.c_size_t, c.c_int]
        self.lib.get_data_fd.argtypes = [ctx]
        # The SDK polls for the first byte, then uses blocking reads for the rest.
        with socket.fromfd(self.lib.get_data_fd(self.ctx), socket.AF_UNIX, socket.SOCK_STREAM) as sock:
            sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVTIMEO, struct.pack('@ll', 3, 0))
        self.bounds()  # complete the first frame so input goes to an active producer

    def send_clipboard(self, text):
        header = EVENT.pack(INPUT_TYPE_CLIPBOARD, len(text))
        self.check(self.lib.push_input_event_with_length(self.ctx, header, text, len(text)),
                   'send clipboard')

    def expect_clipboard(self, expected, timeout):
        """Require the next clipboard event, or a quiet interval when expected is None."""
        header = c.create_string_buffer(EVENT.size)
        deadline = time.monotonic() + timeout
        while (remaining := deadline - time.monotonic()) > 0:
            rc = self.lib.poll_output_event(self.ctx, header, max(1, int(remaining * 1000)))
            if rc < 0:
                raise RuntimeError('Anland output channel closed')
            if rc == 0:
                continue
            kind, size = EVENT.unpack(header.raw)
            if kind != OUTPUT_TYPE_CLIPBOARD:
                continue  # other v5 output notifications have no payload
            if expected is None:
                raise AssertionError('consumer-owned clipboard echoed to Anland')
            if size != len(expected):
                raise AssertionError(f'Anland clipboard length {size}, expected {len(expected)}')
            payload = c.create_string_buffer(size)
            if self.lib.poll_output_event_extend_data(self.ctx, payload, size, 3000) != 1:
                raise RuntimeError('incomplete Anland clipboard payload')
            if payload.raw != expected:
                raise AssertionError('Anland clipboard bytes differ from wl-copy input')
            return
        if expected is not None:
            raise RuntimeError('timed out waiting for the wl-copy selection on Anland')


def run(bundle, root, stack):
    anland = root / 'anland.sock'
    env = dict(os.environ, XDG_RUNTIME_DIR=str(root), HOME=str(root),
               XDG_CONFIG_HOME=str(root/'config'), XDG_STATE_HOME=str(root/'state'),
               XDG_CACHE_HOME=str(root/'cache'), ANLAND_SOCKET=str(anland), WLR_BACKENDS='anland',
               WAYLAND_DISPLAY='unused-private-parent', DBUS_SESSION_BUS_ADDRESS=f'unix:path={root}/no-bus',
               DBUS_SYSTEM_BUS_ADDRESS=f'unix:path={root}/no-system-bus')
    for key in ('DISPLAY', 'WAYLAND_SOCKET', 'UMBRIEL_SOCKET', 'NOTIFY_SOCKET',
                'SYSTEMD_EXEC_PID', 'UMBRIEL_DINIT_READY_FD'):
        env.pop(key, None)
    env['LD_LIBRARY_PATH'] = os.pathsep.join(filter(None, (str(bundle/'lib'), env.get('LD_LIBRARY_PATH'))))

    def start(argv, stdin=subprocess.DEVNULL):
        proc = stack.enter_context(subprocess.Popen(argv, env=env, stdin=stdin,
                                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL))
        stack.callback(proc.kill)
        return proc

    def wait_socket(proc, path):
        def ready():
            if proc.poll() is not None:
                raise RuntimeError(f'{Path(proc.args[0]).name} exited with status {proc.returncode}')
            return path.is_socket()
        until(ready, path.name)

    daemon = start([bundle/'display_daemon', anland])
    wait_socket(daemon, anland)
    config = root / 'config.toml'
    config.write_text('[general]\nxwayland = false\nshow_cheatsheet = false\nautostart = []\n')
    compositor = start([bundle/'umbriel', '-c', config])
    wait_socket(compositor, root/'umbriel-wayland-0.sock')
    device = ClipboardConsumer(bundle/'lib/libdisplay_consumer.so', anland, stack)
    env['WAYLAND_DISPLAY'] = str(root/'wayland-0')

    def expect_paste(expected):
        def matches():
            paste = subprocess.run(['wl-paste', '--no-newline', '--type', MIME], env=env,
                                   stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, timeout=3)
            return paste.returncode == 0 and paste.stdout == expected
        until(matches, 'wl-paste to return the exact Anland UTF-8 bytes')

    first = 'Android → Wayland\n日本語, café, 👩🏽‍🚀\n'.encode()
    device.send_clipboard(first)
    expect_paste(first)
    device.expect_clipboard(None, 0.5)

    # Numbered lines detect dropped or reordered pieces across pipe reads/writes.
    # Keep the foreground owner alive until the next Anland selection replaces it.
    local = ''.join(f'{i} Ελληνικά, हिन्दी, 🌍\n' for i in range(4096)).encode()
    with tempfile.TemporaryFile(dir=root) as source:
        source.write(local)
        source.seek(0)
        start(['wl-copy', '--foreground', '--type', 'text/plain'], stdin=source)
    device.expect_clipboard(local, 8)

    replacement = ''.join(f'{i} العربية, e\u0301, 🛰️\n' for i in range(4096)).encode()
    device.send_clipboard(replacement)
    expect_paste(replacement)
    device.expect_clipboard(None, 0.5)
    # A client may own the selection and close its transfer fd without writing
    # any bytes. The compositor must survive and send nothing to Android.
    with tempfile.TemporaryFile(dir=root) as empty:
        start(['wl-copy', '--foreground', '--type', 'text/plain'], stdin=empty)
    device.expect_clipboard(None, 0.5)
    expect_paste(b'')
    after_empty = 'Android → Wayland after an empty selection 🙂\n'.encode()
    device.send_clipboard(after_empty)
    expect_paste(after_empty)
    device.expect_clipboard(None, 0.5)
    print(f'PASS Anland → wl-paste ({len(first)} and {len(replacement)} bytes), '
          f'wl-copy → Anland ({len(local)} bytes), ownership replacement, no echo, '
          'and an empty Wayland selection')


if __name__ == '__main__':
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    with tempfile.TemporaryDirectory(prefix='uclip.', dir='/tmp') as directory, ExitStack() as stack:
        run(Path(sys.argv[1]).resolve(), Path(directory), stack)
