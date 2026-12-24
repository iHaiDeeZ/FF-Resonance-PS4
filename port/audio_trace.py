"""Model only the audio device setup observed during the offline boot trace."""

def setup_audio(s,event,transfer):
    message=s["message"]
    def exchange(*args):
        event("IPC",len(s["platform_ipc"]))
        s["exchange"](*args)
    ok,magic=s["ok"],s["magic"]
    def close(h):
        assert message(h)[:2]==(2,0)
        exchange(h,0,0)
        assert s["closed"][-1]==h

    s["open_service"](b"audren:u",0x1b0)
    m=message(0x1b0)
    assert m[:2]==(6,12) and m[4:9]==(magic,1,4,0,0x3f564552)
    exchange(0x1b0,0,0x8000000a,32,0x1b1,ok,0,0,0)
    assert message(0x1b1)[4:7]==(magic,1,12)
    exchange(0x1b1,0,0x8000000a,2,0x1b2,ok,0,0,0)
    close(0x1b1)
    event("IPC",len(s["platform_ipc"]))
    s["open_service"](b"audout:u",0x1b3)
    m=message(0x1b3)
    assert m[:3]==(0x1100006,0x8000000c,3)
    assert m[12:17]==(magic,1,1,0,48000) and m[17]&65535==6
    assert m[6]==m[9]==256 and m[11]==0
    src=m[7]|((m[8]>>2&7)<<36)|((m[8]>>28)<<32)
    assert s["emu"].mem_read(src,1)==bytes(1)
    transfer(m[10],b"DeviceOut".ljust(256,bytes(1)))
    exchange(0x1b3,0,0x8000000e,32,0x1b4,ok,0,0,0,48000,6,2,1)
    close(0x1b3)
    assert message(0x1b4)[4:7]==(magic,1,4)
    print("Requested output buffer event, 48000 Hz, six channels")
    exchange(0x1b4,0,0x8000000a,2,0x1b5,ok,0,0,0)
