#!/usr/bin/env python3
"""Independent synthetic reader fixtures; not a production BSA writer."""
import hashlib, json, random, struct, zlib
from pathlib import Path
import lz4.frame
from make_bsa_corpus import bsa_hash
OUT=Path(__file__).resolve().parent/'step3'
OUT.mkdir(exist_ok=True)
manifest={}
def emit(name, version, folder, items, *, embed=False, default=False, extra=0, pad=0):
    # items: (filename, raw payload, already-encoded stored body or None, toggle)
    fb=folder.encode('latin1')+b'\0'
    names=b''.join(n.encode('latin1')+b'\0' for n,_,_,_ in items)
    header=36+pad
    folder_block=header+(24 if version==105 else 16)
    start=folder_block+1+len(fb)+16*len(items)+len(names)
    out=bytearray(struct.pack('<4s8I',b'BSA\0',version,header,3+4*default+256*embed+extra,1,len(items),len(fb),len(names),0)+b'\0'*pad)
    off=folder_block+len(names)
    out+=struct.pack('<QIIQ' if version==105 else '<QII',bsa_hash(folder,True),len(items),0,off) if version==105 else struct.pack('<QII',bsa_hash(folder,True),len(items),off)
    out+=bytes([len(fb)])+fb
    bodies=[]; entries=[]
    for n,data,encoded,toggle in items:
        body=data if encoded is None else struct.pack('<I',len(data))+encoded
        if embed:
            path=(folder+'\\'+n if folder else n).encode('latin1')
            body=bytes([len(path)])+path+body
        out+=struct.pack('<QII',bsa_hash(n,False),len(body)|(0x40000000 if toggle else 0),start)
        start+=len(body); bodies.append(body)
        entries.append(dict(path=(folder+'/' if folder else '')+n,size=len(data),sha256=hashlib.sha256(data).hexdigest()))
    out+=names
    for body in bodies: out+=body
    p=OUT/name;p.write_bytes(out)
    manifest[name]=dict(sha256=hashlib.sha256(out).hexdigest(),entries=entries) if len(items)<100000 else dict(sha256=hashlib.sha256(out).hexdigest(),count=len(items),entry_rule='misc/f%06d.dat: uint32 little-endian index')
for v in (103,104,105):
    data=b'ABCD'*97+b'END'
    enc=zlib.compress(data) if v<105 else lz4.frame.compress(data,block_checksum=True,content_checksum=True)
    emit(f'fuzz{v}.bsa',v,'misc',[('compressed.bin',data,enc,False),('raw.bin',b'12345',None,True)],default=True,embed=v>=104,pad=8)
    emit(f'root{v}.bsa',v,'',[('root.dat',b'root bytes',None,False)])
rng=random.Random(301)
# Boundary lengths and every optional checksum/content-size combination.
items=[]
for i in range(32):
    data=rng.randbytes([0,1,3,4,15,16,17,31,65537,131091][i%10]) if i%2 else (b'ABCDE'*28000)[:[0,1,3,4,15,16,17,31,65537,131091][i%10]]
    frame=lz4.frame.compress(data,block_size=lz4.frame.BLOCKSIZE_MAX64KB,block_linked=bool(i&8),block_checksum=bool(i&1),content_checksum=bool(i&2),store_size=bool(i&4))
    items.append((f'case{i:02}.bin',data,frame,False))
emit('lz4_matrix.bsa',105,'misc',items,default=True)
# Large synthetic compressed members; same repeated pattern, no large archive on disk.
data=b'0123456789ABCDEF'*(128*1024*1024//16)
for v in (104,105):
    enc=zlib.compress(data,1) if v==104 else lz4.frame.compress(data,block_size=lz4.frame.BLOCKSIZE_MAX4MB,block_checksum=True,content_checksum=True)
    emit(f'large{v}.bsa',v,'misc',[('large.bin',data,enc,False)],default=True)
# 100k entries, small payloads. Stress file count, metadata and listing/extraction.
emit('many105.bsa',105,'misc',[(f'f{i:06}.dat',struct.pack('<I',i),None,False) for i in range(100000)])
(OUT/'manifest.json').write_text(json.dumps(manifest,indent=2)+'\n')
print('generated',len(manifest),'archives')
