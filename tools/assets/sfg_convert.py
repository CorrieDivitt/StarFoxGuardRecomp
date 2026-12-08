#!/usr/bin/env python3
"""Offline asset converter: Star Fox Guard (Wii U) CPK/DAT/SCR/WMB/WTA -> .sfgscene v1 (+ OBJ/MTL/PNG + preview).

Usage:
  python sfg_convert.py sky      stf/rf01.dat   -> assets/vr/sky_rf01.sfgscene
  python sfg_convert.py stage    st1/r100.dat   -> assets/vr/stage_r100.sfgscene
  python sfg_convert.py arwing   pl/pl0100.dat  -> assets/vr/arwing_pl0100.sfgscene
  python sfg_convert.py all                        (the default outputs)
  python sfg_convert.py custom <DirName>/<File.dat> <outname> [--only-model SUBSTR] [--maxtex N]
Options: --maxtex N (downscale textures larger than N), --keep-alpha (keep WTA alpha; default forces 255), --no-obj (skip OBJ/PNG export)
Reads only F:\\Starfoxguard\\gamefiles (via cpk_toc.json); writes only to sfg/assets/vr.

.sfgscene v1 (little endian):
  "SFGS", u32 version=1, u32 nTex, u32 nMesh
  nTex x { u32 w, u32 h, u32 fmt(0=RGBA8 sRGB), w*h*4 bytes (top row first) }
  nMesh x { u32 texIndex (0xFFFFFFFF none), u32 nVert, u32 nIdx,
            nVert x {f32 pos[3], f32 uv[2], f32 normal[3]}, nIdx x u32 (triangle list) }
"""
import sys, os, json, struct, math, argparse
import numpy as np
from PIL import Image, ImageDraw

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from ext import get, dat  # noqa: E402

NO_FLIP = False
KEEP_ALPHA = False  # WTA alpha is a gloss/specular map in these stages, not coverage: force 255 unless --keep-alpha
TOC = json.load(open(os.path.join(HERE, 'cpk_toc.json')))
OUTDIR = os.path.abspath(os.path.join(HERE, '..', '..', 'assets', 'vr'))


def load_dat(dirname, fname):
    for cpk, v in TOC.items():
        for e in v['files']:
            if e['FileName'] == fname and e['DirName'] == dirname:
                d = get(cpk, e)
                return {n: d[o:o + s] for n, o, s in dat(d)}
    raise KeyError(dirname + '/' + fname)


# ----------------------------------------------------------------------------- GX2 untiling
def _pixel_index(x, y, bpp):
    """micro tile pixel index (AddrLib ComputePixelIndexWithinMicroTile, non-depth, thickness 1). x,y arrays."""
    x0 = x & 1; x1 = (x >> 1) & 1; x2 = (x >> 2) & 1
    y0 = y & 1; y1 = (y >> 1) & 1; y2 = (y >> 2) & 1
    if bpp == 8:
        b = [x0, x1, x2, y1, y0, y2]
    elif bpp == 16:
        b = [x0, x1, x2, y0, y1, y2]
    elif bpp == 64:
        b = [x0, y0, x1, x2, y1, y2]
    elif bpp == 128:
        b = [y0, x0, x1, x2, y1, y2]
    else:  # 32, 96 and default
        b = [x0, x1, y0, x2, y1, y2]
    r = 0
    for i, bit in enumerate(b):
        r = r | (bit << i)
    return r


def untile_addr(w, h, pitch, bpp, tile_mode, swizzle):
    """Byte offsets (h x w array) of each element of the base mip level. Elements = pixels or 4x4 blocks."""
    ys, xs = np.mgrid[0:h, 0:w].astype(np.int64)
    if tile_mode in (0, 1):  # linear
        return (ys * pitch + xs) * (bpp // 8)
    pix = _pixel_index(xs, ys, bpp)
    elem = (bpp * pix) >> 3
    if tile_mode in (2, 3):  # 1D tiled thin
        tile_idx = (ys >> 3) * (pitch >> 3) + (xs >> 3)
        return tile_idx * (bpp * 64 // 8) + elem
    if tile_mode in (4, 5, 6, 8, 9, 10):  # 2D thin1/2/4 (2B treated the same, no bank swap: see notes)
        pipe_swz = (swizzle >> 8) & 1
        bank_swz = (swizzle >> 9) & 3
        pipe = ((ys >> 3) ^ (xs >> 3)) & 1
        bank = (ys >> 4) & 3
        bank = (bank >> 1) | (bank << 1)
        bank = (bank ^ (xs >> 3)) & 3
        bank_pipe = pipe + 2 * bank
        bank_pipe = (bank_pipe ^ (pipe_swz + 2 * bank_swz)) % 8
        pipe = bank_pipe % 2
        bank = bank_pipe // 2
        mtp, mth = 32, 16
        if tile_mode in (5, 9):
            mtp, mth = 16, 32
        elif tile_mode in (6, 10):
            mtp, mth = 8, 64
        mt_bytes = (bpp * mth * mtp + 7) >> 3
        mt_off = (xs // mtp + (pitch // mtp) * (ys // mth)) * mt_bytes
        if tile_mode >= 8:
            raise NotImplementedError('bank-swapped tile mode %d' % tile_mode)
        mso = (mt_off >> 3) + elem
        high = mso & ~0xFF
        low = mso & 0xFF
        return ((high << 3) | low) | (pipe << 8) | (bank << 9)
    raise NotImplementedError('tile mode %d' % tile_mode)


# ----------------------------------------------------------------------------- block compression decode
def _rgb565(c):
    r = (c >> 11) & 31; g = (c >> 5) & 63; b = c & 31
    return np.stack([(r * 255 + 15) // 31, (g * 255 + 31) // 63, (b * 255 + 15) // 31], -1).astype(np.int32)


def _bc1_colors(blk, force4=False):
    """blk: (N,8) uint8 -> (N,16,4) uint8 RGBA (pixel order row-major within block)."""
    c0 = blk[:, 0].astype(np.int32) | (blk[:, 1].astype(np.int32) << 8)
    c1 = blk[:, 2].astype(np.int32) | (blk[:, 3].astype(np.int32) << 8)
    idx = (blk[:, 4].astype(np.uint32) | (blk[:, 5].astype(np.uint32) << 8) |
           (blk[:, 6].astype(np.uint32) << 16) | (blk[:, 7].astype(np.uint32) << 24))
    p0 = _rgb565(c0); p1 = _rgb565(c1)
    pal = np.zeros((blk.shape[0], 4, 4), np.int32)
    pal[:, 0, :3] = p0; pal[:, 1, :3] = p1
    four = (c0 > c1) | force4
    pal[:, 2, :3] = np.where(four[:, None], (2 * p0 + p1) // 3, (p0 + p1) // 2)
    pal[:, 3, :3] = np.where(four[:, None], (p0 + 2 * p1) // 3, 0)
    pal[:, :, 3] = 255
    pal[:, 3, 3] = np.where(four, 255, 0)
    sh = (np.arange(16, dtype=np.uint32) * 2)
    sel = ((idx[:, None] >> sh[None, :]) & 3).astype(np.int64)
    out = np.take_along_axis(pal, sel[:, :, None], 1)
    return out.astype(np.uint8)


def _bc3_alpha(blk):
    a0 = blk[:, 0].astype(np.int32); a1 = blk[:, 1].astype(np.int32)
    bits = np.zeros(blk.shape[0], np.uint64)
    for i in range(6):
        bits |= blk[:, 2 + i].astype(np.uint64) << np.uint64(8 * i)
    pal = np.zeros((blk.shape[0], 8), np.int32)
    pal[:, 0] = a0; pal[:, 1] = a1
    gt = a0 > a1
    for i in range(1, 7):
        pal[:, i + 1] = np.where(gt, ((7 - i) * a0 + i * a1) // 7, 0)
    for i in range(1, 5):
        pal[:, i + 1] = np.where(gt, pal[:, i + 1], ((5 - i) * a0 + i * a1) // 5)
    pal[:, 6] = np.where(gt, pal[:, 6], 0)
    pal[:, 7] = np.where(gt, pal[:, 7], 255)
    sh = (np.arange(16, dtype=np.uint64) * np.uint64(3))
    sel = ((bits[:, None] >> sh[None, :]) & np.uint64(7)).astype(np.int64)
    return np.take_along_axis(pal, sel, 1).astype(np.uint8)


def decode_blocks(fmt, blk, bw, bh):
    """blk (bw*bh, bytes) -> RGBA8 image (bh*4, bw*4, 4)"""
    base = fmt & 0x3F
    if base == 0x31:
        px = _bc1_colors(blk)
    elif base == 0x32:  # BC2
        px = _bc1_colors(blk[:, 8:], True)
        a = np.zeros((blk.shape[0], 16), np.uint8)
        for i in range(8):
            a[:, 2 * i] = (blk[:, i] & 15) * 17
            a[:, 2 * i + 1] = (blk[:, i] >> 4) * 17
        px[:, :, 3] = a
    elif base == 0x33:  # BC3
        px = _bc1_colors(blk[:, 8:], True)
        px[:, :, 3] = _bc3_alpha(blk[:, :8])
    elif base in (0x34, 0x35):  # BC4 / BC5
        r = _bc3_alpha(blk[:, :8])
        px = np.zeros((blk.shape[0], 16, 4), np.uint8)
        px[:, :, 0] = r; px[:, :, 3] = 255
        if base == 0x35:
            px[:, :, 1] = _bc3_alpha(blk[:, 8:16])
        else:
            px[:, :, 1] = r; px[:, :, 2] = r
    else:
        raise NotImplementedError('fmt %x' % fmt)
    px = px.reshape(bh, bw, 4, 4, 4).transpose(0, 2, 1, 3, 4).reshape(bh * 4, bw * 4, 4)
    return px


FMT_INFO = {  # base fmt -> (is_bc, bytes per element)
    0x1A: (False, 4), 0x31: (True, 8), 0x32: (True, 16), 0x33: (True, 16), 0x34: (True, 8), 0x35: (True, 16),
}


class Wta:
    def __init__(self, wta, wtp):
        self.wtp = wtp
        w = struct.unpack('>8I', wta[:32])
        assert wta[:4] == b'\0BTW', wta[:4]
        self.n = w[2]
        self.tex = {}
        for i in range(self.n):
            off = struct.unpack('>I', wta[w[3] + 4 * i:][:4])[0]
            h = struct.unpack('>I', wta[w[6] + 4 * i:][:4])[0] if w[6] else i
            s = struct.unpack('>16I', wta[w[7] + 0xC0 * i:][:64])
            self.tex[h] = dict(off=off, dim=s[0], w=s[1], h=s[2], depth=s[3], mips=s[4], fmt=s[5],
                               isz=s[8], tm=s[12], swz=s[13], pitch=s[15])
        self.cache = {}

    def has(self, h):
        return h in self.tex

    def decode(self, h, maxtex=0):
        """-> (w,h,rgba uint8 array, is_srgb)"""
        if h in self.cache:
            return self.cache[h]
        t = self.tex[h]
        fmt = t['fmt']; base = fmt & 0x3F
        is_bc, bsz = FMT_INFO[base]
        srgb = bool(fmt & 0x400)
        data = np.frombuffer(self.wtp, np.uint8, t['isz'], t['off'])
        w, hh = t['w'], t['h']
        if is_bc:
            bw, bh = (w + 3) // 4, (hh + 3) // 4
            addr = untile_addr(bw, bh, t['pitch'], bsz * 8, t['tm'], t['swz']).reshape(-1)
            blk = data[addr[:, None] + np.arange(bsz)[None, :]]
            img = decode_blocks(fmt, blk, bw, bh)[:hh, :w]
        else:
            addr = untile_addr(w, hh, t['pitch'], 32, t['tm'], t['swz']).reshape(-1)
            img = data[addr[:, None] + np.arange(4)[None, :]].reshape(hh, w, 4)
        img = np.ascontiguousarray(img)
        if not KEEP_ALPHA:
            img = img.copy(); img[:, :, 3] = 255
        if maxtex and max(w, hh) > maxtex:
            f = max(w, hh) // maxtex
            im = Image.fromarray(img, 'RGBA').resize((w // f, hh // f), Image.BOX)
            img = np.asarray(im); w, hh = w // f, hh // f
        self.cache[h] = (w, hh, img, srgb)
        return self.cache[h]


# ----------------------------------------------------------------------------- WMB0 (big endian)
def _unpack_normal(n):
    """4-byte packed normal, signed 10:10:10(:2): x = bits 0-9, y = 10-19, z = 20-29 (VERIFIED by plane/sphere)."""
    def s10(v):
        v = (v & 0x3FF).astype(np.int32)  # NB: must be signed before subtracting (uint32 wrapped -> huge values)
        return np.where(v >= 512, v - 1024, v).astype(np.float32)
    x = s10(n); y = s10(n >> 10); z = s10(n >> 20)
    v = np.stack([x, y, z], -1) / 511.0
    l = np.linalg.norm(v, axis=1, keepdims=True)
    l[l == 0] = 1
    return (v / l).astype(np.float32)


class Wmb:
    def __init__(self, b):
        assert b[:4] == b'\0BMW', b[:4]
        h = struct.unpack('>48I', b[:192])
        self.b = b
        self.vfmt = h[2]; nv = h[3]; self.flags = h[4]
        vo = h[6]; vex = h[7]
        skinned = bool(self.vfmt & 0x20000000) or self.vfmt == 0x6B40001F
        if skinned:
            stride = 32  # pos, uv(half), normal, tangent, bone idx(4xu8), bone weights(4xu8)
        else:
            stride = 28 + (4 if (self.flags >> 24) == 2 else 0)  # +uv2(half2) when flag byte is 2
        self.stride = stride
        self.nv = nv
        raw = np.frombuffer(b, np.uint8, nv * stride, vo).reshape(nv, stride)
        self.pos = np.ascontiguousarray(raw[:, 0:12]).view('>f4').reshape(nv, 3).astype(np.float32)
        self.uv = np.ascontiguousarray(raw[:, 12:16]).view('>f2').reshape(nv, 2).astype(np.float32)
        self.nrm = _unpack_normal(np.ascontiguousarray(raw[:, 16:20]).view('>u4').reshape(nv).astype(np.uint32))
        self.skinned = skinned
        # materials
        nmat, mo_tab, mbase = h[0x44 // 4], h[0x48 // 4], h[0x4C // 4]
        self.mats = []
        for i in range(nmat):
            off = struct.unpack('>I', b[mo_tab + 4 * i:][:4])[0]
            m = mbase + off
            hashes = list(struct.unpack('>7I', b[m + 4:m + 32]))
            self.mats.append(hashes)
        # groups / meshes
        ngrp, gtab, gbase = h[0x50 // 4], h[0x54 // 4], h[0x58 // 4]
        self.meshes = []
        for gi in range(ngrp):
            goff = struct.unpack('>I', b[gtab + 4 * gi:][:4])[0]
            g = gbase + goff
            nmesh, _, mtab, _ = struct.unpack('>4I', b[g:g + 16])
            nmesh &= 0xFFFF  # high half = group index
            gname = b[g + 0x20:g + 0x40].split(b'\0')[0].decode('latin1')
            for mi in range(nmesh):
                moff = struct.unpack('>I', b[g + mtab + 4 * mi:][:4])[0]
                r = g + mtab + moff
                (_, a4, _fl, vstart, vend, prim, ioff, nidx, vstart2) = struct.unpack('>9I', b[r:r + 36])
                mat = a4 & 0xFFFF
                idx = np.frombuffer(b, '>u2', nidx, r + ioff).astype(np.int64)
                self.meshes.append(dict(group=gname, mat=mat, vstart=vstart, vend=vend, prim=prim,
                                        idx=idx, vstart2=vstart2))


def tris_from_prim(idx, prim):
    if prim == 4:
        n = len(idx) // 3 * 3
        return idx[:n].reshape(-1, 3)
    if prim == 6:  # tri strip (guess: GX2 prim 6 = strip)
        out = []
        for i in range(len(idx) - 2):
            a, b, c = idx[i], idx[i + 1], idx[i + 2]
            if a == 0xFFFF or b == 0xFFFF or c == 0xFFFF or a == b or b == c or a == c:
                continue
            out.append((a, b, c) if i % 2 == 0 else (b, a, c))
        return np.array(out, np.int64).reshape(-1, 3)
    raise NotImplementedError('prim %d' % prim)


# ----------------------------------------------------------------------------- SCR
def parse_scr(b):
    assert b[:4] == b'SCR\0'
    n = struct.unpack('>H', b[6:8])[0]
    ot = struct.unpack('>I', b[8:12])[0]
    offs = [struct.unpack('>I', b[ot + 4 * i:ot + 4 * i + 4])[0] for i in range(n)]
    out = []
    for o in offs:
        name = b[o + 4:o + 68].split(b'\0')[0].decode('latin1')
        pos = struct.unpack('>3f', b[o + 0x44:o + 0x50])
        rot = struct.unpack('>3f', b[o + 0x50:o + 0x5C])
        scl = struct.unpack('>3f', b[o + 0x5C:o + 0x68])
        bm = b.index(b'\0BMW', o)
        out.append(dict(name=name, pos=pos, rot=rot, scale=scl, wmb=b[bm:]))
    return out


def model_matrix(pos, rot, scl):
    """T * Rz * Ry * Rx * S   (rotation order is a GUESS; only Y is non-zero in most entries)."""
    rx, ry, rz = rot
    cx, sx, cy, sy, cz, sz = math.cos(rx), math.sin(rx), math.cos(ry), math.sin(ry), math.cos(rz), math.sin(rz)
    Rx = np.array([[1, 0, 0], [0, cx, -sx], [0, sx, cx]])
    Ry = np.array([[cy, 0, sy], [0, 1, 0], [-sy, 0, cy]])
    Rz = np.array([[cz, -sz, 0], [sz, cz, 0], [0, 0, 1]])
    R = Rz @ Ry @ Rx
    M = np.eye(4)
    M[:3, :3] = R @ np.diag(scl)
    M[:3, 3] = pos
    return M


# ----------------------------------------------------------------------------- scene building
class Scene:
    def __init__(self):
        self.texs = []      # (w,h,rgba)
        self.tex_key = {}   # key -> index
        self.meshes = []    # dict(name, tex, pos, uv, nrm, idx(np.uint32 flat))
        self.log = []

    def add_tex(self, key, loader):
        if key not in self.tex_key:
            w, h, img = loader()
            self.tex_key[key] = len(self.texs)
            self.texs.append((w, h, img))
        return self.tex_key[key]


def pick_albedo(hashes, wtas, maxtex):
    """first material hash that exists in a WTA as 2D texture with sRGB colour format; else first 2D present."""
    cands = []
    for hh in hashes:
        for wi, w in enumerate(wtas):
            if w.has(hh) and w.tex[hh]['dim'] == 1:
                cands.append((hh, wi))
                break
    for hh, wi in cands:
        if wtas[wi].tex[hh]['fmt'] & 0x400:
            return hh, wi
    return cands[0] if cands else (None, None)


def build_scene(entries, wtas, maxtex=0, scene=None, name_filter=None, group_filter=None, log=print):
    sc = scene or Scene()
    stats = dict(models=0, meshes=0, flipped=0, noflip=0, notex=0, skinned=0)
    for e in entries:
        if name_filter and name_filter not in e['name']:
            continue
        try:
            wmb = Wmb(e['wmb'])
        except Exception as ex:
            log('  !! model %s failed: %r' % (e['name'], ex)); continue
        stats['models'] += 1
        stats['skinned'] += int(wmb.skinned)
        M = model_matrix(e['pos'], e['rot'], e['scale'])
        P = (wmb.pos.astype(np.float64) @ M[:3, :3].T + M[:3, 3]).astype(np.float32)
        N = wmb.nrm.astype(np.float64) @ np.linalg.inv(M[:3, :3]).T
        l = np.linalg.norm(N, axis=1, keepdims=True); l[l == 0] = 1
        N = (N / l).astype(np.float32)
        for mi, m in enumerate(wmb.meshes):
            if group_filter and m['group'] not in group_filter:
                continue
            try:
                tris = tris_from_prim(m['idx'], m['prim'])
            except NotImplementedError as ex:
                log('  !! %s mesh %d: %s' % (e['name'], mi, ex)); continue
            vs, ve = m['vstart'], m['vend']
            if len(tris) == 0 or ve > wmb.nv or tris.max(initial=0) >= ve - vs:
                log('  !! %s mesh %d: bad ranges vs=%d ve=%d nv=%d maxidx=%d' % (e['name'], mi, vs, ve, wmb.nv, tris.max(initial=-1)))
                continue
            p = P[vs:ve]; n = N[vs:ve]; uv = wmb.uv[vs:ve]
            # winding: compare geometric normal with stored vertex normals
            a, b_, c = p[tris[:, 0]], p[tris[:, 1]], p[tris[:, 2]]
            fn = np.cross(b_ - a, c - a)
            vn = n[tris[:, 0]] + n[tris[:, 1]] + n[tris[:, 2]]
            agree = float((np.einsum('ij,ij->i', fn, vn) > 0).mean())
            # Stored winding is CLOCKWISE-front (evidence: flat ground quads have CCW face normal opposite to the
            # stored normal; signed volume of closed meshes is negative). Flip all so output is CCW-front.
            flip = not NO_FLIP
            if flip:
                tris = tris[:, ::-1]; stats['flipped'] += 1
            else:
                stats['noflip'] += 1
            # texture
            tex = 0xFFFFFFFF
            if m['mat'] < len(wmb.mats):
                hh, wi = pick_albedo(wmb.mats[m['mat']], wtas, maxtex)
                if hh is not None:
                    try:
                        key = (wi, hh)
                        tex = sc.add_tex(key, lambda: wtas[wi].decode(hh, maxtex)[:3])
                    except Exception as ex:
                        log('  !! texture %08x: %r' % (hh, ex))
                        tex = 0xFFFFFFFF
            if tex == 0xFFFFFFFF:
                stats['notex'] += 1
            sc.meshes.append(dict(name='%s/%s#%d' % (e['name'], m['group'], mi), tex=tex, pos=p, uv=uv, nrm=n,
                                  idx=np.ascontiguousarray(tris.reshape(-1)).astype(np.uint32), agree=agree))
            stats['meshes'] += 1
    return sc, stats


def write_sfgscene(sc, path):
    with open(path, 'wb') as f:
        f.write(b'SFGS')
        f.write(struct.pack('<III', 1, len(sc.texs), len(sc.meshes)))
        for w, h, img in sc.texs:
            f.write(struct.pack('<III', w, h, 0))
            f.write(np.ascontiguousarray(img, np.uint8).tobytes())
        for m in sc.meshes:
            f.write(struct.pack('<III', m['tex'], len(m['pos']), len(m['idx'])))
            v = np.concatenate([m['pos'], m['uv'], m['nrm']], 1).astype('<f4')
            f.write(v.tobytes())
            f.write(m['idx'].astype('<u4').tobytes())


def bbox(sc):
    allp = np.concatenate([m['pos'] for m in sc.meshes]) if sc.meshes else np.zeros((1, 3))
    return allp.min(0), allp.max(0)


def write_obj(sc, base):
    d = base + '_obj'
    os.makedirs(d, exist_ok=True)
    nm = os.path.basename(base)
    for i, (w, h, img) in enumerate(sc.texs):
        Image.fromarray(img, 'RGBA').save(os.path.join(d, 'tex%03d.png' % i))
    with open(os.path.join(d, nm + '.mtl'), 'w') as f:
        for i in range(len(sc.texs)):
            f.write('newmtl tex%03d\nKd 1 1 1\nmap_Kd tex%03d.png\n\n' % (i, i))
        f.write('newmtl none\nKd 0.6 0.6 0.6\n')
    with open(os.path.join(d, nm + '.obj'), 'w') as f:
        f.write('mtllib %s.mtl\n' % nm)
        off = 1
        for m in sc.meshes:
            f.write('o %s\nusemtl %s\n' % (m['name'].replace(' ', '_'), 'none' if m['tex'] == 0xFFFFFFFF else 'tex%03d' % m['tex']))
            for p in m['pos']:
                f.write('v %.4f %.4f %.4f\n' % tuple(p))
            for u in m['uv']:
                f.write('vt %.5f %.5f\n' % (u[0], 1 - u[1]))
            for n in m['nrm']:
                f.write('vn %.4f %.4f %.4f\n' % tuple(n))
            t = m['idx'].reshape(-1, 3).astype(np.int64) + off
            for a, b, c in t:
                f.write('f %d/%d/%d %d/%d/%d %d/%d/%d\n' % (a, a, a, b, b, b, c, c, c))
            off += len(m['pos'])


BG_KEYS = ('sky', 'planet', 'distantview', 'cloud', 'universe', 'space', 'mt_corneria', 'sea')


def is_bg(m):
    n = m['name'].lower()
    return any(k in n for k in BG_KEYS)


def render_preview(sc, path, size=900, skip_bg=True):
    """Textured (nearest, mip-less) z-buffered orthographic views: top (looking down -Y, +X right, +Z up on screen)
    and front (looking along +Z from -Z, +X right, +Y up) with simple N.L shading and no culling."""
    meshes = [m for m in sc.meshes if not (skip_bg and is_bg(m))] or sc.meshes
    if not meshes:
        return
    allp = np.concatenate([m['pos'] for m in meshes]); lo, hi = allp.min(0), allp.max(0)
    ctr = (lo + hi) / 2; ext = float((hi - lo).max()) or 1.0
    # small textures for sampling (<=256)
    small = {}
    for i, (w, h, img) in enumerate(sc.texs):
        f = max(1, max(w, h) // 256)
        small[i] = np.asarray(Image.fromarray(img, 'RGBA').resize((w // f, h // f), Image.BOX))[:, :, :3].astype(np.float32)
    ims = []
    for view in ('top', 'front'):
        zb = np.full((size, size), -1e30, np.float32)
        col = np.zeros((size, size, 3), np.float32); col[:] = (20, 20, 30)
        sc_ = (size - 20) / ext
        if view == 'top':
            light = np.array([0.3, 0.9, 0.3])
        else:
            light = np.array([0.3, 0.4, -0.9])
        light /= np.linalg.norm(light)
        for m in meshes:
            P = m['pos'].astype(np.float64)
            if view == 'top':
                sx = (P[:, 0] - ctr[0]) * sc_ + size / 2; sy = -(P[:, 2] - ctr[2]) * sc_ + size / 2; dz = P[:, 1]
            else:
                sx = (P[:, 0] - ctr[0]) * sc_ + size / 2; sy = -(P[:, 1] - ctr[1]) * sc_ + size / 2; dz = -P[:, 2]
            shade = np.clip(np.abs(m['nrm'] @ light), 0, 1) * 0.6 + 0.4
            tx = small.get(m['tex'])
            t = m['idx'].reshape(-1, 3)
            for a, b, c in t:
                x0 = int(max(0, math.floor(min(sx[a], sx[b], sx[c])))); x1 = int(min(size - 1, math.ceil(max(sx[a], sx[b], sx[c]))))
                y0 = int(max(0, math.floor(min(sy[a], sy[b], sy[c])))); y1 = int(min(size - 1, math.ceil(max(sy[a], sy[b], sy[c]))))
                if x1 < x0 or y1 < y0:
                    continue
                d = (sy[b] - sy[c]) * (sx[a] - sx[c]) + (sx[c] - sx[b]) * (sy[a] - sy[c])
                if abs(d) < 1e-9:
                    continue
                X, Y = np.meshgrid(np.arange(x0, x1 + 1) + 0.5, np.arange(y0, y1 + 1) + 0.5)
                l1 = ((sy[b] - sy[c]) * (X - sx[c]) + (sx[c] - sx[b]) * (Y - sy[c])) / d
                l2 = ((sy[c] - sy[a]) * (X - sx[c]) + (sx[a] - sx[c]) * (Y - sy[c])) / d
                l3 = 1 - l1 - l2
                ins = (l1 >= -1e-6) & (l2 >= -1e-6) & (l3 >= -1e-6)
                if not ins.any():
                    continue
                z = l1 * dz[a] + l2 * dz[b] + l3 * dz[c]
                sub = zb[y0:y1 + 1, x0:x1 + 1]
                ok = ins & (z > sub)
                if not ok.any():
                    continue
                sub[ok] = z[ok]
                sh = l1 * shade[a] + l2 * shade[b] + l3 * shade[c]
                if tx is not None:
                    u = l1 * m['uv'][a, 0] + l2 * m['uv'][b, 0] + l3 * m['uv'][c, 0]
                    v = l1 * m['uv'][a, 1] + l2 * m['uv'][b, 1] + l3 * m['uv'][c, 1]
                    th, tw = tx.shape[:2]
                    ui = (np.mod(u, 1.0) * tw).astype(int).clip(0, tw - 1); vi = (np.mod(v, 1.0) * th).astype(int).clip(0, th - 1)
                    rgb = tx[vi, ui]
                else:
                    rgb = np.full(X.shape + (3,), 170.0, np.float32)
                csub = col[y0:y1 + 1, x0:x1 + 1]
                csub[ok] = (rgb * sh[..., None])[ok]
        ims.append(Image.fromarray(col.clip(0, 255).astype(np.uint8), 'RGB'))
    out = Image.new('RGB', (size * 2, size))
    out.paste(ims[0], (0, 0)); out.paste(ims[1], (size, 0))
    out.save(path)


# ----------------------------------------------------------------------------- drivers
def convert(dirname, fname, outname, kind, maxtex=0, only=None, export=True, groups=None):
    log = print
    log('== %s/%s -> %s' % (dirname, fname, outname))
    files = load_dat(dirname, fname)
    stem = fname[:-4]
    wtas = []
    if kind == 'arwing':
        entries = [dict(name=stem, pos=(0, 0, 0), rot=(0, 0, 0), scale=(1, 1, 1), wmb=files[stem + '.wmb'])]
        wtas.append(Wta(files[stem + '.wta'], files[stem + '.wtp']))
    else:
        entries = parse_scr(files[stem + '.scr'])
        wtas.append(Wta(files[stem + 'scr.wta'], files[stem + 'scr.wtp']))
        if stem + 'shared.wta' in files and stem + 'shared.wtp' in files:
            wtas.append(Wta(files[stem + 'shared.wta'], files[stem + 'shared.wtp']))
    log('  entries: %d  textures in wta: %s' % (len(entries), [w.n for w in wtas]))
    sc, st = build_scene(entries, wtas, maxtex, name_filter=only, group_filter=groups)
    os.makedirs(OUTDIR, exist_ok=True)
    path = os.path.join(OUTDIR, outname + '.sfgscene')
    write_sfgscene(sc, path)
    lo, hi = bbox(sc)
    ntri = sum(len(m['idx']) // 3 for m in sc.meshes)
    log('  %s' % st)
    log('  meshes=%d tris=%d textures=%d  bbox min=%s max=%s  size=%.1f MB -> %s' % (
        len(sc.meshes), ntri, len(sc.texs), np.round(lo, 1).tolist(), np.round(hi, 1).tolist(),
        os.path.getsize(path) / 1e6, path))
    per = {}
    for m in sc.meshes:
        k = m['name'].split('/')[0]
        lo_, hi_ = m['pos'].min(0), m['pos'].max(0)
        a = per.setdefault(k, [lo_, hi_]); a[0] = np.minimum(a[0], lo_); a[1] = np.maximum(a[1], hi_)
    for k, (l_, h_) in per.items():
        log('    model %-60s bbox %s .. %s' % (k, np.round(l_, 1).tolist(), np.round(h_, 1).tolist()))
    fg = [m for m in sc.meshes if not is_bg(m)]
    if fg and len(fg) != len(sc.meshes):
        ap_ = np.concatenate([m['pos'] for m in fg]); log('  foreground-only (non sky/planet/distantview/cloud/sea) bbox min=%s max=%s' % (np.round(ap_.min(0), 1).tolist(), np.round(ap_.max(0), 1).tolist()))
    if export:
        base = os.path.join(OUTDIR, outname)
        write_obj(sc, base)
        render_preview(sc, base + '_preview.png')
    return sc


JOBS = {
    'sky_rf01': ('stf', 'rf01.dat', 'sky'),
    'sky_rf00': ('stf', 'rf00.dat', 'sky'),
    'sky_rf06': ('stf', 'rf06.dat', 'sky'),
    'sky_rf0b': ('stf', 'rf0b.dat', 'sky'),
    'stage_r100': ('st1', 'r100.dat', 'stage'),
    'stage_r106': ('st1', 'r106.dat', 'stage'),
    'arwing_pl0100': ('pl', 'pl0100.dat', 'arwing'),
    'stage_r400': ('st4', 'r400.dat', 'stage'),
    'stage_r300': ('st3', 'r300.dat', 'stage'),
    'stage_re01': ('ste', 're01.dat', 'stage'),
}
# pl0100 holds 4 pilots (Fox/Falco/Peppy/Slippy) at the same cockpit position: keep Fox only by default
DEFAULT_GROUPS = {'arwing_pl0100': ['Body', 'Fox', 'Logos', 'Glass']}
DEFAULT = ['sky_rf01', 'stage_r100', 'stage_r106', 'arwing_pl0100', 'stage_r400', 'stage_r300', 'stage_re01']


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('what', nargs='+', help='all | job names (%s) | custom DIR/FILE.dat OUTNAME' % ', '.join(JOBS))
    ap.add_argument('--maxtex', type=int, default=0)
    ap.add_argument('--no-flip', action='store_true', help='keep the game winding (clockwise front)')
    ap.add_argument('--keep-alpha', action='store_true', help='keep WTA alpha (default: forced to 255; it is a gloss map)')
    ap.add_argument('--no-obj', action='store_true')
    ap.add_argument('--groups', default=None, help='comma list of WMB group names to keep (e.g. Body,Glass)')
    ap.add_argument('--only-model', default=None)
    a = ap.parse_args()
    global NO_FLIP, KEEP_ALPHA
    NO_FLIP = a.no_flip; KEEP_ALPHA = a.keep_alpha
    if a.what[0] == 'custom':
        d, f = a.what[1].split('/')
        convert(d, f, a.what[2], 'arwing' if d == 'pl' else 'stage', a.maxtex, a.only_model, not a.no_obj, a.groups.split(',') if a.groups else None)
        return
    names = DEFAULT if a.what == ['all'] else a.what
    for n in names:
        d, f, k = JOBS[n]
        convert(d, f, n, k, a.maxtex, a.only_model, not a.no_obj, a.groups.split(',') if a.groups else None)


if __name__ == '__main__':
    main()
