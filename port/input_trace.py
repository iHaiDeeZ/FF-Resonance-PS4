"""Trace Npad configuration against the offline service model."""
import struct

class InputSetup:
    def __init__(self):
        self.styles=0
        self.ids=()
        self.actuators=[]
        self.started=[]
        self.configured=set()

    def request(self,s,h,m,ipc,transfer):
        ok=s["ok"]
        def reply(*args):
            ipc(h,0,10+len(args),0,0,ok,0,0,0,*args)
        if h==0x1bb:
            assert m[:2]==(6,9) and m[4:7]==(s["magic"],1,0)
            self.actuators.append(m[8])
            reply()
        elif h!=0x190:return False
        elif m[:2]==(7,8) and m[6]==3:
            reply(1024)
        elif m[:2]==(6,8) and m[6]==203:
            ipc(h,0,0x8000000a,32,0x1bb,ok,0,0,0)
        elif m[:2]==(6,9) and m[6]==200:
            assert m[8] in self.actuators
            reply(1,1+((m[8]>>16)&1))
        elif m[:2]==(0x10006,0x8000000a) and m[10]==102:
            n=m[5]>>16
            addr=m[6]|((m[5]>>12&15)<<32)|((m[5]>>6&7)<<36)
            assert n in (4,36) and m[12]==1
            data=bytes(s["emu"].mem_read(addr,n))
            self.ids=struct.unpack("<"+"I"*(n//4),data)
            assert self.ids in ((0,),(*range(8),32))
            transfer(addr,data)
            reply()
        elif m[:3]==(6,0x8000000c,1) and m[14]==1:
            cmd,value=m[10],m[12]
            if cmd==100:self.styles=value
            elif cmd==66:self.started.append(value)
            elif cmd==79:self.configured.add(value)
            elif cmd!=120:return False
            reply()
        else:return False
        return True
