"""Check the virtual RomFS metadata against the extracted files, including large offsets."""
from pathlib import Path
from struct import unpack
from romfs import RomFS, NONE, bucket

root = Path("input/extracted/0100606026F12000/romfs")
rom = RomFS(root)
header = unpack("<10Q",rom.read(0,80))
assert header[0]==80 and header[9]==512
dh,dt,fh,ft = [rom.read(off,n) for off,n in zip(header[1:9:2],header[2:9:2])]

def lookup(parent,name,is_file):
    table,hashes = (ft,fh) if is_file else (dt,dh)
    count = len(hashes)//4
    pos = unpack(f"<{count}I",hashes)[bucket(parent,name,count)]
    seen = set()
    while pos!=NONE:
        assert pos not in seen
        seen.add(pos)
        n = 32 if is_file else 24
        row = unpack("<IIQQII" if is_file else "<6I",table[pos:pos+n])
        if row[0]==parent and table[pos+n:pos+n+row[-1]]==name:
            return pos,row
        pos = row[-2]
    raise AssertionError(name)

files = [p for p in root.rglob("*") if p.is_file()]
for path in files:
    parent = 0
    for part in path.relative_to(root).parts[:-1]:
        parent,_ = lookup(parent,part.encode(),False)
    _,entry = lookup(parent,path.name.encode(),True)
    start,size = header[9]+entry[2],entry[3]
    assert path.stat().st_size==size
    with path.open("rb") as f:
        for offset in {0,size//2,max(0,size-4096)}:
            f.seek(offset)
            assert rom.read(start+offset,min(4096,size-offset))==f.read(4096)
assert files
print("PASS: RomFS path lookup and sampled reads for",len(files),"files")

# The startup trace includes partial pages and multi-megabyte reads.
for off,n,src in rom.extents:
    if isinstance(src,Path) and src.name=="FFRS-Switch.ucas":
        start=n-0x258a30
        with src.open("rb") as f:
            f.seek(start)
            assert rom.read(off+start,n-start)==f.read()
        assert rom.read(off+start,0)==b""
        print("PASS: multi-page UCAS read above 4 GiB")
