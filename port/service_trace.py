"""Trace the first save mounts, HID startup and audio request in the ARM64 guest."""
import struct

def offline_service(s,saves,transfer,h,m):
    emu,exchange,ok,magic=s["emu"],s["exchange"],s["ok"],s["magic"]
    def reply(*out,result=0,obj=0):
        exchange(h,0,14+len(out),0,0,obj,0,0,0,ok,0,result,0,*out)
    obj,cmd=m[5],m[10]
    if h==0x190:
        assert m[:3]==(6,0x8000000c,1) and m[8:13]==(magic,1,109,0,5)
        exchange(h,0,10,0,0,ok,0,0,0)
    elif h==0x115 and m[4]==2 and obj in saves:
        saves.remove(obj)
        reply()
    elif m[8:10]!=(magic,1):return False
    elif h==0x12e and obj==1 and cmd==131:
        assert m[14]==128
        transfer(m[15],bytes(128))
        reply()
    elif h==0x12e and obj==1 and cmd==1:reply(1)
    elif h==0x105 and obj==3 and cmd==20:reply(0)
    elif h==0x105 and obj==3 and cmd==26:reply()
    elif h==0x115 and obj==1 and cmd==51:
        assert not saves and m[4]==0x580001
        saves.add(3)
        reply(3,obj=1)
    elif h==0x115 and obj==3 and 3 in saves and m[0]==0x10006:
        assert m[2]==0x3010000
        path=bytes(emu.mem_read(m[3],769)).split(bytes(1))[0]
        print("Save lookup",path,cmd)
        if cmd==7 and path==b"/":reply(0)
        elif cmd==9 and path==b"/":
            saves.add(4)
            reply(4,obj=1)
        elif cmd==7 and path.startswith(b"/") and all(part not in (b"",b".",b"..") for part in path[1:].split(b"/")):
            # An empty offline mount has no child entries.
            reply(result=0x202)
        else:return False
    elif h==0x115 and obj==4 and 4 in saves and cmd==1:reply(0,0)
    else:return False
    return True


def trace_services(s, limit=2000, *, after_audio=False):
    reg,x=s["reg"],s["x"]
    parked,threads=s["parked"],s["engine_threads"]
    message,exchange=s["message"],s["exchange"]
    write,resume=s["dma_write"],s["resume"]
    ok=s["ok"]
    pc=lambda: s["emu"].reg_read(reg.UC_ARM64_REG_PC)
    word=lambda n:struct.pack("<I",n)
    order=(-1,17,16,2,4,5,3,20,19,18,23,24,6,7,8,9,14,15)
    paused=None
    if after_audio:
        events=s["service_events"]
        visits=s["yield_visits"]
        order+=(32,)
    else:
        events=s["service_events"]=[]
        visits=s["yield_visits"]=[]
    capture=s.get("account",False)
    if capture:
        if not s["fast"]:raise ValueError("--account-recomp requires --fast")
        counter=s["trace"]
        counter.prior_visits.argtypes=[s["ct"].c_uint64]
        counter.start_visits()
    def event(op,i=0):
        if capture and op=="YIELD":visits.append((len(events),pc(),counter.prior_visits(pc())))
        events.append((op,s["active"],i,pc(),x(0),x(1),x(30),len(s["ticks"])*19200))
    def transfer(addr,data):
        s["gpu_effects"].append((len(s["platform_ipc"]),addr,bytes(emu.mem_read(addr,len(data))),data))
        write(addr,data)
    def pending():
        for i in order:
            if i==s["active"] or i not in parked:continue
            ctx=parked[i]
            if ctx.reg_read(reg.UC_ARM64_REG_PC)!=0x700a575694:continue
            addr=ctx.reg_read(reg.UC_ARM64_REG_X0)
            if emu.mem_read(addr-12,1)==b"\1" and not any(emu.mem_read(addr,4)):
                return i

    def wake(i):
        s["active"]=i
        emu.context_restore(parked[i])
        s["at_svc"](28)
        assert x(2)==(0x112 if i==-1 else threads[i]["handle"])
        write(x(0),word(x(2)))
        if i==-1:resume(emu.context_save())
        else:
            emu.reg_write(reg.UC_ARM64_REG_X0,0)
            emu.emu_start(pc()+4,0,count=20000000)

    def start_worker():
        t=threads[-1]
        assert x(0)==t["handle"] and s["active"]==-1
        t["name"]=bytes(emu.mem_read(t["arg"]+0x180,32)).split(bytes(1))[0].decode("ascii")
        resume(emu.context_save())
        s["at_svc"](11)
        assert x(0)==10000000
        owner=emu.context_save()
        s["active"]=len(threads)-1
        tls=s["tlr"]+(len(threads)+2)*4096
        emu.mem_map(tls,4096)
        for bank,n in (("X",31),("Q",32)):
            for i in range(n):emu.reg_write(getattr(reg,f"UC_ARM64_REG_{bank}{i}"),0)
        emu.reg_write(reg.UC_ARM64_REG_NZCV,0)
        emu.reg_write(reg.UC_ARM64_REG_X0,t["arg"])
        emu.reg_write(reg.UC_ARM64_REG_SP,t["sp"])
        emu.reg_write(reg.UC_ARM64_REG_TPIDRRO_EL0,tls)
        emu.emu_start(t["entry"],0,count=2000000)
        parked[s["active"]]=emu.context_save()
        if pc()==0x700a575694:
            assert x(1)==x(0)+12 and x(2)==t["handle"] and emu.mem_read(x(0),4)==word(x(2))
            write(x(0),bytes(4))
        else:
            s["at_svc"](11)
            assert x(0)==16000000
        print("Started",t["name"],hex(t["handle"]))
        s["active"]=-1
        resume(owner)

    saves=set()
    def launch_media(i):
        event("START",i)
        owner=s["start_engine"]()
        s["active"]=i
        assert threads[i]["name"]==("FMediaTicker","SlateLoadingThread0")[i-32]
        s["at_svc"](28)
        assert x(1)==x(0)+4 and x(2)==threads[i]["handle"] and emu.mem_read(x(0),4)==word(x(2))
        parked[i]=emu.context_save()
        write(x(0),bytes(4))
        s["active"]=-1
        resume(owner)

    if after_audio:
        emu=s["emu"]
        s["at_svc"](13)
        assert len(threads)==33 and x(0)==0x150 and s["active"]==-1
        launch_media(32)
    idle=0
    for step in range(limit):
        s["compact_trace"]()
        emu=s["emu"]
        active=s["active"]
        if pc()==s["target"]:
            h=x(0)
            m=message(h)
            if h==0x190 and "--account-recomp" in s["sys"].argv:
                assert m[10]==109 and active==-1 and not saves and paused is None
                print("Controller checkpoint",len(events),len(s["archive_reads"]),len(s["platform_ipc"]))
                return
            archive=h==0x115 and m[0]==0x1000006
            event("READ" if archive else "IPC",len(s["archive_reads"] if archive else s["platform_ipc"]))
            if archive:s["read_archive"]()
            elif h==0x110 and m[0]==0x100006 and m[14]==100:
                exchange(h,*s["extra_reply"](h,m))
            elif h in (0x196,0x197):s["gpu_step"]()
            elif h==0x1a6:
                assert m[14]==3 and 96<=m[4]<=4096 and m[7]==4096
                def addr(i):return m[i]|((m[i+1]>>2&7)<<36)|((m[i+1]>>28)<<32)
                data=bytes(emu.mem_read(addr(5),m[4]))
                result=s["queue"].transact(m[17],data,s["gpu"])
                assert len(result)<=m[7]
                transfer(addr(5),data)
                transfer(addr(8),result)
                exchange(h,0,10,0,0,ok,0,0,0)
            elif h==0x102 and m[:4]==struct.unpack("<4I",struct.pack("<II8s",17,2,b"audren:u")):
                assert not saves and paused is None and active==-1
                print("Audio service requested",len(threads),len(s["sites"]),len(s["archive_reads"]),len(s["ipc_calls"]))
                if "--trace-audio" not in s["sys"].argv and not s.get("audio_stage"):return
                from audio_trace import setup_audio
                setup_audio(s,event,transfer)
            elif not offline_service(s,saves,transfer,h,m):raise RuntimeError(("unsupported IPC",hex(h),m[:18]))
        elif pc()==0x700a575694:
            i=pending()
            event("WAKE" if i is not None else "RESTORE",18 if active==19 and x(1)==x(0)+8 else i if i is not None else -1)
            if active==19 and x(1)==x(0)+8:
                s["switch_to"](18)
                continue
            assert x(1)==x(0)+4 and emu.mem_read(x(0),4)==word(x(2))
            parked[active]=emu.context_save()
            write(x(0),bytes(4))
            if i is not None:wake(i)
            else:
                assert paused is not None
                s["active"]=-1
                emu.context_restore(paused)
                paused=None
        elif pc()==0x700a575668:
            event("DISPLAY")
            assert x(2)==1 and emu.mem_read(x(1),4)==word(0x1a8)
            write(x(0),bytes(4))
            resume(emu.context_save(),0,0)
        elif pc()==0x700a5755e4:
            if after_audio and len(threads)==34 and x(0)==0x151:
                assert active==-1 and paused is None
                launch_media(33)
                order=order[:10]+(32,33)+order[10:-1]
                continue
            if len(threads)==(35 if after_audio else 33) and x(0)==threads[-1]["handle"]:
                assert active==-1 and paused is None and x(1)==threads[-1]["priority"]
                print("After media setup" if after_audio else "After audio setup",len(threads),len(s["sites"]),len(s["archive_reads"]),len(s["ipc_calls"]))
                return
            event("PRIORITY")
            assert any(t["handle"]==x(0) for t in threads) and x(1)<=63
            resume(emu.context_save())
        elif pc()==0x700a5755f0:
            event("CORE")
            assert x(2)==0x112 and active==-1
            emu.reg_write(reg.UC_ARM64_REG_X2,s["game"]["mask"])
            resume(emu.context_save(),value=s["game"]["core"])
        elif pc()==0x700a5755b4:
            event("START",len(threads)-1)
            if len(threads)<=29:start_worker()
            else:
                assert active==-1 and threads[-1]["mask"]==7
                owner=s["start_engine"](False)
                s["active"]=len(threads)-1
                s["at_svc"](28)
                assert x(1)==x(0)+12 and x(2)==threads[-1]["handle"] and emu.mem_read(x(0),4)==word(x(2))
                parked[s["active"]]=emu.context_save()
                write(x(0),bytes(4))
                s["active"]=-1
                resume(owner)
        elif 0x700a575000<=pc()<0x700a576000:raise RuntimeError(("unknown svc",hex(pc())))
        elif active==-1 and pending() is not None:
            event("YIELD",pending())
            paused=emu.context_save()
            parked.pop(-1,None)
            wake(pending())
        else:
            before=len(s["sites"])
            emu.emu_start(pc(),0,count=5000000)
            idle=idle+1 if len(s["sites"])==before else 0
            if after_audio and idle>=12:
                raise RuntimeError(("idle worker",active,hex(pc()),pending(),len(events)))
            continue
        idle=0
    raise RuntimeError(("service trace limit",active,hex(pc())))
