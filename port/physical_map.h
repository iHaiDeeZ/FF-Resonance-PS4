#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>

struct Mapping { uint64_t addr, length, offset; };

// Keep the order of unaffected allocations. Append surviving fragments with
// their original backing offsets, just as the reference appends split ranges.
static int release_range(struct Mapping *maps, unsigned *sorted, unsigned *count,
                         unsigned capacity, uint64_t addr, uint64_t length,
                         unsigned *index) {
    if (!length || ((addr|length)&4095) || length>UINT64_MAX-addr) return 0;
    uint64_t end=addr+length, cursor=addr;
    unsigned first=0;
    while (first<*count && maps[sorted[first]].addr+maps[sorted[first]].length<=addr) first++;
    unsigned last=first;
    while (last<*count && cursor<end) {
        struct Mapping m=maps[sorted[last++]];
        if (m.addr>cursor || m.addr+m.length<=cursor) return 0;
        cursor=m.addr+m.length;
    }
    if (cursor<end) return 0;
    struct Mapping lo=maps[sorted[first]],hi=maps[sorted[last-1]];
    unsigned keep_lo=lo.addr<addr,keep_hi=cursor>end;
    unsigned kept=*count-(last-first);
    if (kept+keep_lo+keep_hi>capacity) return 0;

    unsigned pos=0;
    for (unsigned i=0;i<*count;i++) {
        struct Mapping m=maps[i];
        if (m.addr<end && m.addr+m.length>addr) continue;
        index[i]=pos;
        maps[pos++]=m;
    }
    for (unsigned i=0;i<first;i++) sorted[i]=index[sorted[i]];
    for (unsigned i=last;i<*count;i++) sorted[i]=index[sorted[i]];
    // A middle cut in one mapping can move the suffix to the right.
    memmove(sorted+first+keep_lo+keep_hi,sorted+last,(*count-last)*sizeof(*sorted));
    if (keep_lo) {
        maps[pos]=(struct Mapping){lo.addr,addr-lo.addr,lo.offset};
        sorted[first++]=pos++;
    }
    if (keep_hi) {
        maps[pos]=(struct Mapping){end,cursor-end,hi.offset+end-hi.addr};
        sorted[first]=pos++;
    }
    *count=pos;
    return 1;
}
