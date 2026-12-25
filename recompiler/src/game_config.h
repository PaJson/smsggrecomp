/*
 * game_config.h — parsed game.toml for the SMS/GG recompiler.
 * Schema: [game] output_prefix/platform/rom/crc32, [ram_layout] (optional
 * addresses), [mapper] kind, [functions] extra[]/blacklist[].
 */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "rom_parser.h"

#define GC_MAX_FUNCS 8192
#define GC_MAX_JT    256      /* [jump_tables] entries (more = a load error) */
#define GC_MAX_IH    128      /* [insn_hooks] entries (more = a load error) */
#define GC_MAX_ITEXT 32       /* [functions] inline_text entries (more = a load error) */
#define GC_MAX_TCALL 16       /* [functions] inline_table / hl_table / ix_table entries, each (more = a load error) */
#define GC_ADDR_UNSET 0xFFFFFFFFu
/* The generated function bodies are split into this many files, <prefix>_full_00.c .. _15.c, so a build
 * compiles them at the same time. Everything that builds them lists the same files: cmake/SmsGame.cmake
 * (SMSGG_FULL_PARTS) and a front end's own release build. */
#define SMS_FULL_PARTS 16

typedef struct {
    char        output_prefix[64];
    char        display_name[96];   /* optional [game].display_name (window title); empty -> output_prefix */
    char        rom_path[260];      /* as written in game.toml (relative) */
    SmsPlatform platform;
    bool        have_crc;
    uint32_t    crc32;
    char        mapper_kind[16];
    int         slot2_bank;         /* [mapper] slot2_bank: the bank code in slots 0 / 1 expects in slot 2 where it
                                       does not map one itself (-1 = not known) */
    int         crc_mask_bank;      /* [game] crc_mask_bank: a 16 KB bank the ROM check ignores (-1 = none) */
    bool        fm_unit;            /* [sound] fm_unit: FM unit attached at power-on (the ROM drives it via $F2) */
    bool        export_region;      /* [game] region = "export": a console sold outside Japan (game_spec.h) */
    int         full_parts;         /* function bodies in this many files (game_config_load: SMS_FULL_PARTS);
                                       0 or 1 = one <prefix>_full.c (configs made by hand, e.g. the self-tests).
                                       Not a game.toml key: the build scripts list a fixed set of files. */

    /* [hooks] - names of per-game C functions (defined in the game dir) wired into
     * g_game_spec: `void f(void)` for on_post_reset, `void f(uint64_t frame)` for
     * on_frame_pre/on_frame_post. Empty = not set. */
    char        hook_on_post_reset[64];
    char        hook_on_frame_pre[64];
    char        hook_on_frame_post[64];

    /* [ram_layout] — GC_ADDR_UNSET if absent */
    uint32_t    game_mode_addr;
    uint32_t    vblank_count_addr;
    uint32_t    player_object_addr;

    uint16_t    extra[GC_MAX_FUNCS];     int extra_count;
    uint16_t    banked[GC_MAX_FUNCS];    int banked_count;   /* flattened (addr,bank) pairs: [functions] banked = [0x67E6, 29, ...] */
    uint16_t    blacklist[GC_MAX_FUNCS]; int blacklist_count;
    uint16_t    inline_text[GC_MAX_ITEXT]; int inline_text_count;   /* [functions] inline_text = [0x5510]: routines
                                         that print the 0-ended text right behind their CALL and return behind it */
    uint16_t    table_call[3][GC_MAX_TCALL]; int table_call_count[3];   /* [functions] inline_table / hl_table / ix_table:
                                         jumps through a table behind a CALL / at HL / stored at (ix+d) (TableCallKind, function_finder.h) */

    /* [jump_tables] - computed-jump targets the static finder can't resolve:
     * an array of 16-bit LE pointer tables read straight from ROM. Parallel
     * arrays addr/bank/count (bank = the bank mapped into the table's slot, and
     * the bank its targets run under; -1 = fixed). */
    uint16_t    jt_addr[GC_MAX_JT];
    int         jt_bank[GC_MAX_JT];
    int         jt_count[GC_MAX_JT];
    int         jt_page[GC_MAX_JT];      /* -1 = 16-bit pointer table; else byte table, target = (page<<8)|byte */
    int         jt_n;

    /* [insn_hooks] - per-game C hooks at single instructions (the recompiled equivalent of a ROM
     * patch trampoline): parallel arrays addr / func / resume (/ bank, -1 = any). When execution
     * reaches `addr`, `int func(void)` runs first; if it returns nonzero, execution continues at
     * `resume` (the original instructions in between are skipped), else the original instruction
     * runs. The hook reads/writes the Z80 state (g_z80) and memory itself. */
    uint16_t    ih_addr[GC_MAX_IH];
    uint16_t    ih_resume[GC_MAX_IH];
    int         ih_bank[GC_MAX_IH];
    char        ih_func[GC_MAX_IH][64];
    int         ih_n;
} GameConfig;

/* Load + validate. Returns false (with a message on stderr) on hard errors
 * (missing file, missing output_prefix/rom). */
bool game_config_load(const char *path, GameConfig *out);
