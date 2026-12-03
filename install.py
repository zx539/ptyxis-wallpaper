#!/usr/bin/python3
"""Register or remove the wallpaper overlay for the current user."""
import argparse
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parent
SYSTEM_DESKTOP = Path('/usr/share/applications/org.gnome.Ptyxis.desktop')
HOME = Path.home()
BIN = HOME / '.local/bin'
DATA = Path(os.environ.get('XDG_DATA_HOME') or HOME / '.local/share')
INTEGRATION = ROOT / 'integration'


def paths():
    return {
        BIN / 'ptyxis': ROOT / 'ptyxis-launch',
        BIN / 'pwall': ROOT / 'pwall',
        BIN / 'underground-photo': BIN / 'pwall',
        DATA / 'applications/org.gnome.Ptyxis.desktop': INTEGRATION / SYSTEM_DESKTOP.name,
        DATA / 'dbus-1/services/org.gnome.Ptyxis.service': INTEGRATION / 'org.gnome.Ptyxis.service',
    }


def owned(path, target):
    return path.is_symlink() and (path.parent / path.readlink()).absolute() == target or (
        path.is_symlink() and path.resolve(strict=False) == target.resolve(strict=False)
    )


def desktop_entry():
    launcher = str(BIN / 'ptyxis')
    # Exec values are parsed as a Desktop Entry string, then tokenized.
    launcher = '"' + ''.join(
        '\\\\' + char if char in '"`$' else '\\\\\\\\' if char == '\\'
        else '%%' if char == '%' else char
        for char in launcher
    ) + '"'
    lines = []
    for line in SYSTEM_DESKTOP.read_text(encoding='utf-8').splitlines():
        if line.startswith('Exec='):
            _, separator, arguments = line.removeprefix('Exec=').partition(' ')
            line = 'Exec=' + launcher + separator + arguments
        elif line == 'DBusActivatable=true':
            line = 'DBusActivatable=false'
        lines.append(line)
    return '\n'.join(lines) + '\n'


def refresh_menu():
    tool = shutil.which('update-desktop-database')
    applications = DATA / 'applications'
    if tool and applications.is_dir():
        subprocess.run([tool, applications], check=True)


def install():
    if any(char.isspace() or char == ':' for char in str(ROOT)):
        raise ValueError('项目路径不能包含空白字符或冒号，Ptyxis 启动时要从这里加载库。')
    for path, target in paths().items():
        if (path.is_symlink() or path.exists()) and not owned(path, target):
            raise ValueError(f'已有其他文件或链接：{path}。请先备份并移开它。')

    subprocess.run([sys.executable, '-I', '-c', 'from PIL import Image'], check=True)
    subprocess.run([sys.executable, ROOT / 'build.py'], check=True)
    (HOME / '壁纸').mkdir(exist_ok=True)
    INTEGRATION.mkdir(exist_ok=True)
    desktop = INTEGRATION / SYSTEM_DESKTOP.name
    desktop.write_text(desktop_entry(), encoding='utf-8')
    validate = shutil.which('desktop-file-validate')
    if validate:
        subprocess.run([validate, desktop], check=True)
    service = INTEGRATION / 'org.gnome.Ptyxis.service'
    service.write_text('[D-BUS Service]\nName=org.gnome.Ptyxis\n'
                       f'Exec={shlex.quote(str(BIN / "ptyxis"))} --gapplication-service\n',
                       encoding='utf-8')
    for path, target in paths().items():
        if not owned(path, target):
            path.parent.mkdir(parents=True, exist_ok=True)
            path.symlink_to(target)
    refresh_menu()
    print('已安装。请关闭所有 Ptyxis 窗口，再从应用菜单重新打开。')


def uninstall():
    for path, target in reversed(list(paths().items())):
        if owned(path, target):
            path.unlink()
    refresh_menu()
    print('已移除此项目的用户启动入口，保留壁纸和 Ptyxis 配置。请重新打开 Ptyxis。')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--uninstall', action='store_true', help='移除此项目的用户启动入口')
    if parser.parse_args().uninstall:
        uninstall()
    else:
        install()


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        sys.exit(f'安装脚本：{error}')
