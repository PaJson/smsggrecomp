/*
 * function_finder.h — static reachability analysis for the SMS/GG recompiler.
 *
 * Seeds from the fixed Z80 vectors (reset/RST/IRQ/NMI) plus game.toml extras
 * and jump tables, then walks reachable code: every CALL/JP/JR target that is
 * statically known and lands in ROM becomes a candidate function or internal
 * label. Function boundaries are where a CALL points; internal labels are
 * intra-function jump targets. (See PRINCIPLES #16: ROM is ground truth; a
 * wrong start address on a variable-width ISA decodes to garbage.)
 *
 * NOTE on banking: addresses in the paged region ($4000-$BFFF) are resolved
 * against the bank the function finder believes is mapped there (default
 * identity for the fixed region and the reset-time mapping 0/1/2). Per-call
 * bank context is a known limitation tracked for the post-ROM phase; for the
 * fixed-bank-heavy Sonic engines the reset mapping covers the bulk.
 */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "rom_parser.h"

typedef enum {
    FUNC_SRC_VECTOR  = 1 << 0,  /* reset / RST / IRQ / NMI */
    FUNC_SRC_CALL    = 1 << 1,  /* CALL target */
    FUNC_SRC_JUMP    = 1 << 2,  /* JP/JR target outside the current function */
    FUNC_SRC_CONFIG  = 1 << 3,  /* game.toml [functions].extra */
    FUNC_SRC_TABLE   = 1 << 4,  /* jump-table entry */
    FUNC_SRC_MANIFEST= 1 << 5,  /* runtime dispatch-manifest seed (ROM-CRC verified) */
} FuncSource;

typedef struct {
    uint16_t addr;        /* Z80 entry address */
    int      bank;        /* bank mapped into addr's slot (>=0), or -1 = fixed/identity */
    char     name[32];    /* func_BBBB or configured name */
    uint8_t  source;      /* OR of FuncSource */
    bool     is_entry;    /* standalone function (vs internal label) */
    bool     root;        /* registered before ff_discover (vectors, game.toml, dispatch manifest) */
} FuncEntry;

typedef struct {
    FuncEntry *items;
    int        count;
    int        cap;
    /* The references ff_discover's last pass found (item index ref_from[k] -> ref_to[k]): every target a
     * traced function registers or would register, also the ones the generated C cannot show (jump
     * tables, RAM vectors, jp islands). refs_valid = ff_discover ran; the code generator then emits only
     * the entries reachable from the roots over these and the references in the generated C. */
    int       *ref_from, *ref_to;
    int        nref, ref_cap;
    bool       refs_valid;
} FuncList;

/* Address marked as data (not code) — bytes here are never decoded. */
typedef struct { uint16_t addr; int bank; } DataAddr;

void funclist_init(FuncList *fl);
void funclist_free(FuncList *fl);
/* Add or merge a function entry; returns the index. */
int  funclist_add(FuncList *fl, uint16_t addr, int bank, const char *name, uint8_t source, bool is_entry);
int  funclist_find(const FuncList *fl, uint16_t addr, int bank);
/* Visible boundaries for a trace's physical ROM mapping; limit is a snapshot
 * of fl->count and also the output capacity. Other-bank aliases never cut code. */
int ff_visible_entries(const FuncList *fl,uint16_t start,int bank,uint16_t *out,int limit);

/* Seed list with vectors + configured extras, then walk reachable code. The
 * blacklist marks promoted-but-not-code addresses to drop. */
void ff_seed_vectors(FuncList *fl);
void ff_discover(const SmsRom *rom, FuncList *fl,
                 const uint16_t *blacklist, int blacklist_count);

/* ---- per-function trace (shared by finder and code generator) ---- */
#include "z80_decoder.h"

typedef struct {
    uint16_t addr;
    Z80Insn  insn;
    uint16_t skip;      /* bytes of data right behind this instruction that the callee steps over (a CALL to an
                         * inline-text routine, ff_set_inline_text): execution goes on at addr + length + skip */
    bool     no_return; /* a CALL that never comes back here (FX_KEEPS on every path): the trace ends */
    bool     table;     /* a CALL to an inline-table routine (ff_set_table_calls): a jump through the table behind it */
} TracedInsn;

typedef struct {
    uint16_t    start;
    TracedInsn *insns;  int insn_count, insn_cap;
    uint16_t   *labels; int label_count, label_cap;   /* internal jump targets */
    bool        truncated;                              /* hit unmapped/illegal */
    const SmsRom *rom; int bank;                        /* set by trace_function (for look-ahead at jump targets) */
    bool        complete;                               /* tracing finished, insns sorted by address */
} TraceResult;

/* ---- routines whose CALL is followed by a text ([functions] inline_text) ----
 * `call PRINT ; db "text",0 ; next instruction`: PRINT reads its return address, prints the bytes up to the
 * 0 and returns behind them (Ultima IV $5510 `ex (sp),hl ; call $5519 ; ex (sp),hl ; ret`). How the data
 * ends is the routine's own rule, so the config names these routines; a plain `jp PRINT` stub counts too. */
void ff_set_inline_text(const uint16_t *addrs, int count);

/* ---- jumps through a table of addresses ([functions] inline_table, hl_table, ix_table) ----
 * Small helpers, often at a RST, that take an index in A:
 *   TC_INLINE  the table stands right behind the CALL: `rst $20 ; dw a0, a1, ...` (Wonder Boy III $0020 reads its return
 *              address, puts the entry in its place and returns). The CALL is a jump: nothing runs behind the table, and
 *              the target's RET goes to the caller of the routine with the CALL.
 *   TC_HL      HL is the table: `ld hl,TBL ; rst $08` (Ys $0008 ... `ld h,(hl) ; ld l,a ; jp (hl)`). The target's RET
 *              comes back behind the CALL, as after every call. `ld hl,TBL ; jp $0008` is the same as a last step, and a
 *              routine that takes the table for another one's use is listed, too (Ys' menus: `ld hl,TBL ; jp $44A3`).
 * and tables that are stored first:
 *   TC_IX      an object keeps the address of its table of states at (ix+d): `ld hl,TBL ; ld (ix+d),l ; ld (ix+d+1),h`,
 *              and one dispatcher for all objects jumps through it (Wonder Boy III: d = $26, dispatcher $6667). Listed
 *              here: d.
 * Discovery reads the table at each such place and registers its targets. The table ends at the index's mask (`and 7`
 * before the CALL), at the first target behind it, at known code or at the next known table; one with no such end is
 * reported and belongs into [jump_tables]. A table listed there keeps the count given there (data right behind it can
 * look like more entries). Some tables are counted from 1 (Ys `ld hl,$01AA ; rst $08`, the table stands at $01AC): a first
 * entry that is no code address is left out, and a table listed from its entry 1 on is taken so.
 * A target in slot 0 / 1 starts with the bank that was mapped in slot 2 at the jump, when that is known there (and
 * [mapper] slot2_bank is set; not for TC_IX, whose jump comes later).
 * SMSREC_TABLE_LOG=1 lists all of them. */
typedef enum { TC_INLINE = 0, TC_HL, TC_IX, TC_KINDS } TableCallKind;
void ff_set_table_calls(TableCallKind kind, const uint16_t *addrs, int count);
void ff_set_table_counts(const uint16_t *addrs, const int *banks, const int *counts, int n);     /* [jump_tables] */

/* The bytes discovery knows to be tables of addresses (its last pass), for the map of a run (SMSREC_MAP). */
int ff_data_range(int i, uint16_t *lo, uint16_t *hi, int *bank);      /* 0 = no more */

/* ---- the usual bank of slot 2 ([mapper] slot2_bank) ----
 * Code in slots 0 / 1 that calls into slot 2 without mapping a bank itself relies on the one its callers have there.
 * A game that keeps one bank mapped for its main program names it (Ultima IV: 2), and a slot-2 target of an unknown
 * bank is taken to be in it: discovery registers it, StackFx looks into it. A wrong guess only makes an unused
 * function: the generated call checks the live bank. -1 = not set (such targets are resolved at run time only). */
void ff_set_slot2_bank(int bank);

/* ---- what a routine does to its caller's stack ----
 * Besides returning normally a routine can
 *   FX_KEEPS   take its own return address off the stack and store it in memory: the CALL does not come
 *              back; the address behind it is jumped to later (Ultima IV $0B19 `pop hl ; ld (ix+2),l ;
 *              ld (ix+3),h ; ret`: a task pauses until the next frame). Also a routine that calls an
 *              FX_TAKES one.
 *   FX_TAKES   come back, but with the return address of the routine that CALLED it taken off the stack
 *              (Ultima IV $0AA5 `pop hl ; ex (sp),hl ; ld (ix+36),l ; ld (ix+37),h ; ret`): SP is 2 higher.
 *   FX_LEAVES  come back with `words` more words on the stack (Ultima IV $07CE pushes the old bank under its
 *              return address, `jp $07DE` pops it again): SP is 2 * words lower.
 * Found by a symbolic walk over the routine's code, both ways at every branch. FX_KEEPS when a path does it
 * (`always`: every path); FX_TAKES / FX_LEAVES only when every path does. */
typedef enum { FX_NONE = 0, FX_KEEPS, FX_TAKES, FX_LEAVES } StackFxKind;
typedef struct { StackFxKind kind; int words; bool always; } StackFx;
/* F at `addr`; `bank` = the ROM bank of its slot (-1 = the slot's reset bank; a slot-2 routine of an unknown
 * bank must not be asked about). */
StackFx ff_stack_fx(const SmsRom *rom, uint16_t addr, int bank);

/* Trace one function body from `start`, following fall-through and intra-
 * function jumps. `entries` (sorted addrs) are treated as external (tail
 * calls / not followed). Caller frees with trace_free(). */
void trace_function(const SmsRom *rom, uint16_t start, int bank,
                    const uint16_t *entries, int entry_count, TraceResult *out);
void trace_free(TraceResult *t);
/* Is `addr` an internal label of this trace (needs a C label emitted)? */
bool trace_is_label(const TraceResult *t, uint16_t addr);

/* The Z80 has no `call (hl)`, so games synthesize it as `ld rr,ret ; push rr ;
 * jp (hl)` - a computed CALL that returns to `ret`. If the instruction at
 * `jp_addr` is such a computed jump and the two preceding instructions form
 * that idiom, return true and set *cont_addr to the pushed return address (the
 * continuation). Used by both the tracer (to follow the continuation) and the
 * code generator (to emit `call_by_address(...); goto L_cont;`). */
bool trace_computed_call(const TraceResult *t, uint16_t jp_addr, uint16_t *cont_addr);
/* Same, also returning the address of the `push` that put the continuation on the stack
 * (callers use it to detect a path-dependent push: a label between push and jp means some
 * paths reach the jp WITHOUT the push, e.g. Golvellius `$3D50 jr z,$3D60` skipping `$3D59 push bc`). */
bool trace_computed_call_push(const TraceResult *t, uint16_t jp_addr, uint16_t *cont_addr, uint16_t *push_addr);

/* Trampoline call: `ld rr,cont ; ... ; jp T` where the code at T begins with `push rr`
 * (a shared trampoline that pushes the caller-supplied continuation, e.g. Phantasy
 * Star's `ld hl,+ ; jp $851C`). Semantically a call to T whose `ret` resumes at cont.
 * Not when T's own straight-line code pops that word again (a saved register: PS LABEL_3A68
 * `push bc ; ... ; pop bc ; djnz ; ret`): then rr holds data and the jp is a tail jump.
 * Returns true and sets *cont_addr. Unlike trace_computed_call nothing is pushed
 * before the jp, so the post-return SP equals the SP at the jp. */
bool trace_trampoline_call(const TraceResult *t, uint16_t jp_addr, uint16_t *cont_addr);

/* Non-repeating block instructions LDI/LDD/INI/IND/OUTI/OUTD (ED A0 A8 A2 AA A3 AB). */
static inline bool z80_is_blockio_single(const Z80Insn *in){
    if (in->prefix!=Z80_PFX_ED) return false;
    switch (in->opcode){ case 0xA0: case 0xA8: case 0xA2: case 0xAA: case 0xA3: case 0xAB: return true; default: return false; }
}

/* `push rr ; ... ; ret`: a plain RET with an unmatched push in its block is a computed JUMP to the
 * pushed address. Returns true for that idiom; *has_cont is set (and *cont_addr valid) when a second
 * pushed `ld rr,nn16` continuation sits below it (a computed call whose target `ret`s to cont). */
bool trace_ret_jump(const TraceResult *t, uint16_t ret_addr, uint16_t *cont_addr, bool *has_cont);
/* The pushed target of such a RET when it is a constant (`ld rr,nn16 ; push rr`); discovery
 * registers it as a function entry. */
bool trace_ret_jump_target(const TraceResult *t, uint16_t ret_addr, uint16_t *tgt_addr);
/* the same for discovery (entries to register): see function_finder.c */
bool trace_ret_jump_target_reg(const TraceResult *t, uint16_t ret_addr, uint16_t *tgt_addr);
/* Address of the `push` of the jump target (to detect a path-dependent push, see code_generator). */
bool trace_ret_jump_push(const TraceResult *t, uint16_t ret_addr, uint16_t *push_addr);

/* jp / jp cc to another function while this function's own constant continuation (pushed in
 * another block) is on the stack: a call whose RET resumes at *cont_addr (stack dataflow). */
bool trace_tail_jump_cont(const TraceResult *t, uint16_t jp_addr, uint16_t *cont_addr);

/* jp to another function with a word this function pushed on top of the stack, not a constant, where the callee is
 * proven to return normally (ff_returns): its RET takes that word, so execution goes on at an address known only at
 * run time. Ultima IV $9685 `ld hl,TABLE ; rst $20 ; push hl ; ... ; jp $54CE` (a shop's routine, after a new line),
 * $393B `ld l,(ix+42) ; ld h,(ix+43) ; push hl ; jp $399C` (a return address an FX_TAKES routine had stored). */
bool trace_pushed_ret_jump(const TraceResult *t, uint16_t jp_addr);
/* Does the routine return normally on every path, and so does every routine it calls? (FX_NONE alone can also mean
 * "not understood".) */
bool ff_returns(const SmsRom *rom, uint16_t addr, int bank);

/* `ld rr,cont ; push rr ; call F` where F drops its own return address (`pop hl ; ret`) so
 * its RET resumes at `cont` (Phantasy Star LABEL_787B). After the call, SP == pre-call SP + 2
 * means exactly that: execution continues at cont in this function. */
bool trace_push_call(const TraceResult *t, uint16_t call_addr, uint16_t *cont_addr);

/* ---- per-slot bank tracking (shared by discovery + codegen) -------------- *
 * Linear (address-order) inference of which ROM bank is mapped into each 16 KB
 * slot, by recognising the `ld a,#n ; ld ($FFFD/$FFFE/$FFFF),a` mapper idiom.
 * The SMS Sega mapper has three switchable slots: $0000-$3FFF ($FFFD),
 * $4000-$7FFF ($FFFE), $8000-$BFFF ($FFFF). Tracking all three (not just
 * slot 2) is required: slot-1 code-banking is real (e.g. bank 3 -> $4000). */
typedef struct {
    int  slot[3];      /* current bank in slots 0/1/2 (valid iff known[slot]) */
    bool known[3];     /* slot bank statically established (else defer targets) */
    int  a_known;      /* statically-known value of register A (0..255), or -1 *
                        * if A's value is not statically determinable here.     */
    int  hl_known;     /* HL as set by an immediately preceding `ld hl,nn`, or -1.
                        * Only used for `ld hl,$FFFx ; ld (hl),n|a` mapper writes. */
} BankState;

void bankstate_init(BankState *bs, uint16_t entry, int entry_bank);
/* Step one instruction (cur), with its address-order predecessor (prev may be
 * NULL): updates a slot bank when cur completes the mapper idiom. */
void bankstate_step(BankState *bs, const TracedInsn *cur, const TracedInsn *prev);
/* Bank that a static target T should be discovered/named under. Writes the
 * funclist bank field (-1 = fixed default mapping) to *out_bank; returns false
 * if T is in RAM or is a slot-2 target with an unknown bank (defer to runtime).
 * For trace_function: the ROM bank for an address in the entry's own slot is
 * the entry bank; other slots use the default reset mapping (slot i = bank i). */
bool bankstate_target(const BankState *bs, uint16_t T, int *out_bank);
/* ff_stack_fx of the CALL `in` in trace t, its target's bank from bs. */
StackFx ff_call_fx(const TraceResult *t, const BankState *bs, const Z80Insn *in);
