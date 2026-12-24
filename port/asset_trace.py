"""Trace asset initialization after the viewport has queued its third buffer."""
def advance_assets(state, limit=64):
    reg=state["reg"]
    x=state["x"]
    compact=state["compact_trace"]
    compact()
    state["switch_to"](17)
    state["switch_to"](-1)
    for block in range(limit):
        compact()
        emu=state["emu"]
        pc=emu.reg_read(reg.UC_ARM64_REG_PC)
        if pc==state["target"]:
            state["at_svc"](33)
            print("Asset service",hex(x(0)),len(state["sites"]),len(state["physical"]))
            assert x(0)==0x115
            return
        if 0x700a575000<=pc<0x700a576000:
            raise ValueError(("unexpected asset service",hex(pc)))
        print("Asset execution",block,hex(pc),len(state["sites"]),len(state["physical"]))
        emu.emu_start(pc,0,count=50000000)
    raise RuntimeError("asset execution limit reached")
