#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Crash Team Racing Create and Play: the content hub, the "cloud" the game's Custom Content menu
browses, installs and plays from, and uploads to.

One Python file, the standard library only (http.server, sqlite3): it runs on a small VPS, a home
server or the same PC, behind any HTTPS reverse proxy (Caddy, nginx). Players' games talk to it with
the JSON API below; nothing on the hub is ever executed.

Storage (--data, default ./hub-data):
  hub.sqlite              accounts, content, versions, reports, loadouts
  files/<id>/<n>.zip      version n of a content item, exactly as uploaded
  thumbs/<id>.png         its picture (optional)
  incoming/               uploads in progress (removed when published or abandoned)

Every upload is checked before anyone can see it: it must be a ZIP of game assets (no programs, no
links, no paths outside the package), it is classified again here with the game's own rules
(scripts/cnp_classify.py, so a "character" really adds a racer), and a racer name belongs to the
first account that publishes it, so a racer seen in an online lobby (the game only sends the racer's
name) always means one item. Content that carries executable patches is refused unless the operator
starts the hub with --allow-code: in this port the game's code runs natively, so a patch is native
code on every player's PC.

API (JSON; "auth" means the header Authorization: Bearer <token>):
  GET    /api/v1/info                              hub name, categories, limits
  POST   /api/v1/accounts         {name}           a new account: {name, token} (keep the token)
  GET    /api/v1/me               auth             {name, admin}
  GET    /api/v1/content?category=&q=&sort=new|popular|name&page=&per_page=&owner=
  GET    /api/v1/content/<id>
  GET    /api/v1/content/<id>/file                 the ZIP (counts a download)
  GET    /api/v1/content/<id>/thumb                the picture
  POST   /api/v1/content          auth {name, description, category, fallback, sha256, size}
                                                   a draft: {id, version}; then the two PUTs, then publish
  POST   /api/v1/content/<id>     auth (owner)     a new version of the item: same fields, {id, version}
  PUT    /api/v1/content/<id>/upload?version=n     auth (owner), body: the ZIP
  PUT    /api/v1/content/<id>/thumb                auth (owner), body: a PNG up to 2 MB
  POST   /api/v1/content/<id>/publish?version=n    auth (owner): checked, classified, made visible
  DELETE /api/v1/content/<id>     auth (owner or admin)
  POST   /api/v1/content/<id>/report {reason}      auth
  GET    /api/v1/racers/<racer>                    {racer, id, name, fallback} for a lobby's racer name
  PUT    /api/v1/loadout          auth {content: [ids]}   what this player plays with (lobby prefetch)
  GET    /api/v1/loadouts?names=a,b,c              {name: [ids]}
  POST   /api/v1/admin/hide/<id>  admin            {hidden: true|false}

usage: cnp_hub.py [--host 0.0.0.0] [--port 8095] [--data DIR] [--name "My hub"] [--admin-token T]
                  [--max-upload-mb 1024] [--allow-code] [--invite CODE]
"""
import argparse
import hashlib
import hmac
import json
import os
import re
import secrets
import shutil
import sqlite3
import stat
import sys
import tempfile
import threading
import time
import zipfile
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qs, unquote, urlparse

API = '/api/v1'
VERSION = '0.1.0'
NAME = re.compile(r'[A-Za-z0-9_-]{3,16}\Z')
ID = re.compile(r'[a-z0-9]{10}\Z')
RACER = re.compile(r'driver[a-z0-9]{1,30}\Z')
SHA = re.compile(r'[0-9a-f]{64}\Z')
CATEGORIES = ('character', 'skin', 'track', 'kart', 'hud', 'audio', 'patch', 'other')
# The game's racers a custom one may fall back to (lower case); the client checks it against its game.
FALLBACKS = {'drivercrash', 'drivercoco', 'drivercortex', 'drivercrunch', 'driverdingodile', 'driverfakecrash',
             'driverkomodojoe', 'driverngin', 'drivernitrosoxide', 'driverntropy', 'driverpapupapu',
             'driverpentapenguin', 'driverpinstripe', 'driverpolar', 'driverpura', 'driverripperroo',
             'drivertinytiger', 'driverzam', 'driverzem'}
# What a package may contain: game assets, its manifest, readme and pictures. Never programs.
ASSET_SUFFIXES = {'.pak', '.igz', '.lng', '.bk2', '.bnk', '.wem', '.json', '.txt', '.md', '.png', '.jpg',
                  '.jpeg', '.required'}
CODE_SUFFIXES = {'.xml'}
MAX_EXPANDED = 12 * 1024 ** 3
MAX_FILES = 20000
MAX_JSON = 64 * 1024
MAX_THUMB = 2 * 1024 * 1024
PAGE = 24
SCHEMA = '''
CREATE TABLE IF NOT EXISTS accounts (
  name TEXT PRIMARY KEY COLLATE NOCASE, token_sha TEXT NOT NULL, created REAL NOT NULL,
  admin INTEGER NOT NULL DEFAULT 0, banned INTEGER NOT NULL DEFAULT 0, loadout TEXT NOT NULL DEFAULT '[]',
  loadout_time REAL NOT NULL DEFAULT 0);
CREATE TABLE IF NOT EXISTS content (
  id TEXT PRIMARY KEY, owner TEXT NOT NULL COLLATE NOCASE, name TEXT NOT NULL, description TEXT NOT NULL,
  category TEXT NOT NULL, label TEXT NOT NULL DEFAULT '', fallback TEXT NOT NULL DEFAULT 'drivercrash',
  version INTEGER NOT NULL DEFAULT 0, size INTEGER NOT NULL DEFAULT 0, sha256 TEXT NOT NULL DEFAULT '',
  tags TEXT NOT NULL DEFAULT '[]', kart_parts TEXT NOT NULL DEFAULT '[]', racers TEXT NOT NULL DEFAULT '[]',
  tracks TEXT NOT NULL DEFAULT '[]', lobby_safe INTEGER NOT NULL DEFAULT 0, has_code INTEGER NOT NULL DEFAULT 0,
  thumb INTEGER NOT NULL DEFAULT 0, downloads INTEGER NOT NULL DEFAULT 0, created REAL NOT NULL,
  updated REAL NOT NULL, hidden INTEGER NOT NULL DEFAULT 0, deleted INTEGER NOT NULL DEFAULT 0);
CREATE TABLE IF NOT EXISTS drafts (
  id TEXT NOT NULL, version INTEGER NOT NULL, name TEXT NOT NULL, description TEXT NOT NULL,
  category TEXT NOT NULL, fallback TEXT NOT NULL, sha256 TEXT NOT NULL, size INTEGER NOT NULL,
  uploaded INTEGER NOT NULL DEFAULT 0, created REAL NOT NULL, PRIMARY KEY (id, version));
CREATE TABLE IF NOT EXISTS racers (racer TEXT PRIMARY KEY, id TEXT NOT NULL);
CREATE TABLE IF NOT EXISTS reports (id TEXT NOT NULL, reporter TEXT NOT NULL, reason TEXT NOT NULL, time REAL NOT NULL);
CREATE INDEX IF NOT EXISTS content_category ON content(category, deleted, hidden);
'''


class ApiError(Exception):
    def __init__(self, status, message):
        super().__init__(message)
        self.status = int(status)
        self.message = message


def token_sha(token):
    return hashlib.sha256(token.encode()).hexdigest()


def file_sha(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for block in iter(lambda: f.read(1 << 20), b''):
            h.update(block)
    return h.hexdigest()


def clean_text(value, limit, field, required=True):
    if not isinstance(value, str):
        raise ApiError(400, f'{field} must be text')
    value = ''.join(c for c in value.strip() if c == '\n' or (c.isprintable() and c not in '\r\0'))[:limit]
    if required and not value:
        raise ApiError(400, f'{field} is required')
    return value


def check_package(path, allow_code):
    """A ZIP the game's loader can take and nothing else: (files, expanded size, has XML)."""
    try:
        z = zipfile.ZipFile(path)
    except (zipfile.BadZipFile, OSError):
        raise ApiError(400, 'the upload is not a ZIP file')
    with z:
        infos = z.infolist()
        if not infos or len(infos) > MAX_FILES:
            raise ApiError(400, 'the package is empty or has too many files')
        total, seen, has_xml, assets = 0, set(), False, 0
        for info in infos:
            name = info.filename.replace('\\', '/')
            parts = name.rstrip('/').split('/')
            if name.startswith('/') or ':' in parts[0] or any(p in ('', '.', '..') for p in parts):
                raise ApiError(400, f'unsafe path in the package: {name!r}')
            key = name.casefold()
            if key in seen:
                raise ApiError(400, f'duplicate path in the package: {name!r}')
            seen.add(key)
            mode = info.external_attr >> 16
            if stat.S_ISLNK(mode):
                raise ApiError(400, 'links are not allowed in packages')
            if info.flag_bits & 1:
                raise ApiError(400, 'encrypted ZIP files are not supported')
            if info.is_dir():
                continue
            suffix = Path(parts[-1]).suffix.lower()
            if suffix in CODE_SUFFIXES:
                has_xml = True
                if not allow_code:
                    raise ApiError(400, 'this hub does not take executable patches (.xml); share asset mods only')
            elif suffix not in ASSET_SUFFIXES and parts[-1].lower() != 'octr-mod.required':
                raise ApiError(400, f'files of this type are not allowed in packages: {parts[-1]!r}')
            if suffix in ('.pak', '.igz', '.lng', '.bk2', '.bnk', '.wem'):
                assets += 1
            total += info.file_size
            if total > MAX_EXPANDED:
                raise ApiError(400, 'the package expands to more than 12 GB')
        if not assets and not has_xml:
            raise ApiError(400, 'the package has no game files (.pak, .igz...)')
        return len(infos), total, has_xml


class Hub:
    def __init__(self, data, name='Create and Play Hub', admin_token=None, max_upload=1024 ** 3,
                 allow_code=False, invite=None, scripts=None):
        self.data = Path(data)
        self.name = name
        self.admin_sha = token_sha(admin_token) if admin_token else None
        self.max_upload = max_upload
        self.allow_code = allow_code
        self.invite = invite
        for sub in ('files', 'thumbs', 'incoming'):
            (self.data / sub).mkdir(parents=True, exist_ok=True)
        self.db_path = self.data / 'hub.sqlite'
        self.lock = threading.RLock()
        with self.db() as db:
            db.executescript(SCHEMA)
        scripts = Path(scripts) if scripts else Path(__file__).resolve().parent.parent / 'scripts'
        sys.path.insert(0, str(scripts))
        import cnp_classify  # noqa: E402  (the game's own rules, shared with the client)
        self.classify = cnp_classify
        self.signups = {}

    def db(self):
        db = sqlite3.connect(self.db_path, timeout=30, isolation_level=None)
        db.row_factory = sqlite3.Row
        db.execute('PRAGMA journal_mode=WAL')
        return db

    # ---- accounts ----
    def account(self, token, required=True):
        if not token:
            if required:
                raise ApiError(401, 'sign in first (Create and Play account)')
            return None
        if self.admin_sha and hmac.compare_digest(token_sha(token), self.admin_sha):
            return {'name': 'admin', 'admin': 1, 'banned': 0}
        with self.db() as db:
            row = db.execute('SELECT * FROM accounts WHERE token_sha=?', (token_sha(token),)).fetchone()
        if not row:
            raise ApiError(401, 'unknown account token')
        if row['banned']:
            raise ApiError(403, 'this account is banned from the hub')
        return dict(row)

    def create_account(self, body, address):
        name = body.get('name')
        if not isinstance(name, str) or not NAME.match(name):
            raise ApiError(400, 'names are 3-16 letters, digits, _ or -')
        if self.invite and body.get('invite') != self.invite:
            raise ApiError(403, 'this hub needs an invite code')
        now = time.time()
        recent = [t for t in self.signups.get(address, []) if now - t < 3600]
        if len(recent) >= 5:
            raise ApiError(429, 'too many new accounts from this address; try again later')
        token = secrets.token_urlsafe(32)
        with self.lock, self.db() as db:
            if db.execute('SELECT 1 FROM accounts WHERE name=?', (name,)).fetchone():
                raise ApiError(409, 'that name is taken')
            db.execute('INSERT INTO accounts(name, token_sha, created) VALUES (?,?,?)', (name, token_sha(token), now))
        self.signups[address] = recent + [now]
        return {'name': name, 'token': token}

    # ---- content ----
    def public(self, row):
        item = {k: row[k] for k in ('id', 'owner', 'name', 'description', 'category', 'label', 'fallback',
                                    'version', 'size', 'sha256', 'downloads', 'created', 'updated')}
        for k in ('tags', 'kart_parts', 'racers', 'tracks'):
            item[k] = json.loads(row[k])
        for k in ('lobby_safe', 'has_code', 'thumb'):
            item[k] = bool(row[k])
        item['file'] = f'{API}/content/{row["id"]}/file'
        item['thumb_url'] = f'{API}/content/{row["id"]}/thumb' if row['thumb'] else ''
        return item

    def listing(self, query):
        category = query.get('category', [''])[0]
        text = query.get('q', [''])[0].strip()[:80]
        owner = query.get('owner', [''])[0]
        sort = query.get('sort', ['new'])[0]
        try:
            page = max(1, int(query.get('page', ['1'])[0]))
            per_page = min(60, max(1, int(query.get('per_page', [str(PAGE)])[0])))
        except ValueError:
            raise ApiError(400, 'page and per_page are numbers')
        where, args = ['deleted=0', 'hidden=0', 'version>0'], []
        if category:
            if category not in CATEGORIES:
                raise ApiError(400, 'unknown category')
            where.append('category=?'); args.append(category)
        if owner:
            where.append('owner=?'); args.append(owner)
        if text:
            where.append("(name LIKE ? ESCAPE '\\' OR description LIKE ? ESCAPE '\\' OR owner LIKE ? ESCAPE '\\')")
            like = '%' + text.replace('\\', '\\\\').replace('%', '\\%').replace('_', '\\_') + '%'
            args += [like, like, like]
        order = {'new': 'updated DESC', 'popular': 'downloads DESC, updated DESC', 'name': 'name COLLATE NOCASE'}.get(sort)
        if not order:
            raise ApiError(400, 'sort is new, popular or name')
        clause = ' AND '.join(where)
        with self.db() as db:
            total = db.execute(f'SELECT COUNT(*) FROM content WHERE {clause}', args).fetchone()[0]
            rows = db.execute(f'SELECT * FROM content WHERE {clause} ORDER BY {order} LIMIT ? OFFSET ?',
                              args + [per_page, (page - 1) * per_page]).fetchall()
        return {'items': [self.public(r) for r in rows], 'total': total, 'page': page, 'per_page': per_page}

    def get(self, cid, visible=True):
        if not ID.match(cid or ''):
            raise ApiError(404, 'no such content')
        with self.db() as db:
            row = db.execute('SELECT * FROM content WHERE id=? AND deleted=0', (cid,)).fetchone()
        if not row or (visible and (row['hidden'] or not row['version'])):
            raise ApiError(404, 'no such content')
        return row

    def owned(self, cid, account):
        row = self.get(cid, visible=False)
        if row['owner'].casefold() != account['name'].casefold() and not account.get('admin'):
            raise ApiError(403, 'only the uploader can change this')
        return row

    def draft_fields(self, body):
        category = body.get('category', 'other')
        if category not in CATEGORIES:
            raise ApiError(400, 'unknown category')
        fallback = str(body.get('fallback') or 'drivercrash').lower()
        if fallback not in FALLBACKS:
            raise ApiError(400, 'the fallback must be one of the game\'s own racers')
        sha = body.get('sha256')
        if not isinstance(sha, str) or not SHA.match(sha):
            raise ApiError(400, 'sha256 of the package is required')
        size = body.get('size')
        if not isinstance(size, int) or size <= 0:
            raise ApiError(400, 'size of the package is required')
        if size > self.max_upload:
            raise ApiError(413, f'packages are limited to {self.max_upload // (1024 * 1024)} MB on this hub')
        return (clean_text(body.get('name'), 60, 'name'), clean_text(body.get('description', ''), 2000,
                'description', required=False), category, fallback, sha, size)

    def create(self, body, account, cid=None):
        fields = self.draft_fields(body)
        now = time.time()
        with self.lock, self.db() as db:
            if cid is None:
                cid = ''.join(secrets.choice('abcdefghijkmnpqrstuvwxyz23456789') for _ in range(10))
                db.execute('INSERT INTO content(id, owner, name, description, category, fallback, created, updated)'
                           ' VALUES (?,?,?,?,?,?,?,?)', (cid, account['name'], *fields[:4], now, now))
                version = 1
            else:
                row = self.owned(cid, account)
                pending = db.execute('SELECT MAX(version) FROM drafts WHERE id=?', (cid,)).fetchone()[0] or 0
                version = max(row['version'], pending) + 1
            db.execute('INSERT INTO drafts(id, version, name, description, category, fallback, sha256, size, created)'
                       ' VALUES (?,?,?,?,?,?,?,?,?)', (cid, version, *fields, now))
        return {'id': cid, 'version': version, 'upload': f'{API}/content/{cid}/upload?version={version}'}

    def draft(self, cid, version):
        with self.db() as db:
            row = db.execute('SELECT * FROM drafts WHERE id=? AND version=?', (cid, version)).fetchone()
        if not row:
            raise ApiError(404, 'no such upload; start it again')
        return row

    def receive(self, cid, version, stream, length, account):
        self.owned(cid, account)
        draft = self.draft(cid, version)
        if length != draft['size']:
            raise ApiError(400, 'the upload size differs from the announced size')
        target = self.data / 'incoming' / f'{cid}-{version}.zip'
        h = hashlib.sha256()
        left = length
        with tempfile.NamedTemporaryFile(dir=self.data / 'incoming', delete=False) as out:
            try:
                while left:
                    block = stream.read(min(1 << 20, left))
                    if not block:
                        raise ApiError(400, 'the upload ended early')
                    h.update(block)
                    out.write(block)
                    left -= len(block)
            except BaseException:
                out.close()
                os.unlink(out.name)
                raise
        if h.hexdigest() != draft['sha256']:
            os.unlink(out.name)
            raise ApiError(400, 'the upload is damaged (checksum differs); try again')
        os.replace(out.name, target)
        with self.db() as db:
            db.execute('UPDATE drafts SET uploaded=1 WHERE id=? AND version=?', (cid, version))
        return {'id': cid, 'version': version, 'received': length}

    def thumb(self, cid, stream, length, account):
        self.owned(cid, account)
        if length <= 0 or length > MAX_THUMB:
            raise ApiError(413, 'pictures are PNG files up to 2 MB')
        data = stream.read(length)
        if len(data) != length or not data.startswith(b'\x89PNG\r\n\x1a\n'):
            raise ApiError(400, 'pictures must be PNG files')
        target = self.data / 'thumbs' / f'{cid}.png'
        tmp = target.with_suffix('.tmp')
        tmp.write_bytes(data)
        os.replace(tmp, target)
        with self.db() as db:
            db.execute('UPDATE content SET thumb=1 WHERE id=?', (cid,))
        return {'id': cid, 'thumb': True}

    def publish(self, cid, version, account):
        row = self.owned(cid, account)
        draft = self.draft(cid, version)
        incoming = self.data / 'incoming' / f'{cid}-{version}.zip'
        if not draft['uploaded'] or not incoming.is_file():
            raise ApiError(400, 'upload the package before publishing it')
        _files, _expanded, has_xml = check_package(incoming, self.allow_code)
        # Classified here with the game's rules: the uploader's category is a suggestion.
        with tempfile.TemporaryDirectory(dir=self.data / 'incoming') as temporary:
            named = Path(temporary) / (re.sub(r'[^A-Za-z0-9 _.-]', '', draft['name'])[:60].strip() or 'package')
            named = named.with_suffix('.zip')
            try:
                os.link(incoming, named)
            except (OSError, AttributeError, NotImplementedError):
                # exFAT and FAT32 drives have no hard links (23/12: "internal error" on every upload of a
                # hub on such a drive): a copy, removed with the folder.
                shutil.copy2(incoming, named)
            found = self.classify.inspect(named)
        if found['problems']:
            raise ApiError(400, 'the package could not be read: ' + '; '.join(found['problems'])[:300])
        category = found['category']
        if draft['category'] != category and draft['category'] != 'other':
            # A clear mismatch (a track uploaded as a character) is the uploader's mistake: say so.
            if {draft['category'], category} - {'skin', 'character', 'kart', 'hud', 'audio'}:
                raise ApiError(400, f'this package is a {found["label"]}, not a {draft["category"]}')
        has_code = bool(found['has_code'] or has_xml)
        if has_code and not self.allow_code:
            raise ApiError(400, 'this hub does not take executable patches; share asset mods only')
        racers = [r for r in found['racers'] if RACER.match(r)]
        now = time.time()
        with self.lock, self.db() as db:
            for racer in racers:
                claim = db.execute('SELECT id FROM racers WHERE racer=?', (racer,)).fetchone()
                if claim and claim['id'] != cid:
                    other = db.execute('SELECT owner, name, deleted FROM content WHERE id=?', (claim['id'],)).fetchone()
                    if other and not other['deleted']:
                        raise ApiError(409, f'the racer name {racer} already belongs to "{other["name"]}" by '
                                            f'{other["owner"]}; give your racer its own name')
            target = self.data / 'files' / cid / f'{version}.zip'
            target.parent.mkdir(parents=True, exist_ok=True)
            os.replace(incoming, target)
            db.execute('''UPDATE content SET name=?, description=?, category=?, label=?, fallback=?, version=?,
                          size=?, sha256=?, tags=?, kart_parts=?, racers=?, tracks=?, lobby_safe=?, has_code=?,
                          updated=? WHERE id=?''',
                       (draft['name'], draft['description'], category, found['label'], draft['fallback'], version,
                        draft['size'], draft['sha256'], json.dumps(found['tags']), json.dumps(found['kart_parts']),
                        json.dumps(racers), json.dumps(found['tracks']), int(found['lobby_safe'] and not has_code),
                        int(has_code), now, cid))
            db.execute('DELETE FROM racers WHERE id=?', (cid,))
            for racer in racers:
                db.execute('INSERT OR REPLACE INTO racers(racer, id) VALUES (?,?)', (racer, cid))
            db.execute('DELETE FROM drafts WHERE id=? AND version<=?', (cid, version))
        # Older versions stay one release for players mid-download, then go.
        for old in (self.data / 'files' / cid).glob('*.zip'):
            if old.stem.isdigit() and int(old.stem) < version - 1:
                old.unlink(missing_ok=True)
        return self.public(self.get(cid))

    def delete(self, cid, account):
        self.owned(cid, account)
        with self.lock, self.db() as db:
            db.execute('UPDATE content SET deleted=1 WHERE id=?', (cid,))
            db.execute('DELETE FROM racers WHERE id=?', (cid,))
        shutil.rmtree(self.data / 'files' / cid, ignore_errors=True)
        (self.data / 'thumbs' / f'{cid}.png').unlink(missing_ok=True)
        return {'id': cid, 'deleted': True}

    def report(self, cid, body, account):
        self.get(cid)
        reason = clean_text(body.get('reason', ''), 500, 'reason')
        with self.db() as db:
            db.execute('INSERT INTO reports VALUES (?,?,?,?)', (cid, account['name'], reason, time.time()))
        return {'id': cid, 'reported': True}

    def racer(self, name):
        name = (name or '').lower()
        if not RACER.match(name):
            raise ApiError(404, 'no such racer')
        with self.db() as db:
            row = db.execute('SELECT c.* FROM racers r JOIN content c ON c.id=r.id WHERE r.racer=? AND c.deleted=0 '
                             'AND c.hidden=0', (name,)).fetchone()
        if not row:
            raise ApiError(404, 'no such racer on this hub')
        return {'racer': name, 'id': row['id'], 'name': row['name'], 'fallback': row['fallback'],
                'lobby_safe': bool(row['lobby_safe']), 'version': row['version'], 'sha256': row['sha256'],
                'size': row['size']}

    def set_loadout(self, body, account):
        ids = body.get('content')
        if not isinstance(ids, list) or len(ids) > 64 or not all(isinstance(i, str) and ID.match(i) for i in ids):
            raise ApiError(400, 'content is a list of up to 64 content ids')
        with self.db() as db:
            db.execute('UPDATE accounts SET loadout=?, loadout_time=? WHERE name=?',
                       (json.dumps(sorted(set(ids))), time.time(), account['name']))
        return {'name': account['name'], 'content': sorted(set(ids))}

    def loadouts(self, query):
        names = [n for n in query.get('names', [''])[0].split(',') if NAME.match(n)][:16]
        out = {}
        with self.db() as db:
            for name in names:
                row = db.execute('SELECT name, loadout FROM accounts WHERE name=? AND banned=0', (name,)).fetchone()
                if row:
                    out[row['name']] = json.loads(row['loadout'])
        return out

    def hide(self, cid, body, account):
        if not account.get('admin'):
            raise ApiError(403, 'admins only')
        self.get(cid, visible=False)
        hidden = bool(body.get('hidden', True))
        with self.db() as db:
            db.execute('UPDATE content SET hidden=? WHERE id=?', (int(hidden), cid))
        return {'id': cid, 'hidden': hidden}

    def info(self):
        return {'name': self.name, 'version': VERSION, 'categories': list(CATEGORIES),
                'max_upload': self.max_upload, 'allow_code': self.allow_code, 'invite': bool(self.invite),
                'fallbacks': sorted(FALLBACKS)}


class Handler(BaseHTTPRequestHandler):
    hub = None
    server_version = 'CreateAndPlayHub/' + VERSION
    protocol_version = 'HTTP/1.1'

    def log_message(self, fmt, *args):
        sys.stderr.write('%s %s\n' % (self.address_string(), fmt % args))

    def token(self):
        value = self.headers.get('Authorization', '')
        return value[7:].strip() if value.startswith('Bearer ') else ''

    def length(self):
        try:
            return int(self.headers.get('Content-Length', '0'))
        except ValueError:
            raise ApiError(400, 'bad Content-Length')

    def body(self):
        n = self.length()
        if n > MAX_JSON:
            raise ApiError(413, 'request too large')
        raw = self.rfile.read(n) if n else b'{}'
        try:
            value = json.loads(raw or b'{}')
        except ValueError:
            raise ApiError(400, 'the request is not JSON')
        if not isinstance(value, dict):
            raise ApiError(400, 'the request is not a JSON object')
        return value

    def send_json(self, value, status=200):
        data = json.dumps(value).encode()
        self.send_response(status)
        self.send_header('Content-Type', 'application/json')
        self.send_header('Content-Length', str(len(data)))
        self.send_header('Cache-Control', 'no-store')
        self.end_headers()
        self.wfile.write(data)

    def send_file(self, path, content_type, name=None):
        size = path.stat().st_size
        self.send_response(200)
        self.send_header('Content-Type', content_type)
        self.send_header('Content-Length', str(size))
        if name:
            self.send_header('Content-Disposition', f'attachment; filename="{name}"')
        self.end_headers()
        with path.open('rb') as f:
            shutil.copyfileobj(f, self.wfile, 1 << 20)

    def route(self, method):
        url = urlparse(self.path)
        path, query = unquote(url.path), parse_qs(url.query)
        hub = self.hub
        if not path.startswith(API + '/') and path != API:
            raise ApiError(404, 'not found')
        parts = path[len(API):].strip('/').split('/')
        head = parts[0] if parts else ''
        rest = parts[1:]
        if method == 'GET' and head == 'info' and not rest:
            return self.send_json(hub.info())
        if method == 'POST' and head == 'accounts' and not rest:
            return self.send_json(hub.create_account(self.body(), self.client_address[0]), 201)
        if method == 'GET' and head == 'me' and not rest:
            a = hub.account(self.token())
            return self.send_json({'name': a['name'], 'admin': bool(a.get('admin'))})
        if head == 'racers' and method == 'GET' and len(rest) == 1:
            return self.send_json(hub.racer(rest[0]))
        if head == 'loadout' and method == 'PUT' and not rest:
            return self.send_json(hub.set_loadout(self.body(), hub.account(self.token())))
        if head == 'loadouts' and method == 'GET' and not rest:
            return self.send_json(hub.loadouts(query))
        if head == 'admin' and method == 'POST' and len(rest) == 2 and rest[0] == 'hide':
            return self.send_json(hub.hide(rest[1], self.body(), hub.account(self.token())))
        if head != 'content':
            raise ApiError(404, 'not found')
        if not rest:
            if method == 'GET':
                return self.send_json(hub.listing(query))
            if method == 'POST':
                return self.send_json(hub.create(self.body(), hub.account(self.token())), 201)
            raise ApiError(405, 'method not allowed')
        cid, action = rest[0], (rest[1] if len(rest) > 1 else '')
        if len(rest) > 2:
            raise ApiError(404, 'not found')
        version = query.get('version', ['0'])[0]
        version = int(version) if version.isdigit() else 0
        if method == 'GET' and not action:
            return self.send_json(hub.public(hub.get(cid)))
        if method == 'GET' and action == 'file':
            row = hub.get(cid)
            path = hub.data / 'files' / cid / f'{row["version"]}.zip'
            if not path.is_file():
                raise ApiError(404, 'the file is missing on the hub')
            with hub.db() as db:
                db.execute('UPDATE content SET downloads=downloads+1 WHERE id=?', (cid,))
            safe = re.sub(r'[^A-Za-z0-9 _.-]', '', row['name']).strip() or cid
            return self.send_file(path, 'application/zip', f'{safe}.zip')
        if method == 'GET' and action == 'thumb':
            hub.get(cid)
            path = hub.data / 'thumbs' / f'{cid}.png'
            if not path.is_file():
                raise ApiError(404, 'no picture')
            return self.send_file(path, 'image/png')
        if method == 'POST' and not action:
            return self.send_json(hub.create(self.body(), hub.account(self.token()), cid), 201)
        if method == 'PUT' and action == 'upload':
            account = hub.account(self.token())
            return self.send_json(hub.receive(cid, version, self.rfile, self.length(), account))
        if method == 'PUT' and action == 'thumb':
            account = hub.account(self.token())
            return self.send_json(hub.thumb(cid, self.rfile, self.length(), account))
        if method == 'POST' and action == 'publish':
            return self.send_json(hub.publish(cid, version, hub.account(self.token())))
        if method == 'POST' and action == 'report':
            return self.send_json(hub.report(cid, self.body(), hub.account(self.token())))
        if method == 'DELETE' and not action:
            return self.send_json(hub.delete(cid, hub.account(self.token())))
        raise ApiError(404, 'not found')

    def handle_method(self, method):
        try:
            self.route(method)
        except ApiError as error:
            if method in ('PUT', 'POST'):
                self.close_connection = True  # an unread body must not be taken for the next request
            self.send_json({'error': error.message}, error.status)
        except (BrokenPipeError, ConnectionResetError):
            pass
        except Exception as error:  # noqa: BLE001 - one bad request never stops the hub
            self.close_connection = True
            sys.stderr.write(f'internal error: {error!r}\n')
            self.send_json({'error': 'internal error'}, HTTPStatus.INTERNAL_SERVER_ERROR)

    def do_GET(self):
        self.handle_method('GET')

    def do_POST(self):
        self.handle_method('POST')

    def do_PUT(self):
        self.handle_method('PUT')

    def do_DELETE(self):
        self.handle_method('DELETE')


def serve(hub, host='127.0.0.1', port=8095):
    handler = type('BoundHandler', (Handler,), {'hub': hub})
    server = ThreadingHTTPServer((host, port), handler)
    server.daemon_threads = True
    return server


def main(argv=None):
    p = argparse.ArgumentParser(description='Crash Team Racing Create and Play content hub')
    p.add_argument('--host', default='0.0.0.0')
    p.add_argument('--port', type=int, default=8095)
    p.add_argument('--data', default='hub-data')
    p.add_argument('--name', default='Create and Play Hub')
    p.add_argument('--admin-token', default=os.environ.get('CNP_HUB_ADMIN_TOKEN'))
    p.add_argument('--max-upload-mb', type=int, default=1024)
    p.add_argument('--allow-code', action='store_true', help='also take packages with executable patches')
    p.add_argument('--invite', default=os.environ.get('CNP_HUB_INVITE'), help='require this code to make accounts')
    p.add_argument('--scripts', help="the port's scripts/ folder (default: ../scripts)")
    a = p.parse_args(argv)
    hub = Hub(a.data, a.name, a.admin_token, a.max_upload_mb * 1024 * 1024, a.allow_code, a.invite, a.scripts)
    server = serve(hub, a.host, a.port)
    print(f'{a.name}: http://{a.host}:{a.port}{API}/info  (data: {Path(a.data).resolve()})', flush=True)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    return 0


if __name__ == '__main__':
    sys.exit(main())
