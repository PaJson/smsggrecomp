/*
 * function_finder.c — static reachability + per-function trace.
 * See function_finder.h and PRINCIPLES #16.
 */
#include "function_finder.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

/* ---- FuncList ---- */
void funclist_init(FuncList *fl){ memset(fl, 0, sizeof *fl); }
void funclist_free(FuncList *fl){ free(fl->items); free(fl->ref_from); free(fl->ref_to); memset(fl, 0, sizeof *fl); }

/* Any discovered entry at this address, regardless of bank (code-vs-data oracle
 * for dense jump-table bounding: a table cannot extend across known code). */
static bool funclist_has_code(const FuncList *fl, uint16_t addr,int bank){
    for (int i=0;i<fl->count;i++)
        if (fl->items[i].addr==addr && fl->items[i].is_entry &&
            (addr<0x400 || (fl->items[i].bank>=0?fl->items[i].bank:addr>>14)==bank)) return true;
    return false;
}
int funclist_find(const FuncList *fl, uint16_t addr, int bank){
    for (int i=0;i<fl->count;i++)
        if (fl->items[i].addr==addr && fl->items[i].bank==bank) return i;
    return -1;
}
int funclist_add(FuncList *fl, uint16_t addr, int bank, const char *name,
                 uint8_t source, bool is_entry){
    int idx = funclist_find(fl, addr, bank);
    if (idx >= 0){
        fl->items[idx].source |= source;
        if (is_entry) fl->items[idx].is_entry = true;
        if (name && name[0] && fl->items[idx].name[0]=='\0')
            snprintf(fl->items[idx].name,sizeof(fl->items[idx].name),"%s",name);
        return idx;
    }
    if (fl->count==fl->cap){ fl->cap = fl->cap? fl->cap*2:64;
        fl->items=(FuncEntry*)realloc(fl->items,(size_t)fl->cap*sizeof(FuncEntry)); }
    FuncEntry *e=&fl->items[fl->count];
    memset(e,0,sizeof(*e));
    e->addr=addr; e->bank=bank; e->source=source; e->is_entry=is_entry;
    if (name && name[0]) snprintf(e->name,sizeof(e->name),"%s",name);
    else if (bank >= 0)  snprintf(e->name,sizeof(e->name),"func_%04X_b%d",addr,bank);
    else                 snprintf(e->name,sizeof(e->name),"func_%04X",addr);
    return fl->count++;
}

void ff_seed_vectors(FuncList *fl){
    funclist_add(fl, Z80_RESET_VECTOR, -1, "vec_reset", FUNC_SRC_VECTOR, true);
    funclist_add(fl, Z80_IRQ_VECTOR,   -1, "vec_irq",   FUNC_SRC_VECTOR, true); /* 0x38 (== RST 38) */
    funclist_add(fl, Z80_NMI_VECTOR,   -1, "vec_nmi",   FUNC_SRC_VECTOR, true);
    for (int i=0;i<8;i++){
        char nm[16]; snprintf(nm,sizeof(nm),"rst_%02X",Z80_RST_VECTORS[i]);
        funclist_add(fl, Z80_RST_VECTORS[i], -1, nm, FUNC_SRC_VECTOR, true);
    }
}
int ff_visible_entries(const FuncList *fl,uint16_t start,int bank,uint16_t *out,int limit){
    int n=0;
    for(int i=0;i<limit && i<fl->count;i++){
        const FuncEntry *f=&fl->items[i];if(!f->is_entry)continue;
        int slot=f->addr>>14;
        int expected=f->addr<0x400?0:((slot==(start>>14)&&bank>=0)?bank:slot);
        int actual=f->addr<0x400?0:(f->bank>=0?f->bank:slot);
        if(expected==actual)out[n++]=f->addr;
    }
    return n;
}

/* ---- tracer ---- */
static void labels_add(TraceResult *t, uint16_t a){
    for (int i=0;i<t->label_count;i++) if (t->labels[i]==a) return;
    if (t->label_count==t->label_cap){ t->label_cap=t->label_cap?t->label_cap*2:16;
        t->labels=(uint16_t*)realloc(t->labels,(size_t)t->label_cap*sizeof(uint16_t)); }
    t->labels[t->label_count++]=a;
}
static bool insns_have(const TraceResult *t, uint16_t a){
    for (int i=0;i<t->insn_count;i++) if (t->insns[i].addr==a) return true;
    return false;
}
static void insns_add(TraceResult *t, uint16_t a, const Z80Insn *in){
    if (t->insn_count==t->insn_cap){ t->insn_cap=t->insn_cap?t->insn_cap*2:64;
        t->insns=(TracedInsn*)realloc(t->insns,(size_t)t->insn_cap*sizeof(TracedInsn)); }
    t->insns[t->insn_count].addr=a; t->insns[t->insn_count].insn=*in;
    t->insns[t->insn_count].skip=0; t->insns[t->insn_count].no_return=t->insns[t->insn_count].table=false; t->insn_count++;
}
static bool is_entry_addr(const uint16_t *entries,int n,uint16_t a){
    for (int i=0;i<n;i++) if (entries[i]==a) return true;
    return false;
}

/* ---- per-slot bank tracking ---- *
 * The mapper idiom is `ld a,#n ; <stores that preserve A> ; ld ($FFFx),a`. A
 * naive "previous insn must be ld a,#n" match misses the very common case where
 * the loaded bank number is first stashed to a RAM mirror, e.g.
 *   ld a,$02 ; ld ($D118),a ; ld ($FFFE),a   (Sonic Blast GG reset)
 * so we instead carry the statically-known value of A across instructions and
 * apply it whenever a frame register is written. When A's value is not
 * statically determinable at a frame-register write, the slot bank becomes
 * runtime-determined and its targets are deferred to call_by_address. */
static int entry_slot2(uint16_t addr, int bank);
void bankstate_init(BankState *bs, uint16_t entry, int entry_bank){
    bs->slot[0]=0;     bs->slot[1]=1;     bs->slot[2]=2;
    bs->known[0]=true; bs->known[1]=true; bs->known[2]=false;
    bs->a_known = -1;
    bs->hl_known = -1;
    int es = entry >> 14;            /* entry's slot (0/1/2) */
    if (es < 3){
        /* the entry's own slot holds the bank its code is read from: its explicit bank, or for a fixed (-1)
         * entry the reset mapping (trace_function reads slot s from bank s, and the dispatch runs the
         * function only then). Before, a bank-2 routine's own calls into slot 2 were deferred: Sonic 1's
         * object routine $BB84 calls $BCA5 three times, which was registered only because bytes decoded as
         * code (a data word taken for a continuation) happened to write bank 2 first in address order. */
        bs->slot[es]  = entry_bank >= 0 ? entry_bank : es;
        bs->known[es] = true;
    }
    int s2 = es < 2 ? entry_slot2(entry, entry_bank) : -1;
    if (s2 >= 0){ bs->slot[2] = s2; bs->known[2] = true; }
}
/* True if `in` overwrites A with a value we don't model below (so A's tracked
 * value must drop to unknown). ld a,#n / inc a / dec a / xor a / sub a / and a /
 * or a are handled explicitly in bankstate_step; everything here is the rest of
 * the A-clobbering set. CP (no A write) and stores/ld r,a (A preserved) are not. */
static bool insn_clobbers_a(const Z80Insn *in){
    switch (in->prefix){
    case Z80_PFX_NONE: {
        uint8_t op = in->opcode;
        if (op >= 0x78 && op <= 0x7F) return true;       /* ld a,r / ld a,(hl)        */
        if (op >= 0x80 && op <= 0xB7) return true;        /* add..or a,r (cp 0xB8-BF: no) */
        switch (op){
            case 0x0A: case 0x1A: case 0x3A:              /* ld a,(bc)/(de)/(nn)       */
            case 0x07: case 0x0F: case 0x17: case 0x1F:   /* rlca rrca rla rra         */
            case 0x27: case 0x2F:                          /* daa cpl                   */
            case 0x08: case 0xF1:                          /* ex af,af' ; pop af        */
            case 0xC6: case 0xCE: case 0xD6: case 0xDE:   /* add/adc/sub/sbc a,n       */
            case 0xE6: case 0xEE: case 0xF6:              /* and/xor/or n (cp n 0xFE:no)*/
                return true;
        }
        return false;
    }
    case Z80_PFX_ED: {
        switch (in->opcode){
            case 0x44: case 0x4C: case 0x54: case 0x5C:   /* neg (and mirrors)         */
            case 0x64: case 0x6C: case 0x74: case 0x7C:
            case 0x57: case 0x5F:                          /* ld a,i ; ld a,r           */
            case 0x67: case 0x6F:                          /* rrd ; rld                 */
                return true;
        }
        return false;
    }
    case Z80_PFX_DD: case Z80_PFX_FD: {
        uint8_t op = in->opcode;
        if (op == 0x3E || op == 0x3C || op == 0x3D) return true;  /* ld/inc/dec a (rare) */
        if (op >= 0x78 && op <= 0x7F) return true;        /* ld a,(ix+d)/ixh/ixl       */
        if (op >= 0x80 && op <= 0xB7) return true;        /* alu a,(ix+d)/ixh/ixl      */
        return false;
    }
    case Z80_PFX_CB: {                                     /* rot/shift & res/set on A  */
        uint8_t op = in->opcode;
        if ((op & 0x07) == 0x07 && (op < 0x40 || op >= 0x80)) return true;
        return false;
    }
    default:                                               /* DDCB/FDCB act on (IX/IY+d)*/
        return false;
    }
}
/* Mapper write of a known value `v` to frame register `reg` ($FFFD/E/F). */
static void bank_write_reg(BankState *bs, uint16_t reg, int v){
    int slot = reg==0xFFFD?0 : reg==0xFFFE?1 : reg==0xFFFF?2 : -1;
    if (slot < 0) return;
    if (v >= 0){ bs->slot[slot] = v & 0xFF; bs->known[slot] = true; }
    else         bs->known[slot] = false;                /* runtime-determined: defer */
}
static void bank_set(BankState *bs, int slot){
    if (bs->a_known >= 0){ bs->slot[slot] = bs->a_known; bs->known[slot] = true; }
    else                   bs->known[slot] = false;       /* runtime-determined: defer */
}
static int g_slot2_bank = -1;                /* [mapper] slot2_bank: see function_finder.h */
void ff_set_slot2_bank(int bank){ g_slot2_bank = bank; }
/* The bank slot 2 holds when a routine of slot 0 / 1 starts, for one that is reached through a table ([functions]
 * inline_table / hl_table) after a bank was mapped: Ys' status line does `ld a,7 ; ld ($FFFF),a ; .. ; ld hl,$60D2 ;
 * rst $08`, and two of the steps call bank 7. slot2 -1 = reached with several banks (or an unknown one): the usual one. */
#define MAX_ENTRY_SLOT2 1024
static struct { uint16_t addr; int bank, slot2; } g_eslot2[MAX_ENTRY_SLOT2];
static int g_eslot2_n;
static int entry_slot2_find(uint16_t addr, int bank){
    for (int i=0;i<g_eslot2_n;i++) if (g_eslot2[i].addr==addr && g_eslot2[i].bank==bank) return i;
    return -1;
}
static int entry_slot2(uint16_t addr, int bank){
    int i = g_slot2_bank < 0 ? -1 : entry_slot2_find(addr, bank);
    return i < 0 ? -1 : g_eslot2[i].slot2;
}
/* `table`: reached through a table (a first note is made); otherwise a plain call or jump, which only speaks against one */
static bool entry_slot2_note(const BankState *bs, uint16_t addr, int bank, bool table){
    int s2 = bs->known[2] ? bs->slot[2] : -1, i = entry_slot2_find(addr, bank);
    if (g_slot2_bank < 0 || addr >= 0x8000) return false;
    if (i < 0){
        if (!table || g_eslot2_n >= MAX_ENTRY_SLOT2) return false;
        g_eslot2[g_eslot2_n].addr = addr; g_eslot2[g_eslot2_n].bank = bank; g_eslot2[g_eslot2_n++].slot2 = s2;
        return s2 >= 0;
    }
    if (g_eslot2[i].slot2 == s2 || g_eslot2[i].slot2 < 0) return false;
    g_eslot2[i].slot2 = -1;
    return true;
}
/* Pager registry: functions whose straight-line effect (entered with A=bank) is
 * one or more Sega mapper writes `ld ($FFFD/E/F),a`, mapping a value into a slot.
 * The bank-multiplexed dispatch idiom `ld a,bank ; call pager ; call $8xxx` sets
 * the slot bank inside the helper, so bank state must follow the call to resolve
 * which (addr,bank) variant the subsequent slot call reaches.
 *
 * The written value is modeled exactly as a function of the incoming A: either a
 * CONSTANT (A was reloaded, e.g. rst $08 does slot0<-0) or AFFINE A+delta (e.g.
 * rst $10 does slot1<-A+1, slot2<-A+2; $2078 does slot2<-A). A pager can write
 * multiple slots. Mis-modeling this (assuming slot<-A verbatim) seeds wrong-bank
 * variants -> miscompiles, so the transform is tracked precisely.
 * PG_UNKNOWN: it writes a value from memory, e.g. the bank a push-bank helper kept (Wonder Boy III $1036): what the
 * caller had mapped is gone. Only for slot 2 of a game with a usual bank there ([mapper] slot2_bank). */
typedef enum { PG_CONST, PG_AFFINE, PG_UNKNOWN } PagerMode;
static struct {
    uint16_t addr; int n;
    struct { int slot; PagerMode mode; int val; } eff[3];   /* val = const, or affine delta */
} g_pager[64];
static int g_pager_n;
static int pager_index(uint16_t addr){
    for (int i=0;i<g_pager_n;i++) if (g_pager[i].addr==addr) return i;
    return -1;
}
void bankstate_step(BankState *bs, const TracedInsn *cur, const TracedInsn *prev){
    (void)prev;
    const Z80Insn *in = &cur->insn;
    /* HL-addressed mapper writes: `ld hl,$FFFx ; ld (hl),n` (or `ld (hl),a`), as in
     * Phantasy Star's CallSndUpdate (`ld hl,$FFFF ; ld (hl),:Bank12 ; jp $8043`).
     * HL is only trusted for the single next instruction (conservative). */
    {
        int hl_prev = bs->hl_known;
        bs->hl_known = -1;
        if (in->prefix == Z80_PFX_NONE){
            if (in->opcode == 0x21) bs->hl_known = in->imm;                               /* ld hl,nn */
            else if (hl_prev >= 0xFFFC && hl_prev <= 0xFFFF){
                if (in->opcode == 0x36) bank_write_reg(bs, (uint16_t)hl_prev, in->imm & 0xFF); /* ld (hl),n */
                else if (in->opcode == 0x77) bank_write_reg(bs, (uint16_t)hl_prev, bs->a_known); /* ld (hl),a */
            }
        }
    }
    if (in->prefix == Z80_PFX_NONE){
        switch (in->opcode){
        case 0x3E: bs->a_known = (uint8_t)in->imm; break;                         /* ld a,n */
        case 0x3C: if (bs->a_known>=0) bs->a_known=(bs->a_known+1)&0xFF; break;    /* inc a  */
        case 0x3D: if (bs->a_known>=0) bs->a_known=(bs->a_known-1)&0xFF; break;    /* dec a  */
        case 0xAF: bs->a_known = 0; break;                                        /* xor a  */
        case 0x97: bs->a_known = 0; break;                                        /* sub a  */
        case 0xA7: case 0xB7: break;                          /* and a / or a: A unchanged  */
        case 0x32:                                            /* ld (nn),a: A preserved     */
            switch (in->imm){
                case 0xFFFD: bank_set(bs,0); break;
                case 0xFFFE: bank_set(bs,1); break;
                case 0xFFFF: bank_set(bs,2); break;
            }
            break;
        default:
            if (insn_clobbers_a(in)) bs->a_known = -1;
            break;
        }
    } else if (insn_clobbers_a(in)){
        bs->a_known = -1;
    }
    /* `call pager` applies the pager's mapper writes (idiom: `ld a,bank ; call
     * pager ; call $8xxx`). Only an UNCONDITIONAL call is certain to run them; a
     * conditional call may be skipped, leaving the banks unchanged. A CONST write
     * applies regardless of A; an AFFINE write needs A statically known. */
    if (in->cf==Z80_CF_CALL && in->has_target){
        int pi = pager_index(in->target);
        if (pi >= 0){
            for (int e=0;e<g_pager[pi].n;e++){
                int sl=g_pager[pi].eff[e].slot;
                if (g_pager[pi].eff[e].mode==PG_CONST){
                    bs->slot[sl]=g_pager[pi].eff[e].val & 0xFF; bs->known[sl]=true;
                } else if (g_pager[pi].eff[e].mode==PG_AFFINE && bs->a_known>=0){
                    bs->slot[sl]=(bs->a_known + g_pager[pi].eff[e].val) & 0xFF; bs->known[sl]=true;
                } else {
                    bs->known[sl]=false;     /* unknown, or affine but A unknown: defer */
                }
            }
        }
    }
}
bool bankstate_target(const BankState *bs, uint16_t T, int *out_bank){
    if (T >= 0xC000) return false;           /* RAM, not code */
    int slot = T >> 14;
    int b = bs->slot[slot];
    if (!bs->known[slot]){
        if (slot != 2 || g_slot2_bank < 0) return false;       /* bank runtime-determined: defer */
        b = g_slot2_bank;
    }
    if (T < 0x0400) b = 0;                    /* fixed first 1 KB */
    *out_bank = (b == slot) ? -1 : b;         /* default mapping -> fixed (-1) */
    return true;
}

static const Z80Insn *tr_insn_at(const TraceResult *t, uint16_t a){
    for (int i=0;i<t->insn_count;i++) if (t->insns[i].addr==a) return &t->insns[i].insn;
    return NULL;
}

/* ---- routines whose CALL is followed by a text ([functions] inline_text): see function_finder.h ---- */
#define MAX_INLINE_TEXT 32
static uint16_t g_itext[MAX_INLINE_TEXT];
static int g_itext_n;
void ff_set_inline_text(const uint16_t *addrs, int count){
    g_itext_n = count < 0 ? 0 : count > MAX_INLINE_TEXT ? MAX_INLINE_TEXT : count;
    for (int i=0;i<g_itext_n;i++) g_itext[i]=addrs[i];
}
/* ---- jumps through a table of addresses ([functions] inline_table, hl_table, ix_table): see function_finder.h ---- */
#define MAX_TABLE_CALL 16
static uint16_t g_tcall[TC_KINDS][MAX_TABLE_CALL];
static int g_tcall_n[TC_KINDS];
void ff_set_table_calls(TableCallKind kind, const uint16_t *addrs, int count){
    g_tcall_n[kind] = count < 0 ? 0 : count > MAX_TABLE_CALL ? MAX_TABLE_CALL : count;
    for (int i=0;i<g_tcall_n[kind];i++) g_tcall[kind][i]=addrs[i];
}
#define MAX_TABLE_COUNT 256
static struct { uint16_t addr; int bank, count; } g_tcount[MAX_TABLE_COUNT];     /* tables whose length is known */
static int g_tcount_n;
void ff_set_table_counts(const uint16_t *addrs, const int *banks, const int *counts, int n){
    for (g_tcount_n=0; g_tcount_n<n && g_tcount_n<MAX_TABLE_COUNT; g_tcount_n++){
        g_tcount[g_tcount_n].addr=addrs[g_tcount_n]; g_tcount[g_tcount_n].count=counts[g_tcount_n];
        g_tcount[g_tcount_n].bank=banks[g_tcount_n]>=0 ? banks[g_tcount_n] : addrs[g_tcount_n]>>14;
    }
}
static int table_count_given(uint16_t base, int bank){       /* 0 = not given */
    for (int i=0;i<g_tcount_n;i++) if (g_tcount[i].addr==base && g_tcount[i].bank==bank) return g_tcount[i].count;
    return 0;
}
static bool is_table_call(TableCallKind kind, uint16_t T){
    for (int i=0;i<g_tcall_n[kind];i++) if (g_tcall[kind][i]==T) return true;
    return false;
}
/* The instruction at `a`, read under `bank` for its slot. */
static bool rom_insn(const SmsRom *rom, uint16_t a, int bank, Z80Insn *in){
    size_t off = rom_z80_to_offset(rom, a, bank);
    if (off==SIZE_MAX || off>=rom->size) return false;
    uint8_t buf[4]; for (int k=0;k<4;k++) buf[k]=rom_read_offset(rom, off+(size_t)k);
    z80_decode(buf,4,a,in);
    return !in->illegal;
}
static bool is_inline_text(const SmsRom *rom, uint16_t T){
    for (int i=0;i<g_itext_n;i++) if (g_itext[i]==T) return true;
    if (!g_itext_n || T>=0x8000) return false;
    Z80Insn in;                                             /* a jump-vector stub: `jp PRINT` */
    if (!rom_insn(rom, T, T>>14, &in) || in.prefix!=Z80_PFX_NONE || in.opcode!=0xC3) return false;
    for (int i=0;i<g_itext_n;i++) if (g_itext[i]==in.target) return true;
    return false;
}
/* Bytes from `a` up to and including the text's 0, or -1 (no end within the slot / 1 KB). */
static int inline_text_len(const SmsRom *rom, uint16_t a, int bank){
    for (int n=0; n<1024; n++){
        uint16_t p=(uint16_t)(a+n);
        if ((p>>14)!=(a>>14)) return -1;
        size_t off = rom_z80_to_offset(rom, p, bank);
        if (off==SIZE_MAX || off>=rom->size) return -1;
        if (rom_read_offset(rom, off)==0) return n+1;
    }
    return -1;
}

/* ---- what a routine does to its caller's stack (StackFx: see function_finder.h) ----
 * A symbolic walk over every path from the routine's entry: each word on the stack and in a register pair is
 * "this routine's return address", "the word above it" (the caller's own return address, or an argument the
 * caller pushed) or anything. What the walk cannot model (inc / dec / ld sp, a computed jump, slot-2 code of an
 * unknown bank, too many instructions) ends that path as FXO_UNKNOWN. A routine FX_TAKES / FX_LEAVES only when
 * every path does, else FX_NONE: the call returns normally, as before this analysis. */
static bool insn_writes_rp(const Z80Insn *in, int preg);
static bool insn_loads_mapper(const Z80Insn *in);
enum { SY_ANY = 0, SY_RET, SY_ABOVE };
enum { FXO_NORMAL = 1, FXO_KEEPS = 2, FXO_TAKES = 4, FXO_LEAVES = 8, FXO_UNKNOWN = 16 };   /* how a path ends */
#define FX_MEMO 8192
static struct { uint16_t addr; int16_t bank; bool busy, stored, returns; StackFx fx; } g_fx[FX_MEMO];
static int g_fx_n;
static const SmsRom *g_fx_rom;               /* the memo belongs to this ROM */
typedef struct {
    uint16_t a;
    uint8_t  st[40]; int sp;                  /* the words on the stack, top last */
    uint8_t  rg[6];                           /* bc de hl af ix iy */
    uint8_t  half[3];                         /* per symbol: bit 0 / 1 = its low / high byte was stored */
    bool     under;                           /* popped below SY_ABOVE */
    bool     mapped;                          /* the routine mapped a bank itself: slot 2 is no longer the usual one */
    bool     guess;                           /* a routine it called is only assumed to return normally */
} FxState;
static int fx_index(const SmsRom *rom, uint16_t F, int bank);
StackFx ff_stack_fx(const SmsRom *rom, uint16_t F, int bank){
    StackFx none = { FX_NONE, 0, false };
    int i = fx_index(rom, F, bank);
    return i < 0 || g_fx[i].busy ? none : g_fx[i].fx;
}
/* The bank of `slot` for code of a routine in slot `fslot` / `bank`, or -1 (slot 2 of an unknown bank). */
static int fx_bank(int slot, int fslot, int bank, bool mapped){
    return slot==fslot ? bank : slot==2 ? (mapped ? -1 : g_slot2_bank) : slot;
}
static uint32_t fx_hash(const FxState *s){
    uint32_t h=2166136261u;
#define FXH(v) (h=(h^(uint32_t)(v))*16777619u)
    FXH(s->a); FXH(s->a>>8); FXH(s->sp); FXH(s->under); FXH(s->mapped); FXH(s->guess);
    for (int k=0;k<s->sp;k++) FXH(s->st[k]);
    for (int k=0;k<6;k++) FXH(s->rg[k]);
    for (int k=1;k<3;k++) FXH(s->half[k]);
#undef FXH
    return h ? h : 1;
}
/* One instruction at s->a (`bank` = the bank of the routine's own slot `fslot`). Returns 0 and the next
 * address(es) in s->a / *alt (0 = none), or how the path ends (FXO_*; *words / *stored for TAKES / LEAVES). */
static int fx_step(const SmsRom *rom, FxState *s, int fslot, int bank, uint16_t *alt, int *words, bool *stored){
    uint16_t a=s->a; int slot=a>>14;
    *alt=0;
    if (a>=0xC000 || fx_bank(slot,fslot,bank,s->mapped)<0) return FXO_UNKNOWN;
    Z80Insn in;
    if (!rom_insn(rom, a, fx_bank(slot,fslot,bank,s->mapped), &in) || in.is_halt) return FXO_UNKNOWN;
    if (insn_loads_mapper(&in)) s->mapped=true;
    uint16_t next=(uint16_t)(a+in.length);
    uint8_t op=in.opcode;
    bool idx=in.prefix==Z80_PFX_DD||in.prefix==Z80_PFX_FD, plain=in.prefix==Z80_PFX_NONE;
    int ii=in.prefix==Z80_PFX_DD?4:5;
    int push=-1, pop=-1, both=-1;
    if (plain){
        if (op==0xC5||op==0xD5||op==0xE5||op==0xF5) push=(op>>4)-0xC;
        else if (op==0xC1||op==0xD1||op==0xE1||op==0xF1) pop=(op>>4)-0xC;
        else if (op==0x33||op==0x3B||op==0x31||op==0xF9) return FXO_UNKNOWN;
        else if (op==0x22 && in.imm>=0xC000) both=2;                           /* ld (nn),hl */
    } else if (idx){
        if (op==0xE5) push=ii; else if (op==0xE1) pop=ii;
        else if (op==0xF9) return FXO_UNKNOWN;
        else if (op==0x22 && in.imm>=0xC000) both=ii;                          /* ld (nn),ix/iy */
    } else if (in.prefix==Z80_PFX_ED){
        if (op==0x7B || in.cf==Z80_CF_RET) return FXO_UNKNOWN;                 /* ld sp,(nn) ; retn / reti */
        if ((op==0x43||op==0x53||op==0x63) && in.imm>=0xC000) both=(op>>4)-4;  /* ld (nn),bc/de/hl */
    }
    if (push>=0){ if (s->sp>=(int)sizeof s->st) return FXO_UNKNOWN; s->st[s->sp++]=s->rg[push]; }
    else if (pop>=0){ if (s->sp>0) s->rg[pop]=s->st[--s->sp]; else { s->rg[pop]=SY_ANY; s->under=true; } }
    else if ((plain||idx) && op==0xE3){                                        /* ex (sp),hl/ix/iy */
        int r=plain?2:ii; if (s->sp<1) return FXO_UNKNOWN;
        uint8_t v=s->st[s->sp-1]; s->st[s->sp-1]=s->rg[r]; s->rg[r]=v;
    }
    else if (plain && op==0xEB){ uint8_t v=s->rg[1]; s->rg[1]=s->rg[2]; s->rg[2]=v; }   /* ex de,hl */
    else if (plain && op==0xD9) s->rg[0]=s->rg[1]=s->rg[2]=SY_ANY;             /* exx */
    else if (both>=0) s->half[s->rg[both]]=3;
    else if ((plain||idx) && op>=0x70 && op<=0x75){                            /* ld (hl)/(ix+d),b..l */
        int r=op-0x70; s->half[s->rg[r>>1]] |= (r&1)?1:2;
    }
    else if (in.cf==Z80_CF_NONE) for (int p=0;p<6;p++) if (insn_writes_rp(&in,p)) s->rg[p]=SY_ANY;

    if (s->half[SY_RET]==3){                                                   /* stored, and off the stack */
        bool on=false; for (int k=0;k<s->sp;k++) if (s->st[k]==SY_RET) on=true;
        if (!on) return FXO_KEEPS;
    }
    if (in.cf==Z80_CF_RET || in.cf==Z80_CF_RET_COND){
        if (in.cf==Z80_CF_RET_COND) *alt=next;
        if (s->sp<1 || s->st[s->sp-1]!=SY_RET) return FXO_UNKNOWN;             /* dropped / a computed jump */
        int left=s->sp-1;
        if (left==1 && s->st[0]==SY_ABOVE) return FXO_NORMAL;
        if (left==0 && !s->under){ *words=1; *stored=s->half[SY_ABOVE]==3; return FXO_TAKES; }
        if (left>1 && s->st[0]==SY_ABOVE){ *words=left-1; return FXO_LEAVES; }
        return FXO_UNKNOWN;
    }
    if (in.cf==Z80_CF_JUMP){ if (!in.has_target) return FXO_UNKNOWN; s->a=in.target; return 0; }
    if (in.cf==Z80_CF_JUMP_COND){ if (!in.has_target) return FXO_UNKNOWN; *alt=in.target; }
    if (in.cf==Z80_CF_CALL || in.cf==Z80_CF_CALL_COND){
        for (int p=0;p<6;p++) s->rg[p]=SY_ANY;
        if (!in.has_target) return FXO_UNKNOWN;
        int ts=in.target>>14;
        if (is_table_call(TC_INLINE, in.target)) return FXO_UNKNOWN;             /* a computed jump */
        if (is_inline_text(rom, in.target)){
            int len=inline_text_len(rom, next, fx_bank(slot,fslot,bank,s->mapped));
            if (len<0) return FXO_UNKNOWN;
            next=(uint16_t)(next+len);
        } else if (ts>2 || fx_bank(ts,fslot,bank,s->mapped)<0) s->guess=true;
        else {
            int ci=fx_index(rom, in.target, fx_bank(ts,fslot,bank,s->mapped));
            StackFx c={FX_NONE,0,false}; if (ci>=0 && !g_fx[ci].busy) c=g_fx[ci].fx;
            if (ci<0 || g_fx[ci].busy || (c.kind==FX_NONE && !g_fx[ci].returns)) s->guess=true;
            if (c.kind==FX_KEEPS){
                /* it stores the address behind this CALL and its RET goes to the word on top: our own return
                 * address = we return to our caller (the rest of this routine runs later, from the stored address) */
                int e = s->sp==2 && s->st[1]==SY_RET && s->st[0]==SY_ABOVE ? FXO_NORMAL : FXO_UNKNOWN;
                if (!(c.always && in.cf==Z80_CF_CALL)) *alt=next;              /* ... or it comes back */
                return e;
            }
            if (c.kind==FX_TAKES && in.cf==Z80_CF_CALL){
                if (s->sp<1) return FXO_UNKNOWN;
                if (s->st[--s->sp]==SY_RET) return g_fx[ci].stored ? FXO_KEEPS : FXO_UNKNOWN;
            }
            if (c.kind==FX_LEAVES && in.cf==Z80_CF_CALL){
                s->mapped=true;               /* the word it leaves is typically the old bank (Ultima IV $07CE) */
                if (s->sp+c.words>(int)sizeof s->st) return FXO_UNKNOWN;
                for (int k=0;k<c.words;k++) s->st[s->sp++]=SY_ANY;
            }
        }
    }
    s->a=next;
    return 0;
}
static int fx_index(const SmsRom *rom, uint16_t F, int bank){
    if (!rom || F >= 0xC000) return -1;
    int fslot = F >> 14;
    if (bank < 0) bank = fslot;
    if (rom != g_fx_rom){ g_fx_rom = rom; g_fx_n = 0; }
    for (int i=0;i<g_fx_n;i++) if (g_fx[i].addr==F && g_fx[i].bank==bank) return i;
    if (g_fx_n >= FX_MEMO) return -1;
    int me = g_fx_n++;
    memset(&g_fx[me], 0, sizeof g_fx[me]);
    g_fx[me].addr=F; g_fx[me].bank=(int16_t)bank; g_fx[me].busy=true;     /* busy = recursion: FX_NONE */

    enum { MAXW = 256, SEEN = 4096 };
    FxState *work=(FxState*)malloc(MAXW*sizeof *work); uint32_t *seen=(uint32_t*)calloc(SEEN,sizeof *seen);
    if (!work || !seen){ fprintf(stderr,"[SmsRecomp] out of memory (stack effects)\n"); exit(1); }
    int n=0, nseen=0, mask=0, lw=0; bool stored=true, guess=false;
    memset(&work[0],0,sizeof work[0]);
    work[0].a=F; work[0].st[0]=SY_ABOVE; work[0].st[1]=SY_RET; work[0].sp=2; n=1;
    while (n>0){
        FxState s=work[--n];
        for (;;){
            uint32_t h=fx_hash(&s), p=h&(SEEN-1); bool dup=false;
            while (seen[p]){ if (seen[p]==h){ dup=true; break; } p=(p+1)&(SEEN-1); }
            if (dup) break;
            if (++nseen > SEEN*3/4){ mask|=FXO_UNKNOWN; n=0; break; }
            seen[p]=h;
            uint16_t alt; int words=0; bool st2=false;
            int e=fx_step(rom, &s, fslot, bank, &alt, &words, &st2);
            if (alt){                                                      /* the other way of a branch */
                if (n<MAXW){ work[n]=s; work[n].a=alt; n++; } else mask|=FXO_UNKNOWN;
            }
            if (!e) continue;
            if (e==FXO_LEAVES){ if (lw && lw!=words) mask|=FXO_UNKNOWN; lw=words; }
            if (e==FXO_TAKES && !st2) stored=false;
            if (s.guess) guess=true;
            mask|=e;
            break;
        }
    }
    free(work); free(seen);
    StackFx fx={FX_NONE,0,false};
    if (mask & FXO_KEEPS){ fx.kind=FX_KEEPS; fx.always=mask==FXO_KEEPS; }
    else if (mask==FXO_TAKES){ fx.kind=FX_TAKES; fx.words=1; fx.always=true; }
    else if (mask==FXO_LEAVES){ fx.kind=FX_LEAVES; fx.words=lw; fx.always=true; }
    g_fx[me].fx=fx; g_fx[me].stored=stored; g_fx[me].returns = mask==FXO_NORMAL && !guess; g_fx[me].busy=false;
    return me;
}
bool ff_returns(const SmsRom *rom, uint16_t F, int bank){
    int i=fx_index(rom, F, bank);
    return i>=0 && !g_fx[i].busy && g_fx[i].returns;
}
/* The same for the CALL insns[i] of a trace (its target's bank as trace_function reads it). */
static StackFx tr_call_fx(const TraceResult *t, const Z80Insn *in){
    StackFx none={FX_NONE,0,false};
    if (!t->rom || !in->has_target || !(in->cf==Z80_CF_CALL||in->cf==Z80_CF_CALL_COND)) return none;
    int ss=t->start>>14, ts=in->target>>14;
    if (ts>2 || (ts==2 && ss!=2)) return none;      /* slot 2 from outside: the trace does not know the bank */
    return ff_stack_fx(t->rom, in->target, ts==ss && t->bank>=0 ? t->bank : ts);
}
/* ... for code that knows the slots' banks at this point (the discovery pass, the code generator). */
StackFx ff_call_fx(const TraceResult *t, const BankState *bs, const Z80Insn *in){
    int b;
    if (t->rom && bs && in->has_target && bankstate_target(bs, in->target, &b)) return ff_stack_fx(t->rom, in->target, b);
    return tr_call_fx(t, in);
}
static bool fx_moves_sp(const TraceResult *t, const Z80Insn *in){
    StackFx f=tr_call_fx(t, in); return f.kind==FX_TAKES || f.kind==FX_LEAVES;
}

/* Classify `start` as a pager by symbolically executing its straight-line entry
 * path, tracking A as either CONST c or AFFINE (incoming + delta), and recording
 * every `ld ($FFFD/E/F),a` as a slot write of the current A expression. Mapper:
 * FFFD->slot0, FFFE->slot1, FFFF->slot2; $FFFC (RAM control) is ignored. Walks
 * fall-through only and stops the moment A becomes unmodelable (an unmodeled
 * A-clobber) or control flow leaves — so every recorded effect is exact. */
static void detect_pager(const TraceResult *tr, uint16_t start){
    uint16_t a = start;
    bool is_const=false; int cval=0, delta=0;        /* A = is_const? cval : (incoming+delta) */
    struct { int slot; PagerMode mode; int val; } eff[3]; int neff=0;
    bool reached_ret = false;     /* a pager's writes are only its effect if it then simply returns */
    bool unknown = false;         /* A was overwritten by something unmodelled (until a constant load) */
    int cur = -1;                 /* A = the bank this slot had at the start (`ld a,($FFFF)` or its copy in RAM, $DFFF) */
    struct { bool af, is_const, unknown; int cval, delta, cur; } st[8]; int sp=0;    /* the words it pushed: A's value, or another register */
    for (int guard=0; guard<32; guard++){
        const Z80Insn *in = tr_insn_at(tr, a);
        if (!in || in->prefix!=Z80_PFX_NONE) break;
        uint8_t op=in->opcode;
        if (in->cf == Z80_CF_RET){ reached_ret = true; break; }        /* (Ultima IV $07CE leaves the old bank on the stack) */
        if (op==0x32){                                       /* ld (nn),a (A preserved) */
            int slot = in->imm==0xFFFD?0 : in->imm==0xFFFE?1 : in->imm==0xFFFF?2 : -1;
            if (slot>=0 && cur==slot){                       /* the old bank is back: what it mapped before was not for good */
                int m=0; for (int e=0;e<neff;e++) if (eff[e].slot!=slot) eff[m++]=eff[e];
                neff=m; a=(uint16_t)(a+in->length); continue;
            }
            if (slot>=0 && unknown && !(slot==2 && g_slot2_bank>=0)) { neff = 0; break; }   /* an unknown value: no pager */
            if (slot>=0 && neff<3){
                eff[neff].slot=slot;
                eff[neff].mode=unknown?PG_UNKNOWN:is_const?PG_CONST:PG_AFFINE;
                eff[neff].val =is_const?(cval&0xFF):(delta&0xFF);
                neff++;
            }
        }
        else if (op==0xC5||op==0xD5||op==0xE5||op==0xF5){     /* push: Wonder Boy III $1023 `push hl ; push af ; (keeps the */
            if (sp==8) break;                                 /* old bank in a list) ; pop af ; ld ($FFFF),a ; pop hl ; ret` */
            st[sp].af=op==0xF5; st[sp].is_const=is_const; st[sp].unknown=unknown; st[sp].cval=cval; st[sp].cur=cur; st[sp++].delta=delta;
        }
        else if (op==0xC1||op==0xD1||op==0xE1||op==0xF1){     /* pop (below its own words: not a plain helper) */
            if (sp==0) break;
            sp--;
            if (op==0xF1){
                unknown=!st[sp].af || st[sp].unknown; is_const=st[sp].af && st[sp].is_const;
                cval=st[sp].cval; delta=unknown ? 0 : st[sp].delta; cur=st[sp].af ? st[sp].cur : -1;
            }
        }
        else if (op==0x3A && ((in->imm>=0xFFFD && in->imm<=0xFFFF) || (in->imm>=0xDFFD && in->imm<=0xDFFF))){
            cur=in->imm & 3; cur--; unknown=true; is_const=false; delta=0;          /* ...D / ...E / ...F = slot 0 / 1 / 2 */
        }
        else if (op==0x3E){ is_const=true; cval=(uint8_t)in->imm; unknown=false; cur=-1; }   /* ld a,n   */
        else if (op==0x3C){ if(is_const)cval++; else delta++; cur=-1; }       /* inc a    */
        else if (op==0x3D){ if(is_const)cval--; else delta--; cur=-1; }       /* dec a    */
        else if (op==0xAF||op==0x97){ is_const=true; cval=0; unknown=false; cur=-1; }        /* xor a / sub a */
        else if (op==0xA7||op==0xB7){ /* and a / or a: A value unchanged */ }
        else {
            if (in->cf != Z80_CF_NONE) break;                /* left the fall-through path */
            /* A overwritten by something not modelled (ld a,(nn) / ld a,r / pop af ...): unknown until a
               constant load. Golvellius Plus `Enter16: ld a,($FFFF) ; ld (SavedBank),a ; ld a,16 ;
               ld ($FFFF),a ; ret` saves the bank, then maps a constant one: a pager for bank 16. */
            if (insn_clobbers_a(in)) { unknown = true; is_const = false; delta = 0; cur = -1; }
        }
        a = (uint16_t)(a + in->length);
    }
    /* Phantasy Star Retranslation: `$0486 ld a,29 ; ld ($FFFE),a ; push ix ; call ... ; ld a,1 ; ld ($FFFE),a ; ret`
     * pages a bank in and RESTORES it. Walking only the first instructions (stopped by the DD-prefixed push)
     * made that look like a permanent slot-1 switch and the tracer then decoded bank 29 as code. */
    if (neff>0 && reached_ret && pager_index(start)<0 && g_pager_n < (int)(sizeof g_pager/sizeof g_pager[0])){
        g_pager[g_pager_n].addr=start; g_pager[g_pager_n].n=neff;
        for (int e=0;e<neff;e++){
            g_pager[g_pager_n].eff[e].slot=eff[e].slot;
            g_pager[g_pager_n].eff[e].mode=eff[e].mode;
            g_pager[g_pager_n].eff[e].val =eff[e].val;
        }
        g_pager_n++;
    }
}

/* Does `in` modify any part of register pair `preg` (0=BC 1=DE 2=HL 3=AF 4=IX
 * 5=IY)?  Used to trace a pushed register back to its defining `ld rr,nn` across
 * intervening instructions: the trace stops the moment the pair is redefined by
 * anything other than that immediate load. Errs toward TRUE (stop) on ambiguous
 * forms so a stale immediate is never mistaken for a live continuation. */
static bool insn_writes_rp(const Z80Insn *in, int preg){
    uint8_t op = in->opcode;
    /* A CALL / RST may return anything in any register: a pushed value is never resolved through
     * one. Golvellius $212B `ld hl,$2149 ; push hl ; ld a,$73 ; call $0E0B ; push hl ; ...` (the
     * asset loader returns the routine's address in HL): the second push was resolved to $2149, so
     * `$213D jr $2141` was compiled as a call with continuation $2149 and the jump to the routine
     * (GAME OVER + password) was dropped. */
    if (in->cf==Z80_CF_CALL || in->cf==Z80_CF_CALL_COND) return true;
    switch (in->prefix){
    case Z80_PFX_NONE:
        if (op==0xEB) return (preg==1 || preg==2);            /* ex de,hl   */
        if (op==0xE3) return (preg==2);                        /* ex (sp),hl */
        switch (preg){
        case 0: /* BC */ if (op==0x01||op==0x03||op==0x0B||op==0x06||op==0x0E||op==0xC1) return true;
                         return (op>=0x40 && op<=0x4F);        /* ld b,r / ld c,r */
        case 1: /* DE */ if (op==0x11||op==0x13||op==0x1B||op==0x16||op==0x1E||op==0xD1) return true;
                         return (op>=0x50 && op<=0x5F);        /* ld d,r / ld e,r */
        case 2: /* HL */ if (op==0x21||op==0x23||op==0x2B||op==0x26||op==0x2E||op==0x2A||op==0xE1) return true;
                         if (op==0x09||op==0x19||op==0x29||op==0x39) return true; /* add hl,rr */
                         return (op>=0x60 && op<=0x6F);        /* ld h,r / ld l,r */
        case 3: /* AF */ if (op==0xF1||op==0x08) return true; return insn_clobbers_a(in);
        default: return false;                                 /* unprefixed leaves IX/IY untouched */
        }
    case Z80_PFX_DD: case Z80_PFX_FD: {
        int self = (in->prefix==Z80_PFX_DD)?4:5;
        if (preg==self){
            if (op==0x21||op==0x23||op==0x2B||op==0x2A||op==0xE1) return true;
            if (op==0x09||op==0x19||op==0x29||op==0x39) return true;
            return (op==0x26||op==0x2E||(op>=0x60 && op<=0x6F));
        }
        if (preg==4||preg==5) return false;                    /* the other index reg is untouched */
        return true;                                           /* DD/FD ld/alu may hit B/C/D/E/A: conservative */
    }
    case Z80_PFX_ED:
        if (preg==0 && op==0x4B) return true;                  /* ld bc,(nn) */
        if (preg==1 && op==0x5B) return true;                  /* ld de,(nn) */
        if (preg==2 && (op==0x42||op==0x52||op==0x62||op==0x72||
                        op==0x4A||op==0x5A||op==0x6A||op==0x7A||op==0x6B||op==0x7B)) return true;
        if (op==0xA0||op==0xA1||op==0xA8||op==0xA9||
            op==0xB0||op==0xB1||op==0xB8||op==0xB9) return true; /* block ops touch BC/DE/HL */
        if (preg==3) return insn_clobbers_a(in);
        return false;
    case Z80_PFX_CB:
        if (op>=0x40 && op<=0x7F) return false;                /* BIT: no write */
        switch (op&7){ case 0: case 1: return preg==0; case 2: case 3: return preg==1;
                       case 4: case 5: return preg==2; case 7: return preg==3; default: return false; }
    default: return true;                                      /* DDCB/FDCB etc.: conservative */
    }
}
static bool push_feeds_call(const TraceResult *t, int i);
bool trace_computed_call(const TraceResult *t, uint16_t jp_addr, uint16_t *cont_addr){
    uint16_t pa; return trace_computed_call_push(t, jp_addr, cont_addr, &pa);
}
bool trace_computed_call_push(const TraceResult *t, uint16_t jp_addr, uint16_t *cont_addr, uint16_t *push_addr){
    /* The Z80 synthesises `call (hl)` as `ld rr,ret ; push rr ; ... ; jp (hl)`.
     * The push is often immediately before the jp, but it can be SEPARATED from
     * it by the address computation that reloads the jump register — notably a
     * jump-table fetch: `ld hl,ret ; push hl ; ld hl,base ; add hl,bc ; ld c,(hl)
     * ; inc hl ; ld h,(hl) ; ld l,c ; jp (hl)`. So recover the continuation as
     * the 16-bit immediate that fed whatever value is still on TOP of the stack
     * at the jp (balancing push/pop over the contiguous block). */
    int ji=-1; for (int i=0;i<t->insn_count;i++) if (t->insns[i].addr==jp_addr){ ji=i; break; }
    if (ji<0) return false;
    int pend=0;                                 /* pops seen going backward, awaiting a push */
    int incsp=0;                                /* `inc sp` seen (two = one pop) */
    for (int i=ji-1; i>=0; i--){
        const TracedInsn *cur=&t->insns[i], *nxt=&t->insns[i+1];
        if ((uint16_t)(cur->addr + cur->insn.length) != nxt->addr) break;  /* left the block */
        const Z80Insn *in=&cur->insn;
        if (in->cf==Z80_CF_RET || in->cf==Z80_CF_JUMP) break;  /* a prior block's terminator (incl. unconditional jp/jr/jp (hl)) */
        if (fx_moves_sp(t, in)) return false;                  /* the callee takes / leaves words */
        int preg=-1, ispop=0;
        if (in->prefix==Z80_PFX_NONE){
            switch (in->opcode){
                case 0xC5: preg=0; break; case 0xD5: preg=1; break;
                case 0xE5: preg=2; break; case 0xF5: preg=3; break;
                case 0xC1: case 0xD1: case 0xE1: case 0xF1: ispop=1; break;
                /* `inc sp ; inc sp` drops a pushed word = a pop (Miracle Warriors' divide $249F:
                 * `push hl ; sbc hl,de ; ... ex (sp),hl ; inc sp ; inc sp`); any other SP change
                 * leaves the stack shape unknown. */
                case 0x33: if (++incsp == 2){ incsp=0; ispop=1; } break;
                case 0x3B: case 0xF9: case 0x31: return false;
                case 0xE3: return false;      /* ex (sp),hl: the top word is no longer the pushed one */
            }
        } else if (in->prefix==Z80_PFX_DD || in->prefix==Z80_PFX_FD){
            if      (in->opcode==0xE5) preg=(in->prefix==Z80_PFX_DD)?4:5;
            else if (in->opcode==0xE1) ispop=1;
            else if (in->opcode==0xF9) return false;     /* ld sp,ix/iy */
            else if (in->opcode==0xE3) return false;     /* ex (sp),ix/iy */
        } else if (in->prefix==Z80_PFX_ED && in->opcode==0x7B){
            return false;                               /* ld sp,(nn) */
        }
        if (ispop){ pend++; continue; }
        if (preg>=0){
            if (pend>0){ pend--; continue; }    /* this push is popped before the jp */
            if (push_feeds_call(t, i)) continue;    /* consumed by a `push cont ; call F` */
            /* Top-of-stack push of `preg`: trace it back to the `ld preg,nn16`
             * that produced the value, skipping instructions that don't write
             * preg (e.g. the `jp` between `ld hl,ret` and `push hl` in a
             * table-dispatch trampoline). Stop if preg is otherwise redefined. */
            for (int j=i-1; j>=0; j--){
                const Z80Insn *ld=&t->insns[j].insn;
                int lr = (ld->prefix==Z80_PFX_NONE)
                       ? (ld->opcode==0x01?0:ld->opcode==0x11?1:ld->opcode==0x21?2:-1)
                       : (((ld->prefix==Z80_PFX_DD||ld->prefix==Z80_PFX_FD)&&ld->opcode==0x21)
                           ?(ld->prefix==Z80_PFX_DD?4:5):-1);
                if (lr==preg && ld->imm_bits==16){ *cont_addr=ld->imm; *push_addr=cur->addr; return true; }
                if (insn_writes_rp(ld, preg)) break;  /* redefined by a non-immediate */
            }
            return false;                       /* couldn't resolve to an immediate */
        }
    }
    return false;
}
/* push register index of a `push rr` (0=bc 1=de 2=hl 3=af 4=ix 5=iy), or -1 */
static int push_reg(const Z80Insn *in){
    if (in->prefix==Z80_PFX_NONE){
        switch (in->opcode){ case 0xC5: return 0; case 0xD5: return 1; case 0xE5: return 2; case 0xF5: return 3; }
    } else if ((in->prefix==Z80_PFX_DD || in->prefix==Z80_PFX_FD) && in->opcode==0xE5)
        return (in->prefix==Z80_PFX_DD)?4:5;
    return -1;
}
/* ---- does a routine always return normally? (`ld rr,cont ; push rr ; call F`) ----
 * F RETURNS NORMALLY when every path from its entry ends in a RET with the stack as at the entry (its own
 * pushes popped, its return address untouched) and every routine it calls returns normally too. Then the
 * word pushed before `call F` is an argument F reads below its return address (a data pointer: Sonic 2,
 * Phantasy Star Plus text), not a continuation, and is not traced as code. Only a proof counts: whatever
 * this walk cannot follow means "may drop" (the old behaviour, cont is traced): a pop / ex (sp) / sp change
 * at depth 0, a RET above depth 0, a computed jump, HALT, code in RAM, slot-2 code of an unknown bank, a load
 * of a mapper address $FFFC-$FFFF (the bank may change), recursion, too many states. Calls are proven the
 * same way (memoised per routine); conditional branches are walked both ways. A routine two calls down that
 * drops two return addresses ("abort N frames") makes every routine above it unproven, so such a caller
 * keeps its cont. Env SMSREC_OLD_PUSHCALL=1: the old behaviour (no proof needed). */
enum { RN_BUSY = 1, RN_YES, RN_NO };
#define RN_MEMO 8192
static struct { uint16_t addr; int16_t bank; uint8_t state; } g_rn[RN_MEMO];
static int g_rn_n;
static const SmsRom *g_rn_rom;               /* the memo belongs to this ROM */

static bool insn_loads_mapper(const Z80Insn *in){
    if (in->imm_bits != 16 || in->imm < 0xFFFC) return false;
    if (in->prefix == Z80_PFX_NONE)                                    /* ld rr,nn / ld (nn),a / ld (nn),hl */
        return in->opcode == 0x01 || in->opcode == 0x11 || in->opcode == 0x21 || in->opcode == 0x31 ||
               in->opcode == 0x32 || in->opcode == 0x22;
    if (in->prefix == Z80_PFX_ED)                                      /* ld (nn),bc/de/hl/sp */
        return in->opcode == 0x43 || in->opcode == 0x53 || in->opcode == 0x63 || in->opcode == 0x73;
    if (in->prefix == Z80_PFX_DD || in->prefix == Z80_PFX_FD)          /* ld ix/iy,nn / ld (nn),ix/iy */
        return in->opcode == 0x21 || in->opcode == 0x22;
    return false;
}

/* F at addr, read under bank `bank` for its own slot (other slots: slot 0 / 1 = banks 0 / 1 as at reset,
   slot 2 only when F itself is in slot 2). */
static bool returns_normally(const SmsRom *rom, uint16_t F, int bank, int level){
    if (rom != g_rn_rom){ g_rn_rom = rom; g_rn_n = 0; }
    if (level > 12 || F >= 0xC000) return false;
    int fslot = F >> 14;
    for (int i = 0; i < g_rn_n; i++)
        if (g_rn[i].addr == F && g_rn[i].bank == bank) return g_rn[i].state == RN_YES;   /* busy = recursion: no */
    if (g_rn_n >= RN_MEMO) return false;
    int me = g_rn_n++;
    g_rn[me].addr = F; g_rn[me].bank = (int16_t)bank; g_rn[me].state = RN_BUSY;
    enum { MAXS = 1024 };
    uint16_t wa[MAXS]; int8_t wd[MAXS]; int n = 0;
    uint32_t seen[MAXS]; int nseen = 0, steps = 0;
    bool ok = true;
    wa[n] = F; wd[n] = 0; n++;
    while (ok && n > 0){
        n--; uint16_t a = wa[n]; int depth = wd[n];
        for (;;){
            if (++steps > 8192){ ok = false; break; }
            uint32_t key = ((uint32_t)a << 8) | (uint8_t)depth;
            bool dup = false; for (int i = 0; i < nseen; i++) if (seen[i] == key){ dup = true; break; }
            if (dup) break;
            if (nseen >= MAXS || a >= 0xC000){ ok = false; break; }
            seen[nseen++] = key;
            int slot = a >> 14;
            int b = slot == fslot ? bank : slot;
            if (slot == 2 && fslot != 2){ ok = false; break; }                 /* slot 2 of an unknown bank */
            size_t off = rom_z80_to_offset(rom, a, b);
            if (off == SIZE_MAX || off >= rom->size){ ok = false; break; }
            uint8_t buf[4]; for (int k = 0; k < 4; k++) buf[k] = rom_read_offset(rom, off + (size_t)k);
            Z80Insn in; z80_decode(buf, 4, a, &in);
            if (in.illegal || in.is_halt || insn_loads_mapper(&in)){ ok = false; break; }
            bool idx = in.prefix == Z80_PFX_DD || in.prefix == Z80_PFX_FD;
            if (in.prefix == Z80_PFX_NONE || idx){
                uint8_t op = in.opcode;
                if (op == 0xC1 || op == 0xD1 || op == 0xF1 || op == 0xE1){         /* pop */
                    if ((idx && op != 0xE1) || depth == 0){ ok = false; break; }    /* depth 0: its return address */
                    depth--;
                } else if (op == 0xC5 || op == 0xD5 || op == 0xF5 || op == 0xE5){  /* push */
                    if ((idx && op != 0xE5) || depth >= 100){ ok = false; break; }
                    depth++;
                } else if (op == 0x33 || op == 0x3B || op == 0xF9 || op == 0xE3 || (op == 0x31 && !idx)){
                    ok = false; break;                                              /* inc / dec / ld sp, ex (sp) */
                }
            } else if (in.prefix == Z80_PFX_ED && in.opcode == 0x7B){ ok = false; break; }   /* ld sp,(nn) */
            if (in.cf == Z80_CF_RET){ if (depth != 0) ok = false; break; }           /* this path returns */
            if (in.cf == Z80_CF_RET_COND){ if (depth != 0){ ok = false; break; } a = (uint16_t)(a + in.length); continue; }
            if (in.cf == Z80_CF_JUMP){ if (!in.has_target){ ok = false; break; } a = in.target; continue; }
            if (in.cf == Z80_CF_JUMP_COND){
                if (!in.has_target || n >= MAXS){ ok = false; break; }
                wa[n] = in.target; wd[n] = (int8_t)depth; n++;
            }
            if (in.cf == Z80_CF_CALL || in.cf == Z80_CF_CALL_COND){
                if (!in.has_target){ ok = false; break; }
                int ts = in.target >> 14;
                if ((ts == 2 && fslot != 2) || !returns_normally(rom, in.target, ts == fslot ? bank : ts, level + 1)){
                    ok = false; break;
                }
            }
            a = (uint16_t)(a + in.length);
        }
    }
    g_rn[me].state = ok ? RN_YES : RN_NO;
    return ok;
}

/* `ld rr,cont ; push rr ; call F` where F discards its own return address (`pop hl ; ret`,
 * Phantasy Star LABEL_787B) so its RET resumes at `cont`. Returns true and sets *cont_addr
 * when the instruction right before the call is a push of an immediately-loaded register
 * and F is not proven to return normally (returns_normally above). */
static bool trace_push_call_pattern(const TraceResult *t, uint16_t call_addr, uint16_t *cont_addr);
bool trace_push_call(const TraceResult *t, uint16_t call_addr, uint16_t *cont_addr){
    if (!trace_push_call_pattern(t, call_addr, cont_addr)) return false;
    static int old = -1;
    if (old < 0) old = getenv("SMSREC_OLD_PUSHCALL") != NULL;
    if (old || !t->rom) return true;
    int ci = -1; for (int i = 0; i < t->insn_count; i++) if (t->insns[i].addr == call_addr){ ci = i; break; }
    if (ci < 0) return true;
    uint16_t F = t->insns[ci].insn.target;
    int start_slot = t->start >> 14, slot = F >> 14;
    if (slot == 2 && start_slot != 2) return true;                    /* F's bank unknown here */
    int fb = (slot == start_slot && t->bank >= 0) ? t->bank : slot;   /* F's bank, as trace_function reads it */
    return !returns_normally(t->rom, F, fb, 0);
}
static bool trace_push_call_pattern(const TraceResult *t, uint16_t call_addr, uint16_t *cont_addr){
    int ci=-1; for (int i=0;i<t->insn_count;i++) if (t->insns[i].addr==call_addr){ ci=i; break; }
    if (ci<1) return false;
    const Z80Insn *c=&t->insns[ci].insn;
    if (!((c->cf==Z80_CF_CALL || c->cf==Z80_CF_CALL_COND) && c->has_target)) return false;
    const TracedInsn *p=&t->insns[ci-1];
    if ((uint16_t)(p->addr + p->insn.length) != call_addr) return false;
    int preg=push_reg(&p->insn);
    if (preg<0 || preg==3) return false;
    for (int j=ci-2; j>=0; j--){
        const TracedInsn *cur=&t->insns[j], *nxt=&t->insns[j+1];
        if ((uint16_t)(cur->addr + cur->insn.length) != nxt->addr) return false;
        const Z80Insn *ld=&cur->insn;
        if (ld->cf!=Z80_CF_NONE) return false;
        int lr = (ld->prefix==Z80_PFX_NONE)
               ? (ld->opcode==0x01?0:ld->opcode==0x11?1:ld->opcode==0x21?2:-1)
               : (((ld->prefix==Z80_PFX_DD||ld->prefix==Z80_PFX_FD)&&ld->opcode==0x21)
                   ?(ld->prefix==Z80_PFX_DD?4:5):-1);
        if (lr==preg && ld->imm_bits==16){ *cont_addr=ld->imm; return true; }
        if (insn_writes_rp(ld, preg)) return false;
    }
    return false;
}
/* A `push rr` immediately followed by a CALL whose callee consumes it (trace_push_call) is
 * not an unmatched push for the computed-jump scans below. */
static bool push_feeds_call(const TraceResult *t, int i){
    if (i+1 >= t->insn_count) return false;
    const TracedInsn *nx=&t->insns[i+1];
    if (nx->addr != (uint16_t)(t->insns[i].addr + t->insns[i].insn.length)) return false;
    uint16_t c; return trace_push_call(t, nx->addr, &c);
}
/* `push rr ; ... ; ret` = computed jump to the pushed address (Golvellius: `push hl ; ld l,a ; ... ; ret`).
 * An unconditional RET whose straight-line block ends with an UNMATCHED push is not a return.
 * A second unmatched push below it, fed by `ld rr,nn16`, is the continuation the target's own
 * `ret` resumes at (same contract as a computed call). */
static bool ret_jump_scan(const TraceResult *t, uint16_t ret_addr, uint16_t *cont_addr, bool *has_cont,
                          uint16_t *tgt_addr, bool *has_tgt);
static bool ret_dataflow(const TraceResult *t, int ri, int *site0, int *site1, bool *hyp);
static bool g_df_cc;           /* the last ret_dataflow claim came through a `push cont ; jp cc,T` edge */
static bool g_rj_cc;           /* ... and the last ret_jump_scan used such a claim */
bool trace_ret_jump(const TraceResult *t, uint16_t ret_addr, uint16_t *cont_addr, bool *has_cont){
    uint16_t tg; bool ht; return ret_jump_scan(t, ret_addr, cont_addr, has_cont, &tg, &ht);
}
/* The pushed jump TARGET of a `push target ; ... ; ret [cc]` computed jump, when it is a constant
 * (`ld rr,nn16 ; push rr`, e.g. Golvellius $1B3D `ld hl,$1B74 ; push hl ; ... ; ret c`): the
 * finder registers it as a function entry, else the RET dispatches to an unknown address. */
static uint16_t g_rj_push;     /* address of the target push found by the last ret_jump_scan */
bool trace_ret_jump_push(const TraceResult *t, uint16_t ret_addr, uint16_t *push_addr){
    uint16_t c, tg; bool hc, ht;
    if (!ret_jump_scan(t, ret_addr, &c, &hc, &tg, &ht)) return false;
    *push_addr = g_rj_push; return true;
}
bool trace_ret_jump_target(const TraceResult *t, uint16_t ret_addr, uint16_t *tgt_addr){
    uint16_t c; bool hc, ht=false;
    return ret_jump_scan(t, ret_addr, &c, &hc, tgt_addr, &ht) && ht;
}
/* for discovery: a target to register as a function entry. Not one that is inside this trace when
 * the claim came through a `push cont ; jp cc,T` edge (see ret_dataflow): there the codegen jumps
 * to the label, and the edge may become a call later */
bool trace_ret_jump_target_reg(const TraceResult *t, uint16_t ret_addr, uint16_t *tgt_addr){
    if (!trace_ret_jump_target(t, ret_addr, tgt_addr)) return false;
    return !(g_rj_cc && insns_have((TraceResult*)t, *tgt_addr));
}
static bool ret_jump_scan(const TraceResult *t, uint16_t ret_addr, uint16_t *cont_addr, bool *has_cont,
                          uint16_t *tgt_addr, bool *has_tgt){
    *has_tgt=false;
    int ri=-1; for (int i=0;i<t->insn_count;i++) if (t->insns[i].addr==ret_addr){ ri=i; break; }
    if (ri<0) return false;
    const Z80Insn *r=&t->insns[ri].insn;
    if (r->prefix!=Z80_PFX_NONE) return false;
    if (!((r->cf==Z80_CF_RET && r->opcode==0xC9) || (r->cf==Z80_CF_RET_COND && (r->opcode&0xC7)==0xC0))) return false;
    *has_cont=false;
    int pend=0, found=0, fidx[2]={-1,-1}, fpreg[2]={-1,-1};
    int incsp=0;
    for (int i=ri-1; i>=0 && found<2; i--){
        const TracedInsn *cur=&t->insns[i], *nxt=&t->insns[i+1];
        if ((uint16_t)(cur->addr + cur->insn.length) != nxt->addr) break;
        const Z80Insn *in=&cur->insn;
        if (in->cf==Z80_CF_RET || in->cf==Z80_CF_JUMP) break;
        if (fx_moves_sp(t, in)) return false;                  /* the callee takes / leaves words */
        int preg=-1, ispop=0;
        if (in->prefix==Z80_PFX_NONE){
            switch (in->opcode){
                case 0xC5: preg=0; break; case 0xD5: preg=1; break;
                case 0xE5: preg=2; break; case 0xF5: preg=3; break;
                case 0xC1: case 0xD1: case 0xE1: case 0xF1: ispop=1; break;
                /* `inc sp ; inc sp` drops a pushed word = a pop (Miracle Warriors' divide $249F:
                 * `push hl ; sbc hl,de ; ... ex (sp),hl ; inc sp ; inc sp`); any other SP change
                 * leaves the stack shape unknown. */
                case 0x33: if (++incsp == 2){ incsp=0; ispop=1; } break;
                case 0x3B: case 0xF9: case 0x31: return false;
                case 0xE3: return false;      /* ex (sp),hl: the top word is no longer the pushed one */
            }
        } else if (in->prefix==Z80_PFX_DD || in->prefix==Z80_PFX_FD){
            if      (in->opcode==0xE5) preg=(in->prefix==Z80_PFX_DD)?4:5;
            else if (in->opcode==0xE1) ispop=1;
            else if (in->opcode==0xF9) return false;     /* ld sp,ix/iy */
            else if (in->opcode==0xE3) return false;     /* ex (sp),ix/iy */
        } else if (in->prefix==Z80_PFX_ED && in->opcode==0x7B){
            return false;                               /* ld sp,(nn) */
        }
        if (ispop){ pend++; continue; }
        if (preg>=0){
            if (pend>0){ pend--; continue; }
            if (push_feeds_call(t, i)) continue;    /* consumed by a `push cont ; call F` */
            fidx[found]=i; fpreg[found]=preg; found++;
        }
    }
    bool via_df=false, df_hyp=false;
    g_rj_cc=false;
    if (found==0){                                    /* not in this block: cross-block dataflow */
        int s0, s1;
        if (!ret_dataflow(t, ri, &s0, &s1, &df_hyp)) return false;
        g_rj_cc=g_df_cc;
        fidx[0]=s0; fpreg[0]=push_reg(&t->insns[s0].insn); found=1;
        if (s1>=0){ fidx[1]=s1; fpreg[1]=push_reg(&t->insns[s1].insn); found=2; }
        via_df=true;
    }
    g_rj_push = t->insns[fidx[0]].addr;
    for (int j=fidx[0]-1; j>=0; j--){                 /* resolve the target push to a constant */
        const Z80Insn *ld=&t->insns[j].insn;
        int lr = (ld->prefix==Z80_PFX_NONE)
               ? (ld->opcode==0x01?0:ld->opcode==0x11?1:ld->opcode==0x21?2:-1)
               : (((ld->prefix==Z80_PFX_DD||ld->prefix==Z80_PFX_FD)&&ld->opcode==0x21)
                   ?(ld->prefix==Z80_PFX_DD?4:5):-1);
        if (lr==fpreg[0] && ld->imm_bits==16){ *tgt_addr=ld->imm; *has_tgt=true; break; }
        if (insn_writes_rp(ld, fpreg[0])) break;
        if ((uint16_t)(t->insns[j].addr + ld->length) != t->insns[j+1].addr) break;   /* stay in the block */
    }
    /* A non-constant target is fine too (the codegen pops the word and dispatches by address): the
     * dataflow only claims a RET that every path reaches with this function's own words still on
     * the stack, which can never be a real return. Golvellius $212B: `ld hl,$2149 ; push hl ;
     * ld a,$73 ; call $0E0B ; push hl ; ... jr ... ; call $1F33 ; ... ; ret` = jump to the asset
     * loader's result (bank 7 $82FA, GAME OVER + password), whose RET resumes at $2149; the jr
     * stops the block-local scan, and before this the RET was a plain return (the Game Over
     * screen never appeared, `[stack] call at 0x0469`). Not on a path that exists only if a
     * `push cont ; call F` callee dropped its own return (df_hyp): Golvellius $0FFC `push af ;
     * push bc ; push de ; call $0F1B` with DE = $0DC0 (a VRAM address, not a continuation) would
     * make the pad routine's RET at $0DC9 a "jump". */
    if (via_df && !*has_tgt && df_hyp) return false;
    /* ... and only when the pushed register gets its value in this function, in the push's own
     * block (a call, a load, ...). A register the CALLER set is the trampoline contract instead:
     * Miracle Warriors `ld hl,$8DEF ; jp $9053` with $9053 = `push hl ; ...` is compiled as a call
     * with continuation $8DEF, so the RET at $90E2 must stay a plain return to it. */
    if (via_df && !*has_tgt){
        bool defined=false;
        for (int j=fidx[0]-1; j>=0; j--){
            if ((uint16_t)(t->insns[j].addr + t->insns[j].insn.length) != t->insns[j+1].addr) break;
            if (insn_writes_rp(&t->insns[j].insn, fpreg[0])){ defined=true; break; }
        }
        if (!defined) return false;
    }
    if (via_df && getenv("SMSREC_DF_LOG")){
        static uint32_t seen[4096]; static int nseen;
        uint32_t key = ((uint32_t)t->start << 16) | ret_addr; bool dup=false;
        for (int k=0;k<nseen;k++) if (seen[k]==key){ dup=true; break; }
        if (!dup && nseen<4096){ seen[nseen++]=key;
            fprintf(stderr,"[df] func %04X bank %d: ret %04X -> push %04X (pfx %d op %02X, idx %d of %d) target %04X", t->start, t->bank, ret_addr, t->insns[fidx[0]].addr,
                    t->insns[fidx[0]].insn.prefix, t->insns[fidx[0]].insn.opcode, fidx[0], t->insn_count, *tgt_addr);
            if (found==2) fprintf(stderr," (below: push %04X)", t->insns[fidx[1]].addr);
            fprintf(stderr,"\n"); }
    }
    if (found==2){
        for (int j=fidx[1]-1; j>=0; j--){
            const Z80Insn *ld=&t->insns[j].insn;
            int lr = (ld->prefix==Z80_PFX_NONE)
                   ? (ld->opcode==0x01?0:ld->opcode==0x11?1:ld->opcode==0x21?2:-1)
                   : (((ld->prefix==Z80_PFX_DD||ld->prefix==Z80_PFX_FD)&&ld->opcode==0x21)
                       ?(ld->prefix==Z80_PFX_DD?4:5):-1);
            if (lr==fpreg[1] && ld->imm_bits==16){ *cont_addr=ld->imm; *has_cont=true; break; }
            if (insn_writes_rp(ld, fpreg[1])) break;
        }
    }
    return true;
}

/* ---- stack-shape dataflow (cross-block `push target ; ... ; ret`) ----
 * Golvellius $215F: `ld hl,$23E4 ; push hl ; call ... ; jp z,$2198 / $235B / $2234 / $22CE ;
 * pop hl ; ret`: each direction body ends in a plain RET far from the push (other blocks, calls,
 * balanced push/pop loops in between), so the block-local backward scan above sees nothing and
 * the RET was emitted as a return: the C function returned to its caller with SP 2 too low and
 * $23E4 never ran (screen scroll never finished). This forward analysis records, per instruction,
 * the words this function has pushed (push sites, top last) along every path; a RET reached only
 * with the same non-empty shape is a computed jump to the top word. Conservative: a path stops at
 * any form the codegen treats specially (computed calls, trampolines, push+call, external or
 * indirect jumps), at any unknown SP change, and when the caller's return address is popped;
 * instructions reached by different shapes are UNKNOWN. Used only when the backward scan finds
 * nothing, and only for a constant target (`ld rr,nn ; push rr`). */
#define DF_MAXD 8
typedef struct { int8_t depth; uint8_t hyp, cc; int16_t site[DF_MAXD]; } DfState;   /* depth -2 unvisited, -1 unknown; hyp = reached through a push+call "dropped its return" edge; cc = through a `push cont ; jp cc,T` edge into T */
static int df_find(const TraceResult *t, uint16_t a){
    int lo=0, hi=t->insn_count-1;                 /* insns are in address order */
    while (lo<=hi){ int m=(lo+hi)/2; uint16_t x=t->insns[m].addr; if (x==a) return m; if (x<a) lo=m+1; else hi=m-1; }
    return -1;
}
static bool df_merge(DfState *dst, const DfState *src){
    if (src->depth==-2) return false;
    if (dst->depth==-2){ *dst=*src; return true; }
    if (dst->depth==-1) return false;
    bool same = src->depth==dst->depth;
    for (int k=0; same && k<dst->depth; k++) same = src->site[k]==dst->site[k];
    if (same){ bool ch=false; if (src->hyp && !dst->hyp){ dst->hyp=1; ch=true; } if (src->cc && !dst->cc){ dst->cc=1; ch=true; } return ch; }
    dst->depth=-1; return true;
}
static bool is_pop(const Z80Insn *in){
    if (in->prefix==Z80_PFX_NONE) return in->opcode==0xC1||in->opcode==0xD1||in->opcode==0xE1||in->opcode==0xF1;
    return (in->prefix==Z80_PFX_DD || in->prefix==Z80_PFX_FD) && in->opcode==0xE1;
}
/* -> push-site insn indices on top (site0) and below it (site1, -1 = none) at the RET insns[ri] */
static bool ret_dataflow(const TraceResult *t, int ri, int *site0, int *site1, bool *hyp){
    static const TraceResult *ck_t; static uint16_t ck_start; static int ck_n = -1, ck_ok, ck_bank; static DfState *ck_st;
    static uint32_t ck_sum;
    if (!t->complete) return false;                   /* during tracing: partial, unsorted */
    int n=t->insn_count;
    uint32_t sum=0;
    for (int i=0;i<n;i++) sum = sum*31u + t->insns[i].addr*7u + t->insns[i].insn.opcode + (uint32_t)t->insns[i].insn.prefix*977u;
    if (!(ck_t==t && ck_start==t->start && ck_bank==t->bank && ck_n==n && ck_sum==sum && ck_st)){
        DfState *st = (DfState*)realloc(ck_st, sizeof(DfState)*(size_t)(n>0?n:1));
        if (!st) return false;
        ck_st=st; ck_t=t; ck_start=t->start; ck_bank=t->bank; ck_n=n; ck_sum=sum; ck_ok=0;
        for (int i=0;i<n;i++){ st[i].depth=-2; st[i].hyp=0; st[i].cc=0; }
        int e = df_find(t, t->start);
        if (e<0) return false;
        st[e].depth=0;
        bool changed=true;
        for (int it=0; changed && it<64; it++){
            changed=false;
            for (int i=0;i<n;i++){
                if (st[i].depth==-2) continue;
                DfState s=st[i];
                const Z80Insn *in=&t->insns[i].insn; uint16_t a=t->insns[i].addr;
                if (s.depth>=0){
                    int pr=push_reg(in);
                    if (pr>=0){                       /* also `push cont ; call F`: see the CALL case */
                        if (s.depth<DF_MAXD) s.site[s.depth++]=(int16_t)i; else s.depth=-1;
                    }
                    else if (is_pop(in)) { if (s.depth>0) s.depth--; else s.depth=-1; }
                    else if (in->prefix==Z80_PFX_NONE && (in->opcode==0x33||in->opcode==0x3B||in->opcode==0xF9||in->opcode==0x31||in->opcode==0xE3)) s.depth=-1;
                    else if ((in->prefix==Z80_PFX_DD||in->prefix==Z80_PFX_FD) && (in->opcode==0xF9||in->opcode==0xE3)) s.depth=-1;
                    else if (in->prefix==Z80_PFX_ED && in->opcode==0x7B) s.depth=-1;   /* ld sp,(nn) */
                }
                uint16_t c;
                bool ft=false; int tj=-1;
                DfState alt; int aj=-1;                   /* second successor state (push+call) */
                switch (in->cf){
                case Z80_CF_NONE: case Z80_CF_RET_COND: ft=true; break;
                case Z80_CF_CALL: case Z80_CF_CALL_COND:
                    /* `ld rr,cont ; push rr ; call F` is decided at run time by the codegen: F returned
                       normally (the word is still pushed: fall through) or F dropped its own return
                       and RET'd into cont (the word is consumed: go to cont) */
                    ft=!t->insns[i].no_return;
                    if (fx_moves_sp(t, in)) s.depth=-1;
                    if (trace_push_call(t, a, &c) && s.depth>=1){
                        alt=s; alt.depth--; alt.hyp=1; aj=df_find(t, c);
                    }
                    break;
                case Z80_CF_JUMP:
                    if (in->has_target && !trace_computed_call(t, a, &c) && !trace_trampoline_call(t, a, &c)) tj=df_find(t, in->target);
                    break;
                case Z80_CF_JUMP_COND:
                    /* the codegen treats `push cont ; ... ; jp cc,T` as a call only when T is outside
                       this function; to a label of this function it is a plain goto, so the pushed
                       word goes along (Miracle Warriors $9056 `jp c,$90D9` after `ld hl,$9066 ;
                       push hl`: the $90D9 path ends in RETs / tail jumps that resume at $9066) */
                    ft=true;
                    if (in->has_target){
                        tj=df_find(t, in->target);
                        /* a `push cont ; jp cc,T` that is a call once T becomes a function entry:
                           claims made along this edge must not register new entries (PS AGES En
                           bank 32 $85F0 `jp nz,$8748`: $8748 is still inside the trace during
                           discovery, its RET "jumps" to the continuation $85F6) */
                        if (tj>=0 && trace_computed_call(t, a, &c)){ alt=s; alt.cc=1; aj=tj; tj=-1; }
                    }
                    break;
                default: break;
                }
                if (ft){
                    if (i+1<n && t->insns[i+1].addr==(uint16_t)(a+in->length+t->insns[i].skip)){ if (df_merge(&st[i+1], &s)) changed=true; }
                }
                if (tj>=0 && df_merge(&st[tj], &s)) changed=true;
                if (aj>=0 && df_merge(&st[aj], &alt)) changed=true;
            }
        }
        ck_ok = !changed;                             /* did not settle: never claim anything */
        {   const char *dd = getenv("SMSREC_DF_DUMP");   /* debug: SMSREC_DF_DUMP=<hex start> */
            if (dd && strtoul(dd, NULL, 16) == t->start)
                for (int i=0;i<n;i++) fprintf(stderr, "[dfdump %04X] %04X cf %d depth %d top %04X\n", t->start, t->insns[i].addr,
                        t->insns[i].insn.cf, st[i].depth, st[i].depth > 0 ? t->insns[st[i].site[st[i].depth-1]].addr : 0);
        }
    }
    if (!ck_ok || ri<0 || ri>=n) return false;
    const DfState *s=&ck_st[ri];
    if (s->depth<1) return false;
    *site0=s->site[s->depth-1]; *site1 = s->depth>=2 ? s->site[s->depth-2] : -1; *hyp = s->hyp != 0;
    g_df_cc = s->cc != 0;
    return true;
}

/* A jump (jp / jp cc) to ANOTHER function while this function's own constant continuation is on
 * the stack (`ld rr,cont ; push rr ; ...` in other blocks, found by the stack dataflow): the callee's
 * RET resumes at cont, so it is a call with continuation, not a tail jump. Miracle Warriors' sound
 * driver $8F60: `ld hl,$9066 ; push hl ; sub $F0 ; jp c,$90D9` and the $90D9 path ends in
 * `jp $947D` (PSG) / `jp $8EEA` (FM), whose RETs go to $9066 (the command loop). As a tail jump the
 * whole function returned to its caller with SP 2 too low (`[stack] call at 0x9380`, user report:
 * sound $9F after a battle). The same run-time contract as `push cont ; jp T`. */
bool trace_tail_jump_cont(const TraceResult *t, uint16_t jp_addr, uint16_t *cont_addr){
    int ri=df_find(t, jp_addr);
    if (ri<0) return false;
    const Z80Insn *in=&t->insns[ri].insn;
    if (!(in->cf==Z80_CF_JUMP || in->cf==Z80_CF_JUMP_COND) || !in->has_target) return false;
    if (df_find(t, in->target)>=0) return false;      /* a goto inside this function */
    uint16_t c;
    if (trace_computed_call(t, jp_addr, &c) || trace_trampoline_call(t, jp_addr, &c)) return false;
    int s0, s1; bool hyp=false;
    if (!ret_dataflow(t, ri, &s0, &s1, &hyp) || hyp) return false;
    int preg=push_reg(&t->insns[s0].insn);
    for (int j=s0-1; j>=0; j--){                      /* the pushed value: a constant load in the push's block */
        const Z80Insn *ld=&t->insns[j].insn;
        int lr = (ld->prefix==Z80_PFX_NONE)
               ? (ld->opcode==0x01?0:ld->opcode==0x11?1:ld->opcode==0x21?2:-1)
               : (((ld->prefix==Z80_PFX_DD||ld->prefix==Z80_PFX_FD)&&ld->opcode==0x21)
                   ?(ld->prefix==Z80_PFX_DD?4:5):-1);
        if (lr==preg && ld->imm_bits==16){ *cont_addr=ld->imm; return *cont_addr < 0xC000; }
        if (insn_writes_rp(ld, preg)) return false;
        if ((uint16_t)(t->insns[j].addr + ld->length) != t->insns[j+1].addr) return false;
    }
    return false;
}

bool trace_pushed_ret_jump(const TraceResult *t, uint16_t jp_addr){
    int ri=df_find(t, jp_addr);
    if (ri<0 || !t->rom) return false;
    const Z80Insn *in=&t->insns[ri].insn;
    if (in->cf!=Z80_CF_JUMP || !in->has_target || df_find(t, in->target)>=0) return false;
    int s0, s1; bool hyp=false;
    if (!ret_dataflow(t, ri, &s0, &s1, &hyp) || hyp) return false;
    int preg=push_reg(&t->insns[s0].insn); bool own=false;      /* the word gets its value here, in the push's block */
    for (int j=s0-1; j>=0 && !own; j--){                        /* (else it is the caller's: a trampoline, see ret_jump_scan) */
        if ((uint16_t)(t->insns[j].addr + t->insns[j].insn.length) != t->insns[j+1].addr) break;
        own = insn_writes_rp(&t->insns[j].insn, preg);
    }
    if (!own) return false;
    int ss=t->start>>14, ts=in->target>>14;
    if (ts>2 || (ts==2 && ss!=2)) return false;
    bool ok = ff_returns(t->rom, in->target, ts==ss && t->bank>=0 ? t->bank : ts);
    /* debug env SMSREC_PUSHJP_LOG=1: every such jump, whether taken as one or not */
    if (getenv("SMSREC_PUSHJP_LOG")) fprintf(stderr, "[pushjp] func %04X bank %d: push %04X, jp %04X -> %04X: callee %s\n", t->start, t->bank,
                                             t->insns[s0].addr, jp_addr, in->target, ok ? "returns normally" : "not proven to return");
    return ok;
}

/* Does the code after T's `push rr` (at `a`, bank sb for slot-2 addresses) take that word off the stack
 * again itself? A straight-line walk (jumps followed, conditional branches fall through, calls are
 * balanced): a `pop` at the pushed word's depth = the push was only a save (Phantasy Star LABEL_3A68:
 * `push bc ; ... ; pop bc ; djnz ; ret` copies B rows), so `ld bc,n ; jp T` is a tail jump, not a call
 * returning to n. RET / JP (HL) / anything that moves SP otherwise / 64 instructions = not shown (false). */
static bool pops_pushed_word(const SmsRom *rom, uint16_t a, int sb){
    int depth=0;
    for (int n=0; n<64; n++){
        int bank = (a>>14)==2 ? sb : (a>>14);
        if (bank<2 && (a>>14)==2) return false;          /* slot 2 reached from fixed code: bank unknown */
        size_t off = rom_z80_to_offset(rom, a, bank);
        if (off==SIZE_MAX || off>=rom->size) return false;
        uint8_t buf[4]; for (int k=0;k<4;k++) buf[k]=rom_read_offset(rom, off+(size_t)k);
        Z80Insn in; z80_decode(buf,4,a,&in);
        if (in.illegal || in.is_halt) return false;
        bool idx = in.prefix==Z80_PFX_DD || in.prefix==Z80_PFX_FD;
        if (in.prefix==Z80_PFX_NONE || idx){
            uint8_t op=in.opcode;
            if (op==0xC1 || op==0xD1 || op==0xF1 || op==0xE1){            /* pop */
                if (idx && op!=0xE1) return false;
                if (depth==0) return true;
                depth--;
            } else if (op==0xC5 || op==0xD5 || op==0xF5 || op==0xE5){     /* push */
                if (idx && op!=0xE5) return false;
                depth++;
            } else if (op==0x33 || op==0x3B || op==0xF9 || op==0xE3 || (op==0x31 && !idx))
                return false;                                          /* inc / dec / ld sp, ex (sp) */
        } else if (in.prefix==Z80_PFX_ED && in.opcode==0x7B) return false;   /* ld sp,(nn) */
        if (in.cf==Z80_CF_RET || (in.cf==Z80_CF_JUMP && !in.has_target)) return false;
        if (in.cf==Z80_CF_JUMP){ a=in.target; continue; }
        a=(uint16_t)(a+in.length);
    }
    return false;
}

bool trace_trampoline_call(const TraceResult *t, uint16_t jp_addr, uint16_t *cont_addr){
    if (!t->rom) return false;
    int ji=-1; for (int i=0;i<t->insn_count;i++) if (t->insns[i].addr==jp_addr){ ji=i; break; }
    if (ji<0) return false;
    const Z80Insn *jp=&t->insns[ji].insn;
    if (jp->cf!=Z80_CF_JUMP || !jp->has_target) return false;
    /* first instruction at the jump target must be `push rr` */
    uint16_t T=jp->target;
    int start_slot = t->start >> 14, slot = T >> 14;
    int sb = (slot==start_slot && t->bank>=0) ? t->bank : slot;
    size_t off = rom_z80_to_offset(t->rom, T, sb);
    if (off==SIZE_MAX || off>=t->rom->size) return false;
    uint8_t buf[4]; for (int k=0;k<4;k++) buf[k]=rom_read_offset(t->rom, off+(size_t)k);
    Z80Insn ti; z80_decode(buf,4,T,&ti);
    int preg=-1;
    if (!ti.illegal){
        if (ti.prefix==Z80_PFX_NONE){
            if      (ti.opcode==0xC5) preg=0;
            else if (ti.opcode==0xD5) preg=1;
            else if (ti.opcode==0xE5) preg=2;
        } else if ((ti.prefix==Z80_PFX_DD || ti.prefix==Z80_PFX_FD) && ti.opcode==0xE5)
            preg=(ti.prefix==Z80_PFX_DD)?4:5;
    }
    if (preg<0) return false;
    if (pops_pushed_word(t->rom, (uint16_t)(T + ti.length), sb)) return false;   /* a save, not a return address */
    /* walk back through the contiguous block to the `ld preg,nn16` that fed it */
    for (int i=ji-1; i>=0; i--){
        const TracedInsn *cur=&t->insns[i], *nxt=&t->insns[i+1];
        if ((uint16_t)(cur->addr + cur->insn.length) != nxt->addr) return false;  /* left the block */
        const Z80Insn *in=&cur->insn;
        if (in->cf!=Z80_CF_NONE) return false;
        int lr = (in->prefix==Z80_PFX_NONE)
               ? (in->opcode==0x01?0:in->opcode==0x11?1:in->opcode==0x21?2:-1)
               : (((in->prefix==Z80_PFX_DD||in->prefix==Z80_PFX_FD)&&in->opcode==0x21)
                   ?(in->prefix==Z80_PFX_DD?4:5):-1);
        if (lr==preg && in->imm_bits==16){ *cont_addr=in->imm; return true; }
        if (insn_writes_rp(in, preg)) return false;
    }
    return false;
}
/* True for the computed-jump opcodes JP (HL)/(IX)/(IY). */
static bool is_computed_jp(const Z80Insn *in){
    return in->cf==Z80_CF_JUMP && !in->has_target && in->opcode==0xE9;
}

/* ---- data intervals (accepted jump tables) the tracer must NOT decode as code.
 * A jump table's pointer bytes often sit between the dispatcher and its first
 * target (idiom A); without this, a fall-through or mis-aligned trace would
 * decode the pointer data as instructions. Populated by jump-table detection. */
static struct { uint16_t lo, hi; int bank; } g_data_iv[512];
static int g_data_iv_n;
static void mark_data(uint16_t lo, uint16_t hi, int bank){
    for (int i=0;i<g_data_iv_n;i++)
        if (g_data_iv[i].lo==lo && g_data_iv[i].hi==hi && g_data_iv[i].bank==bank) return;
    if (g_data_iv_n < (int)(sizeof(g_data_iv)/sizeof(g_data_iv[0]))){
        g_data_iv[g_data_iv_n].lo=lo; g_data_iv[g_data_iv_n].hi=hi;
        g_data_iv[g_data_iv_n].bank=bank; g_data_iv_n++;
    }
}
int ff_data_range(int i, uint16_t *lo, uint16_t *hi, int *bank){
    if (i<0 || i>=g_data_iv_n) return 0;
    *lo=g_data_iv[i].lo; *hi=g_data_iv[i].hi; *bank=g_data_iv[i].bank; return 1;
}
static bool in_data_iv(uint16_t a, int bank){
    for (int i=0;i<g_data_iv_n;i++)
        if (a>=g_data_iv[i].lo && a<g_data_iv[i].hi &&
            (g_data_iv[i].bank<0 || bank<0 || g_data_iv[i].bank==bank)) return true;
    return false;
}

/* Diagnostic: env SMSREC_TRUNC_LOG=1 prints every point where a trace stops on data/illegal bytes
 * (usually a call to a routine that never returns, or an untracked computed flow). */
static void trunc_log(uint16_t start, int bank, uint16_t pc, const char *why){
    static int on = -1; if (on < 0){ const char *e = getenv("SMSREC_TRUNC_LOG"); on = (e && *e && *e != '0'); }
    if (on) fprintf(stderr, "[trunc] func %04X bank %d stops at %04X (%s)\n", start, bank, pc, why);
}
void trace_function(const SmsRom *rom, uint16_t start, int bank,
                    const uint16_t *entries, int entry_count, TraceResult *out){
    memset(out,0,sizeof(*out));
    out->start=start;
    out->rom=rom; out->bank=bank;
    int start_slot = start >> 14;
    /* simple worklist of pending addresses within this function */
    uint16_t stack[4096]; int sp=0;
    stack[sp++]=start;
    while (sp>0){
        uint16_t pc=stack[--sp];
        if (insns_have(out,pc)) continue;
        /* ROM bank for pc's slot: addresses in the entry's own slot read under
         * the entry bank (so e.g. a bank-3 slot-1 function at $4006 decodes ROM
         * $C006); other slots use the default reset mapping (slot i = bank i). */
        int slot = pc >> 14;
        int slot_bank = (slot == start_slot && bank >= 0) ? bank : slot;
        if (in_data_iv(pc, slot_bank)){ out->truncated=true; trunc_log(start,bank,pc,"jump-table data"); continue; }  /* jump-table data, not code */
        size_t off = rom_z80_to_offset(rom, pc, slot_bank);
        if (off==SIZE_MAX || off>=rom->size){ out->truncated=true; trunc_log(start,bank,pc,"unmapped"); continue; }
        uint8_t buf[4];
        for (int k=0;k<4;k++) buf[k]=rom_read_offset(rom,off+(size_t)k);
        Z80Insn in;
        z80_decode(buf,4,pc,&in);
        if (in.illegal){ out->truncated=true; trunc_log(start,bank,pc,"illegal opcode"); continue; }
        insns_add(out,pc,&in);

        /* intra-function jumps -> labels + follow; external targets ignored */
        if ((in.cf==Z80_CF_JUMP || in.cf==Z80_CF_JUMP_COND) && in.has_target){
            /* A jump across a 16 KB mapper slot is never intra-function: the target's
             * bank is decided by mapper writes the tracer doesn't model here (e.g.
             * Phantasy Star `ld hl,$FFFF ; ld (hl),12 ; jp $8043`). Decoding it under
             * the default slot bank inlines the wrong bank's bytes. Leave it external
             * so discovery registers the right (bank,addr) entry and codegen emits a
             * bank-resolved tail call. */
            bool cross_slot = (in.target >> 14) != (pc >> 14);
            /* `ld rr,cont ; push rr ; jp T` is a call to T with an explicit return
             * address (Phantasy Star's sound driver: `ld bc,+ ; push bc ; jp $8867`).
             * T is external and its `ret` resumes at `cont`; follow `cont`, not T. */
            uint16_t jcont;
            bool ext_cond = in.cf==Z80_CF_JUMP_COND && (cross_slot || is_entry_addr(entries,entry_count,in.target));
            if (ext_cond && trace_computed_call(out, pc, &jcont)){
                /* `ld rr,cont ; push rr ; ... ; jp cc,T` with T external: also follow cont */
                if (jcont < 0xC000 && !is_entry_addr(entries,entry_count,jcont)){
                    labels_add(out,jcont);
                    if (sp<(int)(sizeof(stack)/sizeof(stack[0]))) stack[sp++]=jcont;
                }
            } else
            if (in.cf==Z80_CF_JUMP && (trace_computed_call(out, pc, &jcont) || trace_trampoline_call(out, pc, &jcont))){
                if (jcont < 0xC000 && !is_entry_addr(entries,entry_count,jcont)){
                    labels_add(out,jcont);
                    if (sp<(int)(sizeof(stack)/sizeof(stack[0]))) stack[sp++]=jcont;
                }
            } else
            if (!cross_slot && !is_entry_addr(entries,entry_count,in.target)){
                labels_add(out,in.target);
                if (sp<(int)(sizeof(stack)/sizeof(stack[0]))) stack[sp++]=in.target;
            }
        }
        /* `ld rr,cont ; push rr ; call F` (F drops its return address): follow cont */
        if ((in.cf==Z80_CF_CALL || in.cf==Z80_CF_CALL_COND) && in.has_target){
            uint16_t pc2;
            TracedInsn *me=&out->insns[out->insn_count-1];
            if (is_table_call(TC_INLINE, in.target)){         /* a jump through the table behind the CALL */
                me->no_return=me->table=true;
                continue;
            }
            if (is_inline_text(rom, in.target)){              /* the text behind the CALL is no code */
                int len=inline_text_len(rom, (uint16_t)(pc+in.length), slot_bank);
                if (len<0){ out->truncated=true; trunc_log(start,bank,pc,"inline text without an end"); continue; }
                me->skip=(uint16_t)len;
            } else if (in.cf==Z80_CF_CALL){
                StackFx fx=tr_call_fx(out, &in);
                me->no_return = fx.kind==FX_KEEPS && fx.always;   /* the code behind it is an entry of its own */
            }
            if (trace_push_call(out, pc, &pc2) && pc2 < 0xC000 && !is_entry_addr(entries,entry_count,pc2)){
                labels_add(out,pc2);
                if (sp<(int)(sizeof(stack)/sizeof(stack[0]))) stack[sp++]=pc2;
            }
        }
        /* `push target [; push cont-below] ; ret` = computed jump/call: follow cont */
        if (in.cf==Z80_CF_RET || in.cf==Z80_CF_RET_COND){
            uint16_t rc; bool hc=false;
            if (trace_ret_jump(out, pc, &rc, &hc) && hc && rc < 0xC000 && !is_entry_addr(entries,entry_count,rc)){
                labels_add(out,rc);
                if (sp<(int)(sizeof(stack)/sizeof(stack[0]))) stack[sp++]=rc;
            }
        }
        /* computed CALL (push ret; jp (hl)) -> follow the continuation */
        if (is_computed_jp(&in)){
            uint16_t cont;
            if (trace_computed_call(out, pc, &cont) &&
                cont < 0xC000 && !is_entry_addr(entries,entry_count,cont)){
                labels_add(out,cont);
                if (sp<(int)(sizeof(stack)/sizeof(stack[0]))) stack[sp++]=cont;
            }
        }
        /* fall-through */
        if (z80_cf_falls_through(in.cf) && !in.is_halt){
            const TracedInsn *me=&out->insns[out->insn_count-1];
            if (me->no_return) continue;
            uint16_t next=(uint16_t)(pc+in.length+me->skip);
            /* Unrolled block-I/O runs (outi x128, entered at computed offsets) have every
             * instruction registered as an entry: stop at the next entry (codegen emits a tail
             * call) instead of inlining the whole remaining run into every entry (O(n^2) code). */
            if (z80_is_blockio_single(&in) && is_entry_addr(entries,entry_count,next)) continue;
            if (sp<(int)(sizeof(stack)/sizeof(stack[0]))) stack[sp++]=next;
        } else if (in.is_halt){
            uint16_t next=(uint16_t)(pc+in.length);
            if (sp<(int)(sizeof(stack)/sizeof(stack[0]))) stack[sp++]=next;
        }
    }
    /* sort insns by address (simple insertion sort; functions are small) */
    for (int i=1;i<out->insn_count;i++){
        TracedInsn key=out->insns[i]; int j=i-1;
        while (j>=0 && out->insns[j].addr>key.addr){ out->insns[j+1]=out->insns[j]; j--; }
        out->insns[j+1]=key;
    }
    out->complete=true;
}
void trace_free(TraceResult *t){ free(t->insns); free(t->labels); memset(t,0,sizeof(*t)); }
bool trace_is_label(const TraceResult *t, uint16_t addr){
    for (int i=0;i<t->label_count;i++) if (t->labels[i]==addr) return true;
    return false;
}

/* ---- discovery: collect all CALL/tail-jump targets as entries ---- */
static bool in_blacklist(const uint16_t *bl,int n,uint16_t a){
    for (int i=0;i<n;i++) if (bl[i]==a) return true;
    return false;
}

/* ===================== automatic jump-table detection ===================== *
 * Z80 indexed dispatch ends in `jp (hl)` after reading a 16-bit LE pointer from
 * a table: `... ld rr,base ; ... add hl,rr ; ld r,(hl) ; inc hl ; ld h,(hl) ;
 * ld l,r ; jp (hl)`. We recover (base,stride,index-range) by symbolically
 * simulating the dispatch basic block, then read exactly the number of entries
 * the index range PROVES; if the range can't be proven we fall back to the
 * dense physical-layout count = (first_forward_target - base)/stride. Bounding
 * by the index DOMAIN (not target validity) is essential on Z80 — almost every
 * byte decodes, so "walk until illegal target" never terminates. */
#define JT_HARDCAP 256
#define JT_MIN_ENTRIES 2

typedef struct {
    bool     matched;   /* dispatch idiom recognized; base/iscale valid */
    uint16_t base;      /* table base to read entries from (index lower bound folded in) */
    int      iscale;    /* index scale (bytes of address per index unit): hl = base+index*iscale */
    bool     proven;    /* index range proven -> count exact */
    int      count;     /* proven entry count */
} JtDetect;
#define JT_STRIDE 2     /* 16-bit LE pointer per entry (always, for this idiom) */

/* The 4-instruction pointer-load tail before `jp (hl)` at insns[k]; returns the
 * index of the `ld r,(hl)` (where HL == table pointer), or -1 if not the idiom. */
static int jt_terminal_load(const TraceResult *t, int k){
    if (k < 4) return -1;
    /* Walk back from the insn before jp(hl), skipping HL-neutral fillers (a
     * handler commonly preloads a parameter, e.g. `ld a,(de)`, between the
     * pointer load and the jp), to find the `ld l,r` that ends the load. The
     * skip stops at the first HL-writer (the candidate ld l,r) and requires
     * byte-contiguity throughout, so it can never wander across a branch. */
    int i = k-1;
    uint16_t expect_next = t->insns[k].addr;
    while (i >= 0){
        const TracedInsn *c=&t->insns[i];
        if (c->insn.prefix) return -1;
        if ((uint16_t)(c->addr+c->insn.length)!=expect_next) return -1;  /* not contiguous */
        if (insn_writes_rp(&c->insn,2)) break;     /* first HL-writer = candidate ld l,r */
        expect_next = c->addr;
        i--;
    }
    if (i < 3) return -1;
    const TracedInsn *l1=&t->insns[i], *l2=&t->insns[i-1];
    const TracedInsn *l3=&t->insns[i-2], *l4=&t->insns[i-3];
    if (l2->insn.prefix||l3->insn.prefix||l4->insn.prefix) return -1;
    if ((uint16_t)(l4->addr+l4->insn.length)!=l3->addr) return -1;
    if ((uint16_t)(l3->addr+l3->insn.length)!=l2->addr) return -1;
    if ((uint16_t)(l2->addr+l2->insn.length)!=l1->addr) return -1;
    if (l3->insn.opcode!=0x23) return -1;       /* inc hl   */
    if (l2->insn.opcode!=0x66) return -1;       /* ld h,(hl)*/
    uint8_t lo=l1->insn.opcode, hi=l4->insn.opcode;  /* ld l,r  / matching ld r,(hl) */
    bool pair=(lo==0x6F&&hi==0x7E)||(lo==0x69&&hi==0x4E)||(lo==0x68&&hi==0x46)||
              (lo==0x6A&&hi==0x56)||(lo==0x6B&&hi==0x5E);
    return pair ? i-3 : -1;
}

/* Unconditional control-flow terminator: the dispatch block cannot have begun
 * before the prior routine ended here, so the contiguous back-walk must stop
 * (code before it belongs to a different path and commonly clobbers the index). */
static bool insn_is_uncond_terminator(const Z80Insn *in){
    switch (in->prefix){
    case Z80_PFX_NONE:
        return in->opcode==0xC9 /*ret*/ || in->opcode==0xC3 /*jp nn*/ ||
               in->opcode==0x18 /*jr d*/ || in->opcode==0xE9 /*jp (hl)*/;
    case Z80_PFX_ED:
        return in->opcode==0x45 /*retn*/ || in->opcode==0x4D /*reti*/;
    case Z80_PFX_DD: case Z80_PFX_FD:
        return in->opcode==0xE9 /*jp (ix/iy)*/;
    default: return false;
    }
}

/* Symbolically simulate the dispatch basic block to recover base+index*stride
 * and the proven index range. */
static JtDetect detect_jump_table(const TraceResult *t, int k){
    JtDetect r; memset(&r,0,sizeof r);
    int loadidx = jt_terminal_load(t, k);
    if (loadidx < 0) return r;
    /* Walk back over the contiguous instruction run feeding the dispatch (a
     * bounded window; not stopping at intra-block labels — the index commonly
     * survives a `jr`/`ex af,af'` between its load and the table fetch). The
     * forward sim starts from all-unknown, so only the most recent defs of the
     * base/index matter; the dense self-bound + target guards catch any noise. */
    int bstart = loadidx;
    int window = 0;
    while (bstart > 0 && window < 64){
        const TracedInsn *p=&t->insns[bstart-1], *c=&t->insns[bstart];
        if ((uint16_t)(p->addr+p->insn.length)!=c->addr) break;   /* not contiguous */
        if (insn_is_uncond_terminator(&p->insn)) break;           /* prior routine ended here */
        bstart--; window++;
    }
    /* HL = base + (has_index ? index*scale : 0) */
    struct { bool known, has_index; int scale; uint16_t base; } hl = {0,0,0,0};
    bool de_c=false, bc_c=false; uint16_t de_v=0, bc_v=0;
    bool c_idx=false, b_zero=false, e_idx=false, d_zero=false, h_zero=false;
    /* A starts as a candidate index: dispatchers commonly receive the table
     * index in A from the caller (e.g. `sub bias ; ld hl,base ; add a,a ; ld c,a
     * ; ld b,0 ; add hl,bc`) with no in-block `ld a,(...)`. The handlers below
     * downgrade A to non-index the moment it is loaded with a constant (`ld a,n`)
     * or clobbered, so this stays precise; the strict pointer-load terminal and
     * the table self-bound gate out false matches. */
    bool a_idx=true; int ilo=0, ihi=255; bool ibounded=false;
    bool ap_idx=false; int ap_lo=0, ap_hi=255; bool ap_bounded=false;  /* shadow AF' */
    bool has_cp=false; int cpv=0;
    for (int j=bstart;j<loadidx;j++){
        const Z80Insn *in=&t->insns[j].insn;
        if (in->prefix!=Z80_PFX_NONE){
            /* Indexed object-state loads are indexes too. Treating LD A,(IX+d)
             * as an opaque A clobber discarded otherwise proven ROM tables. */
            if((in->prefix==Z80_PFX_DD || in->prefix==Z80_PFX_FD) && in->opcode==0x7e){
                a_idx=true;ilo=0;ihi=255;ibounded=false;has_cp=false;
            } else if(insn_clobbers_a(in)) a_idx=false;
            continue;
        }
        uint8_t op=in->opcode;
        switch (op){
        case 0x08: {                                              /* ex af,af' : swap index status */
            bool ti=a_idx; int tl=ilo,th=ihi; bool tb=ibounded;
            a_idx=ap_idx; ilo=ap_lo; ihi=ap_hi; ibounded=ap_bounded;
            ap_idx=ti; ap_lo=tl; ap_hi=th; ap_bounded=tb; has_cp=false; break;
        }
        case 0x3A: case 0x0A: case 0x1A: case 0x7E:                /* ld a,(...) : load index */
            a_idx=true; ilo=0; ihi=255; ibounded=false; has_cp=false; break;
        case 0x3E: a_idx=false; has_cp=false; break;              /* ld a,n */
        case 0xFE: has_cp=true; cpv=(uint8_t)in->imm; break;      /* cp n */
        case 0x30: case 0xD2:                                     /* jr/jp nc : fallthrough A<cpv */
            if (has_cp && a_idx){ if (cpv-1<ihi) ihi=cpv-1; ibounded=true; } has_cp=false; break;
        case 0x38: case 0xDA:                                     /* jr/jp c : fallthrough A>=cpv */
            if (has_cp && a_idx){ if (cpv>ilo) ilo=cpv; } has_cp=false; break;
        case 0xD6: if (a_idx){ ilo-=(uint8_t)in->imm; ihi-=(uint8_t)in->imm; if (ilo<0) ilo=0; } break; /* sub n */
        case 0xE6: if (a_idx){ ilo=0; ihi=(uint8_t)in->imm; ibounded=true; } break;   /* and n */
        case 0x3D: if (a_idx){ ilo--; ihi--; if (ilo<0) ilo=0; } break;               /* dec a */
        case 0x3C: if (a_idx){ ilo++; ihi++; } break;                                 /* inc a */
        case 0x87:                                                /* add a,a : index *= 2 (A holds 2*index) */
            if (a_idx){ ilo*=2; ihi*=2; if (ihi>255) ihi=255; if (ilo>255) ilo=255; }
            has_cp=false; break;
        case 0x4F: c_idx=a_idx; break;                            /* ld c,a */
        case 0x06: b_zero=((uint8_t)in->imm==0); break;           /* ld b,n */
        case 0x5F: e_idx=a_idx; break;                            /* ld e,a */
        case 0x16: d_zero=((uint8_t)in->imm==0); break;           /* ld d,n */
        case 0x26: h_zero=((uint8_t)in->imm==0); break;           /* ld h,n */
        case 0x6F: if (h_zero&&a_idx){ hl.known=1;hl.has_index=1;hl.scale=1;hl.base=0; } else hl.known=0; break; /* ld l,a */
        case 0x69: if (h_zero&&c_idx){ hl.known=1;hl.has_index=1;hl.scale=1;hl.base=0; } else hl.known=0; break; /* ld l,c */
        case 0x21: hl.known=1; hl.has_index=0; hl.scale=0; hl.base=in->imm; break;     /* ld hl,nn */
        case 0x11: de_c=1; de_v=in->imm; e_idx=0; break;                               /* ld de,nn */
        case 0x01: bc_c=1; bc_v=in->imm; c_idx=0; b_zero=((in->imm>>8)==0); break;     /* ld bc,nn */
        case 0x29: if (hl.known){ hl.base=(uint16_t)(hl.base*2); hl.scale*=2; } break; /* add hl,hl */
        case 0x19: if (hl.known){ if (e_idx&&d_zero){ hl.has_index=1; hl.scale+=1; }   /* add hl,de */
                                  else if (de_c) hl.base=(uint16_t)(hl.base+de_v); else hl.known=0; } break;
        case 0x09: if (hl.known){ if (c_idx&&b_zero){ hl.has_index=1; hl.scale+=1; }   /* add hl,bc */
                                  else if (bc_c) hl.base=(uint16_t)(hl.base+bc_v); else hl.known=0; } break;
        case 0x23: if (hl.known) hl.base++; break;                /* inc hl */
        case 0x2B: if (hl.known) hl.base--; break;                /* dec hl */
        default: if (insn_clobbers_a(in)) a_idx=false; break;
        }
    }
    if (!hl.known || !hl.has_index || hl.scale<1) return r;
    r.matched=true; r.base=hl.base; r.iscale=hl.scale;
    /* Entries are JT_STRIDE bytes apart; an index unit advances the address by
     * hl.scale bytes, so it steps (JT_STRIDE/hl.scale) index units per entry.
     * Proven count = number of entries the index range spans. */
    if (ibounded && ihi>=ilo && ihi<256){
        int span = (ihi-ilo)*hl.scale;                   /* address span of the range */
        if (span>=0 && (span % JT_STRIDE)==0){
            int cnt = span/JT_STRIDE + 1;
            if (cnt>=JT_MIN_ENTRIES && cnt<=JT_HARDCAP){
                r.base   = (uint16_t)(hl.base + ilo*hl.scale);  /* fold lower bound into base */
                r.count  = cnt;
                r.proven = true;
            }
        }
    }
    return r;
}

/* ---- references (for the code generator's reachability, FuncList.ref_from / ref_to) ----
 * Discovery never forgets an entry, so one found through code that a later pass no longer traces
 * (bytes decoded as code before a table's bound was known: Phantasy Star Plus bank-2 text read as
 * `call c,$9220`) stays registered and would become C that nothing can reach. ff_discover therefore
 * notes, in each pass from scratch, which traced function refers to which entry; after the fixpoint the
 * last pass's notes are complete. */
static int g_ref_src = -1;          /* the item ff_discover is tracing, -1 = none */
static int g_ref_pass;              /* ... in this pass */
static uint16_t g_ref_at;           /* ... at this instruction */
/* Debug env SMSREC_WHO=<addr hex>:<bank> (bank -1 = fixed): which traced function registered that entry,
   at which instruction, in which pass (a function nothing reachable refers to: what found it). */
static void who_log(const FuncList *fl, uint16_t addr, int bank, uint8_t src){
    static int parsed; static unsigned wa; static int wb, on;
    if (!parsed){ const char *w = getenv("SMSREC_WHO"); on = w && sscanf(w, "%x:%d", &wa, &wb) == 2; parsed = 1; }
    if (!on || wa != addr || wb != bank) return;
    if (g_ref_src < 0) printf("[who] %04X bank %d registered before discovery (source %d)\n", addr, bank, src);
    else printf("[who] %04X bank %d registered (source %d) by %s at %04X, pass %d\n", addr, bank, src,
                fl->items[g_ref_src].name, g_ref_at, g_ref_pass);
}
/* Debug env SMSREC_DEFER_LOG=1: every call / jump into a slot whose bank is not known here. The generated code
   resolves it at run time (call_by_address), so its target must be an entry from elsewhere: another caller, or
   [functions] banked. Each pass repeats its lines (sort -u). */
static void defer_log(uint16_t start, int bank, uint16_t at, uint16_t T){
    static int on = -1; if (on < 0){ const char *e = getenv("SMSREC_DEFER_LOG"); on = e && *e && *e != '0'; }
    if (on && T < 0xC000) fprintf(stderr, "[defer] func %04X bank %d at %04X -> %04X (bank unknown)\n", start, bank, at, T);
}
static void ref_note(FuncList *fl, int to){
    if (g_ref_src < 0 || to < 0) return;
    if (fl->nref == fl->ref_cap){
        fl->ref_cap = fl->ref_cap ? fl->ref_cap * 2 : 4096;
        fl->ref_from = (int*)realloc(fl->ref_from, (size_t)fl->ref_cap * sizeof(int));
        fl->ref_to   = (int*)realloc(fl->ref_to,   (size_t)fl->ref_cap * sizeof(int));
        if (!fl->ref_from || !fl->ref_to){ fprintf(stderr,"[SmsRecomp] out of memory (references)\n"); exit(1); }
    }
    fl->ref_from[fl->nref] = g_ref_src; fl->ref_to[fl->nref] = to; fl->nref++;
}
/* The traced function refers to code at (T, bank): noted, and registered when unknown (returns true:
 * a new entry). */
static bool ff_ref(FuncList *fl, uint16_t T, int bank, uint8_t src){
    int idx = funclist_find(fl, T, bank);
    bool added = idx < 0;
    if (added){ who_log(fl, T, bank, src); idx = funclist_add(fl, T, bank, NULL, src, true); }
    ref_note(fl, idx);
    return added;
}

/* Read a table's entries and seed each target as a function entry. Returns the
 * number of newly-seeded entries. */
static int ff_seed_jt(const SmsRom *rom, FuncList *fl, const TraceResult *t, int k,
                      const BankState *bs, const uint16_t *bl, int bln){
    JtDetect d = detect_jump_table(t, k);
    if (!d.matched || d.iscale<1) return 0;
    if (d.base >= 0xC000) return 0;                       /* table in RAM: bail */
    int tslot = d.base >> 14;
    if (!bs->known[tslot]) return 0;                      /* table bank runtime-unknown */
    int tbank = (d.base < 0x0400) ? 0 : bs->slot[tslot];  /* bank holding the table bytes */

    uint16_t ptr[JT_HARDCAP]; int navail=0;
    uint16_t min_fwd=0xFFFF; bool have_fwd=false;
    uint16_t code_end=0; bool have_code_end=false;        /* first known-code addr > base */
    int want = d.proven ? d.count : JT_HARDCAP;
    for (int e=0; e<want && e<JT_HARDCAP; e++){
        uint16_t ea=(uint16_t)(d.base + e*JT_STRIDE);     /* 16-bit pointers: stride 2 */
        if (!d.proven && e>0 && have_fwd && ea >= min_fwd) break;  /* dense: reached first target */
        /* dense: the table cannot extend across an address that is itself known
         * code (a discovered dispatcher/handler) — common when pointer tables
         * are interleaved with code. Bound the table there. */
        if (!d.proven && e>0 && funclist_has_code(fl, ea,tbank)){ code_end=ea; have_code_end=true; break; }
        size_t off=rom_z80_to_offset(rom, ea, tbank);
        if (off==SIZE_MAX || off+1>=rom->size) break;
        uint16_t T=(uint16_t)(rom_read_offset(rom,off) | (rom_read_offset(rom,off+1)<<8));
        /* A dispatch handler can never live in RAM ($C000+); the first RAM-valued
         * entry is the table terminator (bytes past the real table read as
         * pointers). navail stops here and the count>navail clamp below tightens
         * both dense and proven tables to the genuine length. */
        if (T >= 0xC000) break;
        ptr[e]=T; navail=e+1;
        if ((T>>14)==tslot && T>d.base && T<min_fwd){ min_fwd=T; have_fwd=true; }
    }
    int count = d.proven ? d.count : 0;
    if (!d.proven){
        uint16_t bound = min_fwd;
        if (have_code_end && (!have_fwd || code_end < bound)) bound = code_end;  /* code wins if nearer */
        if (bound==0xFFFF || bound<=d.base) return 0;     /* no self-bound -> not a dense table */
        count = (bound - d.base)/JT_STRIDE;
        if (count<JT_MIN_ENTRIES || count>JT_HARDCAP) return 0;
    }
    if (count > navail) count = navail;
    /* A proven index bound (e.g. `cp E4`) can claim more entries than physically
     * fit: the first forward target is the start of handler CODE, so the table
     * cannot extend into or past it without overlapping that handler. Clamp the
     * entry count there so the handler is never mis-marked as table data. (Dense
     * tables already bound at min_fwd, so this only ever tightens proven ones.) */
    if (have_fwd){
        int maxcount = (int)(((uint16_t)(min_fwd - d.base)) / JT_STRIDE);
        if (maxcount < count) count = maxcount;
    }
    if (count < JT_MIN_ENTRIES) return 0;

    int seeded=0;
    for (int e=0;e<count;e++){
        uint16_t T=ptr[e];
        if (T>=0xC000) continue;                          /* RAM target: not code */
        if (in_blacklist(bl,bln,T)) continue;
        int b;
        if (!bankstate_target(bs,T,&b)) continue;         /* defer runtime-unknown bank */
        if (ff_ref(fl,T,b,FUNC_SRC_TABLE)) seeded++;
    }
    mark_data(d.base, (uint16_t)(d.base + count*JT_STRIDE), tbank);  /* table bytes are data, not code */
    if (seeded>0)
        printf("[SmsRecomp]   jt @%04X: base=%04X bank=%d count=%d %s (+%d new)\n",
               t->insns[k].addr, d.base, tbank, count,
               d.proven?"proven":"dense", seeded);
    return seeded;
}

/* ---- jumps through a table that a helper or an object's dispatcher makes (ff_set_table_calls) ---- */
static struct { uint16_t base; int bank; } g_tbase[512];      /* the tables seen so far: one ends where the next begins */
static int g_tbase_n;
static bool is_table_base(uint16_t a, int bank){
    for (int i=0;i<g_tbase_n;i++) if (g_tbase[i].base==a && g_tbase[i].bank==bank) return true;
    return false;
}
/* (insn_writes_rp is careful about DD / FD: of those only `ld h,(ix+d)` and `ld l,(ix+d)` write HL) */
static bool insn_writes_hl(const Z80Insn *in){
    if (in->prefix==Z80_PFX_DD || in->prefix==Z80_PFX_FD) return in->opcode==0x66 || in->opcode==0x6E;
    return insn_writes_rp(in,2);
}
/* Before insn k: HL's constant (`ld hl,nn` and nothing after it that writes HL): 1; 0 = HL is something else; -1 = it is
 * set before a jump to this code (the jump is looked at itself, table_jump_kind). */
static int table_hl(const TraceResult *t, int k, uint16_t *hl){
    uint16_t exp=t->insns[k].addr;
    for (int i=k-1; i>=0; i--){
        const TracedInsn *c=&t->insns[i];
        if ((uint16_t)(c->addr+c->insn.length+c->skip)!=exp || c->insn.cf==Z80_CF_JUMP || c->insn.cf==Z80_CF_RET) return -1;
        if (insn_writes_hl(&c->insn)){
            if (c->insn.prefix!=Z80_PFX_NONE || c->insn.opcode!=0x21) return 0;
            *hl=c->insn.imm; return 1;
        }
        exp=c->addr;
    }
    return -1;
}
/* The code at `a` (read under `bank` for its slot): `ld (ix+d),l ; ld (ix+d+1),h` with a listed d, or a call of (a jump
 * to) a routine that takes the table in HL; TC_KINDS = neither. */
static int table_use_at(const SmsRom *rom, uint16_t a, int bank){
    Z80Insn in, i2;
    if (!rom_insn(rom,a,bank,&in)) return TC_KINDS;
    if ((in.cf==Z80_CF_CALL || in.cf==Z80_CF_JUMP) && in.has_target && is_table_call(TC_HL,in.target)) return TC_HL;
    if (in.prefix==Z80_PFX_DD && in.opcode==0x75 && is_table_call(TC_IX,(uint8_t)in.disp) &&
        rom_insn(rom,(uint16_t)(a+in.length),bank,&i2) && i2.prefix==Z80_PFX_DD && i2.opcode==0x74 && (uint8_t)i2.disp==(uint8_t)(in.disp+1)) return TC_IX;
    return TC_KINDS;
}
/* Before insn k: the last write of A is `and n` with n = 2^x - 1: the table has n + 1 entries at most; 0 = not so. */
static int table_mask(const TraceResult *t, int k){
    uint16_t exp=t->insns[k].addr;
    for (int i=k-1; i>=0; i--){
        const TracedInsn *c=&t->insns[i]; int n=c->insn.imm&0xFF;
        if ((uint16_t)(c->addr+c->insn.length+c->skip)!=exp) return 0;
        if (c->insn.prefix==Z80_PFX_NONE && c->insn.opcode==0xE6) return (n&(n+1))==0 ? n+1 : 0;
        if (insn_writes_rp(&c->insn,3)) return 0;
        exp=c->addr;
    }
    return 0;
}
static int seed_table_call(const SmsRom *rom, FuncList *fl, const TraceResult *t, int k, const BankState *bs,
                           TableCallKind kind, const uint16_t *bl, int bln){
    static int log=-1; if (log<0){ const char *e=getenv("SMSREC_TABLE_LOG"); log = e && *e && *e!='0'; }
    uint16_t at=t->insns[k].addr, base=(uint16_t)(at+t->insns[k].insn.length);
    int hl = kind==TC_INLINE ? 1 : table_hl(t,k,&base);
    if (hl<=0){
        if (kind==TC_HL && is_table_call(TC_HL,t->start)) return 0;       /* a helper that uses another one: the table is its caller's */
        if (hl==0 || log) printf("[SmsRecomp] table at %04X: HL is %s\n", at, hl ? "set before a jump to it" : "no constant (list the table in [jump_tables])");
        return 0;
    }
    int tslot=base>>14, tbank, limit=kind==TC_IX ? 0 : table_mask(t,k), n=0;
    if (base>=0xC000 || !bankstate_target(bs,base,&tbank)) return 0;      /* in RAM, or slot 2 of an unknown bank */
    if (tbank<0) tbank=tslot;
    int given=table_count_given(base,tbank);
    if (!given && kind==TC_HL && (given=table_count_given((uint16_t)(base+2),tbank))!=0) base=(uint16_t)(base+2);      /* counted from 1 */
    if (given) limit=given;
    else if (kind==TC_HL && (rom_read_offset(rom,rom_z80_to_offset(rom,(uint16_t)(base+1),tbank))>=0xC0)){ base=(uint16_t)(base+2); if (limit) limit--; }
    if (!is_table_base(base,tbank) && g_tbase_n<(int)(sizeof g_tbase/sizeof g_tbase[0])){ g_tbase[g_tbase_n].base=base; g_tbase[g_tbase_n++].bank=tbank; }
    bool own = tslot==(t->start>>14) && tbank==(t->bank>=0 ? t->bank : tslot);     /* the table is in this routine's bank */
    uint16_t T[JT_HARDCAP], min_fwd=0xFFFF; const char *end=NULL;
    for (; n<JT_HARDCAP && !end; n++){
        uint16_t a=(uint16_t)(base+2*n), b=(uint16_t)(a+1);
        if (limit && n>=limit) end=given ? "the count given" : "the index's mask";
        else if ((b>>14)!=tslot) end="the bank's end";
        else if (b>=min_fwd) end="its first target";
        else if (n && (is_table_base(a,tbank) || is_table_base(b,tbank))) end="the next table";
        else if (n && (funclist_has_code(fl,a,tbank) || funclist_has_code(fl,b,tbank) || (own && (insns_have(t,a) || insns_have(t,b))))) end="known code";
        else {
            T[n]=(uint16_t)(rom_read_offset(rom,rom_z80_to_offset(rom,a,tbank)) | rom_read_offset(rom,rom_z80_to_offset(rom,b,tbank))<<8);
            if (T[n]>=0xC000) end="an entry that is no code address";
            else { if ((T[n]>>14)==tslot && T[n]>base && T[n]<min_fwd) min_fwd=T[n]; continue; }
        }
        break;
    }
    int seeded=0;
    for (int e=0;e<n;e++){
        int b;
        if (in_blacklist(bl,bln,T[e]) || !bankstate_target(bs,T[e],&b)) continue;
        if (ff_ref(fl,T[e],b,FUNC_SRC_TABLE)) seeded++;
        if (kind!=TC_IX && entry_slot2_note(bs,T[e],b,true)) seeded++;
    }
    mark_data(base, (uint16_t)(base+2*n), tbank);
    if (log || !end) printf("[SmsRecomp] table at %04X: %04X bank %d, %d entries, %s%s\n", at, base, tbank, n, end?"ends at ":"NO END FOUND", end?end:"");
    return seeded;
}

/* ---- RAM dispatch-vector discovery ----
 * Sonic's engine installs per-state handler addresses into fixed RAM slots and
 * dispatches indirectly: `ld hl,IMM ; ld (slot),hl` to install, then `ld hl,
 * (slot) ; jp (hl)` to run. Static CALL/JP tracing can't follow the indirection
 * (the target is only in RAM at runtime), so the handlers were dispatch misses.
 * We recover them in two monotonic facts, both proven from ROM (PRINCIPLES #16):
 *   1. A `jp (hl)` whose HL was last loaded by `ld hl,(nn)` with nn in RAM proves
 *      nn is a DISPATCH SLOT (an indirect jump vector).
 *   2. A `ld (nn),rr` into a dispatch slot, whose rr was last loaded with a code-
 *      address immediate, installs that immediate as a handler -> seed it.
 * Precision: only immediates provably installed into provably-dispatched slots
 * are seeded; a plain `ld hl,imm` to a data pointer is never touched. */
static uint16_t g_disp_slot[256];
static int g_disp_slot_n;
static bool is_disp_slot(uint16_t a){
    for (int i=0;i<g_disp_slot_n;i++) if (g_disp_slot[i]==a) return true;
    return false;
}
static bool add_disp_slot(uint16_t a){
    if (is_disp_slot(a)) return false;
    if (g_disp_slot_n < (int)(sizeof g_disp_slot/sizeof g_disp_slot[0])){
        g_disp_slot[g_disp_slot_n++]=a; return true;
    }
    return false;
}
/* Byte-contiguous back-walk from insn k to the most recent writer of HL; if that
 * writer is `ld hl,(nn)` (op 0x2A) with nn in RAM, register nn as a dispatch slot.
 * Returns true if a NEW slot was registered. */
static bool detect_disp_slot(const TraceResult *t, int k){
    int i=k-1; uint16_t exp=t->insns[k].addr;
    while (i>=0){
        const TracedInsn *c=&t->insns[i];
        if ((uint16_t)(c->addr+c->insn.length)!=exp) return false;   /* not contiguous */
        if (insn_writes_rp(&c->insn,2)){                              /* first HL writer */
            const Z80Insn *in=&c->insn;
            if (in->prefix==Z80_PFX_NONE && in->opcode==0x2A &&
                in->imm_bits==16 && in->imm>=0xC000)
                return add_disp_slot((uint16_t)in->imm);
            return false;
        }
        exp=c->addr; i--;
    }
    return false;
}
/* At a `ld (nn),rr` store into a known dispatch slot, recover the code-address
 * immediate last loaded into rr (by `ld rr,imm`) and seed it as a handler entry.
 * Returns the number of newly-seeded entries (0 or 1). */
static int seed_vector_install(const SmsRom *rom, FuncList *fl, const TraceResult *t,
                               int k, const BankState *bs, const uint16_t *bl, int bln){
    const Z80Insn *st=&t->insns[k].insn;
    int preg; uint8_t ldop;
    if (st->prefix==Z80_PFX_NONE && st->opcode==0x22){ preg=2; ldop=0x21; }       /* ld (nn),hl */
    else if (st->prefix==Z80_PFX_ED && st->opcode==0x43){ preg=0; ldop=0x01; }    /* ld (nn),bc */
    else if (st->prefix==Z80_PFX_ED && st->opcode==0x53){ preg=1; ldop=0x11; }    /* ld (nn),de */
    else return 0;
    if (st->imm_bits!=16 || !is_disp_slot((uint16_t)st->imm)) return 0;
    int i=k-1; uint16_t exp=t->insns[k].addr;
    while (i>=0){
        const TracedInsn *c=&t->insns[i];
        if ((uint16_t)(c->addr+c->insn.length)!=exp) return 0;        /* not contiguous */
        const Z80Insn *in=&c->insn;
        if (in->prefix==Z80_PFX_NONE && in->opcode==ldop && in->imm_bits==16){
            uint16_t imm=(uint16_t)in->imm;
            if (imm>=0xC000) return 0;                                /* RAM target: not code */
            if (in_blacklist(bl,bln,imm)) return 0;
            int b;
            if (!bankstate_target(bs,imm,&b)) return 0;               /* defer runtime-unknown bank */
            return ff_ref(fl,imm,b,FUNC_SRC_TABLE) ? 1 : 0;
        }
        if (insn_writes_rp(in,preg)) return 0;                        /* rr redefined otherwise: give up */
        exp=c->addr; i--;
    }
    return 0;
}

/* A jp-island (trampoline) table: a maximal run of `C3 nn nn` (jp absolute)
 * instructions. Hand-written dispatchers index it by base+i*3 and jp into it,
 * and individual islands are also CALLed directly across banks. A run of many
 * jp-absolute triples is an unmistakable signature (random data is ~1/256 per
 * byte), and the `ld rr,imm` that points at it proves the table is referenced.
 * Each island's jp-target is a function entry. The island bytes stay CODE (each
 * is a valid jp), so they are NOT marked as data. Triggered on `ld rr,imm`. */
#define JPISLAND_MIN 4
static int seed_jp_island(const SmsRom *rom, FuncList *fl, uint16_t tbl,
                          const BankState *bs, const uint16_t *bl, int bln){
    if (tbl >= 0xC000) return 0;                          /* RAM: not a ROM table */
    int tslot = tbl >> 14;
    if (!bs->known[tslot]) return 0;                      /* table bank runtime-unknown */
    int tbank = (tbl < 0x0400) ? 0 : bs->slot[tslot];
    int n=0;                                              /* count the C3-triple run */
    for (;; n++){
        uint16_t ea=(uint16_t)(tbl + n*3);
        if ((ea>>14)!=tslot) break;                       /* don't cross a slot boundary */
        size_t off=rom_z80_to_offset(rom, ea, tbank);
        if (off==SIZE_MAX || off+2>=rom->size) break;
        if (rom_read_offset(rom,off)!=0xC3) break;
    }
    if (n < JPISLAND_MIN) return 0;
    int seeded=0;
    for (int e=0;e<n;e++){
        size_t off=rom_z80_to_offset(rom, (uint16_t)(tbl+e*3), tbank);
        uint16_t T=(uint16_t)(rom_read_offset(rom,off+1) | (rom_read_offset(rom,off+2)<<8));
        if (T>=0xC000) continue;                          /* RAM target: not code */
        if (in_blacklist(bl,bln,T)) continue;
        int b;
        if (!bankstate_target(bs,T,&b)) continue;         /* defer runtime-unknown bank */
        if (ff_ref(fl,T,b,FUNC_SRC_TABLE)) seeded++;
    }
    return seeded;
}

void ff_discover(const SmsRom *rom, FuncList *fl,
                 const uint16_t *blacklist, int blacklist_count){
    /* Iterate to a fixpoint: trace every known entry, harvest CALL targets as
     * new entries, repeat until no new entries appear. */
    int jt_seeded = 0;
    int vec_seeded = 0;
    int isl_seeded = 0;
    g_disp_slot_n = 0;          /* dispatch slots accumulate monotonically below */
    g_tbase_n = 0;              /* and the tables of table calls */
    int tc_seeded = 0;
    g_pager_n = 0;              /* pager registry accumulates monotonically below */
    for (int i=0;i<fl->count;i++) fl->items[i].root = true;   /* vectors, game.toml, the manifest */
    bool changed = true;
    int guard = 0;
    while (changed && guard++ < 64){
        changed = false;
        /* Rebuild the table-data registry each pass: as more code is discovered,
         * dense table bounds shrink (stopping at newly-known code), so the marks
         * must be re-derived rather than accreted. The final pass is correct. */
        g_data_iv_n = 0;
        jt_seeded = 0;
        fl->nref = 0;           /* the references, too: only the last pass's are kept */
        /* snapshot current entry addresses for the "external" set */
        int n = fl->count;
        uint16_t *entries = (uint16_t*)malloc((size_t)(n>0?n:1)*sizeof(uint16_t));

        for (int i=0;i<n;i++){
            if (!fl->items[i].is_entry) continue;
            uint16_t start = fl->items[i].addr;
            int bank = fl->items[i].bank;
            if (in_blacklist(blacklist,blacklist_count,start)) continue;
            TraceResult tr;
            g_ref_src = i; g_ref_pass = guard;
            int visible=ff_visible_entries(fl,start,bank,entries,n);
            trace_function(rom, start, bank, entries, visible, &tr);
            detect_pager(&tr, start);   /* register A->slot mapper helpers for call propagation */
            /* Track all three slot banks via the contiguous
             * `ld a,#imm ; ld ($FFFD/$FFFE/$FFFF),a` idiom (linear address-order
             * approximation; the runtime dispatch-miss loop resolves anything we
             * can't see statically). */
            BankState bs; bankstate_init(&bs, start, bank);
            for (int k=0;k<tr.insn_count;k++){
                bankstate_step(&bs, &tr.insns[k], k>0 ? &tr.insns[k-1] : NULL);
                g_ref_at = tr.insns[k].addr;
                const Z80Insn *in=&tr.insns[k].insn;
                /* computed jp (hl): auto-detect a pointer table and seed targets.
                 * Run this even when the site is ALSO a push-ret computed CALL
                 * (handlers ret to a pushed continuation, e.g. `ld hl,cont ; push
                 * hl ; ld hl,base ; add a,a ; add hl,bc ; ... ; jp (hl)`): the
                 * continuation and the table enumeration are orthogonal, and the
                 * computed-CALL emission is handled independently in code_generator.
                 * ff_seed_jt self-gates to the real table idiom, so a pure computed
                 * call with no table seeds nothing. */
                if (is_computed_jp(in)){
                    int s = ff_seed_jt(rom, fl, &tr, k, &bs, blacklist, blacklist_count);
                    if (s>0){ jt_seeded += s; changed=true; }
                    /* RAM-vector dispatch: if HL came from `ld hl,(slot)`, record
                     * the slot so installs into it (below) seed their handlers. */
                    if (detect_disp_slot(&tr, k)) changed=true;
                }
                /* RAM-vector install: `ld rr,imm ; ld (slot),rr` into a known
                 * dispatch slot installs a handler -> seed the immediate. */
                if ((in->prefix==Z80_PFX_NONE && in->opcode==0x22) ||
                    (in->prefix==Z80_PFX_ED && (in->opcode==0x43||in->opcode==0x53))){
                    int s = seed_vector_install(rom, fl, &tr, k, &bs, blacklist, blacklist_count);
                    if (s>0){ vec_seeded += s; changed=true; }
                }
                /* jp-island table: `ld rr,imm` pointing at a run of jp-absolute
                 * triples -> seed every island's jp-target as an entry. */
                if (in->prefix==Z80_PFX_NONE && in->imm_bits==16 &&
                    (in->opcode==0x21||in->opcode==0x11||in->opcode==0x01)){
                    int s = seed_jp_island(rom, fl, (uint16_t)in->imm, &bs, blacklist, blacklist_count);
                    if (s>0){ isl_seeded += s; changed=true; }
                }
                if (in->cf==Z80_CF_RET || in->cf==Z80_CF_RET_COND){
                    uint16_t rt; int rb;
                    if (trace_ret_jump_target_reg(&tr, tr.insns[k].addr, &rt) && rt < 0xC000 &&
                        !in_blacklist(blacklist,blacklist_count,rt) && bankstate_target(&bs, rt, &rb) &&
                        ff_ref(fl,rt,rb,FUNC_SRC_JUMP))
                        changed=true;
                    /* its continuation, when the trace does not contain it: the codegen resumes there
                     * by address (`call_by_address(cont)`), so it must be a function. Only a completed
                     * trace has the stack dataflow (Golvellius $2148 -> $2149: nothing else in
                     * func_20FF flows to $2149) */
                    uint16_t rc; bool hc=false;
                    if (trace_ret_jump(&tr, tr.insns[k].addr, &rc, &hc) && hc && rc < 0xC000 &&
                        !insns_have(&tr, rc) &&
                        !in_blacklist(blacklist,blacklist_count,rc) && bankstate_target(&bs, rc, &rb) &&
                        ff_ref(fl,rc,rb,FUNC_SRC_JUMP))
                        changed=true;
                }
                /* an object's table of states is stored here, or a jump leads to that code / to a call with a table in HL
                 * / to the routine that takes the table itself (`ld hl,TBL ; jp $0008`) */
                if (g_tcall_n[TC_IX] || g_tcall_n[TC_HL]){
                    bool any = (in->cf==Z80_CF_JUMP || in->cf==Z80_CF_JUMP_COND) && in->has_target;
                    bool jump = any && in->target>>14==tr.insns[k].addr>>14;
                    uint16_t a = jump ? in->target : tr.insns[k].addr; int own = a>>14==start>>14 && bank>=0 ? bank : a>>14;
                    int kind = any && is_table_call(TC_HL,in->target) ? TC_HL :
                               jump || in->cf==Z80_CF_NONE ? table_use_at(rom, a, own) : TC_KINDS;
                    int s = kind==TC_KINDS ? 0 : seed_table_call(rom, fl, &tr, k, &bs, kind, blacklist, blacklist_count);
                    if (s>0){ tc_seeded += s; changed=true; }
                }
                bool is_call = (in->cf==Z80_CF_CALL || in->cf==Z80_CF_CALL_COND);
                /* only the `visible` entries ff_visible_entries wrote: the rest of the array holds
                 * stale addresses from other functions / uninitialised memory (made the order of
                 * discovery depend on the memory layout: PS AGES En $801F_b32) */
                bool is_tailjump = (in->cf==Z80_CF_JUMP && in->has_target &&
                                    !trace_is_label(&tr,in->target) &&
                                    !is_entry_addr(entries,visible,in->target));
                /* `jp cc,T` across a 16 KB mapper slot is emitted as an external call_by_address
                 * (trace_function never treats it as intra-function), so T must become a function. */
                bool is_condtail = (in->cf==Z80_CF_JUMP_COND && in->has_target &&
                                    ((in->target>>14) != (tr.insns[k].addr>>14)));
                if (is_condtail) is_tailjump = true;
                if (!(is_call || is_tailjump) || !in->has_target) continue;
                uint16_t T=in->target;
                if (in_blacklist(blacklist,blacklist_count,T)) continue;
                int tbank;
                if (!bankstate_target(&bs, T, &tbank)){           /* RAM / defer */
                    defer_log(start, bank, tr.insns[k].addr, T);
                    continue;
                }
                uint8_t src = is_call ? FUNC_SRC_CALL : FUNC_SRC_JUMP;
                if (ff_ref(fl,T,tbank,src)) changed=true;
                if (entry_slot2_note(&bs,T,tbank,false)) changed=true;
                if (is_call) for (int kind=TC_INLINE; kind<=TC_HL; kind++) if (is_table_call(kind,T)){
                    int s = seed_table_call(rom, fl, &tr, k, &bs, kind, blacklist, blacklist_count);
                    if (s>0){ tc_seeded += s; changed=true; }
                }
                /* the callee keeps its return address and jumps to it later: an entry of its own */
                if (is_call && ff_stack_fx(rom, T, tbank).kind==FX_KEEPS){
                    uint16_t ret=(uint16_t)(tr.insns[k].addr + in->length); int rb;
                    if (ret < 0xC000 && !in_blacklist(blacklist,blacklist_count,ret) && bankstate_target(&bs, ret, &rb) &&
                        ff_ref(fl,ret,rb,FUNC_SRC_JUMP)) changed=true;
                }
            }
            trace_free(&tr);
        }
        free(entries);
    }
    g_ref_src = -1;
    fl->refs_valid = !changed;   /* a fixpoint: the last pass traced every entry */
    if (g_data_iv_n || jt_seeded)
        printf("[SmsRecomp] auto jump-tables: %d table(s), %d target(s) seeded\n",
               g_data_iv_n, jt_seeded);
    if (g_tbase_n)
        printf("[SmsRecomp] table calls: %d table(s), %d target(s) seeded\n", g_tbase_n, tc_seeded);
    if (g_disp_slot_n || vec_seeded)
        printf("[SmsRecomp] RAM dispatch vectors: %d slot(s), %d handler(s) seeded\n",
               g_disp_slot_n, vec_seeded);
    if (isl_seeded)
        printf("[SmsRecomp] jp-island tables: %d target(s) seeded\n", isl_seeded);
}
