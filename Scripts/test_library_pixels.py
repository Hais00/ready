#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Compare the library drawn on the Mac's GPU with the library drawn by a Vulkan
device of its own into scanout images. Offline: SwiftShader, no card, no window.

The same client binary renders every page twice, at the same moment and from the
same model. `library_scanout.cpp` also checks pacing, idle pages, the handover to
a game, the loss of the monitor, and the menu over the live picture of a game that
runs in a third process with a Vulkan device of its own.

`--card APP` is the hardware run: the owner, the client driver and the loader of a
built Ready.app, the monitor of the card, and the READY_ variables of this shell.
It shows every page, then a moving pointer, and reads back the images it showed.
"""
from __future__ import annotations

import argparse
import json
import math
import os
from pathlib import Path
import random
import shutil
import struct
import subprocess
import sys
import zlib

from build_display_library import build_library_client
from build_color_backdrop import build as build_color_backdrop
from test_library_process import flags, invoke
from test_multiprocess import BACKEND, DIRECT, DISPLAY, LINUX, counters, offline, write_json
import test_recording

TESTS = DISPLAY / 'tests'
SHARED = BACKEND / 'SharedLKL'

# Vulkan and Metal both leave the last bit of a filter or a blend to the hardware.
# Qt samples an unscaled layer with the nearest texel: where a card starts at half
# a pixel the center falls on the border of two texels, and each GPU may take the
# other one. The new shell has more rounded edges and fractional settings panel
# placements. Apply the same 0.01% limit to unexplained edge pixels in those
# changed views, with the original strict flat limit and a mean-error guard.
SMALL = 2               # per channel, of 255: rounding of a blend, a filter step or a gradient
LIMITS = dict(edge_fraction=1e-4, flat_largest=1)
CHANGED_EDGES = {'01-library', '02-empty', '03-search', '05-downloads', '06-settings', '07-modal',
                 '10-browse-with-art', '11-browse-without-art', '12-social', '13-launch-failed', '14-keyboard', '101-library-over-game',
                 '106-settings-over-game', '107-modal-over-game', '1session-over-game', '20-after-crash'}


def png(path, width, height, pixel):
    rows = b''.join(b'\0' + b''.join(bytes(pixel(x, y)) for x in range(width)) for y in range(height))
    def part(kind, data):
        return struct.pack('>I', len(data)) + kind + data + struct.pack('>I', zlib.crc32(kind + data))
    path.write_bytes(b'\x89PNG\r\n\x1a\n' + part(b'IHDR', struct.pack('>IIBBBBB', width, height, 8, 6, 0, 0, 0)) +
                     part(b'IDAT', zlib.compress(rows, 6)) + part(b'IEND', b''))


def artwork(folder):
    """Covers with gradients, hard edges, fine detail and a transparent corner."""
    folder.mkdir()
    files = []
    for index in range(4):
        tint = random.Random(index).sample(range(40, 250), 3)
        def pixel(x, y, i=index, c=tint):
            grain = (x * 7 + y * 13 + x * y) % 23
            stripe = 60 if (x // 9 + y // (5 + i)) % 4 == 0 else 0
            wave = int(50 * math.sin((x + i * 20) / 17) * math.cos(y / 23))
            return [max(0, min(255, v * y // 300 + stripe + wave + grain)) for v in c] + [255]
        path = folder / f'cover{index}.png'
        png(path, 200, 300, pixel)
        files.append(path.as_uri())
    path = folder / 'icon.png'
    png(path, 64, 64, lambda x, y: [245, 245, 245, max(0, min(255, int((30 - math.hypot(x - 31.5, y - 31.5)) * 255)))
                                    if math.hypot(x - 31.5, y - 31.5) > 16 else 0])
    return files, path.as_uri()


def pages(folder, covers, icon):
    folder.mkdir()
    icons = {name: icon for name in ('gearshape', 'gamecontroller', 'chevron.left', 'apple.logo', 'card-placeholder',
                                     'arrow.down.circle', 'bell', 'header-record.circle', 'header-gearshape',
                                     'header-speaker.wave.2.fill', 'header-wifi', 'arrow.clockwise')}
    names = ['Città sommersa', 'Œuvre à l’ombre', 'Ångström: Ñandú', 'WAVE AVATAR Type 7', 'ficelle & fjord',
             'Il lungo titolo di un gioco che non entra nella sua scheda', '日本語のゲーム', 'Привет, мир']
    cards = [dict(id=f'g{i}', title=names[i % len(names)], installed=i % 3 != 1, windows=True, macOS=i % 4 == 0,
                  **(dict(artwork=dict(source=covers[i % 4], width=200, height=300)) if i % 5 != 4 else {}))
             for i in range(16)]
    def shelf(games, *, browse=False, apps=True, foreground=None, loading=None):
        entries = [
            dict(id=f'game.{c["id"]}', gameID=c['id'], gameIndex=index, title=c['title'],
                 subtitle='Epic Games · Windows', installed=c['installed'], active=foreground == c['id'],
                 loading=loading == c['id'], primary='Annulla avvio' if loading == c['id'] else
                 'Riprendi' if foreground == c['id'] else 'Gioca' if c['installed'] else 'Installa',
                 initials=''.join(word[0] for word in c['title'].split()[:2]))
            for index, c in enumerate(games) if browse or c['installed'] or loading == c['id']
        ]
        if apps:
            entries.append(dict(id='nav.browser', web='browser', title='Browser', subtitle='In esecuzione',
                                installed=True, active=True, loading=False, primary='Riprendi'))
            entries.append(dict(id='nav.web-chat', web='web-chat', title='Chat', subtitle='chat.example',
                                installed=True, active=False, loading=False, primary='Apri'))
        return sorted(entries, key=lambda card: not (card['active'] or card['loading'])) if not browse else entries

    def alphabet(games):
        # Browse as Ready exports it: in order, with the start of the row of each letter.
        def letter(item):
            first = item['title'][0].upper()
            return {'Å': 'A', 'Œ': 'O', '日': '漢'}.get(first, first)
        items = sorted(shelf(games, browse=True, apps=False), key=lambda item: (letter(item), item['title']))
        letters = [letter(item) for item in items]
        rows = [dict(letter=letter, first=letters.index(letter), count=letters.count(letter)) for letter in dict.fromkeys(letters)]
        return dict(libraryTab='browse', libraryItems=items, hubCount=len(items), hubRows=rows)

    tabs = [dict(id=i, title=t) for i, t in (('overview', 'Generali'), ('accounts', 'Account'), ('display', 'Schermo'), ('performance', 'Prestazioni'),
                                             ('hud', 'HUD'), ('controllers', 'Controller'))]
    home = shelf(cards)
    # Freeze the clock too. A minute boundary during the scanout sequence
    # must not change any pixels between two identical library snapshots.
    base = dict(schema=1, shownTime="21:45", unread=3, icons=icons, cards=cards, selected=2, hubIndex=0, libraryItems=home, libraryTab='home')

    def node(number, role, title, x, y, width, height, **more):
        return dict(dict(id=number, role=role, title=title, x=x, y=y, width=width, height=height, enabled=True, fontSize=14,
                         value=0, color='#ffffff', fill='#323232', stroke='transparent', alignment='left', borderWidth=0), **more)

    options = [dict(title=t, enabled=True) for t in ('Automatico', 'Qualità', 'Veloce')]
    rows = [dict(kind='header', title='Oggi'), dict(kind='file', title='Salvataggio 1', detail='12 KB', badge=''),
            dict(kind='contact', title='Ágata', detail='In gioco: WAVE AVATAR', badge='3', tint='#a1edc2', image=covers[1])]
    wave = [0.5 + 0.4 * math.sin(i / 3.0) for i in range(60)]
    elements = [
        node(1, 'text', 'Impostazioni di prova', 40, 24, 500, 34, fontSize=24, bold=True, fill='transparent'),
        node(2, 'text', 'Un paragrafo che va a capo più volte, con “virgolette”, apostrofi e numeri: 1.234,56 €. ' * 2, 40, 66, 420, 90,
             wraps=True, fontSize=13, color='#b0b0b0', fill='transparent'),
        node(3, 'button', 'Azione', 40, 170, 110, 32), node(4, 'menu', 'Profilo', 170, 170, 140, 32, options=options, value=1),
        node(5, 'menu', 'Compatto', 330, 170, 120, 24, options=options, compact=True),
        node(6, 'toggle', '', 40, 222, 44, 24, value=1, fill='#00000000'), node(7, 'toggle', '', 100, 222, 44, 24, fill='#00000000'),
        node(8, 'checkbox', 'Attiva la prova', 170, 222, 180, 22, value=1, fill='transparent'),
        node(9, 'slider', '', 40, 262, 260, 24, value=37, minimum=0, maximum=100, fill='transparent'),
        node(10, 'segments', '', 320, 262, 300, 30, options=options, value=1, fill='transparent'),
        node(11, 'progress', '', 40, 306, 260, 10, value=0.42), node(12, 'input', '', 320, 306, 220, 30, text='testo scritto'),
        node(13, 'image', '', 660, 24, 110, 165, source=covers[2], fill='transparent'),
        node(14, 'card', '', 40, 350, 740, 120, fill='#1d2320', stroke='#3c4a42', borderWidth=1),
        node(15, 'list', '', 56, 360, 420, 160, rows=rows, fill='transparent', value=1),
        node(16, 'performancePreview', '', 490, 350, 280, 150, fill='#202020', preview=dict(
            width=200, height=90, margin=10, opacity=0.6, top=True, left=True,
            labels=[dict(text='GPU 98 %  62 °C', rect=dict(x=8, y=6, width=180, height=16), fontSize=12, color='#a1edc2')],
            graph=dict(rect=dict(x=8, y=30, width=180, height=50), label='1 s · 8,33 ms',
                       lines=[dict(heights=wave, color='#a1edc2'), dict(heights=wave[::-1], color='#ffb35c')]))),
    ]
    # The third tab: its sections and the conversation below the same header.
    sections = [('friends', 'Amici e chat', 37, 108), ('requests', 'Richieste (2)', 173, 116), ('invites', 'Inviti', 317, 60),
                ('add', 'Aggiungi', 405, 80)]
    header = [node(i, 'button', title, x, 88, width, 38, context='social.nav.' + key)
              for i, (key, title, x, width) in enumerate(sections)]
    header.append(node(5, 'menu', 'Online', 807, 89, 168, 36, options=options, context='social.presence'))
    chat = [dict(kind='message', title='Ágata', detail=text, outgoing=mine, timestamp='21:45')
            for text, mine in (('Ci sei stasera?', False), ('Sì, alle nove.', True), ('Perfetto, porto anche Åsa.', False))]
    friends = [rows[2], dict(rows[2], title='Niño', detail='Online', badge=''), dict(rows[0], title='Offline')]
    social = dict(base, page='social', unread=42, nativePageCoversContent=True, settingsTab='friends',
                  settingsTabs=[dict(id=key, title=title) for key, title, _, _ in sections],
                  socialNavigation=dict(width=1024, height=148, version='nav', elements=header),
                  nativePage=dict(width=926, height=404, background='transparent', version='chat', elements=[
                      node(0, 'list', '', 0, 10, 290, 380, rows=friends, value=0, fill='transparent', context='roster'),
                      node(1, 'list', '', 330, 10, 596, 320, rows=chat, value=2, fill='transparent', context='messages'),
                      node(2, 'input', '', 330, 346, 490, 44, text='', placeholder='Scrivi un messaggio...', maxUTF8Bytes=4096),
                      node(3, 'button', 'Invia', 832, 346, 94, 44, context='social.send')]))
    settings = dict(base, settingsTabs=tabs, nativePageCoversContent=True)
    failure = 'Il gioco si è chiuso prima di mostrare la prima immagine · codice 139.'
    browse = dict(base, page='library', selected=0, **alphabet(cards))
    result = {
        '01-library': dict(base, page='library'),
        '02-empty': dict(base, page='library', cards=[], libraryItems=[], selected=0),
        '03-search': dict(base, page='library', query='fjord', cards=cards[4:6], selected=0, **alphabet(cards[4:6])),
        '04-game': dict(base, page='game', activeGame='g2', gameHero=dict(source=covers[3], width=200, height=300),
                        gameDetail=dict(title=names[2], summary='Un riassunto breve.', description='Una descrizione lunga. ' * 24,
                                        status='Pronto', facts='Windows · 12,4 GB\nUltima sessione: ieri', primaryTitle='Gioca',
                                        primaryEnabled=True, progress=0.35)),
        '05-downloads': dict(base, page='downloads', downloads=dict(
            active=dict(id='a', title=names[3], status='Download', percent='42%', fraction=0.42, artworkGray=covers[0],
                        artworkColor=covers[0], actions=[dict(id='pause', title='Pausa', enabled=True)],
                        curve=dict(rate='118 MB/s', points=[dict(x=i / 59, y=v) for i, v in enumerate(wave)])),
            queued=[dict(id='b', title=names[5], status='In coda', percent='', fraction=0, artworkGray=covers[1],
                         artworkColor=covers[1], actions=[dict(id='up', title='Scarica ora', enabled=True)])], completed=[])),
        '06-settings': dict(settings, page='settings', settingsTab='overview', nativePage=dict(
            width=820, height=560, background='#191919', version='one', elements=elements)),
        '07-modal': dict(base, page='library', modalPage=dict(width=640, height=360, background='#262626', version='two',
                                                              elements=elements[:8])),
        '10-browse-with-art': dict(browse, libraryHeroID=browse['libraryItems'][0]['id'],
                                   libraryHero=dict(source=covers[0], width=200, height=300)),
        '11-browse-without-art': browse,
        '12-social': social,
        # Reduced motion: both sides must show the same moment of a text that otherwise moves.
        '13-launch-failed': dict(base, page='library', reduceMotion=True, libraryItems=[
            dict(item, failure=failure) if item.get('gameID') == 'g2' else item for item in home], selected=2,
            hubIndex=next(i for i, item in enumerate(home) if item.get('gameID') == 'g2')),
    }
    # Glass over the busiest page, with every kind of key.
    result['14-keyboard'] = dict(result['06-settings'], reduceMotion=True)
    for name, model in result.items():
        (folder / f'{name}.json').write_text(json.dumps(model, ensure_ascii=False))
    (folder / '14-keyboard.lines').write_text(keyboard())
    # Leave the lower center clear to measure the game behind the UI.
    session = dict(base, page='session', activeGame='g2', libraryItems=shelf(cards, foreground='g2'), selected=0, nativePage=dict(
        width=900, height=540, background='transparent', version='session',
        elements=[node(0, 'button', 'Chiudi gioco', 40, 104, 190, 46),
                  node(1, 'label', 'Obiettivi', 40, 174, 280, 32, fontSize=22, fill='transparent'),
                  node(2, 'menu', 'Profilo', 620, 210, 242, 38, options=options)]))
    (folder.parent / 'session.json').write_text(json.dumps(session))
    return sorted(result)


def keyboard():
    """The lines of Ready's on-screen keyboard (KeyboardPicture.swift)."""
    def key(identity, column, row, width=1, rows=1, **more):
        return dict(dict(id=identity, x=22 + 68 * column, y=22 + 58 * row, w=68 * width - 8, h=58 * rows - 8, tone=1, name=identity), **more)

    keys = [key(f'r{y}c{x}', x, y, text=text, tone=0) for y, line in enumerate(('1234567890\'', 'qwertyuiopè', 'asdfghjklòà', 'zxcvbnm,.-ù'))
            for x, text in enumerate(line)]
    keys += [key('delete', 11, 0, 2, icon='M9 5 H19.5 C20.9 5 22 6.1 22 7.5 V16.5 C22 17.9 20.9 19 19.5 19 H9 L2.5 12 Z M11 9 L17 15 M17 9 L11 15', hint='X'),
             key('enter', 11, 1, 2, 2, icon='M20 5 V10 C20 12.2 18.2 14 16 14 H4.5 M9.5 9 L4.5 14 L9.5 19', hintIcon='M4 6.5 H20 M4 12 H20 M4 17.5 H20'),
             key('accents', 11, 3, 2, text='àéü'), key('shift', 0, 4, 2, icon='M12 4 L20 12.5 H15.5 V19.5 H8.5 V12.5 H4 Z', tone=2, hint='LT'),
             key('symbols', 2, 4, 2, text='#+=', tone=3, hint='RT'), key('space', 4, 4, 5, icon='M4 10 V14.5 H20 V10', tone=0, hint='Y'),
             key('left', 9, 4, icon='M14.5 5.5 L8 12 L14.5 18.5', hint='LB'), key('right', 10, 4, icon='M9.5 5.5 L16 12 L9.5 18.5', hint='RB'),
             key('close', 11, 4, 2, icon='M20 12 C20 16.4 16.4 20 12 20 C7.6 20 4 16.4 4 12 C4 7.6 7.6 4 12 4 C16.4 4 20 7.6 20 12 Z')]
    return ('keyboard ' + json.dumps(dict(width=928, height=326, solid=False, still=True, keys=keys), ensure_ascii=False) +
            '\nkeyboard-focus ' + json.dumps(dict(selected='r2c4', pressed='', presses=0)) + '\n')


def game_picture(path, width, height):
    """What the game shows behind the menu: colors, hard edges and fine detail."""
    rows = bytearray()
    for y in range(height):
        for x in range(width):
            light = 200 if (x // 40 + y // 40) % 2 else 90
            rows += bytes(((x * 255 // width), light if (x * y) % 7 else 30, (y * 255 // height), 255))
    path.write_bytes(rows)


def verify_blur(work, width, height):
    """A transparent black veil preserves normalized contrast. A blur removes it."""
    def measure(name):
        image = (work / name).read_bytes()
        # Sample only the game between the achievement labels and the
        # telemetry card. Their crisp text must not count as producer detail.
        samples = [image[(y * width + x) * 4 + 1] for y in range(height * 3 // 5, height * 4 // 5)
                   for x in range(width * 3 // 8, width * 13 // 24)]
        mean = sum(samples) / len(samples)
        if mean < 15:
            raise ValueError(f'{name} lost the game image behind the menu')
        return (sum((v - mean) ** 2 for v in samples) / len(samples)) ** .5 / mean

    original = measure('game.bgra')
    for engine in ('apple', 'scanout'):
        contrast = measure(f'1session-over-game.{engine}.bgra')
        if original < .25 or contrast > original * .45:
            raise ValueError(f'{engine} menu did not blur the game ({original:.3f} -> {contrast:.3f})')
        print(f'{engine} overlay normalized contrast {original:.3f} -> {contrast:.3f}')


def compare(work, name, width, height, limits):
    a = (work / f'{name}.apple.bgra').read_bytes()
    b = (work / f'{name}.scanout.bgra').read_bytes()
    return compare_buffers(name, a, b, width, height, limits)


def compare_buffers(name, a, b, width, height, limits):
    """Every channel of every pixel, with symmetric coverage checks for the new shell."""
    if len(a) != len(b) or len(a) != width * height * 4:
        raise ValueError(f'{name}: the images have different sizes')
    stride = width * 4
    result = dict(page=name, different=0, above_small=0, flat_largest=0, largest=0, mean=0.0)
    allow_coverage = name in CHANGED_EDGES
    unexplained = 0
    total = 0
    def bounds(pixels, x, y):
        low = [255] * 3
        high = [0] * 3
        for j in range(max(0, y - 1), min(height, y + 2)):
            for i in range(max(0, x - 1), min(width, x + 2)):
                at = j * stride + i * 4
                for c in range(3):
                    v = pixels[at + c]
                    low[c], high[c] = min(low[c], v), max(high[c], v)
        return low, high

    def covers(low, high, color):
        # A partial texel or contour can exchange coverage with its adjacent
        # pixel. Three integer levels cover numerical rounding of the filter.
        return all(l - 3 <= v <= h + 3 for l, h, v in zip(low, high, color))
    places = {}
    for y in range(height):
        line = y * stride
        if a[line:line + stride] == b[line:line + stride]:
            continue
        for x in range(width):
            at = line + x * 4
            if a[at:at + 3] == b[at:at + 3]:
                continue
            d = max(abs(a[at + c] - b[at + c]) for c in range(3))
            total += d
            result['different'] += 1
            result['largest'] = max(result['largest'], d)
            limits_a = bounds(a, x, y) if d > result['flat_largest'] or d > SMALL else None
            span = max(h - l for l, h in zip(*limits_a)) if limits_a else 0
            if d > result['flat_largest'] and not span:
                result['flat_largest'] = d
            if d <= SMALL:
                continue
            result['above_small'] += 1
            if not (allow_coverage and span > SMALL and covers(*limits_a, b[at:at + 3]) and
                    covers(*bounds(b, x, y), a[at:at + 3])):
                unexplained += 1
            places[x // 64, y // 64] = places.get((x // 64, y // 64), 0) + 1
    result['mean'] = round(total / (width * height), 5)
    result['edge_fraction'] = round(result['above_small'] / (width * height), 6)
    result['unexplained_edges'] = unexplained
    result['unexplained_fraction'] = round(unexplained / (width * height), 6)
    result['worst_tiles'] = [dict(x=k[0] * 64, y=k[1] * 64, pixels=v) for k, v in sorted(places.items(), key=lambda i: -i[1])[:3]]
    result['exact'] = not result['different']
    used = limits.copy()
    if allow_coverage:
        used['unexplained_fraction'] = used.pop('edge_fraction')
        used['mean'] = 0.15
    result['passed'] = all(result[k] <= limit for k, limit in used.items())
    return result


def negative_controls(work, width, height, limits):
    # The edge rule must not hide a shift of the shell or a color regression.
    name = '01-library'
    image = (work / f'{name}.apple.bgra').read_bytes()
    pitch = width * 4
    shifted = b''.join(image[i:i + 4] + image[i:i + pitch - 4] for i in range(0, len(image), pitch))
    changed = bytearray(image)
    for channel in range(3):
        changed[channel::4] = bytes(min(255, v + 5) for v in image[channel::4])
    results = {label: compare_buffers(name, image, data, width, height, limits)['passed']
               for label, data in [('one_pixel_shift', shifted), ('color_offset', changed)]}
    if any(results.values()):
        raise AssertionError('The comparison accepted a deliberate regression')
    return {label: not passed for label, passed in results.items()}


def picture(work, name, width, height):
    """Both versions and their difference, for a person to look at."""
    a, b = ((work / f'{name}.{kind}.bgra').read_bytes() for kind in ('apple', 'scanout'))
    for kind, data in (('apple', a), ('scanout', b)):
        png(work / f'{name}.{kind}.png', width, height, lambda x, y, d=data: (d[(y * width + x) * 4 + 2], d[(y * width + x) * 4 + 1],
                                                                             d[(y * width + x) * 4], 255))
    png(work / f'{name}.difference.png', width, height, lambda x, y: [min(255, 16 * abs(a[(y * width + x) * 4 + c] -
                                                                      b[(y * width + x) * 4 + c])) for c in (2, 1, 0)] + [255])


def build(work, qt, sdk, card):
    app = work / 'app'
    (app / 'MacOS').mkdir(parents=True)
    build_library_client(app / 'MacOS/ReadyLibraryClient', qt, sdk / 'include', minimum_os='11.0')
    if card:
        (app / 'Frameworks').symlink_to(card / 'Contents/Frameworks')
    else:
        (app / 'Frameworks').mkdir()
        (app / 'Frameworks/libvulkan.1.dylib').symlink_to(sdk / 'lib/libvulkan.1.dylib')
    includes = ['-I', DIRECT, '-I', SHARED, '-I', sdk / 'include']
    def run(*command):
        invoke(work, command)
    for name, target in (('Scanout', 'broker'), ('Pages', 'pages')):
        run('clang', '-std=gnu11', '-O2', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', *includes, '-c', SHARED / f'{name}.c',
            '-o', work / f'{target}.o')
    run('clang', '-std=gnu11', '-O2', '-Wall', '-Werror', TESTS / 'library_launcher.c', '-o', app / 'MacOS/launcher')
    for name in ('game-blur.vert', 'game-blur.frag', 'game-blur.comp'): # the app has no Metal variant: nothing there needs it
        (work / 'scene').mkdir(exist_ok=True)
        run(qt / 'bin/qsb', *(['--batchable'] if name.endswith('.vert') else []), '--msl', '20', '-o', work / f'scene/{name}.qsb', DISPLAY / name)
    build_color_backdrop(work / 'scene', qt, download=False)
    for check in ([], ['-fsanitize=address,undefined', '-fno-sanitize-recover=all'], ['-fsanitize=thread']):
        run('clang', '-std=gnu11', '-O1', *check, *includes, BACKEND / 'tests/scanout_test.c', SHARED / 'Scanout.c', SHARED / 'Pages.c',
            '-o', work / 'scanout-test')
        invoke(work, [work / 'scanout-test'], run=True, timeout=60, env=dict(TSAN_OPTIONS='halt_on_error=1'))
    if not card:
        run('clang', '-std=gnu11', '-O2', '-Wall', '-Werror', *includes, '-dynamiclib', TESTS / 'scanout_cpu.c',
            '-o', app / 'Frameworks/ReadyGPUClient.dylib')
        run('clang++', '-std=c++20', '-O2', '-Wall', '-Werror', *includes, TESTS / 'scanout_game.cpp', '-o', app / 'MacOS/game')
    web = DISPLAY.parents[2] / 'Sources/ReadyHostedView'
    run('clang', '-std=gnu11', '-O2', '-Wall', '-Werror', '-I', web / 'include', '-c', web / 'ReadyWebFrame.c',
        '-o', work / 'web.o')
    run('clang++', '-std=c++20', '-O2', '-Wall', '-framework', 'CoreFoundation', '-framework', 'Security', *includes,
        '-I', web / 'include', TESTS / 'library_scanout.cpp', DISPLAY / 'ReadyLibraryChannel.cpp', work / 'broker.o', work / 'pages.o',
        work / 'web.o', '-o', app / 'MacOS/ReadyEngine')
    # The resident module's entry point lives in its own copy of the app, as ReadyEngine.
    direct = work / 'direct/MacOS'
    direct.mkdir(parents=True)
    (direct.parent / 'Frameworks').symlink_to(app / 'Frameworks')
    shutil.copy2(app / 'MacOS/ReadyLibraryClient', direct / 'ReadyLibraryClient')
    run('clang', '-O2', '-I', sdk / 'include', '-c', DIRECT / 'ReadyDirectVulkan.c', '-o', work / 'direct.o')
    run('clang++', *flags(qt, sdk), '-std=c++20', '-Wno-deprecated', '-I', SHARED, '-Wl,-dead_strip', TESTS / 'library_direct.cpp',
        DISPLAY / 'ReadyLibraryChannel.cpp', LINUX / 'vulkan/ReadyLinuxVulkan.cpp', DIRECT / 'ReadyVulkanUploads.cpp', work / 'direct.o', work / 'broker.o', work / 'pages.o',
        '-o', direct / 'ReadyEngine')
    imports = offline(work, ['otool', '-L', app / 'MacOS/ReadyLibraryClient']).stdout
    assert not any(name in imports for name in ('ReadyGPU', 'OpenPCI', 'liblkl'))
    scene = work / 'scene'
    for path in [*DISPLAY.glob('*.qml'), DISPLAY / 'ReadyStrings.js']:
        (scene / path.name).write_bytes(path.read_bytes())
    return app, scene / 'ReadyLibrary.qml'


def direct(work, app, qml, driver, game):
    """Ready's side: the resident module starts the owner's program and passes input on."""
    (work / 'model.json').write_text(json.dumps(dict(json.loads((work / 'pages/01-library.json').read_text()), wantsViewport=True)))
    out = invoke(work, [work / 'direct/MacOS/ReadyEngine', work], run=True, timeout=60, env=dict(
        READY_TEST_ICD=str(driver), READY_TEST_GAME=game, READY_LIBRARY_OWNER=str(app / 'MacOS/launcher'), READY_LIBRARY_OWNER_BACKEND='-',
        QT_VULKAN_LIB='-', READY_DISPLAY_LIBRARY_SCENE=str(qml), READY_DISPLAY_LIBRARY_MODEL=str(work / 'model.json'),
        READY_DISPLAY_LIBRARY_SCALE='1', READY_COLOR_BACKDROP_PHASE='0'))
    record, = counters(out.stdout, 'DIRECT')
    return dict(record, beside=counters(out.stdout, 'BESIDE')[0], slow=counters(out.stdout, 'SLOW')[0])


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--work', type=Path, required=True, help='new private scratch directory')
    parser.add_argument('--sdk', type=Path, help='Ready Vulkan SDK')
    parser.add_argument('--qt', type=Path, help='Ready Qt directory')
    parser.add_argument('--software-driver', type=Path, help='libvk_swiftshader.dylib')
    parser.add_argument('--reference', type=Path, help='an earlier ReadyLibraryClient for the Mac side')
    parser.add_argument('--card', type=Path, metavar='APP', help='hardware: the Ready.app with the owner of the card')
    parser.add_argument('--size', default='1280x720')
    parser.add_argument('--scale', default='1.25')
    parser.add_argument('--refresh', type=int, default=60000, help='of the simulated monitor, in mHz')
    parser.add_argument('--compare', action='store_true', help='only compare the images in --work')
    parser.add_argument('--pictures', action='store_true', help='also write PNG files')
    parser.add_argument('--session-preview', type=Path, help='session.page.json and session.metrics.json from GameSessionOverlayTests')
    args = parser.parse_args()
    work = args.work.resolve()
    width, height = map(int, args.size.split('x'))
    record = dict(schema=1, size=args.size, scale=float(args.scale), refresh_millihz=args.refresh,
                  driver='card' if args.card else 'SwiftShader', physical_card=bool(args.card))
    if not args.compare:
        if not (args.sdk and args.qt and (args.software_driver or args.card)):
            parser.error('A run needs --sdk, --qt and --software-driver or --card')
        card = args.card.resolve(strict=True) if args.card else None
        work.mkdir(mode=0o700)
        app, qml = build(work, args.qt.resolve(strict=True), args.sdk.resolve(strict=True), card)
        covers, icon = artwork(work / 'artwork')
        pages(work / 'pages', covers, icon)
        if args.session_preview:
            fixture = json.loads((work / 'session.json').read_text())
            fixture['nativePage'] = json.loads((args.session_preview / 'session.page.json').read_text())
            (work / 'session.json').write_text(json.dumps(fixture))
            shutil.copyfile(args.session_preview / 'session.metrics.json', work / 'performance.json')
        command = [app / 'MacOS/ReadyEngine', app / 'MacOS/ReadyLibraryClient', qml, work / 'pages', work, str(width), str(height),
                   args.scale, str(args.refresh)]
        reference = {}
        if args.reference: # a client looks for its owner in its own folder
            shutil.copy2(args.reference, app / 'MacOS/Reference')
            reference = dict(READY_TEST_REFERENCE=str(app / 'MacOS/Reference'))
        if card:
            contents = card / 'Contents'
            launcher = [contents / 'Helpers/ReadyGPUOwner', '--program', contents / 'Frameworks/libvulkan.1.dylib',
                        contents / 'Frameworks/ReadyGPUOwner.dylib']
            driver = {k: v for k, v in os.environ.items() if k.startswith('READY_')}
            command.append('card')
        else:
            launcher = [app / 'MacOS/launcher', '--program', '-', '-']
            driver = dict(READY_TEST_ICD=str(args.software_driver.resolve(strict=True)), READY_TEST_PICTURE=str(work / 'game.bgra'),
                          READY_TEST_GAME='\n'.join(map(str, (app / 'MacOS/game', args.sdk.resolve() / 'lib/libvulkan.1.dylib',
                                                              app / 'Frameworks/ReadyGPUClient.dylib', work / 'game.bgra'))))
            game_picture(work / 'game.bgra', width, height)
        try:
            out = offline(work, command, launch=True, timeout=400,
                                 extra=dict(driver, **reference, HOME=str(work), READY_TEST_LAUNCHER='\n'.join(map(str, launcher))))
        except subprocess.CalledProcessError as error:
            (work / 'failed.log').write_text(error.stdout + '\n' + error.stderr)
            print(error.stdout[-3000:], error.stderr[-4000:], sep='\n', file=sys.stderr)
            raise SystemExit(1)
        (work / ('card.log' if card else 'scanout.log')).write_text(out.stderr)
        if card:
            record['cadence'] = counters(out.stdout.replace('READY_LIBRARY_CLIENT cadence', 'CADENCE'), 'CADENCE')
        for tag in () if card else (*(('WEBPAGE',) if 'WEBPAGE ' in out.stdout else ()), 'IDLE', 'MOTION', 'GAME', 'RETURN', 'LOSS', 'DIRECT', 'OPEN', 'LIVE', 'CLOSE',
                                        'MODE', 'CRASH', 'LEFT', 'SCANOUT'):
            record[tag.lower()], = counters(out.stdout, tag)
        if not card:
            record['module'] = direct(work, app, qml, args.software_driver.resolve(strict=True), driver['READY_TEST_GAME'])
            # The same monitor and programs, with a recording of them. Its stream is checked with the host's ffmpeg.
            if shutil.which('ffmpeg', path=os.environ.get('PATH', '') + ':/opt/homebrew/bin:/usr/local/bin'):
                (work / 'recording').mkdir(mode=0o700)
                record['recording'] = test_recording.monitor(work / 'recording', args.sdk.resolve(), args.software_driver.resolve(), sanitize=False)
    names = sorted(p.name.removesuffix('.apple.bgra') for p in work.glob('*.apple.bgra'))
    assert names, 'no page was rendered'
    if not args.card and (work / 'session.json').is_file():
        verify_blur(work, width, height)
    # NVIDIA and Apple round each blend their own way. Two of them over the soft
    # background of a game add up to 2 of 255, also where the Mac's picture is flat.
    limits = dict(LIMITS, flat_largest=SMALL) if args.card else LIMITS
    record['limits'] = dict(limits, small=SMALL)
    record['pages'] = [compare(work, name, width, height, limits) for name in names]
    if '01-library' in names:
        record['negative_controls_rejected'] = negative_controls(work, width, height, limits)
    for page in record['pages']:
        print(json.dumps(page))
        if args.pictures:
            picture(work, page['page'], width, height)
    write_json(work / 'pixels.json', record)
    print(json.dumps({k: v for k, v in record.items() if k not in ('pages', 'limits')}))
    if not all(page['passed'] for page in record['pages']):
        raise SystemExit('The two renderings differ')


if __name__ == '__main__':
    main()
