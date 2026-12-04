#!/usr/bin/python3
"""Exercise the built overlay and CLI in a disposable headless Mutter session."""
import json
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tempfile
import time

from PIL import Image

ROOT = Path(__file__).resolve().parent
PTYXIS = ROOT / 'ptyxis-launch'
PWALL = ROOT / 'pwall'


def wait_for(check, label, timeout=8):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        result = check()
        if result:
            return result
        time.sleep(0.03)
    raise AssertionError(f'timed out: {label}')


def tab_worker(directory):
    """Run commands with the real tab's PTY; keep the child live between requests."""
    (directory / 'ready').touch()
    while not (directory / 'stop').exists():
        request = directory / 'request'
        if request.exists():
            args = json.loads(request.read_text())
            request.unlink()
            reply = subprocess.run([PWALL, *args], capture_output=True, text=True, timeout=5)
            pending = directory / 'pending'
            pending.write_text(json.dumps([reply.returncode, reply.stdout, reply.stderr]))
            pending.rename(directory / 'reply')
        time.sleep(0.02)


def call(tab, *args, error=None, accept_loading=False):
    request = tab / 'request'
    pending = tab / 'send'
    reply = tab / 'reply'
    pending.write_text(json.dumps(args))
    pending.rename(request)
    wait_for(reply.exists, f'{tab.name}: {args}')
    code, output, stderr = json.loads(reply.read_text())
    reply.unlink()
    if accept_loading and code == 1 and ('正在初始化' in stderr or '没有找到对应' in stderr):
        return None
    if error:
        assert code == 1 and error in stderr, (args, code, output, stderr)
    else:
        assert code == 0, (args, code, stderr)
    return output


def pool(tab):
    # The terminal may be usable before the async pool and D-Bus endpoint are ready.
    output = wait_for(lambda: call(tab, 'pool', 'list', accept_loading=True), f'{tab.name}: random pool ready')
    return [line.split('\t', 1) for line in output.splitlines() if '\t' in line]


def terminate(proc):
    if proc.poll() is None:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait(timeout=5)


def run_test(directory, mutter):
    home = Path.home()
    wallpapers = home / '壁纸'
    wallpapers.mkdir()
    names = [f'{i}.png' for i in range(1, 7)] + ['席拉.png']
    for i, name in enumerate(names):
        Image.new('RGB', (80 + i, 70), (12, 60, i)).save(wallpapers / name)
    trace = directory / 'wayland.log'
    with (directory / 'mutter.log').open('w') as log, trace.open('w') as wayland:
        compositor = subprocess.Popen([mutter, '--headless', '--wayland', '--no-x11',
                                       '--virtual-monitor=900x700', '--wayland-display=pwall-test'],
                                      stdout=log, stderr=log)
        app = None
        try:
            wait_for((Path(os.environ['XDG_RUNTIME_DIR']) / 'pwall-test').is_socket, 'headless Mutter socket')
            app = subprocess.Popen([PTYXIS, '--preferences'], env=os.environ | {'WAYLAND_DEBUG': 'client'},
                                   stdout=wayland, stderr=wayland)
            wait_for(lambda: 'set_title("Preferences")' in trace.read_text(), 'preferences mapped')

            def open_tab(label, *, window):
                tab = directory / label
                tab.mkdir()
                worker = shlex.join([sys.executable, __file__, '--tab-worker', str(tab)])
                subprocess.run([PTYXIS, '--new-window' if window else '--tab', '--execute', worker],
                               check=True, timeout=8)
                wait_for((tab / 'ready').exists, label)
                return tab

            def closed_windows():
                return sum('xdg_toplevel' in line and '.destroy()' in line for line in trace.read_text().splitlines())

            def close_window(tab):
                before = closed_windows()
                (tab / 'stop').touch()
                wait_for(lambda: closed_windows() > before, f'{tab.name} window closed')

            first = open_tab('first', window=True)
            initial = dict(pool(first))
            catalog = dict(line.split('\t', 1) for line in call(first, 'list').splitlines())
            assert len(initial) == 5 and initial.items() <= catalog.items(), initial
            old = next(iter(initial))
            new = next(index for index in catalog if index not in initial)
            call(first, 'pool', 'add', new, error='已有五张')
            call(first, 'pool', 'replace', old, next(index for index in initial if index != old), error='已在')
            assert dict(pool(first)) == initial
            call(first, 'pool', 'replace', old, new)
            call(first, 'switch', new)
            call(first, 'switch', old, error='至少要有六个标签')
            call(first, 'pool', 'remove', new)
            changed = dict(pool(first))
            assert changed == {i: name for i, name in initial.items() if i != old}
            assert sorted(path.name for path in wallpapers.iterdir()) == sorted(names)

            sibling = open_tab('sibling tab', window=False)
            assert dict(pool(sibling)) == changed
            (sibling / 'stop').touch()
            second = open_tab('second window', window=True)
            assert dict(pool(second)) == changed
            close_window(second)
            assert dict(pool(first)) == changed

            missing = next(iter(changed.values()))
            (wallpapers / missing).unlink()
            assert any(i == '-' and name.startswith(missing) for i, name in pool(first))
            for name in changed.values():
                call(first, 'pool', 'remove', name)
            Image.new('RGB', (99, 80)).save(wallpapers / '新图.png')
            assert pool(first) == []
            call(first, 'switch', error='随机池为空')
            added = '新图.png'
            call(first, 'pool', 'add', added)
            assert [name for _, name in pool(first)] == [added]
            call(first, 'pool', 'remove', added)
            close_window(first)
            assert app.poll() is None, 'preferences should keep the primary instance alive'

            reopened = open_tab('reopened', window=True)
            rerolled = dict(pool(reopened))
            assert len(rerolled) == 5 and missing not in rerolled.values(), rerolled
            close_window(reopened)
            assert app.poll() is None
            assert 'CRITICAL' not in trace.read_text()
            print('PASS: real Ptyxis PTYs, shared pool, capacity, atomic replacement, numbering, empty/missing entries, reset with preferences open')
        except Exception:
            for filename in (trace, directory / 'mutter.log'):
                print(f'--- {filename.name} ---', file=sys.stderr)
                print('\n'.join(filename.read_text().splitlines()[-50:]), file=sys.stderr)
            raise
        finally:
            if app:
                terminate(app)
            terminate(compositor)


def main():
    mutter = shutil.which('mutter')
    dbus_run, dbus_daemon = (shutil.which(tool) for tool in ('dbus-run-session', 'dbus-daemon'))
    if not mutter or not dbus_run or not dbus_daemon or not PWALL.is_file():
        raise SystemExit('Build the project first; install Mutter and dbus-run-session for this test.')
    with tempfile.TemporaryDirectory(prefix='pwall-test-') as directory:
        directory = Path(directory)
        home, runtime, bin_dir = [directory / name for name in ('home', 'runtime', 'bin')]
        for path in (home, runtime, bin_dir):
            path.mkdir(mode=0o700)
        # This private bus has no user systemd manager. Ptyxis can launch the
        # command directly when systemd-run is not found on its private PATH.
        for tool in ('sh', 'bash', 'env', 'id'):
            (bin_dir / tool).symlink_to(shutil.which(tool))
        bus_config = directory / 'dbus.conf'
        # Do not activate host portal services (e.g. the document portal's FUSE mount).
        bus_config.write_text(f'''<busconfig><type>session</type><listen>unix:tmpdir={runtime}</listen>
  <policy context="default"><allow send_destination="*"/><allow receive_sender="*"/>
    <allow own="*"/></policy></busconfig>''')
        env = os.environ | {
            'HOME': str(home), 'XDG_CONFIG_HOME': str(home / 'config'),
            'XDG_CACHE_HOME': str(home / 'cache'), 'XDG_DATA_HOME': str(home / 'data'),
            'XDG_STATE_HOME': str(home / 'state'), 'XDG_RUNTIME_DIR': str(runtime),
            'WAYLAND_DISPLAY': 'pwall-test', 'GSETTINGS_BACKEND': 'memory', 'GTK_A11Y': 'none',
            'GDK_BACKEND': 'wayland', 'GSK_RENDERER': 'cairo', 'GIO_USE_VFS': 'local', 'LC_ALL': 'C.UTF-8',
            'PATH': str(bin_dir),
        }
        for key in ('DISPLAY', 'G_RESOURCE_OVERLAYS', 'LD_PRELOAD'):
            env.pop(key, None)
        subprocess.run([dbus_run, f'--dbus-daemon={dbus_daemon}', f'--config-file={bus_config}',
                        '--', sys.executable, __file__, '--test',
                        str(directory), mutter], env=env, check=True, timeout=60)


if __name__ == '__main__':
    if len(sys.argv) == 3 and sys.argv[1] == '--tab-worker':
        tab_worker(Path(sys.argv[2]))
    elif len(sys.argv) == 4 and sys.argv[1] == '--test':
        run_test(Path(sys.argv[2]), sys.argv[3])
    else:
        main()
