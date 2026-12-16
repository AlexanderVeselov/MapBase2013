"""Direct lighting regression against the SDK's own vbsp, vvis and vrad."""
from pathlib import Path
import itertools
import struct
import subprocess
import sys
import tempfile

import numpy as np
from compare import charts, decode, fnv, load_rt, lump


def room():
    # A sealed 512x512 room. Six lights overlap at the floor center. The dim
    # seventh fades out of RenderNext's runtime radius across the floor.
    serial = itertools.count(1)

    def brush(bounds):
        (x, y, z), (X, Y, Z) = bounds
        planes = [
            ((x,y,z), (X,y,z), (X,Y,z)), ((X,Y,Z), (X,y,Z), (x,y,Z)),
            ((x,y,z), (x,Y,z), (x,Y,Z)), ((X,Y,Z), (X,Y,z), (X,y,z)),
            ((X,y,z), (x,y,z), (x,y,Z)), ((x,Y,z), (X,Y,z), (X,Y,Z))]
        text = f'solid\n{{\n"id" "{next(serial)}"\n'
        for i, points in enumerate(planes):
            u = '0 1 0' if i in (2,3) else '1 0 0'
            v = '0 -1 0' if i < 2 else '0 0 -1'
            coords = ' '.join('(%s %s %s)' % p for p in points)
            text += f"""side
{{
"id" "{next(serial)}"
"plane" "{coords}"
"material" "concrete/concretefloor001a"
"uaxis" "[{u} 0] 0.25"
"vaxis" "[{v} 0] 0.25"
"lightmapscale" "4"
}}
"""
        return text + '}\n'

    def entity(name, pos, attrs=''):
        return f'entity\n{{\n"id" "{next(serial)}"\n"classname" "{name}"\n"origin" "{pos}"\n{attrs}\n}}\n'

    text = f'world\n{{\n"id" "{next(serial)}"\n"classname" "worldspawn"\n'
    for bounds in [((-272,-272,-16),(272,272,0)), ((-272,-272,256),(272,272,272)),
                   ((-272,-272,0),(-256,272,256)), ((256,-272,0),(272,272,256)),
                   ((-256,-272,0),(256,-256,256)), ((-256,256,0),(256,272,256))]:
        text += brush(bounds)
    text += '}\n' + entity('info_player_start', '0 0 8')
    for x in (-48, 48):
        text += entity('light', f'{x} 0 144', '"_light" "255 0 0 90"\n"_quadratic_attn" "1"')
        text += entity('light', f'0 {x} 192', '"_light" "0 255 0 60"\n"_linear_attn" "1"')
        text += entity('light_spot', f'{x} 0 160', """
"_light" "0 0 255 100"
"pitch" "-90"
"_inner_cone" "20"
"_cone" "50"
"_exponent" "2"
"_constant_attn" "1"
""")
    text += entity('light', '0 -160 48', '"_light" "255 255 255 20"\n"_quadratic_attn" "1"')
    return text


def run(sdk, baker, root):
    vmf = root / 'direct.vmf'
    vmf.write_text(room())
    bsp = vmf.with_suffix('.bsp')
    for tool, args in [('vbsp', []), ('vvis', []), ('vrad', ['-ldr','-bounce','0'])]:
        subprocess.run([sdk/'bin'/(tool+'.exe'), *args, '-game', sdk/'sourcetest',
                        vmf if tool == 'vbsp' else bsp], cwd=root, check=True)
    data = bsp.read_bytes()
    assert len(lump(data, 15)) == 7*88
    subprocess.run([baker,'bake',bsp,'--layout','ldr','--bounces','0','--sidecar','none',
                    '--game',sdk/'sourcetest'], check=True, cwd=root)
    assert data == bsp.read_bytes()
    original = lump(data, 8)
    full = load_rt(bsp.with_suffix('.rt.lmp'), fnv(data), len(original), False)
    # Without bounces BounceSky holds only the local light beyond each
    # source's runtime radius. The pixel loop must supply the rest.
    layer = bsp.with_suffix('.bounce.lmp').read_bytes()
    assert struct.unpack_from('<4sIIIQ', layer) == (b'RTLM', 1, 5, len(original), fnv(data))
    bounce = decode(layer[32:])
    rects, _, flat, _ = charts(data, False, len(original)//4)
    reference = decode(original)
    compare('baker flat', decode(full)[flat], reference[flat])
    far = bounce[flat].sum(0)/reference[flat].sum(0)
    print('baked beyond runtime radius', far)
    assert np.all(far > .002) and np.all(far < .5), far

    # The same grid and structured buffer layout as the runtime. No cap at
    # four lights. Direct shader values are sampled before LDR packing.
    grid = bytearray(bsp.with_suffix('.depth.lmp').read_bytes()[32:])
    base = len(grid)//4
    struct.pack_into('<I',grid,0,base)
    grid.extend(struct.pack('<4f12I', -300,-300,-1,600, 1,1,1, base+9,base+16, *range(1,8)))
    lights = bytearray(72)
    for w in struct.iter_unpack('<9fiii7fiii', lump(data,15)):
        lights.extend(struct.pack('<3fI3fI9fI', *w[:3],0,*w[3:6],w[10],*w[6:9],w[12],*w[16:19],w[13],w[14],0))

    points, targets = [], []
    for idx, _, _, width, height, _, start in rects:
        f = struct.unpack_from('<HBBihhhh4Bif2i2iiHHI', lump(data,7), 56*idx)
        nx,ny,nz,dist = struct.unpack_from('<4f',lump(data,1),20*f[0])
        if nz < .99 or abs(dist) > .01:
            continue
        uv = np.array(struct.unpack_from('<8f', lump(data,6),72*f[5]+32)).reshape(2,4)
        y,x = np.mgrid[:height,:width]
        xy = np.stack([x.ravel()+f[14],y.ravel()+f[15]],axis=1)-uv[:,3]
        pos = np.linalg.solve(uv[:,:2],xy.T).T
        # Avoid perimeter texels shared with the walls.
        valid = (abs(pos) < 248).all(axis=1)
        points.append(np.column_stack([pos[valid],np.zeros(valid.sum())]))
        targets.append((reference-bounce)[start:start+width*height][valid])
    fixture = root/'inputs.bin'
    tests = Path(__file__).resolve().parent
    output = root/'direct.bin'

    def pixel_loop(enabled=range(1,8)):
        for light_id in range(1,8):
            faces = 0 if light_id in enabled else 0xffffffff
            struct.pack_into('<I', lights, 72*light_id+12, faces)
        with fixture.open('wb') as out:
            for record in [struct.pack('<f',1),grid,lights,np.concatenate(points).astype('<f4').tobytes()]:
                out.write(struct.pack('<I',len(record)))
                out.write(record)
        subprocess.run([baker.with_name('test_render_math.exe'),tests/'../../game/client/render_next/shaders',
                        tests/'test_local_direct.hlsl',fixture,output],cwd=root,check=True)
        return np.fromfile(output,dtype='<f4').reshape(-1,3)

    direct = pixel_loop()
    compare('pixel loop', direct, np.concatenate(targets))
    # Change worlds without rebuilding the grid. A disabled light must lose
    # even its static contribution, unlike a light without a dynamic tile.
    assert np.array_equal(pixel_loop([]), np.zeros_like(direct)), 'light from disconnected world'
    odd, even = pixel_loop([1,3,5,7]), pixel_loop([2,4,6])
    assert odd.any() and even.any()
    np.testing.assert_allclose(odd + even, direct, rtol=1e-5)


def compare(label, actual, reference):
    error = abs(actual-reference).sum(0)/reference.sum(0)
    print(label, len(actual), 'samples, relative L1 per RGB channel', error)
    assert np.all(error < .03), (label,error)


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as work:
        run(Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve(), Path(work))
