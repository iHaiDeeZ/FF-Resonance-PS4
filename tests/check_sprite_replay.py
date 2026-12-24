"""Regressions for the FF particle sorter and the two PS4 depth VS variants."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
gfx = root / "port/live/rt/gfx"
source = (gfx / "vk_backend.c").read_text()
c = r"""
#include <assert.h>
#include <string.h>
#include <stdint.h>
#include <stdio.h>
#include "batch_depth.h"
typedef struct { uint64_t addr, size; } p_bind_buf;
typedef struct { struct { struct {uint32_t target, format, width;} d; void *mem;} t; } TexReg;
typedef uint8_t GfxShader;
struct {uint64_t sprite_seen,sprite_kept;} ff_perf;
struct {int ncolor; p_bind_buf ubo[1][5]; uint64_t tex[1][6];} S;
#define gfx_shader_key(x) (x)
#define ff_cfg_on(k,v) (v)
#define LOG_ONCE(...)
#define NVN_TEXTURE_TARGET_BUFFER 10
#define cpu_src(a,n) ((const uint8_t *)(uintptr_t)(a))
static TexReg reg[2];
#define tex_reg(i) (&reg[i])
""" + source[source.index("#define SPRITE_ROWS"):source.index("static int vb_whole_on(")] + r"""
int main(int argc, char **argv) {
    if (argc == 3) {
        uint32_t in[2048]; uint64_t n=0;
        FILE *f=fopen(argv[1],"rb");assert(f);
        size_t words=fread(in,4,2048,f);fclose(f);
        uint32_t *out=batch_depth_vs(in,words,&n);
        assert(out && n>words);
        f=fopen(argv[2],"wb");assert(f);assert(fwrite(out,4,n,f)==n);fclose(f);
        free(out);
        in[20]^=1;assert(!batch_depth_vs(in,words,&n));return 0;
    }
    const uint8_t vs[]={0x2c,0x5d,0xea,0xe6,0x3e,0x4a,0xbb,0x94};
    const uint8_t fs[]={0x63,0xc9,0xf0,0xbd,0xaa,0x91,0x42,0x4b};
    uint32_t layout[44]={[36]=27,30,40,35,~0u,~0u,38,33};
    uint32_t params[5]={0,8,0,0,2}, attrs[43*8]={0};
    uint32_t ids[]={55,44,2,3,2,8,4,7,1,5,6,0};
    uint32_t tex=0,words=0;
    S.ncolor=1; S.tex[0][5]=1;
    S.ubo[0][3]=(p_bind_buf){(uintptr_t)layout,sizeof layout};
    S.ubo[0][4]=(p_bind_buf){(uintptr_t)params,sizeof params};
    reg[0].t.d.target=reg[1].t.d.target=10;
    reg[0].t.d.format=10;reg[1].t.d.format=11;
    reg[0].t.d.width=43*8;reg[1].t.d.width=12;
    reg[0].t.mem=attrs;reg[1].t.mem=ids;
    for(int j=0;j<8;j++)attrs[27*8+j]=0x3f800000;
    assert(checked_sprites(vs,fs,6,0,2,&tex,&words)==2 && !words);
    assert(checked_sprites(vs,fs,6,1,10,&tex,&words)==10 && !words);
    attrs[27*8+4]=0x7fc00000;attrs[27*8+7]=0xeaeaeaea;
    attrs[27*8+1]=0;attrs[42*8+5]=0xff800000;
    assert(checked_sprites(vs,fs,6,0,10,&tex,&words)==4 && tex==1 && words==6);
    assert(sprite_ids[2]==2 && sprite_ids[3]==3 && sprite_ids[4]==6 && sprite_ids[5]==0);
    assert(ids[4]==2 && ids[5]==8);
    layout[36]=19;
    assert(checked_sprites(vs,fs,6,0,10,&tex,&words)==10);
    return 0;
}
"""
with tempfile.TemporaryDirectory() as temp:
    exe = Path(temp)/"test"
    subprocess.run(["cc", "-std=c11", "-I", gfx, "-x", "c", "-", "-o", exe], input=c, text=True, check=True)
    subprocess.run([exe], check=True)
    for prefix in ("200b61afdb0aec7d", "c01f6bdf09af3a15"):
        module = next((root/"build/shader-cache").glob(prefix+"*.spv"))
        subprocess.run([exe, module, root/"build"/(prefix+".depth.spv")], check=True)
print("Sprite filtering, source preservation and both depth specializations passed")
