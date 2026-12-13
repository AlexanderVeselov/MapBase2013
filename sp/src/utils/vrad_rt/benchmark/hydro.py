"""Generate the editable Hydro sunset lighting and visibility benchmark."""
import math
from pathlib import Path
import sys

from vmf import BRICK, FLOOR, Map, SKY, STEEL, TILE, WALL, block, vec

NAME = 'rt_hydro_sunset'
RED = 'metal/metalwall013a'
GREEN = 'metal/metalwall015b'
GOLD = 'metal/metalwall029a'
IRON = 'metal/metalroof002a'
DECK = 'metal/metalfloor003a'
PAVING = 'concrete/concretefloor005a'
RUST = 'brick/brickwall032a'
NODRAW = 'tools/toolsnodraw'
WARM = '255 178 96'
COOL = '130 195 255'

# Feet position, pitch, yaw. Also exported as Hammer cameras and console aliases.
VIEWS = [
    ('yard', (146, -918, 4), -10, 102),
    ('hall', (-64, -246, 4), -9, 72),
    ('units', (-532, -165, 4), -7, 24),
    ('gantry', (-430, 408, 196), 13, -52),
    ('desk', (576, 308, 196), 7, -149),
    ('gallery', (-354, -244, -140), 0, 0),
    ('bend', (474, -251, -140), 0, 60),
    ('outfall', (-438, 643, 4), 1, 21),
    ('bridge', (-16, 1000, 4), -8, -90),
    ('feeder', (849, 210, 196), 15, -100),
    ('scale', (-260, 391, 4), 1, 90),
    ('intake', (428, 647, 4), -4, 161),
]


def light(m, xyz, color, power, reach, cone=0):
    extra = dict(pitch=-90, _inner_cone=cone//2, _cone=cone) if cone else {}
    m.entity('light_spot' if cone else 'light', xyz, _light=f'{color} {power}',
             _constant_attn='0.25', _quadratic_attn='0.000075', _distance=reach, **extra)


def cage(m, x, y, z, color=WARM, power=125, yaw=-90):
    m.prop('props_c17/light_cagelight02_on', (x,y,z), yaw)
    a = math.radians(yaw)
    light(m, (x+round(18*math.cos(a)),y+round(18*math.sin(a)),z-5), color, power, 290)


def cable(m, label, a, b, slack=48):
    m.entity('move_rope', a, NextKey=label, Slack=slack, Width=2, Subdiv=2,
             Type=0, RopeMaterial='cable/cable', PositionInterpolator=2)
    m.entity('keyframe_rope', b, targetname=label, NextKey='', Width=2, RopeMaterial='cable/cable')


def rail(m, x, y, z, length, along_y=False):
    def bar(a, b, h, k, mat):
        p,q,r,s = (-2,a,2,b) if along_y else (a,-2,b,2)
        m.trim(x+p,y+q,z+h,x+r,y+s,z+k,mat)
    count = math.ceil(length/92)
    for i in range(count+1):
        a = round(i*length/count)
        bar(a-2,a+2,0,40,IRON)
    bar(0,length,40,44,GOLD)
    bar(0,length,18,21,IRON)


def stairs(m, x, y, z, width, count):
    for i in range(count):
        h = z + (i+1)*8
        m.trim(x+7,y+16*i,h-8,x+width-7,y+16*i+16,h,DECK)
    for a in (x,x+width-6):
        for lo,hi,mat in [(-7,8,IRON),(42,46,GOLD)]:
            b = y+count*16
            points = [(y,z+lo),(b,z+lo+count*8),(b,z+hi+count*8),(y,z+hi)]
            m.solid([(a,v,w) for v,w in points],[(a+6,v,w) for v,w in points],mat,8,m.details)
        for i in range(0,count,4):
            h = z+8*(i+1)
            m.trim(a,y+i*16+6,h+5,a+6,y+i*16+10,h+37,IRON)


def embankment(m):
    # A power-2 displacement with flat edges against the yard.
    def rows(values):
        return {f'row{i}': ' '.join(map(str,row)) for i,row in enumerate(values)}
    heights = [[0,0,0,0,0],[0,17,28,21,0],[0,38,53,37,0],
               [0,22,32,14,0],[0,0,0,0,0]]
    def fill(value, n=5):
        return rows([[value]*n]*n)
    disp = block('dispinfo',dict(power=2,startposition='[-952 -960 4]',flags=0,elevation=0,subdiv=0),
                 [block('normals',fill('0 0 1')),block('distances',rows(heights)),
                  block('offsets',fill('0 0 0')),block('offset_normals',fill('0 0 1')),
                  block('alphas',fill(0)),block('triangle_tags',fill('9 9',4)),
                  block('allowed_verts',{'10':'-1 '*9+'-1'})])
    m.box(-952,-960,0,-536,-384,4,NODRAW,16,top_face=('nature/grassfloor002a',[disp]))
    for x,y,z,model in [(-810,-702,28,'tree_deciduous_01a'),(-632,-508,10,'tree_deciduous_03a'),
                         (-892,-884,5,'tree_deciduous_03b')]:
        m.prop('props_foliage/'+model,(x,y,z),27)
    for i in range(6):
        m.prop('props_wasteland/rockcliff01f',(-901+i*59,-410-(i%3)*51,-49+i%2*13),i*65)


def skyline(m):
    # A distant industrial shoreline beyond the low parapet. Keep the route compact.
    clip = 'tools/toolsplayerclip'
    m.box(-1792,-1856,704,1792,1920,720,SKY,32)
    for x in (-1808,1792):
        m.box(x,-1856,-168,x+16,1920,720,SKY,32)
    for y in (-1872,1920):
        m.box(-1808,y,-168,1808,y+16,720,SKY,32)
    for x,X in [(-1792,-976),(976,1792)]:
        m.box(x,-1040,-168,X,1104,-48,PAVING,32)
    for y,Y in [(-1856,-1040),(1104,1920)]:
        m.box(-1792,y,-168,1792,Y,-48,PAVING,32)
    for x in (-976,960):
        m.box(x,-1024,-168,x+16,1088,64,WALL,16)
        m.box(x,-1024,64,x+16,1088,704,clip,32)
    for y in (-1040,1088):
        m.box(-976,y,-168,976,y+16,56,WALL,16)
        m.box(-976,y,56,976,y+16,704,clip,32)
    for side in (-1,1):
        for i,height in enumerate((158,214,124,202,256,172,140,194)):
            x = -1744+432*i
            y = 1584 if side > 0 else -1816
            top = height if side > 0 else height-68
            m.trim(x,y,-48,x+432,y+206,top,BRICK,32)
            m.trim(x-6,y-6,top,x+438,y+212,top+12,IRON,32)
            if i in (0,2,6):
                m.prop('props_wasteland/chimneypipe01a',(x+90,y+72,top+120))
            for z in range(34,top-12,80):
                a = y-4 if side > 0 else y+206
                m.trim(x+24,a,z,x+408,a+4,z+28,IRON,32)
        for i in range(8):
            m.prop('props_wasteland/rockcliff_cluster02b',(side*1448,-1410+i*410,-35+i%3*19),
                   16*i+(180 if side<0 else 0))
    m.prop('props_buildings/watertower_001c',(-943,1432,154))
    m.prop('props_buildings/watertower_001c',(1180,-1280,154))


def grounds(m):
    # Main slab has two stair openings. The gallery below connects the yard to the hall.
    m.box(-960,-1024,-168,960,704,-144,PAVING,8)
    for x,y,X,Y in [(-960,-1024,960,-624),(-960,-624,-416,-336),(-288,-624,960,-336),
                    (-960,-336,960,-160),(-960,-160,528,128),(656,-160,960,128),
                    (-960,128,960,704)]:
        m.box(x,y,-24,X,Y,0,FLOOR,8)
    for x,y,X,Y in [(-960,-1024,960,-624),(-960,-624,-416,128),(-288,-624,960,-336),
                    (656,-336,960,128),(-416,-160,224,128),(224,16,528,128),
                    (336,-160,528,16),(-960,128,960,704)]:
        m.box(x,y,-144,X,Y,-24,WALL,16)
    # Sky shell, retaining walls and water course.
    skyline(m)
    m.box(-960,704,-168,960,944,-96,WALL,16)
    m.box(-960,944,-168,960,1088,0,PAVING,16)
    m.box(-960,704,-96,960,944,-32,NODRAW,16,top_face=('nature/water_coast03',[]))
    m.entity('water_lod_control',(0,650,48),cheapwaterstartdistance=900,cheapwaterenddistance=1400)
    m.entity('env_cubemap',(0,808,82),cubemapsize=5)
    m.entity('env_cubemap',(0,0,112),cubemapsize=5)
    embankment(m)
    for x in (-420,-284):
        rail(m,x,-624,0,290,True)
    rail(m,-420,-330,0,136)
    for x in (524,660):
        rail(m,x,-160,0,284,True)
    rail(m,524,-164,0,136)
    # Descend north from the yard and ascend north into the turbine hall.
    for i in range(18):
        m.trim(-416,-624+i*16,-144,-288,-608+i*16,-8*i-6,PAVING)
    stairs(m,528,-160,-144,128,18)
    for i in range(5):
        for z in (-55,-81):
            m.prop('props_pipes/pipeset08d_128_001a',(-220+i*128,-325,z))
    for x in (-286,42,405):
        m.prop('props_pipes/valvewheel002a',(x,-305,-143))
    for x,color in [(-207,WARM),(120,'255 58 26'),(474,COOL)]:
        cage(m,x,-161,-52,color,82)
    # Turn into a dark pocket behind a baffle to isolate the first bounce.
    m.box(224,-112,-144,286,-96,-24,BRICK)
    m.trim(240,8,-144,326,16,-24,RED)
    for x,y in [(-399,-425),(643,-90)]:
        light(m,(x,y,-35),WARM,58,203)
    m.prop('props_pipes/interiorpipecluster01a',(-402,-232,-82),90)
    m.prop('props_junk/wood_crate001a',(-367,-193,-124),-8,'prop_dynamic_override')
    m.entity('info_player_start',VIEWS[0][1],angles='0 102 0')
    m.entity('light_environment',(0,-696,544),angles='0 64 0',pitch=-24,
             _light='255 177 102 375',_ambient='136 181 255 118',SunSpreadAngle=0)

def facade(m, y, rear):
    # Deep masonry reveals and thin, irregular steel mullions cast real shadows.
    Y = y+24
    for side in (-1,1):
        def span(a,b,z,Z,mat=BRICK):
            x,X = sorted((side*a,side*b))
            m.box(x,y,z,X,Y,Z,mat)
        span(128,744,0,64,WALL)
        span(128,744,64,96,RUST)
        span(128,744,348,416,RUST)
        span(128,744,416,480,BRICK)
        for a,b in [(128,168),(408,456),(696,744)]:
            span(a,b,96,348,RUST)
            x = side*((a+b)//2)
            m.trim(x-14,y-10,0,x+14,Y+10,470,WALL)
            for z in (0,330,450):
                m.trim(x-20,y-14,z,x+20,Y+14,z+16,STEEL)
        for x in (side*288,side*576):
            for z in (88,348):
                m.trim(x-126,y-8,z,x+126,Y+8,z+8,WALL)
            for i in range(-2,3):
                m.trim(x+40*i-2,y+7,96,x+40*i+2,y+13,348,IRON,4)
            for z in (156,220,284):
                m.trim(x-120,y+6,z,x+120,y+14,z+4,IRON,4)
            for i in range(-3,3):
                if (i+x//144)%4:
                    m.trim(x+i*40+2,y+8,320,x+i*40+38,y+12,324,IRON)
    m.box(-128,y,216,128,Y,480,RUST)
    for x in (-128,112):
        m.trim(x,y-12,0,x+16,Y+12,224,IRON)
    m.trim(-144,y-14,216,144,Y+14,232,STEEL)
    for z in range(182,216,6):
        m.trim(-112,y+4,z,112,y+18,z+5,IRON)
    m.trim(-744,y-14,416,744,Y+14,428,WALL)
    m.trim(-744,y-18,468,744,Y+18,480,IRON)
    m.trim(-96,y-12,262,96,y,384,IRON)
    m.number(0,y-12,280,'04' if not rear else '02',8)
    for x in (-151,151):
        cage(m,x,y-11,126,WARM if not rear else COOL,90)


def hall(m):
    facade(m,-288,False)
    facade(m,552,True)
    m.box(-768,-288,0,-744,576,480,BRICK)
    # The east wall has an opening onto the external landing.
    for a,b,z,Z in [(-288,156,0,480),(156,252,0,192),(156,252,308,480),(252,576,0,480)]:
        m.box(744,a,z,768,b,Z,BRICK)
    m.box(-784,-304,480,784,592,496,IRON,16)
    for y in (-206,44,294,508):
        for x in (-736,716):
            m.trim(x,y-14,0,x+20,y+14,414,WALL)
            m.trim(x-5,y-20,0,x+25,y+20,36,STEEL)
        for z in (388,462):
            m.trim(-744,y-10,z,744,y+10,z+10,IRON)
        for i in range(16):
            x = -736+92*i
            a,b = (398,454) if i%2 else (454,398)
            m.arch_piece([(x,a),(x+92,b),(x+92,b+8),(x,a+8)],y-4,y+4,STEEL,True)
        for x in (-512,0,512):
            m.trim(x-4,y-4,398,x+4,y+4,462,IRON)
            m.prop('props_c17/light_industrialbell01_on',(x,y,388))
            light(m,(x,y,354),COOL if x else WARM,250,560,55)
    for x in (-622,-322,0,322,622):
        m.trim(x-5,-264,470,x+5,552,480,STEEL)
    for x in (-724,724):
        for y in (-130,140,404):
            m.prop('props_pipes/pipeset32d_256_001a',(x,y,368),90)
    for x in (-572,572):
        cable(m,f'cable{x}',(x,-206,398),(x,508,398),26)
    # Tall color-coded, numbered steel housings below the model machinery.
    for side,mat,digits in [(-1,RED,'01'),(1,GREEN,'02')]:
        x,y = side*271,76
        m.trim(x-144,y-136,0,x+144,y+136,12,WALL)
        for r,z,Z,finish in [(129,12,23,IRON),(122,23,32,GOLD),(118,32,118,mat),
                             (120,118,126,IRON),(122,126,133,GOLD),(119,133,142,STEEL)]:
            m.column(x,y,r,z,Z,finish)
        m.trim(x-52,y-122,40,x+52,y-99,112,IRON)
        m.number(x,y-122,48,digits,5)
        for dx in (-76,76):
            m.trim(x+dx-4,y-96,30,x+dx+4,y-76,118,STEEL)
        m.prop('props_canal/generator01',(x,y,215),180 if side<0 else 0)
        m.prop('props_lab/generatorconsole',(x,y-163,0),180)
        for dx in (-83,83):
            m.column(x+dx,y+124,14,12,106,mat)
            m.column(x+dx,y+124,16,96,102,IRON)
            m.prop('props_pipes/valvewheel001',(x+dx,y+124,106))
        m.trim(x-155,541,12,x+155,552,180,mat)
        if side > 0:
            m.prop('props_pipes/interiorpipecluster01a',(x,535,82))
        cage(m,x,540,146,COOL,144)
        for a in range(-108,250,44):
            m.trim(side*105-2,a,0,side*105+2,a+28,1,GOLD)
    # A five-tone calibration strip under the gantry with identical local spots.
    for i,rho in enumerate((10,30,50,70,90)):
        x = -356+48*i
        m.trim(x-22,516,0,x+22,540,96,f'dev/reflectivity_{rho}',4)
        m.trim(x-22,488,0,x+22,516,8,'dev/reflectivity_50',4)
        m.trim(x-21,514,96,x+21,540,102,IRON)
        m.trim(x-13,448,180,x+13,473,184,IRON)
        m.number(x,516,12,str(rho),2)
        m.prop('props_c17/light_domelight02_on',(x,460,180))
        m.entity('light_spot',(x,460,164),angles='0 90 0',pitch=-60,_light='255 255 255 75',
                 _inner_cone=9,_cone=15,_quadratic_attn=1,_distance=186)


def crane(m):
    for y in (-130,-76):
        m.trim(-744,y-6,328,744,y+6,360,GOLD)
        for z in (324,360):
            m.trim(-744,y-10,z,744,y+10,z+4,IRON)
    # One brush trolley carries the ropes, hook and crate across the centre aisle.
    parts = []
    m.box(-124,-150,309,-44,-56,324,GOLD,8,parts)
    for dx in (-6,6):
        m.box(-85+dx,-104,272,-83+dx,-102,309,IRON,8,parts)
    m.entity('func_movelinear',(-84,-103,280),solids=parts,targetname='hoist',movedir='0 0 0',
             speed=25,MoveDistance=168,StartPosition=0,spawnflags=8,
             outputs={'OnFullyOpen':'hoist,Close,,2,-1','OnFullyClosed':'hoist,Open,,2,-1'})
    m.entity('logic_auto',outputs={'OnMapSpawn':'hoist,Open,,1,-1'})
    for model,z in [('props_c17/pulleyhook01',136),('props_junk/wood_crate001a',117)]:
        m.entity('prop_dynamic_override',(-84,-103,z),model='models/'+model+'.mdl',solid=0,
                 parentname='hoist',angles='0 0 0')


def control(m):
    stairs(m,-638,-32,0,112,24)
    m.trim(-704,352,180,416,460,192,DECK)
    for y in (355,456):
        m.trim(-704,y-5,165,416,y+5,180,IRON)
    rail(m,-700,456,192,1112)
    rail(m,-520,354,192,932)
    rail(m,-700,354,192,56)
    rail(m,-702,354,192,103,True)
    for x in (-680,-400,392):
        m.trim(x-8,367,0,x+8,383,180,STEEL)
        m.trim(x-13,362,0,x+13,388,18,WALL)
    # Booth with an open panoramic window and horizontal blinds.
    m.box(416,144,180,744,552,192,TILE)
    m.box(416,144,336,744,552,348,STEEL)
    door = []
    m.box(748,156,192,756,252,308,RED,8,door)
    m.box(744,162,210,760,168,274,GOLD,8,door)
    m.entity('func_door',(752,204,250),solids=door,movedir='0 90 0',
             speed=96,wait=3,lip=3,spawnflags=1024+256)
    for z,Z in [(192,234),(312,336)]:
        m.box(416,144,z,744,156,Z,GREEN)
        m.box(416,156,z,428,352,Z,GREEN)
    m.box(416,352,308,428,460,336,GREEN)
    m.box(416,460,192,428,552,336,GREEN)
    for x in (416,520,632,732):
        m.trim(x,144,234,x+10,156,312,IRON)
    for y in (244,342):
        m.trim(416,y,234,428,y+10,312,IRON)
    for z in range(265,312,9):
        m.trim(530,140,z,632,158,z+3,STEEL)
    for x in (436,721):
        m.trim(x,166,0,x+16,182,180,WALL)
    m.prop('props_wasteland/controlroom_desk001a',(555,194,209),90,'prop_dynamic_override')
    m.prop('props_lab/monitor02',(530,190,226),90,'prop_dynamic_override')
    m.prop('props_c17/consolebox03a',(583,189,226),90,'prop_dynamic_override')
    m.prop('props_wasteland/controlroom_chair001a',(576,239,212),-100,'prop_dynamic_override')
    for y in (305,363,421):
        m.prop('props_wasteland/controlroom_storagecloset001a',(726,y,236),180,'prop_dynamic_override')
    m.prop('props_wasteland/controlroom_filecabinet002a',(656,528,227),-90,'prop_dynamic_override')
    m.prop('props_trainstation/clock01',(447,494,261))
    m.prop('props_c17/light_domelight02_on',(580,416,336))
    light(m,(580,416,309),COOL,180,329)
    light(m,(584,188,270),WARM,94,152)
    # Rotating exhaust impeller above the file cabinet.
    fan = []
    for i in range(4):
        a = i*math.pi/2
        blade = [(536+round(x*math.cos(a)-z*math.sin(a)),263+round(x*math.sin(a)+z*math.cos(a)))
                 for x,z in [(3,-2),(37,-9),(38,5),(3,3)]]
        m.solid([(x,532,z) for x,z in blade],[(x,539,z) for x,z in blade],STEEL,8,fan)
    m.trim(488,540,216,584,552,312,IRON)
    m.entity('func_rotating',(536,535,263),solids=fan,spawnflags=1+8+64,maxspeed=110,friction=100)
    stairs(m,792,-228,0,112,24)
    m.trim(768,156,180,928,270,192,DECK)
    rail(m,924,158,192,110,True)
    rail(m,768,267,192,156)
    for y in (166,254):
        m.trim(896,y,0,910,y+14,180,IRON)
    cage(m,769,277,286,WARM,139,0)

def yard(m):
    # Fenced switchyard, service feeders and an overhead line from the station.
    m.trim(438,-914,0,878,-506,12,WALL)
    for x in (560,760):
        m.prop('props_c17/substation_transformer01a',(x,-692,88))
        m.prop('props_c17/substation_transformer01c',(x,-854,89))
        m.trim(x-7,-542,12,x+7,-528,292,IRON)
        m.trim(x-45,-542,282,x+45,-528,291,STEEL)
        for i in (-1,0,1):
            a = x+34*i
            m.column(a,-535,4,291,302,WALL)
            cable(m,f'line{x}_{i}',(a,-535,302),(a-68,-298,394),15)
    for y in (-836,-580):
        m.prop('props_c17/fence03a',(436,y,54))
    for x in (510,766):
        m.prop('props_c17/fence03a',(x,-920,54),90)
    for x in (-675,-556,672):
        m.prop('props_pipes/gutter_448_001a',(x,-297,226))
    for x in (-530,356):
        m.prop('props_wasteland/chimneypipe01a',(x,-126,605))
    for x,y,a in [(-189,-463,16),(-194,-537,0),(-142,-488,-7),(288,-372,23),(716,-417,-13)]:
        m.prop('props_junk/wood_crate001a',(x,y,20),a,'prop_dynamic_override')
    for x,y in [(239,-384),(324,-431),(-475,-644)]:
        m.prop('props_borealis/bluebarrel001',(x,y,20),0,'prop_dynamic_override')
    for x,y in [(-267,-638),(-437,-640),(395,-670)]:
        m.prop('props_junk/trafficcone001a',(x,y,16),0,'prop_physics')
    for x in (-88,88):
        for y in range(-984,-364,80):
            m.trim(x-3,y,0,x+3,y+50,1,GOLD)
    m.prop('props_wasteland/horizontalcoolingtank04',(-590,-949,61))
    for x in (-824,900):
        m.trim(x-7,-364,0,x+7,-350,230,IRON)
        m.prop('props_c17/light_floodlight02_off',(x,-357,230),-65)


def outfall(m):
    # Slats and handrails throw fine shadows across the water.
    for x in (-64,56):
        m.trim(x,686,-16,x+8,966,0,IRON)
        rail(m,x,704,4,240,True)
    for y in range(704,944,12):
        m.trim(-68,y,0,68,y+10,4,STEEL)
    # Invisible walking surface covers the narrow gaps in the decking.
    m.trim(-65,704,-4,65,944,4,'tools/toolsplayerclip')
    for x in (-609,-392,392,609):
        m.trim(x-58,935,-96,x+58,1088,176,BRICK)
        m.trim(x-64,927,170,x+64,1088,181,WALL)
        m.prop('props_pipes/concrete_pipe001a',(x,884,-20),90)
        cage(m,x,934,110,COOL,137)
        for i in range(3):
            m.trim(x-42+i*24,930,26,x-28+i*24,935,32+i*12,GOLD)
    for x in (-896,-750,750,896):
        m.prop('props_wasteland/rockcliff01f',(x,1014,-26),x%135)
    for x in (-850,-760,765,845):
        m.prop('props_docks/dockpole02a',(x,738,-78))
    for x in (-752,80):
        rail(m,x,697,0,672)
    for x in (-924,846):
        for i in range(6):
            m.trim(x,705+i*16,-16-i*16,x+78,721+i*16,-i*16,WALL)
    # Service tunnel on the far bank.
    m.box(-554,948,176,-442,1088,194,WALL)
    m.box(-554,1074,0,-442,1088,176,IRON)
    for x in range(-544,-449,16):
        m.trim(x,1056,0,x+4,1064,176,STEEL)
    light(m,(-498,1026,108),'255 68 29',81,168)


def generate(out):
    m = Map()
    for part in (grounds,hall,crane,control,yard,outfall):
        part(m)
    cameras, aliases = [], []
    for name,p,pitch,yaw in VIEWS:
        h,a = map(math.radians,(pitch,yaw))
        eye = (p[0],p[1],p[2]+64)
        direction = (math.cos(a)*math.cos(h),math.sin(a)*math.cos(h),-math.sin(h))
        cameras.append((eye,[v+round(d*256) for v,d in zip(eye,direction)]))
        aliases.append(f'alias hydro_{name} "setpos {vec(p)}; setang {pitch} {yaw} 0"')
    m.save(out/(NAME+'.vmf'),sky='sky_day01_08',views=cameras)
    (out/'cfg').mkdir(exist_ok=True)
    (out/'cfg/rt_hydro_views.cfg').write_text('\n'.join(aliases)+'\n', encoding='ascii')


if __name__ == '__main__':
    generate(Path(sys.argv[1]))
