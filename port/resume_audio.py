"""Continue from this project's local audio checkpoint, without rerunning startup."""
from pathlib import Path
import sys
from trace_cache import restore
from service_trace import trace_services

def resume_media(path):
    state={}
    restore(state,path)
    try:
        if len(state["engine_threads"])==33:
            trace_services(state,limit=2500,after_audio=True)
        if state["stream_stage"] and len(state["engine_threads"])==35:
            from stream_trace import trace_stream
            trace_stream(state)
        if state["pool_stage"] and len(state["engine_threads"])==36:
            from stream_trace import trace_stream
            trace_stream(state,pool=True)
            state["submission_maps"]=state["gpu"].mapping_history
        if state["input_stage"] and state["x"](0)==0x12e:
            from stream_trace import trace_stream
            trace_stream(state,pool=True,inputs=True)
        if state["bulk_stage"]:
            from stream_trace import trace_stream
            trace_stream(state,pool=True,inputs=True,bulk=True)
    finally:
        emu=state["emu"]
        pc=emu.reg_read(state["reg"].UC_ARM64_REG_PC)
        print("Media trace",state["active"],hex(pc),len(state["sites"]),len(state["archive_reads"]),
              len(state["ipc_calls"]),len(state["queue"].frames))
    return state

if __name__=="__main__":
    cache=Path(sys.argv[1])
    stage="bulk" if "--bulk-recomp" in sys.argv else "input" if "--input-recomp" in sys.argv else "pool" if "--pool-recomp" in sys.argv else "stream" if "--stream-recomp" in sys.argv else "media"
    flag=f"--{stage}-recomp"
    emit=flag in sys.argv
    sys.argv=[sys.argv[0],str(cache.parent/("resume-"+stage)),flag,"--fast","--compact"]
    state=resume_media(cache)
    if stage in ("pool","input","bulk"):
        from trace_cache import save
        save(state,cache.parent/(stage+".cache"))
    if emit:
        source=Path("port/prepare_init.py").read_text()
        exec("if startup:\n"+source[source.index("    # GPU endpoint"):],state)
