#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Create and Play: the game's side of the content hub (server/cnp_hub.py).

The in-game Custom Content screen (gpu/shim/cnp_content.cpp) runs this as a command and reads one JSON
object from its output; the launcher (run.py) runs it before and during a session. Nothing here runs
inside the game process, and nothing downloaded is ever executed: content goes into the mods folder as
the ZIP the hub has, checked by SHA-256, and the port's own mod loader takes it from there at the next
launch (mods are mounted at startup).

Three ways content arrives, recorded in mod-state/cnp-content.json:

  installed   the player pressed Install: kept until they uninstall it
  cloud       the player pressed Play: kept while it is used, removed first when the cloud cache is
              over its size (cnp.json cache_mb, least recently used first)
  lobby       another player's racer met in an online lobby (the VRChat-style cache): only content the
              hub marks lobby_safe (racers and skins, no executable patches), only with lobby_download
              on; removed like cloud content

Files beside bbport.ini (the data folder):
  cnp.json             settings: hub, public_custom, default_fallback, cache_mb, lobby_download
  cnp_account.json     the hub account's token: like ryunet_online.key, never share it
  cnp_fallbacks.txt    racer=fallback lines the game reads (src/runtime_cnp.c)
  cnp_lobby_missed.txt racers the game met and could not show (written by the game, read by `lobby`)
  cnp_lobby_roster.txt the online room's players (written by the game, read by `lobby`)
  cnp-cache/           thumbnails and downloads in progress

Commands (all print one JSON object; errors: {"error": "..."} and exit code 1):
  status | settings [--set key=value ...] | login NAME [--invite CODE]
  browse [--category C] [--query Q] [--sort new|popular|name] [--page N]
  thumb ID | install ID [--accept-code] | play ID | uninstall ID
  local | upload SOURCE --name NAME [--category C] [--description D] [--fallback DriverCrash] [--thumb PNG]
  loadout | fallbacks | lobby [--watch --until-pid PID]
"""
import argparse
import hashlib
import http.client
import json
import os
import re
import shutil
import sys
import tempfile
import time
import urllib.error
import urllib.parse
import urllib.request
import zipfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import cnp_classify  # noqa: E402

API = '/api/v1'
USER_AGENT = 'CreateAndPlay/0.1'
LIBRARY_PREFIX = 'OCTR-Mod-Library.xml/Mod: '
DEFAULTS = {
    'hub': 'http://127.0.0.1:8095',
    'public_custom': 'show',          # show | fallback: other players' custom racers in public lobbies
    'default_fallback': 'DriverCrash',  # what a custom racer this game cannot show becomes
    'cache_mb': 4096,                 # cloud + lobby content kept at most
    'lobby_download': True,           # fetch racers met in lobbies for the next session
}
RACER = re.compile(r'Driver[A-Za-z0-9]{1,30}\Z', re.I)
ID = re.compile(r'[a-z0-9]{10}\Z')
MODES = ('installed', 'cloud', 'lobby')


class CnpError(Exception):
    pass


# ---- where things are ----
class Paths:
    def __init__(self, data):
        self.data = Path(data)
        self.mods = Path(os.environ.get('BB_MODS_DIR') or self.data / 'mods')
        self.state = self.mods.parent / 'mod-state'
        self.selection = Path(os.environ.get('BB_PATCHES_CONFIG') or self.data / 'patches.json')
        self.settings = self.data / 'cnp.json'
        self.account = self.data / 'cnp_account.json'
        self.records = self.state / 'cnp-content.json'
        self.uploads = self.state / 'cnp-uploads.json'
        self.cache = self.data / 'cnp-cache'
        self.fallbacks = self.data / 'cnp_fallbacks.txt'
        self.missed = self.data / 'cnp_lobby_missed.txt'
        self.roster = self.data / 'cnp_lobby_roster.txt'
        self.game = Path(os.environ['BB_GAME_DIR']) if os.environ.get('BB_GAME_DIR') else None


def read_json(path, default):
    try:
        value = json.loads(Path(path).read_text(encoding='utf-8'))
        return value if isinstance(value, type(default)) else default
    except (OSError, ValueError):
        return default


def write_json(path, value):
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_name(path.name + '.tmp')
    tmp.write_text(json.dumps(value, indent=1), encoding='utf-8')
    os.replace(tmp, path)


def settings(p):
    value = dict(DEFAULTS)
    value.update({k: v for k, v in read_json(p.settings, {}).items() if k in DEFAULTS})
    if os.environ.get('BB_CNP_HUB'):
        value['hub'] = os.environ['BB_CNP_HUB']
    value['hub'] = value['hub'].rstrip('/')
    return value


def set_settings(p, pairs):
    value = read_json(p.settings, {})
    for pair in pairs:
        key, sep, raw = pair.partition('=')
        if not sep or key not in DEFAULTS:
            raise CnpError(f'unknown setting {key!r}')
        if key == 'public_custom' and raw not in ('show', 'fallback'):
            raise CnpError('public_custom is show or fallback')
        if key == 'default_fallback' and not RACER.match(raw):
            raise CnpError('default_fallback is a racer name like DriverCrash')
        if key == 'hub' and not re.match(r'https?://[A-Za-z0-9.\-]+(:\d+)?(/[A-Za-z0-9._~/-]*)?\Z', raw):
            raise CnpError('hub is an http(s):// address')
        if key == 'cache_mb':
            raw = max(256, min(1 << 20, int(raw)))
        if key == 'lobby_download':
            raw = raw in ('1', 'true', 'on', 'yes')
        value[key] = raw
    write_json(p.settings, value)
    return settings(p)


# ---- the hub ----
class Hub:
    def __init__(self, base, token=None, timeout=15):
        self.base = base.rstrip('/')
        self.token = token
        self.timeout = timeout

    def url(self, path):
        return self.base + (path if path.startswith(API) else API + path)

    def request(self, method, path, body=None, raw=None, expect_json=True):
        data = raw if raw is not None else (json.dumps(body).encode() if body is not None else None)
        req = urllib.request.Request(self.url(path), data=data, method=method,
                                     headers={'User-Agent': USER_AGENT})
        if data is not None:
            req.add_header('Content-Type', 'application/json' if raw is None else 'application/octet-stream')
        if self.token:
            req.add_header('Authorization', 'Bearer ' + self.token)
        try:
            with urllib.request.urlopen(req, timeout=self.timeout) as reply:
                payload = reply.read()
        except urllib.error.HTTPError as error:
            try:
                message = json.loads(error.read()).get('error') or str(error)
            except ValueError:
                message = str(error)
            raise CnpError(message)
        except (urllib.error.URLError, OSError) as error:
            raise CnpError(f'the hub ({self.base}) does not answer: {getattr(error, "reason", error)}')
        return json.loads(payload) if expect_json else payload

    def download(self, path, target, sha256=None, size=None, progress=None):
        """The file at `path` into `target` (atomically), checked by size and SHA-256."""
        target = Path(target)
        target.parent.mkdir(parents=True, exist_ok=True)
        req = urllib.request.Request(self.url(path), headers={'User-Agent': USER_AGENT})
        h = hashlib.sha256()
        done = 0
        tmp = target.with_name(target.name + '.part')
        try:
            with urllib.request.urlopen(req, timeout=self.timeout) as reply, tmp.open('wb') as out:
                total = size or int(reply.headers.get('Content-Length') or 0)
                shown = -1
                while True:
                    block = reply.read(1 << 20)
                    if not block:
                        break
                    h.update(block)
                    out.write(block)
                    done += len(block)
                    if progress and total and done * 100 // total != shown:
                        shown = done * 100 // total
                        progress(shown)
        except urllib.error.HTTPError as error:
            tmp.unlink(missing_ok=True)
            raise CnpError(f'download refused by the hub ({error.code})')
        except (urllib.error.URLError, OSError) as error:
            tmp.unlink(missing_ok=True)
            raise CnpError(f'download failed: {getattr(error, "reason", error)}')
        if (size is not None and done != size) or (sha256 and h.hexdigest() != sha256):
            tmp.unlink(missing_ok=True)
            raise CnpError('the download is damaged (size or checksum differs); try again')
        os.replace(tmp, target)
        return target

    def upload(self, path, source, progress=None):
        """PUT a file in 1 MB blocks (no whole-file buffering) with progress."""
        url = urllib.parse.urlparse(self.url(path))
        cls = http.client.HTTPSConnection if url.scheme == 'https' else http.client.HTTPConnection
        size = Path(source).stat().st_size
        conn = cls(url.hostname, url.port, timeout=max(60, self.timeout))
        try:
            conn.putrequest('PUT', url.path + ('?' + url.query if url.query else ''))
            conn.putheader('User-Agent', USER_AGENT)
            conn.putheader('Content-Type', 'application/octet-stream')
            conn.putheader('Content-Length', str(size))
            if self.token:
                conn.putheader('Authorization', 'Bearer ' + self.token)
            conn.endheaders()
            sent, shown = 0, -1
            with open(source, 'rb') as f:
                for block in iter(lambda: f.read(1 << 20), b''):
                    conn.send(block)
                    sent += len(block)
                    if progress and size and sent * 100 // size != shown:
                        shown = sent * 100 // size
                        progress(shown)
            reply = conn.getresponse()
            payload = reply.read()
        except OSError as error:
            raise CnpError(f'upload failed: {error}')
        finally:
            conn.close()
        value = json.loads(payload or b'{}')
        if reply.status >= 400:
            raise CnpError(value.get('error') or f'upload refused ({reply.status})')
        return value


def hub(p, need_account=False):
    s = settings(p)
    account = read_json(p.account, {})
    token = account.get('token') if account.get('hub', '').rstrip('/') == s['hub'] else None
    if need_account and not token:
        raise CnpError('make a Create and Play account first (Custom Content > Upload Content)')
    return Hub(s['hub'], token)


def progress_printer(kind):
    def show(percent):
        print(f'@progress {kind} {percent}', file=sys.stderr, flush=True)
    return show


# ---- what is installed ----
def records(p):
    return read_json(p.records, {})


def save_records(p, value):
    write_json(p.records, value)


def safe_name(text):
    text = re.sub(r'[^A-Za-z0-9 _.-]+', '', text).strip(' .')[:50]
    return text or 'Content'


def library_ident(path):
    """The mod library's id of a ZIP in the mods folder (scripts/mod_library.py)."""
    import mod_format
    import mod_library
    try:
        inspected = mod_format.inspect_zip(path)
    except (ValueError, OSError, zipfile.BadZipFile, KeyError):
        inspected = None
    return inspected[0]['id'] if inspected else mod_library.ident_for(Path(path))


def select(p, ident, enabled):
    """Switch a library mod on or off in patches.json (the launcher's Mods page reads the same)."""
    key = LIBRARY_PREFIX + ident
    value = read_json(p.selection, {})
    on = [k for k in value.get('enabled', []) if k != key]
    off = [k for k in value.get('disabled', []) if k != key]
    (on if enabled else off).append(key)
    value['enabled'], value['disabled'] = on, off
    write_json(p.selection, value)


def state_of(p, cid, recs=None):
    rec = (recs if recs is not None else records(p)).get(cid)
    if not rec:
        return 'none'
    return rec['mode'] if (p.mods / rec['file']).is_file() else 'none'


def fetch(p, cid, mode, accept_code=False, progress=None):
    """Content `cid` from the hub into the mods folder, switched on for the next launch."""
    if not ID.match(cid or ''):
        raise CnpError('no such content')
    h = hub(p)
    item = h.request('GET', f'/content/{cid}')
    if item.get('has_code') and not accept_code:
        raise CnpError('this content contains executable patches; install it only if you trust the uploader')
    if mode in ('cloud', 'lobby') and item.get('has_code'):
        raise CnpError('content with executable patches can only be installed, not played from the cloud')
    if mode == 'lobby' and not item.get('lobby_safe'):
        raise CnpError('this content is not downloaded from lobbies')
    recs = records(p)
    old = recs.get(cid)
    name = f'{safe_name(item["name"])} [cnp-{cid}].zip'
    target = p.mods / name
    if old and old.get('sha256') == item['sha256'] and (p.mods / old['file']).is_file():
        target = p.mods / old['file']
    else:
        p.mods.mkdir(parents=True, exist_ok=True)
        h.download(item['file'], target, item['sha256'], item['size'], progress)
        if old and old['file'] != name:
            remove_file(p, old)
    # A higher mode wins: installing content that was only cached keeps it.
    rank = {m: i for i, m in enumerate(reversed(MODES))}
    if old and rank.get(old.get('mode'), 0) > rank[mode]:
        mode = old['mode']
    ident = library_ident(target)
    recs[cid] = {'file': target.name, 'ident': ident, 'sha256': item['sha256'], 'size': item['size'],
                 'version': item['version'], 'mode': mode, 'name': item['name'], 'category': item['category'],
                 'label': item.get('label', ''), 'racers': item.get('racers', []),
                 'fallback': item.get('fallback', 'drivercrash'), 'lobby_safe': bool(item.get('lobby_safe')),
                 'last_used': time.time()}
    save_records(p, recs)
    select(p, ident, True)
    evict(p)
    write_fallbacks(p)
    out = {'id': cid, 'state': mode, 'file': target.name, 'restart': True, 'name': item['name']}
    clash = []
    if item['category'] == 'track':
        # A track's registration is a whole update3.pak: another one (track, HUD) cannot be on with it.
        clash = [r for r in cnp_classify.scan(p.mods, deep=False) if r['source'] != target.name
                 and 'archives/update3.pak' in r.get('replaces', []) and r['category'] not in ('character', 'skin')]
    if clash:
        out['warning'] = ('This track replaces update3.pak like ' + ', '.join(r['name'] for r in clash)
                          + '. Switch the other one off in Mods before racing.')
    return out


def remove_file(p, rec):
    path = p.mods / rec['file']
    try:
        if path.is_file() and cnp_hash(path) == rec.get('sha256'):
            path.unlink()   # only the exact file this client downloaded; the player's own files stay
    except OSError:
        pass
    if rec.get('ident'):
        select(p, rec['ident'], False)


def cnp_hash(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for block in iter(lambda: f.read(1 << 20), b''):
            h.update(block)
    return h.hexdigest()


def uninstall(p, cid):
    recs = records(p)
    rec = recs.pop(cid, None)
    if not rec:
        raise CnpError('this content is not installed')
    remove_file(p, rec)
    save_records(p, recs)
    write_fallbacks(p)
    return {'id': cid, 'state': 'none', 'restart': True}


def evict(p, budget_mb=None):
    """Cloud and lobby content over the cache size go, least recently used first."""
    budget = (budget_mb if budget_mb is not None else settings(p)['cache_mb']) * 1024 * 1024
    recs = records(p)
    cached = sorted(((cid, r) for cid, r in recs.items() if r.get('mode') in ('cloud', 'lobby')),
                    key=lambda item: item[1].get('last_used', 0))
    total = sum(r.get('size', 0) for _, r in cached)
    removed = []
    for cid, rec in cached:
        if total <= budget:
            break
        remove_file(p, rec)
        recs.pop(cid)
        total -= rec.get('size', 0)
        removed.append(cid)
    if removed:
        save_records(p, recs)
    return removed


def write_fallbacks(p):
    """cnp_fallbacks.txt: every custom racer this client knows of, with the fallback its uploader chose."""
    lines = {}
    for rec in records(p).values():
        for racer in rec.get('racers', []):
            lines[racer.lower()] = (rec.get('fallback') or 'drivercrash').lower()
    for racer, fallback in read_json(p.cache / 'racers.json', {}).items():
        lines.setdefault(racer.lower(), str(fallback).lower())
    text = ''.join(f'{r}={f}\n' for r, f in sorted(lines.items()) if RACER.match(r) and RACER.match(f))
    p.fallbacks.parent.mkdir(parents=True, exist_ok=True)
    tmp = p.fallbacks.with_suffix('.tmp')
    tmp.write_text(text, encoding='utf-8')
    os.replace(tmp, p.fallbacks)
    return len(lines)


# ---- commands ----
def status(p):
    s = settings(p)
    account = read_json(p.account, {})
    out = {'hub': s['hub'], 'account': account.get('name') if account.get('hub', '').rstrip('/') == s['hub'] else None,
           'settings': s, 'mods': str(p.mods)}
    try:
        out['hub_info'] = Hub(s['hub'], timeout=4).request('GET', '/info')
        out['online'] = True
    except CnpError as error:
        out['online'] = False
        out['hub_error'] = str(error)
    return out


def login(p, name, invite=None):
    s = settings(p)
    body = {'name': name}
    if invite:
        body['invite'] = invite
    value = Hub(s['hub']).request('POST', '/accounts', body)
    write_json(p.account, {'hub': s['hub'], 'name': value['name'], 'token': value['token']})
    try:
        os.chmod(p.account, 0o600)
    except OSError:
        pass
    return {'account': value['name'], 'hub': s['hub']}


def browse(p, category='', query='', sort='new', page=1, per_page=24):
    params = {'sort': sort, 'page': page, 'per_page': max(1, min(60, int(per_page)))}
    if category:
        params['category'] = category
    if query:
        params['q'] = query
    value = hub(p).request('GET', '/content?' + urllib.parse.urlencode(params))
    recs = records(p)
    for item in value['items']:
        item['state'] = state_of(p, item['id'], recs)
        rec = recs.get(item['id'])
        item['update'] = bool(rec and item['state'] != 'none' and rec.get('sha256') != item['sha256'])
    return value


def thumb(p, cid):
    if not ID.match(cid or ''):
        raise CnpError('no such content')
    item = hub(p).request('GET', f'/content/{cid}')
    if not item.get('thumb'):
        return {'id': cid, 'path': ''}
    target = p.cache / 'thumbs' / f'{cid}-{item["updated"]:.0f}.png'
    if not target.is_file():
        for old in (p.cache / 'thumbs').glob(f'{cid}-*.png'):
            old.unlink(missing_ok=True)
        hub(p).download(item['thumb_url'], target)
    return {'id': cid, 'path': str(target)}


def local(p):
    """The mods folder, classified, for the Upload Content menu."""
    rows = cnp_classify.scan(p.mods, p.game, os.environ.get('BB_KNOWN_HEROES', ''), cache=p.state / 'cnp-classify.json')
    recs = records(p)
    downloaded = {r['file']: cid for cid, r in recs.items()}
    uploads = read_json(p.uploads, {})
    clash = cnp_classify.conflicts(rows)
    for row in rows:
        row['downloaded'] = downloaded.get(row['source'], '')
        if row['downloaded']:
            row['name'] = recs[row['downloaded']].get('name') or row['name']   # the hub's name, not the file's
        row['uploaded'] = uploads.get(row['source'], {}).get('id', '')
        row['conflicts'] = clash.get(row['source'], [])
    return {'mods': rows, 'categories': cnp_classify.CATEGORIES, 'folder': str(p.mods)}


def pack(source, target):
    """A ZIP of a mod input, as the hub takes it (a ZIP is sent as it is)."""
    source = Path(source)
    if source.is_file() and source.suffix.lower() == '.zip':
        return source
    with zipfile.ZipFile(target, 'w', zipfile.ZIP_DEFLATED, compresslevel=6) as z:
        if source.is_dir():
            for path in sorted(source.rglob('*')):
                if path.is_symlink():
                    raise CnpError('mods with linked files cannot be uploaded')
                if path.is_file():
                    info = zipfile.ZipInfo((Path(source.name) / path.relative_to(source)).as_posix(),
                                           (1980, 1, 1, 0, 0, 0))
                    info.compress_type = zipfile.ZIP_STORED if path.suffix.lower() == '.pak' else zipfile.ZIP_DEFLATED
                    with path.open('rb') as src, z.open(info, 'w', force_zip64=True) as dst:
                        shutil.copyfileobj(src, dst, 1 << 20)
        else:
            z.write(source, source.name, zipfile.ZIP_STORED)
    return Path(target)


def upload(p, source_name, name, category=None, description='', fallback='DriverCrash', thumb_path=None,
           progress=None):
    source = p.mods / source_name
    if not source.exists() or source.parent != p.mods:
        raise CnpError('choose a mod from your mods folder')
    found = cnp_classify.inspect(source, p.game)
    if found['problems']:
        raise CnpError('this mod could not be read: ' + '; '.join(found['problems']))
    name = (name or found['name']).strip()
    if not 1 <= len(name) <= 60:
        raise CnpError('give the content a name (up to 60 characters)')
    h = hub(p, need_account=True)
    uploads = read_json(p.uploads, {})
    p.cache.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=p.cache) as temporary:
        package = pack(source, Path(temporary) / 'package.zip')
        meta = {'name': name, 'description': description or '', 'category': category or found['category'],
                'fallback': (fallback or 'DriverCrash').lower(), 'sha256': cnp_hash(package),
                'size': package.stat().st_size}
        previous = uploads.get(source_name, {}).get('id')
        try:
            draft = h.request('POST', f'/content/{previous}' if previous else '/content', meta)
        except CnpError as error:
            if not previous or 'no such content' not in str(error):
                raise
            draft = h.request('POST', '/content', meta)   # the old item was deleted: a new one
        h.upload(draft['upload'], package, progress)
    if thumb_path:
        picture = Path(thumb_path)
        if picture.suffix.lower() != '.png' or not picture.is_file():
            raise CnpError('the picture must be a PNG file')
        h.upload(f'/content/{draft["id"]}/thumb', picture)
    item = h.request('POST', f'/content/{draft["id"]}/publish?version={draft["version"]}', {})
    uploads[source_name] = {'id': item['id'], 'version': item['version'], 'sha256': item['sha256']}
    write_json(p.uploads, uploads)
    return {'id': item['id'], 'version': item['version'], 'name': item['name'], 'category': item['category'],
            'label': item['label']}


def loadout(p):
    """Tell the hub which lobby-safe content this player plays with: others' games prefetch it."""
    ids = [cid for cid, r in records(p).items() if r.get('lobby_safe') and r.get('mode') == 'installed'
           and (p.mods / r['file']).is_file()]
    return hub(p, need_account=True).request('PUT', '/loadout', {'content': ids})


def lobby_once(p, seen):
    """Racers the game met and could not show, and the room's players: their content fetched for the
    next session. Returns what it did."""
    s = settings(p)
    h = hub(p)
    known = read_json(p.cache / 'racers.json', {})
    fetched, resolved = [], []
    try:
        missed = [line.strip().lower() for line in p.missed.read_text(encoding='utf-8').splitlines()]
    except OSError:
        missed = []
    for racer in missed:
        if not RACER.match(racer) or racer in seen:
            continue
        seen.add(racer)
        try:
            info = h.request('GET', f'/racers/{racer}')
        except CnpError:
            continue
        known[racer] = info['fallback']
        resolved.append(racer)
        if s['lobby_download'] and info.get('lobby_safe') and state_of(p, info['id']) == 'none':
            try:
                fetch(p, info['id'], 'lobby')
                fetched.append(info['id'])
            except CnpError:
                pass
    try:
        names = [n.strip() for n in p.roster.read_text(encoding='utf-8').splitlines() if n.strip()]
    except OSError:
        names = []
    names = [n for n in names if re.match(r'[A-Za-z0-9_-]{3,16}\Z', n) and ('@' + n) not in seen][:16]
    if names and s['lobby_download']:
        seen.update('@' + n for n in names)
        try:
            loadouts = h.request('GET', '/loadouts?names=' + ','.join(names))
        except CnpError:
            loadouts = {}
        for ids in loadouts.values():
            for cid in ids[:8]:
                if ID.match(cid) and state_of(p, cid) == 'none':
                    try:
                        fetch(p, cid, 'lobby')
                        fetched.append(cid)
                    except CnpError:
                        pass
    if resolved:
        write_json(p.cache / 'racers.json', known)
        write_fallbacks(p)
    return {'resolved': resolved, 'fetched': fetched}


def pid_alive(pid):
    if not pid:
        return True
    if os.name == 'nt':
        import ctypes
        handle = ctypes.windll.kernel32.OpenProcess(0x1000, False, pid)  # QUERY_LIMITED_INFORMATION
        if not handle:
            return False
        code = ctypes.c_ulong()
        ctypes.windll.kernel32.GetExitCodeProcess(handle, ctypes.byref(code))
        ctypes.windll.kernel32.CloseHandle(handle)
        return code.value == 259  # STILL_ACTIVE
    try:
        os.kill(pid, 0)
        return True
    except OSError:
        return False


def lobby_watch(p, until_pid=None, interval=3.0):
    seen, last = set(), (0, 0)
    while pid_alive(until_pid):
        stamp = tuple(f.stat().st_mtime if f.exists() else 0 for f in (p.missed, p.roster))
        if stamp != last:
            last = stamp
            try:
                result = lobby_once(p, seen)
                if result['fetched'] or result['resolved']:
                    print(json.dumps(result), flush=True)
            except CnpError as error:
                print(json.dumps({'error': str(error)}), flush=True)
        time.sleep(interval)
    return {'stopped': True}


def main(argv=None):
    parser = argparse.ArgumentParser(description='Create and Play client')
    parser.add_argument('--data', default=os.environ.get('BB_CNP_DATA') or os.environ.get('BB_DATA_DIR') or '.')
    sub = parser.add_subparsers(dest='command', required=True)
    sub.add_parser('status')
    s = sub.add_parser('settings'); s.add_argument('--set', action='append', default=[])
    s = sub.add_parser('login'); s.add_argument('name'); s.add_argument('--invite')
    s = sub.add_parser('browse')
    s.add_argument('--category', default=''); s.add_argument('--query', default='')
    s.add_argument('--sort', default='new'); s.add_argument('--page', type=int, default=1)
    s.add_argument('--per-page', type=int, default=24)
    for name in ('thumb', 'play', 'uninstall'):
        sub.add_parser(name).add_argument('id')
    s = sub.add_parser('install'); s.add_argument('id'); s.add_argument('--accept-code', action='store_true')
    sub.add_parser('local')
    s = sub.add_parser('upload'); s.add_argument('source'); s.add_argument('--name', required=True)
    s.add_argument('--category'); s.add_argument('--description', default='')
    s.add_argument('--fallback', default='DriverCrash'); s.add_argument('--thumb')
    sub.add_parser('loadout')
    sub.add_parser('fallbacks')
    s = sub.add_parser('lobby'); s.add_argument('--watch', action='store_true'); s.add_argument('--until-pid', type=int)
    a = parser.parse_args(argv)
    p = Paths(a.data)
    try:
        if a.command == 'status':
            out = status(p)
        elif a.command == 'settings':
            out = set_settings(p, a.set) if a.set else settings(p)
        elif a.command == 'login':
            out = login(p, a.name, a.invite)
        elif a.command == 'browse':
            out = browse(p, a.category, a.query, a.sort, a.page, a.per_page)
        elif a.command == 'thumb':
            out = thumb(p, a.id)
        elif a.command == 'install':
            out = fetch(p, a.id, 'installed', a.accept_code, progress_printer('download'))
        elif a.command == 'play':
            out = fetch(p, a.id, 'cloud', progress=progress_printer('download'))
        elif a.command == 'uninstall':
            out = uninstall(p, a.id)
        elif a.command == 'local':
            out = local(p)
        elif a.command == 'upload':
            out = upload(p, a.source, a.name, a.category, a.description, a.fallback, a.thumb,
                         progress_printer('upload'))
        elif a.command == 'loadout':
            out = loadout(p)
        elif a.command == 'fallbacks':
            out = {'racers': write_fallbacks(p), 'path': str(p.fallbacks)}
        elif a.command == 'lobby':
            out = lobby_watch(p, a.until_pid) if a.watch else lobby_once(p, set())
    except CnpError as error:
        print(json.dumps({'error': str(error)}))
        return 1
    print(json.dumps(out))
    return 0


if __name__ == '__main__':
    sys.exit(main())
