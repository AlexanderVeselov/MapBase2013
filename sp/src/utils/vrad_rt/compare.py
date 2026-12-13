"""Export VRAD and RTLM atlases with identical RenderNext UVs and compare in linear space."""
import argparse
import base64
import hashlib
import json
from pathlib import Path
import struct

import numpy as np
from PIL import Image


def lump(data, index):
    offset, size, _, compressed = struct.unpack_from('<4i', data, 8+16*index)
    if compressed or offset < 0 or size < 0 or offset+size > len(data):
        raise ValueError(f'Unsupported lump {index}')
    return data[offset:offset+size]


def fnv(data):
    h = 14695981039346656037
    for byte in data:
        h = (h ^ byte) * 1099511628211 & 0xFFFFFFFFFFFFFFFF
    return h


def load_rt(path, bsp_hash, size, hdr):
    file = path.read_bytes()
    payload = file[32:]
    header = struct.unpack_from('<4sIIIQQ', file)
    if len(payload) != size or header != (b'RTLM', 1, 256 if hdr else 0, size, bsp_hash, fnv(payload)):
        raise ValueError(f'{path} does not match the map or lighting mode')
    return payload


def decode(raw):
    rgbexp = np.frombuffer(raw, np.uint8).reshape(-1,4)
    return np.ldexp(rgbexp[:,:3].astype(np.float32), rgbexp[:,3:].view(np.int8))


def charts(data, hdr, count):
    # Same row packing, initial white pixel and one-texel borders as BuildLightmapAtlas.
    faces = struct.iter_unpack('<HBBihhhh4Bif2i2iiHHI', lump(data, 58 if hdr else 7))
    tex = list(struct.iter_unpack('<16fii', lump(data, 6)))
    x, y, row, width = 1, 0, 1, 1
    rects = []
    flat = np.zeros(count, dtype=bool)
    all_samples = np.zeros(count, dtype=bool)
    for idx, f in enumerate(faces):
        if f[12] < 0:
            continue
        if f[8:10] != (0,255) or f[12] % 4 or not 0 <= f[5] < len(tex):
            raise ValueError(f'Unsupported lightmap face {idx}')
        w,h = f[16]+1,f[17]+1
        planes = 4 if tex[f[5]][16] & 0x800 else 1
        offset = f[12]//4
        end = offset+w*h*planes
        if min(w,h) <= 0 or end > count or offset == 0:
            raise ValueError(f'Invalid dimensions or offset on face {idx}')
        flat[offset:offset+w*h] = True
        all_samples[offset:end] = True
        if x+(w+2)*planes > 4096:
            x,y,row = 0,y+row,0
        rects.append((idx,x,y,w,h,planes,offset))
        x += (w+2)*planes
        row = max(row,h+2)
        width = max(x,width)
    if not rects or max(width,y+row) > 16384:
        raise ValueError('Missing or oversized atlas')
    return rects, (width,y+row), flat, all_samples


def png(path, colors, rects, size, exposure):
    # A common photographic curve for both PNGs. Never scale to the image peak.
    linear = colors * (2.0**exposure/255)
    preview = np.rint(255 * (linear/(1+linear))**(1/2.2)).astype(np.uint8)
    image = np.zeros((size[1],size[0],3),dtype=np.uint8)
    image[0,0] = 255
    for _,x,y,w,h,planes,start in rects:
        for i in range(planes):
            p = start+i*w*h
            a = x+i*(w+2)
            dst = image[y:y+h+2,a:a+w+2]
            dst[1:-1,1:-1] = preview[p:p+w*h].reshape(h,w,3)
            dst[0,1:-1] = dst[1,1:-1]
            dst[-1,1:-1] = dst[-2,1:-1]
            dst[:,0],dst[:,-1] = dst[:,1],dst[:,-2]
    Image.fromarray(image).save(path)


def metrics(a, b, mask):
    a,b = a[mask].astype(np.float64),b[mask].astype(np.float64)
    error = np.abs(a-b)
    return dict(luxels=len(a), reference_mean=a.mean(), rt_mean=b.mean(),
                mae=error.mean(), rmse=np.sqrt(np.mean(error**2)), p95=np.percentile(error,95))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('map', type=Path)
    parser.add_argument('--dir', type=Path, help='RTLM folder (default: next to BSP)')
    parser.add_argument('--out', type=Path, required=True)
    parser.add_argument('--baseline', type=Path, help='Optional RTLM folder from an earlier bake')
    parser.add_argument('--exposure', type=float, default=0, help='Common display adjustment in stops')
    args = parser.parse_args()
    args.out.mkdir(parents=True,exist_ok=True)
    data = args.map.read_bytes()
    if data[:4] != b'VBSP':
        raise ValueError('Expected VBSP')
    bsp_hash = fnv(data)
    report = dict(map=args.map.name, sha256=hashlib.sha256(data).hexdigest(), exposure=args.exposure)
    viewer = dict(map=args.map.name, layers={})
    for hdr in [False,True]:
        raw = lump(data,53 if hdr else 8)
        if not raw:
            continue
        mode = 'hdr' if hdr else 'ldr'
        name = args.map.stem+('.rt.hdr.lmp' if hdr else '.rt.lmp')
        ref = decode(raw)
        rt = decode(load_rt((args.dir or args.map.parent)/name, bsp_hash, len(raw), hdr))
        rects,size,flat,all_samples = charts(data,hdr,len(ref))
        folder = args.out/mode
        folder.mkdir(exist_ok=True)
        for label,values in [('vrad',ref),('vrad_rt',rt),('abs_diff',np.abs(rt-ref))]:
            png(folder/(label+'.png'),values,rects,size,args.exposure)
        stats = dict(atlas=size,faces=len(rects),flat=metrics(ref,rt,flat),all_planes=metrics(ref,rt,all_samples))
        if args.baseline:
            old = decode(load_rt(args.baseline/name,bsp_hash,len(raw),hdr))
            stats['baseline_flat'] = metrics(ref,old,flat)
            stats['baseline_all_planes'] = metrics(ref,old,all_samples)
        report[mode] = stats
        layer = dict(width=size[0], height=size[1], mae=stats['flat']['mae'],
                     faces=[r[:6] for r in rects])
        for key,label in [('left','vrad'),('right','vrad_rt'),('delta','abs_diff')]:
            layer[key] = base64.b64encode((folder/(label+'.png')).read_bytes()).decode('ascii')
        viewer['layers'][mode] = layer
        # The table links a visible error back to the original BSP face and atlas rectangle.
        with (folder/'faces.csv').open('w',encoding='ascii') as f:
            f.write('face,x,y,width,height,planes,offset_bytes,flat_mae\n')
            for idx,x,y,w,h,planes,start in rects:
                e = np.abs(ref[start:start+w*h]-rt[start:start+w*h]).mean()
                f.write(f'{idx},{x+1},{y+1},{w},{h},{planes},{start*4},{e:.5f}\n')
    if not any(k in report for k in ('ldr','hdr')):
        raise ValueError('No lighting in input BSP')
    result = json.dumps(report,indent=2,allow_nan=False)
    template = Path(__file__).with_name('compare.html').read_text(encoding='utf-8')
    packed = json.dumps(viewer, separators=(',',':')).replace('<', r'\u003c')
    (args.out/'compare.html').write_text(template.replace('/*DATA*/', packed), encoding='utf-8')
    (args.out/'metrics.json').write_text(result+'\n',encoding='utf-8')
    print(result)


if __name__ == '__main__':
    main()
