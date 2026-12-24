#pragma once
#include "cpu.h"
extern int memory_error;
int record_status(const char *,int);
void platform_call(unsigned id);
void visit_ctor(unsigned index);
void ctor_returned(void);
void game_entry(Cpu *c);
void check_core_mask(Cpu *c);
int service_yield(Cpu *c,uint64_t pc);
void pak_search(Cpu *c);
uint16_t guest_lda16(uint64_t addr);
void guest_stl16(uint64_t addr,uint64_t v);
#define lda16 guest_lda16
#define stl16 guest_stl16
void guest_stl32(uint64_t addr,uint64_t v);
#define stl32 guest_stl32
uint32_t guest_lda32(uint64_t addr);
#define lda32 guest_lda32
void game_thread_entry(Cpu *c);
void extra_enter(unsigned module,uint64_t address);
void extra_returned(unsigned module);
void map_page(Cpu *cpu);
void apply_guest_attribute(Cpu *c);
void apply_guest_readonly(Cpu *c);
uint64_t guest_load(uint64_t address, size_t size);
void guest_store(uint64_t address, uint64_t value, size_t size);
uint64_t guest_acquire64(uint64_t address);
uint8_t guest_acquire8(uint64_t address);
__uint128_t load_vector(uint64_t address);
void store_vector(uint64_t address, __uint128_t value);
uint32_t guest_exclusive_load(Cpu *cpu, uint64_t address);
uint32_t guest_exclusive_store(Cpu *cpu, uint64_t address, uint32_t value);
uint64_t guest_exclusive_load64(Cpu *cpu, uint64_t address);
uint32_t guest_exclusive_store64(Cpu *cpu, uint64_t address, uint64_t value);
uint8_t guest_ldx8(Cpu *c,uint64_t addr);
uint32_t guest_stx8(Cpu *c,uint64_t addr,uint8_t v);
void guest_stl64(uint64_t addr,uint64_t v);
void guest_lane_load(Cpu *c,int sz,int count,int idx,int reg,uint64_t addr);
#define sl_lds guest_lane_load
void guest_replicate(Cpu *c,int q,int sz,int count,int reg,uint64_t addr);
void guest_release8(uint64_t address, uint8_t value);
void get_memory_info(Cpu *cpu);
void query_memory(Cpu *cpu);
void get_thread_priority(Cpu *cpu);
void map_worker_stack(Cpu *cpu);
void create_worker(Cpu *cpu);
void set_worker_core(Cpu *cpu);
void get_thread_id(Cpu *cpu);
void connect_named_port(Cpu *cpu);
void close_session(Cpu *cpu);
void send_sync(Cpu *cpu);
void map_clock(Cpu *cpu);
#undef LD16
#define LD16(a) ((uint16_t)guest_load((a), 2))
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
#define lda8(a) guest_acquire8(a)
#undef LD128
#undef ST128
#define LD128(a) load_vector(a)
#define ST128(a,v) store_vector(a,v)
#define ldx64(c,a) guest_exclusive_load64(c,a)
#define stx64(c,a,v) guest_exclusive_store64(c,a,v)
#define ldx32(c,a) guest_exclusive_load(c,a)
#define stx32(c,a,v) guest_exclusive_store(c,a,v)
#define stl8(a,v) guest_release8(a,v)
uint16_t guest_ldx16(Cpu *c,uint64_t addr);
uint32_t guest_stx16(Cpu *c,uint64_t addr,uint16_t v);
#define ldx16 guest_ldx16
#define stx16 guest_stx16
#define ldx8 guest_ldx8
#define stx8 guest_stx8
#define stl64 guest_stl64
#define sl_ldr guest_replicate

void guest_multi_load(Cpu *c,int q,int sz,int count,int rpt,int reg,uint64_t addr);
#define sl_ldm guest_multi_load
void guest_multi_store(Cpu *c,int q,int sz,int count,int rpt,int reg,uint64_t addr);
void guest_lane_store(Cpu *c,int sz,int count,int idx,int reg,uint64_t addr);
#define sl_stm guest_multi_store
#define sl_sts guest_lane_store
