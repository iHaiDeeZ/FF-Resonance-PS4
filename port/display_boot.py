"""Bounded Switch BufferQueue producer model for the offline ARM64 trace."""
import struct

def words(*values):
    return struct.pack("<"+"I"*len(values),*values)

TOKEN="android.gui.IGraphicBufferProducer"

def pack_parcel(data):
    return words(len(data),16,0,16+len(data))+data

def unpack_request(parcel):
    if len(parcel)<96 or parcel[:16]!=words(len(parcel)-16,16,0,len(parcel)):
        raise ValueError("invalid parcel bounds")
    if parcel[20:96]!=words(len(TOKEN))+TOKEN.encode("utf-16-le")+bytes(4):
        raise ValueError("unexpected interface")
    return parcel[96:]

class BufferQueue:
    def __init__(self):
        self.buffers={}
        self.frames=[]
        self.next_slot=0
        self.acquired=None
        self.connected=False
        self.size=(1280,720)

    def transact(self,cmd,parcel,gpu):
        data=unpack_request(parcel)
        if len(data)<4 or len(data)%4: raise ValueError("invalid producer arguments")
        args=struct.unpack("<"+"I"*(len(data)//4),data)
        slot=args[0]
        if cmd==10 and args==(0,1,0) and not self.connected:
            self.connected=True
            result=words(1280,720,0,0,0)
        elif not self.connected:
            raise ValueError("producer disconnected")
        elif cmd==9 and args==(2,):
            result=words(1,0)
        elif cmd==14 and args==(slot,0) and slot in self.buffers:
            del self.buffers[slot]
            if self.acquired==slot:self.acquired=None
            result=words(0)
        elif cmd==11 and args==(1,) and not self.buffers and self.acquired is None:
            self.connected=False
            self.next_slot=0
            result=words(0)
        elif cmd==14 and len(data)==380 and slot in (0,1) and slot not in self.buffers:
            w,h=args[5:7]
            if (w,h) not in ((1280,720),(1920,1080)) or args[1:9]!=(1,364,0,0x47424652,w,h,w,1):
                raise ValueError("unexpected graphic buffer")
            handle=args[15]
            if handle not in gpu.objects or gpu.objects[handle][0]!=w*4*((h+127)&~127):
                raise ValueError("unknown frame allocation")
            if any(h==handle for h,_ in self.buffers.values()): raise ValueError("duplicate allocation")
            if self.buffers and (w,h)!=self.size:raise ValueError("mixed frame dimensions")
            self.size=(w,h)
            self.buffers[slot]=(handle,data[4:])
            result=words(0)
        elif cmd==3 and args==(1,*self.size,0,0x300) and self.acquired is None:
            if self.next_slot not in self.buffers: raise ValueError("slot missing")
            self.acquired=self.next_slot
            # A present but empty NvMultiFence, with four invalid syncpoint IDs.
            result=words(self.acquired,1,36,0,0,*([0xffffffff,0]*4),0)
        elif cmd==1 and args==(self.acquired,):
            result=self.buffers[slot][1]+words(0)
        elif cmd==7 and len(data)==96 and slot==self.acquired and args[1:3]==(84,0):
            if args[15:17]!=(1,1) or args[17]>gpu.fence: raise ValueError("unsignaled frame")
            handle,_=self.buffers[slot]
            size,addr=gpu.objects[handle]
            self.frames.append((slot,addr,size,args[17]))
            self.acquired=None
            self.next_slot=slot^1
            result=words(*self.size,0,0,0)
        else:
            raise NotImplementedError((cmd,args[:6]))
        return pack_parcel(result)
