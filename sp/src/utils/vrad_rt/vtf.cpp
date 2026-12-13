#include "bsp.h"
#include "binary.h"

namespace bake
{
namespace
{
using U16 = uint16_t;
using U32 = uint32_t;
enum Format : U32
{
    RGBA = 0, ABGR = 1, RGB = 2, BGR = 3, I8 = 5, IA88 = 6, ARGB = 11, BGRA = 12,
    DXT1 = 13, DXT3 = 14, DXT5 = 15, BGRX = 16, DXT1Alpha = 20
};

size_t LevelBytes(U32 fmt, U32 w, U32 h)
{
    switch (fmt)
    {
    case DXT1: case DXT1Alpha: case DXT3: case DXT5:
        return size_t((w+3)/4) * ((h+3)/4) * (fmt == DXT3 || fmt == DXT5 ? 16 : 8);
    case RGBA: case ABGR: case ARGB: case BGRA: case BGRX: return size_t(w)*h*4;
    case BGR: case RGB: return size_t(w)*h*3;
    case IA88: return size_t(w)*h*2;
    case I8: return size_t(w)*h;
    default: throw std::runtime_error("Unsupported VTF format " + std::to_string(fmt));
    }
}

U32 Pack(U32 r, U32 g, U32 b, U32 a = 255)
{
    return r | (g << 8) | (b << 16) | (a << 24);
}

U32 Color565(U16 c)
{
    U32 r = c >> 11, g = (c >> 5) & 63, b = c & 31;
    return Pack((r<<3) | (r>>2), (g<<2) | (g>>4), (b<<3) | (b>>2));
}

void DecodeBlock(View block, U32 fmt, U32 w, U32 h, U32* dst, U32 stride)
{
    bool alpha = fmt == DXT3 || fmt == DXT5;
    View color = block.subspan(alpha ? 8 : 0);
    U16 a = Field<U16>(color, 0), b = Field<U16>(color, 2);
    U32 palette[4]{Color565(a), Color565(b)};
    for (U32 shift : {0, 8, 16, 24})
    {
        U32 x = (palette[0] >> shift) & 255, y = (palette[1] >> shift) & 255;
        if (a > b || alpha)
        {
            palette[2] |= ((2*x+y)/3) << shift;
            palette[3] |= ((x+2*y)/3) << shift;
        }
        else
            palette[2] |= ((x+y)/2) << shift;
    }
    U32 indices = Field<U32>(color, 4);
    uint64_t bits = Field<uint64_t>(block, 0);
    U32 alphas[8]{block[0],block[1],0,0,0,0,0,255};
    if (fmt == DXT5)
    {
        U32 n = alphas[0] > alphas[1] ? 7 : 5;
        for (U32 i = 1; i < n; ++i)
            alphas[i+1] = ((n-i)*alphas[0]+i*alphas[1])/n;
        bits >>= 16;
    }
    for (U32 y = 0; y < h; ++y)
        for (U32 x = 0; x < w; ++x)
        {
            U32 i = y*4+x, c = palette[(indices >> (2*i)) & 3];
            if (alpha)
            {
                U32 t = fmt == DXT3 ? U32((bits >> (4*i)) & 15)*17 : alphas[(bits >> (3*i)) & 7];
                c = (c & 0xffffff) | (t << 24);
            }
            dst[y*stride+x] = c;
        }
}

void DecodeLevel(View image, U32 fmt, U32 w, U32 h, U32* dst)
{
    if (fmt == DXT1 || fmt == DXT1Alpha || fmt == DXT3 || fmt == DXT5)
    {
        size_t bytes = LevelBytes(fmt, 4, 4);
        for (U32 y = 0; y < h; y += 4)
            for (U32 x = 0; x < w; x += 4)
            {
                DecodeBlock(image.first(bytes), fmt, std::min(w-x,4u), std::min(h-y,4u), dst+y*w+x, w);
                image = image.subspan(bytes);
            }
        return;
    }
    size_t stride = LevelBytes(fmt, 1, 1);
    auto p = image.data();
    for (U32 i = 0; i < w*h; ++i, p += stride)
    {
        switch (fmt)
        {
        case RGB: dst[i] = Pack(p[0],p[1],p[2]); break;
        case BGR: case BGRX: dst[i] = Pack(p[2],p[1],p[0]); break;
        case RGBA: dst[i] = Pack(p[0],p[1],p[2],p[3]); break;
        case BGRA: dst[i] = Pack(p[2],p[1],p[0],p[3]); break;
        case ABGR: dst[i] = Pack(p[3],p[2],p[1],p[0]); break;
        case ARGB: dst[i] = Pack(p[1],p[2],p[3],p[0]); break;
        case I8: case IA88: dst[i] = Pack(p[0],p[0],p[0],fmt == IA88 ? p[1] : 255); break;
        }
    }
}
}  // namespace

U32 DecodeTexture(View data, std::vector<U32>& pixels)
{
    Check(Field<U32>(data,0) == 0x00465456 && Field<U32>(data,4) == 7, "Expected PC VTF 7.x");
    U32 minor = Field<U32>(data,8), flags = Field<U32>(data,20), frames = Field<U16>(data,24);
    U32 w = Field<U16>(data,16), h = Field<U16>(data,18), fmt = Field<U32>(data,52);
    U32 levels = Field<uint8_t>(data,56);
    Check(w && h && w <= 16384 && h <= 16384 && levels && levels <= 15 && frames &&
        !(flags & 0x4000) && (minor < 2 || Field<U16>(data,63) <= 1), "Expected a 2D VTF");
    size_t start = Field<U32>(data,12);
    Check(start >= 63 && start <= data.size(), "Invalid VTF header");
    if (minor >= 3 && Field<U32>(data,68))
    {
        U32 resources = Field<U32>(data,68);
        Check(start >= 80 && resources <= (start-80)/8, "Invalid VTF directory");
        start = 0;
        for (U32 i = 0; i < resources; ++i)
            if (Field<U32>(data,80+8*i) == 0x30)
                start = Field<U32>(data,84+8*i);
        Check(start != 0, "Missing VTF high resolution image");
    }
    else if (data[61] && data[62])
        start += LevelBytes(Field<U32>(data,57),data[61],data[62]);

    // VTF stores the smallest mip first, with all frames contiguous per level.
    // The GPU address points at width, height, level count, flags, then mip offsets.
    size_t total = 4+levels, end = start;
    for (U32 level = 0; level < levels; ++level)
    {
        U32 x = std::max(1u,w>>level), y = std::max(1u,h>>level);
        total += x*y;
        end += LevelBytes(fmt,x,y)*frames;
    }
    Check(end <= data.size() && pixels.size()+total < (1ull<<30), "Truncated or oversized VTF");
    U32 base = U32(pixels.size());
    pixels.resize(base+total);
    pixels[base] = w;
    pixels[base+1] = h;
    pixels[base+2] = levels;
    pixels[base+3] = flags;
    U32 pos = base+4+levels;
    for (U32 i = levels; i > 0; --i)
    {
        U32 x = std::max(1u,w>>(i-1)), y = std::max(1u,h>>(i-1));
        size_t bytes = LevelBytes(fmt,x,y);
        pixels[base+4+i-1] = pos;
        DecodeLevel(data.subspan(start,bytes),fmt,x,y,pixels.data()+pos);
        pos += x*y;
        start += bytes*frames;
    }
    return base;
}
}  // namespace bake
