# SPDX-License-Identifier: GPL-2.0-or-later
"""Create and Play's part of a launch (run.py): before the mods are mounted, and while the game runs.

before_mods   the cloud cache trimmed to its size (scripts/cnp_client.py evict), the racer fallback
              table written, and the game's environment:
                BB_CNP_DATA, BB_CNP_PYTHON, BB_CNP_CLIENT  the in-game Custom Content screen runs the
                                                           client with these (gpu/shim/cnp_content.cpp)
                BB_CNP_FALLBACKS        racer=fallback lines (src/runtime_cnp.c reads them, again when
                                        they change)
                BB_CNP_MISSED           where the game lists the racers it met and could not show
                BB_CNP_ROSTER           where the game lists the online room's players
                BB_CNP_PUBLIC_CUSTOM    show | fallback: custom racers in public lobbies
                BB_CNP_DEFAULT_FALLBACK the racer an unknown custom racer becomes (DriverCrash)
              Then the player's loadout goes to the hub in the background (others prefetch it).
start_watcher the lobby cache for this session: `cnp_client.py lobby --watch --until-pid <game>`.

A hub address on this PC (127.0.0.1 / localhost, the default) with nothing answering there: the port's own
hub (server/cnp_hub.py, data in <data>/hub-data) is started for the session and stopped with the game.

Nothing here can stop a launch: without a hub, the game starts as before.
"""
import os
import subprocess
import sys
import threading
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
LOCAL_HUB = None   # the hub this launch started (start_local_hub), stopped with the watcher


def no_console():
    return getattr(subprocess, 'CREATE_NO_WINDOW', 0)


def start_local_hub(data, hub_url, log=print):
    """The port's hub on this PC when the address is local and nothing answers there."""
    global LOCAL_HUB
    import time
    import urllib.parse
    import urllib.request
    url = urllib.parse.urlparse(hub_url)
    if url.scheme != 'http' or url.hostname not in ('127.0.0.1', 'localhost'):
        return False
    info = hub_url.rstrip('/') + '/api/v1/info'

    def answers(timeout):
        try:
            with urllib.request.urlopen(info, timeout=timeout):
                return True
        except OSError:
            return False
    if answers(1):
        return True
    server = HERE.parent / 'server' / 'cnp_hub.py'
    if not server.is_file():
        return False
    try:
        LOCAL_HUB = subprocess.Popen([sys.executable, '-X', 'utf8', str(server), '--host', '127.0.0.1',
                                      '--port', str(url.port or 80), '--data', str(Path(data) / 'hub-data')],
                                     stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                                     creationflags=no_console())
    except OSError:
        return False
    # stopped with the launch however it ends: a launch that failed before the game (04/12: the mod session
    # refused) left it running with nothing to stop it
    import atexit
    atexit.register(stop_local_hub)
    for _ in range(30):
        if answers(0.5):
            log(f'Create and Play: started the hub on this PC ({hub_url}, data in {Path(data) / "hub-data"})')
            return True
        time.sleep(0.2)
    return False


def before_mods(data, env, log=print):
    import cnp_client as cc
    p = cc.Paths(data)
    try:
        s = cc.settings(p)
        start_local_hub(data, s['hub'], log)
        removed = cc.evict(p)
        if removed:
            log(f'Create and Play: {len(removed)} cloud item(s) removed (cache over {s["cache_mb"]} MB)')
        racers = cc.write_fallbacks(p)
        p.missed.write_text('', encoding='utf-8')
        p.roster.write_text('', encoding='utf-8')
    except (OSError, ValueError, cc.CnpError) as error:
        log(f'Create and Play: not prepared ({error}); the game starts without it')
        return
    env['BB_CNP_DATA'] = str(Path(data).resolve())
    env['BB_CNP_PYTHON'] = sys.executable
    env['BB_CNP_CLIENT'] = str(HERE / 'cnp_client.py')
    env['BB_CNP_FALLBACKS'] = str(p.fallbacks.resolve())
    env['BB_CNP_MISSED'] = str(p.missed.resolve())
    env['BB_CNP_ROSTER'] = str(p.roster.resolve())
    env['BB_CNP_PUBLIC_CUSTOM'] = s['public_custom']
    env['BB_CNP_DEFAULT_FALLBACK'] = s['default_fallback']
    cloud = sum(1 for r in cc.records(p).values() if r.get('mode') in ('cloud', 'lobby'))
    log(f'Create and Play: hub {s["hub"]}, {racers} known custom racer(s), {cloud} from the cloud cache, '
        f'public lobbies: {"custom racers shown" if s["public_custom"] == "show" else "fallback racers"}')

    def publish():
        try:
            cc.loadout(p)
        except (cc.CnpError, OSError, ValueError):
            pass   # no account or no hub: others simply do not prefetch this player's racer
    threading.Thread(target=publish, daemon=True).start()


RELAUNCH_MARKER = 'cnp_relaunch'


def take_relaunch(data):
    """True once after the Custom Content screen's Restart now, or leaving it after new content (it writes
    <data>/cnp_relaunch before the game's own restart): run.py then prepares the whole launch again, so new
    content is mounted, and that start goes straight to the main menu (BB_QUICK_START)."""
    marker = Path(data) / RELAUNCH_MARKER
    try:
        marker.unlink()
        return True
    except OSError:
        return False


def start_watcher(env, pid):
    """The lobby cache's background process for the game `pid`, or None."""
    if not env.get('BB_CNP_DATA'):
        return None
    command = [env.get('BB_CNP_PYTHON') or sys.executable, '-X', 'utf8', env['BB_CNP_CLIENT'],
               '--data', env['BB_CNP_DATA'], 'lobby', '--watch', '--until-pid', str(pid)]
    try:
        return subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                                stderr=subprocess.DEVNULL, creationflags=no_console())
    except OSError:
        return None


def stop_watcher(process):
    if process is not None:
        try:
            process.wait(timeout=8)   # it ends by itself when the game has
        except subprocess.TimeoutExpired:
            process.kill()
    stop_local_hub()


def stop_local_hub():
    global LOCAL_HUB
    if LOCAL_HUB is not None:
        LOCAL_HUB.terminate()
        try:
            # gone before a reload's new launch looks for a hub: one still answering there would be
            # taken as running, and the session left without one once it ends
            LOCAL_HUB.wait(timeout=5)
        except subprocess.TimeoutExpired:
            LOCAL_HUB.kill()
        LOCAL_HUB = None
