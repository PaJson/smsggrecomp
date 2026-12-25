/* Two-stage test of jumps through tables of addresses ([functions] inline_table, hl_table, ix_table) and of
 * bank-switch helpers that keep A on the stack or put an old bank back. As stack_effects_selftest.c: compiled with
 * SMS_TEST_GENERATE it recompiles a synthetic ROM (4 banks); without it, it runs the generated C.
 *
 * The program logs letters: through the table behind `rst $20` (Wonder Boy III), through `ld hl,TBL ; rst $08` (Ys),
 * through an object's table of states stored at (ix+$26), also when HL is loaded before a jump to the storing code,
 * through a table whose length only the config knows, with `jp $0008` as a last step, through a routine that takes the
 * table for $0008, and to a step that calls the bank its table's place has mapped. */
#include <stdint.h>
#include <string.h>
static uint8_t rom_bytes[4*0x4000];
static void put(unsigned at,const void *bytes,size_t n){memcpy(rom_bytes+at,bytes,n);}
#define P(at,...) do{ const uint8_t b_[]={__VA_ARGS__}; put(at,b_,sizeof b_); }while(0)
static void letter(unsigned at,char c){ P(at, 0x3e,(uint8_t)c, 0xc3,0x60,0x00); }       /* ld a,c ; jp LOG */
static void program(void){
    memset(rom_bytes,0xff,sizeof rom_bytes);
    P(0x0000, 0xc3,0x00,0x01);
    P(0x0008, 0x87, 0x85, 0x6f, 0x7e, 0x23, 0x66, 0x6f, 0xe9);                  /* HL = table: add a,a ; add a,l ; ld l,a ; .. jp (hl) */
    P(0x0010, 0x5f, 0x16,0x00, 0x19, 0x19, 0x5e, 0x23, 0x56, 0xeb, 0xc9);       /* hl = word A of the table at hl */
    P(0x0020, 0xe3, 0xd5, 0xcd,0x10,0x00, 0xd1, 0xe3, 0xc9);                    /* the table behind the RST: ex (sp),hl ; .. ; ex (sp),hl ; ret */
    P(0x0060, 0xe5, 0x2a,0x00,0xc0, 0x77, 0x23, 0x22,0x00,0xc0, 0xe1, 0xc9);    /* LOG */
    /* MAP3 = $0070: push hl ; push af ; ld a,($DFFF) ; ld ($C020),a ; pop af ; ld ($FFFF),a ; pop hl ; ret */
    P(0x0070, 0xe5, 0xf5, 0x3a,0xff,0xdf, 0x32,0x20,0xc0, 0xf1, 0x32,0xff,0xff, 0xe1, 0xc9);
    /* OLD = $0080: ld a,($C020) ; ld ($FFFF),a ; ret */
    P(0x0080, 0x3a,0x20,0xc0, 0x32,0xff,0xff, 0xc9);
    /* 0100: ld sp,$DFF0 ; ld hl,$C100 ; ld ($C000),hl ; xor a ; call $0200 ; ld a,2 ; call $0200 */
    P(0x0100, 0x31,0xf0,0xdf, 0x21,0x00,0xc1, 0x22,0x00,0xc0, 0xaf, 0xcd,0x00,0x02, 0x3e,2, 0xcd,0x00,0x02);
    /* 0112: ld a,1 ; ld hl,$0280 ; rst $08 ; ld a,'.' ; call LOG */
    P(0x0112, 0x3e,1, 0x21,0x80,0x02, 0xcf, 0x3e,'.', 0xcd,0x60,0x00);
    /* 011D: ld ix,$C040 ; call $0300 ; call $0340 ; call $0320 ; call $0340 ; call $0330 ; call $0340 */
    P(0x011d, 0xdd,0x21,0x40,0xc0, 0xcd,0x00,0x03, 0xcd,0x40,0x03, 0xcd,0x20,0x03, 0xcd,0x40,0x03, 0xcd,0x30,0x03, 0xcd,0x40,0x03);
    /* 0133: ld a,3 ; call MAP3 ; call $8000 ; call OLD ; call $8000 ; jp $01F0 */
    P(0x0133, 0x3e,3, 0xcd,0x70,0x00, 0xcd,0x00,0x80, 0xcd,0x80,0x00, 0xcd,0x00,0x80, 0xc3,0xe0,0x01);
    /* 01E0: call $0390 ; call $03D0 ; call $0410 ; ld a,2 ; ld ($FFFF),a ; '!' */
    P(0x01e0, 0xcd,0x90,0x03, 0xcd,0xd0,0x03, 0xcd,0x10,0x04, 0x3e,2, 0x32,0xff,0xff, 0x18,0x00);
    P(0x01f0, 0x3e,'!', 0xcd,0x60,0x00, 0xc9);
    /* 0200: and 3 ; rst $20 ; four entries ; then code nobody reaches but by a jump: $020A */
    P(0x0200, 0xe6,3, 0xe7, 0x20,0x02, 0x30,0x02, 0x40,0x02, 0x40,0x02, 0xc9);
    letter(0x0220,'A'); letter(0x0230,'B'); letter(0x0240,'C');
    P(0x0280, 0x90,0x02, 0xa0,0x02);                                            /* the table for rst $08, ends at its first target */
    letter(0x0290,'D'); letter(0x02a0,'E');
    /* 0300: ld hl,$0310 ; ld (ix+1),7 ; STORE = $0307: ld (ix+$26),l ; ld (ix+$27),h ; ret     the table $0310: 1 entry, then numbers */
    P(0x0300, 0x21,0x10,0x03, 0xdd,0x36,0x01,0x07, 0xdd,0x75,0x26, 0xdd,0x74,0x27, 0xc9);
    P(0x0310, 0x60,0x03, 0x70,0x07, 0x72,0x07, 0x74,0x07);
    P(0x0320, 0x21,0x26,0x03, 0x18,0xe2, 0xff, 0x70,0x03, 0x70,0x03);           /* ld hl,$0326 ; jr STORE     the table $0326 */
    P(0x0330, 0x21,0x36,0x03, 0xc3,0x07,0x03, 0x80,0x03);                       /* ld hl,$0336 ; jp STORE     the table $0336 */
    /* 0340: the dispatcher: ld l,(ix+$26) ; ld h,(ix+$27) ; ld e,(hl) ; inc hl ; ld d,(hl) ; ex de,hl ; jp (hl) */
    P(0x0340, 0xdd,0x6e,0x26, 0xdd,0x66,0x27, 0x5e, 0x23, 0x56, 0xeb, 0xe9);
    letter(0x0360,'F'); letter(0x0370,'G'); letter(0x0380,'H');
    /* 0390: ld a,1 ; ld hl,$03A0 ; jp $0008     the table $03A0 */
    P(0x0390, 0x3e,1, 0x21,0xa0,0x03, 0xc3,0x08,0x00);
    P(0x03a0, 0xb0,0x03, 0xc0,0x03);
    letter(0x03b0,'I'); letter(0x03c0,'J');
    /* 03D0: ld hl,$03E0 ; jp $0090     the table $03E0; $0090: push hl ; xor a ; pop hl ; jp $0008 */
    P(0x03d0, 0x21,0xe0,0x03, 0xc3,0x90,0x00);
    P(0x03e0, 0xf0,0x03, 0x00,0x04);
    letter(0x03f0,'K'); letter(0x0400,'L');
    P(0x0090, 0xe5, 0xaf, 0xe1, 0xc3,0x08,0x00);
    /* 0410: ld a,3 ; ld ($FFFF),a ; ld a,1 ; ld hl,$0420 ; rst $08 ; ret     the table $0420; its second step: call $8010 ; ret */
    P(0x0410, 0x3e,3, 0x32,0xff,0xff, 0x3e,1, 0x21,0x20,0x04, 0xcf, 0xc9);
    P(0x0420, 0x30,0x04, 0x40,0x04);
    letter(0x0430,'M'); P(0x0440, 0xcd,0x10,0x80, 0xc9);
    P(3*0x4000+0x10, 0x3e,'N', 0xcd,0x60,0x00, 0xc9);                           /* $8010 is code in bank 3 only */
    P(2*0x4000, 0x3e,'2', 0xcd,0x60,0x00, 0xc9);                                /* $8000 in bank 2 and bank 3 */
    P(3*0x4000, 0x3e,'3', 0xcd,0x60,0x00, 0xc9);
}
#ifdef SMS_TEST_GENERATE
#include "code_generator.h"
#include <stdio.h>
static int fails;
static void want(int ok,const char *what){ if(!ok){printf("FAIL %s\n",what);fails++;} }
int main(int argc,char **argv){
    if(argc!=2)return 2;
    program();
    SmsRom rom={0};rom.data=rom_bytes;rom.size=sizeof rom_bytes;rom.num_banks=4;rom.mapper=SMS_MAPPER_SEGA;
    const uint16_t in[]={0x0020},hl[]={0x0008,0x0090},ix[]={0x26},ta[]={0x0310};const int tb[]={-1},tc[]={1};
    ff_set_table_calls(TC_INLINE,in,1);ff_set_table_calls(TC_HL,hl,2);ff_set_table_calls(TC_IX,ix,1);ff_set_table_counts(ta,tb,tc,1);
    ff_set_slot2_bank(2);
    FuncList fl;funclist_init(&fl);
    funclist_add(&fl,0x0000,-1,NULL,FUNC_SRC_VECTOR,true);
    ff_discover(&rom,&fl,NULL,0);
    want(funclist_find(&fl,0x0220,-1)>=0 && funclist_find(&fl,0x0230,-1)>=0 && funclist_find(&fl,0x0240,-1)>=0,"the table behind the RST");
    want(funclist_find(&fl,0x0290,-1)>=0 && funclist_find(&fl,0x02a0,-1)>=0,"the table in HL");
    want(funclist_find(&fl,0x0360,-1)>=0 && funclist_find(&fl,0x0370,-1)>=0 && funclist_find(&fl,0x0380,-1)>=0,"the tables at (ix+d)");
    want(funclist_find(&fl,0x0770,-1)<0,"the given length is kept");
    want(funclist_find(&fl,0x03b0,-1)>=0 && funclist_find(&fl,0x03c0,-1)>=0,"the table before a jump to the helper");
    want(funclist_find(&fl,0x03f0,-1)>=0 && funclist_find(&fl,0x0400,-1)>=0,"the table given to a routine that hands it on");
    want(funclist_find(&fl,0x8010,3)>=0 && funclist_find(&fl,0x8010,-1)<0,"a step starts with the bank of its table's place");
    want(funclist_find(&fl,0x8000,3)>=0 && funclist_find(&fl,0x8000,-1)>=0,"both banks of $8000 (the helper keeps A on the stack; the old bank is back after $0080)");
    int tables=0; uint16_t lo,hi; int b; while(ff_data_range(tables,&lo,&hi,&b))tables++;
    want(tables==8,"eight tables are data");
    GameConfig cfg={0};strcpy(cfg.output_prefix,"tables");
    cg_emit(&rom,&fl,&cfg,argv[1]);funclist_free(&fl);
    if(fails)return 1;
    puts("tables of addresses found");return 0;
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
static int slot2=2;
int sms_slot_bank(uint16_t address){return address>=0x8000&&address<0xc000?slot2:address>>14;}
uint8_t sms_read8(uint16_t a){return a<0x8000?rom_bytes[a]:a<0xc000?rom_bytes[slot2*0x4000+(a&0x3fff)]:ram[a&0x1fff];}
void sms_write8(uint16_t a,uint8_t v){if(a>=0xc000){ram[a&0x1fff]=v;if(a==0xffff)slot2=v&3;}}
void sms_dispatch_miss(uint16_t address){fprintf(stderr,"miss at 0x%04X\n",address);exit(1);}
void sms_diff_enter(uint16_t address){(void)address;abort();}
void sms_diff_abort(void){abort();}
void sms_sync(void){abort();}
void sms_call_unbalanced(uint16_t at){fprintf(stderr,"call at 0x%04X returned unbalanced\n",at);exit(1);}
void sms_sp_reset(uint16_t addr){(void)addr;}
int main(void){
    static const char expected[]="ACE.FGH32JKN!";
    program();
    ram[0x1fff]=2;
    g_z80.sp=0xdff0;
    call_by_address(0x0000);
    if(strcmp((char*)ram+0x100,expected)){
        fprintf(stderr,"log \"%.40s\" (expected \"%s\")\n",(char*)ram+0x100,expected);return 1;
    }
    printf("jumps through tables run as on the Z80 (%s)\n",expected);return 0;
}
#endif
