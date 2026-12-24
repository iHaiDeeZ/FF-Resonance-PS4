"""Model observed NVN driver startup calls. No host GPU commands are submitted."""
import struct

IN, OK = 0x49434653, 0x4f434653
# Guest Maxwell ABI fields follow switchbrew/libnx nx/include/switch/nvidia/ioctl.h.
CHIP = struct.pack("<4I2Q12IQ14I2Q", 0x120,11,0xa1,1,0x40000,0,
    2,32,0x20000,0x20000,27,0x30000,1,0x503,0x503,128,40,0,0x55,
    0x902d,0xb197,0xb1c0,0xb06f,0xa140,0xb0b5,1,0,2,1,0,1,0x21d70,0,0x6230326d67,0)
PATHS = (b"/dev/nvhost-ctrl-gpu",b"/dev/nvhost-as-gpu",b"/dev/nvmap",b"/dev/nvhost-gpu")

class GpuBoot:
    def __init__(self):
        self.devices=[]
        self.objects={}
        self.mappings=[]
        self.mapping_history=[]
        self.reserved=[]
        self.next_va={}
        self.events=[]

    def alloc(self,page,n,alignment):
        lo,hi=self.next_va[page]
        assert alignment>=page and not alignment&(alignment-1)
        start=(lo+alignment-1)&-alignment
        assert 0<n<=hi-start
        self.next_va[page]=((start+n+page-1)&-page,hi)
        return start

    def dispatch(self,m,read,ticks):
        effects=[]
        def emit(a,b):
            effects.append((a,read(a,len(b)),bytes(b)))
        def reply(value=0):
            return (0,11,0,0,OK,0,0,0,value),effects
        if m[:2]==(0x100006,8):
            assert m[8:11]==(IN,1,0) and 0<m[2]<=64
            a=m[3]|((m[4]>>2&7)<<36)|((m[4]>>28)<<32)
            name=read(a,m[2])
            assert name==PATHS[len(self.devices)]
            self.devices.append(name.decode())
            emit(a,name)
            return (0,12,0,0,OK,0,0,0,len(self.devices)+2,0),effects
        if m[:2]==(7,8) and m[4:7]==(IN,1,3):
            return reply(1024)
        if m[:2]==(6,10) and m[4:7]==(IN,1,4):
            assert m[8:10] in ((3,2),(6,3))
            self.events.append(m[8:10])
            return (0,0x8000000b,2,0x197+len(self.events),OK,0,0,0,0),effects
        wide=m[0]==0x2110006
        assert (wide and m[1]==0x100b) or m[:2]==(0x1110006,0xc0b)
        k=16 if wide else 12
        assert m[k:k+3]==(IN,1,12 if wide else 1)
        fd,cmd=m[k+4:k+6]
        assert 3<=fd<3+len(self.devices)
        address=m[3]|((m[4]>>2&7)<<36)|((m[4]>>28)<<32)
        size=(cmd>>16)&0x3fff
        assert 0<size<=256 and (m[2]>>16)==(size if cmd&0x40000000 else 0)
        out=24 if wide else 21
        assert m[out]==address and m[out+1]>>16==(size if cmd&0x80000000 else 0)
        data=bytearray(read(address,size))
        def extra(b):
            assert wide and m[27]>>16==len(b)
            emit(m[26]|((m[27]&0xffff)<<32),b)
        if fd==3:
            if cmd==0xc0b04705:
                assert data[:8]==struct.pack("<Q",160)
                data[16:]=CHIP
                extra(CHIP)
            elif cmd==0xc0184706:
                assert data[:4]==struct.pack("<I",4)
                data[16:20]=struct.pack("<I",3)
                extra(data[16:20])
            elif cmd==0xc0084713:
                extra(bytes(4))
            elif cmd==0x80044701:
                data[:]=struct.pack("<I",0x10200)
            elif cmd==0x80284702:
                data[:]=struct.pack("<10I",32,32,1024,2048,32,32,192,32,64,16)
            elif cmd==0x402c4703:
                self.zbc=getattr(self,"zbc",[])
                self.zbc.append(struct.unpack("<11I",data))
            elif cmd==0x80084714:
                data[:]=struct.pack("<II",7,0)
            elif cmd==0xc010471c:
                data[:]=struct.pack("<QQ",ticks*1000000,0)
            else: raise ValueError(hex(cmd))
        elif fd==4:
            if cmd==0x40044101:
                self.channel,=struct.unpack("<I",data)
                assert self.channel==6 and len(self.devices)==4
            elif cmd==0x40284109:
                flags,_,big,_,lo,hi,split=struct.unpack("<4I3Q",data)
                assert flags==1 and big==65536 and 0<lo<split<hi<=1<<40
                self.next_va={4096:(lo,split),big:(split,hi)}
                self.regions=b"".join(struct.pack("<QIIQ",a,p,0,(z-a)//p)
                                      for p,(a,z) in self.next_va.items())
            elif cmd==0xc0404108:
                if wide: extra(self.regions)
                else: data[:]=struct.pack("<QQ",0,len(self.regions))+self.regions
            elif cmd==0xc0184102:
                n,page,flags,_,align=struct.unpack("<4IQ",data)
                assert not flags
                start=self.alloc(page,n*page,align)
                self.reserved.append((start,start+n*page))
                struct.pack_into("<Q",data,16,start)
            elif cmd==0xc0084105:
                start,=struct.unpack("<Q",data)
                mapping=next((r for r in self.mappings if r[0]==start),None)
                if mapping is None: raise ValueError(("unmapped GPU address",hex(start)))
                self.mappings.remove(mapping)
                if hasattr(self,"kind_ranges"):
                    self.kind_ranges=[r for r in self.kind_ranges if not start<=r[0]<start+mapping[1]]
            elif cmd==0xc0284106:
                flags,kind,h,page,off,n,start=struct.unpack("<4I3Q",data)
                if flags==0x101 and h==0:
                    assert n and any(a<=start and start+n<=a+l for a,l,_,_ in self.mappings)
                    self.kind_ranges=getattr(self,"kind_ranges",[])
                    self.kind_ranges.append((start,n,kind))
                    emit(address,bytes(data))
                    return reply()
                length,base=self.objects[h]
                n=n or length
                assert page in self.next_va and base and off<length and flags in (0,4,5)
                assert off+n<=((length+page-1)&-page)
                if flags&1:
                    assert any(a<=start and start+n<=z for a,z in self.reserved)
                else:
                    assert not start
                    start=self.alloc(page,n,page)
                    struct.pack_into("<Q",data,32,start)
                assert all(start+n<=a or a+l<=start for a,l,_,_ in self.mappings)
                self.mappings.append((start,min(n,length-off),base+off,kind))
                self.mapping_history.append(self.mappings[-1])
            else: raise ValueError(hex(cmd))
        elif fd==5:
            h,=struct.unpack_from("<I",data)
            if cmd==0xc0080101:
                assert h>0
                handle=getattr(self,'next_handle',4*(max(self.objects,default=0)//4+1))
                self.next_handle=handle+4
                self.objects[handle]=(h,0)
                struct.pack_into("<I",data,4,handle)
            elif cmd==0xc008010e:
                handle,=struct.unpack_from("<I",data,4)
                if handle not in self.objects: raise ValueError(("unknown GPU handle",handle))
                struct.pack_into("<I",data,0,handle)
            elif cmd==0xc0180105:
                length,base=self.objects[h]
                if any(base<=guest<base+length for _,_,guest,_ in self.mappings):
                    raise ValueError(("GPU object still mapped",h))
                self.next_handle=getattr(self,'next_handle',max(self.objects)+4)
                del self.objects[h]
                struct.pack_into("<QII",data,8,0,length,0)
            elif cmd==0xc0200104:
                obj_size,old=self.objects[h]
                base,=struct.unpack_from("<Q",data,24)
                assert not old and base and not (base&4095)
                read(base,1)
                read(base+obj_size-1,1)
                self.objects[h]=(obj_size,base)
            elif cmd==0xc00c0109:
                assert data[4:8]==struct.pack("<I",1)
                struct.pack_into("<I",data,8,self.objects[h][0])
            else: raise ValueError(hex(cmd))
        elif fd==6 and self.channel==6:
            if cmd==0x40044801:
                assert struct.unpack("<I",data)==(5,)
            elif cmd==0xc020481a:
                self.fifo_entries,flags=struct.unpack_from("<II",data)
                assert self.fifo_entries==16384 and flags==1
                struct.pack_into("<II",data,12,1,0)
            elif cmd==0xc0104809:
                assert struct.unpack_from("<I",data)[0]==0xb197
                struct.pack_into("<Q",data,8,1)
            elif cmd==0xc018480c:
                off,n,h=struct.unpack("<3Q",data)
                assert off+n<=self.objects[h][0]
                self.notifier=self.objects[h][1]+off
            elif cmd==0x40084714:
                self.user_data,=struct.unpack("<Q",data)
            elif cmd==0x40044803:
                self.timeout,=struct.unpack("<I",data)
            elif cmd==0xc010480b:
                self.zcull,mode,_=struct.unpack("<QII",data)
                assert mode==2 and any(a<=self.zcull<a+l for a,l,_,_ in self.mappings)
            elif cmd==0xc004481d:
                self.timeslice,=struct.unpack("<I",data)
            else: raise ValueError(hex(cmd))
        else: raise ValueError((fd,hex(cmd)))
        assert len(data)==size
        emit(address,bytes(data))
        return reply()

    def translate(self,va,n):
        for a,length,guest,_ in self.mappings:
            if n and a<=va and va+n<=a+length:
                return guest+va-a
        raise ValueError(("GPU range",hex(va),n))

    def copy_linear_to_block(self,read,write):
        r=self.regs
        get=lambda i:r[4,i]
        if get(0xc0)==0x186:
            length=get(0x106)
            if not 0<length<=0x1000000:raise ValueError("DMA copy length")
            src=self.translate((get(0x100)<<32)|get(0x101),length)
            dst=self.translate((get(0x102)<<32)|get(0x103),length)
            write(dst,bytes(read(src,length)))
            self.linear_copies=getattr(self,"linear_copies",0)+1
            self.linear_bytes=getattr(self,"linear_bytes",0)+length
            return
        if get(0xc0)==0x586:
            # One pitch-linear row remapped to 32-bit constant A.
            if get(0x1c2)!=0x34444:raise NotImplementedError("DMA remap components")
            length=get(0x106)*4
            if not 0<length<=0x1000000:raise ValueError("DMA fill length")
            dst=self.translate((get(0x102)<<32)|get(0x103),length)
            write(dst,struct.pack("<I",get(0x1c0))*(length//4))
            self.fills=getattr(self,"fills",0)+1
            self.fill_bytes=getattr(self,"fill_bytes",0)+length
            return
        assert get(0xc0)==0x286
        w,h=get(0x106),get(0x107)
        pitch=get(0x104)
        tile=get(0x1c3)
        width,height=get(0x1c4),get(0x1c5)
        assert not get(0x1c7) and not get(0x1c8)
        assert 0<w<=pitch and w<=width and 0<h<=height and width%64==0
        assert pitch*h<=0x1000000 and tile&15==0
        src=get(0x100)<<32|get(0x101)
        dst=get(0x102)<<32|get(0x103)
        flat=read(self.translate(src,pitch*h),pitch*h)
        bh=1<<(tile>>4&15)
        bd=1<<(tile>>8&15)
        assert bh<=32 and bd<=32
        for y in range(h):
            for x in range(0,w,16):
                n=min(w-x,16)
                off=block_offset(x,y,width,bh,bd)
                write(self.translate(dst+off,n),flat[y*pitch+x:y*pitch+x+n])
        self.copies=getattr(self,"copies",0)+1
        self.copy_bytes=getattr(self,"copy_bytes",0)+w*h

    def clear_color(self,commands,write):
        # Observed NVN target macro followed by NVB197_CLEAR_SURFACE.
        if len(commands)<8: raise ValueError("missing color target")
        setup=commands[-8:]
        if [(ch,m) for ch,m,v in setup]!=[(0,m) for m in (0xe1e,0xe1f,0xe1f,0xe1f,0xe1f,0x3fd,0x3fe,0x674)]:
            raise NotImplementedError("unknown clear setup")
        top,low,w,h,layout,right,bottom,mask=(v for _,_,v in setup)
        if (layout,mask)!=(0xd5000040,0x3c) or (right,bottom)!=(w<<16,h<<16):
            raise NotImplementedError("partial surface clear")
        # Endpoint colors are identical for linear and sRGB conversion.
        values=[self.regs[0,i] for i in range(0x360,0x364)]
        if any(v not in (0,0x80000000,0x3f800000) for v in values):
            raise NotImplementedError("fractional or unsupported clear color")
        pixel=bytes(255 if v==0x3f800000 else 0 for v in values)
        if (w,h) not in ((1280,720),(1920,1080)) or write is None:
            raise NotImplementedError("unsupported color target")
        va=top<<32|low
        base=self.translate(va,w*4*((h+127)&~127))
        # Each 16-GOB block spans 128 rows. Leave the bottom padding intact.
        full=h&~127
        write(base,pixel*(w*full))
        for col in range(0,w*4,64):
            write(base+block_offset(col,full,w*4,16,1),pixel*((h-full)*16))
        self.clears=getattr(self,"clears",[])+[(va,base,w,h)]

    def submit(self,m,read,write=None,ticks=0):
        assert m[:3]==(0x1220006,0xc0b,0x180000) and m[16:19]==(IN,1,11)
        assert m[20:22]==(6,0xc018481b) and m[25:28]==(24,m[3],0x180000)
        a=m[3]
        header=read(a,24)
        _,count,flags,_,inc=struct.unpack("<Q4I",header)
        assert 0<count<=self.fifo_entries and count*8==m[4]>>16
        addr=m[5]|((m[4]>>12&15)<<32)|((m[4]>>6&7)<<36)
        entries=read(addr,count*8)
        effects=[(addr,entries,entries)]
        self.regs=getattr(self,"regs",{})
        self.count=getattr(self,"count",0)
        self.buffers=getattr(self,"buffers",[])
        pending=[]
        commands=[]
        for desc, in struct.iter_unpack("<Q",entries):
            va=desc&0xfffffffffc
            length=(desc>>42)&0x1fffff
            buf=read(self.translate(va,length*4),length*4)
            self.buffers.append((va,buf))
            for ch,method,v in decode(buf,pending):
                commands.append((ch,method,v))
                self.regs[ch,method]=v
                self.count+=1
                if ch==4 and method==0xc0:
                    self.copy_linear_to_block(read,write)
                if ch==0 and method==0x6c3:
                    if v==0xf002:
                        ptr=self.translate((self.regs[0,0x6c0]<<32)|self.regs[0,0x6c1],16)
                        effects.append((ptr,read(ptr,16),struct.pack("<QQ",0,ticks*1000000)))
                        continue
                    assert v==0x1000f010
                    ptr=self.translate((self.regs[0,0x6c0]<<32)|self.regs[0,0x6c1],4)
                    effects.append((ptr,read(ptr,4),struct.pack("<I",self.regs[0,0x6c2])))
                if ch==0 and method==0x674:
                    self.clear_color(commands,write)
                if ch==0 and method in (0x585,0x586,0x35d,0x35e):
                    raise NotImplementedError(("draw or clear",hex(method)))
        if pending:raise ValueError("incomplete submission")
        assert flags==0x104
        self.fence=getattr(self,"fence",0)+inc
        effects.append((a,header,header[:16]+struct.pack("<II",1,self.fence)))
        return (0,11,0,0,OK,0,0,0,0),effects

def block_offset(x,y,width,bh,bd):
    # One 64-byte by 8-row group occupies 512 bytes. x is in bytes.
    block=(y//(8*bh)*(width//64)+x//64)*bh*bd
    local=(x&32)*8+(y&6)*32+(x&16)*2+(y&1)*16+(x&15)
    return (block+y//8%bh)*512+local

def decode(buf,pending=None):
    """A method header and its arguments can occupy separate FIFO entries."""
    state=[] if pending is None else pending
    for (w,) in struct.iter_unpack("<I",buf):
        if state:
            mode,method,ch,count,j=state
            offset=j if mode==1 else min(1,j) if mode==5 else 0
            if j+1==count:state.clear()
            else:state[4]+=1
            yield ch,method+offset,w
        elif w:
            mode,method,ch,count=w>>29,w&8191,w>>13&7,w>>16&8191
            if mode==4:yield ch,method,count
            elif mode not in (1,3,5):raise ValueError(("invalid GPU packet",hex(w)))
            elif count:state.extend((mode,method,ch,count,0))
    if pending is None and state:raise ValueError("incomplete GPU packet")
