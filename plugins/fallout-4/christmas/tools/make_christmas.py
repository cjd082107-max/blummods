"""
Builds Carter's Fallout 4 Christmas files from his own game data (nothing from the game is stored in the repo).

    python -I make_christmas.py <Fallout 4 Data folder> <output folder> [--santa <Santa .esp>] [--report file]

Writes into <output folder> (a copy of the Data layout):
    BlumModsChristmas.esl                          small light plugin (see below)
    Materials/Effects/BlumMods/Snowflakes.BGEM     snowflake particle material (made from the vanilla raindrop one)
    Textures/Effects/BlumMods/Snowflake_d.dds      64x64 soft snowflake

BlumModsChristmas.esl holds:
    - BlumXmasSnow (SPGD): slow, soft snowflakes, about half the particles of vanilla rain.
    - BlumXmasSnowWeather (WTHR): a copy of vanilla "CommonwealthOvercast" with that snow. The F4SE add-on forces it
      while Christmas mode is on and gives the sky back to the game when it is switched off.
    - Two non-shadow Christmas lights (LIGH), red and green, copied from Bethesda's Vault 111 Xmas lights.
    - Per settlement (the 29 base-game Commonwealth workshops): one disabled "switch" marker, plus Bethesda's own
      Vault 111 Christmas light strings along the roof edges of nearby houses, a lit Christmas tree by the workbench
      and 2 small lights. Everything hangs off the marker (enable parent), so it all stays hidden until the add-on
      enables that settlement's marker (only settlements the player owns, only while Christmas mode is on). The game
      itself draws them only when their area is loaded, i.e. when Carter is nearby.
    - (with --santa) a cosmetic copy of the Santa outfit that uses a spare body slot and has no armor rating.
"""
import math
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from esm2 import ESM, sub, subs, ref_base, ref_pos, ref_scale, obnd  # noqa: E402

FORM_VERSION = 131
COMMONWEALTH = 0x3C
WORKBENCH = 0xC1AEB
XMARKER = 0x3B
LINES = [(0x6533A, 512.0), (0x6533C, 256.0), (0x65345, 128.0)]  # VltXmasLightsLine03Wide / 01 / 04Half
TREE = 0x8BE74            # VltXmasTree01 (169 tall, lit)
LIGHT_SRC = 0x8BE83       # Xmas_Red_wide_FU
MAX_STRINGS = 40          # per settlement
MAX_BUILDINGS = 10        # per settlement
RADIUS = 2600.0           # around the workbench
SKIP_WORDS = ('tree', 'shrub', 'hedge', 'rock', 'cliff', 'rubble', 'roof', 'dormer', 'debris', 'ground', 'grass',
              'road', 'bridge', 'cave', 'water', 'vine', 'bush', 'trash', 'pile', 'fern', 'log', 'stump', 'sign',
              'billboard', 'power', 'pylon', 'tower', 'fence', 'pipe', 'blast', 'crater', 'mound', 'dirt', 'mud',
              'decal', 'fx', 'lod', 'marker', 'car', 'bus', 'truck', 'boat', 'ship', 'plane', 'vert', 'barricade')


# ---------------------------------------------------------------- record writing
def sr(name, data):
    if len(data) > 0xFFFF:
        return b'XXXX' + struct.pack('<HI', 4, len(data)) + name.encode() + struct.pack('<H', 0) + data
    return name.encode() + struct.pack('<H', len(data)) + data


def zstr(s):
    return s.encode('latin1') + b'\0'


def record(typ, fid, parts, flags=0):
    data = b''.join(parts)
    return typ.encode() + struct.pack('<IIIIHH', len(data), flags, fid, 0, FORM_VERSION, 0) + data


def grup(label, gtype, content):
    if isinstance(label, int):
        label = struct.pack('<I', label)
    return b'GRUP' + struct.pack('<I', 24 + len(content)) + label + struct.pack('<iHHI', gtype, 0, 0, 0) + content


def copy_subs(rec, drop=(), replace=None):
    replace = replace or {}
    out = []
    for name, data in subs(rec.data):
        if name in drop:
            continue
        out.append(sr(name, replace.get(name, data)))
    return out


# ---------------------------------------------------------------- geometry (Bethesda heading: clockwise from +Y)
def rot(x, y, r):
    return x * math.cos(r) + y * math.sin(r), -x * math.sin(r) + y * math.cos(r)


def heading_for(dx, dy):
    """rotation Z that points a model's local +X along (dx, dy)"""
    return math.atan2(-dy, dx) % (2 * math.pi)


def building_edges(ref, base):
    """the 4 top edges of a placed object's bounding box, in world space, each pushed 6 units outward"""
    p = ref_pos(ref)
    if abs(p[3]) > 0.05 or abs(p[4]) > 0.05:
        return None, None  # tilted: skip
    ob = obnd(base)
    s = ref_scale(ref)
    x0, y0, z0, x1, y1, z1 = (v * s for v in ob)
    r = p[5]
    top = p[2] + z1
    corners = [(x0 - 6, y0 - 6), (x1 + 6, y0 - 6), (x1 + 6, y1 + 6), (x0 - 6, y1 + 6)]
    world = [(p[0] + a, p[1] + b) for a, b in (rot(cx, cy, r) for cx, cy in corners)]
    edges = [(world[i], world[(i + 1) % 4]) for i in range(4)]
    return edges, top


def fill_edge(a, b, z):
    """light strings end to end along a->b (greedy 512/256/128), centred; returns [(base, x, y, z, rz)]"""
    dx, dy = b[0] - a[0], b[1] - a[1]
    length = math.hypot(dx, dy)
    if length < 120:
        return []
    ux, uy = dx / length, dy / length
    pieces = []
    left = length + 8  # may hang 4 units past each end
    for base, l in LINES:
        while left >= l:
            pieces.append((base, l))
            left -= l
    used = sum(l for _, l in pieces)
    t = (length - used) / 2
    rz = heading_for(dx, dy)
    out = []
    for base, l in pieces:
        out.append((base, a[0] + ux * t, a[1] + uy * t, z, rz))
        t += l
    return out


HOUSE_WORDS = ('res01', 'house', 'cabin', 'redrext', 'cottage', 'barn', 'shed', 'diner', 'store')
PANEL_SKIP = ('int', 'hole', 'moss', 'vine', 'decal', 'roof', 'trim', 'stud', 'cap', 'castle', 'rubble', 'hw',
              'stair', 'bridge', 'support', 'fence', 'pipe')


def classify(esm, ref, base):
    """'house' (whole wall block: strings on all 4 top edges), 'panel' (one outside wall panel: one string along
    its top) or None"""
    if base.type not in ('STAT', 'SCOL') or ref.flags & 0x820:  # deleted / initially disabled
        return None
    p = ref_pos(ref)
    if p is None or abs(p[3]) > 0.05 or abs(p[4]) > 0.05:
        return None  # tilted or fallen over
    name = (esm.name(base.fid) or '').lower()
    ob = obnd(base)
    if not ob:
        return None
    s = ref_scale(ref)
    sx, sy, sz = (ob[3] - ob[0]) * s, (ob[4] - ob[1]) * s, (ob[5] - ob[2]) * s
    if any(w in name for w in HOUSE_WORDS) and not any(w in name for w in SKIP_WORDS + ('interior',)):
        if min(sx, sy) >= 300 and max(sx, sy) <= 3000 and 200 <= sz <= 700:
            return 'house'
    if 'wall' in name and not any(w in name for w in PANEL_SKIP):
        if min(sx, sy) <= 60 and 200 <= max(sx, sy) <= 600 and 170 <= sz <= 420:
            return 'panel'
    return None


def panel_line(ref, base, toward):
    """line along the top of a thin wall panel, on the face that looks toward `toward` (the workbench), 4 units out
    so the hanging bulbs are not inside the wall: (a, b, top)"""
    p = ref_pos(ref)
    ob = obnd(base)
    s = ref_scale(ref)
    x0, y0, z0, x1, y1, z1 = (v * s for v in ob)
    # the workbench in the panel's own coordinates
    lx, ly = rot(toward[0] - p[0], toward[1] - p[1], -p[5])
    if (x1 - x0) >= (y1 - y0):
        cy = y1 + 4 if ly > (y0 + y1) / 2 else y0 - 4
        la, lb = (x0, cy), (x1, cy)
    else:
        cx = x1 + 4 if lx > (x0 + x1) / 2 else x0 - 4
        la, lb = (cx, y0), (cx, y1)
    a = rot(*la, p[5])
    b = rot(*lb, p[5])
    return (p[0] + a[0], p[1] + a[1]), (p[0] + b[0], p[1] + b[1]), p[2] + z1


# ---------------------------------------------------------------- assets
def snowflake_dds(size=64):
    px = bytearray()
    c = (size - 1) / 2
    for y in range(size):
        for x in range(size):
            d = math.hypot(x - c, y - c) / c
            a = max(0.0, 1.0 - d) ** 1.6
            # a faint six-armed sparkle on top of the soft dot
            ang = math.atan2(y - c, x - c)
            a = min(1.0, a + 0.35 * max(0.0, math.cos(3 * ang)) ** 8 * max(0.0, 1 - d))
            px += bytes((255, 255, 255, int(a * 255)))
    hdr = struct.pack('<4sIIIIIII44sI', b'DDS ', 124, 0x100F, size, size, size * 4, 0, 1, b'\0' * 44, 32)
    hdr += struct.pack('<I4sIIIII', 0x41, b'\0' * 4, 32, 0x00FF0000, 0x0000FF00, 0x000000FF, 0xFF000000)
    hdr += struct.pack('<IIIII', 0x1000, 0, 0, 0, 0)
    return hdr + bytes(px)


def snow_bgem(raindrop):
    """the vanilla raindrop material, pointed at our snowflake texture and made pure white"""
    old = b'Effects/FXRaindrops_D.DDS\0'
    i = raindrop.find(old)
    assert i > 4 and struct.unpack_from('<I', raindrop, i - 4)[0] == len(old), 'unexpected raindrop BGEM'
    new = b'Effects/BlumMods/Snowflake_d.dds\0'
    out = raindrop[:i - 4] + struct.pack('<I', len(new)) + new + raindrop[i + len(old):]
    tint = struct.pack('<3f', *struct.unpack_from('<3f', raindrop, 0x77))
    j = out.find(tint)
    if j > 0:
        out = out[:j] + struct.pack('<3f', 1.0, 1.0, 1.0) + out[j + 12:]
    return out


# ---------------------------------------------------------------- main
def main():
    args = sys.argv[1:]
    data_dir, out_dir = args[0], args[1]
    santa = args[args.index('--santa') + 1] if '--santa' in args else None
    report_path = args[args.index('--report') + 1] if '--report' in args else None
    esm = ESM(os.path.join(data_dir, 'Fallout4.esm'))
    report = []
    next_id = [0x800]

    # only master is Fallout4.esm (the Santa copy keeps nothing of the outfit's plugin but model paths)
    masters = ['Fallout4.esm']
    own = len(masters) << 24

    def new_id():
        fid = own | next_id[0]
        next_id[0] += 1
        assert next_id[0] <= 0x1000, 'ESL is full'
        return fid

    groups = {}

    def add(typ, rec_bytes):
        groups.setdefault(typ, []).append(rec_bytes)

    # snow particles
    rain = esm.byid[esm.edid['RealRain']]
    d = bytearray(sub(rain.data, 'DATA'))

    def setf(i, v):
        struct.pack_into('<f', d, i * 8, v)

    def setu(i, v):
        struct.pack_into('<I', d, i * 8, v)
    setf(0, 95.0)    # gravity velocity (rain 775): slow fall
    setf(1, 25.0)    # rotation velocity
    setf(2, 2.6)     # particle size x
    setf(3, 2.6)     # particle size y
    setf(4, 6.0)     # centre offset min: gentle sway
    setf(5, 22.0)    # centre offset max
    setf(6, 180.0)   # initial rotation range
    setu(7, 1)       # subtextures x
    setu(8, 1)       # subtextures y
    setu(9, 1)       # type: snow
    setu(10, 1400)   # box size
    setf(11, 3.5)    # density (rain 7)
    snow_id = new_id()
    add('SPGD', record('SPGD', snow_id, [sr('EDID', zstr('BlumXmasSnow')), sr('DATA', bytes(d)),
                                         sr('MNAM', zstr('effects\\BlumMods\\Snowflakes.BGEM'))]))

    # snow weather
    oc = esm.byid[esm.edid['CommonwealthOvercast']]
    wd = bytearray(sub(oc.data, 'DATA'))
    wd[0] = 0x50     # calmer wind
    wd[6] = 0x80     # precipitation begin fade in (as vanilla rain)
    wd[7] = 0xA3     # precipitation end fade out
    wd[11] = 0x48    # flags: snow + rain occlusion
    weather_id = new_id()
    add('WTHR', record('WTHR', weather_id, copy_subs(oc, replace={
        'EDID': zstr('BlumXmasSnowWeather'), 'MNAM': struct.pack('<I', snow_id), 'DATA': bytes(wd)})))

    # two non-shadow lights
    src = esm.byid[LIGHT_SRC]
    lights = []
    for name, rgb in (('BlumXmasLightRed', (255, 40, 30)), ('BlumXmasLightGreen', (40, 255, 60))):
        ld = bytearray(sub(src.data, 'DATA'))
        struct.pack_into('<I', ld, 4, 320)                       # radius
        ld[8:12] = bytes((*rgb, 0))
        flags = struct.unpack_from('<I', ld, 12)[0]
        flags &= ~(0x400 | 0x800 | 0x1000 | 0x2000)               # no shadows, plain omni
        struct.pack_into('<I', ld, 12, flags)
        fid = new_id()
        lights.append(fid)
        add('LIGH', record('LIGH', fid, copy_subs(src, replace={'EDID': zstr(name), 'DATA': bytes(ld)})))

    # 0x804-0x80F are kept for the cosmetic Santa outfit (fixed ids the add-on knows); settlements start at 0x810
    santa_ids = iter(range(own | 0x804, own | 0x810))
    next_id[0] = 0x810

    # settlements
    refs_out = []
    benches = [r for r in esm.refs if ref_base(r) == WORKBENCH and r.world == COMMONWEALTH]
    candidates = []
    for r in esm.refs:
        if r.world == COMMONWEALTH and r.type == 'REFR':
            b = esm.byid.get(ref_base(r))
            kind = classify(esm, r, b) if b is not None else None
            if kind:
                candidates.append((r, b, kind, ref_pos(r)))
    settlements = []
    for wb in sorted(benches, key=lambda r: r.fid):
        wp = ref_pos(wb)
        marker = new_id()
        mname = esm.name(wb.fid) or f'{wb.fid:06X}'
        refs_out.append(record('REFR', marker, [sr('EDID', zstr('BlumXmasSwitch_' + mname)),
                                                 sr('NAME', struct.pack('<I', XMARKER)),
                                                 sr('DATA', struct.pack('<6f', *wp))], flags=0x400 | 0x800))
        parent = sr('XESP', struct.pack('<II', marker, 0))
        placed = []
        near = []
        for r, b, kind, p in candidates:
            d = math.hypot(p[0] - wp[0], p[1] - wp[1])
            if d > RADIUS:
                continue
            # ground floor only: the top of the piece is 1.5-7 m above the workbench's floor
            top = p[2] + obnd(b)[5] * ref_scale(r)
            if not (150 <= top - wp[2] <= 700):
                continue
            near.append((d, r, b, kind))
        near.sort(key=lambda t: t[0])
        used = []
        for _, r, b, kind in near:
            if len(placed) >= MAX_STRINGS or len(used) >= MAX_BUILDINGS * 4:
                break
            if kind == 'house':
                edges, top = building_edges(r, b)
            else:
                a, c, top = panel_line(r, b, wp)
                edges = [(a, c)]
            new = []
            for a, c in edges:
                new += fill_edge(a, c, top - 2)
            if not new or len(placed) + len(new) > MAX_STRINGS:
                continue
            placed += [(base, (x, y, z, 0.0, 0.0, rz)) for base, x, y, z, rz in new]
            used.append(esm.name(b.fid))
        # the tree: 230 units to the workbench's right, same floor height, plus a red and a green light at it
        tx, ty = rot(230, 0, wp[5])
        tree = (wp[0] + tx, wp[1] + ty, wp[2], 0.0, 0.0, wp[5])
        placed.append((TREE, tree))
        placed.append((lights[0], (tree[0] + 40, tree[1], tree[2] + 150, 0, 0, 0)))
        placed.append((lights[1], (tree[0] - 40, tree[1], tree[2] + 90, 0, 0, 0)))
        for base, pos in placed:
            refs_out.append(record('REFR', new_id(), [sr('NAME', struct.pack('<I', base)), parent,
                                                      sr('DATA', struct.pack('<6f', *pos))], flags=0x400))
        settlements.append((mname, marker, wb.fid))
        report.append(f'{mname}: {len(placed) - 3} light strings on {len(used)} piece(s): ' + ', '.join(sorted(set(used))))

    # world: override of Commonwealth (without its file-offset tables) + its persistent cell holding our refs
    wrld = esm.byid[COMMONWEALTH]
    pcell = next(c for c in esm.cells.values() if c.world == COMMONWEALTH and c.flags & 0x400)
    world_rec = record('WRLD', COMMONWEALTH, copy_subs(wrld, drop=('OFST', 'CLSZ')), flags=wrld.flags & ~0x40000)
    cell_rec = record('CELL', pcell.fid, copy_subs(pcell), flags=pcell.flags & ~0x40000)
    world_children = cell_rec + grup(pcell.fid, 6, grup(pcell.fid, 8, b''.join(refs_out)))
    add('WRLD', world_rec + grup(COMMONWEALTH, 1, world_children))

    # cosmetic Santa outfit
    if santa:
        report += santa_copy(santa, lambda: next(santa_ids), add, masters)

    # file
    order = ['LIGH', 'ARMO', 'WTHR', 'SPGD', 'WRLD', 'ARMA']
    body = b''
    count = 0
    for typ in order:
        if typ in groups:
            body += grup(typ.encode(), 0, b''.join(groups[typ]))
            count += len(groups[typ])
    count += len(refs_out) + 1  # refs + persistent cell (inside WRLD group)
    hedr = struct.pack('<fII', 1.0, count, next_id[0])
    tes4 = record('TES4', 0, [sr('HEDR', hedr), sr('CNAM', zstr('BlumMods')),
                              sr('SNAM', zstr('BlumMods Christmas theme for TikTok LIVE')),
                              *[part for m in masters for part in (sr('MAST', zstr(m)), sr('DATA', struct.pack('<Q', 0)))]],
                    flags=0x201)
    os.makedirs(out_dir, exist_ok=True)
    open(os.path.join(out_dir, 'BlumModsChristmas.esl'), 'wb').write(tes4 + body)

    mat_dir = os.path.join(out_dir, 'Materials', 'Effects', 'BlumMods')
    tex_dir = os.path.join(out_dir, 'Textures', 'Effects', 'BlumMods')
    os.makedirs(mat_dir, exist_ok=True)
    os.makedirs(tex_dir, exist_ok=True)
    raindrop = read_from_ba2(os.path.join(data_dir, 'Fallout4 - Materials.ba2'), 'Materials\\Effects\\FXWeatherRaindrops.BGEM')
    open(os.path.join(mat_dir, 'Snowflakes.BGEM'), 'wb').write(snow_bgem(raindrop))
    open(os.path.join(tex_dir, 'Snowflake_d.dds'), 'wb').write(snowflake_dds())

    report.insert(0, f'BlumModsChristmas.esl: {count} records, snow SPGD {snow_id:08X}, weather {weather_id:08X}, '
                     f'lights {lights[0]:08X}/{lights[1]:08X}, {len(settlements)} settlements')
    # the add-on reads this: workbench -> switch marker (ESL-local ids)
    with open(os.path.join(out_dir, 'BlumModsChristmas.settlements.txt'), 'w') as f:
        f.write('# workbench_formid switch_marker_local_id name\n')
        for name, marker, bench in settlements:
            f.write(f'{bench:08X} {marker & 0xFFF:03X} {name}\n')
    text = '\n'.join(report)
    print(text)
    if report_path:
        open(report_path, 'w').write(text + '\n')


def read_from_ba2(path, want):
    import zlib
    f = open(path, 'rb')
    magic, ver, typ, n, nameoff = struct.unpack('<4sI4sIQ', f.read(24))
    if ver == 2:
        f.read(8)
    if ver == 3:
        f.read(12)
    recs = [struct.unpack('<IIIIQIII', f.read(36)) for _ in range(n)]
    f.seek(nameoff)
    for rec in recs:
        ln = struct.unpack('<H', f.read(2))[0]
        nm = f.read(ln).decode('latin1')
        if nm.lower() == want.lower():
            here = f.tell()
            f.seek(rec[4])
            d = f.read(rec[5] or rec[6])
            f.seek(here)
            return zlib.decompress(d) if rec[5] else d
    raise FileNotFoundError(want)


SANTA_ARMO = 'Eli_FFHJammies'          # "Santa Jammies" in Elianora's Fallout For Hope 2022 (the Wasteland Santa toy pack looked odd)
SANTA_SLOT = 1 << 28                   # biped slot 58, unused by vanilla gear


def santa_copy(path, new_id, add, masters):
    """Copies the Santa outfit's ARMO + ARMA as a look-only piece: slot 58 only, no armor rating, no weight or value,
    no keywords, not shown in the inventory. Only the model paths and the vanilla race are kept, so our plugin does
    not need the outfit's plugin as a master (its .esp must still be active so its BA2 with the meshes loads)."""
    src = ESM(path)
    armo = src.byid[src.edid[SANTA_ARMO]]
    addon_ids = [struct.unpack('<I', d)[0] for n, d in subs(armo.data) if n == 'MODL' and len(d) == 4]
    assert len(addon_ids) == 1, addon_ids
    arma = src.byid[addon_ids[0]]

    def vanilla(fid):
        assert fid >> 24 == 0, f'{fid:08X} is not from Fallout4.esm'
        return fid

    armo_id, arma_id = new_id(), new_id()
    # ARMA: models, race, weight data; slot changed, extra races (MODL) checked to be vanilla
    parts = []
    for n, d in subs(arma.data):
        if n == 'EDID':
            d = zstr('BlumXmasSantaAA')
        elif n == 'BOD2':
            d = struct.pack('<I', SANTA_SLOT) + d[4:]
        elif n in ('RNAM', 'MODL'):
            d = struct.pack('<I', vanilla(struct.unpack('<I', d)[0]))
        elif n.endswith('S') and n.startswith('MO'):
            continue                                  # material swaps point at the outfit's own plugin
        parts.append(sr(n, d))
    add('ARMA', record('ARMA', arma_id, parts))
    # ARMO
    parts = []
    for n, d in subs(armo.data):
        if n in ('PTRN', 'KSIZ', 'KWDA', 'DESC', 'APPR', 'MO2S', 'OBTE', 'DAMA', 'EITM', 'ETYP', 'BIDS', 'BAMT',
                 'YNAM', 'ZNAM', 'TNAM', 'INRD', 'BMCT'):
            continue
        if n == 'EDID':
            d = zstr('BlumXmasSanta')
        elif n == 'FULL':
            d = zstr('Santa look (BlumMods)')
        elif n == 'BOD2':
            d = struct.pack('<I', SANTA_SLOT) + d[4:]
        elif n == 'RNAM':
            d = struct.pack('<I', vanilla(struct.unpack('<I', d)[0]))
        elif n == 'MODL' and len(d) == 4:
            d = struct.pack('<I', arma_id)
        elif n == 'DATA':
            d = struct.pack('<If', 0, 0.0) + d[8:]   # value 0, weight 0, health kept
        elif n == 'FNAM':
            d = b'\0\0' + d[2:]                       # armor rating 0
        parts.append(sr(n, d))
    add('ARMO', record('ARMO', armo_id, parts, flags=0x4))   # 0x4: non-playable, hidden from the inventory
    return [f'Santa: {SANTA_ARMO} copied as ARMO {armo_id:08X} + ARMA {arma_id:08X} on slot 58']


if __name__ == '__main__':
    main()
