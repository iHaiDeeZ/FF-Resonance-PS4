#include "physical_map.h"
#include <assert.h>
#include <stdio.h>

int main(void) {
    struct Mapping m[6]={{0x9000,4096,0},{0x1000,0x6000,4096}};
    unsigned sorted[6]={1,0},index[6],n=2;
    assert(!release_range(m,sorted,&n,2,0x2000,4096,index));
    assert(!release_range(m,sorted,&n,6,0x6000,0x4000,index));
    assert(!release_range(m,sorted,&n,6,UINT64_MAX-4095,4096,index));
    assert(n==2 && m[1].length==0x6000 && sorted[0]==1);
    assert(release_range(m,sorted,&n,6,0x2000,4096,index));
    assert(n==3 && sorted[0]==1 && sorted[1]==2 && sorted[2]==0);
    assert(m[1].length==4096 && m[2].offset==0x3000 && m[2].length==0x4000);
    m[n]=(struct Mapping){0x2000,4096,0x8000};
    sorted[1]=n++;sorted[2]=2;sorted[3]=0;
    assert(release_range(m,sorted,&n,6,0x1000,0x3000,index));
    assert(n==2 && sorted[0]==1 && sorted[1]==0);
    assert(m[1].addr==0x4000 && m[1].offset==0x4000 && m[1].length==0x3000);
    assert(release_range(m,sorted,&n,6,0x9000,4096,index));
    assert(n==1 && !sorted[0] && m[0].addr==0x4000);
    puts("PASS: physical map splits, gaps, remap, offsets and capacity");
}
