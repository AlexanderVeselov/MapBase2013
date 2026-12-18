"""Small GPU integration tests using uncompressed Source BSP disk records."""
import io
import struct
import zipfile
import subprocess
import sys
import tempfile
from pathlib import Path

EXE, VEHICLES = map(Path, sys.argv[1:])


def lump(bsp, index):
    start, size, _, _ = struct.unpack_from("<4i", bsp, 8 + 16 * index)
    return bsp[start:start + size]


def rgb(data, index):
    r, g, b, exponent = struct.unpack_from("<BBBb", data, 4 * index)
    return tuple(c * 2.0**exponent for c in (r, g, b))


def fnv(data):
    h = 14695981039346656037
    for byte in data:
        h = (h ^ byte) * 1099511628211 & 0xFFFFFFFFFFFFFFFF
    return h


def sidecar(path, mode):
    bsp = path.read_bytes()
    suffix = {1: ".indirect.lmp", 2: ".noenv.lmp", 3: ".nosun.lmp"}[mode]
    data = path.with_suffix(suffix).read_bytes()
    payload = data[32:]
    assert struct.unpack_from("<4sIIIQQ", data) == (
        b"RTLM", 2, mode, len(lump(bsp, 8)), fnv(bsp), fnv(payload))
    assert len(payload) == len(lump(bsp, 8))
    return payload


def room(wall_name=None, wall_flags=0, brush=False):
    # Upward floor, vertical wall at x=0, sky ceiling. Both local lights
    # illuminate the left side. The wall casts a shadow on the right.
    entities = b'''{
    "classname" "worldspawn"
    }
    {
    "classname" "light"
    "origin" "-32 0 32"
    "_light" "0 255 0 100"
    "_constant_attn" "1"
    }
    {
    "classname" "light_spot"
    "origin" "-32 0 64"
    "pitch" "-90"
    "_light" "255 0 0 100"
    "_inner_cone" "10"
    "_cone" "20"
    }
    {
    "classname" "light_environment"
    "pitch" "-90"
    "_light" "0 0 255 80"
    "_ambient" "0 0 255 20"
    }
    ''' + b"\0"
    lumps = {0: entities, 2: struct.pack("<3f5i", .6, .6, .6, 0, 64, 64, 64, 64),
             12: bytes(4), 14: struct.pack("<9f3i", *([0]*9), 0, 0, 3),
             40: b"pak-test", 41: b"unchanged"}
    groups = [
        [(x, y, 0) for x, y in [(-64,-64), (-64,64), (64,64), (64,-64)]],
        [(0, y, z) for y, z in [(-64,0), (64,0), (64,96), (-64,96)]],
        [(x, y, 128) for x, y in [(-64,-64), (64,-64), (64,64), (-64,64)]],
    ]
    for i, points in enumerate(groups):
        normal = [(0,0,1), (-1,0,0), (0,0,-1)][i]
        axes = (0,1,0,0,0,0,1,0) if i == 1 else (1,0,0,0,0,1,0,0)
        lumps[1] = lumps.get(1, b"") + struct.pack("<4fi", *normal, -128 if i==2 else 0, 2)
        lumps[6] = lumps.get(6, b"") + struct.pack("<16fii", *axes, *(v/32 for v in axes),
                                                   [0, 0x800, 0x404][i], 0)
        lumps[7] = lumps.get(7, b"") + struct.pack(
            "<HBBihhhh4Bif2i2iiHHI", i, i & 1, 1, i*4, 4, i, -1, -1,
            255, 255, 255, 255, -1, 0., -2, 0 if i==1 else -2, 4, 3 if i==1 else 4, i, 0, 0, 0)
        for j, p in enumerate(points):
            lumps[3] = lumps.get(3, b"") + struct.pack("<3f", *p)
            lumps[12] += struct.pack("<HH", 4*i+j, 4*i+(j+1)%4)
            lumps[13] = lumps.get(13, b"") + struct.pack("<i", 4*i+j+1)
    if wall_name:
        # Bright yellow fallback catches accidental use of texdata on tools.
        lumps[2] += struct.pack("<3f5i", 1, 1, 0, 1, 64, 64, 64, 64)
        lumps[43] = b"test/floor\0" + wall_name.encode() + b"\0"
        lumps[44] = struct.pack("<ii", 0, 11)
        info = bytearray(lumps[6])
        struct.pack_into("<ii",info,72+64,wall_flags,1)
        lumps[6] = info
    if brush:
        # One solid world brush covering the wall, bounded by x=0 and x=2.
        planes = [(1,0,0,2), (0,-1,0,64), (0,1,0,64), (0,0,-1,0), (0,0,1,96)]
        lumps[1] += b"".join(struct.pack("<4fi", *p, 2) for p in planes)
        lumps[14] = struct.pack("<9f3i", *([0]*9), -1, 0, 3)
        lumps[10] = struct.pack("<24xHH28x",0,1)
        lumps[17] = bytes(2)
        lumps[18] = struct.pack("<3i",0,6,1)
        lumps[19] = b"".join(struct.pack("<Hhhh", p,1,0,0) for p in [1,3,4,5,6,7])
    data = bytearray(1036)
    struct.pack_into("<4si", data, 0, b"VBSP", 20)
    for index in sorted(lumps, key=lambda x: (x==40, x)):
        data.extend(bytes(-len(data) % 4))
        struct.pack_into("<4i", data, 8+16*index, len(data), len(lumps[index]), int(index==7), 0)
        data.extend(lumps[index])
    return data


def run(src, out, *flags, fails=False):
    p = subprocess.run([EXE, "bake", src, "--out", out, *flags], capture_output=True, text=True)
    assert (p.returncode != 0) == fails, (p.returncode, p.stdout, p.stderr)
    return out.read_bytes() if not fails else None


def vtf(width, height, image, fmt=0, mips=1):
    header = bytearray(80)
    struct.pack_into("<4sIIIHHIH", header, 0, b"VTF\0", 7, 2, 80, width, height, 0, 1)
    struct.pack_into("<IBiBBH", header, 52, fmt, mips, -1, 0, 0, 1)
    return header + image


def material_room(original, patch, alpha=None):
    data = bytearray(original)
    def replace(index, payload):
        struct.pack_into("<4i", data, 8+16*index, len(data), len(payload), int(index == 7), 0)
        data.extend(payload)
    # White point light. Only the wall has the test material.
    replace(0, lump(original, 0).replace(b"0 255 0 100", b"255 255 255 100"))
    replace(2, lump(original, 2) + struct.pack("<3f5i", 0, 0, 0, 1, 64, 64, 64, 64))
    replace(43, b"test/floor\0test/wall\0")
    replace(44, struct.pack("<ii", 0, 11))
    info = bytearray(lump(original, 6))
    struct.pack_into("<i", info, 72+68, 1)
    replace(6, info)
    if alpha:
        faces = bytearray(lump(original, 7))
        struct.pack_into("<h", faces, 56+12, 0)
        replace(7, faces)
        replace(26, struct.pack("<3f3i112x10I", 0, -64, 0, 0, 0, 2, *([0xffffffff]*10)))
        replace(33, b"".join(struct.pack("<5f", 0, 0, 1, 0, alpha[y]) for y in range(5) for x in range(5)))
    pak = io.BytesIO()
    with zipfile.ZipFile(pak, "w") as archive:
        archive.writestr("materials/test/wall.vmt", patch)
    replace(40, pak.getvalue())
    return data


def test_tools(root, src, dest):
    tools = root/"materials"/"tools"
    tools.mkdir()
    # Even a transparent VMT must not punch holes in a solid nodraw brush.
    (tools/"toolsnodraw.vmt").write_text('LightmappedGeneric { "$basetexture" "tools/yellow" "$alphatest" "1" }')
    (tools/"yellow.vtf").write_bytes(vtf(1,1,bytes([255,255,0,0])))
    for name,flags,brush,blocks in [
        ("TOOLS/TOOLSNODRAW",0x480,True,True),
        ("tools/toolsnodraw",0,False,True),
        ("test/whitewall",0x80,True,True),
        ("tools/toolsblocklight",0x480,True,True),
        ("tools/toolshint",0x580,True,False),
        ("tools/toolsskip",0x680,False,False),
        ("tools/toolsclip",0x480,False,False),
        ("tools/toolstrigger",0x440,True,False),
    ]:
        src.write_bytes(room(name,flags,brush))
        baked = run(src,dest,"--rays","64")
        # Use the far right column, beyond the gather kernel at the shadow edge.
        assert struct.unpack_from("<i",lump(baked,7),56+20)[0] == -1, name
        assert (rgb(sidecar(dest,2),15)[1] == 0) == blocks, name
        assert not any(sidecar(dest,1)), name
        assert rgb(lump(baked,8),15)[2] >= 80, name


def test_materials(root, src, dest):
    folder = root/"materials"/"test"
    folder.mkdir(parents=True)
    (folder/"floor.vmt").write_text('LightmappedGeneric { "$basetexture" "test/white" }')
    (folder/"white.vtf").write_bytes(vtf(1, 1, bytes([255]*4)))
    (folder/"base.vmt").write_text('LightmappedGeneric { "$basetexture" "test/mask" "$alphatest" "1" }')
    (folder/"mask.vtf").write_bytes(vtf(2, 1, bytes([255,0,0,128, 0,255,0,255])))

    def shadow(offset, cutoff):
        patch = ('patch { include "materials/test/base.vmt" insert { '
                 f'"$alphatestreference" "{cutoff}" "$basetexturetransform" "center 0 0 scale .03125 1 translate {offset} 0"'
                 ' } }')
        src.write_bytes(material_room(room(), patch))
        run(src, dest, "--bounces", "0")
        local = sidecar(dest, 2)
        return [rgb(local, i)[1] > 0 for i in [9, 19]]

    # Shadow rays cross at u = -0.25 and +0.25. Verify threshold, wrapping and transform.
    assert shadow(0, .6) == [False, True]
    assert shadow(.5, .6) == [True, False]
    assert shadow(0, .4) == [False, False]

    # One bounce keeps the reflected light linear in the albedo of the reflecting surface.
    def reflect(vmt, alpha=None, bounces="1"):
        src.write_bytes(material_room(room(), vmt, alpha))
        run(src, dest, "--rays", "1024", "--bounces", bounces)
        return sidecar(dest, 1)

    base = 'LightmappedGeneric { "$basetexture" "test/white" '
    reference = rgb(reflect(base+'}'), 12)
    # Further bounces between white walls only add light.
    multiple = rgb(reflect(base+'}', bounces="8"), 12)
    assert multiple[1] > reference[1] * 1.05, (multiple, reference)
    tinted = rgb(reflect(base+'"$color" "[0.5 1 1]" "$color2" "{255 64 0}" }'), 12)
    assert abs(tinted[0]/reference[0]-.5) < .02
    assert abs(tinted[1]/reference[1]-.25) < .02 and tinted[2] == 0
    (folder/"gray.vtf").write_bytes(vtf(1,1,bytes([128,128,128,255])))
    gray = rgb(reflect('LightmappedGeneric { "$basetexture" "test/gray" }'), 12)
    assert abs(gray[1]/reference[1]-.216) < .01  # sRGB 128 decoded to linear

    # A distant wall must read the smaller green mip, stored before red mip 0.
    # VTF 7.3 resource directory points past eight bytes of padding.
    mip = vtf(2,2,bytes([0,255,0,255]+[255,0,0,255]*4),mips=2)
    struct.pack_into("<II",mip,8,3,88)
    struct.pack_into("<I",mip,68,1)
    mip[80:80] = struct.pack("<II8x",0x30,96)
    (folder/"mips.vtf").write_bytes(mip)
    src.write_bytes(material_room(room(), 'LightmappedGeneric { "$basetexture" "test/mips" }'))
    run(src, dest, "--rays", "64")
    coarse = rgb(sidecar(dest, 1), 12)
    assert coarse[0] == 0 and coarse[1] > 0

    # One wall, two colored halves. RGB is sampled at the secondary intersection.
    (folder/"split.vtf").write_bytes(vtf(2, 1, bytes([255,0,0,255, 0,255,0,255])))
    split = reflect('LightmappedGeneric { "$basetexture" "test/split" "$basetexturetransform" '
                    '"center 0 0 scale .015625 1 rotate 0 translate .5 0" }')
    assert rgb(split, 7)[0] > rgb(split, 7)[1] and rgb(split, 17)[1] > rgb(split, 17)[0]

    # DXT1 red and DXT5 green, read from a split VPK with inline preload bytes.
    red = vtf(4,4,struct.pack("<HHI",0xf800,0,0),13)
    green = vtf(4,4,struct.pack("<QQ",255,0x07e0),15)
    tree = b"vtf\0materials/test\0"
    chunk = b""
    for name, image in [(b"red",red), (b"green",green)]:
        tree += name + b"\0" + struct.pack("<IHHIIH",0,16,0,len(chunk),len(image)-16,65535) + image[:16]
        chunk += image[16:]
    tree += bytes(3)
    (root/"test_dir.vpk").write_bytes(struct.pack("<III",0x55aa1234,1,len(tree))+tree)
    (root/"test_000.vpk").write_bytes(chunk)
    blend = ('WorldVertexTransition { "$basetexture" "test/red" "$basetexture2" "test/green" }')
    middle = rgb(reflect(blend,[128]*5), 12)
    assert abs(middle[0]/reference[0]-.5) < .02 and abs(middle[1]/reference[1]-.5) < .02
    gradient = reflect(blend,[0,0,128,255,255])
    assert rgb(gradient, 7)[0] > rgb(gradient, 7)[1] and rgb(gradient, 17)[1] > rgb(gradient, 17)[0]
    (root/"gameinfo.txt").write_text('GameInfo { FileSystem { SearchPaths { '
                                    'game+mod "|gameinfo_path|custom/*" game "|gameinfo_path|test.vpk" } } }')
    custom = root/"custom"/"terrain"/"materials"/"test"
    custom.mkdir(parents=True)
    (custom/"blend.vtf").write_bytes(vtf(1,1,bytes([16,180,0,255])))
    masked = rgb(reflect(blend[:-1] + '"$blendmodulatetexture" "test/blend" }',[128]*5), 12)
    assert masked[0] > 0 and masked[1] == 0  # raw mask, not sRGB
    assert abs(masked[0]/reference[0]-1) < .02


with tempfile.TemporaryDirectory() as temp:
    root = Path(temp)
    src, dest = root/"room.bsp", root/"result.bsp"
    original = room()
    src.write_bytes(original)
    direct = run(src, dest, "--bounces", "0")
    assert src.read_bytes() == original
    assert len(lump(direct, 15)) == 4*88
    assert len(lump(direct, 31)) == 12*2
    assert lump(direct, 40) == b"pak-test" and lump(direct, 41) == b"unchanged"
    assert [struct.unpack_from("<i", lump(direct, 7), i*56+20)[0] for i in range(3)] == [4, 108, -1]
    assert len(lump(direct, 8)) == (1+25+1+4*20)*4
    local = sidecar(dest, 2)
    assert not any(sidecar(dest, 1))
    # Floor at x=-32, y=0 receives both lamps. At x=32, only sky reaches it.
    assert rgb(local, 12) == (100, 100, 0)
    assert rgb(local, 14) == (0, 0, 0)
    assert rgb(local, 7)[0] == 0  # outside spotlight
    assert rgb(lump(direct, 8), 14)[2] >= 80
    no_sun = sidecar(dest, 3)
    assert rgb(no_sun,12)[:2] == (100,100)
    assert 0 < rgb(no_sun,14)[2] <= 20
    assert abs(rgb(lump(direct,8),14)[2]-rgb(no_sun,14)[2]-80) < 1

    # External baking must honour the existing offsets, even for reordered
    # charts and distinct HDR/LDR tables. Poison the pixels to catch any reuse.
    dual = bytearray(direct)
    def replace_lump(index, data):
        struct.pack_into('<4i', dual, 8+16*index, len(dual), len(data), 1, 0)
        dual.extend(data)
    replace_lump(8, bytes([93])*len(lump(direct, 8)))
    faces = bytearray(lump(direct, 7))
    struct.pack_into('<i', faces, 20, 328)
    struct.pack_into('<i', faces, 56+20, 4)
    replace_lump(58, faces)
    replace_lump(53, bytes([72])*len(lump(direct, 8)))
    replace_lump(54, lump(direct, 15))
    dual_path = root/'dual.bsp'
    dual_path.write_bytes(dual)
    subprocess.run([EXE, 'bake', dual_path, '--bounces', '0'], check=True)
    assert dual_path.read_bytes() == dual and not (root/'dual_rt.bsp').exists()
    for hdr in [False, True]:
        for suffix,mode in [('rt',0),('indirect',1),('noenv',2),('nosun',3)]:
            data = dual_path.with_suffix('.'+suffix+('.hdr' if hdr else '')+'.lmp').read_bytes()
            payload = data[32:]
            assert struct.unpack_from('<4sIIIQQ', data) == (
                b'RTLM', 2, mode+(256 if hdr else 0), len(lump(direct,8)), fnv(dual), fnv(payload))
            if hdr:
                payload = payload[324:]+payload[:324]
            assert payload == [lump(direct,8), bytes(len(local)), local, no_sun][mode]
    run(dual_path, root/'rejected.bsp', fails=True)

    # Game launch profile: just the active layout, never overwrite a shipped pair.
    for kind in ('ldr', 'hdr'):
        cache = root/'cache with spaces'/kind
        log = root/(kind+'.log')
        subprocess.run([EXE, 'bake', dual_path, '--dir', cache, '--layout', kind,
                        '--sidecar', 'none', '--bounces', '0', '--log', log], check=True)
        progress = [s for s in log.read_text().splitlines() if s.startswith('DXR:')]
        assert progress[0].startswith('DXR: 0% (0/') and progress[-1].startswith('DXR: 100% (')
        tag = '.hdr' if kind == 'hdr' else ''
        assert sorted(p.name for p in cache.iterdir()) == [
            f'dual.bounce{tag}.lmp', f'dual.depth{tag}.lmp', f'dual.nosun{tag}.lmp', f'dual.rt{tag}.lmp']
        depths = (cache/f'dual.depth{tag}.lmp').read_bytes()
        bounce = (cache/f'dual.bounce{tag}.lmp').read_bytes()[32:]
        assert struct.unpack_from('<4sIIIQQ', depths) == (
            b'RTLM', 2, 6 + (256 if tag else 0), len(depths)-32, fnv(dual), fnv(depths[32:]))
        assert struct.unpack_from('<QI', depths, 32) == (fnv(bounce), 4)
        # +X sees the wall, -Z the floor. Neither local direct nor the sun
        # survives in the diffuse sky + GI layer at zero bounces.
        for light, height in [(1,32), (2,64)]:
            start, edge = struct.unpack_from('<2I', depths, 32+20*light)
            def axis(face):
                return struct.unpack_from('<e', depths, 32+4*start+2*(edge*edge*face+edge*(edge//2)+edge//2))[0]
            assert axis(0) == 32 and axis(5) == height
        if tag:
            bounce = bounce[324:]+bounce[:324]
        assert rgb(bounce,12)[:2] == (0,0) and rgb(bounce,14) == rgb(no_sun,14)
        for p in cache.iterdir():
            assert p.read_bytes() == (root/p.name).read_bytes()

    # An emissive surface has no runtime radius: all of its light is in the bounce layer, which
    # RenderNext adds to the lightmap. The green lamp becomes a surface facing the floor.
    surface = bytearray(dual)
    lights = bytearray(lump(direct, 15))
    struct.pack_into('<3f', lights, 24, 0, 0, -1)
    struct.pack_into('<i', lights, 40, 0)
    # 1 / distance^2, 32 units above the floor: as bright there as the lamp.
    struct.pack_into('<3f', lights, 12, *(c * 1024 for c in struct.unpack_from('<3f', lights, 12)))
    struct.pack_into('<4i', surface, 8+16*15, len(surface), len(lights), 0, 0)
    surface.extend(lights)
    surface_path = root/'surface.bsp'
    surface_path.write_bytes(surface)
    cache = root/'surface cache'
    subprocess.run([EXE, 'bake', surface_path, '--dir', cache, '--layout', 'ldr', '--sidecar', 'none',
                    '--bounces', '0'], check=True)
    bounce = (cache/'surface.bounce.lmp').read_bytes()[32:]
    surface_local = (cache/'surface.nosun.lmp').read_bytes()[32:]
    assert rgb(surface_local, 12)[1] > 0 and rgb(surface_local, 12)[0] == 100
    assert abs(rgb(bounce, 12)[1] / rgb(surface_local, 12)[1] - 1) < .01
    assert rgb(bounce, 12)[0] == 0  # the spotlight stays per pixel

    # Leaf ambient lighting: a node on the floor plane splits the room's empty leaf from the solid
    # one below, which borrows the room's samples.
    tree = bytearray(dual)
    def append_lump(index, data, version=0):
        struct.pack_into('<4i', tree, 8+16*index, len(tree), len(data), version, 0)
        tree.extend(data)
    append_lump(5, struct.pack('<3i6h2Hhh', 0, -1, -2, -64, -64, -16, 64, 64, 128, 0, 0, 0, 0))
    leaf = lambda contents, area, z0, z1: struct.pack('<ihh6h4Hh2x', contents, 0, area,
                                                      -64, -64, z0, 64, 64, z1, 0, 0, 0, 0, -1)
    append_lump(10, leaf(0, 1, 0, 128) + leaf(1, 0, -16, 0), 1)
    tree_path = root/'tree.bsp'
    tree_path.write_bytes(tree)
    cache = root/'tree cache'
    subprocess.run([EXE, 'bake', tree_path, '--dir', cache, '--layout', 'ldr', '--sidecar', 'none',
                    '--rays', '64'], check=True)
    ambient = (cache/'tree.ambient.lmp').read_bytes()
    payload = ambient[32:]
    assert struct.unpack_from('<4sIIIQQ', ambient) == (b'RTLM', 2, 7, len(payload), fnv(tree), fnv(payload))
    assert struct.unpack_from('<I', payload) == (2,)
    (count, first), solid = struct.unpack_from('<2H', payload, 4), struct.unpack_from('<2H', payload, 8)
    assert count >= 1 and first == 0 and solid == (0, 0)
    assert len(payload) == 12 + 28 * count
    samples = []
    for o in range(12, len(payload), 28):
        position = [lo + f / 255 * 128 for lo, f in zip((-64, -64, 0), payload[o+24:o+27])]
        cube = [[v * 2.0 ** e for v in (r, g, b)] for r, g, b, e in struct.iter_unpack('<3Bb', payload[o:o+24])]
        samples.append((position, cube))
    lights = lump(direct, 15)
    sky = next(struct.unpack_from('<3f', lights, i + 12) for i in range(0, len(lights), 88)
               if struct.unpack_from('<i', lights, i + 40)[0] == 5)
    right = [cube for p, cube in samples if p[0] > 4]
    floor = [cube for p, cube in samples if p[0] < -4 and p[2] < 20]
    assert right and floor
    # Up from the right of the wall: only the sky ceiling, in the units of its WORLDLIGHTS intensity.
    assert all(c[4][:2] == [0, 0] and 0 < c[4][2] <= sky[2] * 1.02 for c in right)
    # Down near the floor left of the wall: both lamps reflected, the spot only below it.
    assert all(c[5][1] > c[5][2] / 2 > 0 for c in floor) and max(c[5][0] for c in floor) > 0

    # Add a second style to the first face and an extra switched light.
    # It must not be baked into the static pass or lost from either CSM layer.
    faces = bytearray(lump(direct, 7))
    faces[17] = 32
    struct.pack_into('<i', faces, 20, 8)
    struct.pack_into('<i', faces, 56+20, 212)
    replace_lump(7, faces)
    switch_avg = bytes([12, 13, 14, 0])
    switch_pixels = bytes([22, 23, 24, 0]) * 25
    replace_lump(8, switch_avg + bytes(104) + switch_pixels + bytes(324))
    switched = bytearray(lump(direct, 15)[:88])
    struct.pack_into('<i', switched, 44, 32)
    replace_lump(15, lump(direct, 15) + switched)
    styled = root/'styled.bsp'
    styled.write_bytes(dual)
    subprocess.run([EXE, 'bake', styled, '--layout', 'ldr', '--sidecar', 'none', '--bounces', '0'], check=True)
    for suffix, static in [('rt', lump(direct, 8)), ('nosun', no_sun)]:
        result = styled.with_suffix('.'+suffix+'.lmp').read_bytes()[32:]
        assert result == switch_avg + static[:104] + switch_pixels + static[104:]
    assert styled.read_bytes() == dual

    full = run(src, dest, "--rays", "64")
    indirect, partial = sidecar(dest, 1), sidecar(dest, 2)
    assert rgb(indirect, 12)[1] > 0  # green light reflected from wall
    assert rgb(partial, 12)[1] > rgb(indirect, 12)[1]
    assert rgb(lump(full, 8), 12)[2] > rgb(partial, 12)[2]
    assert rgb(sidecar(dest,3),12)[1] == rgb(partial,12)[1]
    for mode, expected in [("indirect", indirect), ("noenv", partial)]:
        path = root/(mode+".bsp")
        baked = run(src, path, "--rays", "64", "--bsp-mode", mode, "--sidecar", "none")
        assert lump(baked, 8) == expected
        assert not path.with_suffix(".indirect.lmp").exists()
        assert not path.with_suffix(".noenv.lmp").exists()

    # Real v19 map with displacement surfaces and only an environment light.
    vehicle = run(VEHICLES, dest)
    assert lump(vehicle, 35) == lump(VEHICLES.read_bytes(), 35)
    assert lump(vehicle, 40) == lump(VEHICLES.read_bytes(), 40)
    indirect = sidecar(dest, 1)
    assert indirect == sidecar(dest, 2) and any(indirect)
    assert indirect != lump(vehicle, 8)
    run(src, src, fails=True)
    run(src, dest, "--bounces", "65", fails=True)
    struct.pack_into("<i", original, 8+7*16, 0x7FFFFFF0)
    src.write_bytes(original)
    run(src, dest, fails=True)
    assert dest.read_bytes() == vehicle
    test_materials(root, src, dest)
    test_tools(root, src, dest)
