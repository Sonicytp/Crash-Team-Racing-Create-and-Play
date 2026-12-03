"""Create and Play hub (server/cnp_hub.py): accounts, upload, classification, browse, download, racer
claims and the safety checks, over real HTTP on a local port."""
import hashlib
import io
import json
import sys
import tempfile
import threading
import unittest
import urllib.error
import urllib.request
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / 'server'))
sys.path.insert(0, str(ROOT / 'scripts'))
import cnp_hub  # noqa: E402
from graphics_tab import write_archive  # noqa: E402


class _Template:
    flags = 0


def pak_bytes(logical):
    with tempfile.TemporaryDirectory() as d:
        p = Path(d) / 'x.pak'
        write_archive(p, [(n, n, 0, b'y' * 32) for n in logical], _Template())
        return p.read_bytes()


def package(files):
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, 'w') as z:
        for name, data in files.items():
            z.writestr(name, data)
    return buf.getvalue()


def character(racer='driverdonald'):
    return package({f'Mod/{racer}.pak': pak_bytes(['sound_samples/vo.igz']),
                    'Mod/update3.pak': pak_bytes(['characterlisting.igz', 'looseData/systemData.igz'])})


PNG = b'\x89PNG\r\n\x1a\n' + b'\0' * 64


class HubTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.hub = cnp_hub.Hub(cls.tmp.name, admin_token='admin-secret', max_upload=50 * 1024 * 1024)
        cls.server = cnp_hub.serve(cls.hub, '127.0.0.1', 0)
        cls.base = f'http://127.0.0.1:{cls.server.server_address[1]}/api/v1'
        threading.Thread(target=cls.server.serve_forever, daemon=True).start()
        cls.alice = cls.call('POST', '/accounts', {'name': 'alice'})['token']
        cls.bob = cls.call('POST', '/accounts', {'name': 'bob_99'})['token']

    @classmethod
    def tearDownClass(cls):
        cls.server.shutdown()
        cls.server.server_close()
        cls.tmp.cleanup()

    @classmethod
    def call(cls, method, path, body=None, token=None, raw=None, expect=None):
        data = raw if raw is not None else (json.dumps(body).encode() if body is not None else None)
        req = urllib.request.Request(cls.base + path, data=data, method=method)
        if token:
            req.add_header('Authorization', 'Bearer ' + token)
        if data is not None:
            req.add_header('Content-Type', 'application/octet-stream' if raw is not None else 'application/json')
        try:
            with urllib.request.urlopen(req, timeout=10) as r:
                payload = r.read()
                status = r.status
                kind = r.headers.get('Content-Type', '')
        except urllib.error.HTTPError as e:
            payload, status, kind = e.read(), e.code, 'application/json'
        if expect is not None and status != expect:
            raise AssertionError(f'{method} {path}: {status} {payload[:300]!r}')
        return json.loads(payload) if 'json' in kind else payload

    def share(self, token, blob, name='Donald Duck', category='character', fallback='drivercrash', thumb=True):
        meta = {'name': name, 'description': 'Quack', 'category': category, 'fallback': fallback,
                'sha256': hashlib.sha256(blob).hexdigest(), 'size': len(blob)}
        draft = self.call('POST', '/content', meta, token, expect=201)
        self.call('PUT', f'/content/{draft["id"]}/upload?version={draft["version"]}', token=token, raw=blob, expect=200)
        if thumb:
            self.call('PUT', f'/content/{draft["id"]}/thumb', token=token, raw=PNG, expect=200)
        return draft, self.call('POST', f'/content/{draft["id"]}/publish?version={draft["version"]}', {}, token)

    def test_upload_browse_download_and_racer_lookup(self):
        blob = character('driverdonald')
        draft, item = self.share(self.alice, blob)
        self.assertEqual(item['category'], 'character')
        self.assertEqual(item['racers'], ['driverdonald'])
        self.assertTrue(item['lobby_safe'])
        self.assertTrue(item['thumb'])
        listed = self.call('GET', '/content?category=character&q=donald', expect=200)
        self.assertIn(draft['id'], [i['id'] for i in listed['items']])
        self.assertEqual(self.call('GET', f'/content/{draft["id"]}/file', expect=200), blob)
        self.assertEqual(self.call('GET', f'/content/{draft["id"]}', expect=200)['downloads'], 1)
        self.assertEqual(self.call('GET', f'/content/{draft["id"]}/thumb', expect=200), PNG)
        racer = self.call('GET', '/racers/DriverDonald', expect=200)
        self.assertEqual((racer['id'], racer['fallback']), (draft['id'], 'drivercrash'))

    def test_racer_name_belongs_to_the_first_publisher(self):
        self.share(self.alice, character('drivergoofy'), name='Goofy')
        _, refused = self.share(self.bob, character('drivergoofy'), name='Goofy 2')
        self.assertIn('already belongs', refused['error'])
        # The owner may publish a new version.
        first = self.call('GET', '/racers/drivergoofy', expect=200)['id']
        meta = {'name': 'Goofy', 'category': 'character', 'sha256': hashlib.sha256(character('drivergoofy') + b'').hexdigest(),
                'size': len(character('drivergoofy'))}
        update = self.call('POST', f'/content/{first}', meta, self.alice, expect=201)
        self.assertEqual(update['version'], 2)

    def test_unsafe_packages_are_refused(self):
        for files, why in ((
                {'Mod/driverevil.pak': pak_bytes(['x.igz']), 'Mod/run.exe': b'MZ'}, 'not allowed'), (
                {'../escape.pak': pak_bytes(['x.igz'])}, 'unsafe path'), (
                {'mod.json': b'{}', 'patches/a.xml': b'<Patch/>', 'archives/update3.pak': pak_bytes(['ui/a.igz'])},
                'executable patches'), (
                {'readme.txt': b'hello'}, 'no game files')):
            _, result = self.share(self.alice, package(files), name='Bad', category='other', thumb=False)
            self.assertIn(why, result.get('error', ''), files)

    def test_wrong_category_is_refused_and_bad_checksum_rejected(self):
        track = package({'archives/t950_test_track.pak': pak_bytes(['maps/octane/t950/zone.igz'])})
        _, result = self.share(self.alice, track, name='Not a racer', category='character', thumb=False)
        self.assertIn('is a Track', result['error'])
        blob = character('driverbroken')
        meta = {'name': 'Broken', 'category': 'character', 'sha256': '0' * 64, 'size': len(blob)}
        draft = self.call('POST', '/content', meta, self.alice, expect=201)
        result = self.call('PUT', f'/content/{draft["id"]}/upload?version=1', token=self.alice, raw=blob)
        self.assertIn('checksum', result['error'])

    def test_permissions_loadouts_reports_and_admin(self):
        draft, _ = self.share(self.alice, character('driverdaisy'), name='Daisy')
        cid = draft['id']
        self.assertIn('only the uploader', self.call('DELETE', f'/content/{cid}', token=self.bob)['error'])
        self.assertIn('sign in', self.call('POST', '/content', {'name': 'x'})['error'])
        self.call('PUT', '/loadout', {'content': [cid]}, self.alice, expect=200)
        self.assertEqual(self.call('GET', '/loadouts?names=alice,nobody', expect=200), {'alice': [cid]})
        self.call('POST', f'/content/{cid}/report', {'reason': 'test'}, self.bob, expect=200)
        self.call('POST', f'/admin/hide/{cid}', {'hidden': True}, 'admin-secret', expect=200)
        self.call('GET', f'/content/{cid}', expect=404)
        self.call('POST', f'/admin/hide/{cid}', {'hidden': False}, 'admin-secret', expect=200)
        self.call('DELETE', f'/content/{cid}', token=self.alice, expect=200)
        self.call('GET', '/racers/driverdaisy', expect=404)

    def test_account_rules(self):
        self.assertIn('taken', self.call('POST', '/accounts', {'name': 'ALICE'})['error'])
        self.assertIn('3-16', self.call('POST', '/accounts', {'name': 'a b'})['error'])
        self.assertEqual(self.call('GET', '/me', token=self.bob, expect=200)['name'], 'bob_99')
        info = self.call('GET', '/info', expect=200)
        self.assertFalse(info['allow_code'])
        self.assertIn('character', info['categories'])


if __name__ == '__main__':
    unittest.main()
