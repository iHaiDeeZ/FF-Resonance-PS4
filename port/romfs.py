"""Index the supplied tree and retain only pages requested by the startup trace."""
import struct
from pathlib import Path

NONE = 0xffffffff
PAGE = 4096

def bucket(parent, name, count):
    key = parent ^ 123456789
    for byte in name:
        key = (((key >> 5) | (key << 27)) & NONE) ^ byte
    return key % count

class RomFS:
    def __init__(self, root):
        self.root = root
        self.extents = []
        self.pages = {}
        self.reads = []
        dirs, files = bytearray(), bytearray()
        dh, fh = [NONE]*17, [NONE]*31
        self.end = 512

        def add_dir(path, parent, sibling):
            name = b"" if path == root else path.name.encode()
            pos = len(dirs)
            slot = bucket(parent, name, len(dh))
            dirs.extend(struct.pack("<6I",parent,sibling,NONE,NONE,dh[slot],len(name)))
            dirs.extend(name)
            dirs.extend(bytes(-len(dirs)%4))
            dh[slot] = pos
            child = first = NONE
            for item in sorted(path.iterdir(), reverse=True, key=lambda p:p.name):
                if item.is_symlink() or not item.resolve().is_relative_to(root.resolve()):
                    raise ValueError(item)
                if item.is_dir():
                    child = add_dir(item,pos,child)
                    continue
                if not item.is_file():
                    raise ValueError(item)
                name = item.name.encode()
                size = item.stat().st_size
                self.end += -self.end%16
                slot = bucket(pos, name, len(fh))
                old, first = first, len(files)
                files.extend(struct.pack("<IIQQII",pos,old,self.end-512,size,fh[slot],len(name)))
                fh[slot] = first
                files.extend(name)
                files.extend(bytes(-len(files)%4))
                self.extents.append((self.end,size,item))
                self.end += size
            struct.pack_into("<II",dirs,pos+8,child,first)
            return pos

        add_dir(root,0,NONE)
        self.end += -self.end%16
        header = [80]
        for section in (struct.pack("<17I",*dh),dirs,struct.pack("<31I",*fh),files):
            header.extend([self.end,len(section)])
            self.extents.append((self.end,len(section),bytes(section)))
            self.end += len(section)
        self.extents.insert(0,(0,80,struct.pack("<10Q",*header,512)))

    def _load_pages(self, start, end):
        """Read a contiguous run once per source extent, including boundary pages."""
        buf = bytearray(end-start)
        for off,n,src in self.extents:
            lo,hi = max(start,off),min(end,off+n)
            if lo>=hi: continue
            if isinstance(src,Path):
                with src.open("rb") as f:
                    f.seek(lo-off)
                    part = f.read(hi-lo)
            else:
                part = src[lo-off:hi-off]
            if len(part)!=hi-lo: raise IOError(src)
            buf[lo-start:hi-start] = part
        for base in range(start,end,PAGE):
            self.pages[base] = bytes(buf[base-start:base-start+PAGE])

    def page(self, base):
        if base not in self.pages:
            self._load_pages(base,base+PAGE)
        return self.pages[base]

    def read(self, offset, size):
        if offset<0 or size<0 or offset+size>self.end: raise ValueError((offset,size))
        self.reads.append((offset,size))
        data = bytearray()
        end = (offset+size+PAGE-1) & -PAGE
        while size:
            base = offset & -PAGE
            if base not in self.pages:
                stop=base+PAGE
                while stop<end and stop-base<8*1024*1024 and stop not in self.pages:
                    stop+=PAGE
                self._load_pages(base,stop)
            take = min(size,base+PAGE-offset)
            data.extend(self.pages[base][offset-base:offset-base+take])
            offset += take
            size -= take
        return bytes(data)
