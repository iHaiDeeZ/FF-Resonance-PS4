"""Trace asynchronous archive loading, logger retirement and stereo output setup."""
import struct

def trace_stream(s,*,pool=False,inputs=False,bulk=False):
    reg,x=s["reg"],s["x"]
    threads,parked=s["engine_threads"],s["parked"]
    svc,resume,write=s["at_svc"],s["resume"],s["dma_write"]
    msg,ok=s["message"],s["ok"]
    pc=lambda:s["emu"].reg_read(reg.UC_ARM64_REG_PC)
    word=lambda n:struct.pack("<I",n)
    def event(op,i=0):
        s["service_events"].append((op,s["active"],i,pc(),x(0),x(1),x(30),19200*len(s["ticks"])))
    def park():
        svc(28)
        assert x(1)-x(0) in (4,8) and emu.mem_read(x(0),4)==word(x(2))
        parked[s["active"]]=emu.context_save()
        if x(1)==x(0)+8:write(x(1),word(1))
        write(x(0),bytes(4))
    def wake(i):
        s["active"]=i
        emu.context_restore(parked[i])
        svc(28)
        assert x(2)==(0x112 if i==-1 else threads[i]["handle"]) and not any(emu.mem_read(x(0),4))
        write(x(0),word(x(2)))
        if x(1)==x(0)+8:write(x(1),bytes(4))
        resume(emu.context_save())
    def ready():
        for i in (17,16,2,4,5,3,20,19,18,32,33,34,23,24,6,7,8,9,14,15,36,37,38,39,40,41,-1):
            if i==s["active"] or i not in parked:continue
            t=parked[i]
            if t.reg_read(reg.UC_ARM64_REG_PC)!=0x700a575694:continue
            a=t.reg_read(reg.UC_ARM64_REG_X0)
            if emu.mem_read(a-12,1)==bytes([1]) and not any(emu.mem_read(a,4)):return i
        raise RuntimeError(("no ready worker",s["active"],hex(pc())))
    def ipc(h,*r):
        event("IPC",len(s["platform_ipc"]))
        s["exchange"](h,*r)
    def transfer(addr,data):
        s["gpu_effects"].append((len(s["platform_ipc"]),addr,bytes(emu.mem_read(addr,len(data))),data))
        write(addr,data)
    def join_thread(i):
        h=threads[i]["handle"]
        event("JOIN",i)
        def wait():
            svc(24)
            assert x(2)==1 and emu.mem_read(x(1),4)==word(h)
            write(x(0),bytes(4))
            resume(emu.context_save(),0,0)
        joiner=emu.context_save()
        s["active"]=i
        emu.context_restore(parked.pop(i))
        svc(28)
        assert x(2)==h and emu.mem_read(x(0)-(4 if i==13 else 12),1)==bytes([1])
        write(x(0),word(x(2)))
        resume(emu.context_save())
        svc(10)
        s["active"]=-1
        emu.context_restore(joiner)
        wait()
        svc(5)
        t=threads[i]
        a,b,n=x(0),x(1),x(2)
        assert (a,b,n)==(t["dst"],t["src"],t["length"])
        emu.mem_protect(b,n,3)
        write(b,bytes(emu.mem_read(a,n)))
        emu.mem_unmap(a,n)
        s["changed"].difference_update(range(a,a+n,4096))
        t["exited"]=True
        resume(emu.context_save())
        wait()
        wait()
        assert s["closed"][-1]==h
        print("Unmapped stack",t["name"],hex(a))
    def load():
        nonlocal emu
        for _ in range(50000 if bulk else 1500):
            s["compact_trace"]()
            emu=s["emu"]
            if pc()==0x700a575694:
                i=ready()
                event("WAIT" if x(1)==x(0)+8 else "WAKE",i)
                park()
                wake(i)
            elif pc()==0x700a57569c:
                if s["active"]==18:
                    j,=[i for i in (19,20) if parked[i].reg_read(reg.UC_ARM64_REG_X1)==x(0)]
                else:j=20 if s["active"] in (-1,36) else -1
                assert s["active"] in (-1,18,20,34,36) and x(1)==1 and parked[j].reg_read(reg.UC_ARM64_REG_X1)==x(0)
                event("SIGNAL",j)
                write(x(0),bytes(4))
                resume(emu.context_save())
                while not 0x700a575000<=pc()<0x700a576000:
                    emu.emu_start(pc(),0,count=5000000)
                park()
                wake(j)
            elif bulk and pc()==0x700a575668 and s["active"]==19:
                assert x(2)==1 and emu.mem_read(x(1),4)==word(0x1a8)
                event("DISPLAY")
                write(x(0),bytes(4))
                resume(emu.context_save(),0,0)
            elif bulk and pc()==s["target"] and x(0)==0x1a6:
                m=msg(x(0))
                assert m[14]==3 and 96<=m[4]<=4096 and m[7]==4096
                def addr(i):return m[i]|((m[i+1]>>2&7)<<36)|((m[i+1]>>28)<<32)
                data=bytes(emu.mem_read(addr(5),m[4]))
                result=s["queue"].transact(m[17],data,s["gpu"])
                assert len(result)<=m[7]
                transfer(addr(5),data)
                transfer(addr(8),result)
                ipc(0x1a6,0,10,0,0,ok,0,0,0)
            elif bulk and pc()==0x700a575734:
                from physical import release
                svc(45)
                a,n=x(0),x(1)
                event("UNMAP")
                release(s["physical"],a,n)
                emu.mem_unmap(a,n)
                s["changed"].difference_update(range(a,a+n,4096))
                s["trace"].forget_writes()
                resume(emu.context_save())
            elif pool and pc()==s["target"] and x(0) in (0x196,0x197):
                event("IPC",len(s["platform_ipc"]))
                s["gpu_step"]()
            elif inputs and pc()==s["target"] and not (x(0)==0x115 and msg(x(0))[0]==0x1000006):
                h=x(0)
                m=msg(h)
                if h in (0x190,0x1bb):
                    if m[10]==79 and not bulk:return
                    if not pad.request(s,h,m,ipc,transfer):return
                elif h==0x105 and m[5]==5 and m[10] in (66,6):
                    event("IPC",len(s["platform_ipc"]))
                    s["domain_call"](5,m[10],0 if m[10]==66 else None,1 if m[10]==6 else None)
                else:
                    event("IPC",len(s["platform_ipc"]))
                    if not offline_service(s,saves,transfer,h,m):
                        s["service_events"].pop()
                        return
            elif pc()==s["target"] and x(0)==0x115:
                event("READ",len(s["archive_reads"]))
                s["read_archive"]()
            elif pc()==0x700a5755e4 and x(0) in (0x134,0x135,0x112,0x143,0x144,0x158,0x159,0x156,0x157):
                event("PRIORITY")
                resume(emu.context_save())
            elif 0x700a575000<=pc()<0x700a576000:return
            else:
                emu.emu_start(pc(),0,count=5000000)
        raise RuntimeError("loader step limit")
    def close(h):
        assert msg(h)[:2]==(2,0)
        ipc(h,0,0)
        assert s["closed"][-1]==h
    def stereo(h):
        event("IPC",len(s["platform_ipc"]))
        s["open_service"](b"audout:u",h)
        m=msg(h)
        assert m[0]==0x1100006 and m[14]==1 and m[16]==0 and m[17]&65535==2
        assert m[9]==256 and m[11]==0
        transfer(m[10],b"DeviceOut".ljust(256,bytes(1)))
        ipc(h,0,0x8000000e,32,h+1,ok,0,0,0,48000,2,2,1)
        close(h)

    emu=s["emu"]
    if inputs:
        from service_trace import offline_service
        from input_trace import InputSetup
        saves=set()
        pad=InputSetup()
        if bulk:
            assert s["active"]==-1 and x(0)==0x190 and msg(x(0))[10]==79
            load()
            svc(24)
            assert s["active"]==-1 and x(3)==0 and emu.mem_read(x(1),4)==word(0x109)
            assert len(s["queue"].frames)==5 and s["queue"].size==(1920,1080)
            event("POLL")
            resume(emu.context_save(),0xea01)
            load()
            svc(24)
            assert s["active"]==-1 and x(3)==0 and emu.mem_read(x(1),4)==word(0x109)
            print("After motion setup",len(pad.configured),len(s["sites"]),len(s["archive_reads"]),len(s["ipc_calls"]))
            return
        def sleep(i):
            svc(11)
            assert s["active"]==-1 and x(0)==(100000 if i>=0 else 0xcf0030)
            event("SLEEP",i)
            owner=emu.context_save()
            if i>=0:
                assert ready()==i
                wake(i)
                park()
                s["active"]=-1
            resume(owner)
            load()
        load()
        sleep(20)
        join_thread(33)
        load()
        for i in (-1,20,36):sleep(i)
        assert not saves and s["active"]==-1 and x(0)==0x190 and msg(x(0))[10]==79
        print('HID',pad.styles,pad.ids,len(pad.actuators),len(set(pad.actuators)),len(pad.started),len(set(pad.started)))
        assert pad.styles==7 and pad.ids==(0,) and len(pad.actuators)==18 and len(pad.started)==40 and len(set(pad.started))==12
        print("Input checkpoint",len(s["sites"]),len(s["archive_reads"]),len(s["ipc_calls"]))
        return
    if pool:
        assert len(threads)==36 and s["active"]==-1
        load()
        for i in range(2,8):join_thread(i)
        for i in range(36,42):
            assert len(threads)==i+1
            event("START",i)
            owner=s["start_engine"]()
            s["active"]=i
            park()
            s["active"]=-1
            resume(owner)
        load()
        assert s["active"]==-1 and x(0)==0x12e and msg(x(0))[10]==1
        print("Pool checkpoint",len(s["sites"]),len(s["archive_reads"]),len(s["ipc_calls"]))
        return
    event("START",34)
    owner=s["start_engine"]()
    s["active"]=34
    assert threads[34]["name"]=="FAsyncLoadingThread"
    park()
    s["active"]=-1
    resume(owner)
    join_thread(13)
    load()
    stereo(0x1b6)
    close(0x1b7)
    stereo(0x1b8)
    h=0x1b9
    assert msg(h)[6]==4
    ipc(h,0,0x8000000a,2,0x1ba,ok,0,0,0)
    assert msg(h)[0]==7 and msg(h)[6]==3
    ipc(h,0,11,0,0,ok,0,0,0,1024)
    for _ in range(2):
        m=msg(h)
        assert m[0]==0x110006 and m[10]==7 and m[2]>>16==40
        tag=m[12]|m[13]<<32
        assert tag==(m[3]|((m[2]>>12&15)<<32)|((m[2]>>6&7)<<36))
        desc=bytes(emu.mem_read(tag,40))
        _,addr,capacity,size,offset=struct.unpack("<5Q",desc)
        assert capacity==size==8192 and not offset and not any(emu.mem_read(addr,size))
        transfer(tag,desc)
        print("Silent stereo buffer",hex(tag),size)
        ipc(h,0,10,0,0,ok,0,0,0)
    load()
    assert s["active"]==-1 and len(threads)==36
    event("START",35)
    owner=s["start_engine"]()
    s["active"]=35
    assert threads[35]["name"]=="AudioMixerRenderThread(1)" and msg(h)[6]==1
    ipc(h,0,10,0,0,ok,0,0,0)
    assert msg(h)[10]==8
    ipc(h,0,11,0,0,ok,0,0,0,0)
    svc(24)
    assert x(2)==1 and emu.mem_read(x(1),4)==word(0x1ba)
    event("MIXER")
    parked[35]=emu.context_save()
    s["active"]=-1
    resume(owner)
    svc(13)
    assert x(0)==0x112 and x(1)==43
    print("Stereo checkpoint",len(s["sites"]),len(s["archive_reads"]),len(s["ipc_calls"]))
