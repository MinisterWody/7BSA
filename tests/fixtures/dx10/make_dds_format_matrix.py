import struct,hashlib
from pathlib import Path
root=Path('/mnt/data/b7z_dx10/dds_formats'); root.mkdir(parents=True,exist_ok=True)
DDSD_CAPS=1;DDSD_HEIGHT=2;DDSD_WIDTH=4;DDSD_PITCH=8;DDSD_PIXELFORMAT=0x1000;DDSD_MIPMAPCOUNT=0x20000;DDSD_LINEARSIZE=0x80000
DDPF_FOURCC=4; DDSCAPS_TEXTURE=0x1000;DDSCAPS_COMPLEX=8;DDSCAPS_MIPMAP=0x400000
DX10=struct.unpack('<I',b'DX10')[0]
# format: bits per pixel or block bytes
formats={
 'r16g16b16a16_float':(10,64,None),
 'r10g10b10a2_unorm':(24,32,None),
 'rgba8_unorm':(28,32,None),
 'r16g16_unorm':(35,32,None),
 'r32_float':(41,32,None),
 'r16_unorm':(56,16,None),
 'r8_unorm':(61,8,None),
 'bc4_unorm':(80,None,8),
 'bc5_unorm':(83,None,16),
 'bgra8_unorm':(87,32,None),
 'bc6h_uf16':(95,None,16),
 'bc7_unorm':(98,None,16),
}
def mip_size(w,h,bpp,block):
 if block:return max(1,(w+3)//4)*max(1,(h+3)//4)*block
 return ((w*bpp+7)//8)*h
for i,(name,(fmt,bpp,block)) in enumerate(formats.items()):
 w,h,mips=256,128,9
 top=mip_size(w,h,bpp,block)
 flags=DDSD_CAPS|DDSD_HEIGHT|DDSD_WIDTH|DDSD_PIXELFORMAT|DDSD_MIPMAPCOUNT|(DDSD_LINEARSIZE if block else DDSD_PITCH)
 hdr=struct.pack('<7I11I',124,flags,h,w,top if block else ((w*bpp+7)//8),0,mips,*([0]*11))
 pf=struct.pack('<8I',32,DDPF_FOURCC,DX10,0,0,0,0,0)
 caps=struct.pack('<5I',DDSCAPS_TEXTURE|DDSCAPS_COMPLEX|DDSCAPS_MIPMAP,0,0,0,0)
 data=bytearray(b'DDS '+hdr+pf+caps+struct.pack('<5I',fmt,3,0,1,0)); assert len(data)==148
 mw,mh=w,h
 for mip in range(mips):
  n=mip_size(mw,mh,bpp,block); seed=hashlib.sha256(f'{name}:{mip}'.encode()).digest(); data += (seed*((n+31)//32))[:n]
  mw=max(1,mw//2);mh=max(1,mh//2)
 p=root/f'{fmt:03d}_{name}.dds';p.write_bytes(data);print(p.name,len(data))
