import struct, os, hashlib
from pathlib import Path
root=Path('/mnt/data/b7z_dx10/dds_input')
root.mkdir(parents=True,exist_ok=True)
DDS_MAGIC=b'DDS '
DDSD_CAPS=0x1; DDSD_HEIGHT=0x2; DDSD_WIDTH=0x4; DDSD_PITCH=0x8; DDSD_PIXELFORMAT=0x1000; DDSD_MIPMAPCOUNT=0x20000; DDSD_LINEARSIZE=0x80000
DDPF_FOURCC=0x4
DDSCAPS_COMPLEX=0x8; DDSCAPS_TEXTURE=0x1000; DDSCAPS_MIPMAP=0x400000
DDSCAPS2_CUBEMAP=0x200; DDSCAPS2_ALLFACES=0xFC00
FOURCC_DX10=struct.unpack('<I',b'DX10')[0]
FOURCC_DXT1=struct.unpack('<I',b'DXT1')[0]
FOURCC_DXT5=struct.unpack('<I',b'DXT5')[0]
DXGI_BC1=71; DXGI_BC3=77; DXGI_BC7=98
D3D10_RESOURCE_DIMENSION_TEXTURE2D=3; D3D11_RESOURCE_MISC_TEXTURECUBE=0x4

def mip_size(w,h,block):
    return max(1,(w+3)//4)*max(1,(h+3)//4)*block

def make(name,w,h,mips,fmt,cube=False,dx10=False):
    block=8 if fmt==DXGI_BC1 else 16
    top=mip_size(w,h,block)
    flags=DDSD_CAPS|DDSD_HEIGHT|DDSD_WIDTH|DDSD_PIXELFORMAT|DDSD_LINEARSIZE|DDSD_MIPMAPCOUNT
    caps=DDSCAPS_TEXTURE | (DDSCAPS_COMPLEX|DDSCAPS_MIPMAP if mips>1 else 0)
    caps2=(DDSCAPS2_CUBEMAP|DDSCAPS2_ALLFACES) if cube else 0
    fourcc=FOURCC_DX10 if dx10 else (FOURCC_DXT1 if fmt==DXGI_BC1 else FOURCC_DXT5)
    # DDS_HEADER excluding magic: 124 bytes
    hdr=struct.pack('<7I11I',124,flags,h,w,top,0,mips,*([0]*11))
    pf=struct.pack('<8I',32,DDPF_FOURCC,fourcc,0,0,0,0,0)
    capsblk=struct.pack('<5I',caps,caps2,0,0,0)
    data=bytearray(DDS_MAGIC+hdr+pf+capsblk)
    assert len(data)==128
    if dx10:
        dxgi=fmt
        misc=D3D11_RESOURCE_MISC_TEXTURECUBE if cube else 0
        array=6 if cube else 1  # DDS DX10 convention for cube arrays typically arraySize=1; DirectXTex uses arraySize=6 metadata internally. For file header, cube array size is number of cubes; use 1.
        array=1
        data+=struct.pack('<5I',dxgi,D3D10_RESOURCE_DIMENSION_TEXTURE2D,misc,array,0)
    faces=6 if cube else 1
    # deterministic face-major, mip-minor payload
    for face in range(faces):
        mw,mh=w,h
        for mip in range(mips):
            sz=mip_size(mw,mh,block)
            seed=hashlib.sha256(f'{name}:{face}:{mip}'.encode()).digest()
            payload=(seed*((sz+len(seed)-1)//len(seed)))[:sz]
            data+=payload
            mw=max(1,mw//2); mh=max(1,mh//2)
    p=root/name
    p.parent.mkdir(parents=True,exist_ok=True)
    p.write_bytes(data)
    print(name,len(data),w,h,mips,fmt,'cube' if cube else '', 'dx10' if dx10 else 'legacy')

make('textures/bc1_1024.dds',1024,1024,11,DXGI_BC1,False,False)
make('textures/bc3_1024x512.dds',1024,512,11,DXGI_BC3,False,False)
make('textures/bc7_512.dds',512,512,10,DXGI_BC7,False,True)
make('textures/npot_bc1_300x180.dds',300,180,9,DXGI_BC1,False,False)
make('textures/cube_bc1_256.dds',256,256,9,DXGI_BC1,True,False)
