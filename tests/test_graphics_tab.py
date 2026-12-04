"""Graphics tab and Custom Content menu checks; BB_TEST_GAME enables tests against a local 1.21 edition."""
from paths import ROOT
import contextlib
import io
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

import graphics_tab
import content_button
from igz_file import Igz
from prepare import parse_self


class GraphicsCacheTests(unittest.TestCase):
    def test_cache_tracks_helpers_and_archive_changes_without_manual_version(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            game, out = root / 'game', root / 'out'
            archive = game / 'archives/update.pak'
            archive.parent.mkdir(parents=True)
            archive.write_bytes(b'original')
            made = []

            def build(game, dest, dump, **_):
                dest.parent.mkdir(parents=True, exist_ok=True)
                dest.write_bytes(b'generated')
                made.append(dest)

            def invoke():
                with mock.patch.object(sys, 'argv', ['graphics_tab', str(game), '--out', str(out)]), \
                     contextlib.redirect_stdout(io.StringIO()):
                    graphics_tab.main()

            with mock.patch.object(graphics_tab, 'build', side_effect=build):
                invoke()
                first = made[-1]
                invoke()
                self.assertEqual(len(made), 1)
                read = Path.read_bytes
                def changed(path):
                    data = read(path)
                    return data + b'\n# changed helper' if path.name == 'content_button.py' else data
                with mock.patch.object(Path, 'read_bytes', changed):
                    invoke()
                self.assertEqual(len(made), 2)
                self.assertNotEqual(first, made[-1])
                self.assertFalse(first.exists())
                # Same-size replacements must invalidate the old archive fingerprint.
                archive.write_bytes(b'replaced')
                invoke()
                self.assertEqual(len(made), 3)
                current = made[-1]
            archive.write_bytes(b'another!')
            with mock.patch.object(graphics_tab, 'build', side_effect=ValueError('failed build')):
                invoke()
            self.assertTrue(current.is_file())


class GraphicsTabTests(unittest.TestCase):
    def test_arabic_menu_labels_are_localized_and_fit_original_slots(self):
        import unicodedata
        self.assertEqual(unicodedata.normalize('NFKC', graphics_tab.LABELS['ar']), 'الرسوميات')
        self.assertLessEqual(len(graphics_tab.LABELS['ar'].encode()), 34)

    def test_custom_content_labels_cover_every_menu_language(self):
        self.assertLessEqual(set(graphics_tab.LABELS), set(graphics_tab.CONTENT_LABELS))
        for label, hint in graphics_tab.CONTENT_LABELS.values():
            self.assertTrue(label and hint and '\0' not in label + hint)

    def test_custom_content_icon_texture(self):
        texture = graphics_tab.content_icon()
        self.assertEqual(texture[:4], b'\x01ZGI')
        self.assertIn(graphics_tab.CONTENT_ICON_NAME.encode(), texture)

    def test_labels_preserve_string_positions(self):
        for label in graphics_tab.LABELS.values():
            original = b'prefix\0' + b'Language selection padding'.ljust(34, b' ') + b'\0\0' + graphics_tab.ANCHOR + b'\0Gameplay\0'
            changed = graphics_tab.relabel(original, label)
            self.assertEqual(len(changed), len(original))
            self.assertEqual(changed.count(b'\0'), original.count(b'\0'))
            self.assertEqual(changed.index(graphics_tab.ANCHOR), original.index(graphics_tab.ANCHOR))
            self.assertTrue(changed.endswith(b'\0Gameplay\0'))

    def test_linux_prepares_graphics_for_both_regions(self):
        script = (ROOT / 'run.sh').read_text()
        start = script.index('unset BB_GRAPHICS_TAB_ARCHIVE')
        end = script.index('\nfi', start) + 3
        block = script[start:end]
        wrapper = script[script.index('startup_python() {'):].split('\n}\n', 1)[0] + '\n}\n'
        setup = '''set -eu
title_id=$1; app_version=$2; game=game; out=out; BB_CONFIG=config
prepare_test() { echo 'archives/update3.pak=graphics.pak'; }
PYTHON=prepare_test
'''
        for title, version, expected in (('CUSA13795', '01.21', 'graphics.pak'),
                                          ('CUSA14876', '01.21', 'graphics.pak'),
                                          ('CUSA14876', '01.00', '')):
            result = subprocess.run(['bash', '-c', setup + wrapper + block +
                                     '\nprintf "%s" "${BB_GRAPHICS_TAB_ARCHIVE:-}"',
                                     'test', title, version], text=True, capture_output=True, check=True)
            self.assertEqual(result.stdout, expected)

    @unittest.skipUnless(os.environ.get('BB_TEST_GAME'), 'requires a local USA/EU 1.21 game dump')
    def test_real_graphics_and_quit_archive(self):
        game = Path(os.environ['BB_TEST_GAME'])
        with tempfile.TemporaryDirectory() as tmp, contextlib.redirect_stdout(io.StringIO()):
            dest = Path(tmp) / 'update3.pak'
            graphics_tab.build(game, dest, Path(tmp) / 'dump')
            archive = graphics_tab.Archive(dest)
            # Closed before the folder goes (Windows cannot delete an open file).
            with archive.f:
                files = {archive.logical(i).lower(): archive.read(i) for i in range(len(archive.names))}
            for name in ('ui/octane_options_menu.igz', 'ui/octane_mainmenu.igz'):
                self.assertIn(name, files)
            options = Igz(files['ui/octane_options_menu.igz'])
            self.assertEqual(struct.unpack_from('<f', options.data, 0x1370 + 0xe0)[0], 1.0)
            main = Igz(files['ui/octane_mainmenu.igz'])
            online_name = 'Octane/Octane_OnlineLobby/Octane_OnlineLobby'
            self.assertEqual(sum(main.string_at(s) == content_button.LEVEL for s in main.sites['RSTT']), 1)
            self.assertGreaterEqual(sum(main.string_at(s) == online_name for s in main.sites['RSTT']), 1)
            # The menu names no texture of the port's: the icon is the materials file's.
            self.assertFalse(any('cnpplus' in s for s in main.strings))
            materials = Igz(files[graphics_tab.ICON_MATERIALS])
            self.assertIn('GuiStandard_diffuse,textures@!ui!Octane!Icons!octane_ui_ico_cnpplus`tga,101',
                          materials.strings)
            # Pit Stop -> Custom Content -> Highscores.
            self.assertEqual(main.u64(0x5fb0 + 0x118), 0x41d0)
            self.assertEqual((main.u64(0x5988 + 0x110), main.u64(0x5988 + 0x118)), (0x40b0, 0x3f90))
            self.assertEqual(struct.unpack_from('<2f', main.data, 0x41d0 + 0x60), (18.0, 157.5))
            self.assertIn(graphics_tab.CONTENT_ICON_FILE.lower(), files)
            graph_name = f'vsc/common/ui/octane_buttons/{content_button.NAME.lower()}.igz'
            self.assertIn(graph_name, files)
            self.assertNotIn(content_button.SOURCE, files)
            graph = Igz(files[graph_name])
            for table, kind in graph.objects():
                if kind == 'igNameList':
                    start = graph.u64(table + 32)
                    for i in range(graph.u32(table + 12)):
                        entry = start + i * 16
                        self.assertEqual(graph.u32(entry + 8), graphics_tab.fnv1a(graph.string_at(entry)))
            self.assertEqual(graph.u64(0x1d78 + 0x18), content_button.LOAD_MAP)
            self.assertEqual(graph.u64(0x1d78 + 0x20), content_button.LOAD_MAP)
            self.assertEqual(graph.u64(content_button.LOAD_MAP + content_button.NEXT), content_button.RESTORE)
            for language, label in graphics_tab.LABELS.items():
                key = f'ui/octane_options_menu_{language}.lng'
                if key not in files:
                    continue
                text = Igz(files[key])
                i = text.strings.index(graphics_tab.ANCHOR.decode())
                self.assertEqual(text.strings[i - 1].strip(), label)
                menu_text = Igz(files[f'ui/octane_mainmenu_{language}.lng'])
                labels = {menu_text.string_at(s) for s in menu_text.sites['RSTT']}
                self.assertIn(graphics_tab.CONTENT_LABELS[language][0], labels)


@unittest.skipUnless(sys.platform.startswith('linux') and shutil.which('c++'), 'requires Linux and a C++ compiler')
class GraphicsHookTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory(prefix='graphics-hook-test-')
        cls.addClassCleanup(cls.tmp.cleanup)
        cls.exe = Path(cls.tmp.name) / 'graphics-test'
        subprocess.run(['c++', '-std=c++20', '-O2', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-pthread',
                        '-I' + str(ROOT / 'gpu/shadps4'), str(ROOT / 'tests/test_graphics_tab.cpp'),
                        '-o', str(cls.exe)], check=True, capture_output=True)

    def test_synthetic_regions_and_rejection(self):
        subprocess.run([str(self.exe)], check=True, capture_output=True)

    @unittest.skipUnless(os.environ.get('BB_TEST_GAME'), 'requires a local USA/EU 1.21 game dump')
    def test_real_hook_installation(self):
        game = Path(os.environ['BB_TEST_GAME'])
        elf, _, headers, *_ = parse_self((game / 'eboot.bin').read_bytes())
        loads = [p for p in headers if p['type'] in (1, 0x61000010)]
        image = bytearray(max(p['vaddr'] + p['memsz'] for p in loads))
        for p in loads:
            image[p['vaddr']:p['vaddr'] + p['filesz']] = elf[p['offset']:p['offset'] + p['filesz']]
        path = Path(self.tmp.name) / 'image.bin'
        path.write_bytes(image)
        shift = '0' if image[0x10de0c9:0x10de0ce] == bytes.fromhex('e8 42 7f f5 ff') else '10'
        subprocess.run([str(self.exe), str(path), shift], check=True, capture_output=True)


if __name__ == '__main__':
    unittest.main()
