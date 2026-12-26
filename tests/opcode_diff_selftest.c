/* Every Z80 instruction (but HALT, EI, DI), run by the recompiler's C code and by the reference interpreter
 * (superzazu) from the same random state: registers, all eight flags, memory, ports, R and the clock must agree, and
 * where a jump, CALL or RET ends up (all targets begin with a HALT).
 * Two stages like stack_effects_selftest.c: compiled with SMS_TEST_GENERATE it writes one small routine per
 * instruction (the instruction, HALT: a RET would take what a PUSH leaves) into a synthetic ROM and recompiles them; without it, it runs the generated C.
 * Found when it was written (2026-12-26): LD A,I / LD A,R left bits 3 and 5 of F alone in the interpreter. */
#include <stdint.h>
#include <string.h>
#define STEP 8
#define FIRST 0x0100
static uint8_t rom_bytes[4*0x4000];
static int ncases;
static struct { uint8_t len, jump, byte[4]; } cases[2048];
#define SUB 0x0080                                              /* what is called; also where JP (HL), (IX), (IY) go */
static void add(int len,int a,int b,int c,int d){
    uint8_t *p=rom_bytes+FIRST+STEP*ncases;
    cases[ncases].len=(uint8_t)len;
    cases[ncases].byte[0]=p[0]=(uint8_t)a;cases[ncases].byte[1]=p[1]=(uint8_t)b;
    cases[ncases].byte[2]=p[2]=(uint8_t)c;cases[ncases].byte[3]=p[3]=(uint8_t)d;
    p[len]=p[len+1]=0x76;p[len+2]=0xc9;ncases++;
}
static void jump(int len,int a,int b,int c){ cases[ncases].jump=1;add(len,a,b,c,0); }
static int jumps(int op){                                       /* and HALT, EI, DI, the prefixes */
    if(op==0x10||op==0x18||op==0x20||op==0x28||op==0x30||op==0x38||op==0x76||op==0xc3||op==0xc9||op==0xcd||op==0xe9)return 1;
    if(op==0xcb||op==0xdd||op==0xed||op==0xfd||op==0xf3||op==0xfb)return 1;
    return op>=0xc0&&((op&7)==0||(op&7)==2||(op&7)==4||(op&7)==7);
}
static int length(int op){                                      /* of an unprefixed instruction */
    if((op&0xcf)==1||op==0x22||op==0x2a||op==0x32||op==0x3a)return 3;
    if((op<0x40&&(op&7)==6)||(op>=0xc0&&(op&7)==6)||op==0xd3||op==0xdb)return 2;
    return 1;
}
static int uses_hl(int op){                                     /* the ones a DD / FD prefix changes */
    if(op==0x09||op==0x19||op==0x29||op==0x39||op==0x21||op==0x22||op==0x2a||op==0x23||op==0x2b)return 1;
    if(op>=0x24&&op<=0x26)return 1;
    if(op>=0x2c&&op<=0x2e)return 1;
    if(op>=0x34&&op<=0x36)return 1;
    if(op>=0x40&&op<0xc0)return (op&7)>=4&&(op&7)<=6?1:op<0x80&&(op>>3&7)>=4&&(op>>3&7)<=6;
    return op==0xe1||op==0xe3||op==0xe5||op==0xf9;
}
static void program(void){
    memset(rom_bytes,0xc9,sizeof rom_bytes);
    for(int a=0;a<=SUB;a+=8)rom_bytes[a]=0x76;                  /* RST targets, SUB: HALT ; RET */
    for(int op=0x10;op<=0x38;op+=8)jump(2,op,1,0);              /* DJNZ, JR: over the first HALT behind them */
    for(int cc=0;cc<9;cc++){                                    /* 8 conditions, then always */
        const int over=FIRST+STEP*ncases+4;
        jump(3,cc==8?0xc3:0xc2|cc<<3,over&255,over>>8);
        jump(3,cc==8?0xcd:0xc4|cc<<3,SUB,0);
        jump(1,cc==8?0xc9:0xc0|cc<<3,0,0);
        if(cc<8)jump(1,0xc7|cc<<3,0,0);
    }
    jump(1,0xe9,0,0);jump(2,0xdd,0xe9,0);jump(2,0xfd,0xe9,0);jump(2,0xed,0x45,0);jump(2,0xed,0x4d,0);
    for(int k=0;k<2;k++)for(int op=0;op<256;op++)if(!jumps(op)){ /* twice: two different operands */
        if(k&&length(op)==1)continue;
        add(length(op),op,k?0x9e:0x35,k?0xc3:0xd1,0);
    }
    for(int op=0;op<256;op++)add(2,0xcb,op,0,0);
    for(int op=0x40;op<0x80;op++){                              /* ED: without RETN / RETI and the undefined ones */
        if((op&7)==5||op==0x77||op==0x7f)continue;
        if((op&7)==3)add(4,0xed,op,0x35,0xd1);else add(2,0xed,op,0,0);
    }
    for(int op=0xa0;op<0xc0;op++)if((op&7)<4)add(2,0xed,op,0,0);
    for(int p=0xdd;p<=0xfd;p+=0x20){
        for(int op=0;op<256;op++)if(uses_hl(op)&&op!=0x76){
            int mem=op==0x34||op==0x35||op==0x36||(op>=0x40&&op<0xc0&&((op&7)==6||(op>=0x70&&op<0x78)));
            if(op==0x36){add(4,p,op,0x85,0x5a);add(4,p,op,0x12,0xa5);}
            else if(mem){add(3,p,op,0x85,0);add(3,p,op,0x12,0);}
            else add(1+length(op),p,op,0x35,0xd1);
        }
        for(int op=0;op<256;op++)add(4,p,0xcb,op&1?0x85:0x12,op);
    }
}
#ifdef SMS_TEST_GENERATE
#include "code_generator.h"
#include <stdio.h>
int main(int argc,char **argv){
    if(argc!=2)return 2;
    program();
    SmsRom rom={0};rom.data=rom_bytes;rom.size=sizeof rom_bytes;rom.num_banks=4;rom.mapper=SMS_MAPPER_SEGA;
    FuncList fl;funclist_init(&fl);
    for(int i=0;i<ncases;i++)funclist_add(&fl,(uint16_t)(FIRST+STEP*i),-1,NULL,FUNC_SRC_CONFIG,true);
    ff_discover(&rom,&fl,NULL,0);
    GameConfig cfg={0};strcpy(cfg.output_prefix,"opcodes");
    cg_emit(&rom,&fl,&cfg,argv[1]);funclist_free(&fl);
    printf("%d instructions recompiled\n",ncases);return 0;
}
#else
#include "sms_runtime.h"
#include "z80_ops.h"
#include "external/superzazu/z80.h"
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
Z80State g_z80;
uint64_t g_sync_deadline=UINT64_MAX,g_frame_ic,g_diff_icount;
int g_diff_freeze,g_diff_active;
uint16_t g_enter_ring[SMS_ENTER_RING_SIZE],g_dbg_pc;
uint32_t g_enter_pos;
static uint8_t mem[2][0x10000]; static unsigned out[2][64]; static int nout[2];          /* 0 recompiled, 1 interpreter */
static unsigned seed=1;
static unsigned rnd(void){seed^=seed<<13;seed^=seed>>17;seed^=seed<<5;return seed;}
int sms_slot_bank(uint16_t a){return a>>14;}
uint8_t sms_read8(uint16_t a){return mem[0][a];}
void sms_write8(uint16_t a,uint8_t v){mem[0][a]=v;}
uint8_t sms_io_in(uint8_t p){return (uint8_t)(p*0x9d+0x35);}
static void put(int k,uint8_t p,uint8_t v){if(nout[k]<64)out[k][nout[k]]=p<<8|v;nout[k]++;}
void sms_io_out(uint8_t p,uint8_t v){put(0,p,v);}
uint8_t sms_test_r(uint8_t r){return r;}
uint8_t sms_test_bit_hl(uint8_t wz,uint8_t h){(void)wz;return h;}   /* BIT n,(HL): the generated code takes H (runner/glue.c) */
void sms_dispatch_miss(uint16_t a){fprintf(stderr,"miss at 0x%04X\n",a);exit(1);}
void sms_diff_enter(uint16_t a){(void)a;abort();}
void sms_diff_abort(void){abort();}
void sms_sync(void){abort();}
static jmp_buf done;
void sms_halt(void){longjmp(done,1);}                           /* g_dbg_pc = where */
void sms_call_unbalanced(uint16_t a){fprintf(stderr,"unbalanced at 0x%04X\n",a);exit(1);}
void sms_sp_reset(uint16_t a){(void)a;}
static uint8_t rd(void *u,uint16_t a){(void)u;return mem[1][a];}
static void wr(void *u,uint16_t a,uint8_t v){(void)u;mem[1][a]=v;}
static uint8_t in(z80 *z,uint8_t p){(void)z;return sms_io_in(p);}
static void ou(z80 *z,uint8_t p,uint8_t v){(void)z;put(1,p,v);}
static unsigned flags(const z80 *z){return z->sf<<7|z->zf<<6|z->yf<<5|z->hf<<4|z->xf<<3|z->pf<<2|z->nf<<1|z->cf;}
static int bad;
static void eq(int i,const char *what,unsigned rec,unsigned ref){
    static int last=-1,shown; if(rec==ref)return;
    if(i!=last){last=i;bad++;shown=0;} if(shown++>5||bad>40)return;
    fprintf(stderr,"%02X %02X %02X %02X: %s recompiled %04X, interpreter %04X\n",cases[i].byte[0],cases[i].byte[1],cases[i].byte[2],cases[i].byte[3],what,rec,ref);
}
int main(void){
    enum { RUNS=200 }; long runs=0;
    program();
    for(int i=0;i<ncases;i++)for(int run=0;run<RUNS;run++){
        const uint16_t at=(uint16_t)(FIRST+STEP*i); Z80State *s=&g_z80; z80 z;
        if(run%16==0)for(unsigned a=0;a<0x10000;a+=2){unsigned v=rnd();mem[0][a]=(uint8_t)v;mem[0][a+1]=(uint8_t)(v>>8);}
        memcpy(mem[0]+at,rom_bytes+at,STEP);memcpy(mem[1],mem[0],sizeof mem[0]);
        z80_init(&z);z.read_byte=rd;z.write_byte=wr;z.port_in=in;z.port_out=ou;
        const uint8_t *b=cases[i].byte; const int block=b[0]==0xed&&b[1]>=0xb0;       /* the repeating ones: a few rounds */
        z.a=(uint8_t)rnd();z.b=(uint8_t)(rnd()>>3);z.c=(uint8_t)(rnd()>>5);z.d=(uint8_t)rnd();z.e=(uint8_t)rnd();z.h=(uint8_t)rnd();z.l=(uint8_t)(rnd()>>2);
        if(run<16){z.a=(uint8_t)(run*17);z.b=(uint8_t)(run&1?0xff:0);}
        if(block){z.b=(uint8_t)(b[1]&2?1+run%5:0);z.c=(uint8_t)(b[1]&2?z.c:1+run%5);}
        z.a_=(uint8_t)rnd();z.f_=(uint8_t)rnd();z.b_=(uint8_t)rnd();z.c_=(uint8_t)rnd();z.d_=(uint8_t)rnd();z.e_=(uint8_t)rnd();z.h_=(uint8_t)rnd();z.l_=(uint8_t)rnd();
        z.ix=(uint16_t)rnd();z.iy=(uint16_t)rnd();z.sp=(uint16_t)rnd();z.i=(uint8_t)rnd();z.r=(uint8_t)rnd();z.mem_ptr=(uint16_t)rnd();
        const unsigned f=rnd()&255;
        z.sf=f>>7;z.zf=f>>6&1;z.yf=f>>5&1;z.hf=f>>4&1;z.xf=f>>3&1;z.pf=f>>2&1;z.nf=f>>1&1;z.cf=f&1;
        z.iff1=z.iff2=rnd()&1;z.pc=at;z.cyc=0;
        const int jp=cases[i].jump, ret=jp&&(b[0]==0xc9||(b[0]&0xc7)==0xc0||b[0]==0xed);
        if(jp){                                                 /* the stack away from the code; a RET finds SUB there */
            z.sp=(uint16_t)(0x8000+(rnd()&0x3ffe));z.h=0;z.l=SUB;z.ix=z.iy=SUB;
            if(ret){mem[0][z.sp]=mem[1][z.sp]=SUB;mem[0][z.sp+1]=mem[1][z.sp+1]=0;}
        }
        memset(s,0,sizeof *s);
        s->a=z.a;s->f=(uint8_t)f;s->b=z.b;s->c=z.c;s->d=z.d;s->e=z.e;s->h=z.h;s->l=z.l;
        s->a_=z.a_;s->f_=z.f_;s->b_=z.b_;s->c_=z.c_;s->d_=z.d_;s->e_=z.e_;s->h_=z.h_;s->l_=z.l_;
        s->ix=z.ix;s->iy=z.iy;s->sp=z.sp;s->i=z.i;s->r=z.r;s->wz=z.mem_ptr;s->iff1=z.iff1;s->iff2=z.iff2;
        nout[0]=nout[1]=0;
        do z80_step(&z); while(z.pc==at&&!jp);
        if(!setjmp(done)){                                      /* the instruction and the HALT behind it */
            call_by_address(at);
            eq(i,"returned",1,(unsigned)(ret&&z.pc==SUB));      /* a RET that is taken leaves the C function: no HALT */
        }else{
            s->cyc-=4;s->r=(uint8_t)((s->r&0x80)|((s->r-1)&0x7f));
            eq(i,"PC",g_dbg_pc,z.pc);
        }
        eq(i,"A",s->a,z.a);eq(i,"F",s->f,flags(&z));eq(i,"BC",s->b<<8|s->c,z.b<<8|z.c);eq(i,"DE",s->d<<8|s->e,z.d<<8|z.e);eq(i,"HL",s->h<<8|s->l,z.h<<8|z.l);
        eq(i,"AF'",s->a_<<8|s->f_,z.a_<<8|z.f_);eq(i,"BC'",s->b_<<8|s->c_,z.b_<<8|z.c_);eq(i,"DE'",s->d_<<8|s->e_,z.d_<<8|z.e_);eq(i,"HL'",s->h_<<8|s->l_,z.h_<<8|z.l_);
        eq(i,"IX",s->ix,z.ix);eq(i,"IY",s->iy,z.iy);eq(i,"SP",s->sp,z.sp);eq(i,"I",s->i,z.i);eq(i,"R",s->r,z.r);
        eq(i,"cycles",(unsigned)s->cyc,(unsigned)z.cyc);
        if(b[0]!=0xed||!jp)eq(i,"IFF",s->iff1<<1|s->iff2,z.iff1<<1|z.iff2);
        if(memcmp(mem[0],mem[1],sizeof mem[0]))for(unsigned a=0;a<0x10000;a++)if(mem[0][a]!=mem[1][a]){eq(i,"address",a,a^0xffff);eq(i,"memory",mem[0][a],mem[1][a]);break;}
        eq(i,"port writes",nout[0],nout[1]);
        for(int k=0;k<nout[0]&&k<nout[1]&&k<64;k++)eq(i,"port",out[0][k],out[1][k]);
        runs++;
    }
    if(bad){fprintf(stderr,"%d of %d instructions differ\n",bad,ncases);return 1;}
    printf("%d instructions, %ld random states: recompiled = interpreter (all flags, memory, ports, R, cycles)\n",ncases,runs);return 0;
}
#endif
