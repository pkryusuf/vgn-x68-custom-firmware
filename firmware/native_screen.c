/* X68 V0113 display-only replacement (Lavender Quest 0.11.0 persistent clock).
 * No charger, flash or USB writes; the clock chip is reached only through stock
 * register functions.
 * The original LCD transport and its ready guard remain in use.
 * Fixed addresses are valid ONLY for the hash-gated V0113 image.
 */
typedef unsigned char u8;
typedef unsigned int u32;
#ifdef SCREEN_HOST
__declspec(dllexport) u8 framebuffer[30720];
__declspec(dllexport) u8 background[30720];
__declspec(dllexport) u8 rtc[9];
__declspec(dllexport) u32 tick;
__declspec(dllexport) u8 battery_level;
__declspec(dllexport) u8 os_mode,win_lock;
__declspec(dllexport) u8 media_data[245760];
__declspec(dllexport) u8 params[64];
static u8 read_clock(int reg) { return rtc[reg]; }
#define FB framebuffer
#define BG background
#define PARAM ((const volatile u8 *)params)
#else
#define FB ((volatile u8 *)0x000819e0)
#define BG ((const u8 *)0x20031664)
/* Live parameter block (GP - 2B0). Read only here; the app writes it with command 06. */
#define PARAM ((const volatile u8 *)0x00080550)
static u8 read_clock(int reg) { return ((u8 (*)(int))0x2000f4f4)(reg); }
#endif

/* Multi-screen media. Screen mode (parameter 33) 0 is always the Lavender
 * desktop. Modes 1-4 each play their own frames from the existing 8-frame bank
 * (A2000..DE000) when the screen table is present: parameter 45..47 = 'X','S',1,
 * then four entries at 48 + (mode-1)*4: first frame, frame count, period LE16 ms.
 * Without the table, mode 4 keeps the original single-media fields (34, 42-43).
 * Stock V0113 code never reads parameters 45..63 (static scan of every
 * gp-relative, ADDIGP-based and absolute access). Any invalid or empty entry
 * shows the desktop instead, so a bad table can never point outside the bank. */
static inline __attribute__((always_inline)) int media_slot(unsigned *first,unsigned *count,unsigned *period) {
 unsigned mode=PARAM[33];
 if(mode<1 || mode>4)return 0;
 if(PARAM[45]=='X' && PARAM[46]=='S' && PARAM[47]==1){
  const volatile u8 *entry=PARAM+48+(mode-1)*4;
  *first=entry[0];*count=entry[1];*period=entry[2]|((unsigned)entry[3]<<8);
 }else if(mode==4){
  *first=0;*count=PARAM[34];*period=PARAM[42]|((unsigned)PARAM[43]<<8);
 }else return 0;
 return *count>=1 && *first<8 && *count<=8-*first && *period>=50 && *period<=5000;
}

static const u8 numbers[10][7] = {
 {14,17,19,21,25,17,14}, {4,12,4,4,4,4,14},
 {14,17,1,2,4,8,31}, {30,1,1,14,1,1,30},
 {2,6,10,18,31,2,2}, {31,16,16,30,1,1,30},
 {14,16,16,30,17,17,14}, {31,1,2,4,8,8,8},
 {14,17,17,14,17,17,14}, {14,17,17,15,1,1,14}
};
static void pixel(int x,int y,unsigned color) {
 if ((unsigned)x>=160 || (unsigned)y>=96) return;
 unsigned n=(unsigned)(y*160+x)*2;
 FB[n]=(u8)(color>>8); FB[n+1]=(u8)color;
}
static void digit(int n,int x,int y,int scale,unsigned color) {
 if ((unsigned)n>9) return;
 for(int row=0;row<7;row++) for(int col=0;col<5;col++)
  if(numbers[n][row] & (16>>col))
   for(int dy=0;dy<scale;dy++) for(int dx=0;dx<scale;dx++)
    pixel(x+col*scale+dx,y+row*scale+dy,color);
}
static void pair(u8 bcd,int x,int y,int scale,unsigned color) {
 digit((bcd>>4)&15,x,y,scale,color);
 digit(bcd&15,x+6*scale,y,scale,color);
}
/* Small header labels: mode and lock are read from the native Fn state. */
static void label(const char *text,int x,int y,unsigned color) {
 static const char alphabet[]="ACFIKLMNOW:";
 static const u8 glyphs[11][7]={
  {14,17,17,31,17,17,17},{15,16,16,16,16,16,15},
  {31,16,16,30,16,16,16},{14,4,4,4,4,4,14},
  {17,18,20,24,20,18,17},{16,16,16,16,16,16,31},
  {17,27,21,21,17,17,17},{17,25,21,19,17,17,17},
  {14,17,17,17,17,17,14},{17,17,17,21,21,27,17},
  {0,4,4,0,4,4,0}
 };
 for(;*text;text++,x+=6)for(unsigned n=0;n<11;n++)if(alphabet[n]==*text){
  for(int row=0;row<7;row++)for(int col=0;col<5;col++)
   if(glyphs[n][row]&(16>>col))pixel(x+col,y+row,color);
  break;
 }
}
#ifndef SCREEN_HOST
/* Timekeeping that survives deep sleep and connection changes (0.11.0).
 *
 * Deep sleep and every wired/2.4G/Bluetooth change restart the MCU, and stock
 * startup clears this RAM. The keyboard's own I2C clock chip (PCF8563 register
 * layout) is therefore set on each sync and read back at startup, only through
 * the stock register functions 2000F4F4 / 2000F450. Between reads a software
 * clock runs from the 16 MHz timer; a check every 16 s also repairs the gap
 * left when the 32-bit timer wraps (268 s) without this routine being called.
 *
 * A chip that is absent, lost power (VL bit), was never set or stands still is
 * ignored: the clock then behaves as in 0.10.0. No flash writes.
 *
 * State word, in retired caches 80B84..80B86 + 80D8F: bits 0-16 second of day,
 * 17-21 day BCD-decoded, 22-25 month, 26 12-hour display, 27-30 last chip
 * seconds digit, 31 digit valid. */
#define SNAP ((volatile u8 *)0x00080d8c)
#define CACHE ((volatile u8 *)0x00080b80)
#define CLOCK_PARAM ((const volatile u8 *)0x00080573)
#define SYNC_REQUEST 0x5a
#define DAY 86400u
#define TWELVE (1u<<26)
#define DATE (0x1ffu<<17)
static u8 coded(unsigned n) { return (u8)((n/10)*16+n%10); }
/* Defined after render(), which must stay first in the image. */
static u32 clock_service(int *changed);
#endif
#ifdef SCREEN_HOST
__declspec(dllexport)
#endif
void render(void) {
#ifndef SCREEN_HOST
 /* Runs on every call, also while media plays or the panel is busy or off. */
 int changed;u32 state=clock_service(&changed);
 /* Original routine sends a pending framebuffer through the original LCD bus. */
 /* In original screen mode 0 the transport also requires this display request
  * flag. Retain the transport's own clearing/ready behavior, rather than
  * allowing the first pending image to block every subsequent redraw. */
 if (*(volatile u8 *)0x00080c9a & 128)
  *(volatile u8 *)0x00080d20 |= 16;
 ((void (*)(void))0x00006eac)();
 if (*(volatile u8 *)0x00080cf1) return;
 if (*(volatile u8 *)0x00080c9a & 128) return;
 /* Screens 1-4 play their own media slot; screen 0, and any empty slot, uses
  * the Lavender desktop. Physical flash reads use the stock callback. */
 unsigned first,count,period;
 if(media_slot(&first,&count,&period)){
  unsigned frame=first+(*(volatile u32 *)0x80140200/(period*16000))%count;
  if(*(volatile u8 *)0x00080d82==212 && *(volatile u8 *)0x00080d49==frame)return;
  void (*read_flash)(u32,u32,volatile u8 *)=*(void (**)(u32,u32,volatile u8 *))0x00000bb4;
  read_flash(0x000a2000+frame*30720,30720,FB);
  *(volatile u8 *)0x00080d49=(u8)frame;*(volatile u8 *)0x00080d82=212;
  *(volatile u8 *)0x00080c9a|=128;return;
 }
 if(*(volatile u8 *)0x00080d82)changed=1; /* leaving a media screen */
 *(volatile u8 *)0x00080d82=0;
 if(!changed)return;
#endif
#ifdef SCREEN_HOST
 unsigned first,count,period;
 if(media_slot(&first,&count,&period)){
  unsigned frame=first+(tick/(period*16000))%count;
  for(unsigned i=0;i<30720;i++)FB[i]=media_data[frame*30720+i];return;
 }
 u8 second=read_clock(2),minute=read_clock(3),hour=read_clock(4)&63;
 u8 day=read_clock(5),month=read_clock(7)&31;
 u32 phase=tick/4000000;
#else
 u32 phase=*(volatile u32 *)0x80140200/4000000;
 u32 total=state&0x1ffff;
 u8 second=coded(total%60),minute=coded(total/60%60),hour=coded(total/3600);
 u8 day=coded((state>>17)&31),month=coded((state>>22)&15);
#endif
 /* Hour bit 7 selects 12-hour display; timekeeping stays in 24-hour BCD. */
#ifdef SCREEN_HOST
 unsigned twelve=read_clock(4)&128;
#else
 unsigned twelve=state&TWELVE;
#endif
 unsigned hour24=(hour>>4)*10+(hour&15);
 if(twelve){
  unsigned display=hour24%12;if(!display)display=12;
  hour=(u8)((display/10)*16+display%10);
 }
 for(unsigned i=0;i<30720;i++) FB[i]=BG[i];
#ifdef SCREEN_HOST
 unsigned mac=os_mode,locked=win_lock;
#else
 /* V0113 Fn action 43 writes parameter 1B; action 04 toggles 15.
  * Read the live RAM block, not the persisted settings response. */
 unsigned mac=*(volatile u8 *)0x0008056b;
 unsigned locked=*(volatile u8 *)0x00080565;
#endif
 /* Stateful platform tile: the existing left logo now follows Fn+A/Fn+S. */
 if(mac){
  static const unsigned apple[12]={24,48,0,476,1022,2044,2032,2032,2044,1022,508,216};
  for(int y=0;y<12;y++)for(int x=0;x<11;x++)
   if(apple[y]&(1024>>x))pixel(4+x,3+y,0xf7bf);
 }else{
  for(int y=0;y<9;y++)for(int x=0;x<9;x++)if(x!=4 && y!=4){
   unsigned color=y<4?(x<4?0xed3d:0xb79a):(x<4?0xacdd:0xf691);
   pixel(5+x,5+y,color);
  }
 }
 /* Recessed mode chip. */
 label(mac?"MAC":"WIN",86,6,mac?0xf7bf:0xb79b);
 /* Distinct lock silhouettes: a closed gold shackle or a visibly swung-open
  * mint shackle. The keyhole and highlight remain legible at 160 x 96. */
 unsigned body=locked?0xf6b1:0xb79b,shine=locked?0xff7b:0xdffd;
 for(int y=9;y<=15;y++)for(int x=132;x<=142;x++)pixel(x,y,body);
 for(int x=133;x<=141;x++)pixel(x,9,shine);
 pixel(132,15,0x3929);pixel(142,15,0x3929);
 int shackle=locked?134:140;
 for(int x=shackle+1;x<=shackle+5;x++)pixel(x,4,shine);
 for(int y=5;y<=8;y++){
  pixel(shackle,y,shine);pixel(shackle+6,y,shine);
 }
 pixel(137,11,0x3929);pixel(138,11,0x3929);
 pixel(137,12,0x3929);pixel(138,12,0x3929);pixel(137,13,0x3929);
 pixel(125,9,body);pixel(126,9,body);pixel(125,10,body);pixel(126,10,body);
 /* Time from synced parameters + MCU time; never a painted sample clock. */
 pair(hour,10,24,2,0xf7bf); pair(minute,39,24,2,0xf7bf);
 pixel(35,28,0x7f7b);pixel(35,33,0x7f7b);
 pair(second,67,31,1,0x7f7b);
 if(twelve){
  const u8 letters[3][7]={{14,17,17,31,17,17,17},{30,17,17,30,16,16,16},{17,27,21,21,17,17,17}};
  for(int row=0;row<7;row++)for(int col=0;col<5;col++){
   if(letters[hour24>=12?1:0][row]&(16>>col))pixel(85+col,31+row,0x7f7b);
   if(letters[2][row]&(16>>col))pixel(91+col,31+row,0x7f7b);
  }
 }
 pair(day,108,24,1,0xe51f);pair(month,127,24,1,0xe51f);
 pixel(122,27,0xe51f);pixel(121,28,0xe51f);pixel(120,29,0xe51f);
 /* Idle sprite: a slow eye blink, scarf flutter and a spinning gold coin. */
 if((phase%16)<2){
  pixel(107,57,0xb79b);pixel(112,57,0xb79b);
  pixel(106,58,0x20c6);pixel(107,58,0x20c6);pixel(111,58,0x20c6);pixel(112,58,0x20c6);
 }
 if(phase&1){pixel(117,62,0x1712);pixel(118,62,0x1712);pixel(117,60,0xed3b);pixel(118,60,0xed3b);}
 for(int y=62;y<=68;y++)for(int x=132;x<=135;x++)pixel(x,y,0x10a5);
 int half=(phase%4==0)?2:((phase%4==2)?0:1);
 for(int y=63;y<=67;y++)for(int x=133-half;x<=133+half;x++)pixel(x,y,0xf6b1);
 /* Cached firmware indicator, never a synthesized charge measurement.
  * Replace PLAYER 1 with a compact battery badge. No charge-state claim. */
#ifdef SCREEN_HOST
 unsigned level=battery_level;
#else
 unsigned level=*(volatile u8 *)0x00080b70;
#endif
 for(int y=86;y<=94;y++)for(int x=53;x<=106;x++)pixel(x,y,0x6a90);
 unsigned ink=level<=100?0xb79b:0xc638;
 for(int x=55;x<=67;x++){pixel(x,87,ink);pixel(x,93,ink);}
 for(int y=87;y<=93;y++){pixel(55,y,ink);pixel(67,y,ink);}
 for(int y=89;y<=91;y++)pixel(68,y,ink);
 if(level<=100){
  for(int y=89;y<=91;y++)for(unsigned x=57;x<57+(level*9/100);x++)pixel(x,y,ink);
  if(level==100)digit(1,72,87,1,ink);
  digit((level/10)%10,78,87,1,ink);digit(level%10,84,87,1,ink);
 }else for(int x=78;x<=88;x++)if(x<82 || x>84)pixel(x,90,ink);
 pixel(91,87,ink);pixel(92,88,ink);pixel(95,92,ink);pixel(96,93,ink);
 for(int i=0;i<5;i++)pixel(96-i,87+i,ink);
#ifndef SCREEN_HOST
 *(volatile u8 *)0x00080c9a |= 128;
#endif
}

#ifndef SCREEN_HOST
static unsigned plain(unsigned bcd) { return (bcd>>4)*10+(bcd&15); }
static void chip_write(int reg,unsigned value) { ((void (*)(int,int))0x2000f450)(reg,(int)value); }
static u32 pack(unsigned s,unsigned m,unsigned h,unsigned day,unsigned month,unsigned twelve) {
 return (plain(h)*60+plain(m))*60+plain(s)+(plain(day)<<17)+(plain(month)<<22)+(twelve?TWELVE:0)+((s&15)<<27)+(1u<<31);
}
/* 0 when the chip has no trustworthy time. */
static __attribute__((noinline)) u32 chip_read(void) {
 u8 r[9];
 for(int attempt=0;;attempt++){
  if(attempt==3)return 0;
  for(int i=2;i<9;i++)r[i]=read_clock(i);
  if(read_clock(2)==r[2])break; /* no second rolled over while reading */
 }
 if(r[2]&128)return 0;
 r[3]&=127;r[4]&=63;r[5]&=63;r[7]&=31;
 for(int i=2;i<9;i++)if(i!=6 && ((r[i]&15)>9 || (r[i]>>4)>9))return 0;
 if(plain(r[2])>59 || plain(r[3])>59 || plain(r[4])>23)return 0;
 if(plain(r[5])-1>30 || plain(r[7])-1>11 || r[8]<0x22)return 0;
 return pack(r[2],r[3],r[4],r[5],r[7],r[8]>=0x60);
}
static __attribute__((noinline)) u32 clock_service(int *changed) {
 u32 now=*(volatile u32 *)0x80140200;
 u8 marker=SNAP[6],next=(u8)(164|((now/4000000)&3));
 /* Claim first: a sync arriving during this call stays pending for the next. */
 SNAP[6]=next;*changed=marker!=next;
 int fresh=(marker&252)!=164,start=fresh;
 for(int i=0;i<6;i++)if(i!=3 && SNAP[i]!=CLOCK_PARAM[i])start=1;
 u32 state=(u32)CACHE[4]|((u32)CACHE[5]<<8)|((u32)CACHE[6]<<16)|((u32)SNAP[3]<<24);
 u32 tick=*(volatile u32 *)CACHE;
 if(start){
  u8 p[6];
  for(int i=0;i<6;i++){p[i]=CLOCK_PARAM[i];if(i!=3)SNAP[i]=p[i];}
  state=pack(p[0],p[1],p[2]&127,p[4],p[5],p[2]&128);
  if(marker==SYNC_REQUEST){
   chip_write(2,p[0]);chip_write(3,p[1]);chip_write(4,p[2]&127);chip_write(6,p[3]%7);
   chip_write(5,p[4]);chip_write(7,p[5]);
   chip_write(8,(p[2]&128)?0x62:0x22); /* the year is unused; it carries the 12-hour choice */
   chip_write(0,0);
  }else{
   u32 chip=chip_read();
   if(chip)state=fresh?chip:(chip&~TWELVE)|(state&TWELVE);
  }
  tick=now;*changed=1;
 }else{
  u32 steps=(now-tick)/16000000;
  if(!steps)return state;
  u32 before=state&0x1ffff,after=before+steps;
  tick+=steps*16000000;*changed=1;
  state=(state&~0x1ffffu)|(after%DAY);
  if((before^after)>>4){
   u32 chip=chip_read();
   /* Same seconds digit after 16 s: the chip stands still, keep our time. */
   if(chip && (chip>>27)!=(state>>27)){
    u32 gap=((chip&0x1ffff)+DAY+1-(state&0x1ffff))%DAY;
    if(gap>2 || ((chip^state)&DATE)){state=(state&TWELVE)|(chip&~TWELVE);tick=now;}
    else state=(state&0x7ffffff)|(chip&0xf8000000);
   }
  }
 }
 *(volatile u32 *)CACHE=tick;
 CACHE[4]=(u8)state;CACHE[5]=(u8)(state>>8);CACHE[6]=(u8)(state>>16);SNAP[3]=(u8)(state>>24);
 return state;
}

/* Read-only diagnostic snapshot. Exact addresses come from the original ADC
 * routine and battery report. Reads cached samples; never initiates ADC, writes
 * GPIO, changes charge controls, calibrates or guesses battery voltage. */
__attribute__((used,noinline)) void battery_diagnostic(volatile u8 *packet) {
 if(packet[0]!=4 || packet[3]!=25 || packet[4]!=48 || packet[5] || packet[6] || packet[7]){packet[7]=255;return;}
 volatile u8 *out=packet+8;
 out[0]='X';out[1]='B';out[2]='D';out[3]=1;
 out[4]=*(volatile u8 *)0x80b70;out[5]=*(volatile u8 *)0x808d3;
 out[6]=*(volatile u8 *)0x80140320;out[7]=*(volatile u8 *)0x80140310;
 out[8]=*(volatile u8 *)0x80d01;out[9]=*(volatile u8 *)0x80c9c;
 out[10]=*(volatile u8 *)0x80d30;out[11]=*(volatile u8 *)0x80d31;
 for(unsigned i=0;i<16;i++)out[12+i]=((volatile u8 *)0x80d9c)[i];
 for(unsigned i=0;i<10;i++)out[28+i]=((volatile u8 *)0x1130)[i];
 for(unsigned i=0;i<4;i++)out[38+i]=((volatile u8 *)0x80d40)[i];
 u32 now=*(volatile u32 *)0x80140200;
 for(unsigned i=0;i<4;i++)out[42+i]=(u8)(now>>(8*i));
 out[46]=*(volatile u8 *)0x80bfe;out[47]=*(volatile u8 *)0x80cfd;
}
__attribute__((used,naked)) void battery_bridge(void) {
 __asm__ volatile(
 "addi sp,sp,-64\n"
 "sw ra,0(sp)\n sw t0,4(sp)\n sw t1,8(sp)\n sw t2,12(sp)\n"
 "sw a0,16(sp)\n sw a1,20(sp)\n sw a2,24(sp)\n sw a3,28(sp)\n"
 "sw a4,32(sp)\n sw a5,36(sp)\n sw a6,40(sp)\n sw a7,44(sp)\n"
 "sw t3,48(sp)\n sw t4,52(sp)\n sw t5,56(sp)\n sw t6,60(sp)\n"
 "mv a0,s0\n call battery_diagnostic\n"
 "lw ra,0(sp)\n lw t0,4(sp)\n lw t1,8(sp)\n lw t2,12(sp)\n"
 "lw a0,16(sp)\n lw a1,20(sp)\n lw a2,24(sp)\n lw a3,28(sp)\n"
 "lw a4,32(sp)\n lw a5,36(sp)\n lw a6,40(sp)\n lw a7,44(sp)\n"
 "lw t3,48(sp)\n lw t4,52(sp)\n lw t5,56(sp)\n lw t6,60(sp)\n"
 "addi sp,sp,64\n j stock_ack\n"
 );
}
/* Report 04 / command 18: exact six-byte clock update. The next render call
 * copies it to the clock chip; nothing is sent on the chip bus from here. The bridge
 * preserves every caller-saved register expected by the original dispatcher,
 * then rejoins its existing ACK path. No flash-dirty flag. */
__attribute__((used,noinline)) void clock_command(volatile u8 *packet) {
 int valid=packet[0]==4 && packet[3]==24 && packet[4]==6 &&
           packet[5]==0 && packet[6]==0 && packet[7]==0;
 const u8 maximum[6]={59,59,23,7,31,12};
 for(unsigned i=0;i<6;i++){
  unsigned b=packet[8+i];if(i==2)b&=127;
  unsigned value=(b>>4)*10+(b&15);
  if((b&15)>9 || (b>>4)>9 || value>maximum[i] || (i>=3 && value==0))valid=0;
 }
 if(!valid){packet[7]=255;return;}
 volatile u8 *param=(volatile u8 *)0x00080573;
 for(unsigned i=0;i<6;i++)param[i]=packet[8+i];
 *(volatile u8 *)0x00080d92=SYNC_REQUEST;
}
__attribute__((used,naked)) void clock_bridge(void) {
 __asm__ volatile(
 "addi sp,sp,-64\n"
 "sw ra,0(sp)\n sw t0,4(sp)\n sw t1,8(sp)\n sw t2,12(sp)\n"
 "sw a0,16(sp)\n sw a1,20(sp)\n sw a2,24(sp)\n sw a3,28(sp)\n"
 "sw a4,32(sp)\n sw a5,36(sp)\n sw a6,40(sp)\n sw a7,44(sp)\n"
 "sw t3,48(sp)\n sw t4,52(sp)\n sw t5,56(sp)\n sw t6,60(sp)\n"
 "mv a0,s0\n call clock_command\n"
 "lw ra,0(sp)\n lw t0,4(sp)\n lw t1,8(sp)\n lw t2,12(sp)\n"
 "lw a0,16(sp)\n lw a1,20(sp)\n lw a2,24(sp)\n lw a3,28(sp)\n"
 "lw a4,32(sp)\n lw a5,36(sp)\n lw a6,40(sp)\n lw a7,44(sp)\n"
 "lw t3,48(sp)\n lw t4,52(sp)\n lw t5,56(sp)\n lw t6,60(sp)\n"
 "addi sp,sp,64\n"
 /* Direct JAL x0 avoids clobbering a just-restored temporary register. */
 "j stock_ack\n"
 );
}
#endif
