"""Create and Play client (scripts/cnp_client.py) against a real hub on a local port: upload from the
mods folder, browse, install, play from the cloud, the cache's size limit, uninstall, and the lobby
cache that fetches a racer another player used."""
import io
import json
import os
import sys
import tempfile
import threading
import unittest
import zipfile
from contextlib import redirect_stdout
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / 'server'))
sys.path.insert(0, str(ROOT / 'scripts'))
import cnp_client as cc  # noqa: E402
import cnp_hub  # noqa: E402
from graphics_tab import write_archive  # noqa: E402


class _Template:
    flags = 0


def pak(path, logical, filler=32):
    path.parent.mkdir(parents=True, exist_ok=True)
    write_archive(path, [(n, n, 0, b'z' * filler) for n in logical], _Template())


def racer_mod(folder, racer, filler=32):
    pak(folder / f'{racer}.pak', ['sound_samples/vo.igz'], filler)
    pak(folder / 'update3.pak', ['characterlisting.igz', 'looseData/systemData.igz'])


class ClientTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        root = Path(cls.tmp.name)
        cls.hub = cnp_hub.Hub(root / 'hub', admin_token='a')
        cls.server = cnp_hub.serve(cls.hub, '127.0.0.1', 0)
        cls.url = f'http://127.0.0.1:{cls.server.server_address[1]}'
        threading.Thread(target=cls.server.serve_forever, daemon=True).start()
        os.environ.pop('BB_MODS_DIR', None)
        os.environ.pop('BB_PATCHES_CONFIG', None)
        os.environ.pop('BB_CNP_HUB', None)
        # Two players: the uploader and the one who downloads.
        cls.up = cc.Paths(root / 'uploader')
        cls.me = cc.Paths(root / 'player')
        for p, name in ((cls.up, 'creator'), (cls.me, 'racer1')):
            p.mods.mkdir(parents=True)
            cc.set_settings(p, [f'hub={cls.url}'])
            cc.login(p, name)
        racer_mod(cls.up.mods / 'Donald Duck CTR-NF', 'driverdonald')
        racer_mod(cls.up.mods / 'Goofy', 'drivergoofy', filler=200_000)
        pak(cls.up.mods / 'Daisy/archives/t931_daisy_cruiser_mk8.pak', ['maps/octane/t931/zone.igz'])
        pak(cls.up.mods / 'Daisy/archives/update3.pak', ['loosedata/guisystemdata.igz'])
        (cls.up.mods / 'Daisy/mod.json').write_text(json.dumps({'name': 'Daisy Cruiser MK8'}))
        cls.donald = cc.upload(cls.up, 'Donald Duck CTR-NF', 'Donald Duck', fallback='DriverCoco')
        cls.goofy = cc.upload(cls.up, 'Goofy', 'Goofy')
        cls.daisy = cc.upload(cls.up, 'Daisy', 'Daisy Cruiser MK8')

    @classmethod
    def tearDownClass(cls):
        cls.server.shutdown()
        cls.server.server_close()
        cls.tmp.cleanup()

    def test_01_local_menu_lists_and_labels_the_mods(self):
        rows = {r['source']: r for r in cc.local(self.up)['mods']}
        self.assertEqual(rows['Donald Duck CTR-NF']['label'], 'Character')
        self.assertEqual(rows['Daisy']['label'], 'Track')
        self.assertEqual(rows['Donald Duck CTR-NF']['uploaded'], self.donald['id'])
        self.assertEqual(self.donald['category'], 'character')
        self.assertEqual(self.daisy['label'], 'Track')

    def test_02_browse_install_and_uninstall(self):
        listed = cc.browse(self.me, category='character')
        ids = {i['id']: i for i in listed['items']}
        self.assertEqual(ids[self.donald['id']]['state'], 'none')
        result = cc.fetch(self.me, self.donald['id'], 'installed')
        self.assertTrue(result['restart'])
        target = self.me.mods / result['file']
        self.assertTrue(target.is_file())
        self.assertIn('[cnp-', target.name)
        selection = json.loads(self.me.selection.read_text())
        rec = cc.records(self.me)[self.donald['id']]
        self.assertIn(cc.LIBRARY_PREFIX + rec['ident'], selection['enabled'])
        self.assertEqual(cc.browse(self.me, query='donald')['items'][0]['state'], 'installed')
        self.assertIn('driverdonald=drivercoco', self.me.fallbacks.read_text())
        # The downloaded ZIP is a mod the port's loader classifies the same way.
        self.assertEqual(cc.local(self.me)['mods'][0]['category'], 'character')
        cc.uninstall(self.me, self.donald['id'])
        self.assertFalse(target.exists())
        selection = json.loads(self.me.selection.read_text())
        self.assertIn(cc.LIBRARY_PREFIX + rec['ident'], selection['disabled'])

    def test_03_play_from_cloud_is_evicted_over_the_cache_size_but_installs_stay(self):
        cc.fetch(self.me, self.daisy['id'], 'installed')
        cc.fetch(self.me, self.goofy['id'], 'cloud')
        self.assertEqual(cc.state_of(self.me, self.goofy['id']), 'cloud')
        removed = cc.evict(self.me, budget_mb=0)
        self.assertEqual(removed, [self.goofy['id']])
        self.assertEqual(cc.state_of(self.me, self.goofy['id']), 'none')
        self.assertEqual(cc.state_of(self.me, self.daisy['id']), 'installed')
        cc.uninstall(self.me, self.daisy['id'])

    def test_04_lobby_cache_fetches_a_racer_met_online(self):
        self.me.missed.write_text('DriverGoofy\nDriverNobody\nnot a racer\n')
        result = cc.lobby_once(self.me, set())
        self.assertEqual(result['fetched'], [self.goofy['id']])
        self.assertEqual(cc.state_of(self.me, self.goofy['id']), 'lobby')
        self.assertIn('drivergoofy=drivercrash', self.me.fallbacks.read_text())
        # Pressing Install on content the lobby cached keeps it for good.
        self.assertEqual(cc.fetch(self.me, self.goofy['id'], 'installed')['state'], 'installed')
        self.assertEqual(cc.fetch(self.me, self.goofy['id'], 'lobby')['state'], 'installed')
        cc.uninstall(self.me, self.goofy['id'])

    def test_05_roster_loadouts_prefetch(self):
        cc.fetch(self.up, self.donald['id'], 'installed')   # the uploader plays with Donald
        cc.loadout(self.up)
        self.me.roster.write_text('creator\n')
        result = cc.lobby_once(self.me, set())
        self.assertIn(self.donald['id'], result['fetched'])
        cc.uninstall(self.me, self.donald['id'])

    def test_06_lobby_download_off_and_tracks_never_from_lobbies(self):
        cc.set_settings(self.me, ['lobby_download=0'])
        try:
            self.me.missed.write_text('DriverGoofy\n')
            self.assertEqual(cc.lobby_once(self.me, set())['fetched'], [])
        finally:
            cc.set_settings(self.me, ['lobby_download=1'])
        with self.assertRaises(cc.CnpError):
            cc.fetch(self.me, self.daisy['id'], 'lobby')

    def test_07_cli_prints_json_and_errors(self):
        out = io.StringIO()
        with redirect_stdout(out):
            code = cc.main(['--data', str(self.me.data), 'install', 'zzzzzzzzzz'])
        self.assertEqual(code, 1)
        self.assertIn('error', json.loads(out.getvalue()))
        out = io.StringIO()
        with redirect_stdout(out):
            self.assertEqual(cc.main(['--data', str(self.me.data), 'browse', '--category', 'track']), 0)
        self.assertEqual(json.loads(out.getvalue())['items'][0]['label'], 'Track')

    def test_08_settings_are_validated(self):
        with self.assertRaises(cc.CnpError):
            cc.set_settings(self.me, ['public_custom=maybe'])
        self.assertEqual(cc.set_settings(self.me, ['public_custom=fallback'])['public_custom'], 'fallback')
        cc.set_settings(self.me, ['public_custom=show'])

    def test_09_track_install_warns_about_another_update3(self):
        other = self.me.mods / 'Other Track'
        pak(other / 'archives/t990_other.pak', ['maps/x.igz'])
        pak(other / 'archives/update3.pak', ['loosedata/guisystemdata.igz'])
        try:
            result = cc.fetch(self.me, self.daisy['id'], 'installed')
            self.assertIn('update3.pak', result.get('warning', ''))
        finally:
            cc.uninstall(self.me, self.daisy['id'])
            import shutil
            shutil.rmtree(other)


if __name__ == '__main__':
    unittest.main()
