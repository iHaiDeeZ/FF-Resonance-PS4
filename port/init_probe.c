#include "cpu.h"
#ifdef FF_PAGE_DIAGNOSTICS
#include <stdio.h>
#endif
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef IMAGE_DIR
#define IMAGE_DIR "/app0/modules/"
#endif
extern int record_status(const char *, int);

#ifdef __FreeBSD__
// The PS4 loader charges every eboot segment, .bss included, to the title's
// flexible memory budget (about 448 MiB) and refuses to start a larger eboot
// before main runs. Large buffers and the module images therefore come from
// direct memory, mapped CPU read-write (write-back) and cleared here.
extern int32_t sceKernelAllocateDirectMemory(off_t, off_t, size_t, size_t, int32_t, off_t *);
extern size_t sceKernelGetDirectMemorySize(void);
extern int32_t sceKernelMapDirectMemory(void **, size_t, int32_t, int32_t, off_t, size_t);
static void *direct_buffer(size_t size) {
    const size_t align=2*1024*1024;
    size=(size+align-1)/align*align;
    off_t offset=0;
    void *p=NULL;
    if (sceKernelAllocateDirectMemory(0,sceKernelGetDirectMemorySize(),size,align,0,&offset)<0 ||
        sceKernelMapDirectMemory(&p,size,0x3,0,offset,align)<0) return NULL;
    memset(p,0,size);
    return p;
}
// File mappings are charged to flexible memory as well, so large files are read.
static void *read_direct(int fd, size_t size) {
    unsigned char *p=direct_buffer(size);
    for (size_t done=0; p && done<size;) {
        size_t want=size-done<(16u<<20) ? size-done : (16u<<20);
        ssize_t got=read(fd,p+done,want);
        if (got<=0) return NULL;
        done+=(size_t)got;
    }
    return p;
}
#endif

void rt_fpcr_rmode(uint64_t fpcr, uint64_t lr) {
    static unsigned reported;
    unsigned mode = (fpcr >> 22) & 3;
    if (mode && !(reported & (1u << mode))) {
        reported |= 1u << mode;
        record_status("guest rounding mode", mode);
        record_status("rounding mode caller", (int)lr);
    }
}
struct Image { const char *name; uint64_t base; size_t size; void *mapping; };
#include "init_layout.h"

#define STACK_BASE 0x20000000ull
static _Alignas(16) unsigned char guest_stack[STACK_BYTES];
static _Alignas(16) unsigned char thread_page[4096];
static _Alignas(16) unsigned char child_page[4096];
int memory_error;
static uint64_t clock_base,hid_base;
static _Alignas(16) unsigned char hid_memory[0x40000];
static unsigned clock_reads;
#include "physical_map.h"
#ifdef BULK_STAGE
#define MAP_CAPACITY (GUEST_BUDGET/4096)
#define BACKING_BYTES GUEST_BUDGET
static unsigned moved_index[MAP_CAPACITY];
static unsigned char in_use[MAP_CAPACITY];
static size_t next_free;
#else
#define MAP_CAPACITY (MAP_COUNT+2)
#define BACKING_BYTES (MAP_BYTES > 0x20000 ? MAP_BYTES : 0x20000)
#endif
#ifdef __FreeBSD__
static unsigned char *pool;
#else
static _Alignas(16) unsigned char pool_storage[BACKING_BYTES];
static unsigned char *const pool=pool_storage;
#endif
static struct Mapping maps[MAP_CAPACITY];
static unsigned sorted_maps[MAP_CAPACITY];
static unsigned map_count, ctor_count, ctor_returns;
static size_t mapped_bytes;
static unsigned platform_calls[3];
void platform_call(unsigned id) {
    if (id>=3) {memory_error=1;return;}
    ++platform_calls[id];
}
void visit_ctor(unsigned index) {
    if (index!=ctor_count || ctor_count!=ctor_returns || index>=CTOR_GOAL) {memory_error=1; return;}
    ++ctor_count;
    if (ctor_count%100==0 || ctor_count==1 || ctor_count==CTOR_GOAL)
        record_status("main constructor entered",ctor_count);
}
void ctor_returned(void) {
    if (ctor_returns>=ctor_count) { memory_error=1; return; }
    ++ctor_returns;
}
static uint64_t test_ticks;
uint64_t rt_ticks(void) { return test_ticks += 19200; }
static struct {
    uint64_t dst, src, entry, arg, sp;
    unsigned priority, core, mask, handle, id;
    unsigned char *page;
} worker, game;
#define GAME_TLR (CHILD_TLR+4096ull)
static _Alignas(16) unsigned char game_tls[4096];
static unsigned game_entered, game_running;
struct EngineTask {
    uint64_t src,dst,length,entry,arg,sp;
    unsigned handle,id,priority,core,mask;
    unsigned char *page;
    _Alignas(16) unsigned char tls[4096];
};
#define ENGINE_TLR (GAME_TLR+4096ull)
static struct EngineTask tasks[ENGINE_COUNT+1];
static unsigned task_count;
static struct EngineTask *task_for_tls(uint64_t addr) {
    uint64_t i=(addr-ENGINE_TLR)/4096;
    return i<task_count ? &tasks[i] : NULL;
}
void map_page(Cpu *cpu) {
    uint64_t addr=cpu->x[0], length=cpu->x[1];
    if (!length || ((addr|length)&4095) || length>BACKING_BYTES-mapped_bytes ||
        addr-info_regions[2]>info_regions[3]-length ||
        map_count>=sizeof(maps)/sizeof(maps[0])) {memory_error=1;return;}
    // Keep insertion order for reference checks and a sorted index for guest accesses.
    unsigned pos=0;
    while (pos<map_count && maps[sorted_maps[pos]].addr<addr) pos++;
    if (pos && addr-maps[sorted_maps[pos-1]].addr<maps[sorted_maps[pos-1]].length) {
        memory_error=1; return;
    }
    if (pos<map_count && addr+length>maps[sorted_maps[pos]].addr) {
        memory_error=1; return;
    }
    size_t backing=mapped_bytes;
#ifdef BULK_STAGE
    size_t pages=length/4096, available=0;
    for (size_t j=next_free;j<MAP_CAPACITY;j++) {
        available=in_use[j]?0:available+1;
        if (available==pages) {
            size_t first=j+1-pages;
            backing=4096*first;
            memset(in_use+first,1,pages);
            while (next_free<MAP_CAPACITY && in_use[next_free]) next_free++;
            break;
        }
    }
    if (available!=pages) {memory_error=1;return;}
#endif
    for (unsigned i=map_count;i>pos;--i) sorted_maps[i]=sorted_maps[i-1];
    sorted_maps[pos]=map_count;
    memset(pool+backing,0,length);
    maps[map_count++]=(struct Mapping){addr,length,backing};
    mapped_bytes+=length;
    cpu->x[0]=0;
}
static uint64_t ro_ranges[3][2];
static unsigned ro_count;
static uint64_t attributes[sizeof(expected_attributes)/sizeof(*expected_attributes)][3];
static unsigned attribute_count;

void apply_guest_attribute(Cpu *c) {
    uint64_t address = c->x[0], length = c->x[1];
    if (attribute_count>=sizeof(attributes)/sizeof(*attributes)) {memory_error=1;return;}
    if (c->x[2]==8 && (c->x[3]==8 || c->x[3]==0) && length && !((address|length)&4095)) {
        for (unsigned i=0;i<map_count;i++) {
            if (length>maps[i].length || address-maps[i].addr>maps[i].length-length) continue;
            attributes[attribute_count][0]=address;
            attributes[attribute_count][1]=length;
            attributes[attribute_count++][2]=c->x[3];
            record_status("GPU memory attribute",c->x[3]);
            c->x[0]=0;
            return;
        }
    }
    if (attribute_count < 6 && length && !((address | length) & 4095) &&
        c->x[2] == 16 && c->x[3] == 16) {
        for (size_t i = 0; i < sizeof(images)/sizeof(images[0]); ++i) {
            if (length <= images[i].size && address-images[i].base <= images[i].size-length) {
                attributes[attribute_count][0] = address;
                attributes[attribute_count][1] = length;
                attributes[attribute_count++][2] = c->x[3];
                record_status("guest range attribute", c->x[3]);
                c->x[0] = 0;
                return;
            }
        }
    }
    memory_error = 1;
}

static int write_allowed(uint64_t address, size_t size) {
    if (hid_base && size && address<hid_base+sizeof(hid_memory) &&
        (address>=hid_base || size>hid_base-address)) return 0;
    if (clock_base && size && address < clock_base+4096 &&
        (address >= clock_base || size > clock_base-address)) return 0;
    for (unsigned i=0; i<ro_count; ++i) {
        uint64_t base=ro_ranges[i][0];
        if (size && address<base+ro_ranges[i][1] && (address>=base || size>base-address)) return 0;
    }
    return 1;
}

static int ranges_valid(void) {
    if (ro_count != sizeof(expected_ro)/sizeof(expected_ro[0]) ||
        memcmp(ro_ranges,expected_ro,sizeof(expected_ro))) return 0;
    for (unsigned i=0;i<ro_count;++i) {
        uint64_t start=ro_ranges[i][0], end=start+ro_ranges[i][1];
        if (write_allowed(start-1,2) || write_allowed(end-1,1) ||
            !write_allowed(start-1,1) || !write_allowed(end,1)) return 0;
    }
    return 1;
}
void apply_guest_readonly(Cpu *c) {
    uint64_t address = c->x[0], length = c->x[1];
    if (c->x[2] == 1 && length && !((address | length) & 4095)) {
        for (size_t i = 0; i < sizeof(images)/sizeof(images[0]); ++i) {
            if (length <= images[i].size && address - images[i].base <= images[i].size - length && ro_count<3) {
                ro_ranges[ro_count][0] = address;
                ro_ranges[ro_count++][1] = length;
                c->x[0] = 0;
                record_status("set guest read-only range", 0);
                return;
            }
        }
    }
    memory_error = 1;
}

// Cache physical pages, and module image pages that no other guest range can alias.
// Stack aliasing revokes access to the original address.
struct PageHit { uint64_t page; unsigned char *ptr; };
static struct PageHit physical_cache[4096];
static void forget_pages(void) { memset(physical_cache,0,sizeof(physical_cache)); }
static int overlaps(uint64_t a, uint64_t a_len, uint64_t b, uint64_t b_len) {
    return a_len && b_len && a < b + b_len && b < a + a_len;
}
// Image pages are fixed for the whole run. Most of the game's loads (its code, globals
// and read-only tables) land in them, and without caching every one of them would walk
// the checks in guest_pointer. A page is cached only when it lies wholly inside the image
// and overlaps none of the ranges those checks handle differently.
// owner: index of the task whose moved stack the page belongs to, OWNER_GAME, OWNER_WORKER,
// or OWNER_NONE (module images). The owner's own destination range is the one allowed.
enum { OWNER_NONE = -1, OWNER_GAME = -2, OWNER_WORKER = -3 };
static int alias_page_cacheable(uint64_t page, int owner) {
    if (overlaps(page, 4096, hid_base, hid_base ? sizeof(hid_memory) : 0) ||
        overlaps(page, 4096, clock_base, clock_base ? 4096 : 0) ||
        overlaps(page, 4096, ENGINE_TLR, (uint64_t)task_count * 4096) ||
        overlaps(page, 4096, GAME_TLR, 4096) || overlaps(page, 4096, CHILD_TLR, 4096) ||
        overlaps(page, 4096, TLR_BASE, 4096) || overlaps(page, 4096, STACK_BASE, sizeof(guest_stack)))
        return 0;
    for (unsigned i = 0; i < task_count; i++)
        if ((owner != (int)i && overlaps(page, 4096, tasks[i].dst, tasks[i].length)) ||
            overlaps(page, 4096, tasks[i].src, tasks[i].length))
            return 0;
    if (game.page && ((owner != OWNER_GAME && overlaps(page, 4096, game.dst, GAME_LENGTH)) ||
                      overlaps(page, 4096, game.src, GAME_LENGTH)))
        return 0;
    if (worker.page && ((owner != OWNER_WORKER && overlaps(page, 4096, worker.dst, 4096)) ||
                        overlaps(page, 4096, worker.src, 4096)))
        return 0;
    return page - info_regions[2] >= info_regions[3];  // never inside the mapped heap region
}
static int image_page_cacheable(const struct Image *image, uint64_t page) {
    if (page < image->base || page + 4096 > image->base + image->size) return 0;
    return alias_page_cacheable(page, OWNER_NONE);
}
// Moved stacks: every change to tasks[], game or worker calls forget_pages().
static void cache_alias(struct PageHit *hit, uint64_t address, unsigned char *p,
                        uint64_t dst, uint64_t length, int owner) {
    uint64_t page = address & ~4095ull;
    if (page >= dst && page + 4096 <= dst + length && alias_page_cacheable(page, owner)) {
        hit->page = address >> 12;
        hit->ptr = p - (address & 4095);
    }
}
static void *guest_pointer(uint64_t address, size_t size) {
    uint64_t page=address>>12;
    struct PageHit *hit=&physical_cache[page&4095];
    if (hit->ptr && hit->page==page && size<=4096-(address&4095))
        return hit->ptr+(address&4095);
    if (hid_base && size<=4096 && address-hid_base<=sizeof(hid_memory)-size)
        return hid_memory+(address-hid_base);
    if (clock_base && size<=4096 && address-clock_base<=4096-size) {
        ++clock_reads;
        return (void *)(clock_data+(address-clock_base));
    }
    if (size > 4096) { memory_error = 1; return NULL; }
    struct EngineTask *owner=task_for_tls(address);
    if (owner && (address&4095)<=4096-size) return owner->tls+(address&4095);
    for (unsigned i=0;i<task_count;i++) {
        const struct EngineTask *t=&tasks[i];
        if (t->page && size<=t->length && address-t->dst<=t->length-size) {
            unsigned char *p=t->page+(address-t->dst);
            cache_alias(hit,address,p,t->dst,t->length,(int)i);
            return p;
        }
        if (address<t->src+t->length && (address>=t->src || size>t->src-address)) {
            memory_error=1; return NULL;
        }
    }
    if (address-GAME_TLR<=4096-size) return game_tls+(address-GAME_TLR);
    if (game.page) {
        if (size<=GAME_LENGTH && address-game.dst<=GAME_LENGTH-size) {
            unsigned char *p=game.page+(address-game.dst);
            cache_alias(hit,address,p,game.dst,GAME_LENGTH,OWNER_GAME);
            return p;
        }
        if (address<game.src+GAME_LENGTH && (address>=game.src || size>game.src-address)) {
            memory_error=1; return NULL;
        }
    }
    if (worker.page) {
        if (address - worker.dst <= 4096-size) {
            unsigned char *p = worker.page + (address-worker.dst);
            cache_alias(hit, address, p, worker.dst, 4096, OWNER_WORKER);
            return p;
        }
        if (address < worker.src+4096 && (address >= worker.src || size > worker.src-address)) {
            memory_error = 1;
            return NULL;
        }
    }
    uint64_t offset = address - info_regions[2];
    if (offset<info_regions[3]) {
        unsigned lo=0,hi=map_count;
        while (lo<hi) {
            unsigned mid=lo+(hi-lo)/2;
            const struct Mapping *m=&maps[sorted_maps[mid]];
            if (address<m->addr) hi=mid;
            else if (address-m->addr>=m->length) lo=mid+1;
            else {
                if (size<=m->length-(address-m->addr)) {
                    hit->page=page;
                    hit->ptr=pool+m->offset+((address&~4095ull)-m->addr);
                    return hit->ptr+(address&4095);
                }
                break;
            }
        }
        record_status("unmapped guest address",address);
        record_status("guest high",address>>32);
        record_status("access size",size);
        memory_error=1;
        return NULL;
    }
    offset = address - STACK_BASE;
    if (offset <= sizeof(guest_stack) - size) return guest_stack + offset;
    offset = address - CHILD_TLR;
    if (offset <= sizeof(child_page)-size) return child_page+offset;
    offset = address - TLR_BASE;
    if (offset <= sizeof(thread_page) - size) return thread_page + offset;
    for (size_t i = 0; i < sizeof(images)/sizeof(images[0]); ++i) {
        offset = address - images[i].base;
        if (offset <= images[i].size - size) {
            unsigned char *p = (unsigned char *)images[i].mapping + offset;
            if (image_page_cacheable(&images[i], address & ~4095ull)) {
                hit->page = page;
                hit->ptr = p - (address & 4095);
            }
            return p;
        }
    }
    memory_error = 1;
    return NULL;
}

// A guest load may straddle two independently allocated host pages.
// Validate both halves before modifying either one.
static void guest_access(uint64_t address,void *value,size_t size,int store) {
    if (address>UINT64_MAX-size || (store && !write_allowed(address,size))) {
        memory_error=1; return;
    }
    size_t first=4096-(address&4095);
    if (first>size) first=size;
    void *a=guest_pointer(address,first);
    void *b=size>first ? guest_pointer(address+first,size-first) : NULL;
    if (!a || (size>first && !b)) return;
    unsigned char *bytes=value;
    if (store) {
        memcpy(a,bytes,first);
        if (b) memcpy(b,bytes+first,size-first);
    } else {
        memcpy(bytes,a,first);
        if (b) memcpy(bytes+first,b,size-first);
    }
}
// Fast path: an access inside one page the cache already holds. guest_pointer
// returns the cached pointer for exactly these accesses, so the result is the same.
static unsigned char *cached_page(uint64_t address, size_t size) {
    const struct PageHit *hit=&physical_cache[(address>>12)&4095];
    if (hit->ptr && hit->page==address>>12 && size<=4096-(address&4095))
        return hit->ptr+(address&4095);
    return NULL;
}
uint64_t guest_load(uint64_t address, size_t size) {
    uint64_t value=0;
    if (size>8) {memory_error=1;return 0;}
    unsigned char *p=cached_page(address,size);
    if (p) memcpy(&value,p,size);
    else guest_access(address,&value,size,0);
    return value;
}
void guest_store(uint64_t address, uint64_t value, size_t size) {
    if (size>8) {memory_error=1;return;}
    unsigned char *p=cached_page(address,size);
    if (p && write_allowed(address,size)) memcpy(p,&value,size);
    else guest_access(address,&value,size,1);
}

#undef LD16
#define LD16(a) ((uint16_t)guest_load((a), 2))
uint64_t guest_acquire64(uint64_t address) {
    uint64_t *p = guest_pointer(address, 8);
    if (!p || (address & 7)) { memory_error = 1; return 0; }
    return __atomic_load_n(p, __ATOMIC_ACQUIRE);
}
#define lda64(a) guest_acquire64(a)
#undef LD8
#undef LD32
#undef LD64
#undef ST8
#define ST8(a,v) guest_store((a),(v),1)
#undef ST16
#define ST16(a,v) guest_store((a),(v),2)
#undef ST32
#undef ST64
#define LD8(a) ((uint8_t)guest_load((a), 1))
#define LD32(a) ((uint32_t)guest_load((a), 4))
#define LD64(a) guest_load((a), 8)
#define ST32(a,v) guest_store((a),(v),4)
#define ST64(a,v) guest_store((a),(v),8)
uint8_t guest_acquire8(uint64_t address) {
    uint8_t *p = guest_pointer(address, 1);
    return p ? __atomic_load_n(p, __ATOMIC_ACQUIRE) : 0;
}
#define lda8(a) guest_acquire8(a)
__uint128_t load_vector(uint64_t address) {
    __uint128_t value = 0;
    guest_access(address,&value,sizeof(value),0);
    return value;
}
void store_vector(uint64_t address, __uint128_t value) {
    guest_access(address,&value,sizeof(value),1);
}
uint32_t guest_exclusive_load(Cpu *cpu, uint64_t address) {
    uint32_t *p = guest_pointer(address, 4);
    if (!p || (address & 3)) { memory_error = 1; return 0; }
    return ldx32(cpu, (uintptr_t)p);
}
uint32_t guest_exclusive_store(Cpu *cpu, uint64_t address, uint32_t value) {
    uint32_t *p = guest_pointer(address, 4);
    if (!p || (address & 3) || !write_allowed(address, 4)) { memory_error = 1; return 1; }
    return stx32(cpu, (uintptr_t)p, value);
}
uint64_t guest_exclusive_load64(Cpu *cpu, uint64_t address) {
    uint64_t *p = guest_pointer(address, 8);
    if (!p || (address & 7)) { memory_error = 1; return 0; }
    return ldx64(cpu, (uintptr_t)p);
}
uint32_t guest_exclusive_store64(Cpu *cpu, uint64_t address, uint64_t value) {
    uint64_t *p = guest_pointer(address, 8);
    if (!p || (address & 7) || !write_allowed(address, 8)) { memory_error = 1; return 1; }
    return stx64(cpu, (uintptr_t)p, value);
}
uint16_t guest_ldx16(Cpu *c,uint64_t addr) {
    uint16_t *ptr=guest_pointer(addr,2);
    if (!ptr || (addr&1)) {memory_error=1;return 0;}
    return ldx16(c,(uintptr_t)ptr);
}
uint32_t guest_stx16(Cpu *c,uint64_t addr,uint16_t v) {
    uint16_t *ptr=guest_pointer(addr,2);
    if (!ptr || (addr&1) || !write_allowed(addr,2)) {memory_error=1;return 1;}
    return stx16(c,(uintptr_t)ptr,v);
}
uint8_t guest_ldx8(Cpu *c,uint64_t addr) {
    uint8_t *ptr=guest_pointer(addr,1);
    return ptr ? ldx8(c,(uintptr_t)ptr) : 0;
}
uint32_t guest_stx8(Cpu *c,uint64_t addr,uint8_t v) {
    uint8_t *ptr=guest_pointer(addr,1);
    if (!ptr || !write_allowed(addr,1)) {memory_error=1; return 1;}
    return stx8(c,(uintptr_t)ptr,v);
}
uint16_t guest_lda16(uint64_t addr) {
    uint16_t *ptr=guest_pointer(addr,2);
    if (!ptr || (addr&1)) {memory_error=1;return 0;}
    return __atomic_load_n(ptr,__ATOMIC_ACQUIRE);
}
void guest_stl16(uint64_t addr,uint64_t v) {
    uint16_t *ptr=guest_pointer(addr,2);
    if (!ptr || (addr&1) || !write_allowed(addr,2)) {memory_error=1;return;}
    __atomic_store_n(ptr,(uint16_t)v,__ATOMIC_RELEASE);
}
uint32_t guest_lda32(uint64_t addr) {
    uint32_t *ptr=guest_pointer(addr,4);
    if (!ptr || (addr&3)) {memory_error=1;return 0;}
    return __atomic_load_n(ptr,__ATOMIC_ACQUIRE);
}
void guest_stl32(uint64_t addr,uint64_t v) {
    uint32_t *ptr=guest_pointer(addr,4);
    if (!ptr || (addr&3) || !write_allowed(addr,4)) {memory_error=1;return;}
    __atomic_store_n(ptr,(uint32_t)v,__ATOMIC_RELEASE);
}
void guest_stl64(uint64_t addr,uint64_t v) {
    uint64_t *ptr=guest_pointer(addr,8);
    if (!ptr || (addr&7) || !write_allowed(addr,8)) {memory_error=1;return;}
    __atomic_store_n(ptr,v,__ATOMIC_RELEASE);
}
void guest_multi_load(Cpu *c,int q,int sz,int count,int rpt,int reg,uint64_t addr) {
    _Alignas(16) unsigned char data[64];
    if ((unsigned)q>1 || (unsigned)sz>3 || count<1 || count>4 || rpt<1 || rpt>4 ||
        count+rpt>5) {memory_error=1;return;}
    size_t n=(8u<<q)*count*rpt;
    if (n>sizeof(data)) {memory_error=1;return;}
    guest_access(addr,data,n,0);
    if (!memory_error) sl_ldm(c,q,sz,count,rpt,reg,(uintptr_t)data);
}
void guest_multi_store(Cpu *c,int q,int sz,int count,int rpt,int reg,uint64_t addr) {
    _Alignas(16) unsigned char data[64];
    size_t n=(8u<<q)*count*rpt;
    if (n>sizeof(data)) {memory_error=1;return;}
    sl_stm(c,q,sz,count,rpt,reg,(uintptr_t)data);
    guest_access(addr,data,n,1);
}
void guest_lane_store(Cpu *c,int sz,int count,int idx,int reg,uint64_t addr) {
    _Alignas(16) unsigned char data[32];
    size_t n=(size_t)count<<sz;
    if (n>sizeof(data)) {memory_error=1;return;}
    sl_sts(c,sz,count,idx,reg,(uintptr_t)data);
    guest_access(addr,data,n,1);
}
void guest_lane_load(Cpu *c,int sz,int count,int idx,int reg,uint64_t addr) {
    void *ptr=guest_pointer(addr,(size_t)count<<sz);
    if (ptr) sl_lds(c,sz,count,idx,reg,(uintptr_t)ptr);
}
void guest_replicate(Cpu *c,int q,int sz,int count,int reg,uint64_t addr) {
    void *ptr=guest_pointer(addr,(size_t)count<<sz);
    if (ptr) sl_ldr(c,q,sz,count,reg,(uintptr_t)ptr);
}
void guest_release8(uint64_t address, uint8_t value) {
    uint8_t *p = guest_pointer(address, 1);
    if (!write_allowed(address, 1)) { memory_error = 1; return; }
    if (p) __atomic_store_n(p, value, __ATOMIC_RELEASE);
}
#undef LD128
#undef ST128
#define LD128(a) load_vector(a)
#define ST128(a,v) store_vector(a,v)
#define ldx64(c,a) guest_exclusive_load64(c,a)
#define stx64(c,a,v) guest_exclusive_store64(c,a,v)
#define ldx32(c,a) guest_exclusive_load(c,a)
#define stx32(c,a,v) guest_exclusive_store(c,a,v)
#define stl8(a,v) guest_release8(a,v)
/* Horizon returns the result and value in x0/x1. The guest wrapper stores the value. */
static unsigned info_count;
void get_memory_info(Cpu *cpu) {
    uint64_t kind = cpu->x[1];
    if (info_count >= sizeof(info_order)/sizeof(info_order[0]) || kind != info_order[info_count]) {
        memory_error = 1;
        return;
    }
    if (SDK_START && kind == 11) {
        if (cpu->x[2] || cpu->x[3] != (info_count<2 ? 2+info_count : info_count-33) || cpu->x[3] >= 4) {
            memory_error = 1;
            return;
        }
        cpu->x[1] = info_entropy[cpu->x[3]];
        cpu->x[0] = 0;
        ++info_count;
        return;
    }
    if (cpu->x[2] != 0xffff8001u || cpu->x[3] != 0) {
        memory_error = 1;
        return;
    }
    uint64_t bytes = sizeof(guest_stack) + sizeof(thread_page) + mapped_bytes;
    for (size_t i = 0; i < sizeof(images)/sizeof(images[0]); ++i)
        if (images[i].mapping) bytes += images[i].size;
    if (SDK_START && kind < 16 && info_regions[kind])
        cpu->x[1] = info_regions[kind];
    else switch (kind) {
        case 16: cpu->x[1] = RESOURCE_BUDGET; break;
        case 17: cpu->x[1] = 0; break; /* No guest kernel allocations modeled yet. */
        case 21: cpu->x[1] = GUEST_BUDGET; break;
        case 28: cpu->x[1] = 0; break; /* No extra alias region. */
        case 22: cpu->x[1] = bytes; break;
        default: memory_error = 1; return;
    }
    cpu->x[0] = 0;
    ++info_count;
}
static unsigned thread_calls, query_count;
static struct GuestRegion lookup_region(uint64_t address) {
    if (address >= ADDRESS_LIMIT)
        return (struct GuestRegion){ADDRESS_LIMIT, 0, 16, 0};
    uint64_t start = 0;
    for (size_t i=0; i<sizeof(guest_regions)/sizeof(guest_regions[0]); ++i) {
        struct GuestRegion r = guest_regions[i];
        if (address < r.lo) return (struct GuestRegion){start, r.lo, 0, 0};
        if (address < r.hi) return r;
        start = r.hi;
    }
    return (struct GuestRegion){start, ADDRESS_LIMIT, 0, 0};
}

void query_memory(Cpu *cpu) {
    int on_game=game.page && cpu->tpidrro==GAME_TLR;
    uint64_t base=on_game ? game.dst : STACK_BASE;
    size_t length=on_game ? GAME_LENGTH : sizeof(guest_stack);
    struct EngineTask *owner=task_for_tls(cpu->tpidrro);
    if (owner) {base=owner->dst; length=owner->length;}
    if (length<40 || cpu->x[0]-base>length-40 || cpu->x[1]-base>length-4) {
        memory_error = 1;
        return;
    }
    struct GuestRegion r = lookup_region(cpu->x[2]);
    for (unsigned i=0;i<map_count && !r.state;i++) {
        uint64_t lo=maps[i].addr,hi=lo+maps[i].length;
        if (lo<r.lo || hi>r.hi) continue;
        if (cpu->x[2] < lo) r.hi = lo;
        else if (cpu->x[2] >= hi) r.lo = hi;
        else r = (struct GuestRegion){lo,hi,5,3};
    }
    if (worker.page && !r.state && worker.dst >= r.lo && worker.dst+4096 <= r.hi) {
        if (cpu->x[2] < worker.dst) r.hi = worker.dst;
        else if (cpu->x[2] >= worker.dst+4096) r.lo = worker.dst+4096;
        else r = (struct GuestRegion){worker.dst,worker.dst+4096,11,3};
    }
    if (game.page && !r.state && game.dst>=r.lo && game.dst+GAME_LENGTH<=r.hi) {
        if (cpu->x[2]<game.dst) r.hi=game.dst;
        else if (cpu->x[2]>=game.dst+GAME_LENGTH) r.lo=game.dst+GAME_LENGTH;
        else r=(struct GuestRegion){game.dst,game.dst+GAME_LENGTH,11,3};
    }
    for (unsigned i=0;i<task_count && !r.state;i++) {
        if (!tasks[i].length) continue;
        uint64_t lo=tasks[i].dst,hi=lo+tasks[i].length;
        if (lo<r.lo || hi>r.hi) continue;
        if (cpu->x[2]<lo) r.hi=lo;
        else if (cpu->x[2]>=hi) r.lo=hi;
        else r=(struct GuestRegion){lo,hi,11,3};
    }
    if (clock_base && !r.state && clock_base>=r.lo && clock_base+4096<=r.hi) {
        if (cpu->x[2]<clock_base) r.hi=clock_base;
        else if (cpu->x[2]>=clock_base+4096) r.lo=clock_base+4096;
        else r=(struct GuestRegion){clock_base,clock_base+4096,6,1};
    }
    if (hid_base && !r.state && hid_base>=r.lo && hid_base+sizeof(hid_memory)<=r.hi) {
        if (cpu->x[2]<hid_base) r.hi=hid_base;
        else if (cpu->x[2]>=hid_base+sizeof(hid_memory)) r.lo=hid_base+sizeof(hid_memory);
        else r=(struct GuestRegion){hid_base,hid_base+sizeof(hid_memory),6,1};
    }
    uint64_t out = cpu->x[0];
    guest_store(out, r.lo, 8);
    guest_store(out + 8, r.hi - r.lo, 8);
    guest_store(out + 16, r.state, 8);
    guest_store(out + 24, r.perm, 8);
    guest_store(out + 32, 0, 8);
    cpu->x[0] = cpu->x[1] = 0;
    ++query_count;
    if (r.lo == STACK_BASE && !thread_calls) {
        thread_calls++;
        record_status("QueryMemory stack bytes", r.hi - r.lo);
    }
    if (!cpu->x[2]) record_status("QueryMemory low gap bytes", r.hi - r.lo);
}
void get_thread_priority(Cpu *cpu) {
    if (thread_calls != 1 || cpu->x[1] != THREAD_HANDLE) {
        memory_error = 1;
        return;
    }
    cpu->x[0] = 0;
    cpu->x[1] = MAIN_PRIORITY;
    thread_calls++;
    record_status("GetThreadPriority", MAIN_PRIORITY);
}
// Some game workers supply stacks from writable module data instead of the heap.
static int valid_module_stack(uint64_t src,uint64_t n) {
    struct GuestRegion r=lookup_region(src);
    if (!n || ((src|n)&4095) || r.state!=4 || r.perm!=3 || n>r.hi-src ||
        !write_allowed(src,n)) return 0;
    for (unsigned i=0;i<task_count;i++) {
        const struct EngineTask *t=&tasks[i];
        if (src<t->src+t->length && t->src<src+n) return 0;
    }
    return 1;
}
static int map_engine_stack(Cpu *cpu) {
    if (task_count>=ENGINE_COUNT) return 0;
    uint64_t dst=cpu->x[0],src=cpu->x[1],n=cpu->x[2];
    if (dst!=expected_tasks[task_count].dst || src!=expected_tasks[task_count].src ||
        n!=expected_tasks[task_count].length || !n || ((dst|src|n)&4095) ||
        dst<info_regions[14] || dst+n>info_regions[14]+info_regions[15]) return 0;
    if (valid_module_stack(src,n)) {
        for (unsigned i=0;i<sizeof(images)/sizeof(*images);i++) {
            struct Image *img=&images[i];
            if (!img->mapping || n>img->size || src-img->base>img->size-n) continue;
            struct EngineTask *t=&tasks[task_count++];
            t->dst=dst; t->src=src; t->length=n;
            forget_pages();
            t->page=(unsigned char *)img->mapping+(src-img->base);
            cpu->x[0]=0;
            record_status("module stack bytes",n);
            return 1;
        }
        return 0;
    }
    for (unsigned i=0;i<map_count;i++) {
        const struct Mapping *m=&maps[i];
        if (n>m->length || src-m->addr>m->length-n) continue;
        struct EngineTask *t=&tasks[task_count++];
        t->dst=dst; t->src=src; t->length=n;
        forget_pages();
        t->page=pool+m->offset+(src-m->addr);
        cpu->x[0]=0;
        record_status("engine stack bytes",n);
        return 1;
    }
    return 0;
}
void map_worker_stack(Cpu *cpu) {
    if (game_running) { if (!map_engine_stack(cpu)) memory_error=1; return; }
    uint64_t dst=cpu->x[0], src=cpu->x[1];
    if (game_entered) {
        if (game.page || !GAME_LENGTH || cpu->x[2]!=GAME_LENGTH || dst!=GAME_DST ||
            src!=GAME_SRC || lookup_region(dst).state || lookup_region(dst).hi-dst<GAME_LENGTH) {
            memory_error=1; return;
        }
        for (unsigned i=0;i<map_count;i++) {
            const struct Mapping *m=&maps[i];
            if (m->length>=GAME_LENGTH && src-m->addr<=m->length-GAME_LENGTH) {
                game.src=src; game.dst=dst;
                forget_pages();
                game.page=pool+m->offset+(src-m->addr);
                cpu->x[0]=0;
                record_status("GameThread stack bytes",GAME_LENGTH);
                return;
            }
        }
        memory_error=1; return;
    }
    if (worker.page || cpu->x[2]!=4096 || ((dst|src)&4095) ||
        dst < info_regions[14] || dst+4096 > info_regions[14]+info_regions[15] ||
        lookup_region(dst).state || lookup_region(src).state != 4) {
        memory_error=1; return;
    }
    worker.page=guest_pointer(src,4096);
    forget_pages();
    worker.dst=dst;
    worker.src=src;
    cpu->x[0]=0;
    record_status("worker stack mapped", (int)dst);
}
void create_worker(Cpu *cpu) {
    if (game_running) {
        if (!task_count) {memory_error=1;return;}
        unsigned i=task_count-1;
        struct EngineTask *t=&tasks[i];
        if (t->handle || cpu->x[1]!=expected_tasks[i].entry || cpu->x[2]!=expected_tasks[i].arg ||
            cpu->x[3]!=t->dst+t->length-32 || cpu->x[4]!=expected_tasks[i].priority) {
            memory_error=1; return;
        }
        t->entry=cpu->x[1]; t->arg=cpu->x[2]; t->sp=cpu->x[3];
        t->priority=cpu->x[4]; t->core=cpu->x[5];
        cpu->x[1]=t->handle=i ? 0x130+i : 0x12f;
        cpu->x[0]=0;
        record_status("engine CreateThread",t->handle);
        return;
    }
    if (game_entered) {
        if (!game.page || game.handle || cpu->x[1]!=GAME_ENTRY || cpu->x[2]!=GAME_ARG ||
            cpu->x[3]!=game.dst+GAME_LENGTH-32 || cpu->x[4]!=44 || cpu->x[5]!=0xfffffffeu) {
            memory_error=1; return;
        }
        game.entry=cpu->x[1]; game.arg=cpu->x[2]; game.sp=cpu->x[3];
        game.priority=cpu->x[4]; game.core=cpu->x[5];
        cpu->x[1]=game.handle=0x112;
        cpu->x[0]=0;
        record_status("GameThread priority",game.priority);
        return;
    }
    if (!worker.page || worker.handle || lookup_region(cpu->x[1]).perm != 5 ||
        cpu->x[3] != worker.dst+4096-32 || cpu->x[4] >= 64 || cpu->x[5] >= 3) {
        memory_error=1; return;
    }
    worker.entry=cpu->x[1]; worker.arg=cpu->x[2]; worker.sp=cpu->x[3];
    worker.priority=cpu->x[4]; worker.core=cpu->x[5];
    cpu->x[1]=worker.handle=0x108;
    cpu->x[0]=0;
    record_status("CreateThread priority",worker.priority);
}
void set_worker_core(Cpu *cpu) {
    if (game_running && cpu->x[0]==game.handle) {
        if (cpu->x[1]!=1 || cpu->x[2]!=7) {memory_error=1;return;}
        game.core=cpu->x[1]; game.mask=cpu->x[2]; cpu->x[0]=0;
        return;
    }
    if (game_running) {
        for (unsigned i=0;i<task_count;i++) {
            struct EngineTask *t=&tasks[i];
            if (t->handle!=cpu->x[0]) continue;
            if ((cpu->x[1]!=expected_tasks[i].core && !((i==19 || i==20) && !t->mask && cpu->x[1]==UINT32_MAX)) || cpu->x[2]!=expected_tasks[i].mask) break;
            t->core=cpu->x[1]; t->mask=cpu->x[2];
            cpu->x[0]=0;
            return;
        }
        memory_error=1;return;
    }
    if (!worker.id || cpu->x[0]!=worker.handle || cpu->x[1]>=3 ||
        (cpu->x[2] & ~info_regions[0]) || !(cpu->x[2] & (1u<<cpu->x[1]))) {
        memory_error=1; return;
    }
    worker.core=cpu->x[1]; worker.mask=cpu->x[2];
    cpu->x[0]=0;
    record_status("worker core mask",worker.mask);
}
void get_thread_id(Cpu *cpu) {
    for (unsigned i=0;i<task_count;i++) {
        if (tasks[i].handle && cpu->x[1]==tasks[i].handle) {
            cpu->x[1]=tasks[i].id=4+i;
            cpu->x[0]=0; return;
        }
    }
    if (game.handle && cpu->x[1]==game.handle) {
        cpu->x[0]=0; cpu->x[1]=game.id=3; return;
    }
    if (worker.handle && cpu->x[1]==worker.handle) {
        cpu->x[1]=worker.id=2;
        cpu->x[0]=0;
        return;
    }
    if (thread_calls != 2 || cpu->x[1] != THREAD_HANDLE) {
        memory_error = 1;
        return;
    }
    cpu->x[0] = 0;
    cpu->x[1] = 1; /* Stable guest ID for the single modeled thread. */
    thread_calls++;
    record_status("GetThreadId", cpu->x[1]);
}
/* One modeled service-manager session. No host port is opened. */
static unsigned sm_session;
void connect_named_port(Cpu *cpu) {
    const char *name = guest_pointer(cpu->x[1], 4);
    if (!name || sm_session || memcmp(name, "sm:", 4)) {
        memory_error = 1;
        return;
    }
    sm_session = 0x102;
    cpu->x[0] = 0;
    cpu->x[1] = sm_session;
    record_status("ConnectToNamedPort sm:", sm_session);
}
/* Startup-only TIPC and CMIF. Object IDs are scoped to their session. */
static unsigned ipc_count, registered_client;
static struct Session {
    char name[8];
    unsigned handle, queried, domain, child, closing, closed;
} sessions[10];
static unsigned focus_settings, closed_count, time_handle, pctl_initialized;
static struct Session *find_session(unsigned h) {
    if (!h) return NULL;
    for (unsigned i=0;i<10;i++)
        if (sessions[i].handle==h && !sessions[i].closed) return &sessions[i];
    return NULL;
}
static int gpu_transfer_ready;
static unsigned offline_closed, pak_queries, transfer_ready;
void close_session(Cpu *cpu) {
    if (game_running) {
        if (gpu_transfer_ready==1 && cpu->x[0]==0x195) {
            gpu_transfer_ready=2;
            cpu->x[0]=0;
            return;
        }
#ifdef AUDIO_STAGE
#ifdef STREAM_STAGE
        const unsigned retired[]={0x13d,0x1b6,0x1b7,0x1b8,0x132,0x133,0x134,0x135,0x136,0x137,0x151};
        if (offline_closed>=5 && offline_closed<5+sizeof(retired)/sizeof(*retired) && cpu->x[0]==retired[offline_closed-5]) {
            ++offline_closed;cpu->x[0]=0;return;
        }
#endif
        if (offline_closed==3 && cpu->x[0]==0x1b1) {++offline_closed;cpu->x[0]=0;return;}
        if (offline_closed==4 && cpu->x[0]==0x1b3) {++offline_closed;cpu->x[0]=0;return;}
#endif
        const unsigned handles[]={0x117,0x11a,0x12d};
        if (offline_closed>=3 || cpu->x[0]!=handles[offline_closed] ||
            (offline_closed==2 && !transfer_ready)) {memory_error=1;return;}
        ++offline_closed;
        cpu->x[0]=0;
        return;
    }
    struct Session *s=find_session(cpu->x[0]);
    if (!s || !s->closing || s->child || s->domain) { memory_error=1; return; }
    s->closed=1;
    closed_count++;
    record_status("CloseHandle",s->handle);
    cpu->x[0]=0;
}

static uint64_t utc_rule;
static int timezone_request(const uint32_t *m,uint32_t *out) {
    out[8]=0x4f434653;
    if (m[0]==6 && m[1]==12 && m[4]==0x100001 && m[5]==2 &&
        m[8]==0x49434653 && m[9]==1 && !m[10]) {
        out[1]=23; out[12]=0x435455;
        return 1;
    }
    if (m[2]!=0x4000 || m[9]!=2 || m[12]!=0x49434653 || m[13]!=1) return 0;
    uint64_t addr=m[3] | ((uint64_t)((m[4]>>2)&7)<<36) | ((uint64_t)(m[4]>>28)<<32);
    if (m[0]==0x1000006 && m[1]==21 && m[14]==4 && m[16]==0x435455) {
        struct GuestRegion r=lookup_region(addr);
        if (r.state!=4 || r.hi-addr<16384 || !write_allowed(addr,16384)) return 0;
        for (unsigned i=0;i<16384;i+=4096) {
            void *ptr=guest_pointer(addr+i,4096);
            if (!ptr) return 0;
            memset(ptr,0,4096);
        }
        ST32(addr+4,1);
        ST32(addr+8,4);
        utc_rule=addr;
        out[1]=14;
        return 1;
    }
    /* The startup call converts Unix timestamp zero with our UTC rule. */
    if (m[0]==0x100006 && m[1]==14 && m[14]==100 && addr && addr==utc_rule && !m[16] && !m[17]) {
        out[1]=22;
        out[12]=1970u|(1u<<16)|(1u<<24);
        out[14]=4;
        out[16]=0x435455;
        record_status("UTC calendar conversion",0);
        return 1;
    }
    return 0;
}
static int service_request(struct Session *s, const uint32_t *m, uint32_t *out) {
    if (s->closing) return 0;
    if (m[0]==2 && !m[1] && !s->child && !s->domain && s->queried) {
        s->closing=1;
        return 1;
    }
    if (s->handle==0x110 && s->child && s->domain &&
        (m[0]!=6 || (m[5]==s->child && m[1]==12))) return timezone_request(m,out);
    if (m[0]!=6 || !s->domain) return 0;
    if (m[1]==8 && m[4]==2) {
        if (s->child && m[5]==s->child) s->child=0;
        else if (!s->child && m[5]==s->domain) s->domain=0;
        else return 0;
        return 1;
    }
    out[8]=0x4f434653;
    if (s->handle>=0x10c && s->handle<=0x10f && m[1]==0x8000000eu &&
        m[2]==1 && m[8]==0x180001 && m[9]==s->domain && !s->child &&
        m[12]==0x49434653 && m[13]==1 && m[14]==1) {
        out[1]=15; out[4]=1; out[12]=s->child=2;
        return 1;
    }
    if (m[1]!=12 || m[4]!=0x100001 || m[8]!=0x49434653 || m[9]!=1) return 0;
    if (s->handle==0x10c && s->child && m[5]==s->child && m[10]==1 && !pctl_initialized) {
        pctl_initialized=1; out[1]=14;
        return 1;
    }
    if (s->handle!=0x110 || m[5]!=s->domain) return 0;
    if (m[10]==3 && !s->child) {
        out[1]=15; out[4]=1; out[12]=s->child=2;
    } else if (m[10]==20 && s->child && !time_handle) {
        out[1]=0x8000000cu; out[2]=2; out[3]=time_handle=0x111;
        record_status("time shared memory handle",time_handle);
    } else return 0;
    return 1;
}

enum FocusStep { NO_EVENT, EVENT_READY, WAIT_COMPLETE, MESSAGE_READ, FOCUSED, FOREGROUND };
static enum FocusStep focus;
static unsigned object_count, resource_id, exit_policy, events[2];
static int applet_request(const uint32_t *m, uint32_t *out) {
    static const unsigned commands[] = {20,11,0,1,2,3,4,1000};
    unsigned obj=m[5], cmd=m[10];
    if (focus==FOREGROUND && obj==6 && m[0]==6 && m[1]==13 && m[8]==0x49434653 && m[9]==1) {
        if (!focus_settings && cmd==13 && m[4]==0x130001 && m[12]==65536)
            focus_settings=1;
        else if (focus_settings==1 && cmd==16 && m[4]==0x110001 && !m[12])
            focus_settings=2;
        else return 0;
        out[1]=14; out[8]=0x4f434653;
        return 1;
    }
    if (m[0]!=6 || m[1]!=12 || m[4]!=0x100001 || m[8]!=0x49434653 ||
        m[9]!=1 || obj<2 || obj>2+object_count) return 0;
    out[8]=0x4f434653;
    if (obj==2 && object_count<8 && cmd==commands[object_count]) {
        out[1]=15; out[4]=1; out[12]=3+object_count++;
    } else if (obj==7 && cmd==1) {
        out[1]=16; out[12]=resource_id=1;
    } else if (obj==5 && cmd==0 && focus==NO_EVENT) {
        out[1]=0x8000000cu; out[2]=2; out[3]=0x109;
        focus=EVENT_READY;
    } else if (obj==5 && cmd==1 && focus==WAIT_COMPLETE) {
        out[1]=15; out[12]=15; /* FocusStateChanged */
        focus=MESSAGE_READ;
    } else if (obj==5 && cmd==9 && focus==MESSAGE_READ) {
        out[1]=15; out[12]=1;
        focus=FOCUSED;
    } else if (obj==7 && cmd==10 && focus==FOCUSED) {
        out[1]=14;
        focus=FOREGROUND;
        record_status("guest foreground granted",0);
    } else if (obj==5 && cmd==900) {
        exit_policy=1; out[1]=14;
    } else if ((obj==6 && cmd==91) || (obj==3 && cmd==130)) {
        unsigned index=obj==3;
        if (events[index]) return 0;
        out[1]=0x8000000cu; out[2]=2;
        out[3]=events[index]=0x106+index;
        record_status("applet event handle",out[3]);
    } else return 0;
    return 1;
}
void send_sync(Cpu *cpu) {
    uint32_t m[64], out[64] = {0};
    memcpy(m, thread_page, sizeof(m));
    unsigned h = (unsigned)cpu->x[0];
    if (sm_session && h == sm_session) {
        if (m[0] == 16 && m[1] == 0x80000000u && m[2] == 1 && !registered_client) {
            registered_client = 1;
            out[1] = 1;
            record_status("sm RegisterClient", 0);
        } else if (registered_client && m[0] == 17 && m[1] == 2) {
            static const char names[10][8] = {"lm","apm","appletOE","aoc:u","ectx:aw","pctl","pctl:s","pctl:a","pctl:r","time:u"};
            static const char *labels[] = {"sm lm","sm apm","sm appletOE","sm aoc:u","sm ectx:aw","sm pctl","sm pctl:s","sm pctl:a","sm pctl:r","sm time:u"};
            unsigned i = 0;
            while (i < 10 && memcmp(m+2, names[i], 8)) ++i;
            if (i == 10 || sessions[i].handle) goto fail;
            memcpy(sessions[i].name, names[i], 8);
            sessions[i].handle = (i<3 ? 0x103 : 0x107) + i;
            out[1] = 0x80000001u;
            out[2] = 1u << 5; /* One moved handle. */
            out[3] = sessions[i].handle;
            record_status(labels[i], out[3]);
        } else goto fail;
    } else {
        struct Session *session = find_session(h);
        if (!session || session->closing || h==0x104 || h==0x10a) goto fail;
        if (h == 0x105 && session->child) {
            if (!applet_request(m,out)) goto fail;
        } else if (m[0] == 7 && m[1] == 8 && m[4] == 0x49434653 && m[5] == 1) {
            out[1] = 11;
            out[4] = 0x4f434653;
            if (m[6] == 3 && !session->queried) {
                session->queried = 1;
                out[8] = 1024;
            } else if (!m[6] && session->queried && !session->domain) {
                out[8] = session->domain = 1;
            } else goto fail;
        } else if (h>=0x10b) {
            if (!service_request(session,m,out)) goto fail;
        } else if (m[0] == 6 && m[1] == 0x8000000e && session->domain && !session->child &&
                   m[8] == 0x180001 && m[9] == session->domain &&
                   m[12] == 0x49434653 && m[13] == 1 && !m[14]) {
            if (h == 0x103 ? m[2] != 1 : (m[2] != 3 || m[5] != 0xffff8001u)) goto fail;
            out[1] = 15;
            out[4] = 1;
            out[8] = 0x4f434653;
            out[12] = session->child = 2;
            record_status(h == 0x103 ? "lm logger object" : "applet proxy object", out[12]);
        } else goto fail;
    }
    memcpy(thread_page, out, sizeof(out));
    cpu->x[0] = 0;
    ++ipc_count;
    return;
fail:
    record_status("unexpected IPC", ipc_count);
    memory_error = 1;
}
void map_clock(Cpu *cpu) {
    uint64_t addr=cpu->x[1];
    if (cpu->x[0]==0x192) {
        struct GuestRegion range=lookup_region(addr);
        if (hid_base || !addr || addr!=HID_BASE || (addr&4095) || cpu->tpidrro!=GAME_TLR ||
            cpu->x[2]!=sizeof(hid_memory) || cpu->x[3]!=1 || range.state ||
            range.hi-addr<sizeof(hid_memory) || (clock_base && addr<clock_base+4096 &&
            clock_base<addr+sizeof(hid_memory))) {memory_error=1;return;}
        memset(hid_memory,0,sizeof(hid_memory));
        hid_base=addr;
        cpu->x[0]=0;
        record_status("HID shared bytes",sizeof(hid_memory));
        return;
    }
    if (!time_handle || cpu->x[0]!=time_handle || clock_base || !addr || (addr&4095) ||
        cpu->x[2]!=4096 || cpu->x[3]!=1 || lookup_region(addr).state ||
        addr==worker.dst || addr==info_regions[2] || addr==CHILD_TLR) {
        memory_error=1;
        return;
    }
    clock_base=addr;
    cpu->x[0]=0;
    record_status("time mapped read-only",4096);
}
#ifdef FF_LOADED_CODE
// The translated blocks and their dispatcher live in game.so, loaded into direct memory
// by port/live/elf_loader.c (port/live/game_entry.c); the eboot keeps only the runtime.
#include "elf_loader.h"
void *ff_export_lookup(const char *name, void *context);
static void (*loaded_entry)(Cpu *);
static void init_entry(Cpu *c) { loaded_entry(c); }
static int load_game_code(void) {
    struct FfModule module;
    char error[64];
    int rc = ff_load_module(IMAGE_DIR "game.so", ff_export_lookup, NULL, &module, error, sizeof(error));
    if (rc) { record_status(error, rc); return 0; }
    loaded_entry = (void (*)(Cpu *))ff_module_symbol(&module, "ff_init_entry");
    if (!loaded_entry) { record_status("game.so has no ff_init_entry", -1); return 0; }
    return 1;
}
#else
#include "entry.inc"
#endif

/* Deterministic two-context schedule for the observed SDK startup. The
 * dispatcher yields with pc pointing to the service instruction. */
static int at_service(Cpu *cpu, unsigned number) {
    return !memory_error && LD32(cpu->pc) == (0xd4000001u | (number << 5));
}
static void resume_guest(Cpu *cpu, uint32_t result) {
    cpu->x[0]=result;
    cpu->pc+=4;
    INIT_ENTRY(cpu);
}
static int waiting_on(Cpu *cpu, unsigned event) {
    return at_service(cpu,24) && cpu->x[3]==UINT64_MAX &&
           cpu->x[2]==(event ? 1u : 0u) && (!event || LD32(cpu->x[1])==event);
}
static unsigned active_module, extra_count, in_constructor;
void extra_enter(unsigned module,uint64_t address) {
    if (module>=2 || module!=active_module || in_constructor ||
        extra_count>=extra_modules[module][2] ||
        LD64(extra_modules[module][1]+8*extra_count)!=address) { memory_error=1; return; }
    in_constructor=1;
}
void extra_returned(unsigned module) {
    if (module!=active_module || !in_constructor) { memory_error=1; return; }
    ++extra_count;
    in_constructor=0;
}
void game_entry(Cpu *c) {
    if (game_entered || active_module!=2 || c->x[30]!=0x700a510ee4ull) {memory_error=1;return;}
    game_entered=1;
    record_status("entered nnMain",0x352f160);
}
void game_thread_entry(Cpu *c) {
    if (!game_entered || game_running || c->tpidrro!=GAME_TLR ||
        LD64(GAME_TLR+0x1f8)!=game.arg) {memory_error=1;return;}
    game_running=1;
    record_status("entered GameThread",0x352f1f0);
}
// Pages captured from the extracted tree. Never substitute zeroes on a cache miss.
static unsigned char *rom_data;
#define ROM_PAGES (sizeof(rom_pages)/sizeof(rom_pages[0]))
static uint64_t data_digest(const unsigned char *data,size_t size) {
    uint64_t digest=14695981039346656037ull;
    for (size_t j=0;j<size;++j) digest=(digest^data[j])*1099511628211ull;
    return digest;
}
static int load_rom(void) {
    int fd=open(IMAGE_DIR "rom.bin",O_RDONLY);
    if (fd<0) {record_status("RomFS cache open",fd);return 0;}
    struct stat st;
    size_t size=ROM_PAGES*4096;
    if (fstat(fd,&st) || (uint64_t)st.st_size!=size) {close(fd);record_status("RomFS cache size",-1);return 0;}
#ifdef __FreeBSD__
    void *p=read_direct(fd,size);
    close(fd);
    if (!p) {record_status("RomFS cache read",-1);return 0;}
#else
    void *p=mmap(NULL,size,PROT_READ,MAP_PRIVATE,fd,0);
    close(fd);
    if (p==MAP_FAILED) {record_status("RomFS cache mapping",-1);return 0;}
#endif
    if (data_digest(p,size)!=ROM_DIGEST) {
        record_status("RomFS cache mismatch",-1);
#ifndef __FreeBSD__
        munmap(p,size);
#endif
        return 0;
    }
    rom_data=p;
    return 1;
}
static int rom_copy(void *buffer, uint64_t offset, size_t size) {
    if (!rom_data || !size || size>4096 || offset>ROM_SIZE || size>ROM_SIZE-offset) return 0;
    unsigned char *dst=buffer;
    while (size) {
        size_t i=0,hi=ROM_PAGES;
        uint64_t base=offset&~4095ull;
        while (i<hi) {
            size_t mid=i+(hi-i)/2;
            if (rom_pages[mid]<base) i=mid+1;
            else hi=mid;
        }
        if (i==ROM_PAGES || rom_pages[i]!=base) return 0;
        size_t within=offset-base, n=4096-within;
        if (n>size) n=size;
        memcpy(dst,rom_data+i*4096+within,n);
        offset+=n; dst+=n; size-=n;
    }
    return 1;
}
struct RomSession {
    unsigned handle, queried, domain, clones, initialized, storage, reads, command;
};
static struct RomSession fs;
static int rom_request(unsigned h,const uint32_t *m,uint32_t *reply) {
    const uint32_t in=0x49434653, ok=0x4f434653;
    if (h==sm_session && registered_client && !fs.handle && m[0]==17 && m[1]==2 &&
        !memcmp(m+2,"fsp-srv",8)) {
        reply[1]=0x80000001; reply[2]=32; reply[3]=fs.handle=0x113;
        record_status("fsp-srv session",fs.handle);
        return 1;
    }
    if (!fs.handle || h!=fs.handle+fs.clones) return 0;
    if (m[0]==7 && m[1]==8 && m[4]==in && m[5]==1) {
        reply[1]=11; reply[4]=ok;
        if (m[6]==3 && !fs.queried) { fs.queried=1; reply[8]=1024; }
        else if (!m[6] && fs.queried && !fs.domain) reply[8]=fs.domain=1;
        else if (m[6]==2 && fs.domain && fs.clones<2) {
            ++fs.clones;
            reply[1]=0x8000000a; reply[2]=32; reply[3]=h+1;
        } else return 0;
        return 1;
    }
    if (fs.clones!=2) return 0;
    reply[1]=14; reply[8]=ok;
    if (!fs.initialized) {
        if (m[0]!=6 || m[1]!=0x8000000e || m[2]!=1 || m[8]!=0x180001 ||
            m[9]!=fs.domain || m[12]!=in || m[13]!=1 || m[14]!=1) return 0;
        fs.initialized=1;
        return 1;
    }
    if (m[0]==6 && m[1]==12 && m[4]==0x100001 && m[8]==in && m[9]==1) {
        if (m[5]==fs.domain && m[10]==1005) { reply[1]=15; return 1; }
        if (m[5]==fs.domain && m[10]==200 && !fs.storage) {
            reply[1]=15; reply[4]=1; reply[12]=fs.storage=2;
            record_status("RomFS storage opened",fs.storage);
            return 1;
        }
        if (fs.storage && m[5]==fs.storage && m[10]==4) {
            reply[1]=16; reply[12]=(uint32_t)ROM_SIZE; reply[13]=ROM_SIZE>>32;
            return 1;
        }
    }
    if (!fs.storage) return 0;
    if (m[0]==6 && m[1]==8 && m[4]==2 && m[5]==fs.storage) {
        fs.storage=0;
        return 1;
    }
    if (m[0]!=0x1000006 || m[1]!=16 || m[8]!=0x200001 || m[9]!=fs.storage ||
        m[12]!=in || m[13]!=1 || m[14]!=0 || m[18]!=m[2] || m[19] ||
        !m[2] || m[2]>0x800000 || (m[4]&0x0fffffe0)) return 0;
    uint64_t address=m[3] | ((uint64_t)(m[4]>>28)<<32) | ((uint64_t)((m[4]>>2)&7)<<36);
    uint64_t offset=m[16] | ((uint64_t)m[17]<<32);
    size_t size=m[2];
    if (size>4096 && fs.reads<7) return 0;
    // Validate the complete destination and cache coverage before writing.
    for (unsigned pass=0;pass<2;pass++) {
        for (size_t pos=0;pos<size;) {
            uint64_t at=address+pos;
            size_t n=4096-(at&4095);
            if (n>size-pos) n=size-pos;
            if (at<address || offset+pos<offset || !write_allowed(at,n)) return 0;
            if (!(game.page && at-game.dst<=GAME_LENGTH-n) &&
                at-info_regions[2]>=info_regions[3]) return 0;
            void *dst=guest_pointer(at,n);
            if (!dst) return 0;
            unsigned char scratch[4096];
            if (!rom_copy(pass ? dst : scratch,offset+pos,n)) {
                record_status("RomFS unavailable page",(int)((offset+pos)>>12));
                return 0;
            }
            pos+=n;
        }
    }
    ++fs.reads;
    if (offset==COMMAND_OFFSET && size==COMMAND_SIZE) {
        fs.command=1;
        record_status("UECommandLine.txt bytes",size);
    }
    return 1;
}
static int run_filesystem(Cpu *task) {
    for (unsigned count=0;count<18;count++) {
        if (task->tpidrro!=GAME_TLR || !at_service(task,0x21)) return 0;
        uint32_t m[64], reply[64]={0};
        memcpy(m,game_tls,sizeof(m));
        if (!rom_request(task->x[0],m,reply)) {
            record_status("unexpected GameThread IPC",count);
            return 0;
        }
        memcpy(game_tls,reply,sizeof(reply));
        ++ipc_count;
        resume_guest(task,0);
    }
    if (fs.reads!=7 || !fs.command || !at_service(task,0x21) || task->x[0]!=0x10a ||
        task->tpidrro!=GAME_TLR || LD32(GAME_TLR)!=6 || LD32(GAME_TLR+32)!=0x49434653 ||
        LD32(GAME_TLR+40)!=2) return 0;
    record_status("RomFS reads",fs.reads);
    record_status("GameThread reached aoc:u",task->x[0]);
    return 1;
}
void pak_search(Cpu *task) {
    static const uint16_t pattern[]={'*','.','p','a','k',0};
    if (task->tpidrro!=GAME_TLR || !game_running || !game.page) {memory_error=1;return;}
    uint64_t str=LD64(task->x[2]);
    void *text=guest_pointer(str,sizeof(pattern));
    if (!text || memcmp(text,pattern,sizeof(pattern))) {memory_error=1;return;}
    record_status("UE search *.pak",++pak_queries);
}

// Only the validated startup requests are supported. Compare the entire TLS
// command area before returning its offline response to the guest.
static int run_offline_startup(Cpu *task) {
    for (size_t i=0;i<sizeof(offline_ipc)/sizeof(offline_ipc[0]);i++) {
        if (i==27) {
            if (!at_service(task,0x15) || task->x[1]!=0x7007cc2000ull ||
                task->x[2]!=0x5e0000 || task->x[3] || offline_closed!=2) return 0;
            transfer_ready=1;
            task->x[1]=0x12d;
            resume_guest(task,0);
        }
        if (!at_service(task,0x21) || task->tpidrro!=GAME_TLR ||
            task->x[0]!=offline_ipc[i].handle ||
            memcmp(game_tls,offline_ipc[i].request,sizeof(offline_ipc[i].request))) {
            record_status("offline IPC mismatch",i);
            return 0;
        }
        if (i==1) record_status("aoc:u empty add-on list",0);
        if (i==5) record_status("nifm:u offline",0);
        if (i==28) record_status("bsd:s offline startup",0);
        if (i==34) record_status("acc:u0 startup",0);
        memcpy(game_tls,offline_ipc[i].reply,sizeof(offline_ipc[i].reply));
        ++ipc_count;
        resume_guest(task,0);
    }
    if (!pak_queries || offline_closed!=3 || !at_service(task,4) ||
        task->x[0]!=expected_tasks[0].dst || task->x[1]!=0x1a00a51000ull || task->x[2]!=0x100000) return 0;
    record_status("next thread stack requested",task->x[2]);
    return 1;
}
static int read_archives(Cpu *owner,unsigned start,unsigned end) {
    static const char *files[]={"global.utoc","FFRS-Switch.pak","FFRS-Switch.utoc","FFRS-Switch.ucas"};
    struct EngineTask *worker=task_for_tls(owner->tpidrro);
    unsigned char *tls=owner->tpidrro==GAME_TLR ? game_tls : worker ? worker->tls : NULL;
    unsigned total=0;
    if (end>sizeof(archive_reads)/sizeof(archive_reads[0])) return 0;
    for (unsigned i=start;i<end;i++) {
        if (!at_service(owner,0x21) || !tls || owner->x[0]!=0x115) {
            record_status("archive index",i); record_status("archive stop",owner->pc); return 0;
        }
        uint32_t m[64],out[64]={0};
        memcpy(m,tls,sizeof(m));
        uint64_t dst=m[3]|((uint64_t)(m[4]>>28)<<32)|((uint64_t)((m[4]>>2)&7)<<36);
        uint64_t off=m[16]|((uint64_t)m[17]<<32);
        if (dst!=archive_reads[i][0] || off!=archive_reads[i][1] || m[2]!=archive_reads[i][2] ||
            !rom_request(owner->x[0],m,out)) {record_status("archive read failed",i);return 0;}
        total+=m[2];
        if (i==0 || i==5 || i==8 || i==14) record_status(files[(i>=5)+(i>=8)+(i>=14)],m[2]);
        memcpy(tls,out,sizeof(out));
        ++ipc_count;
        resume_guest(owner,0);
    }
    record_status("archive bytes read",total);
    return 1;
}
static int run_archives(Cpu *owner) {
    map_worker_stack(owner);
    resume_guest(owner,0);
    if (!at_service(owner,13) || task_count!=1 || owner->x[0]!=0x12f || owner->x[1]!=46) return 0;
    struct EngineTask *t=&tasks[0];
    t->priority=owner->x[1];
    resume_guest(owner,0);
    if (!at_service(owner,9) || owner->x[0]!=t->handle || t->id!=4) return 0;
    Cpu aoc={0};
    aoc.pc=t->entry; aoc.x[0]=t->arg; aoc.sp=t->sp; aoc.tpidrro=ENGINE_TLR;
    INIT_ENTRY(&aoc);
    if (!at_service(&aoc,26) || aoc.x[0]!=game.handle || aoc.x[2]!=t->handle) return 0;
    uint64_t lock=aoc.x[1];
    resume_guest(owner,0);
    if (!at_service(owner,27) || owner->x[0]!=lock || LD32(lock)!=(game.handle|0x40000000u)) return 0;
    ST32(lock,t->handle);
    resume_guest(&aoc,0);
    const char *name=guest_pointer(t->arg+0x180,29);
    if (!name || memcmp(name,"Nintendo AddOnContent Thread",29) ||
        LD64(ENGINE_TLR+0x1f8)!=t->arg || t->core!=1 || t->mask!=7) return 0;
    record_status("Nintendo AddOnContent Thread",t->handle);
    const unsigned cmds[]={10,2,3};
    for (unsigned i=0;i<3;i++) {
        if (!at_service(&aoc,0x21) || aoc.x[0]!=0x10a || aoc.tpidrro!=ENGINE_TLR ||
            LD32(ENGINE_TLR+32)!=0x49434653 || LD32(ENGINE_TLR+36)!=1 ||
            LD32(ENGINE_TLR+40)!=cmds[i]) return 0;
        uint32_t reply[64]={0,11,0,0,0x4f434653};
        if (!i) {reply[1]=0x8000000a; reply[2]=2; reply[3]=0x130;}
        memcpy(t->tls,reply,sizeof(reply));
        ++ipc_count;
        resume_guest(&aoc,0);
    }
    if (!waiting_on(&aoc,0x130) || aoc.sp!=AOC_SP || memcmp(aoc_regs,aoc.x,sizeof(aoc_regs))) return 0;
    record_status("add-on thread waiting",0x130);
    resume_guest(owner,0);
    if (!read_archives(owner,0,15)) return 0;
    return at_service(owner,13) && owner->x[0]==game.handle && owner->x[1]==43 && fs.reads==22;
}
// Each worker owns its own TLS, stack and suspended CPU state.
static unsigned core_checks;
void check_core_mask(Cpu *c) {
    if (c->tpidrro!=GAME_TLR || c->x[0] || c->x[1]!=game.core || c->x[2]!=game.mask ||
        LD32(LD64(c->sp))!=game.core || LD64(LD64(c->sp+8))!=game.mask) {
        memory_error=1;
        return;
    }
    ++core_checks;
    record_status("GetThreadCoreMask core",game.core);
    record_status("GetThreadCoreMask mask",game.mask);
}
// Respond only to the offline service initialization sequence.
struct SslStartup { unsigned handle, queried, domain, clone, version; };
static int ssl_start_request(struct SslStartup *s, unsigned h, const uint32_t *m, uint32_t *out) {
    if (!s->handle) {
        if (h!=sm_session || !registered_client || m[0]!=17 || m[1]!=2 ||
            memcmp(m+2,"ssl:s\0\0",8)) return 0;
        out[1]=0x80000001; out[2]=32; out[3]=s->handle=0x180;
        return 1;
    }
    if (h!=(s->clone ? s->clone : s->handle) || s->version) return 0;
    if (!s->domain) {
        if (m[0]!=7 || m[1]!=8 || m[4]!=0x49434653 || m[5]!=1 ||
            m[6]!=(s->queried ? 0u : 3u)) return 0;
        out[1]=11; out[4]=0x4f434653;
        if (s->queried) out[8]=s->domain=1;
        else { s->queried=1; out[8]=1024; }
        return 1;
    }
    if (!s->clone) {
        if (m[0]!=7 || m[1]!=8 || m[4]!=0x49434653 || m[5]!=1 || m[6]!=2) return 0;
        out[1]=0x8000000a; out[2]=32; out[3]=s->clone=h+1; out[4]=0x4f434653;
        return 1;
    }
    if (m[0]!=6 || m[1]!=13 || m[4]!=0x140001 || m[5]!=s->domain ||
        m[8]!=0x49434653 || m[9]!=1 || m[10]!=5 || m[12]!=4) return 0;
    out[1]=14; out[8]=0x4f434653;
    s->version=m[12];
    return 1;
}
static int start_ssl(Cpu *owner) {
    struct SslStartup ssl={0};
    while (!ssl.version) {
        uint32_t m[64],out[64]={0};
        if (!at_service(owner,33) || owner->tpidrro!=GAME_TLR) return 0;
        memcpy(m,game_tls,sizeof(m));
        if (!ssl_start_request(&ssl,owner->x[0],m,out)) return 0;
        memcpy(game_tls,out,sizeof(out));
        ++ipc_count;
        resume_guest(owner,0);
    }
    record_status("SSL interface version",ssl.version);
    return !memory_error;
}
// The guest shares one local event counter across two BSD sessions.
struct HttpEvent { unsigned fd; uint64_t count; };
static int event_request(struct HttpEvent *e, const uint32_t *m, unsigned cmd,
                         uint64_t base, uint64_t length, uint32_t *result) {
    unsigned k=cmd==31 ? 4 : cmd==6 ? 12 : 8;
    if (m[k+1]!=1 || m[k+4]!=0x49434653 || m[k+5]!=1 || m[k+6]!=cmd) return 0;
    if (cmd==31) {
        if (e->fd || m[0]!=6 || m[1]!=16 || m[4]!=0x200001 || m[12]!=4 || m[14] || m[15]) return 0;
        *result=e->fd=3;
        return 1;
    }
    if (!e->fd || length<8) return 0;
    uint64_t addr=cmd==25 ? m[19] : m[3];
    if (addr-base>length-8) return 0;
    if (cmd==6) {
        if (!e->count || m[0]!=0x1110006 || m[1]!=0xc0f || m[2]!=0x80000 || m[4] ||
            m[12]!=0x180001 || m[20]!=1 || m[24]!=8 || m[25]!=addr || m[26]!=0x80000 ||
            LD32(addr)!=e->fd || LD32(addr+4)!=1) return 0;
        ST16(addr+6,1);
        *result=1;
    } else {
        if (m[8]!=0x140001 || m[16]!=e->fd) return 0;
        if (cmd==24) {
            if (m[0]!=0x110006 || m[1]!=13 || m[2]!=0x80000 || m[4] || LD64(addr)!=1 ||
                e->count>=UINT64_MAX-1) return 0;
            ++e->count;
        } else if (cmd==25) {
            if (m[0]!=0x1000006 || m[1]!=0xc0e || m[18]!=8 || m[20]!=0x80000 || !e->count) return 0;
            ST64(addr,e->count);
            record_status("HTTP event count read",e->count);
            e->count=0;
        } else return 0;
        *result=8;
    }
    return !memory_error;
}
static int http_event(Cpu *c, struct HttpEvent *e, unsigned cmd) {
    int owner=c->tpidrro==GAME_TLR;
    struct EngineTask *t=task_for_tls(c->tpidrro);
    if (!at_service(c,33) || (owner ? (cmd!=24 || c->x[0]!=0x12b) :
        (!t || t-tasks!=11 || c->x[0]!=0x12c))) return 0;
    uint32_t m[64],out[64]={0};
    unsigned char *tls=owner ? game_tls : t->tls;
    memcpy(m,tls,sizeof(m));
    if (!event_request(e,m,cmd,owner ? game.dst : t->dst,owner ? GAME_LENGTH : t->length,out+12)) {
        record_status("HTTP event mismatch",cmd);
        return 0;
    }
    out[1]=16; out[8]=0x4f434653;
    memcpy(tls,out,sizeof(out));
    ++ipc_count;
    resume_guest(c,0);
    return !memory_error;
}
static Cpu parked_cpu[ENGINE_COUNT+1];
static int launch_engine_task(Cpu *owner,unsigned i) {
    if (i>=ENGINE_COUNT || task_count!=i+1) return 0;
    struct EngineTask *t=&tasks[i];
    if (!t->id) return 0;
#ifdef AUDIO_STAGE
    if (i>=29 && i<=31) {
        if (t->mask!=7 || t->core!=UINT32_MAX) return 0;
    } else
#endif
    if (i==10) {
        if (t->core!=game.core || t->mask!=game.mask) return 0;
    } else {
        if (!at_service(owner,13) || owner->x[0]!=t->handle || owner->x[1]!=t->priority) return 0;
        resume_guest(owner,0);
    }
    if (!at_service(owner,9) || owner->x[0]!=t->handle) return 0;
    const char *name=guest_pointer(t->arg+0x180,32);
    if (!name || memcmp(name,parked_tasks[i].name,strlen(parked_tasks[i].name)+1)) return 0;
    record_status(parked_tasks[i].name,t->handle);
    Cpu *job=&parked_cpu[i];
    memset(job,0,sizeof(*job));
    job->pc=t->entry; job->x[0]=t->arg; job->sp=t->sp;
    job->tpidrro=ENGINE_TLR+i*4096;
    INIT_ENTRY(job);
    if (!at_service(job,26) || job->x[0]!=game.handle || job->x[2]!=t->handle) return 0;
    uint64_t lock=job->x[1];
    resume_guest(owner,0);
    if (!at_service(owner,27) || owner->x[0]!=lock || LD32(lock)!=(game.handle|0x40000000u)) return 0;
    ST32(lock,t->handle);
    resume_guest(job,0);
    return !memory_error;
}
static int park_engine_task(unsigned i) {
    struct EngineTask *t=&tasks[i];
    Cpu *job=&parked_cpu[i];
    if (job->sp!=parked_tasks[i].sp || memcmp(job->x,parked_tasks[i].regs,sizeof(parked_tasks[i].regs)) ||
        LD64(job->tpidrro+0x1f8)!=t->arg || t->mask!=7 || t->core!=(i==19?UINT32_MAX:expected_tasks[i].core)) return 0;
    if (i==22) {
        if (!waiting_on(job,0x1a7)) return 0;
    } else if (i==11) {
        if (!at_service(job,33) || job->x[0]!=0x12c || LD32(job->tpidrro+72)!=6 ||
            LD32(job->tpidrro+84)!=100) return 0;
        record_status("HTTP poll timeout ms",100);
    } else if (i==1 || i==21) {
        if (!at_service(job,11) || job->x[0]!=(i==1 ? 500000000 : 6250000)) return 0;
    } else {
        if (!at_service(job,28) || job->x[1]!=job->x[0]+(i==13 ? 8 : 4) || job->x[2]!=t->handle ||
            (i==12 ? (!job->x[3] || job->x[3]>=20000000) : job->x[3]!=UINT64_MAX) || LD32(job->x[0])!=t->handle) return 0;
        ST32(job->x[0],0);
        if (i==12) record_status("Online async wait ns",job->x[3]);
    }
    return !memory_error;
}
static int start_engine_task(Cpu *owner,unsigned i) {
    if (!launch_engine_task(owner,i) || !park_engine_task(i)) return 0;
    resume_guest(owner,0);
    return !memory_error;
}
static int run_http(Cpu *owner) {
    if (!start_ssl(owner) || !launch_engine_task(owner,11)) return 0;
    Cpu *http=parked_cpu+task_count-1;
    struct HttpEvent event={0};
    const unsigned commands[]={31,24,24,24,6,25};
    for (unsigned j=0;j<sizeof(commands)/sizeof(*commands);++j)
        if (!http_event(http,&event,commands[j])) return 0;
    if (event.count || !at_service(http,33)) return 0;
    resume_guest(owner,0);
    if (!http_event(owner,&event,24) || !http_event(owner,&event,24) || event.count!=2 ||
        !http_event(http,&event,6) || !http_event(http,&event,25) || event.count ||
        !park_engine_task(11)) return 0;
    return launch_engine_task(owner,12) && park_engine_task(12) && at_service(owner,27);
}
static int boost_request(const uint32_t *m, uint32_t *out) {
    // SetCpuBoostMode is a guest scheduling hint. Keep the host clock unchanged.
    if (m[0]!=6 || m[1]!=13 || m[4]!=0x140001 || m[5]!=5 ||
        m[8]!=0x49434653 || m[9]!=1 || m[10]!=66 || m[12]!=1) return 0;
    out[1]=14;
    out[8]=0x4f434653;
    return 1;
}
static int gpu_transfer(Cpu *owner) {
    if (!read_archives(owner,191,209) || !at_service(owner,21) || owner->tpidrro!=GAME_TLR ||
        owner->x[1]!=0x70082d7000ull || owner->x[2]!=0x800000 || owner->x[3] ||
        !write_allowed(owner->x[1],owner->x[2])) return 0;
    record_status("UE archive total",fs.reads-7);
    record_status("GPU transfer bytes",owner->x[2]);
    owner->x[1]=0x195;
    gpu_transfer_ready=1;
    resume_guest(owner,0);
    return !memory_error;
}
#ifdef ACCOUNT_STAGE
// nvhost-as-gpu recycles virtual addresses after unmap. Resolve a packet
// against only the mappings live at the time of its submission.
static unsigned char gpu_live[sizeof(gpu_maps)/sizeof(*gpu_maps)];
static size_t gpu_map_cursor;
static int update_gpu_map(unsigned step,size_t begin,size_t end) {
    const unsigned *m=platform_ipc[step].request;
    if (platform_ipc[step].handle!=0x196 || m[16]!=4 ||
        (m[17]!=0xc0284106 && m[17]!=0xc0084105)) return 1;
    if (end!=begin+1) return 0;
    const unsigned char *data=gpu_effects[begin].after;
    uint64_t va;
    if (m[17]==0xc0084105) {
        if (gpu_effects[begin].n!=8) return 0;
        memcpy(&va,data,8);
        for (size_t i=0;i<gpu_map_cursor;i++) {
            if (gpu_live[i] && gpu_maps[i].va==va) {
                gpu_live[i]=0;
                return 1;
            }
        }
        return 0;
    }
    if (gpu_effects[begin].n!=40) return 0;
    uint32_t flags;
    memcpy(&flags,data,4);
    if (flags==0x101) return 1;
    memcpy(&va,data+32,8);
    if (gpu_map_cursor>=sizeof(gpu_live) || gpu_maps[gpu_map_cursor].va!=va) return 0;
    gpu_live[gpu_map_cursor++]=1;
    return 1;
}
#endif
static int gpu_buffers(unsigned step,size_t *next) {
    size_t end=*next;
    while (end<sizeof(gpu_effects)/sizeof(*gpu_effects) && gpu_effects[end].step==step) ++end;
    for (unsigned pass=0;pass<2;pass++) {
        for (size_t i=*next;i<end;i++) {
            const unsigned n=gpu_effects[i].n;
            const uint64_t a=gpu_effects[i].addr;
            unsigned char b[512];
            if (!n || n>sizeof(b)) return 0;
            if (!pass) {
                guest_access(a,b,n,0);
                if (memory_error || memcmp(b,gpu_effects[i].before,n)) return 0;
            } else if (memcmp(gpu_effects[i].before,gpu_effects[i].after,n)) {
                memcpy(b,gpu_effects[i].after,n);
                guest_access(a,b,n,1);
                if (memory_error) return 0;
            }
        }
    }
#ifdef ACCOUNT_STAGE
    if (!update_gpu_map(step,*next,end)) {record_status("GPU map IPC mismatch",step);return 0;}
#endif
    *next=end;
    return 1;
}
static uint64_t gpu_translate(uint64_t va,size_t n) {
    if (!n) return 0;
    for (size_t i=0;i<sizeof(gpu_maps)/sizeof(*gpu_maps);i++) {
#ifdef ACCOUNT_STAGE
        if (!gpu_live[i]) continue;
#endif
        if (n<=gpu_maps[i].n && va-gpu_maps[i].va<=gpu_maps[i].n-n)
            return gpu_maps[i].guest+(va-gpu_maps[i].va);
    }
    return 0;
}
// Decode Maxwell method packets from guest memory. Never submit guest addresses
// to the PS4 GPU. Each submission can advance the same semaphore more than once.
struct PushState {
    uint32_t method[8][8192];
    unsigned writes, releases;
    uint64_t signal_addr;
    uint32_t payload;
};
static struct PushState push;
static unsigned copy_count,copy_bytes;
#ifdef BULK_STAGE
static unsigned fills,fill_bytes,linear_copies,linear_bytes;
static int pitch_dma(const uint32_t *r) {
    int fill=r[0xc0]==0x586;
    if ((fill && r[0x1c2]!=0x34444) || (!fill && r[0xc0]!=0x186)) return 0;
    uint64_t n=(uint64_t)r[0x106]*(fill?4:1);
    if (!n || n>0x1000000) return 0;
    uint64_t dst=gpu_translate(((uint64_t)r[0x102]<<32)|r[0x103],n);
    uint64_t src=fill?0:gpu_translate(((uint64_t)r[0x100]<<32)|r[0x101],n);
    if (!dst || (!fill && !src)) return 0;
    uint32_t data[1024];
    if (fill) {
        for (unsigned i=0;i<1024;i++) data[i]=r[0x1c0];
        ++fills;fill_bytes+=n;
    } else {
        ++linear_copies;linear_bytes+=n;
    }
    for (size_t done=0;done<n;) {
        size_t chunk=n-done<4096?n-done:4096;
        size_t offset=!fill && dst>src && dst-src<n?n-done-chunk:done;
        if (!fill) guest_access(src+offset,data,chunk,0);
        if (memory_error) return 0;
        guest_access(dst+offset,data,chunk,1);
        if (memory_error) return 0;
        done+=chunk;
    }
    return 1;
}
#endif
static size_t tile_offset(unsigned x,unsigned y,unsigned width,unsigned bh,unsigned bd) {
    size_t block=((size_t)(y/(8*bh))*(width/64)+x/64)*bh*bd;
    return (block+(y/8)%bh)*512+(x&32)*8+(y&6)*32+(x&16)*2+(y&1)*16+(x&15);
}
// Two RGBA8 color buffers. The Switch image has 768 stored rows, 720 visible.
#if ENGINE_COUNT >= 23
#define FRAME_COUNT (ENGINE_COUNT>=25 ? 3u : 2u)
#ifdef __FreeBSD__
static unsigned char (*linear_frames)[720][5120];
#else
static unsigned char linear_storage[FRAME_COUNT][720][5120];
static unsigned char (*const linear_frames)[720][5120]=linear_storage;
#endif
#ifdef BULK_STAGE
#ifdef __FreeBSD__
static unsigned char (*full_hd)[1080][7680];
#else
static unsigned char full_hd_storage[3][1080][7680];
static unsigned char (*const full_hd)[1080][7680]=full_hd_storage;
#endif
static unsigned hd_count;
static int capture_hd(uint64_t base) {
    if (!base || hd_count>=3) return 0;
    unsigned char block[8192];
    for (unsigned row=0;row<1080;row+=128) for (unsigned col=0;col<7680;col+=64) {
        uint64_t addr=base+tile_offset(col,row,7680,16,1);
        guest_access(addr,block,4096,0);
        guest_access(addr+4096,block+4096,4096,0);
        if (memory_error) return 0;
        for (unsigned y=0;y<128 && row+y<1080;y++) for (unsigned x=0;x<64;x+=16)
            memcpy(full_hd[hd_count][row+y]+col+x,block+tile_offset(x,y,64,16,1),16);
    }
    record_status("1080p frame digest",(int)data_digest(&full_hd[hd_count][0][0],sizeof(full_hd[0])));
    ++hd_count;
    return 1;
}
#endif
const void *ff_surface(unsigned slot) {
#ifdef BULK_STAGE
    if (slot>=3 && slot-3<hd_count) return full_hd[slot-3];
#endif
    return slot<FRAME_COUNT ? linear_frames[slot] : NULL;
}
static void untile_block(unsigned char frame[720][5120],const unsigned char *block,unsigned col,unsigned row) {
    for (unsigned y=0;y<128 && y+row<720;y++)
        for (unsigned x=0;x<64;x+=16)
            memcpy(frame[row+y]+col+x,block+tile_offset(x,y,64,16,1),16);
}
static int copy_surface(unsigned slot,uint64_t addr) {
    if (slot>=FRAME_COUNT || !addr) return 0;
    static unsigned char tile[8192];
    for (unsigned row=0;row<720;row+=128) for (unsigned col=0;col<5120;col+=64) {
        uint64_t base=addr+tile_offset(col,row,5120,16,1);
        guest_access(base,tile,4096,0);
        guest_access(base+4096,tile+4096,4096,0);
        if (memory_error) return 0;
        untile_block(linear_frames[slot],tile,col,row);
    }
    return 1;
}
#endif
static int tiled_copy(const uint32_t *r) {
    unsigned w=r[0x106],h=r[0x107],pitch=r[0x104],tile=r[0x1c3];
    unsigned width=r[0x1c4],height=r[0x1c5];
    unsigned bh=1u<<((tile>>4)&15),bd=1u<<((tile>>8)&15);
    if (r[0xc0]!=0x286 || r[0x1c7] || r[0x1c8] || !w || !h || w>pitch || w>width ||
        h>height || width%64 || (uint64_t)pitch*h>0x1000000 || (tile&15) ||
        bh>32 || bd>32) return 0;
    uint64_t src=gpu_translate(((uint64_t)r[0x100]<<32)|r[0x101],pitch*h);
    uint64_t dst=((uint64_t)r[0x102]<<32)|r[0x103];
    if (!src) return 0;
    for (unsigned y=0;y<h;y++) for (unsigned x=0;x<w;x+=16) {
        unsigned n=w-x>16?16:w-x;
        unsigned char buf[16];
        size_t off=tile_offset(x,y,width,bh,bd);
        if (off>UINT64_MAX-dst) return 0;
        uint64_t to=gpu_translate(dst+off,n);
        if (!to) return 0;
        guest_access(src+y*pitch+x,buf,n,0);
        if (memory_error) return 0;
        guest_access(to,buf,n,1);
        if (memory_error) return 0;
    }
    ++copy_count;
    copy_bytes+=w*h;
    return 1;
}
static unsigned clears,target_words,submitted_packets,submissions,queued_frames;
static uint32_t target_args[5];
static uint64_t cleared_guest;
static int clear_pixel(const uint32_t *values,uint32_t *rgba) {
    uint32_t pixel=0;
    for (unsigned i=0;i<4;i++) {
        if (values[i]==0x3f800000u) pixel|=255u<<(8*i);
        else if (values[i]&0x7fffffffu) return 0;
    }
    *rgba=pixel;
    return 1;
}
static int clear_viewport(uint32_t mask) {
    const uint32_t *r=push.method[0];
    unsigned w=target_args[2],h=target_args[3];
    if (mask!=0x3c || target_words!=5 || !((w==1280 && h==720) || (w==1920 && h==1080)) ||
        target_args[4]!=0xd5000040 || r[0x3fd]!=(w<<16) || r[0x3fe]!=(h<<16)) return 0;
    unsigned pitch=w*4, full=h&~127u;
    uint32_t pixel;
    if (!clear_pixel(r+0x360,&pixel)) return 0;
    uint64_t va=((uint64_t)target_args[0]<<32)|target_args[1];
    uint64_t base=gpu_translate(va,pitch*((h+127)&~127u));
    if (!base) return 0;
    static uint32_t fill[1024];
    for (unsigned i=0;i<1024;i++) fill[i]=pixel;
    for (size_t pos=0;pos<pitch*full;pos+=4096)
        guest_access(base+pos,fill,4096,1);
    for (unsigned x=0;x<pitch;x+=64) {
        uint64_t addr=base+tile_offset(x,full,pitch,16,1);
        unsigned remaining=(h-full)*64;
        for (unsigned off=0;off<remaining;off+=4096)
            guest_access(addr+off,fill,remaining-off<4096?remaining-off:4096,1);
    }
    if (memory_error) return 0;
    cleared_guest=base;
    record_status(w==1920?(pixel?"1920x1080 color clear":"1920x1080 black clear"):
                  (pixel?"1280x720 color clear":"1280x720 black clear"),++clears);
    return 1;
}
static int push_method(unsigned ch,unsigned reg,uint32_t value) {
    if (ch>=8 || reg>=8192) return 0;
    if (!ch && (reg==0x585 || reg==0x586 || reg==0x35d || reg==0x35e)) {
        record_status("unsupported draw or clear",reg);
        return 0;
    }
    push.method[ch][reg]=value;
    push.writes++;
    if (!ch && reg==0xe1e) {target_args[0]=value;target_words=1;}
    if (!ch && reg==0xe1f && target_words<5) target_args[target_words++]=value;
    if (!ch && reg==0x674) return clear_viewport(value);
#ifdef BULK_STAGE
    if (ch==4 && reg==0xc0 && value!=0x286) return pitch_dma(push.method[4]);
#endif
    if (ch==4 && reg==0xc0) return tiled_copy(push.method[4]);
    if (!ch && reg==0x6c3) {
        uint64_t va=((uint64_t)push.method[0][0x6c0]<<32)|push.method[0][0x6c1];
        if (value==0xf002) return gpu_translate(va,16)!=0;
        uint64_t addr=gpu_translate(va,4);
        if (!addr || value!=0x1000f010 || (push.releases && push.signal_addr!=addr) ||
            push.method[0][0x6c2]!=push.payload+1u) return 0;
        push.signal_addr=addr;
        push.payload=push.method[0][0x6c2];
        push.releases++;
    }
    return 1;
}
// FIFO descriptors need not end at a method boundary. State only carries
// between entries in the same submission.
struct PacketCursor { unsigned left,op,ch,reg,offset; };
static int decode_entries(struct PacketCursor *p,const uint32_t *words,unsigned length) {
    for (unsigned i=0;i<length;i++) {
        uint32_t w=words[i];
        if (p->left) {
            if (!push_method(p->ch,p->reg+p->offset,w)) return 0;
            --p->left;
            if (p->op==1 || (p->op==5 && !p->offset)) ++p->offset;
        } else if (w) {
            unsigned op=w>>29,reg=w&8191,ch=w>>13&7,n=w>>16&8191;
            if (op==4) {
                if (!push_method(ch,reg,n)) return 0;
            } else if (op==1 || op==3 || op==5) {
                *p=(struct PacketCursor){n,op,ch,reg,0};
            } else return 0;
        }
    }
    return 1;
}
static int submit_startup(const uint32_t *m) {
    unsigned first=submitted_packets,n=m[4]>>19;
    if (!n || first+n>sizeof(push_buffers)/sizeof(*push_buffers)) return 0;
#ifndef MAX_PACKET_WORDS
#define MAX_PACKET_WORDS 4096
#endif
    static uint32_t packet[MAX_PACKET_WORDS];
    if (m[0]!=0x1220006 || m[18]!=11 || m[20]!=6 || m[21]!=0xc018481b ||
        LD32((uint64_t)m[3]+8)!=n || (m[4]>>16)!=8*n) return 0;
    uint64_t entries=m[5]|((uint64_t)(m[4]>>12&15)<<32)|((uint64_t)(m[4]>>6&7)<<36);
    if (!first) {
        memset(&push,0,sizeof(push));
#ifdef BULK_STAGE
        hd_count=fills=fill_bytes=linear_copies=linear_bytes=0;
#endif
        copy_count=copy_bytes=clears=target_words=queued_frames=0;
    }
    push.releases=0;
    struct PacketCursor cursor={0};
    for (unsigned i=first;i<first+n;i++) {
        uint64_t desc=LD64(entries+(i-first)*8);
        unsigned count=(desc>>42)&0x1fffff;
        uint64_t guest=gpu_translate(desc&0xfffffffffcull,count*4);
        if (!guest || count>MAX_PACKET_WORDS || count!=push_buffers[i].words ||
            (desc&0xfffffffffcull)!=push_buffers[i].va) return 0;
        for (unsigned j=0;j<count;j++) packet[j]=LD32(guest+j*4);
        if (memory_error || data_digest((unsigned char *)packet,count*4)!=push_buffers[i].digest ||
            !decode_entries(&cursor,packet,count)) return 0;
        record_status("GPU command words",count);
    }
    if (cursor.left || push.method[0][0]!=0xb197 || !push.releases) {
        record_status("GPU semaphore count",push.releases);
        record_status("GPU semaphore payload",push.payload);
        return 0;
    }
    submitted_packets+=n;
    ++submissions;
    record_status("GPU method writes",push.writes);
    return 1;
}
#if ENGINE_COUNT >= 22
static uint64_t signaled_rhi_key;
static int wake_event(Cpu *from,Cpu *to) {
    if (!at_service(from,28) || !at_service(to,28) || (from->x[1]!=from->x[0]+4 && !(from->x[2]==0x143 && from->x[1]==from->x[0]+8)) ||
        to->x[1]!=to->x[0]+4 || LD32(from->x[0])!=from->x[2] ||
        LD8(to->x[0]-12)!=1 || LD32(to->x[0])) {
        record_status("event handoff failed",from->pc);
        return 0;
    }
    uint64_t key=0;
    if (from->x[1]==from->x[0]+8) {
        if (from!=&parked_cpu[19] || to!=&parked_cpu[18] || signaled_rhi_key) return 0;
        key=from->x[1];
        ST32(key,1);
    }
    ST32(from->x[0],0);
    ST32(to->x[0],to->x[2]);
    resume_guest(to,0);
    if (key) {
        if (!at_service(to,29) || to->x[0]!=key || to->x[1]!=1) return 0;
        signaled_rhi_key=key;
        ST32(key,0);
        resume_guest(to,0);
    }
    return !memory_error;
}
static int stream_startup(Cpu *owner) {
    if (task_count!=19 || !read_archives(owner,209,219)) return 0;
    Cpu *worker_cpu=&parked_cpu[2],*io=&parked_cpu[16],*dispatcher=&parked_cpu[17];
    if (!wake_event(owner,worker_cpu) || !read_archives(worker_cpu,219,4015) ||
        !wake_event(worker_cpu,dispatcher) || !wake_event(dispatcher,io) ||
        !read_archives(io,4015,4017) || !wake_event(io,dispatcher) ||
        !wake_event(dispatcher,owner)) return 0;
    record_status("GameThread event resumed",fs.reads-7);
    return read_archives(owner,4017,4046);
}
static int start_render(Cpu *owner) {
    if (!start_engine_task(owner,19) || !start_engine_task(owner,20) ||
        !wake_event(owner,&parked_cpu[20]) || !wake_event(&parked_cpu[20],owner) ||
        !start_engine_task(owner,21)) return 0;
    record_status("Render workers started",3);
    return !memory_error;
}
static int stream_render(Cpu *owner) {
    static const unsigned order[]={20,18,17,16,17,16,17,16,4,19};
    unsigned cursor=4267;
    for (unsigned j=0;j<sizeof(order)/sizeof(*order);j++) {
        Cpu *next=&parked_cpu[order[j]];
        if (!wake_event(owner,next)) return 0;
        owner=next;
        if (j==3 || j==5) {
            unsigned end=j==3 ? 4299 : 4309;
            if (!read_archives(owner,cursor,end)) return 0;
            cursor=end;
        }
    }
    return cursor==4309;
}
#else
// The isolated main initializer has no engine tasks.
static int stream_startup(Cpu *owner) { (void)owner; return 0; }
static int start_render(Cpu *owner) { (void)owner; return 0; }
#endif
#if ENGINE_COUNT >= 23
static int start_viewport(Cpu *game_cpu,Cpu *current) {
    signaled_rhi_key=0;
    static const int order[]={2,19,20,-1,20,2,19,-1};
    for (unsigned j=0;j<sizeof(order)/sizeof(*order);j++) {
        Cpu *next=order[j]<0 ? game_cpu : &parked_cpu[order[j]];
        if (!wake_event(current,next)) return 0;
        current=next;
    }
    return start_engine_task(game_cpu,22) && wake_event(game_cpu,&parked_cpu[20]) &&
        wake_event(&parked_cpu[20],&parked_cpu[2]) && wake_event(&parked_cpu[2],&parked_cpu[19]);
}
static int park_wait(Cpu *c,unsigned delta) {
    if (!at_service(c,28) || c->x[1]!=c->x[0]+delta || LD32(c->x[0])!=c->x[2]) return 0;
    ST32(c->x[0],0);
    return !memory_error;
}
static int display_ready(Cpu *c,unsigned handle) {
    if (!waiting_on(c,handle)) return 0;
    ST32(c->x[0],0);
    c->x[1]=0;
    resume_guest(c,0);
    if (at_service(c,23)) {
        if (c->x[0]!=handle) return 0;
        resume_guest(c,0);
    }
    return !memory_error;
}
static int release_renderer(Cpu *other) {
    Cpu *rhi=&parked_cpu[19];
    if (!park_wait(other,4) || !at_service(rhi,28) || rhi->x[1]!=rhi->x[0]+8 ||
        LD32(rhi->x[0]) || rhi->x[2]!=0x143) return 0;
    if (signaled_rhi_key!=rhi->x[1]) return 0;
    signaled_rhi_key=0;
    ST32(rhi->x[0],rhi->x[2]);
    resume_guest(rhi,0);
    return !memory_error;
}
#if ENGINE_COUNT >= 25
static int renderer_handoff(Cpu *owner,const int *order,size_t n) {
    Cpu *prev=&parked_cpu[19];
    for (size_t i=0;i<n;i++) {
        Cpu *next=order[i]<0 ? owner : &parked_cpu[order[i]];
        if (!wake_event(prev,next)) return 0;
        prev=next;
    }
    return 1;
}
static int start_flip_workers(Cpu *owner) {
    static const int order[]={20,2,19,20,-1,20,2,19,-1};
    if (!renderer_handoff(owner,order,sizeof(order)/sizeof(*order)) ||
        !start_engine_task(owner,23) || !start_engine_task(owner,24) ||
        !at_service(owner,24) || owner->x[2]!=1 || owner->x[3]!=0 || LD32(owner->x[1])!=0x109) return 0;
    resume_guest(owner,0xea01);
    return wake_event(owner,&parked_cpu[20]);
}
static int finish_flip_io(Cpu *owner,Cpu *current) {
    Cpu *dispatcher=&parked_cpu[17],*io=&parked_cpu[16];
    if (current!=&parked_cpu[18] || !wake_event(current,dispatcher) ||
        !wake_event(dispatcher,io) || !read_archives(io,4309,4321) ||
        !wake_event(io,dispatcher) || !wake_event(dispatcher,owner)) return 0;
    record_status("Post-flip archive reads",fs.reads-7);
    return at_service(owner,33) && owner->x[0]==0x115 && fs.reads==4328;
}
#endif
static int viewport_phase(unsigned i,Cpu *owner,Cpu **current,unsigned char **tls) {
    unsigned task=19;
    Cpu *rhi=&parked_cpu[19],*render=&parked_cpu[20];
    if (i==205) {
        if (!start_viewport(owner,*current)) return 0;
    } else if (i==206) {
        if (!wake_event(rhi,&parked_cpu[18]) || !wake_event(&parked_cpu[18],&parked_cpu[4]) ||
            !wake_event(&parked_cpu[4],&parked_cpu[5]) || !wake_event(&parked_cpu[5],&parked_cpu[3]) ||
            !park_wait(&parked_cpu[3],4) || !display_ready(&parked_cpu[22],0x1a7)) return 0;
        task=22;
    } else if (i==208) {
        if (!waiting_on(&parked_cpu[22],0x1a7) || !at_service(owner,28) || owner->x[3]!=52) return 0;
        resume_guest(owner,0xea01);
        if (!release_renderer(owner) || !wake_event(rhi,render)) return 0;
        task=20;
    } else if (i==234) {
        if (!wake_event(render,&parked_cpu[2]) || !wake_event(&parked_cpu[2],rhi) ||
            !display_ready(rhi,0x1a8)) return 0;
    } else if (i==239) {
        if (!display_ready(rhi,0x1a8)) return 0;
#if ENGINE_COUNT >= 25
    } else if (i==244) {
        static const int order[]={20,2,19};
        if (!renderer_handoff(owner,order,3) || !display_ready(rhi,0x1a8)) return 0;
    } else if (i==245) {
        if (!start_flip_workers(owner)) return 0;
        task=20;
    } else if (i==253) {
        if (!wake_event(render,&parked_cpu[2]) || !wake_event(&parked_cpu[2],rhi)) return 0;
    } else if (i==265) {
        if (!wake_event(rhi,&parked_cpu[18])) return 0;
        task=18;
#endif
    } else if (i==237 || i==242) {
        if (!wake_event(rhi,&parked_cpu[18]) || !release_renderer(&parked_cpu[18])) return 0;
    } else return 1;
    *current=&parked_cpu[task];
    *tls=tasks[task].tls;
    return 1;
}
#endif
#ifdef ACCOUNT_STAGE
#define SERVICE_COUNT (sizeof(service_events)/sizeof(*service_events))
static size_t service_index;
static int service_active;
#define YIELD_COUNT (sizeof(yield_points)/sizeof(*yield_points))
static unsigned site_visits[YIELD_COUNT];
// Hot spin sites call service_yield on every pass. Chain the yield points by a hash
// of their pc, in table order, instead of scanning all of them on each call.
#define YIELD_BUCKETS 256
static unsigned short yield_head[YIELD_BUCKETS], yield_next[YIELD_COUNT];
static int yield_chained;
static unsigned yield_bucket(uint64_t pc) { return (unsigned)((pc>>2)^(pc>>10))&(YIELD_BUCKETS-1); }
static void chain_yield_points(void) {
    for (unsigned j=YIELD_COUNT;j-->0;) {
        unsigned b=yield_bucket(yield_points[j].pc);
        yield_next[j]=yield_head[b];
        yield_head[b]=(unsigned short)(j+1);
    }
    yield_chained=1;
}
int service_yield(Cpu *c,uint64_t pc) {
    if (!service_active) return 0;
    if (!yield_chained) chain_yield_points();
    // Repeated spins can have identical registers and clock values. Count
    // completed instructions at these sites across all guest threads.
    for (unsigned k=yield_head[yield_bucket(pc)];k;k=yield_next[k-1]) {
        unsigned j=k-1;
        const struct YieldPoint *p=yield_points+j;
        if (p->pc!=pc) continue;
        if (service_index==p->step && c->tpidrro==GAME_TLR &&
            site_visits[j]>=p->visits) {
            if (site_visits[j]!=p->visits) {
                record_status("late handoff",service_index);
                memory_error=1;
            }
            return 1;
        }
        ++site_visits[j];
    }
    return 0;
}
#ifdef AUDIO_STAGE
static int start_audio_task(Cpu *owner,unsigned i) {
    if (i<25 || i>=32 || task_count!=i+1 || !at_service(owner,9) ||
        owner->x[0]!=tasks[i].handle || !tasks[i].id) return 0;
    struct EngineTask *t=&tasks[i];
    Cpu *job=&parked_cpu[i];
    if (i<29) {
        resume_guest(owner,0);
        if (!at_service(owner,11) || owner->x[0]!=10000000) return 0;
        memset(job,0,sizeof(*job));
        job->pc=t->entry;job->sp=t->sp;job->x[0]=t->arg;
        job->tpidrro=ENGINE_TLR+i*4096;
        INIT_ENTRY(job);
    } else if (t->mask!=7 || !launch_engine_task(owner,i)) return 0;
    if (i==28) {
        if (!at_service(job,11) || job->x[0]!=16000000) return 0;
    } else if (job->x[2]!=t->handle || !park_wait(job,12)) return 0;
    record_status("Additional worker started",i);
    resume_guest(owner,0);
    return !memory_error;
}
#endif
#ifdef STREAM_STAGE
static int join_thread(Cpu *owner,unsigned i) {
    if (i>=task_count || (i!=13 && i!=33 && (i<2 || i>7))) return 0;
    Cpu *job=&parked_cpu[i];
    struct EngineTask *t=&tasks[i];
    unsigned before=offline_closed;
    if (t->handle!=0x130+i || !t->page || !waiting_on(owner,t->handle) ||
        !at_service(job,28) || job->x[2]!=t->handle || LD8(job->x[0]-(i==13?4:12))!=1 ||
        LD32(job->x[0])) return 0;
    ST32(job->x[0],t->handle);
    resume_guest(job,0);
    if (!at_service(job,10)) return 0;
    for (int j=0;j<3;j++) {
        if (!waiting_on(owner,t->handle)) return 0;
        ST32(owner->x[0],0);
        owner->x[1]=0;
        resume_guest(owner,0);
        if (j==0) {
            if (!at_service(owner,5) || owner->x[0]!=t->dst || owner->x[1]!=t->src ||
                owner->x[2]!=t->length) return 0;
            // The alias uses the underlying heap directly. Revoke it before reuse.
            forget_pages();
            t->page=NULL;
            t->length=0;
            t->src=t->dst=0;
            resume_guest(owner,0);
        }
    }
    record_status(i==13?"Logger stack released":"Worker stack released",t->handle);
    return !memory_error && offline_closed==before+1;
}
static int wait_loader(Cpu *owner,Cpu *job) {
    if (!at_service(owner,28) || owner->x[1]!=owner->x[0]+8 ||
        LD32(owner->x[0])!=owner->x[2] || !at_service(job,28) ||
        LD8(job->x[0]-12)!=1 || LD32(job->x[0])) return 0;
    ST32(owner->x[1],1);
    ST32(owner->x[0],0);
    ST32(job->x[0],job->x[2]);
    resume_guest(job,0);
    return !memory_error;
}
static int signal_loader(Cpu *owner,Cpu *job) {
    if (!at_service(job,29) || job->x[0]!=owner->x[1] || job->x[1]!=1 ||
        !at_service(owner,28)) return 0;
    ST32(job->x[0],0);
    resume_guest(job,0);
    unsigned delta=job->x[1]-job->x[0];
    if ((delta!=4 && delta!=8) || !park_wait(job,delta) || LD32(owner->x[0])) return 0;
    if (delta==8) ST32(job->x[1],1);
    ST32(owner->x[0],owner->x[2]);
    ST32(owner->x[1],0);
    resume_guest(owner,0);
    return !memory_error;
}
#endif
static int run_services(Cpu *owner,size_t *next) {
    Cpu *c=owner;
    int paused=0;
    memset(site_visits,0,sizeof(site_visits));
    service_active=1;
    for (service_index=0;service_index<SERVICE_COUNT && !memory_error;) {
        const struct ServiceEvent *e=service_events+service_index;
        if (c!=(e->actor<0?owner:&parked_cpu[e->actor]) || c->pc!=e->pc ||
            c->x[0]!=e->a || c->x[1]!=e->b || c->x[30]!=e->lr || test_ticks!=e->ticks) {
            record_status("scheduler mismatch",service_index);
            record_status("guest PC",c->pc);
            record_status("guest ticks",test_ticks);
            return 0;
        }
        int i=e->index;
        service_index++;
        switch (e->kind) {
        case EV_READ:
            if (!read_archives(c,i,i+1)) return 0;
            break;
        case EV_IPC: {
            if (i<269 || i>=sizeof(platform_ipc)/sizeof(*platform_ipc) ||
                !at_service(c,33) || c->x[0]!=platform_ipc[i].handle) return 0;
            unsigned char *tls=c==owner?game_tls:tasks[e->actor].tls;
            const uint32_t *m=platform_ipc[i].request;
            if (memcmp(tls,m,256)) {record_status("service IPC mismatch",i);return 0;}
            int submit=c->x[0]==0x197 && m[0]==0x1220006;
            if (submit && !submit_startup(m)) return 0;
            if (!gpu_buffers(i,next) || (submit && LD32(push.signal_addr)!=push.payload)) return 0;
#ifdef BULK_STAGE
            if (c->x[0]==0x1a6 && m[17]==7 && m[0]==0x1110006) {
                uint64_t a=m[5]|((uint64_t)(m[6]>>28)<<32)|((uint64_t)((m[6]>>2)&7)<<36);
                static const unsigned expected_fence[]={47,51,73};
                static uint64_t slots[2];
                unsigned slot=hd_count&1;
                if (m[4]!=192 || hd_count>=3 || LD32(a+96)!=slot || LD32(a+164)!=expected_fence[hd_count]) return 0;
                if (hd_count<2) {
                    if (target_args[2]!=1920 || target_args[3]!=1080 || (slot && slots[0]==cleared_guest)) return 0;
                    slots[slot]=cleared_guest;
                }
                if (!capture_hd(slots[slot])) return 0;
            }
#endif
            memcpy(tls,platform_ipc[i].reply,256);
            ++ipc_count;
            resume_guest(c,0);
            break;
        }
#ifdef AUDIO_STAGE
#ifdef STREAM_STAGE
        case EV_JOIN:
            if (c!=owner || !join_thread(owner,i)) return 0;
            break;
#ifdef INPUT_STAGE
#ifdef BULK_STAGE
        case EV_POLL:
            if (c!=owner || !at_service(c,24) || c->x[2]!=1 || c->x[3] || LD32(c->x[1])!=0x109) return 0;
            resume_guest(c,0xea01);
            break;
        case EV_UNMAP:
            if (!at_service(c,45) || c->x[1]>mapped_bytes ||
                !release_range(maps,sorted_maps,&map_count,MAP_CAPACITY,c->x[0],c->x[1],moved_index)) return 0;
            mapped_bytes-=c->x[1];
            forget_pages();
            memset(in_use,0,sizeof(in_use));
            for (unsigned k=0;k<map_count;k++)
                memset(in_use+maps[k].offset/4096,1,maps[k].length/4096);
            next_free=0;
            while (next_free<MAP_CAPACITY && in_use[next_free]) next_free++;
            resume_guest(c,0);
            break;
#endif
        case EV_SLEEP:
            if (c!=owner || !at_service(c,11) || c->x[0]!=(i<0?0xcf0030:100000)) return 0;
            if (i>=0) {
                if ((unsigned)i>=task_count) return 0;
                Cpu *job=&parked_cpu[i];
                if (!at_service(job,28) || job->x[1]!=job->x[0]+4 ||
                    LD8(job->x[0]-12)!=1 || LD32(job->x[0])) return 0;
                ST32(job->x[0],job->x[2]);
                resume_guest(job,0);
                if (!park_wait(job,4)) return 0;
            }
            resume_guest(c,0);
            break;
#endif
        case EV_WAIT:
            if ((c!=owner && c!=&parked_cpu[20] && c!=&parked_cpu[19]) || (unsigned)i>=task_count || !wait_loader(c,&parked_cpu[i])) return 0;
            c=&parked_cpu[i];
            break;
        case EV_SIGNAL:
            if ((i==20 && c==owner) || ((i==19 || i==20) && c==&parked_cpu[18]) || (i==20 && c==&parked_cpu[36])) {
                if (!signal_loader(&parked_cpu[i],c)) return 0;
                c=&parked_cpu[i];
            } else {
                if (i!=-1 || (c!=&parked_cpu[34] && c!=&parked_cpu[20]) || !signal_loader(owner,c)) return 0;
                c=owner;
            }
            break;
        case EV_MIXER:
            if (c!=&parked_cpu[35] || !waiting_on(c,0x1ba)) return 0;
            record_status("Stereo mixer buffer event",0x1ba);
            c=owner;
            resume_guest(owner,0);
            break;
#endif
        case EV_CORE:
            if (c!=owner || !at_service(c,14) || c->x[2]!=game.handle) return 0;
            c->x[1]=game.core;
            c->x[2]=game.mask;
            resume_guest(c,0);
            break;
        case EV_START:
#ifdef MEDIA_STAGE
#ifdef STREAM_STAGE
            if (i==35) {
                if (c!=owner || !launch_engine_task(owner,i)) return 0;
                c=&parked_cpu[i];
                break;
            }
#endif
            if (i==32 || i==33 || i==34 || (i>=36 && i<42)) {
                if (c!=owner || !launch_engine_task(owner,i) || !park_wait(&parked_cpu[i],4) ||
                    parked_cpu[i].x[2]!=tasks[i].handle) return 0;
                resume_guest(owner,0);
                break;
            }
#endif
            if (c!=owner || !start_audio_task(c,i)) return 0;
            break;
#endif
        case EV_PRIORITY:
            if (!at_service(c,13) || c->x[1]>63) return 0;
            resume_guest(c,0);
            break;
        case EV_DISPLAY:
            if (!at_service(c,24) || c->x[2]!=1 || LD32(c->x[1])!=0x1a8) return 0;
            ST32(c->x[0],0);
            c->x[1]=0;
            resume_guest(c,0);
            break;
        case EV_WAKE: {
            if (i>=ENGINE_COUNT && i!=-1) return 0;
            Cpu *to=i==-1?owner:&parked_cpu[i];
            if (!wake_event(c,to)) return 0;
            c=to;
            break;
        }
        case EV_YIELD:
            if (c!=owner || paused || (unsigned)i>=ENGINE_COUNT) return 0;
            paused=1;
            c=&parked_cpu[i];
            if (!at_service(c,28) || LD8(c->x[0]-12)!=1 || LD32(c->x[0])) return 0;
            ST32(c->x[0],c->x[2]);
            resume_guest(c,0);
            break;
        case EV_RESTORE:
            if (!paused || !park_wait(c,4)) return 0;
            paused=0;
            c=owner;
            INIT_ENTRY(c);
            break;
        default:return 0;
        }
    }
    service_active=0;
    record_status("Scheduled worker steps",service_index);
    record_status("Service archive reads",fs.reads-7);
#ifdef BULK_STAGE
    record_status("Queued 1080p frames",hd_count);
    record_status("DMA linear copies",linear_copies);
    record_status("DMA fills",fills);
    return !memory_error && c==owner && !paused && at_service(c,24) && c->x[2]==1 && !c->x[3] &&
           LD32(c->x[1])==0x109 && hd_count==3 && offline_closed==16 && fs.reads==4950 &&
           fills==EXPECT_FILLS && fill_bytes==EXPECT_FILL_BYTES &&
           linear_copies==EXPECT_LINEAR && linear_bytes==EXPECT_LINEAR_BYTES;
#elif defined(INPUT_STAGE)
    record_status("Npad device setup",c->x[0]);
    return !memory_error && c==owner && !paused && at_service(c,33) && offline_closed==16 &&
           c->x[0]==0x190 && LD32(c->tpidrro+40)==79 && fs.reads==4631;
#elif defined(POOL_STAGE)
    return !memory_error && c==owner && !paused && at_service(c,33) && offline_closed==15 &&
           c->x[0]==0x12e && fs.reads==4610;
#elif defined(STREAM_STAGE)
    return !memory_error && c==owner && !paused && at_service(c,13) && offline_closed==9 &&
           c->x[0]==0x112 && c->x[1]==43 && fs.reads==4601;
#elif defined(MEDIA_STAGE)
    return !memory_error && c==owner && !paused && at_service(c,13) &&
           c->x[0]==0x152 && c->x[1]==44 && fs.reads==4577;
#elif defined(AUDIO_STAGE)
    return !memory_error && c==owner && !paused && at_service(c,13) &&
           c->x[0]==0x150 && c->x[1]==44 && fs.reads==4524;
#else
    return !memory_error && c==owner && !paused && at_service(c,33) &&
           c->x[0]==0x190 && LD32(GAME_TLR+40)==109 && fs.reads==4435;
#endif
}
#endif
static int run_platform(Cpu *owner) {
    size_t next=0;
    Cpu *current=owner;
    uint64_t slot_guest[2]={0};
    submitted_packets=submissions=0;
#ifdef ACCOUNT_STAGE
    memset(gpu_live,0,sizeof(gpu_live));
    gpu_map_cursor=0;
#endif
    unsigned char *tls=game_tls;
    for (size_t i=0;i<sizeof(platform_ipc)/sizeof(*platform_ipc);i++) {
#ifdef ACCOUNT_STAGE
        if (i==269) {
            if (submissions!=11 || push.writes!=6297 || copy_count!=104 || copy_bytes!=5956428 ||
                !finish_flip_io(owner,current) || !run_services(owner,&next)) {
                record_status("service step failed",service_index);
                return 0;
            }
            break;
        }
#endif
        if (i==18 && !gpu_transfer(owner)) return 0;
        if (i==164 && !stream_startup(owner)) return 0;
        if (i==166 && (!start_render(owner) || !read_archives(owner,4046,4267))) {
            record_status("render startup failed",owner->pc);
            return 0;
        }
        if (i==130 && !start_engine_task(owner,18)) return 0;
        if (i==15) {
            if (!at_service(owner,24) || owner->x[2]!=1 || owner->x[3] ||
                LD32(owner->x[1])!=0x193) return 0;
            resume_guest(owner,0xea01);
        }
#if ENGINE_COUNT >= 22
        if (i==180) {
            if (!stream_render(owner)) return 0;
            current=&parked_cpu[19];
            tls=tasks[19].tls;
        }
        if (i==197) {
            if (!wake_event(current,&parked_cpu[20]) || !wake_event(&parked_cpu[20],&parked_cpu[18])) return 0;
            current=&parked_cpu[18];
            tls=tasks[18].tls;
        }
#endif
#if ENGINE_COUNT >= 23
        if (!viewport_phase(i,owner,&current,&tls)) {
            record_status("viewport phase failed",i);
            return 0;
        }
#endif
        if (!at_service(current,33) || (i<180 && current->tpidrro!=GAME_TLR) ||
            current->x[0]!=platform_ipc[i].handle ||
            memcmp(tls,platform_ipc[i].request,sizeof(platform_ipc[i].request))) {
            record_status("Platform IPC mismatch",i);
            return 0;
        }
        int submit=current->x[0]==0x197 && platform_ipc[i].request[0]==0x1220006;
        if (submit && !submit_startup(platform_ipc[i].request)) {
            record_status("GPU submission failed",i);
            record_status("GPU method count",push.writes);
            record_status("GPU copies completed",copy_count);
            return 0;
        }
        if (!gpu_buffers(i,&next)) {record_status("GPU buffer mismatch",i);return 0;}
        if (submit && LD32(push.signal_addr)!=push.payload) return 0;
        if (current->x[0]==0x1a6 && platform_ipc[i].request[17]==7 && platform_ipc[i].request[0]==0x1110006) {
            const uint32_t *m=platform_ipc[i].request;
            uint64_t data=m[5]|((uint64_t)(m[6]>>28)<<32)|((uint64_t)((m[6]>>2)&7)<<36);
            static const unsigned fences[]={11,15,21};
            unsigned slot=queued_frames&1;
            if (m[4]!=192 || queued_frames>=3 || LD32(data+96)!=slot ||
                LD32(data+164)!=fences[queued_frames] || !cleared_guest) return 0;
            if (queued_frames<2) {
                if (clears!=queued_frames+1 || (slot && cleared_guest==slot_guest[0])) return 0;
                slot_guest[slot]=cleared_guest;
            }
#if ENGINE_COUNT >= 23
            if (!copy_surface(queued_frames,slot_guest[slot])) return 0;
            record_status("RGBA8 digest",(int)data_digest(&linear_frames[queued_frames][0][0],sizeof(linear_frames[0])));
#endif
            record_status("Queued startup surface",++queued_frames);
        }
        memcpy(tls,platform_ipc[i].reply,sizeof(platform_ipc[i].reply));
        ++ipc_count;
        resume_guest(current,0);
    }
    if (!hid_base || memory_error || !platform_calls[0] || gpu_transfer_ready!=2 ||
        next!=sizeof(gpu_effects)/sizeof(*gpu_effects)) return 0;
    record_status("GPU address mappings",sizeof(gpu_maps)/sizeof(*gpu_maps));
    record_status("Docked mode configured",1);
    record_status("GPU tiled copies",copy_count);
    record_status("GPU upload bytes",copy_bytes);
    record_status("Archive reads",fs.reads-7);
#ifdef ACCOUNT_STAGE
    if (gpu_map_cursor!=sizeof(gpu_live)) return 0;
#endif
    if (submitted_packets!=sizeof(push_buffers)/sizeof(*push_buffers)) return 0;
#ifdef POOL_STAGE
    return tasks[19].core==expected_tasks[19].core && queued_frames==3 && submissions==POOL_SUBMITS && task_count==ENGINE_COUNT &&
           push.writes==POOL_WRITES && copy_count==POOL_COPIES && copy_bytes==POOL_BYTES;
#elif defined(ACCOUNT_STAGE)
    return queued_frames==3 && submissions==12 && task_count==ENGINE_COUNT && push.writes==6332 &&
           copy_count==104 && copy_bytes==5956428;
#elif ENGINE_COUNT >= 25
    if (queued_frames!=3 || submissions!=11 || push.writes!=6297 || copy_count!=104 ||
        copy_bytes!=5956428 || task_count!=25) return 0;
    return finish_flip_io(owner,current);
#elif ENGINE_COUNT >= 23
    if (current==&parked_cpu[19]) {
        if (queued_frames!=2 || submissions!=8 || push.writes!=6125 || !at_service(current,28) || current->x[2]!=0x143 ||
            copy_count!=103 || copy_bytes!=1762124 || fs.reads!=4316) return 0;
        *owner=*current;
        return 1;
    }
#endif
    if (current!=owner) {
        if (copy_count!=103 || copy_bytes!=1762124 || fs.reads!=4316 ||
            !at_service(current,28) || current->x[2]!=0x142) return 0;
        *owner=*current;
        return 1;
    }
    return copy_count==81 && copy_bytes==122040 && fs.reads==4274 &&
        at_service(owner,28) && owner->x[2]==0x112 && owner->x[3]==52;
}
static int run_io_workers(Cpu *owner) {
    if (!at_service(owner,27) || owner->tpidrro!=GAME_TLR) return 0;
    resume_guest(owner,0);
    for (unsigned i=13;i<=15;i++) {
        if (!start_engine_task(owner,i)) {
            record_status("IO worker mismatch",i);
            record_status("GameThread PC",owner->pc);
            return 0;
        }
    }
    if (!at_service(owner,33) || owner->x[0]!=0x105 || owner->tpidrro!=GAME_TLR) return 0;
    uint32_t m[64],out[64]={0};
    memcpy(m,game_tls,sizeof(m));
    if (!boost_request(m,out)) return 0;
    record_status("Guest CPU boost mode",m[12]);
    memcpy(game_tls,out,sizeof(out));
    ++ipc_count;
    resume_guest(owner,0);
    if (!start_engine_task(owner,16) || !start_engine_task(owner,17)) return 0;
    if (!read_archives(owner,118,191) || fs.reads!=198) return 0;
    record_status("UE total archive reads",fs.reads-7);
    return run_platform(owner);
}
static int run_engine(Cpu *owner) {
    game.priority=owner->x[1];
    record_status("GameThread priority changed",game.priority);
    resume_guest(owner,0);
    for (unsigned i=1;i<=9;i++) {
        if (!start_engine_task(owner,i)) {
            record_status("engine task mismatch",i);
            record_status("GameThread PC",owner->pc);
            return 0;
        }
        if (i==1 && !read_archives(owner,15,16)) return 0;
    }
    if (game.core!=1 || game.mask!=7 || task_count!=10) return 0;
    record_status("UE workers waiting",8);
    if (!read_archives(owner,16,27)) return 0;
    const unsigned ends[]={31,41,41,55};
    unsigned next=27;
    for (unsigned i=0;i<4;i++) {
        if (!at_service(owner,0x21) || owner->tpidrro!=GAME_TLR) return 0;
        uint32_t m[64],out[64]={0};
        memcpy(m,game_tls,sizeof(m));
        if (i<3) {
            if (owner->x[0]!=0x105 || m[0]!=6 || m[1]!=12 || m[4]!=0x100001 ||
                m[5]!=3 || m[8]!=0x49434653 || m[9]!=1 || m[10]!=21) return 0;
            out[1]=16; out[8]=0x4f434653;
            memcpy(out+12,"en-US",5);
            record_status("UE language en-US",i+1);
        } else if (owner->x[0]!=0x110 || m[14]!=100 || !timezone_request(m,out)) return 0;
        memcpy(game_tls,out,sizeof(out));
        ++ipc_count;
        resume_guest(owner,0);
        if (next<ends[i] && !read_archives(owner,next,ends[i])) return 0;
        next=ends[i];
    }
    if (!at_service(owner,0x21) || owner->x[0]!=0x115 || fs.reads!=62) return 0;
    if (!read_archives(owner,55,118) || fs.reads!=125 || task_count!=11) return 0;
    record_status("UE archive reads",fs.reads-7);
    if (!at_service(owner,14) || owner->tpidrro!=GAME_TLR || owner->x[2]!=game.handle) return 0;
    owner->x[1]=game.core;
    owner->x[2]=game.mask;
    resume_guest(owner,0);
    if (core_checks!=1 || !start_engine_task(owner,10)) return 0;
    if (!at_service(owner,0x21) || owner->tpidrro!=GAME_TLR || owner->x[0]!=sm_session ||
        LD32(GAME_TLR)!=17 || LD32(GAME_TLR+4)!=2 || memcmp(game_tls+8,"ssl:s",8)) return 0;
    record_status("GameThread requested ssl:s",sm_session);
    return run_http(owner) && run_io_workers(owner);
}
static int run_threads(Cpu *main_cpu) {
    if (!at_service(main_cpu,9) || !worker.handle || main_cpu->x[0]!=worker.handle) return 0;
    Cpu child={0};
    child.pc=worker.entry;
    child.x[0]=worker.arg;
    child.sp=worker.sp;
    child.tpidrro=CHILD_TLR;
    record_status("StartThread",worker.handle);
    INIT_ENTRY(&child);
    if (!at_service(&child,26) || child.x[0]!=THREAD_HANDLE || child.x[2]!=worker.handle) return 0;
    uint64_t lock=child.x[1];
    resume_guest(main_cpu,0);
    if (!at_service(main_cpu,27) || main_cpu->x[0]!=lock || (lock & 3) ||
        LD32(lock)!=(THREAD_HANDLE|0x40000000u)) return 0;
    ST32(lock,worker.handle);
    record_status("mutex handed to worker",worker.handle);
    resume_guest(&child,0);
    if (!waiting_on(&child,0)) return 0;
    resume_guest(main_cpu,0);
    if (!at_service(main_cpu,25) || main_cpu->x[0]!=worker.handle) return 0;
    /* Defer the cancelled worker until the main thread blocks. */
    resume_guest(main_cpu,0);
    if (!waiting_on(main_cpu,0x109) || focus!=EVENT_READY) return 0;
    child.x[1]=UINT32_MAX;
    resume_guest(&child,0xec01u);
    if (!waiting_on(&child,events[1]) || child.sp!=CHILD_SP ||
        memcmp(child.x,child_regs,sizeof(child_regs)) ||
        memcmp(child.v,child_vectors,sizeof(child_vectors))) return 0;
    record_status("worker waiting on event",events[1]);
    focus=WAIT_COMPLETE;
    main_cpu->x[1]=0;
    resume_guest(main_cpu,0);
    if (memory_error || main_cpu->pc!=initial_regs[3] || focus!=FOREGROUND ||
        focus_settings!=2 || closed_count!=3 || !pctl_initialized || !clock_base ||
        clock_reads!=12 || map_count!=3) return 0;
    record_status("module callback main DT_INIT",0);
    uint64_t saved_sp=main_cpu->sp, sdk_return=main_cpu->x[30];
    if (sdk_return!=0x700a510ee0ull) return 0;
    main_cpu->pc=MAIN_INIT;
    main_cpu->x[30]=0x30000010;
    INIT_ENTRY(main_cpu);
    if (memory_error || ctor_count!=CTOR_GOAL || ctor_returns!=ctor_count || main_cpu->pc!=0x30000010ull ||
        main_cpu->sp!=saved_sp || LD32(0x70077a3aecull)!=2) return 0;
    record_status("main DT_INIT returned",ctor_count);
    for (active_module=0; active_module<2; ++active_module) {
        extra_count=in_constructor=0;
        main_cpu->pc=extra_modules[active_module][0];
        main_cpu->x[30]=0x30000010ull;
        INIT_ENTRY(main_cpu);
        if (memory_error || main_cpu->pc!=0x30000010ull || main_cpu->sp!=saved_sp ||
            in_constructor || extra_count!=extra_modules[active_module][2]) return 0;
        record_status(active_module ? "sdk DT_INIT returned" : "subsdk0 DT_INIT returned",extra_count);
    }
    main_cpu->pc=main_cpu->x[30]=sdk_return;
    INIT_ENTRY(main_cpu);
    if (!at_service(main_cpu,9) || !game_entered || game.id!=3 || main_cpu->x[0]!=game.handle) return 0;
    Cpu task={0};
    task.pc=game.entry; task.x[0]=game.arg; task.sp=game.sp; task.tpidrro=GAME_TLR;
    record_status("StartThread GameThread",game.handle);
    INIT_ENTRY(&task);
    if (!at_service(&task,26) || task.x[0]!=THREAD_HANDLE || task.x[2]!=game.handle) return 0;
    uint64_t game_lock=task.x[1];
    resume_guest(main_cpu,0);
    if (!at_service(main_cpu,27) || main_cpu->x[0]!=game_lock ||
        LD32(game_lock)!=(THREAD_HANDLE|0x40000000u)) return 0;
    ST32(game_lock,game.handle);
    resume_guest(&task,0);
    if (!game_running || task.pc!=0x700a5756bcull || !at_service(&task,0x21) ||
        task.x[0]!=sm_session || LD32(GAME_TLR)!=17 || LD32(GAME_TLR+4)!=2 ||
        memcmp(game_tls+8,"fsp-srv",8)) return 0;
    record_status("GameThread requested fsp-srv",sm_session);
    if (!run_filesystem(&task) || !run_offline_startup(&task) || !run_archives(&task) || !run_engine(&task)) return 0;
    *main_cpu=task;
    return 1;
}

void ff_init_probe(char *text) {
#ifdef __FreeBSD__
    strcpy(text, "FAIL: direct memory");
    if (!(pool=direct_buffer(BACKING_BYTES))) {record_status("guest pool allocation",-1);return;}
#if ENGINE_COUNT >= 23
    if (!(linear_frames=direct_buffer(FRAME_COUNT*sizeof(linear_frames[0])))) {record_status("frame allocation",-1);return;}
#ifdef BULK_STAGE
    if (!(full_hd=direct_buffer(3*sizeof(full_hd[0])))) {record_status("1080p frame allocation",-1);return;}
#endif
#endif
#endif
#ifdef FF_LOADED_CODE
    strcpy(text, "FAIL: game code library");
    if (!load_game_code()) return;
#endif
    strcpy(text, "FAIL: RomFS cache");
    if (SDK_START && !load_rom()) return;
    strcpy(text, "FAIL: module mapping");
    for (size_t i = 0; i < sizeof(images)/sizeof(images[0]); ++i) {
        struct Image *image = &images[i];
        char path[256] = IMAGE_DIR;
        strcat(path, image->name);
        int fd = open(path, O_RDONLY);
        if (fd < 0) { record_status(path, fd); goto done; }
        struct stat st;
        if (fstat(fd, &st) || (uint64_t)st.st_size != image->size) {
            close(fd); record_status("image size mismatch", -1); goto done;
        }
#ifdef __FreeBSD__
        image->mapping = read_direct(fd, image->size);
        if (!image->mapping) image->mapping = MAP_FAILED;
#else
        image->mapping = mmap(NULL, image->size, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
#endif
        close(fd);
        if (image->mapping == MAP_FAILED) {
            image->mapping = NULL; record_status(image->name, -1); goto done;
        }
        record_status(image->name, 0);
    }
    Cpu cpu = {0};
    cpu.sp = STACK_BASE + sizeof(guest_stack);
    memcpy(cpu.x, initial_regs, sizeof(initial_regs));
    record_status(SDK_START ? "entering nn::init::Start" : "entering main DT_INIT", 0);
    gpu_transfer_ready=offline_closed=pak_queries=transfer_ready=0;
    task_count=core_checks=0;
    memset(tasks,0,sizeof(tasks));
    memset(platform_calls,0,sizeof(platform_calls));
    forget_pages();
    game_entered=game_running=0;
    memset(&game,0,sizeof(game));
    memset(&fs,0,sizeof(fs));
    memset(game_tls,0,sizeof(game_tls));
    ro_count = 0;
    attribute_count = 0;
    info_count = thread_calls = query_count = sm_session = 0;
#ifdef BULK_STAGE
    memset(in_use,0,sizeof(in_use));
    next_free=0;
#endif
    ipc_count = registered_client = map_count = ctor_count = ctor_returns = mapped_bytes = 0;
    memset(&worker,0,sizeof(worker));
#ifdef ACCOUNT_STAGE
    service_active=0;
#endif
    test_ticks=object_count=resource_id=exit_policy=events[0]=events[1]=0;
    memset(sessions, 0, sizeof(sessions));
    memory_error = 0;
    memset(guest_stack, 0, sizeof(guest_stack));
    memset(thread_page, 0, sizeof(thread_page));
    memset(child_page,0,sizeof(child_page));
    utc_rule=0;
    hid_base=clock_base=clock_reads=0;
    focus=NO_EVENT;
    focus_settings=closed_count=time_handle=pctl_initialized=0;
    cpu.tpidrro = TLR_BASE;
    if (!SDK_START) guest_store(TLR_BASE + 0x1f8, TLR_BASE + 0x200, 8);
    if (!SDK_START) guest_store(TLR_BASE + 0x200 + 0x1b0, THREAD_HANDLE, 4);
    INIT_ENTRY(&cpu);
    if (SDK_START && !run_threads(&cpu)) {
        record_status("thread checkpoint failed", (int)cpu.pc);
        memory_error=1;
    }
    if (SDK_START && !memory_error) {
        for (unsigned i=0;i<map_count && i<MAP_COUNT;i++)
            if (maps[i].addr!=expected_maps[i][0] || maps[i].length!=expected_maps[i][1])
                memory_error=1;
        if (memcmp(pool, expected_page, sizeof(expected_page)) ||
            ipc_count != CHECK_IPC || map_count!=MAP_COUNT || mapped_bytes!=MAP_BYTES || !sessions[0].child || !sessions[1].handle ||
            !sessions[2].child || object_count!=8 || !resource_id || !exit_policy ||
            !events[0] || !events[1] || !worker.handle || !time_handle ||
            worker.dst!=WORKER_DST || worker.src!=WORKER_SRC || worker.entry!=WORKER_ENTRY ||
            worker.arg!=WORKER_ARG || worker.priority!=28 || worker.core!=2 || worker.mask!=4)
            memory_error = 1;
        uint64_t thread = guest_load(TLR_BASE + 0x1f8, 8);
        if (!thread || guest_load(thread + 0x1b0, 4) != THREAD_HANDLE)
            memory_error = 1;
    }
    for (size_t i=0; i<sizeof(full_pages)/sizeof(full_pages[0]); ++i) {
        const unsigned char *page=guest_pointer(full_pages[i].addr,4096);
        if (!page) {memory_error=1; break;}
        if (data_digest(page,4096)!=full_pages[i].hash) {
            record_status("guest page mismatch",full_pages[i].addr>>12);
            memory_error=1;
#ifdef FF_PAGE_DIAGNOSTICS
            static unsigned emitted;
            if (emitted++<128) {
                char path[128];
                snprintf(path,sizeof(path),IMAGE_DIR "diff-%llx.bin",(unsigned long long)full_pages[i].addr);
                FILE *fp=fopen(path,"wb");
                if (fp) {fwrite(page,1,4096,fp);fclose(fp);}
            }
#else
            break;
#endif
        }
    }
    if (memory_error || query_count != CHECK_QUERIES || thread_calls != (SDK_START ? 3 : 0) ||
        info_count != sizeof(info_order)/sizeof(info_order[0]) || attribute_count != sizeof(expected_attributes)/sizeof(expected_attributes[0]) ||
        memcmp(attributes, expected_attributes, sizeof(expected_attributes)) || cpu.pc != INIT_CHECKPOINT ||
        !ranges_valid() || cpu.sp != EXPECTED_SP ||
        memcmp(expected_regs, cpu.x, sizeof(expected_regs)) ||
        memcmp(expected_vectors, cpu.v, sizeof(expected_vectors)) ||
        memcmp(expected_frame, guest_stack, sizeof(expected_frame))) {
        strcpy(text, "FAIL: initializer checkpoint");
    } else if (SDK_START) {
        record_status("NVN bootstrap calls",platform_calls[0]);
        record_status("Npad state calls",platform_calls[1]);
        record_status("Audio renderer open calls",platform_calls[2]);
        record_status("SDK GetInfo calls", info_count);
        record_status("IPC replies", ipc_count);
        record_status("clock page reads",clock_reads);
        record_status("physical mappings",map_count);
        record_status("mapped bytes",mapped_bytes);
#ifdef BULK_STAGE
        strcpy(text,"PASS: UE 1080p startup");
#elif defined(INPUT_STAGE)
        strcpy(text,"PASS: UE Npad setup");
#elif defined(POOL_STAGE)
        strcpy(text,"PASS: UE worker restart");
#elif defined(STREAM_STAGE)
        strcpy(text,"PASS: UE stereo mixer");
#elif defined(MEDIA_STAGE)
        strcpy(text,"PASS: UE loading thread");
#elif defined(AUDIO_STAGE)
        strcpy(text,"PASS: UE audio setup");
#elif defined(ACCOUNT_STAGE)
        strcpy(text,"PASS: UE account and saves");
#else
        strcpy(text, ENGINE_COUNT>=25 ? "PASS: UE flip and assets" : ENGINE_COUNT>=23 ? "PASS: UE startup clears" : "PASS: UE NVN bootstrap");
#endif
    } else {
        record_status("NPDM resource budget", RESOURCE_BUDGET);
        strcpy(text, "PASS: SDK read resource budget");
    }
done:
#ifdef __FreeBSD__
    // Direct memory stays mapped until the process exits.
    rom_data = NULL;
    for (size_t i = 0; i < sizeof(images)/sizeof(images[0]); ++i) images[i].mapping = NULL;
#else
    if (rom_data) { munmap(rom_data,ROM_PAGES*4096); rom_data=NULL; }
    for (size_t i = 0; i < sizeof(images)/sizeof(images[0]); ++i) {
        if (images[i].mapping) munmap(images[i].mapping, images[i].size);
        images[i].mapping = NULL;
    }
#endif
}
