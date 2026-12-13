"""Build a lighting benchmark and compare surface lighting from three different bakes."""
import argparse
import csv
import hashlib
from pathlib import Path
import shutil
import statistics
import struct
import subprocess
import sys
import time

HERE = Path(__file__).resolve().parent
BUILD = HERE.parents[2] / 'build' / 'vrad_rt_x64'
SCENES = {'atrium': 'rt_atrium', 'hydro': 'rt_hydro_sunset'}


def run(log, *args):
    print('>', *args, flush=True)
    start = time.perf_counter()
    result = subprocess.run(args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    seconds = time.perf_counter() - start
    log.write_bytes(result.stdout)
    if result.returncode or any(message in result.stdout.lower() for message in
                                (b'**** leaked ****', b'error!', b'error loading studio model')):
        raise RuntimeError(f'Compilation failed, see {log}\n{result.stdout[-1500:]!r}')
    print(f'{seconds:.3f} s')
    return seconds


class Bsp:
    def __init__(self, path):
        self.data = path.read_bytes()
        if self.data[:4] != b'VBSP':
            raise ValueError(f'Invalid BSP: {path}')
        self.planes = list(struct.iter_unpack('<4fi', self.lump(1)))
        self.faces = list(struct.iter_unpack('<HBBihhhh4Bif2i2iiHHI', self.lump(7)))
        self.textures = list(struct.iter_unpack('<16fii', self.lump(6)))
        self.materials = list(struct.iter_unpack('<3f5i', self.lump(2)))

    def lump(self, index):
        start, length = struct.unpack_from('<ii', self.data, 8+16*index)
        return self.data[start:start+length]

    def probe(self, point, plane):
        """Locate the control surface by its plane and first luxel, not by face ID."""
        for face in self.faces:
            if face[12] < 0 or self.planes[face[0]][:4] != plane:
                continue
            tex = self.textures[face[5]]
            uv = [round(sum(a*b for a,b in zip(tex[8+4*i:12+4*i], (*point, 1))))-face[14+i]
                  for i in range(2)]
            if all(2 <= uv[i] <= face[16+i]-2 for i in range(2)):
                stride = face[16]+1
                center = face[12]+4*(uv[0]+uv[1]*stride)
                offsets = [center + 4*(x+y*stride) for y in range(-2,3) for x in range(-2,3)]
                return self.materials[tex[17]][0], offsets
        raise ValueError(f'No control surface at {point}')


def mean_rgb(data, offsets):
    def decode(offset):
        r,g,b,e = struct.unpack_from('<BBBb', data, offset)
        return (r+g+b) * 2.0**e / 3
    return round(statistics.mean(map(decode, offsets)), 3)


def measure(out, maps, pure, scene='atrium'):
    stem = SCENES[scene]
    full, direct, ref = [Bsp(maps/f'{stem}_{kind}.bsp') for kind in ('rt','direct','ref')]
    if full.lump(8) != Bsp(pure).lump(8):
        raise ValueError('RT lighting differs when starting from the unlit BSP')
    lighting = (full.lump(8), direct.lump(8), ref.lump(8))
    if not all(lighting) or len(set(lighting)) != 3:
        raise ValueError('Expected three distinct lightmaps')
    layers = {}
    for mode, name in enumerate(('indirect', 'noenv'), 1):
        layer = (maps/f'{stem}_rt.{name}.lmp').read_bytes()
        size = len(full.lump(8))
        if len(layer) != 32 + size or struct.unpack_from('<4sIII', layer) != (b'RTLM', 1, mode, size):
            raise ValueError('Unexpected sidecar layout')
        layers[name] = layer[32:]
    if layers['indirect'] == layers['noenv'] or layers['noenv'] == full.lump(8):
        raise ValueError('Missing direct-light component')
    print('Verified RT LUMP_LIGHTING SHA-256:',hashlib.sha256(full.lump(8)).hexdigest())
    if scene == 'hydro':
        rows = hydro_probes(full, direct, ref, layers)
    else:
        rows = atrium_probes(full, direct, ref, layers)
    with (out/'probes.csv').open('w', newline='') as f:
        writer = csv.DictWriter(f, fieldnames=rows[0].keys())
        writer.writeheader()
        writer.writerows(rows)
    print((out/'probes.csv').read_text())


def hydro_probes(full, direct, ref, layers):
    points = dict(yard=(56,-724,0), entrance=(64,-128,0), aisle=(32,256,0),
                  gantry=(0,388,192), control=(566,357,192), dark=(270,-40,-144),
                  outfall=(-446,632,0), quay=(388,640,0))
    rows = []
    for label, (x,y,z) in points.items():
        surface = ((x,y,z), (0,0,1,z))
        _, offsets = full.probe(*surface)
        rows.append(dict(zone=label, x=x, y=y, z=z,
            direct=mean_rgb(direct.lump(8),direct.probe(*surface)[1]),
            indirect=mean_rgb(layers['indirect'],offsets),
            noenv=mean_rgb(layers['noenv'],offsets),
            full=mean_rgb(full.lump(8),offsets),
            vrad=mean_rgb(ref.lump(8),ref.probe(*surface)[1])))
    by_zone = {r['zone']: r for r in rows}
    if by_zone['yard']['full'] <= by_zone['yard']['noenv']:
        raise ValueError('Missing outdoor sunlight')
    if by_zone['control']['noenv'] <= by_zone['control']['indirect']:
        raise ValueError('Missing local lighting in the control room')
    if by_zone['dark']['direct'] != 0 or by_zone['dark']['indirect'] <= 0:
        raise ValueError('The baffled alcove should receive only bounced light')
    return rows


def atrium_probes(full, direct, ref, layers):
    rows = []
    for x, label in zip(range(-256,257,128), (10,30,50,70,90)):
        panel = ((x,356,84), (0,-1,0,-356))
        sill = ((x,332,16), (0,0,1,16))
        rho, wall_uv = full.probe(*panel)
        receiver, sill_uv = full.probe(*sill)
        if abs(rho-label/100) > .02 or abs(receiver-.5) > .02:
            raise ValueError(f'Unexpected reflectivity at {x}')
        rows.append(dict(panel=label, reflectivity=round(rho,4),
            wall_direct=mean_rgb(direct.lump(8),direct.probe(*panel)[1]),
            wall_full=mean_rgb(full.lump(8),wall_uv),
            sill_indirect=mean_rgb(layers['indirect'],sill_uv),
            sill_noenv=mean_rgb(layers['noenv'],sill_uv),
            sill_full=mean_rgb(full.lump(8),sill_uv),
            sill_vrad=mean_rgb(ref.lump(8),ref.probe(*sill)[1])))
    values = [row['wall_direct'] for row in rows]
    if min(values) <= 0 or max(values)-min(values) > .02*statistics.mean(values):
        raise ValueError('Direct lighting on the five panels should agree within 2%')
    if not all(a['sill_indirect'] < b['sill_indirect'] for a,b in zip(rows, rows[1:])):
        raise ValueError('Reflected light on the five neutral receivers should increase left to right')
    return rows


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--scene', choices=SCENES, default='atrium')
    parser.add_argument('--sdk', type=Path, required=True, help='Source SDK Base 2013 Singleplayer directory')
    parser.add_argument('--game', default='sourcetest')
    parser.add_argument('--exe', type=Path, default=BUILD/'Release/vrad_rt.exe')
    parser.add_argument('--out', type=Path)
    parser.add_argument('--runs', type=int, default=1, help='Number of full RT bakes to time')
    args=parser.parse_args()
    if args.runs < 1:
        parser.error('Use at least one run')
    stem = SCENES[args.scene]
    folder = 'benchmark' if args.scene == 'atrium' else 'hydro'
    out = (args.out or BUILD/folder).resolve()
    maps=out/'maps'
    maps.mkdir(parents=True,exist_ok=True)
    game=args.sdk.resolve()/args.game
    tools=args.sdk.resolve()/'bin'
    raw=out/(stem+'.bsp')
    ref=maps/(stem+'_ref.bsp')
    full=maps/(stem+'_rt.bsp')
    direct=maps/(stem+'_direct.bsp')
    pure=out/(stem+'_pure.bsp')
    run(out/'generate.log',sys.executable,HERE/(args.scene+'.py'),out)
    run(out/'vbsp.log',tools/'vbsp.exe','-game',game,raw.with_suffix('.vmf'))
    run(out/'vvis.log',tools/'vvis.exe','-game',game,raw)
    shutil.copyfile(raw,ref)
    run(out/'vrad.log',tools/'vrad.exe','-game',game,'-ldr','-bounce','1','-threads','8',ref)
    # Share leaf ambient samples for model lighting. Check that the RT surface
    # lighting is identical to a separate bake from the raw post-VVIS map.
    quality=['--sky-rays','64','--rays','128']
    run(out/'pure.log',args.exe,'bake',raw,'--out',pure,'--sidecar','none',*quality)
    run(out/'direct.log',args.exe,'bake',ref,'--out',direct,'--sidecar','none','--bounces','0',*quality)
    times=[run(out/'full.log',args.exe,'bake',ref,'--out',full,*quality) for _ in range(args.runs)]
    print(f'Full VRAD RT median ({args.runs} runs): {statistics.median(times):.3f} s')
    measure(out,maps,pure,args.scene)


if __name__ == '__main__':
    main()
