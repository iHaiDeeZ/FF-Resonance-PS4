"""Experimental ARM64 BufferQueue trace. Does not emit a PS4 executable."""
import struct
from display_boot import BufferQueue,pack_parcel,unpack_request,words

def trace_viewport(state):
    emu,reg=state["emu"],state["reg"]
    x,svc=state["x"],state["at_svc"]
    parked,threads=state["parked"],state["engine_threads"]
    gpu,step=state["gpu"],state["gpu_step"]
    write,exchange=state["dma_write"],state["exchange"]
    message,ok=state["message"],state["ok"]
    resume=state["resume"]
    pc=lambda:emu.reg_read(reg.UC_ARM64_REG_PC)
    queue=BufferQueue()

    def handoff(*order):
        for i in order:
            state["switch_to"](i)
            for _ in range(12):
                if 0x700a575000<=pc()<0x700a576000:break
                emu.emu_start(pc(),0,count=100000000)
            else: raise RuntimeError(("unhandled worker loop",i,hex(pc())))

    def park():
        svc(28)
        assert emu.mem_read(x(0),4)==words(x(2))
        parked[state["active"]]=emu.context_save()
        write(x(0),bytes(4))

    def restore(i):
        state["active"]=i
        emu.context_restore(parked[i])

    def ready(handle):
        svc(24)
        assert x(2)==1 and emu.mem_read(x(1),4)==words(handle)
        write(x(0),bytes(4))
        resume(emu.context_save(),0,0)
        if pc()==0x700a57565c:
            assert x(0)==handle
            resume(emu.context_save())

    def binder():
        m=message(0x1a6)
        assert m[:4]==(0x1110006,0xc0c,0,0) and m[12:15]==(0x49434653,1,3)
        def addr(i):
            return m[i]|((m[i+1]>>2&7)<<36)|((m[i+1]>>28)<<32)
        assert 96<=m[4]<=4096 and m[7]==4096
        data=bytes(emu.mem_read(addr(5),m[4]))
        if m[17]==17:
            # Provisional empty history for the observed viewport request.
            assert unpack_request(data)==words(8)
            reply=pack_parcel(bytes(16))
        else: reply=queue.transact(m[17],data,gpu)
        assert len(reply)<=m[7]
        # Preserve both the guest request and the initial reply bytes for
        # independent validation by the Jaguar runtime.
        effects=state["gpu_effects"]
        index=len(state["platform_ipc"])
        effects.append((index,addr(5),data,data))
        effects.append((index,addr(8),bytes(emu.mem_read(addr(8),len(reply))),reply))
        write(addr(8),reply)
        exchange(0x1a6,0,10,0,0,ok,0,0,0)
        if m[17]==7:
            slot,base,size,fence=queue.frames[-1]
            print("Queued",slot,hex(base),size,"fence",fence,"zero",not any(emu.mem_read(base,size)))

    def release_rhi():
        park()
        restore(19)
        svc(28)
        assert x(1)==x(0)+8 and x(2)==0x143 and not any(emu.mem_read(x(0),4))
        assert x(1)==state["signaled_rhi_key"]
        state["signaled_rhi_key"]=0
        write(x(0),words(x(2)))
        resume(emu.context_save())

    handoff(2,19,20,-1,20,2,19,-1)
    owner=state["start_engine"]()
    assert threads[-1]["name"]=="Viewport Thread"
    svc(24)
    state["save_engine_state"](threads[-1])
    parked[22]=emu.context_save()
    resume(owner)
    handoff(20,2,19)
    step()
    handoff(18,4,5,3)
    park()
    restore(22)
    ready(0x1a7)
    assert message(0x1a6)[6]==3
    exchange(0x1a6,0,11,0,0,ok,0,0,0,1024)
    binder()
    svc(24)
    parked[22]=emu.context_save()
    restore(-1)
    svc(28)
    assert x(3)==52
    resume(emu.context_save(),0xea01)
    release_rhi()
    handoff(20)
    for _ in range(40):
        if x(0)==0x196: step()
        elif x(0)==0x1a6: binder()
        else:break
    assert len(queue.buffers)==2
    handoff(2,19)
    for i in range(2):
        ready(0x1a8)
        binder()
        binder()
        step()
        handoff(18)
        release_rhi()
        step()
        binder()
        assert len(queue.frames)==i+1 and queue.frames[i][1]==gpu.clears[i][1]
    print("Two startup clears",hex(pc()))
    if "--trace-flip" in state["sys"].argv or state.get("assets"):
        # Acquire the next available surface and run the renderer handoffs.
        handoff(20,2,19)
        ready(0x1a8)
        binder()
        handoff(20,2,19,20,-1,20,2,19,-1)
        for name in ("RHIFrameOffsetThread","RHIFrameFlipThread"):
            idx=len(threads)-1
            state["launch_waiting"](4)
            assert threads[idx]["name"]==name
            parked[idx]=threads[idx]["context"]
        svc(24)
        assert x(3)==0 and x(2)==1 and emu.mem_read(x(1),4)==words(0x109)
        emu.reg_write(reg.UC_ARM64_REG_X0,0xea01)
        emu.emu_start(pc()+4,0,count=150000000)
        handoff(20)
        while x(0)==0x196: step()
        handoff(2,19)
        while x(0) in (0x196,0x197): step()
        binder()
        assert len(queue.frames)==3
        handoff(18)
        while x(0)==0x196: step()
        handoff(17,16)
        state["read_until"](4321)
        svc(28)
        print("Flip and IO checkpoint",len(threads),len(state["archive_reads"]),len(state["ipc_calls"]))
    return queue
