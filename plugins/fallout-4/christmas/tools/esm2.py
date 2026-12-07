# Small hierarchy-aware reader for Bethesda plugin files (Fallout 4 format). Read-only.
import struct
import zlib


class Rec:
    __slots__ = ('type', 'flags', 'fid', 'data', 'world', 'cell', 'grid')


def subs(data):
    """List of (name, bytes) subrecords; handles XXXX big-size subrecords."""
    k = 0
    out = []
    big = None
    while k + 6 <= len(data):
        st = data[k:k+4].decode('latin1')
        sl = struct.unpack_from('<H', data, k+4)[0]
        if st == 'XXXX':
            big = struct.unpack_from('<I', data, k+6)[0]
            k += 6 + sl
            continue
        if big is not None:
            sl = big
            big = None
        out.append((st, data[k+6:k+6+sl]))
        k += 6 + sl
    return out


def sub(data, name):
    for st, sd in subs(data):
        if st == name:
            return sd
    return None


class ESM:
    def __init__(self, path):
        self.f = open(path, 'rb').read()
        self.byid = {}
        self.edid = {}
        self.refs = []
        self.cells = {}
        self._walk()

    def _rec(self, i):
        f = self.f
        r = Rec()
        r.type = f[i:i+4].decode('latin1')
        size = struct.unpack_from('<I', f, i+4)[0]
        r.flags = struct.unpack_from('<I', f, i+8)[0]
        r.fid = struct.unpack_from('<I', f, i+12)[0]
        d = f[i+24:i+24+size]
        r.data = zlib.decompress(d[4:]) if r.flags & 0x40000 else d
        r.world = r.cell = r.grid = None
        return r, 24 + size

    def _walk(self):
        f = self.f
        first = struct.unpack_from('<I', f, 4)[0]
        stack = []
        i = 24 + first
        world = None
        cell = None
        while i < len(f):
            while stack and i >= stack[-1][0]:
                stack.pop()
            if f[i:i+4] == b'GRUP':
                size = struct.unpack_from('<I', f, i+4)[0]
                label = f[i+8:i+12]
                gtype = struct.unpack_from('<i', f, i+12)[0]
                stack.append((i + size, gtype))
                if gtype == 0:
                    world = cell = None
                if gtype == 1:
                    world = struct.unpack('<I', label)[0]
                i += 24
                continue
            r, n = self._rec(i)
            i += n
            self.byid[r.fid] = r
            e = sub(r.data, 'EDID')
            if e:
                self.edid[e.rstrip(b'\0').decode('latin1')] = r.fid
            in_world = any(s[1] == 1 for s in stack)
            if r.type == 'CELL':
                cell = r
                r.world = world if in_world else None
                self.cells[r.fid] = r
                x = sub(r.data, 'XCLC')
                r.grid = struct.unpack_from('<ii', x, 0) if x else None
            elif r.type in ('REFR', 'ACHR'):
                r.world = world if in_world else None
                r.cell = cell.fid if cell else None
                self.refs.append(r)

    def name(self, fid):
        r = self.byid.get(fid)
        e = sub(r.data, 'EDID') if r else None
        return e.rstrip(b'\0').decode('latin1') if e else None


def ref_base(r):
    n = sub(r.data, 'NAME')
    return struct.unpack('<I', n)[0] if n else None


def ref_pos(r):
    d = sub(r.data, 'DATA')
    return struct.unpack('<6f', d) if d else None  # x y z, rot x y z (radians)


def ref_scale(r):
    s = sub(r.data, 'XSCL')
    return struct.unpack('<f', s)[0] if s else 1.0


def obnd(base):
    b = sub(base.data, 'OBND')
    return struct.unpack('<6h', b) if b else None
