"""Small VMF writer for the Source lighting benchmarks."""
import itertools
import math
from pathlib import Path
import sys
import textwrap

SKY = 'tools/toolsskybox'
BRICK = 'brick/brickwall003a'
WALL = 'concrete/concretewall001a'
FLOOR = 'concrete/concretefloor001a'
TILE = 'tile/tilefloor001a'
WOOD = 'wood/woodfloor001a'
BEAM = 'wood/woodbeam001a'
STEEL = 'metal/metalwall025a'
BLACK = 'dev/reflectivity_10'
GRAY = 'dev/reflectivity_50'
WHITE = 'dev/reflectivity_90'


def vec(values):
    return ' '.join(str(v) for v in values)


def block(name, properties, children=()):
    fields = [f'"{k}" "{v}"' for k, v in properties.items()]
    return name + '\n{\n' + textwrap.indent('\n'.join([*fields, *children]), '\t') + '\n}'


def sub(a, b):
    return [x-y for x, y in zip(a, b)]


def cross(a, b):
    return [a[i-2]*b[i-1]-a[i-1]*b[i-2] for i in range(3)]


class Map:
    def __init__(self):
        self.ids = itertools.count(2)
        self.world = []
        self.details = []
        self.entities = []

    def solid(self, bottom, top, material, scale=8, group=None, top_face=None):
        """Extrude a convex polygon. VBSP reads plane normals as (p0-p1) x (p2-p1)."""
        centre = [sum(axis) / (2*len(top)) for axis in zip(*bottom, *top)]
        sides = []
        planes = [bottom[:3], top[:3]]
        planes.extend((p, bottom[i-1], top[i]) for i, p in enumerate(bottom))
        for index, (a, b, c) in enumerate(planes):
            n = cross(sub(a, b), sub(c, b))
            if sum(x*y for x, y in zip(n, sub(centre, b))) > 0:
                a, c = c, a
                n = [-x for x in n]
            axis = max(range(3), key=lambda k: abs(n[k]))
            u = '0 1 0' if axis == 0 else '1 0 0'
            v = '0 -1 0' if axis == 2 else '0 0 -1'
            mat, extra = top_face if index == 1 and top_face else (material, [])
            sides.append(block('side', dict(id=next(self.ids), material=mat,
                plane=f'({vec(a)}) ({vec(b)}) ({vec(c)})',
                uaxis=f'[{u} 0] 0.25', vaxis=f'[{v} 0] 0.25', rotation=0,
                lightmapscale=scale, smoothing_groups=0), extra))
        (self.world if group is None else group).append(block('solid', dict(id=next(self.ids)), sides))

    def box(self, x, y, z, X, Y, Z, mat, scale=8, group=None, top_face=None):
        assert x < X and y < Y and z < Z
        def ring(h):
            return [(x,y,h), (X,y,h), (X,Y,h), (x,Y,h)]
        self.solid(ring(z), ring(Z), mat, scale, group, top_face)

    def trim(self, *args):
        self.box(*args, group=self.details)

    def arch_piece(self, points, y, Y, material, detail=False):
        self.solid([(x,y,z) for x,z in points], [(x,Y,z) for x,z in points],
                   material, 4, self.details if detail else None)

    def column(self, x, y, radius, bottom, top, material):
        def ring(z):
            return [(x+round(radius*math.cos(i*math.pi/6)), y+round(radius*math.sin(i*math.pi/6)), z)
                    for i in range(12)]
        self.solid(ring(bottom), ring(top), material, 4, self.details)

    def entity(self, classname, origin=None, *, solids=(), outputs=None, **keys):
        fields = dict(id=next(self.ids), classname=classname, **keys)
        if origin is not None:
            fields['origin'] = vec(origin)
        children = [block('connections', outputs)] if outputs else []
        self.entities.append(block('entity', fields, [*children, *solids]))

    def prop(self, model, pos, yaw=0, kind='prop_static', **options):
        self.entity(kind, pos, model='models/'+model+'.mdl', angles=f'0 {yaw} 0',
                    solid=6, skin=0, **options)

    def number(self, x, y, z, digits, unit=2):
        """Raised seven-segment identification marks. Read from the south."""
        segments = [(1,10,5,11), (5,6,6,10), (5,1,6,5), (1,0,5,1),
                    (0,1,1,5), (0,6,1,10), (1,5,5,6)]
        codes = ['abcdef', 'bc', 'abdeg', 'abcdg', 'bcfg', 'acdfg', 'acdefg', 'abc', 'abcdefg', 'abcdfg']
        for k, digit in enumerate(digits):
            base = x+(8*k-7)*unit
            for letter in codes[int(digit)]:
                a,b,c,d = segments[ord(letter)-97]
                self.trim(base+a*unit, y-2, z+b*unit, base+c*unit, y, z+d*unit, WHITE, 4)

    def save(self, path, *, sky='sky_day01_01', views=None):
        self.entity('func_detail', solids=self.details)
        info = block('versioninfo', dict(editorversion=400, editorbuild=0, mapversion=1,
                                         formatversion=100, prefab=0))
        world = block('world', dict(id=1, mapversion=1, classname='worldspawn',
                      skyname=sky, maxpropscreenwidth=-1, detailmaterial='detail/detailsprites',
                      detailvbsp='detail.vbsp'), self.world)
        cameras = [block('camera', dict(position=f'[{vec(p)}]', look=f'[{vec(q)}]'))
                   for p,q in views or [((0,-384,72),(0,0,108)), ((0,48,80),(0,340,86)),
                               ((112,-250,90),(-230,-180,36)), ((104,-90,86),(302,-249,30))]]
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text('\n'.join([info, world, *self.entities, block('cameras', {'activecamera': 0}, cameras)])+'\n',
                        encoding='ascii')
