"""Generate a small, editable Source Hammer lighting test map. No third-party packages."""
import math
from pathlib import Path
import sys

from vmf import BEAM, BLACK, BRICK, FLOOR, GRAY, Map, SKY, STEEL, TILE, WALL, WOOD

NAME = 'rt_atrium'


def shell(m):
    # The yard opens directly to the sky. All six boundaries are sealed by world brushes.
    m.box(-448,-448,-16,448,8,0,FLOOR,4)
    m.box(-448,8,-16,448,368,0,TILE,8)
    m.box(-448,368,-16,448,384,248,BRICK)
    m.box(-448,0,224,448,368,248,WALL)
    m.box(-448,-448,432,448,0,448,SKY,32)
    m.box(-448,0,248,448,16,432,SKY,32)
    m.box(-448,-464,-16,448,-448,96,BRICK)
    m.box(-448,-464,96,448,-448,448,SKY,32)
    m.trim(-448,-448,92,448,-440,100,STEEL)
    for x in (-464,448):
        m.box(x,-448,-16,x+16,0,120,WALL)
        m.box(x,-448,120,x+16,0,448,SKY,32)
        m.box(x,0,-16,x+16,368,248,BRICK)
    # Masonry facade, open side windows and a segmented arch of radius 96.
    for sign in (-1,1):
        for l,r,lo,hi in [(96,204,0,224),(340,448,0,224),(204,340,0,56),(204,340,148,224)]:
            a,b = sorted((sign*l, sign*r))
            m.box(a,0,lo,b,24,hi,BRICK)
        a,b = sorted((sign*196,sign*348))
        for h in (52,148):
            m.trim(a,-8,h,b,28,h+8,WALL,4)
        for cx in (224,256,288,320):
            m.trim(sign*cx-2,6,56,sign*cx+2,10,148,STEEL,4)
        m.trim(a+8,6,116,b-8,10,120,STEEL,4)
        a,b = sorted((sign*96,sign*112))
        m.trim(a,-10,0,b,0,96,WALL,4)
        m.trim(a-6,-14,0,b+6,0,14,STEEL,4)
        m.trim(a-6,-14,86,b+6,0,96,WALL,4)
    def arc(radius, i):
        angle = math.pi*i/12
        return round(radius*math.cos(angle)), 96+round(radius*math.sin(angle))
    for i in range(12):
        a,b = arc(96,i),arc(96,i+1)
        m.arch_piece([a,b,(b[0],224),(a[0],224)],0,24,BRICK)
        m.arch_piece([a,b,arc(112,i+1),arc(112,i)],-10,0,WALL,True)
    m.trim(-448,-12,212,448,0,224,STEEL)
    m.trim(-448,-18,238,448,0,248,WALL)
    m.trim(-42,-17,198,42,-12,244,BLACK,4)
    m.number(0,-17,205,'01',3)
    # Repeated steel ribs and exposed timber ceiling beams.
    for y in (48,144,236):
        m.trim(-448,y,208,448,y+12,224,BEAM)
        for x in (-440,428):
            m.trim(x,y,0,x+12,y+12,208,STEEL)

def gallery(m):
    # Return light is visible on the neutral sills below the five test walls.
    m.box(-324,244,164,324,368,208,STEEL)
    m.trim(-324,240,164,324,244,204,BLACK,4)
    for x in range(-320,321,128):
        m.box(x-4,252,0,x+4,368,164,WALL,4)
        m.trim(x-5,240,0,x+5,252,164,STEEL,4)
    for x,level in zip(range(-256,257,128), (10,30,50,70,90)):
        m.trim(x-60,356,0,x+60,368,164,f'dev/reflectivity_{level}',4)
        m.trim(x-60,252,0,x+60,356,16,GRAY,4)
        m.trim(x-60,248,14,x+60,252,18,STEEL,4)
        m.number(x,240,172,str(level))
        m.prop('props_c17/light_domelight02_on',(x,280,164))
        m.entity('light_spot',(x,280,148),angles='0 90 0',pitch=-42,
                 _light='255 255 255 145',_inner_cone=17,_cone=35,_exponent=1,
                 _constant_attn='0.45',_quadratic_attn='0.000055',_distance=230)
    # Colored pools with identical falloff. The back corners are screened from sunlight.
    for sign, color in [(-1,'255 135 66 275'),(1,'80 177 255 275')]:
        x=sign*372
        m.trim(x-32,68,0,x+32,232,6,WOOD,8)
        m.prop('props_c17/light_industrialbell01_on',(x,150,208))
        m.entity('light',(x,150,148),_light=color,_constant_attn='0.35',_quadratic_attn='0.000065',_distance=230)
        for height,radius in [(28,24),(36,17),(72,11)]:
            m.column(x,150,radius,6 if height==28 else (28 if height==36 else 36),height,WALL)
    # Keep the hall's fill light off the five calibration targets.
    m.entity('light_spot',(0,112,182),pitch=-90,_inner_cone=32,_cone=48,
             _light='255 236 210 96',_constant_attn='0.7',_quadratic_attn='0.00003')
    m.entity('light',(0,32,104),_light='255 189 112 72',_constant_attn='0.2',_quadratic_attn='0.00008',_distance=224)
    m.prop('props_combine/breendesk',(-408,302,0))
    m.prop('props_c17/computer01_keyboard',(-392,302,31))
    m.prop('props_lab/huladoll',(-398,330,32),-40,kind='prop_dynamic',DefaultAnim='shake')
    m.prop('props_c17/furniturechair001a',(-358,300,20),178,kind='prop_dynamic_override')


def courtyard(m):
    # A raised deck, stairs, fluted silhouettes and a comb of sharp shadows.
    m.box(-448,-272,0,-200,-48,48,WALL)
    m.trim(-448,-272,48,-200,-48,52,WOOD,8)
    for i in range(6):
        x=-200+16*i
        m.trim(x,-236,0,x+16,-124,48-i*8,WALL,4)
    for x in (-410,-224):
        for y in (-252,-68):
            m.column(x,y,18,52,66,STEEL)
            m.column(x,y,12,66,180,WALL)
            m.column(x,y,17,180,192,STEEL)
        m.trim(x-8,-296,192,x+8,-32,204,BEAM)
    for y in range(-288,-32,28):
        m.trim(-436,y,204,-192,y+10,214,BEAM,4)
    m.prop('props_trainstation/bench_indoor001a',(-384,-156,71))
    m.prop('props_junk/wood_crate001a',(-302,-91,72),15,kind='prop_dynamic_override')
    m.prop('props_junk/wood_crate001a',(-348,-92,72),-8,kind='prop_dynamic_override')
    # A pair of identical crates. One rides a looping sled.
    for x in (256,352):
        for dx in (-20,20):
            m.trim(x+dx-3,-382,0,x+dx+3,-52,4,STEEL,4)
    m.trim(322,-332,4,382,-272,10,STEEL,4)
    m.prop('props_junk/wood_crate001a',(352,-302,30),kind='prop_dynamic_override',targetname='fixed_crate')
    moving=[]
    m.box(226,-332,4,286,-272,10,STEEL,4,moving)
    m.entity('func_movelinear',(256,-302,7),solids=moving,targetname='sled',
             movedir='0 90 0',speed=46,MoveDistance=210,StartPosition=0,spawnflags=8,
             outputs={'OnFullyOpen':'sled,Close,,1,-1','OnFullyClosed':'sled,Open,,1,-1'})
    m.entity('logic_auto',outputs={'OnMapSpawn':'sled,Open,,1,-1'})
    m.prop('props_junk/wood_crate001a',(256,-302,30),kind='prop_dynamic_override',
           targetname='test_crate',parentname='sled',disableshadows=0)
    m.prop('props_borealis/bluebarrel001',(352,-136,30),kind='prop_dynamic_override',
           targetname='test_drum')
    m.prop('props_junk/trafficcone001a',(166,-275,16),kind='prop_physics')
    m.prop('props_junk/trafficcone001a',(166,-333,16),kind='prop_physics')
    # A canopy over the north end of the travel range.
    for x in (194,414):
        m.trim(x,-190,0,x+10,-180,148,STEEL,4)
    m.trim(184,-192,148,440,0,158,STEEL,4)
    m.trim(180,-196,158,444,0,164,WALL,4)
    m.prop('props_c17/light_domelight02_on',(294,-96,148))
    m.entity('light_spot',(294,-96,130),pitch=-90,_light='144 206 255 180',
             _inner_cone=19,_cone=36,_quadratic_attn=1,_distance=220)
    m.entity('light_environment',(0,-270,302),angles='0 53 0',pitch=-54,
             _light='255 237 207 238',_ambient='160 195 255 100',SunSpreadAngle=0)
    m.entity('info_player_start',(0,-368,4),angles='0 90 0')


if __name__ == '__main__':
    m = Map()
    shell(m)
    gallery(m)
    courtyard(m)
    m.save(Path(sys.argv[1]) / (NAME+'.vmf'))
