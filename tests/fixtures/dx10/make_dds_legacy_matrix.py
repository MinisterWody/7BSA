import struct,hashlib
from pathlib import Path
root=Path('/mnt/data/b7z_dx10/dds_legacy_formats'); root.mkdir(parents=True,exist_ok=True)
DDSD_CAPS=1;DDSD_HEIGHT=2;DDSD_WIDTH=4;DDSD_PITCH=8;DDSD_PIXELFORMAT=0x1000;DDSD_MIPMAPCOUNT=0x20000;DDSD_LINEARSIZE=0x80000
DDPF_ALPHAPIXELS=1;DDPF_FOURCC=4;DDPF_RGB=0x40;DDSCAPS_TEXTURE=0x1000;DDSCAPS_COMPLEX=8;DDSCAPS_MIPMAP=0x400000
specs=[
 ('dxt3',74,'fourcc',b'DXT3',None),
 ('ati1',80,'fourcc',b'ATI1',None),
 ('ati2',83,'fourcc',b'ATI2',None),
 ('rgba8',28,'rgb',None,(32,0x000000ff,0x0000ff00,0x00ff0000,0xff000000)),
 ('bgra8',87,'rgb',None,(32,0x00ff0000,0x0000ff00,0x000000ff,0xff000000)),
 ('bgrx8',88,'rgb',None,(32,0x00ff0000,0x0000ff00,0x000000ff,0)),
 ('b5g6r5',85,'rgb',None,(16,0xf800,0x07e0,0x001f,0)),
 ('b5g5r5a1',86,'rgb',None,(16,0x7c00,0x03e0,0x001f,0x8000)),
]
def block_bytes(fmt): return 8 if fmt in (71,80) else (16 if fmt in (74,77,83) else 0)
def bpp(fmt): return {28:32,87:32,88:32,85:16,86:16}[fmt]
def msize(w,h,fmt):
 bl=block_bytes(fmt)
 return ((w+3)//4)*((h+3)//4)*bl if bl else ((w*bpp(fmt)+7)//8)*h
for name,fmt,typ,cc,masks in specs:
 w,h,mips=256,128,9; top=msize(w,h,fmt); bl=block_bytes(fmt)
 flags=DDSD_CAPS|DDSD_HEIGHT|DDSD_WIDTH|DDSD_PIXELFORMAT|DDSD_MIPMAPCOUNT|(DDSD_LINEARSIZE if bl else DDSD_PITCH)
 hdr=struct.pack('<7I11I',124,flags,h,w,top if bl else ((w*bpp(fmt)+7)//8),0,mips,*([0]*11))
 if typ=='fourcc': pf=struct.pack('<8I',32,DDPF_FOURCC,struct.unpack('<I',cc)[0],0,0,0,0,0)
 else:
  bits,r,g,b,a=masks; pf=struct.pack('<8I',32,DDPF_RGB|(DDPF_ALPHAPIXELS if a else 0),0,bits,r,g,b,a)
 caps=struct.pack('<5I',DDSCAPS_TEXTURE|DDSCAPS_COMPLEX|DDSCAPS_MIPMAP,0,0,0,0)
 data=bytearray(b'DDS '+hdr+pf+caps); assert len(data)==128
 mw,mh=w,h
 for mip in range(mips):
  n=msize(mw,mh,fmt); seed=hashlib.sha256(f'{name}:{mip}'.encode()).digest(); data+=(seed*((n+31)//32))[:n]; mw=max(1,mw//2);mh=max(1,mh//2)
 p=root/f'{fmt:03d}_{name}.dds';p.write_bytes(data);print(p.name,len(data))
