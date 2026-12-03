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

Nothing here can stop a launch: without a hub, the game starts as before.
"""
import os
import subprocess
import sys
import threading
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))


def no_console():
    return getattr(subprocess, 'CREATE_NO_WINDOW', 0)


def before_mods(data, env, log=print):
    import cnp_client as cc
    p = cc.Paths(data)
    try:
        s = cc.settings(p)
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
    if process is None:
        return
    try:
        process.wait(timeout=8)   # it ends by itself when the game has
    except subprocess.TimeoutExpired:
        process.kill()
