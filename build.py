#!/usr/bin/python3
"""Build the wallpaper module and overlays for the installed Ptyxis binary."""
import hashlib
import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import xml.etree.ElementTree as ET

ROOT = Path(__file__).resolve().parent
PTYXIS = Path('/usr/bin/ptyxis')
PREFIX = '/org/gnome/Ptyxis/'


def extract(name):
    return subprocess.check_output(['gresource', 'extract', PTYXIS, PREFIX + name]).decode()


def patch_tab(original):
    xml = ET.fromstring(original, parser=ET.XMLParser(target=ET.TreeBuilder(insert_comments=True)))
    template = xml.find('./template[@class="PtyxisTab"]')
    container = template.find('./child/object[@class="GtkBox"]')
    if container.find('./child/object[@id="scrolled_window"]/child/object[@id="terminal"]') is None:
        raise ValueError('Ptyxis has an incompatible terminal template')
    old_children = list(container.findall('./child'))
    container.set('class', 'PtyxisWallpaperShell')
    ET.SubElement(ET.SubElement(container, 'style'), 'class', name='ptyxis-image-shell')
    overlay = ET.SubElement(ET.SubElement(container, 'child'), 'object', {'class': 'GtkOverlay'})
    ET.SubElement(overlay, 'property', name='hexpand').text = 'true'
    ET.SubElement(overlay, 'property', name='vexpand').text = 'true'
    ET.SubElement(ET.SubElement(overlay, 'child'), 'object', {'class': 'GtkBox'})
    picture = ET.SubElement(ET.SubElement(overlay, 'child', type='overlay'), 'object', {'class': 'GtkPicture'})
    ET.SubElement(picture, 'property', name='content-fit').text = 'cover'
    ET.SubElement(picture, 'property', name='can-target').text = 'false'
    ET.SubElement(ET.SubElement(picture, 'style'), 'class', name='ptyxis-wallpaper-picture')
    ET.SubElement(ET.SubElement(picture, 'layout'), 'property', name='clip-overlay').text = 'true'
    surface = ET.SubElement(ET.SubElement(overlay, 'child', type='overlay'), 'object', {'class': 'GtkBox'})
    ET.SubElement(surface, 'property', name='orientation').text = 'vertical'
    ET.SubElement(ET.SubElement(surface, 'style'), 'class', name='ptyxis-image-surface')
    ET.SubElement(ET.SubElement(surface, 'layout'), 'property', name='measure').text = 'true'
    for child in old_children:
        container.remove(child)
        surface.append(child)
    # Reuse the installed template, including all signals, properties and bindings.
    return original[:original.index('<interface')] + ET.tostring(xml, encoding='unicode')


def patch_window(original):
    xml = ET.fromstring(original, parser=ET.XMLParser(target=ET.TreeBuilder(insert_comments=True)))
    menu = xml.find('./menu[@id="primary_menu"]')
    for section in menu.findall('section'):
        for index, item in enumerate(section):
            if item.findtext('./attribute[@name="action"]') == 'win.preferences':
                entry = ET.Element('item')
                ET.SubElement(entry, 'attribute', name='label').text = '壁纸…'
                ET.SubElement(entry, 'attribute', name='action').text = 'wallpaper.manage'
                section.insert(index, entry)
                return original[:original.index('<interface')] + ET.tostring(xml, encoding='unicode')
    raise ValueError('Ptyxis has an incompatible main menu')


def main():
    digest = hashlib.sha256(PTYXIS.read_bytes()).hexdigest()
    tab = patch_tab(extract('ptyxis-tab.ui'))
    window = patch_window(extract('ptyxis-window.ui'))
    css = f'@import url("{(ROOT / "background.css").as_uri()}");\n\n' + extract('style.css')
    libs = shlex.split(subprocess.check_output(['pkg-config', '--cflags', '--libs', 'gio-unix-2.0'], text=True))
    with tempfile.TemporaryDirectory(prefix='.build-', dir=ROOT) as staging:
        tmp = Path(staging)
        output = tmp / 'wallpaper.so'
        subprocess.run([
            'gcc', '-std=gnu11', '-fPIC', '-shared', '-O2', '-Wall', '-Wextra', '-Werror',
            '-Wl,-z,defs,-z,relro,-z,now', f'-DWALLPAPER_DECODER="{ROOT / "decode.py"}"',
            '-o', output, ROOT / 'wallpaper.c', ROOT / 'catalog.c', ROOT / 'pool.c', ROOT / 'control.c',
            *libs, '-l:libgtk-4.so.1', '-l:libadwaita-1.so.0', '-l:libvte-2.91-gtk4.so.0',
        ], check=True)
        cli = tmp / 'pwall'
        subprocess.run([
            'gcc', '-std=gnu11', '-O2', '-Wall', '-Wextra', '-Werror',
            '-o', cli, ROOT / 'pwall.c', ROOT / 'catalog.c', *libs,
        ], check=True)
        resources = ROOT / 'resources'
        resources.mkdir(exist_ok=True)
        for name, data in [('ptyxis-tab.ui', tab), ('ptyxis-window.ui', window), ('style.css', css)]:
            (tmp / name).write_text(data)
            os.replace(tmp / name, resources / name)
        os.replace(output, ROOT / 'wallpaper.so')
        os.replace(cli, ROOT / 'pwall')
        (tmp / 'ptyxis.sha256').write_text(f'{digest}  {PTYXIS}\n')
        os.replace(tmp / 'ptyxis.sha256', ROOT / 'ptyxis.sha256')
    print('Built the wallpaper overlay for', PTYXIS)


if __name__ == '__main__':
    main()
