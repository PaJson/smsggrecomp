/* Two-stage test of the routines that change their caller's stack (StackFx, function_finder.h), of texts behind a
 * CALL ([functions] inline_text) and of a pushed return address known only at run time. As generator_bank_selftest.c:
 * compiled with SMS_TEST_GENERATE it recompiles a synthetic ROM; without it, it runs the generated C.
 *
 * The program is a tiny task system like Ultima IV's: a loop runs one task, which logs letters, pauses in the middle
 * of its code (its return address is kept and jumped to in the next round), calls a sub-task that pauses too, uses
 * a routine that leaves a word on the stack, and jumps to a routine with an address from a table pushed below it. */
#include <stdint.h>
#include <string.h>
static uint8_t rom_bytes[2*0x4000];
static void put(unsigned at,const void *bytes,size_t n){memcpy(rom_bytes+at,bytes,n);}
#define P(at,...) do{ const uint8_t b_[]={__VA_ARGS__}; put(at,b_,sizeof b_); }while(0)
static void program(void){
    memset(rom_bytes,0xff,sizeof rom_bytes);
    P(0x0000, 0x31,0xf0,0xdf, 0xc3,0x00,0x01);                                  /* ld sp,$DFF0 ; jp $0100 */
    /* 0040 PRINT: ex (sp),hl ; call $0048 ; ex (sp),hl ; ret      0048: ld a,(hl) ; inc hl ; or a ; ret z ; call LOG ; jr */
    P(0x0040, 0xe3, 0xcd,0x48,0x00, 0xe3, 0xc9);
    P(0x0048, 0x7e, 0x23, 0xb7, 0xc8, 0xcd,0x60,0x00, 0x18,0xf7);
    P(0x0054, 0xc3,0x40,0x00);                                                  /* a jump-vector stub: jp PRINT */
    /* 0060 LOG: push hl ; ld hl,($C000) ; ld (hl),a ; inc hl ; ld ($C000),hl ; pop hl ; ret */
    P(0x0060, 0xe5, 0x2a,0x00,0xc0, 0x77, 0x23, 0x22,0x00,0xc0, 0xe1, 0xc9);
    /* 0070 PAUSE (FX_KEEPS): ld (ix+4),a ; pop hl ; ld (ix+0),l ; ld (ix+1),h ; ret */
    P(0x0070, 0xdd,0x77,0x04, 0xe1, 0xdd,0x75,0x00, 0xdd,0x74,0x01, 0xc9);
    /* 0080 ENTER (FX_TAKES): pop hl ; ex (sp),hl ; ld (ix+2),l ; ld (ix+3),h ; ret     0090 LEAVE: hl = those ; jp (hl) */
    P(0x0080, 0xe1, 0xe3, 0xdd,0x75,0x02, 0xdd,0x74,0x03, 0xc9);
    P(0x0090, 0xdd,0x6e,0x02, 0xdd,0x66,0x03, 0xe9);
    P(0x00a0, 0xe3, 0xe5, 0xc9);                                                /* KEEP_HL (FX_LEAVES): ex (sp),hl ; push hl ; ret */
    /* 0100: ld hl,$C100 ; ld ($C000),hl ; ld ix,$C010 ; ld hl,$0200 ; ld (ix+0),l ; ld (ix+1),h ; ld b,5 */
    P(0x0100, 0x21,0x00,0xc1, 0x22,0x00,0xc0, 0xdd,0x21,0x10,0xc0, 0x21,0x00,0x02, 0xdd,0x75,0x00, 0xdd,0x74,0x01, 0x06,0x05);
    /* 0115: push bc ; call $0130 ; pop bc ; ld a,'.' ; call LOG ; djnz $0115 ; jp $0340 */
    P(0x0115, 0xc5, 0xcd,0x30,0x01, 0xc1, 0x3e,'.', 0xcd,0x60,0x00, 0x10,0xf4, 0xc3,0x40,0x03);
    P(0x0130, 0xdd,0x6e,0x00, 0xdd,0x66,0x01, 0xe9);                            /* run the task: jp (its address) */
    /* 0200 the task */
    P(0x0200, 0xcd,0x40,0x00, 'A',0, 0xcd,0x70,0x00);                           /* print "A" ; pause */
    P(0x0208, 0xcd,0x54,0x00, 'B','b',0, 0xcd,0x40,0x02);                       /* print "Bb" (stub) ; call SUB */
    P(0x0211, 0xcd,0x40,0x00, 'E',0, 0xcd,0x80,0x02, 0xcd,0xc0,0x02);           /* print "E" ; call $0280 ; call $02C0 */
    P(0x021c, 0x3e,1, 0xcd,0x70,0x00, 0x18,0xf9);                               /* pause for good: jr $021C */
    /* 0240 SUB: call ENTER ; print "C" ; pause ; print "D" ; jp LEAVE (back behind `call SUB`) */
    P(0x0240, 0xcd,0x80,0x00, 0xcd,0x40,0x00,'C',0, 0xcd,0x70,0x00, 0xcd,0x40,0x00,'D',0, 0xc3,0x90,0x00);
    /* 0280: ld hl,$1200 ; call KEEP_HL ; ld a,'F' ; call LOG ; pop hl ; ld a,h ; add a,$35 ; jp LOG  (logs F, G) */
    P(0x0280, 0x21,0x00,0x12, 0xcd,0xa0,0x00, 0x3e,'F', 0xcd,0x60,0x00, 0xe1, 0x7c, 0xc6,0x35, 0xc3,0x60,0x00);
    /* 02C0: ld hl,$02E0 ; ld e,(hl) ; inc hl ; ld d,(hl) ; push de ; ld a,'H' ; jp LOG   (LOG returns to the table's $0300) */
    P(0x02c0, 0x21,0xe0,0x02, 0x5e, 0x23, 0x56, 0xd5, 0x3e,'H', 0xc3,0x60,0x00);
    P(0x02e0, 0x00,0x03);
    P(0x0300, 0x3e,'I', 0xc3,0x60,0x00);                                        /* ld a,'I' ; jp LOG */
    P(0x0340, 0x31,0xf0,0xdf, 0xcd,0x40,0x00, 'E','N','D',0, 0xc9);             /* ld sp,$DFF0 ; print "END" ; ret */
}
#ifdef SMS_TEST_GENERATE
#include "code_generator.h"
#include <stdio.h>
static int fails;
static void want(int ok,const char *what){ if(!ok){printf("FAIL %s\n",what);fails++;} }
int main(int argc,char **argv){
    if(argc!=2)return 2;
    program();
    SmsRom rom={0};rom.data=rom_bytes;rom.size=sizeof rom_bytes;rom.num_banks=2;rom.mapper=SMS_MAPPER_SEGA;
    const uint16_t print[]={0x0040};ff_set_inline_text(print,1);
    StackFx k=ff_stack_fx(&rom,0x0070,-1),t=ff_stack_fx(&rom,0x0080,-1),l=ff_stack_fx(&rom,0x00a0,-1),s=ff_stack_fx(&rom,0x0240,-1);
    want(k.kind==FX_KEEPS && k.always,"PAUSE keeps its return address");
    want(t.kind==FX_TAKES && t.words==1,"ENTER takes its caller's return address");
    want(l.kind==FX_LEAVES && l.words==1,"KEEP_HL leaves one word");
    want(s.kind==FX_KEEPS && s.always,"a routine that calls ENTER keeps its return address");
    want(ff_stack_fx(&rom,0x0060,-1).kind==FX_NONE && ff_returns(&rom,0x0060,-1),"LOG returns normally");
    want(ff_stack_fx(&rom,0x0280,-1).kind==FX_NONE && ff_returns(&rom,0x0280,-1),"$0280 takes its extra word back");
    FuncList fl;funclist_init(&fl);
    funclist_add(&fl,0x0000,-1,NULL,FUNC_SRC_VECTOR,true);
    funclist_add(&fl,0x0200,-1,NULL,FUNC_SRC_CONFIG,true);      /* the task's start, stored through HL */
    funclist_add(&fl,0x0300,-1,NULL,FUNC_SRC_CONFIG,true);      /* the table's entry */
    funclist_add(&fl,0x0340,-1,NULL,FUNC_SRC_CONFIG,true);      /* loads SP: must call sms_sp_reset */
    ff_discover(&rom,&fl,NULL,0);
    /* the addresses behind the pauses and behind `call SUB` are functions; no text byte is */
    want(funclist_find(&fl,0x0208,-1)>=0 && funclist_find(&fl,0x0211,-1)>=0 && funclist_find(&fl,0x024b,-1)>=0,"entries behind kept calls");
    want(funclist_find(&fl,0x0203,-1)<0 && funclist_find(&fl,0x020b,-1)<0,"a text is no code");
    GameConfig cfg={0};strcpy(cfg.output_prefix,"stackfx");
    cg_emit(&rom,&fl,&cfg,argv[1]);funclist_free(&fl);
    if(fails)return 1;
    puts("stack effects found");return 0;
}
#else
#include "sms_runtime.h"
#include <stdio.h>
#include <stdlib.h>
Z80State g_z80;
uint64_t g_sync_deadline=UINT64_MAX,g_frame_ic,g_diff_icount;
int g_diff_freeze,g_diff_active;
uint16_t g_enter_ring[SMS_ENTER_RING_SIZE],g_dbg_pc;
uint32_t g_enter_pos;
static uint8_t ram[0x2000];
static int resets;
int sms_slot_bank(uint16_t address){return address>>14;}
uint8_t sms_read8(uint16_t a){return a<0x8000?rom_bytes[a]:a>=0xc000?ram[a&0x1fff]:0xff;}
void sms_write8(uint16_t a,uint8_t v){if(a>=0xc000)ram[a&0x1fff]=v;}
void sms_dispatch_miss(uint16_t address){fprintf(stderr,"miss at 0x%04X\n",address);exit(1);}
void sms_diff_enter(uint16_t address){(void)address;abort();}
void sms_diff_abort(void){abort();}
void sms_sync(void){abort();}
void sms_call_unbalanced(uint16_t at){fprintf(stderr,"call at 0x%04X returned unbalanced\n",at);exit(1);}
void sms_sp_reset(uint16_t addr){if(addr!=0x0340)exit(1);resets++;}
int main(void){
    static const char expected[]="A.BbC.DEFGHI...END";
    program();
    call_by_address(0x0000);
    ram[0x1fff]=0;
    if(strcmp((char*)ram+0x100,expected)||g_z80.sp!=0xdff2||resets!=1){
        fprintf(stderr,"log \"%.40s\" (expected \"%s\"), sp %04X, %d stack resets\n",(char*)ram+0x100,expected,g_z80.sp,resets);return 1;
    }
    printf("paused tasks, texts behind a CALL and moved return addresses run as on the Z80 (%s)\n",expected);return 0;
}
#endif
