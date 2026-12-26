/* What an interrupt pushes: the address of the interrupted instruction, also when a second interrupt is waiting by the
 * time the first one's handler returns (`ei ; ret`), when the Pause button (NMI) came first, and out of a HALT. */
#include "glue.h"
#include "include/sms_runtime.h"
#include "include/sms_clocks.h"
#include <stdio.h>
static struct { uint16_t vector, pushed; } seen[16]; static int nseen, slow;
/* the "handler": notes what was pushed, clears the VDP's interrupt, takes its time, ends with a RET at $026E / RETN at $0070 */
void call_by_address(uint16_t a){
    if(nseen<16){seen[nseen].vector=a;seen[nseen].pushed=sms_read16(g_z80.sp);} nseen++;
    if(a==0x38)(void)sms_io_in(0xbf);
    g_z80.cyc+=slow>0?SMS_CYC_PER_LINE+20:40;slow--;
    g_dbg_pc=a==0x38?0x026e:0x0070;
    g_z80.sp=(uint16_t)(g_z80.sp+2);g_z80.iff1=g_z80.iff2=true;g_z80.ei_block=0;
}
static void vdp(int reg,int v){sms_io_out(0xbf,(uint8_t)v);sms_io_out(0xbf,(uint8_t)(0x80|reg));}
static int check(const char *what,int least,int first,int pc){   /* at least so many, the first through this vector */
    int ok=nseen>=least&&nseen<16&&seen[0].vector==first&&g_z80.sp==0xdff0;
    for(int i=0;i<nseen&&i<16;i++)ok&=seen[i].pushed==pc&&(i==0||seen[i].vector==0x38);
    if(!ok){fprintf(stderr,"%s: %d taken, PC %04X, SP %04X\n",what,nseen,g_dbg_pc,g_z80.sp);
        for(int i=0;i<nseen&&i<16;i++)fprintf(stderr,"  vector %04X pushed %04X\n",seen[i].vector,seen[i].pushed);}
    return ok;
}
int main(int argc,char **argv){
    if(argc!=2)return 2;
    FILE *f=fopen(argv[1],"wb");if(!f)return 2;for(int i=0;i<32768;i++)fputc(0,f);fclose(f);
    if(!glue_load_rom(argv[1]))return 2;glue_init(false,1);
    vdp(10,0);vdp(0,0x10);                                       /* an interrupt on every line (from the next frame on) */
    g_z80.iff1=g_z80.iff2=false;g_z80.cyc+=SMS_CYC_PER_FRAME;sms_sync();
    for(int waiting=0;waiting<4;waiting++){                      /* so many more are waiting when the first handler ends */
        (void)sms_io_in(0xbf);nseen=0;slow=waiting;
        g_z80.sp=0xdff0;g_z80.iff1=g_z80.iff2=true;g_z80.ei_block=0;g_dbg_pc=0x1234;
        g_z80.cyc+=SMS_CYC_PER_LINE;sms_sync();
        if(!check("lines",waiting+1,0x38,0x1234))return 1;
    }
    (void)sms_io_in(0xbf);nseen=0;slow=1;g_dbg_pc=0x1234;        /* Pause, then the line that came meanwhile */
    glue_set_pad1(0);glue_set_pad1(SMS_PAD_PAUSE);sms_sync();
    if(!check("pause",2,0x66,0x1234))return 1;
    for(int late=0;late<4;late++){                               /* HALT = NOPs of 4 cycles, each counts R (+ 1 for the interrupt) */
        (void)sms_io_in(0xbf);nseen=0;slow=0;g_dbg_pc=0x1234;g_z80.r=0x85;g_z80.cyc+=late;
        const uint64_t from=g_z80.cyc;sms_halt();
        const uint64_t waited=g_z80.cyc-from-13-40;
        if(!check("halt",1,0x38,0x1235))return 1;
        if(waited%4||waited>SMS_CYC_PER_LINE+3||g_z80.r!=(0x80|((5+waited/4+1)&0x7f))){fprintf(stderr,"halt: %d cycles, R %02X\n",(int)waited,g_z80.r);return 1;}
    }
    (void)sms_io_in(0xbf);g_z80.iff1=g_z80.iff2=false;g_z80.cyc+=SMS_CYC_PER_LINE;sms_sync();      /* one waits already: DI ... EI ; HALT */
    nseen=0;slow=0;g_dbg_pc=0x1234;g_z80.r=0x05;g_z80.iff1=g_z80.iff2=true;
    {   const uint64_t from=g_z80.cyc;sms_halt();
        if(!check("ei halt",1,0x38,0x1235))return 1;
        if(g_z80.cyc!=from+13+40||g_z80.r!=0x06){fprintf(stderr,"ei halt: %d cycles, R %02X\n",(int)(g_z80.cyc-from),g_z80.r);return 1;}
    }
    remove(argv[1]);puts("the interrupted address is pushed for one interrupt, several in a row, after Pause and out of a HALT");return 0;
}
