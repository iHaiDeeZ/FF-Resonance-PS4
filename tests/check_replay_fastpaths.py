"""Exercise v01.09 replay helpers without a GPU. Run in WSL with python3."""
from pathlib import Path
from tempfile import TemporaryDirectory
import subprocess

src = (Path(__file__).resolve().parents[1] / "port/live/rt/gfx/vk_backend.c").read_text()
def section(start, end):
    i = src.index(start)
    return src[i:src.index(end, i)]

test = r"""
#include <assert.h>
#include <stdint.h>
#include <string.h>
typedef uint64_t VkBuffer;
#define ff_cfg_on(k,d) 1
#define rt_log(...)
struct {uint64_t reused_bytes,box_tests,box_saved,view_hits,bank_fast;} ff_perf;
""" + section('typedef struct { uint64_t a, n; VkBuffer b; uint64_t off; uint32_t isz', 'static void rs_add') + r"""
int occ_box,occ_predicted,occ_fresh=1,g_occ_pool=1,occ_ordinal,g_occ_open,dg_rec,g_occ_carry;
#define OCC_HISTORY 2048
struct {int visible,frame;} occ_history[OCC_HISTORY];
struct {int presents;} st;
#define pd_frame_on() 0
#define begin_rendering() 1
typedef struct {int op,type;} op_hdr;
typedef struct {int count,instances,prim;} p_draw_idx;
typedef struct {int type;} p_report_counter;
#define nvn_op_next(h) ((h)+1)
#define nvn_op_payload(n) (&(n)->type)
enum {NVN_DRAW_PRIMITIVE_TRIANGLES, OP_REPORT_COUNTER, NVN_COUNTER_TYPE_SAMPLES_PASSED,GFX_RES_IMG,GFX_RES_SSBO};
struct attachment {struct {int depth;} tf;} depth={{1}};
struct {int rendering;struct {int dt,dw,st;} ds;int gs,render_off,ncolor,ct[8];struct attachment *dt;struct {unsigned mask;} chmask;struct {int ctl;} sh[2];} S;
typedef int GfxShader;
typedef struct {int flags;} GfxShaderRes;
GfxShaderRes resource;
int image;
#define stage_shader(k,u) (&image)
int gfx_shader_resources(const GfxShader *sh,int kind,const GfxShaderRes **r){*r=&resource;return kind==GFX_RES_IMG?image:1;}
""" + section('static int predict_box(', 'static void replay(') + r"""
#define BANK_N 7
#define bank_reuse_on() 1
static uint64_t g_arena_gen=1,g_bank_hits;
typedef struct {uint64_t b,off,n;} VkDescriptorBufferInfo;
static struct { uint64_t gen,b,off,n; } g_bank[BANK_N];
typedef uintptr_t VkImageView;
typedef struct VTex {uint64_t last_use;} VTex;
typedef struct {struct {void *mem; int d;} t; uint64_t epoch; uint32_t type; int storage; VkImageView cached; VTex *vt;} TexReg;
static VTex vt0, *vt0p=&vt0;
#define tex_slot(a,d) ((void)(a),(void)(d),&vt0p)
static TexReg g_treg[2];
static uint64_t view_epoch=1;
static uint32_t g_ntreg=2;
typedef struct { VkImageView v; uint32_t epoch, key, seen; } RegView;
static RegView rview[2], *g_rview = rview;
static int views;
static VkImageView reg_view_uncached(uint32_t id,uint32_t type,int storage){return ++views;}
""" + section('typedef struct { uint8_t *dst; const uint8_t *src; uint64_t rows', '} Readback;') + """} Readback;
""" + section('static int superseded_readback(', '// ---- early submission') + section('typedef struct { uint64_t revision;', 'static VkDescriptorBufferInfo support_bank') + section('static VkImageView reg_view(', '// ---- texel buffers') + r"""
enum { OP_BEGIN=20, OP_END, OP_FENCE_SYNC, OP_BARRIER, OP_SET_RT, OP_VIEWPORTS, OP_DEPTH_RANGE, OP_SCISSOR, OP_BIND_STATE };
#define nvn_op_first(h) ((const op_hdr *)(uintptr_t)(h))
#define trace_on() 0
int g_recording,g_ndef;
""" + section('static int metadata_only(', 'static void submit_run(') + r"""
typedef struct {uint64_t buttons;} HostPad;
#define PAD_DIAG_CAPTURE 128
#define cfg_load()
static uint64_t g_combo=3;
static int captured;
static void diag_capture_request(void){captured++;}
""" + 'void diag_pad(HostPad *pad) {' + (Path(__file__).resolve().parents[1]/'port/live/rt/diag/diag.c').read_text().split('void diag_pad(HostPad *pad) {',1)[1].split('\n}',1)[0] + r"""
}
int main(void){
    HostPad pad={3};diag_pad(&pad);assert(!pad.buttons&&captured==1);
    pad.buttons=3;diag_pad(&pad);assert(!pad.buttons&&captured==1);
    pad.buttons=1;diag_pad(&pad);assert(!pad.buttons&&captured==1);
    diag_pad(&pad);pad.buttons=7;diag_pad(&pad);assert(pad.buttons==4&&captured==2);
    op_hdr cmds[]={{OP_BEGIN},{OP_BARRIER},{OP_REPORT_COUNTER,99},{OP_FENCE_SYNC},{OP_END}};
    uint64_t handles[]={(uintptr_t)cmds};
    assert(metadata_only(handles,1));
    cmds[2].type=NVN_COUNTER_TYPE_SAMPLES_PASSED;assert(!metadata_only(handles,1));
    cmds[2].op=999;assert(!metadata_only(handles,1));
    cmds[2].op=OP_SET_RT;dg_rec=1;assert(!metadata_only(handles,1));dg_rec=0;
    g_recording=1;assert(!metadata_only(handles,1));g_recording=0;
    unsigned char dst[256];
    Readback r[2]={{dst+16,0,1,16},{dst,0,1,32}};
    assert(!superseded_readback(r,1)); // outstanding part of a split draw
    assert(superseded_readback(r,2));
    r[1].row_bytes--;assert(!superseded_readback(r,2));
    r[1].row_bytes++;r[1].conv=1;assert(!superseded_readback(r,2));
    r[1].conv=0;r[1].rows=2;assert(!superseded_readback(r,2));
    assert(reg_view(0,3,0)==1);
    assert(reg_view(0,3,0)==1&&ff_perf.view_hits==1);
    assert(reg_view(0,3,1)==2);
    assert(reg_view(0,4,1)==3);
    view_epoch++;assert(reg_view(0,4,1)==4);
    dg_rec=1;assert(reg_view(0,4,1)==5);dg_rec=0;
    BankInputs key={.revision=7,.args={5,6,7,8}};
    VkDescriptorBufferInfo out;
    assert(!same_bank(1,key,&out));
    g_bank[1].gen=1;g_bank[1].b=77;
    assert(same_bank(1,key,&out)&&out.b==77);
    key.args[3]++;assert(!same_bank(1,key,&out));
    key.revision++;assert(!same_bank(1,key,&out));
    g_arena_gen++;assert(!same_bank(1,key,&out));
    uint64_t b,off; uint32_t end;
    sr_add(4096,128,9,32); g_sr[0].isz=2; g_sr[0].end=65536;
    assert(sr_lookup(4096,128,2,&b,&off,2,&end)&&end==65536&&b==9&&off==32);
    assert(!sr_lookup(4096,128,4,&b,&off,4,&end));
    assert(!sr_lookup(4096,128,64,&b,&off,2,&end));
    sr_written(4224,1);assert(sr_find(4096,128,16,&b,&off));
    sr_add(4096,128,10,64);
    assert(sr_find(4096,128,64,&b,&off)&&b==10&&off==64);
    sr_written(4223,2);assert(!sr_lookup(4096,128,2,&b,&off,2,&end));
    sr_add(4096,128,9,64);sr_clear();assert(!sr_find(4096,128,16,&b,&off));
    op_hdr ops[2]={{0},{OP_REPORT_COUNTER,NVN_COUNTER_TYPE_SAMPLES_PASSED}};
    p_draw_idx box={36,1,NVN_DRAW_PRIMITIVE_TRIANGLES};
    S.ds.dt=1;S.dt=&depth;st.presents=2;
    assert(!predict_box(ops,&box));
    occ_history[0].visible=1;occ_history[0].frame=1;
    S.ncolor=S.ct[0]=S.chmask.mask=1;assert(!predict_box(ops,&box));S.chmask.mask=0;
    S.ds.dw=1;assert(!predict_box(ops,&box));S.ds.dw=0;
    S.ds.st=1;assert(!predict_box(ops,&box));S.ds.st=0;
    image=1;assert(!predict_box(ops,&box));image=0;
    resource.flags=1;assert(!predict_box(ops,&box));resource.flags=0;
    box.instances=2;assert(!predict_box(ops,&box));box.instances=1;
    ops[1].op=0;assert(!predict_box(ops,&box));ops[1].op=OP_REPORT_COUNTER;
    assert(predict_box(ops,&box)&&g_occ_carry==1&&ff_perf.box_saved==1);
    st.presents=5;assert(!predict_box(ops,&box));  // scheduled real test
    occ_history[0].frame=5;
    st.presents=6;assert(predict_box(ops,&box));
    st.presents=9;assert(predict_box(ops,&box));
    st.presents=11;assert(!predict_box(ops,&box));  // stale positive
    occ_history[0].frame=10;occ_history[0].visible=0;assert(!predict_box(ops,&box));
}
"""
with TemporaryDirectory() as d:
    binary = Path(d)/"replay"
    subprocess.run(["cc","-O2","-std=c11","-x","c","-","-o",str(binary)], input=test,text=True,check=True)
    subprocess.run([str(binary)],check=True)
    print("Replay, binding, visibility, submission and capture shortcut tests passed")
