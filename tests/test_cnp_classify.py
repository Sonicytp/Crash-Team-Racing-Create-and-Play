"""Create and Play: mods in the mods folder get the right category (scripts/cnp_classify.py).

The archives are small synthetic IGA files with the same logical paths as the game's (checked against
the USA 1.21 dump's kartcrash.pak, kartcustomization_wheels_kartcrash.pak, kartcrash_decals.pak,
stickers.pak, colorschemes.pak, drivercoco*.pak)."""
import json
import sys
import tempfile
import unittest
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / 'scripts'))
import cnp_classify as cc  # noqa: E402
from graphics_tab import write_archive  # noqa: E402


class _Template:
    flags = 0


def pak(path, logical):
    path.parent.mkdir(parents=True, exist_ok=True)
    write_archive(path, [(name, name, 0, b'x' * 16) for name in logical], _Template())
    return path


class Classify(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.mods = Path(self.tmp.name) / 'mods'
        self.mods.mkdir()

    def tearDown(self):
        self.tmp.cleanup()

    def one(self, name):
        rows = {r['source']: r for r in cc.scan(self.mods)}
        return rows[name]

    def test_new_racer_is_a_character_and_lobby_safe(self):
        mod = self.mods / 'Sonic'
        pak(mod / 'archives/driversonic.pak', ['sound_samples/wavs/VO/English/Racer/VO_Sonic_01.igz'])
        pak(mod / 'archives/update4.pak', ['loosedata/systemdata.igz', 'characterlisting.igz'])
        row = self.one('Sonic')
        self.assertEqual((row['category'], row['label']), ('character', 'Character'))
        self.assertEqual(row['racers'], ['driversonic'])
        self.assertTrue(row['lobby_safe'])

    def test_outfit_for_a_stock_racer_is_a_skin(self):
        mod = self.mods / 'Coco Summer'
        pak(mod / 'archives/drivercoco_outfit_summer_skins.pak',
            ['outfits/skins/DriverCoco_Outfit_Summer_skins.igz', 'actors_stripped/Drivers/Coco_Summer_Lod1_stripped.igz'])
        row = self.one('Coco Summer')
        self.assertEqual(row['category'], 'skin')
        self.assertEqual(row['racers'], [])
        self.assertTrue(row['lobby_safe'])

    def test_kart_pieces_by_archive_and_by_content(self):
        pak(self.mods / 'Wheels/archives/kartcustomization_wheels_kartcrash.pak',
            ['materialinstances/Actors/Octane/Vehicles/KartBase/KartBase_Wheel_materials,KartCrash_Wheel_R_Lod1,3.igz'])
        pak(self.mods / 'Decal/archives/kartcrash_decals.pak',
            ['materialinstances/Actors/Octane/Vehicles/KartCrash_decals/KartCrash_Decal_04_materials.igz'])
        # A renamed archive is still recognised by what it holds.
        pak(self.mods / 'Stickers/archives/update5.pak',
            ['textures/ColorMap,textures@!actors!Octane!Vehicles!Stickers!Sticker_Mine`tga,111.igz'])
        pak(self.mods / 'Paint/archives/colorschemes.pak',
            ['materialinstances/Actors/Octane/Vehicles/ColorSchemes/KartColorScheme_Gold_materials.igz'])
        pak(self.mods / 'Body/archives/kartrocket.pak', ['models/Actors/Octane/Vehicles/KartRocket/KartRocket.igz'])
        expected = {'Wheels': 'Wheels', 'Decal': 'Decal', 'Stickers': 'Sticker', 'Paint': 'Paint', 'Body': 'Kart Body'}
        for name, shown in expected.items():
            row = self.one(name)
            self.assertEqual((row['category'], row['label']), ('kart', shown), name)
            self.assertTrue(row['lobby_safe'], name)

    def test_track_package_and_level_archive(self):
        mod = self.mods / 'nbc'
        pak(mod / 'archives/t929_neo_bowser_city.pak', ['maps/octane/t929/level.igz'])
        (mod / 'track.json').write_text(json.dumps({'id': 'neo_bowser_city', 'names': {'en': 'Neo Bowser City'}}))
        row = self.one('nbc')
        self.assertEqual(row['category'], 'track')
        self.assertEqual(row['name'], 'Neo Bowser City')
        self.assertIn('t929_neo_bowser_city', row['tracks'])
        self.assertFalse(row['lobby_safe'])

    def test_standalone_xml_is_a_code_patch(self):
        (self.mods / 'InputDisplay.xml').write_text('<Patch><Metadata/></Patch>')
        row = self.one('InputDisplay.xml')
        self.assertEqual(row['category'], 'patch')
        self.assertTrue(row['has_code'])
        self.assertFalse(row['lobby_safe'])

    def test_hud_package_with_code_keeps_hud_and_is_not_lobby_safe(self):
        folder = Path(self.tmp.name) / 'src'
        pak(folder / 'archives/update3.pak', ['ui/octane_hud_speedometer.igz'])
        (folder / 'patches').mkdir()
        (folder / 'patches/gauge.xml').write_text('<Patch/>')
        (folder / 'mod.json').write_text(json.dumps({'name': 'CNK Drift Gauge', 'patches': ['patches/gauge.xml']}))
        with zipfile.ZipFile(self.mods / 'gauge.zip', 'w') as z:
            for path in folder.rglob('*'):
                if path.is_file():
                    z.write(path, path.relative_to(folder).as_posix())
        row = self.one('gauge.zip')
        self.assertEqual(row['category'], 'hud')
        self.assertEqual(row['name'], 'CNK Drift Gauge')
        self.assertIn('code', row['tags'])
        self.assertFalse(row['lobby_safe'])

    def test_character_in_a_zip(self):
        folder = Path(self.tmp.name) / 'zsrc'
        pak(folder / 'Mario v2/archives/drivermario.pak', ['sound_samples/x.igz'])
        with zipfile.ZipFile(self.mods / 'mario_v2.zip', 'w') as z:
            for path in folder.rglob('*'):
                if path.is_file():
                    z.write(path, path.relative_to(folder).as_posix())
        row = self.one('mario_v2.zip')
        self.assertEqual(row['category'], 'character')
        self.assertEqual(row['racers'], ['drivermario'])
        self.assertEqual(row['name'], 'Mario v2')

    def test_broken_input_is_reported_not_raised(self):
        (self.mods / 'broken.zip').write_bytes(b'not a zip')
        row = self.one('broken.zip')
        self.assertEqual(row['category'], 'other')
        self.assertTrue(row['problems'])
        self.assertFalse(row['lobby_safe'])

    def test_mod_state_is_skipped(self):
        (self.mods / 'mod-state').mkdir()
        self.assertEqual(cc.scan(self.mods), [])

    def test_known_heroes_make_a_racer_stock(self):
        pak(self.mods / 'Spyro/archives/driverspyro.pak', ['sound_samples/x.igz'])
        rows = cc.scan(self.mods, known_heroes='DriverCrash,DriverSpyro')
        self.assertEqual(rows[0]['category'], 'skin')

    def test_format2_track_package_and_update3_conflicts(self):
        # Like Daisy Cruiser MK8: mod.json + archives/t931_*.pak + a whole archives/update3.pak.
        for name, level in (('daisy', 't931_daisy_cruiser_mk8'), ('other', 't932_other_track')):
            mod = self.mods / name
            pak(mod / f'archives/{level}.pak', [f'maps/octane/{level}/{level}_zoneinfo.igz'])
            pak(mod / 'archives/update3.pak', ['loosedata/guisystemdata.igz', 'ui/octane_levelselect_proto.igz'])
            (mod / 'mod.json').write_text(json.dumps({'schemaVersion': 2, 'name': name.title(), 'patches': []}))
        # Like Donald Duck: loose driver paks + a racer registration in update3.pak.
        for racer in ('donald', 'goofy'):
            mod = self.mods / racer
            pak(mod / f'driver{racer}.pak', ['sound_samples/x.igz'])
            pak(mod / 'update3.pak', ['characterlisting.igz', 'looseData/systemData.igz', 'ui/hud.igz'])
        rows = cc.scan(self.mods)
        by = {r['source']: r for r in rows}
        self.assertEqual(by['daisy']['category'], 'track')
        self.assertEqual(by['daisy']['tags'], [])
        self.assertEqual(by['daisy']['replaces'], ['archives/update3.pak'])
        self.assertEqual(by['donald']['category'], 'character')
        self.assertNotIn('hud', by['donald']['tags'])
        clash = cc.conflicts(rows)
        self.assertEqual(clash, {'daisy': ['other'], 'other': ['daisy']})


if __name__ == '__main__':
    unittest.main()
