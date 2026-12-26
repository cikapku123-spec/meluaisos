#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "limine.h"
#include "font.h"

/* Limine requests */
__attribute__((used, section(".requests")))
LIMINE_BASE_REVISION(2);

__attribute__((used, section(".requests")))
static volatile struct limine_framebuffer_request framebuffer_request = {
    .id = LIMINE_FRAMEBUFFER_REQUEST, .revision = 0
};
__attribute__((used, section(".requests")))
static volatile struct limine_memmap_request memmap_request = {
    .id = LIMINE_MEMMAP_REQUEST, .revision = 0
};
__attribute__((used, section(".requests")))
static volatile struct limine_hhdm_request hhdm_request = {
    .id = LIMINE_HHDM_REQUEST, .revision = 0
};
__attribute__((used, section(".requests")))
static volatile struct limine_stack_size_request stack_size_request = {
    .id = LIMINE_STACK_SIZE_REQUEST, .revision = 0, .stack_size = 65536
};
__attribute__((used, section(".requests_start_marker")))
LIMINE_REQUESTS_START_MARKER;
__attribute__((used, section(".requests_end_marker")))
LIMINE_REQUESTS_END_MARKER;

/* libc bits */
void *memcpy(void *d, const void *s, size_t n){uint8_t*a=d;const uint8_t*b=s;for(size_t i=0;i<n;i++)a[i]=b[i];return d;}
void *memset(void *s,int c,size_t n){uint8_t*p=s;for(size_t i=0;i<n;i++)p[i]=(uint8_t)c;return s;}
void *memmove(void *d,const void *s,size_t n){uint8_t*a=d;const uint8_t*b=s;if(a<b)for(size_t i=0;i<n;i++)a[i]=b[i];else if(a>b)for(size_t i=n;i>0;i--)a[i-1]=b[i-1];return d;}
int memcmp(const void*a,const void*b,size_t n){const uint8_t*x=a,*y=b;for(size_t i=0;i<n;i++)if(x[i]!=y[i])return x[i]-y[i];return 0;}
size_t strlen(const char*s){size_t n=0;while(s[n])n++;return n;}
static int str_eq(const char*a,const char*b){while(*a&&*a==*b){a++;b++;}return *a==*b;}
static void str_copy(char*d,const char*s){while((*d++=*s++));}
static int clampi(int v,int lo,int hi){return v<lo?lo:(v>hi?hi:v);}

/* ports */
static inline void outb(uint16_t p,uint8_t v){__asm__ volatile("outb %0,%1"::"a"(v),"Nd"(p));}
static inline uint8_t inb(uint16_t p){uint8_t r;__asm__ volatile("inb %1,%0":"=a"(r):"Nd"(p));return r;}
static inline void io_wait(void){outb(0x80,0);}

/* framebuffer / compositor */
static struct limine_framebuffer *fb;
static uint32_t *fb_ptr; /* front buffer (actual framebuffer) */
static uint64_t fb_width, fb_height, fb_pitch_pixels;
static uint32_t *scr;    /* drawing target (back buffer when available) */
static uint64_t scr_pitch;
static uint32_t *backbuf, *wallbuf;
static bool use_backbuf=false;
static int ts=1; /* text scale */
static volatile uint32_t timer_ticks=0; /* 100 Hz PIT */
/* RTC (CMOS) */
static int rtc_h=0,rtc_m=0,rtc_s=0,rtc_day=1,rtc_mon=1,rtc_year=2026;
static bool rtc_valid=false;
static bool ui_dirty=true;

static bool clip_on=false;
static int clip_x0=0, clip_y0=0, clip_x1=0, clip_y1=0;
static int mouse_x=100, mouse_y=100;
static volatile bool mouse_moved=false, mouse_clicked=false, mouse_released=false, mouse_left_down=false;

static void fmt_u64(char*out,uint64_t v){
    char rev[24]; int n=0;
    if(v==0) rev[n++]='0';
    while(v){rev[n++]=(char)('0'+v%10); v/=10;}
    while(n) *out++=rev[--n];
    *out=0;
}
static void fmt_i64(char*out,long long v){
    if(v<0){*out++='-'; fmt_u64(out,(uint64_t)(-v));}
    else fmt_u64(out,(uint64_t)v);
}
static void fmt_res(char*out){
    char a[24],b[24]; fmt_u64(a,fb_width); fmt_u64(b,fb_height);
    int i=0; while(a[i]){out[i]=a[i];i++;} out[i++]='x'; int j=0; while(b[j])out[i++]=b[j++]; out[i]=0;
}
static void fmt_clock(char*out){
    uint32_t s=timer_ticks/100;
    uint32_t hh=(s/3600)%24, mm=(s/60)%60, ss=s%60;
    out[0]=(char)('0'+hh/10); out[1]=(char)('0'+hh%10); out[2]=':';
    out[3]=(char)('0'+mm/10); out[4]=(char)('0'+mm%10); out[5]=':';
    out[6]=(char)('0'+ss/10); out[7]=(char)('0'+ss%10); out[8]=0;
}
static uint8_t cmos_read(uint8_t reg){outb(0x70,reg); io_wait(); return inb(0x71);}
static uint8_t bcd2bin(uint8_t v){return (uint8_t)(((v>>4)&0xF)*10+(v&0xF));}
static void read_rtc(void){
    if(cmos_read(0x0A)&0x80)return;
    uint8_t regb=cmos_read(0x0B);
    bool bcd=!(regb&0x04);
    uint8_t sec=cmos_read(0x00),min=cmos_read(0x02),hr=cmos_read(0x04);
    uint8_t day=cmos_read(0x07),mon=cmos_read(0x08),yr=cmos_read(0x09);
    if(bcd){sec=bcd2bin(sec);min=bcd2bin(min);hr=bcd2bin(hr);day=bcd2bin(day);mon=bcd2bin(mon);yr=bcd2bin(yr);}
    if(!(regb&0x02)){
        bool pm=(hr&0x80)!=0; hr&=0x7F; if(bcd)hr=bcd2bin(hr);
        if(pm&&hr<12)hr+=12;
        if(!pm&&hr==12)hr=0;
    }
    if(sec>59||min>59||hr>23||day<1||day>31||mon<1||mon>12)return;
    rtc_s=sec;rtc_m=min;rtc_h=hr;rtc_day=day;rtc_mon=mon;rtc_year=2000+yr;rtc_valid=true;
}
static void fmt_hm(char*out){
    uint32_t hh,mm;
    if(rtc_valid){hh=rtc_h;mm=rtc_m;}
    else{uint32_t s=timer_ticks/100;hh=(s/3600)%24;mm=(s/60)%60;}
    out[0]=(char)('0'+hh/10);out[1]=(char)('0'+hh%10);out[2]=':';
    out[3]=(char)('0'+mm/10);out[4]=(char)('0'+mm%10);out[5]=0;
}
static void fmt_date(char*out){
    static const char*wdays[7]={"Minggu","Senin","Selasa","Rabu","Kamis","Jumat","Sabtu"};
    static const char*mons[12]={"Jan","Feb","Mar","Apr","Mei","Jun","Jul","Agu","Sep","Okt","Nov","Des"};
    if(!rtc_valid){const char*s="Hari ini - Meluis OS 17";int i=0;while(s[i]){out[i]=s[i];i++;}out[i]=0;return;}
    static const int tt[12]={0,3,2,5,0,3,5,1,4,6,2,4};
    int y=rtc_year; if(rtc_mon<3)y--;
    int wd=(y+y/4-y/100+y/400+tt[rtc_mon-1]+rtc_day)%7;
    int o=0;
    const char*w=wdays[wd]; while(*w)out[o++]=*w++;
    out[o++]=','; out[o++]=' ';
    char num[16]; fmt_u64(num,rtc_day); int i=0; while(num[i])out[o++]=num[i++];
    out[o++]=' ';
    const char*m=mons[rtc_mon-1]; while(*m)out[o++]=*m++;
    out[o++]=' ';
    fmt_u64(num,rtc_year); i=0; while(num[i])out[o++]=num[i++];
    out[o]=0;
}
static int text_h(void){return 16*ts;}
static int text_w(const char*s){return (int)strlen(s)*8*ts;}
static int title_h(void){return 18*ts+14;}
static int task_h(void){return 22*ts+14;}
static int pad_ui(void){return 8*ts+6;}

/* drawing primitives (write to scr) */
static inline void put_pixel(int x,int y,uint32_t c){
    if(x<0||y<0||(uint64_t)x>=fb_width||(uint64_t)y>=fb_height) return;
    if(clip_on&&(x<clip_x0||y<clip_y0||x>=clip_x1||y>=clip_y1)) return;
    scr[(uint64_t)y*scr_pitch+(uint64_t)x]=c;
}
static inline uint32_t get_pixel(int x,int y){
    if(x<0||y<0||(uint64_t)x>=fb_width||(uint64_t)y>=fb_height) return 0xFF000000;
    return scr[(uint64_t)y*scr_pitch+(uint64_t)x];
}
static uint32_t blend_px(uint32_t bg,uint32_t fg,uint8_t a){
    uint32_t r=(((fg>>16)&255)*a+((bg>>16)&255)*(255-a))/255;
    uint32_t g=(((fg>>8)&255)*a+((bg>>8)&255)*(255-a))/255;
    uint32_t b=((fg&255)*a+(bg&255)*(255-a))/255;
    return 0xFF000000u|(r<<16)|(g<<8)|b;
}
static void fill_rect(int x,int y,int w,int h,uint32_t c){
    int x0=x<0?0:x, y0=y<0?0:y;
    int x1=(x+w>(int)fb_width)?(int)fb_width:x+w;
    int y1=(y+h>(int)fb_height)?(int)fb_height:y+h;
    if(clip_on){if(x0<clip_x0)x0=clip_x0; if(y0<clip_y0)y0=clip_y0; if(x1>clip_x1)x1=clip_x1; if(y1>clip_y1)y1=clip_y1;}
    for(int yy=y0;yy<y1;yy++){uint32_t*r=&scr[(uint64_t)yy*scr_pitch]; for(int xx=x0;xx<x1;xx++)r[xx]=c;}
}
static void fill_rect_alpha(int x,int y,int w,int h,uint32_t c,uint8_t a){
    int x0=x<0?0:x, y0=y<0?0:y;
    int x1=(x+w>(int)fb_width)?(int)fb_width:x+w;
    int y1=(y+h>(int)fb_height)?(int)fb_height:y+h;
    if(clip_on){if(x0<clip_x0)x0=clip_x0; if(y0<clip_y0)y0=clip_y0; if(x1>clip_x1)x1=clip_x1; if(y1>clip_y1)y1=clip_y1;}
    for(int yy=y0;yy<y1;yy++){uint32_t*r=&scr[(uint64_t)yy*scr_pitch]; for(int xx=x0;xx<x1;xx++)r[xx]=blend_px(r[xx],c,a);}
}
static void fill_circle(int cx,int cy,int r,uint32_t c){
    for(int y=cy-r;y<=cy+r;y++)for(int x=cx-r;x<=cx+r;x++){
        int dx=x-cx,dy=y-cy; if(dx*dx+dy*dy<=r*r) put_pixel(x,y,c);
    }
}
static void fill_circle_alpha(int cx,int cy,int r,uint32_t c,uint8_t maxa){
    for(int y=cy-r;y<=cy+r;y++)for(int x=cx-r;x<=cx+r;x++){
        int dx=x-cx,dy=y-cy,d2=dx*dx+dy*dy; if(d2>r*r)continue;
        uint8_t a=(uint8_t)(maxa-(d2*maxa)/(r*r));
        if(x>=0&&y>=0&&(uint64_t)x<fb_width&&(uint64_t)y<fb_height&&(!clip_on||(x>=clip_x0&&y>=clip_y0&&x<clip_x1&&y<clip_y1)))
            scr[(uint64_t)y*scr_pitch+(uint64_t)x]=blend_px(get_pixel(x,y),c,a);
    }
}
static void fill_rrect(int x,int y,int w,int h,int r,uint32_t c){
    if(w<=0||h<=0)return;
    if(r<=0){fill_rect(x,y,w,h,c);return;}
    if(r>w/2)r=w/2; if(r>h/2)r=h/2;
    fill_rect(x+r,y,w-2*r,h,c);
    fill_rect(x,y+r,w,h-2*r,c);
    const int corners[4][2]={{x,y},{x+w-r,y},{x,y+h-r},{x+w-r,y+h-r}};
    const int cen[4][2]={{x+r,y+r},{x+w-r-1,y+r},{x+r,y+h-r-1},{x+w-r-1,y+h-r-1}};
    for(int i=0;i<4;i++){
        for(int yy=corners[i][1];yy<corners[i][1]+r;yy++)
            for(int xx=corners[i][0];xx<corners[i][0]+r;xx++){
                int dx=xx-cen[i][0],dy=yy-cen[i][1];
                if(dx*dx+dy*dy<=r*r) put_pixel(xx,yy,c);
            }
    }
}
static void draw_rect_outline(int x,int y,int w,int h,uint32_t c){
    fill_rect(x,y,w,1,c); fill_rect(x,y+h-1,w,1,c);
    fill_rect(x,y,1,h,c); fill_rect(x+w-1,y,1,h,c);
}

/* text: blocky scale-1 and bilinear-smoothed 2x */
static void draw_char_px(int x,int y,char ch,uint32_t c,int scale){
    unsigned char uc=(unsigned char)ch;
    if(uc<32||uc>127)uc='?';
    const uint8_t*g=FONT_8X16[uc-32];
    for(int r=0;r<16;r++){uint8_t bits=g[r];
        for(int col=0;col<8;col++)if(bits&(1<<(7-col)))
            for(int sy=0;sy<scale;sy++)for(int sx=0;sx<scale;sx++)
                put_pixel(x+col*scale+sx,y+r*scale+sy,c);
    }
}
static void draw_char_aa(int x,int y,char ch,uint32_t fg){
    unsigned char uc=(unsigned char)ch;
    if(uc<32||uc>127)uc='?';
    const uint8_t*g=FONT_8X16[uc-32];
    for(int oy=0;oy<32;oy++){
        int sy,fy;
        if(oy==0){sy=0;fy=0;}else if(oy&1){sy=oy/2;fy=64;}else{sy=oy/2-1;fy=192;}
        if(sy<0)sy=0; if(sy>14)sy=14;
        int sy1=sy+1;
        for(int ox=0;ox<16;ox++){
            int sx,fx;
            if(ox==0){sx=0;fx=0;}else if(ox&1){sx=ox/2;fx=64;}else{sx=ox/2-1;fx=192;}
            if(sx<0)sx=0; if(sx>6)sx=6;
            int sx1=sx+1;
            int p00=(g[sy]>>(7-sx))&1, p10=(g[sy]>>(7-sx1))&1;
            int p01=(g[sy1]>>(7-sx))&1, p11=(g[sy1]>>(7-sx1))&1;
            int cov=((255-fx)*(255-fy)*p00+fx*(255-fy)*p10+(255-fx)*fy*p01+fx*fy*p11)/255;
            if(cov<=0)continue;
            int px=x+ox,py=y+oy;
            if(px<0||py<0||(uint64_t)px>=fb_width||(uint64_t)py>=fb_height)continue;
            if(clip_on&&(px<clip_x0||py<clip_y0||px>=clip_x1||py>=clip_y1))continue;
            if(cov>=255)put_pixel(px,py,fg);
            else{uint32_t*r=&scr[(uint64_t)py*scr_pitch]; r[px]=blend_px(r[px],fg,(uint8_t)cov);}
        }
    }
}
static void draw_string_px(int x,int y,const char*s,uint32_t c,int scale){
    int cx=x; while(*s){draw_char_px(cx,y,*s,c,scale);cx+=8*scale;s++;}
}
static void text(int x,int y,const char*s,uint32_t c){
    if(ts==2){int cx=x;while(*s){draw_char_aa(cx,y,*s,c);cx+=16;s++;}}
    else draw_string_px(x,y,s,c,1);
}
static void text_shadow(int x,int y,const char*s,uint32_t c){
    text(x+1,y+1,s,0xFF000000); text(x,y,s,c);
}

/* clickables */
enum { A_OPEN=1,A_START,A_CLOSE,A_MIN,A_MAX,A_TASK,A_SETTING,A_CALC,A_LOCK,A_EXPL_OPEN,A_EXPL_BACK,A_EXPL_OPEN_FILE,A_NOTES_SAVE,A_PHONE_OPEN,A_PHONE_BACK,A_PHONE_HOME,A_PHONE_DRAWER,A_PHONE_RECENTS,A_PHONE_SEARCH };
enum { L_DESKTOP=0,L_WINDOW=1,L_START=2,L_TASKBAR=3 };
typedef struct {int x,y,w,h,action,param,win,layer;} Click;
static Click clicks[320]; static int click_count=0;
static void add_click(int x,int y,int w,int h,int action,int param,int win,int layer){
    if(click_count>=320)return;
    clicks[click_count++]=(Click){x,y,w,h,action,param,win,layer};
}
static bool hit_click(const Click*c,int x,int y){return x>=c->x&&y>=c->y&&x<c->x+c->w&&y<c->y+c->h;}

/* theme / wallpaper */
static bool dark_mode=false, anim_on=true, show_icons=true;
static int theme_idx=0;
/* lock screen & password (default 1234, ganti di Settings) */
static char password_buf[32]="1234";
static char pw_attempt[32]; static int pw_attempt_len=0;
static char pw_input[32]; static int pw_input_len=0;
static bool pw_edit=false, locked=false, lock_failed=false;
/* phone UI state */
static bool phone_mode=true;
enum { PV_HOME=0,PV_APP,PV_DRAWER,PV_RECENTS };
static int phone_view=PV_HOME;
static int phone_app=-1;
static int bat_pct=87;
/* phone open/close transition (icon <-> full screen) */
enum { PTR_NONE=0,PTR_OPEN,PTR_CLOSE };
static int phone_trans=PTR_NONE;
static int phone_anim_p=14; /* 0 = icon, 14 = full screen */
static int anim_target_view=PV_HOME;
static int anim_under_view=PV_HOME;
static int anim_open_from_view=PV_HOME;
static int anim_from_x=0,anim_from_y=0,anim_from_w=0,anim_from_h=0;
static bool anim_from_valid=false;
static int last_click_x=0,last_click_y=0,last_click_w=0,last_click_h=0;
static void start_phone_open(int app,bool src_valid,int sx,int sy,int sw,int sh);
static void start_phone_close(int target_view);
typedef struct {uint32_t top,bottom,blob1,blob2; const char*name;} Theme;
static const Theme themes[4]={
    {0xFF081A3A,0xFF0E5A7A,0xFF00A8FF,0xFF7C4DFF,"Ocean"},
    {0xFF2A0E3A,0xFFB84A2B,0xFFFF9A3D,0xFFFF3D7E,"Sunset"},
    {0xFF06231A,0xFF177A55,0xFF2BD98A,0xFF3DFFC4,"Forest"},
    {0xFF101014,0xFF2B2F3A,0xFF5A6B8A,0xFF8A93A8,"Graphite"},
};
static void draw_wallpaper(void){
    const Theme*t=&themes[theme_idx];
    for(uint64_t y=0;y<fb_height;y++){
        uint32_t tt=(uint32_t)((y*255)/(fb_height?fb_height:1));
        uint32_t r=(((t->bottom>>16)&255)-((t->top>>16)&255))*tt/255+((t->top>>16)&255);
        uint32_t g=(((t->bottom>>8)&255)-((t->top>>8)&255))*tt/255+((t->top>>8)&255);
        uint32_t b=(((t->bottom)&255)-((t->top)&255))*tt/255+((t->top)&255);
        uint32_t c=0xFF000000u|(r<<16)|(g<<8)|b;
        uint32_t*row=&scr[y*scr_pitch];
        for(uint64_t x=0;x<fb_width;x++)row[x]=c;
    }
    int br=(int)fb_width/6+90*ts;
    fill_circle_alpha((int)fb_width*4/5,(int)fb_height/5,br,t->blob1,44);
    fill_circle_alpha((int)fb_width/6,(int)fb_height*4/5,br+40*ts,t->blob2,38);
}
static void render_wallpaper_cache(void){
    if(!use_backbuf)return;
    uint32_t*save=scr; uint64_t savep=scr_pitch;
    scr=wallbuf; scr_pitch=fb_width;
    draw_wallpaper();
    scr=save; scr_pitch=savep;
}

/* colors */
static uint32_t c_win_bg(void){return dark_mode?0xFF151B28:0xFFF8FAFD;}
static uint32_t c_panel(void){return dark_mode?0xFF1C2536:0xFFEAF0F8;}
static uint32_t c_text(void){return dark_mode?0xFFEAF0FF:0xFF162033;}
static uint32_t c_muted(void){return dark_mode?0xFF9FB2CC:0xFF51627A;}
static uint32_t c_border(void){return dark_mode?0xFF3A4A68:0xFFB9C9DE;}
static uint32_t c_titlebar(void){return dark_mode?0xFF0D1220:0xFF1B2A47;}

/* apps & windows */
enum { APP_WELCOME=0,APP_SETTINGS,APP_NOTES,APP_CALC,APP_ABOUT,APP_FILES,APP_TERMINAL,APP_COUNT };
typedef struct {const char*name; uint32_t color; char glyph;} AppDef;
static const AppDef app_defs[APP_COUNT]={
    {"Welcome",0xFF2F6FED,'W'},
    {"Settings",0xFF5A6B84,'S'},
    {"Notes",0xFFF2A93B,'N'},
    {"Calculator",0xFF27AE60,'='},
    {"About",0xFF7C4DFF,'i'},
    {"Files",0xFFF2793B,'F'},
    {"Terminal",0xFF222222,'>'},
};
typedef struct {
    bool open,min,max;
    int x,y,w,h,tx,ty,tw,th;
    int bx,by,bw,bh;
    const char*title; int app; int anim;
} Win;
static Win wins[8];
static int zorder[8]; static int zcount=0;
static int focused=-1;
static bool start_open=false;
static int dragging=-1, drag_off_x=0, drag_off_y=0;

static void raise_win(int slot){
    for(int i=0;i<zcount;i++)if(zorder[i]==slot){
        for(int j=i;j<zcount-1;j++)zorder[j]=zorder[j+1];
        zcount--; break;
    }
    if(zcount<8)zorder[zcount++]=slot;
}
static void remove_z(int slot){
    for(int i=0;i<zcount;i++)if(zorder[i]==slot){
        for(int j=i;j<zcount-1;j++)zorder[j]=zorder[j+1];
        zcount--; break;
    }
}
static void focus_win(int slot){
    if(slot<0)return;
    wins[slot].min=false; focused=slot; raise_win(slot); ui_dirty=true;
}
static void close_win(int slot){
    wins[slot].open=false; wins[slot].min=false; wins[slot].max=false;
    remove_z(slot);
    focused=zcount?zorder[zcount-1]:-1;
    if(dragging==slot)dragging=-1;
    ui_dirty=true;
}
static int top_win_at(int x,int y){
    for(int i=zcount-1;i>=0;i--){
        Win*w=&wins[zorder[i]];
        if(w->open&&!w->min&&x>=w->x&&y>=w->y&&x<w->x+w->w&&y<w->y+w->h)return zorder[i];
    }
    return -1;
}
static void toggle_max(int slot){
    Win*w=&wins[slot];
    if(!w->max){
        w->bx=w->tx;w->by=w->ty;w->bw=w->tw;w->bh=w->th;w->max=true;
        w->tx=0;w->ty=0;w->tw=(int)fb_width;w->th=(int)fb_height-task_h();
    }else{
        w->max=false;w->tx=w->bx;w->ty=w->by;w->tw=w->bw;w->th=w->bh;
    }
    ui_dirty=true;
}
static void default_size(int app,int*ow,int*oh){
    int w=500,h=320;
    switch(app){
        case APP_WELCOME:w=560;h=350;break;
        case APP_SETTINGS:w=500;h=430;break;
        case APP_NOTES:w=500;h=330;break;
        case APP_CALC:w=270;h=320;break;
        case APP_ABOUT:w=430;h=310;break;
        case APP_FILES:w=520;h=340;break;
        case APP_TERMINAL:w=520;h=330;break;
    }
    *ow=w*ts; *oh=h*ts;
    if(*ow>(int)fb_width-24)*ow=(int)fb_width-24;
    if(*oh>(int)fb_height-task_h()-48)*oh=(int)fb_height-task_h()-48;
}
static void open_app(int app){
    for(int i=0;i<8;i++)if(wins[i].open&&wins[i].app==app){focus_win(i);return;}
    int slot=-1; for(int i=0;i<8;i++)if(!wins[i].open){slot=i;break;}
    if(slot<0)return;
    Win*w=&wins[slot]; int dw,dh; default_size(app,&dw,&dh);
    int off=(zcount*30)%150;
    int tx=clampi(((int)fb_width-dw)/2+off-40,8,(int)fb_width-dw-8);
    int ty=clampi(((int)fb_height-dh)/2+off-30,36,(int)fb_height-dh-task_h());
    if(tx<8)tx=8; if(ty<36)ty=36;
    *w=(Win){0};
    w->open=true;w->app=app;w->title=app_defs[app].name;
    w->tx=tx;w->ty=ty;w->tw=dw;w->th=dh;
    w->x=tx;w->y=ty;w->w=dw;w->h=dh;
    w->anim=anim_on?0:14;
    zorder[zcount++]=slot;
    focused=slot; ui_dirty=true;
}

/* terminal lines (Welcome app) */
#define TERM_MAX_LINES 32
#define TERM_LINE_LEN 76
static char term_lines[TERM_MAX_LINES][TERM_LINE_LEN];
static int term_count=0, term_cur=0;
static const char* term_prompt="meluis@os17:~$ ";
static void term_shift(void){
    for(int i=0;i<TERM_MAX_LINES-1;i++)memcpy(term_lines[i],term_lines[i+1],TERM_LINE_LEN);
    term_count=TERM_MAX_LINES-1;
}
static void term_new_line(const char*s){
    if(term_count>=TERM_MAX_LINES)term_shift();
    str_copy(term_lines[term_count],s?s:"");
    term_cur=term_count; term_count++;
}
static void term_init(void){
    term_count=0;
    term_new_line("Meluis OS 17 shell");
    term_new_line("Ketik help untuk daftar perintah");
    term_new_line(term_prompt);
}
static void cmd_exec(const char*cmd);
static void term_add_char(char c){
    char*line=term_lines[term_cur];
    if(c=='\n'){
        char cmdbuf[TERM_LINE_LEN];
        const char*src=line+strlen(term_prompt);
        int ci=0; while(src[ci]&&ci<TERM_LINE_LEN-1){cmdbuf[ci]=src[ci];ci++;}
        cmdbuf[ci]=0;
        cmd_exec(cmdbuf);
        term_new_line(term_prompt);
    }else if(c=='\b'){
        size_t len=strlen(line);
        if((int)len>(int)strlen(term_prompt))line[len-1]=0;
    }else if(c>=32&&c<127){
        size_t len=strlen(line);
        if(len<TERM_LINE_LEN-1){line[len]=c;line[len+1]=0;}
    }
    ui_dirty=true;
}

/* notes */
static char notes_buf[1024]; static int notes_len=0;
static void notes_init(void){
    const char*s="Catatan saya...\nKlik Notes lalu ketik di sini.\nEnter = baris baru, Backspace = hapus.";
    notes_len=0; while(s[notes_len]){notes_buf[notes_len]=s[notes_len];notes_len++;}
}
static void notes_add_char(char c){
    if(c=='\b'){if(notes_len>0)notes_len--;}
    else if(c=='\n'||(c>=32&&c<127)){if(notes_len<(int)sizeof(notes_buf)-1)notes_buf[notes_len++]=c;}
    notes_buf[notes_len]=0; ui_dirty=true;
}

/* calculator (integer) */
static long long calc_acc=0;
static char calc_entry[24]="0";
static char calc_op=0; static bool calc_entering=true, calc_err=false;
static long long entry_val(void){
    long long v=0; int neg=0; const char*p=calc_entry;
    if(*p=='-'){neg=1;p++;}
    while(*p>='0'&&*p<='9'){v=v*10+(*p-'0');p++;}
    return neg?-v:v;
}
static long long calc_apply(long long a,long long b,char op,bool*err){
    switch(op){
        case '+':return a+b; case '-':return a-b; case '*':return a*b;
        case '/':if(b==0){*err=true;return 0;} return a/b;
    }
    return b;
}
static void calc_key(char k){
    calc_err=false;
    if(k>='0'&&k<='9'){
        if(!calc_entering){str_copy(calc_entry,"0");calc_entering=true;}
        size_t len=strlen(calc_entry);
        if(len==1&&calc_entry[0]=='0')calc_entry[0]=k;
        else if(len<sizeof(calc_entry)-1){calc_entry[len]=k;calc_entry[len+1]=0;}
    }else if(k=='C'){
        calc_acc=0;calc_op=0;calc_entering=true;str_copy(calc_entry,"0");
    }else if(k=='+'||k=='-'||k=='*'||k=='/'){
        if(calc_entering){
            if(calc_op)calc_acc=calc_apply(calc_acc,entry_val(),calc_op,&calc_err);
            else calc_acc=entry_val();
        }
        calc_op=k;calc_entering=false;
    }else if(k=='='){
        if(calc_op){
            long long b=calc_entering?entry_val():calc_acc;
            calc_acc=calc_apply(calc_acc,b,calc_op,&calc_err);
            calc_op=0;calc_entering=false;
        }
    }
    ui_dirty=true;
}

/* virtual filesystem (in-RAM) + explorer state */
typedef struct {char path[48]; bool is_dir; bool is_img; char content[160];} VEntry;
static VEntry vfs[24]; static int vfs_count=0;
static char expl_dir[48]="/"; static int expl_sel=-1;
static char notes_path[48]="";
static const char*entry_name(const char*path){const char*last=path;for(const char*p=path;*p;p++)if(*p=='/')last=p;return last+1;}
static bool parent_is(const char*path,const char*dir){
    const char*last=0; for(const char*p=path;*p;p++)if(*p=='/')last=p;
    if(!last)return false;
    if(last==path)return str_eq(dir,"/");
    char parent[48]; int n=(int)(last-path); if(n>=47)return false;
    for(int i=0;i<n;i++)parent[i]=path[i]; parent[n]=0;
    return str_eq(parent,dir);
}
static int vfs_find(const char*path){for(int i=0;i<vfs_count;i++)if(str_eq(vfs[i].path,path))return i;return -1;}
static void vfs_init(void){
    struct {const char*path; bool is_dir; bool is_img; const char*content;} init[]={
        {"/Documents",true,false,""},
        {"/Pictures",true,false,""},
        {"/Music",true,false,""},
        {"/Downloads",true,false,""},
        {"/readme.txt",false,false,"Selamat datang di Meluis OS 17.\nBuka Files untuk menjelajah."},
        {"/Documents/catatan.txt",false,false,"Catatan pertama saya."},
        {"/Documents/tugas.txt",false,false,"1. Coba File Explorer\n2. Ganti wallpaper\n3. Coba lock screen"},
        {"/Pictures/wallpaper1.img",false,true,""},
        {"/Pictures/foto1.img",false,true,""},
        {"/Music/lagu1.mp3",false,false,"(file musik contoh)"},
    };
    vfs_count=0;
    for(unsigned i=0;i<sizeof(init)/sizeof(init[0]);i++){
        VEntry*e=&vfs[vfs_count++];
        memset(e,0,sizeof(*e));
        str_copy(e->path,init[i].path); e->is_dir=init[i].is_dir; e->is_img=init[i].is_img;
        str_copy(e->content,init[i].content);
    }
}
static void notes_save(void){
    const char*path=notes_path[0]?notes_path:"/Documents/catatan.txt";
    if(!notes_path[0])str_copy(notes_path,path);
    int idx=vfs_find(path);
    if(idx<0){
        if(vfs_count>=24)return;
        idx=vfs_count++; memset(&vfs[idx],0,sizeof(VEntry)); str_copy(vfs[idx].path,path);
    }
    int i=0;
    while(i<(int)sizeof(vfs[idx].content)-1&&i<notes_len){vfs[idx].content[i]=notes_buf[i];i++;}
    vfs[idx].content[i]=0;
    ui_dirty=true;
}
/* terminal / CMD */
static bool str_eq_ci(const char*a,const char*b){
    while(*a&&*b){
        char ca=*a,cb=*b;
        if(ca>='A'&&ca<='Z')ca+=32;
        if(cb>='A'&&cb<='Z')cb+=32;
        if(ca!=cb)return false;
        a++;b++;
    }
    return *a==0&&*b==0;
}
static void first_token(const char*cmd,char*out,int outsz){
    int i=0;
    while(cmd[i]&&cmd[i]!=' '&&i<outsz-1){char c=cmd[i];if(c>='A'&&c<='Z')c+=32;out[i]=c;i++;}
    out[i]=0;
}
static void append_str(char*dst,const char*s){
    int i=(int)strlen(dst); while(*s)dst[i++]=*s++; dst[i]=0;
}
static void cmd_exec(const char*cmd){
    while(*cmd==' ')cmd++;
    if(!*cmd)return;
    char tok[24]; first_token(cmd,tok,sizeof(tok));
    if(str_eq(tok,"help")){
        term_new_line("Perintah: help clear echo sysinfo time");
        term_new_line("  ls pwd open <app> wallpaper lock exit");
        term_new_line("  open: welcome settings notes calc about files terminal");
    }else if(str_eq(tok,"clear")){
        term_count=0; term_cur=0;
    }else if(str_eq(tok,"echo")){
        const char*rest=cmd+4; while(*rest==' ')rest++;
        term_new_line(rest);
    }else if(str_eq(tok,"about")){
        term_new_line("Meluis OS 17 - 64-bit hobby OS");
        term_new_line("Boot: Limine, UI: framebuffer");
    }else if(str_eq(tok,"sysinfo")||str_eq(tok,"ver")){
        char res[32]; fmt_res(res);
        char l1[64]="Layar: "; append_str(l1,res);
        term_new_line(l1);
        term_new_line("Mouse/keyboard: PS/2");
    }else if(str_eq(tok,"time")||str_eq(tok,"date")){
        char ck[16]; fmt_clock(ck);
        char l[32]="Jam: "; append_str(l,ck);
        term_new_line(l);
    }else if(str_eq(tok,"ls")){
        bool any=false;
        for(int i=0;i<vfs_count;i++)if(parent_is(vfs[i].path,"/")){
            char ln[64]=""; append_str(ln,entry_name(vfs[i].path));
            if(vfs[i].is_dir)append_str(ln,"/");
            term_new_line(ln); any=true;
        }
        if(!any)term_new_line("(kosong)");
    }else if(str_eq(tok,"pwd")){
        term_new_line("/");
    }else if(str_eq(tok,"open")){
        const char*rest=cmd+4; while(*rest==' ')rest++;
        char appname[24]; first_token(rest,appname,sizeof(appname));
        int app=-1;
        if(str_eq(appname,"welcome")||str_eq(appname,"home"))app=APP_WELCOME;
        else if(str_eq(appname,"settings"))app=APP_SETTINGS;
        else if(str_eq(appname,"notes")||str_eq(appname,"notepad"))app=APP_NOTES;
        else if(str_eq(appname,"calc")||str_eq(appname,"calculator"))app=APP_CALC;
        else if(str_eq(appname,"about"))app=APP_ABOUT;
        else if(str_eq(appname,"files")||str_eq(appname,"explorer"))app=APP_FILES;
        else if(str_eq(appname,"terminal")||str_eq(appname,"cmd"))app=APP_TERMINAL;
        if(app>=0){
            if(phone_mode)start_phone_open(app,false,0,0,0,0);
            else open_app(app);
            term_new_line("Membuka aplikasi...");
        }
        else term_new_line("Aplikasi tidak ditemukan. Ketik help.");
    }else if(str_eq(tok,"wallpaper")){
        const char*rest=cmd+9; while(*rest==' ')rest++;
        if(!*rest){
            theme_idx=(theme_idx+1)%4; render_wallpaper_cache();
            char l[48]="Wallpaper: "; append_str(l,themes[theme_idx].name);
            term_new_line(l);
        }else{
            char wname[24]; first_token(rest,wname,sizeof(wname));
            bool found=false;
            for(int i=0;i<4;i++)if(str_eq_ci(wname,themes[i].name)){
                theme_idx=i; render_wallpaper_cache(); found=true;
                char l[48]="Wallpaper: "; append_str(l,themes[i].name);
                term_new_line(l);
                break;
            }
            if(!found)term_new_line("Tema tidak ada. Coba: ocean sunset forest graphite");
        }
    }else if(str_eq(tok,"lock")){
        locked=true; pw_attempt_len=0; pw_attempt[0]=0; lock_failed=false;
    }else if(str_eq(tok,"exit")){
        if(phone_mode){phone_view=PV_HOME;phone_app=-1;}
        for(int i=0;i<8;i++)if(wins[i].open&&wins[i].app==APP_TERMINAL)close_win(i);
    }else{
        term_new_line("Perintah tidak dikenali. Ketik help.");
    }
    ui_dirty=true;
}

/* buttons */
static void draw_button(int x,int y,int w,int h,const char*label,bool primary,int action,int param,int win,int layer){
    fill_rrect(x,y,w,h,(h/2>10*ts?10*ts:h/3),primary?0xFF2F6FED:(dark_mode?0xFF2A3752:0xFFE2EAF4));
    draw_rect_outline(x,y,w,h,primary?0xFF5A9BFF:c_border());
    /* redraw rounded corners cleanup is unnecessary at this size */
    int tw=text_w(label);
    text(x+(w-tw)/2,y+(h-text_h())/2,label,primary?0xFFFFFFFF:c_text());
    add_click(x,y,w,h,action,param,win,layer);
}

/* app contents */
static void content_welcome(Win*w,int ix,int iy,int iw,int ih){
    int th=title_h();
    text(ix,iy,"Selamat datang di Meluis OS 17",dark_mode?0xFF7FB2FF:0xFF1F4FA3);
    text(ix,iy+text_h()+8*ts,"OS 64-bit dengan UI framebuffer berwarna.",c_muted());
    int by=iy+text_h()*2+22*ts;
    int bw=120*ts,bh=20*ts+12;
    draw_button(ix,by,bw,bh,"Settings",true,A_OPEN,APP_SETTINGS,w->app==APP_SETTINGS?-1:-1,L_WINDOW);
    /* fix win id for the button above is set by caller slot below via param trick: handled in draw_window */
    draw_button(ix+bw+12*ts,by,bw,bh,"Calculator",false,A_OPEN,APP_CALC,-1,L_WINDOW);
    (void)th;
    char res[32]; fmt_res(res);
    char line[96]; const char*pre="Resolusi layar: ";
    int li=0; while(pre[li]){line[li]=pre[li];li++;} int ri=0; while(res[ri])line[li++]=res[ri++]; line[li]=0;
    text(ix,by+bh+18*ts,line,c_muted());
    int by2=by+bh+18*ts+text_h()+16*ts;
    draw_button(ix,by2,bw,bh,"Terminal",false,A_OPEN,APP_TERMINAL,-1,L_WINDOW);
    draw_button(ix+bw+12*ts,by2,bw,bh,"Files",false,A_OPEN,APP_FILES,-1,L_WINDOW);
    text(ix,by2+bh+18*ts,"Tips: ketik 'help' di Terminal (CMD).",c_muted());
    text(ix,by2+bh+18*ts+text_h()+8*ts,"Password lock screen default: 1234",c_muted());
    (void)ih;
}
static void content_settings(Win*w,int ix,int iy,int iw,int ih){
    (void)ih;
    text(ix,iy,"Settings",c_text());
    int row_h=24*ts+14;
    int bw=130*ts,bh=20*ts+10;
    struct Row{const char*label; const char*btn; int setting;} rows[7]={
        {"Wallpaper theme",themes[theme_idx].name,0},
        {"Dark mode",dark_mode?"ON":"OFF",1},
        {"Animations",anim_on?"ON":"OFF",2},
        {"Desktop icons",show_icons?"ON":"OFF",3},
        {"Password lock screen","Ganti",4},
        {"Lock screen","Lock",5},
        {"Phone mode",phone_mode?"ON":"OFF",6},
    };
    for(int i=0;i<7;i++){
        int ry=iy+text_h()+16*ts+i*row_h;
        text(ix,ry+(bh-text_h())/2,rows[i].label,c_muted());
        draw_button(ix+iw-bw,ry,bw,bh,rows[i].btn,false,A_SETTING,rows[i].setting,-1,L_WINDOW);
    }
    char res[32]; fmt_res(res);
    int fy=iy+text_h()+16*ts+7*row_h+14*ts;
    if(pw_edit){
        char dots[40]="*"; int di=0; while(di<pw_input_len&&di<32){dots[di]='*';di++;} dots[di]=0;
        char pl[96]="Password baru: "; append_str(pl,dots);
        text(ix,fy,pl,c_text());
        text(ix,fy+text_h()+8*ts,"Enter = simpan, maks 4+ karakter",c_muted());
    }else{
        text(ix,fy,"Klik tombol untuk mengubah.",c_muted());
    }
    text(ix,fy+text_h()+(pw_edit?text_h()+18*ts:10*ts),res,c_muted());
    (void)w;
}
static void content_notes(Win*w,int ix,int iy,int iw,int ih){
    (void)w;
    int hh=text_h()+12*ts;
    text(ix,iy,notes_path[0]?notes_path:"catatan baru",c_muted());
    int sw=90*ts+16, sh=18*ts+8;
    draw_button(ix+iw-sw,iy-2*ts,sw,sh,"Simpan",true,A_NOTES_SAVE,0,-1,L_WINDOW);
    int ey=iy+hh+8*ts, eh=ih-hh-8*ts;
    if(eh<30)eh=30;
    fill_rrect(ix,ey,iw,eh,8*ts,dark_mode?0xFF1B2436:0xFFFFFFFF);
    draw_rect_outline(ix,ey,iw,eh,c_border());
    int lh=16*ts+5*ts;
    int cx=ix+12*ts, cy=ey+12*ts, endx=cx, endy=cy;
    for(int i=0;i<notes_len;i++){
        char c=notes_buf[i];
        if(c=='\n'){cx=ix+12*ts;cy+=lh;endx=cx;endy=cy;continue;}
        if(cx+8*ts>ix+iw-12*ts){cx=ix+12*ts;cy+=lh;}
        if(cy+text_h()>ey+eh-10*ts)break;
        if(ts==2)draw_char_aa(cx,cy,c,c_text()); else draw_char_px(cx,cy,c,c_text(),1);
        cx+=8*ts; endx=cx; endy=cy;
    }
    if(((timer_ticks/50)%2)==0&&focused>=0)
        draw_rect_outline(endx,endy,4*ts+2,text_h(),0xFF2F6FED);
}
static void content_terminal(Win*w,int ix,int iy,int iw,int ih){
    (void)w;
    fill_rrect(ix,iy,iw,ih,8*ts,dark_mode?0xFF0B101C:0xFF10233F);
    draw_rect_outline(ix,iy,iw,ih,c_border());
    int lh=16*ts+4*ts;
    int visible=(ih-20*ts)/lh;
    int start=term_count-visible; if(start<0)start=0;
    uint32_t col=dark_mode?0xFF7CFFB2:0xFFCFFFE0;
    for(int i=start;i<term_count;i++){
        if(iy+16*ts+(i-start)*lh+text_h()>iy+ih-8*ts)break;
        text(ix+10*ts,iy+10*ts+(i-start)*lh,term_lines[i],col);
    }
}
static void content_files(Win*w,int ix,int iy,int iw,int ih){
    (void)w;
    int bh=20*ts+10;
    bool is_root=str_eq(expl_dir,"/");
    if(!is_root)draw_button(ix,iy,56*ts+20,bh,"< Back",false,A_EXPL_BACK,0,-1,L_WINDOW);
    text(ix+(is_root?0:76*ts+22),iy+(bh-text_h())/2,expl_dir,c_text());
    int list_y=iy+bh+14*ts;
    int row_h=24*ts+12;
    int list_w=iw;
    int max_rows=(ih-(bh+14*ts))*3/5/row_h;
    if(max_rows<1)max_rows=1;
    {int cnt=0; for(int i=0;i<vfs_count;i++)if(parent_is(vfs[i].path,expl_dir))cnt++;
     if(cnt>0&&cnt<max_rows)max_rows=cnt;}
    int shown=0;
    for(int i=0;i<vfs_count&&shown<max_rows;i++){
        if(!parent_is(vfs[i].path,expl_dir))continue;
        int ry=list_y+shown*row_h;
        uint32_t ic=vfs[i].is_dir?0xFF4FA3FF:(vfs[i].is_img?0xFF9B6BFF:0xFF8A9AB5);
        fill_rrect(ix,ry+(row_h-(20*ts+8))/2,26*ts+12,20*ts+8,6*ts,ic);
        char gl[2]={(vfs[i].is_dir?'D':(vfs[i].is_img?'I':'F')),0};
        text(ix+(26*ts+12-text_w(gl))/2,ry+(row_h-text_h())/2,gl,0xFFFFFFFF);
        char nm[64]=""; append_str(nm,entry_name(vfs[i].path));
        if(vfs[i].is_dir)append_str(nm,"/");
        text(ix+44*ts+16,ry+(row_h-text_h())/2,nm,c_text());
        if(expl_sel==i)draw_rect_outline(ix-2,ry-1,list_w+4,row_h+2,0xFF2F6FED);
        add_click(ix,ry,list_w,row_h,A_EXPL_OPEN,i,-1,L_WINDOW);
        shown++;
    }
    if(shown==0)text(ix,list_y,"(folder kosong)",c_muted());
    int py=list_y+max_rows*row_h+14*ts;
    int ph=iy+ih-py;
    if(ph>40*ts){
        fill_rrect(ix,py,iw,ph,8*ts,dark_mode?0xFF1B2436:0xFFFFFFFF);
        draw_rect_outline(ix,py,iw,ph,c_border());
        if(expl_sel>=0&&expl_sel<vfs_count&&parent_is(vfs[expl_sel].path,expl_dir)){
            VEntry*e=&vfs[expl_sel];
            text(ix+12*ts,py+10*ts,entry_name(e->path),c_text());
            if(e->is_img){
                int ix2=ix+12*ts, iy2=py+10*ts+text_h()+10*ts, iw2=iw-24*ts, ih2=ph-(text_h()+44*ts);
                if(ih2>20){
                    const uint32_t bands[5]={0xFF081A3A,0xFF0E5A7A,0xFF00A8FF,0xFF7C4DFF,0xFFFF9A3D};
                    for(int b=0;b<5;b++)fill_rect(ix2,iy2+ih2*b/5,iw2,ih2/5+1,bands[b]);
                    draw_rect_outline(ix2,iy2,iw2,ih2,c_border());
                }
            }else{
                int cy2=py+10*ts+text_h()+10*ts;
                const char*s=e->content;
                while(*s&&cy2<py+ph-text_h()-8*ts){
                    char ln[80]; int n=0;
                    while(s[n]&&s[n]!='\n'&&n<76){ln[n]=s[n];n++;}
                    ln[n]=0;
                    text(ix+12*ts,cy2,ln,c_muted());
                    cy2+=text_h()+6*ts;
                    s+=n; if(*s=='\n')s++;
                }
                if(!e->is_dir){
                    int bw2=80*ts+16;
                    draw_button(ix+iw-bw2-12*ts,py+ph-bh-12*ts,bw2,bh,"Buka",true,A_EXPL_OPEN_FILE,expl_sel,-1,L_WINDOW);
                }
            }
        }else{
            text(ix+12*ts,py+10*ts,"Pilih file untuk melihat isinya.",c_muted());
        }
    }
}
static void content_calc(Win*w,int ix,int iy,int iw,int ih){
    (void)w;(void)ih;
    int dh=30*ts+16;
    fill_rrect(ix,iy,iw,dh,10*ts,dark_mode?0xFF0B101C:0xFF10233F);
    char disp[32];
    if(calc_err)str_copy(disp,"Error");
    else if(calc_entering)str_copy(disp,calc_entry);
    else fmt_i64(disp,calc_acc);
    int dw=text_w(disp);
    text(ix+iw-dw-16*ts,iy+(dh-text_h())/2,disp,0xFFFFFFFF);
    const char keys[5][4]={{'7','8','9','/'},{'4','5','6','*'},{'1','2','3','-'},{'0','C','=','+'},{0,0,0,0}};
    int gap=8*ts+4;
    int kw=(iw-3*gap)/4, kh=26*ts+12;
    int gy=iy+dh+14*ts;
    for(int r=0;r<4;r++){
        for(int c=0;c<4;c++){
            char lab[2]={keys[r][c],0};
            bool prim=(keys[r][c]=='=');
            draw_button(ix+c*(kw+gap),gy+r*(kh+gap),kw,kh,lab,prim,A_CALC,keys[r][c],-1,L_WINDOW);
        }
    }
}
static void content_about(Win*w,int ix,int iy,int iw,int ih){
    (void)w;(void)iw;(void)ih;
    int r=26*ts+10;
    fill_circle(ix+r,iy+r,r,0xFF2F6FED);
    text(ix+r-8*ts,iy+r-text_h()/2,"M",0xFFFFFFFF);
    text(ix+2*r+16*ts,iy+6*ts,"Meluis OS 17",c_text());
    text(ix+2*r+16*ts,iy+6*ts+text_h()+6*ts,"64-bit hobby OS - Limine + framebuffer",c_muted());
    int y=iy+2*r+24*ts;
    char res[32]; fmt_res(res);
    char clock[16]; fmt_clock(clock);
    text(ix,y,"Arsitektur : x86_64",c_muted()); y+=text_h()+8*ts;
    text(ix,y,"Boot       : Limine (BIOS/UEFI)",c_muted()); y+=text_h()+8*ts;
    char l1[64]; const char*p="Layar      : "; int i=0; while(p[i]){l1[i]=p[i];i++;} int j=0; while(res[j])l1[i++]=res[j++]; l1[i]=0;
    text(ix,y,l1,c_muted()); y+=text_h()+8*ts;
    text(ix,y,"Mode     : Double-buffered UI",c_muted()); y+=text_h()+8*ts;
    char l2[64]; const char*q="Jam      : "; i=0; while(q[i]){l2[i]=q[i];i++;} j=0; while(clock[j])l2[i++]=clock[j++]; l2[i]=0;
    text(ix,y,l2,c_muted());
}

/* windows rendering */
static void draw_window(Win*w,int slot){
    if(!w->open||w->min)return;
    int dx=w->x, dy=w->y, dw=w->w, dh=w->h;
    if(anim_on&&w->anim<14)dy+=(14-w->anim)*2;
    int th=title_h(), pd=pad_ui();
    /* shadow */
    for(int i=6;i>=1;i--)fill_rect_alpha(dx-2*i+4,dy-2*i+7,dw+4*i,dh+4*i,0x000000,(uint8_t)(7*i));
    /* body + border */
    fill_rrect(dx-1,dy-1,dw+2,dh+2,18*ts,c_border());
    fill_rrect(dx,dy,dw,dh,18*ts,c_win_bg());
    fill_rrect(dx,dy,dw,th,18*ts,c_titlebar());
    fill_rect(dx,dy+th-18*ts,dw,18*ts,c_titlebar());
    text(dx+pd,dy+(th-text_h())/2,w->title,0xFFFFFFFF);
    /* content (buttons registered with this slot) */
    int ix=dx+pd, iy=dy+th+pd, iw=dw-2*pd, ih=dh-th-2*pd;
    if(iw<40||ih<40)return;
    /* temporarily mark buttons: content funcs use win=-1 for some; patch after by remembering range */
    clip_on=true; clip_x0=dx+1; clip_y0=dy+th; clip_x1=dx+dw-1; clip_y1=dy+dh-1;
    int saved_clicks=click_count;
    switch(w->app){
        case APP_WELCOME:content_welcome(w,ix,iy,iw,ih);break;
        case APP_SETTINGS:content_settings(w,ix,iy,iw,ih);break;
        case APP_NOTES:content_notes(w,ix,iy,iw,ih);break;
        case APP_CALC:content_calc(w,ix,iy,iw,ih);break;
        case APP_ABOUT:content_about(w,ix,iy,iw,ih);break;
        case APP_FILES:content_files(w,ix,iy,iw,ih);break;
        case APP_TERMINAL:content_terminal(w,ix,iy,iw,ih);break;
        default:break;
    }
    for(int i=saved_clicks;i<click_count;i++)if(clicks[i].win==-1)clicks[i].win=slot;
    clip_on=false;
    /* window buttons */
    int br=8*ts+2;
    int cyb=dy+th/2;
    int cx_close=dx+dw-14*ts-br;
    int cx_max=cx_close-(br*2+10*ts);
    int cx_min=cx_max-(br*2+10*ts);
    fill_circle(cx_close,cyb,br,0xFFFF5F57);
    draw_string_px(cx_close-4,cyb-8,"x",0xFF7A1F1A,1);
    add_click(cx_close-br-3,cyb-br-3,(br+3)*2,(br+3)*2,A_CLOSE,slot,slot,L_WINDOW);
    fill_circle(cx_max,cyb,br,0xFF28CA42);
    draw_rect_outline(cx_max-br/2,cyb-br/2,br,br,0xFF0B4D16);
    add_click(cx_max-br-3,cyb-br-3,(br+3)*2,(br+3)*2,A_MAX,slot,slot,L_WINDOW);
    fill_circle(cx_min,cyb,br,0xFFFFBD2E);
    fill_rect(cx_min-br/2,cyb-1,br,2,0xFF7A5510);
    add_click(cx_min-br-3,cyb-br-3,(br+3)*2,(br+3)*2,A_MIN,slot,slot,L_WINDOW);
}

/* desktop / start / taskbar */
static void draw_desktop(void){
    if(!show_icons)return;
    int cellw=44*ts+30, cellh=46*ts+30;
    int box=22*ts+12;
    int per_col=((int)fb_height-task_h()-30)/cellh;
    if(per_col<1)per_col=1;
    if(per_col>5)per_col=5;
    for(int i=0;i<APP_COUNT;i++){
        int col=i/per_col, row=i%per_col;
        int x=16*ts+6+col*cellw, y=18*ts+10+row*cellh;
        fill_rrect(x,y,box,box,10*ts,app_defs[i].color);
        char gl[2]={app_defs[i].glyph,0};
        text(x+(box-text_w(gl))/2,y+(box-text_h())/2,gl,0xFFFFFFFF);
        int lw=text_w(app_defs[i].name);
        text_shadow(x+(box-lw)/2,y+box+6*ts,app_defs[i].name,0xFFFFFFFF);
        add_click(x-6,y-6,cellw,cellh,A_OPEN,i,-1,L_DESKTOP);
    }
}
static void draw_start_menu(void){
    if(!start_open)return;
    int mw=170*ts+60, mh=(44*ts+14)+APP_COUNT*(34*ts+12)+(34*ts+16)+16*ts;
    int mx=10*ts, my=(int)fb_height-task_h()-mh-10*ts;
    fill_rect_alpha(mx,my,mw,mh,0xFF0D1628,235);
    fill_rrect(mx,my,mw,mh,12*ts,0xFF101A2E);
    draw_rect_outline(mx,my,mw,mh,0xFF3A4A6A);
    int r=16*ts+6;
    fill_circle(mx+16*ts+r,my+16*ts+r,r,0xFF2F6FED);
    text(mx+16*ts+r-8*ts,my+16*ts+r-text_h()/2,"M",0xFFFFFFFF);
    text(mx+16*ts+2*r+10*ts,my+20*ts,"Meluis OS 17",0xFFFFFFFF);
    int y=my+44*ts+14;
    for(int i=0;i<APP_COUNT;i++){
        fill_rrect(mx+12*ts,y,26*ts+14,26*ts+14,8*ts,app_defs[i].color);
        char gl[2]={app_defs[i].glyph,0};
        text(mx+12*ts+(26*ts+14-text_w(gl))/2,y+(26*ts+14-text_h())/2,gl,0xFFFFFFFF);
        text(mx+52*ts+12,y+8*ts,app_defs[i].name,0xFFEAF0FF);
        add_click(mx,y-4,mw-16*ts,34*ts+8,A_OPEN,i,-1,L_START);
        y+=34*ts+12;
    }
    fill_rrect(mx+12*ts,y,mw-24*ts,34*ts+8,10*ts,0xFFB84A2B);
    {
        const char*lb="Lock screen";
        text(mx+(mw-text_w(lb))/2,y+(34*ts+8-text_h())/2,lb,0xFFFFFFFF);
    }
    add_click(mx+12*ts,y,mw-24*ts,34*ts+8,A_LOCK,0,-1,L_START);
}
static void draw_taskbar(void){
    int th=task_h(), y=(int)fb_height-th;
    fill_rect_alpha(0,y,(int)fb_width,th,0xFF0D1628,222);
    fill_rect(0,y,(int)fb_width,1,0xFF3A4A6A);
    int bw=70*ts+24, bh=18*ts+10;
    int sx=8*ts, sy=y+(th-bh)/2;
    fill_rrect(sx,sy,bw,bh,9*ts,start_open?0xFF5A9BFF:0xFF2F6FED);
    text(sx+(bw-text_w("Meluis"))/2,sy+(bh-text_h())/2,"Meluis",0xFFFFFFFF);
    add_click(sx,sy,bw,bh,A_START,0,-1,L_TASKBAR);
    int bx=sx+bw+10*ts;
    for(int i=0;i<zcount;i++){
        int slot=zorder[i]; Win*w=&wins[slot]; if(!w->open)continue;
        int ww2=90*ts+40;
        if(bx+ww2>(int)fb_width-140*ts)break;
        bool act=(focused==slot&&!w->min);
        fill_rrect(bx,sy,ww2,bh,9*ts,act?0xFF33507E:0xFF1B2947);
        text(bx+12*ts,sy+(bh-text_h())/2,w->title,act?0xFFFFFFFF:0xFFB9CCE8);
        add_click(bx,sy,ww2,bh,A_TASK,slot,-1,L_TASKBAR);
        bx+=ww2+8*ts;
    }
    char clock[16]; fmt_clock(clock);
    text((int)fb_width-text_w(clock)-14*ts,y+(th-text_h())/2,clock,0xFFE8F0FF);
}

/* cursor */
static const char*cursor_shape[16]={
"X...............","XX..............","X#X.............","X##X............",
"X###X...........","X####X..........","X#####X.........","X######X........",
"X#######X.......","X########X......","X#####XXXXX.....","X##X##X.........",
"X#X.X##X........","XX..X##X........","X....X##X.......","......XX........"};
static void draw_cursor(int x,int y){
    int s=ts;
    for(int j=0;j<16;j++)for(int i=0;i<16;i++){
        char c=cursor_shape[j][i]; uint32_t col=0;
        if(c=='X')col=0xFF000000; else if(c=='#')col=0xFFFFFFFF; else continue;
        for(int sy=0;sy<s;sy++)for(int sx=0;sx<s;sx++)put_pixel(x+i*s+sx,y+j*s+sy,col);
    }
}

/* ---------------- Phone UI (PixelOS-style shell) ---------------- */
static int phone_ts=1;
static void phone_rect(int*px,int*py,int*pw,int*ph){
    if(fb_height>fb_width){int m=8;*px=m;*py=m;*pw=(int)fb_width-2*m;*ph=(int)fb_height-2*m;}
    else{int m=10; *px=m; *py=m; *pw=(int)fb_width-2*m; *ph=(int)fb_height-2*m;}
}
static void phone_screen_rect(int*px,int*py,int*pw,int*ph){
    int bx,by,bw,bh; phone_rect(&bx,&by,&bw,&bh);
    int inset=(bw<500)?4:8;
    *px=bx+inset; *py=by+inset; *pw=bw-2*inset; *ph=bh-2*inset;
}
static int phone_status_h(void){return 18*phone_ts+12;}
static int phone_nav_h(void){return 20*phone_ts+14;}
static int ptext_w2(const char*s){return (int)strlen(s)*8*phone_ts;}
static void ptext2(int x,int y,const char*s,uint32_t c){
    if(phone_ts==2){int cx=x;while(*s){draw_char_aa(cx,y,*s,c);cx+=16;s++;}}
    else draw_string_px(x,y,s,c,1);
}
static void ptext_center(int x,int y,int w,const char*s,uint32_t c){ptext2(x+(w-ptext_w2(s))/2,y,s,c);}
static void ptext_n(int x,int y,const char*s,int maxchars,uint32_t c){
    for(int i=0;i<maxchars&&s[i];i++){char ch[2]={s[i],0};ptext2(x+i*8*phone_ts,y,ch,c);}
}
static int isqrt_int(int v){int r=0;while((r+1)*(r+1)<=v)r++;return r;}
static int phone_ease(void){
    int pn=phone_anim_p*100/14;
    int e=pn*pn*(300-2*pn)/10000;
    if(e<0)e=0; if(e>100)e=100;
    return e;
}
static int phone_lerp(int a,int b,int e){return a+(b-a)*e/100;}
static void phone_fallback_rect(int*rx,int*ry,int*rw,int*rh){
    int sx,sy,sw,sh; phone_screen_rect(&sx,&sy,&sw,&sh);
    int aw=70*phone_ts+20, ah=70*phone_ts+20;
    *rx=sx+(sw-aw)/2; *ry=sy+sh-ah-40*phone_ts; *rw=aw; *rh=ah;
}
static void start_phone_open(int app,bool src_valid,int sx,int sy,int sw,int sh){
    if(phone_trans!=PTR_NONE)return;
    anim_under_view=phone_view;
    anim_open_from_view=phone_view;
    phone_app=app; phone_view=PV_APP;
    int scrx,scry,scrw,scrh; phone_screen_rect(&scrx,&scry,&scrw,&scrh);
    if(anim_on){
        if(src_valid){
            int x1=sx<scrx?scrx:sx, y1=sy<scry?scry:sy;
            int x2=sx+sw>scrx+scrw?scrx+scrw:sx+sw;
            int y2=sy+sh>scry+scrh?scry+scrh:sy+sh;
            if(x2-x1>=16&&y2-y1>=16){
                anim_from_x=x1;anim_from_y=y1;anim_from_w=x2-x1;anim_from_h=y2-y1;
            }else{
                phone_fallback_rect(&anim_from_x,&anim_from_y,&anim_from_w,&anim_from_h);
            }
        }else{
            phone_fallback_rect(&anim_from_x,&anim_from_y,&anim_from_w,&anim_from_h);
        }
        anim_from_valid=true;
        phone_anim_p=0; phone_trans=PTR_OPEN;
    }else{
        anim_from_valid=false; phone_anim_p=14; phone_trans=PTR_NONE;
    }
    ui_dirty=true;
}
static void start_phone_close(int target_view){
    if(phone_view!=PV_APP){phone_view=target_view;return;}
    if(phone_trans!=PTR_NONE)return;
    anim_target_view=target_view;
    anim_under_view=(anim_open_from_view==PV_DRAWER)?PV_DRAWER:PV_HOME;
    if(anim_on){
        if(!anim_from_valid)phone_fallback_rect(&anim_from_x,&anim_from_y,&anim_from_w,&anim_from_h);
        anim_from_valid=true;
        phone_trans=PTR_CLOSE;
        if(phone_anim_p>14)phone_anim_p=14;
    }else{
        phone_view=target_view; phone_trans=PTR_NONE;
    }
    ui_dirty=true;
}
static void phone_icon(int x,int y,int sz,int app,const char*label,int label_h){
    (void)label_h;
    fill_rrect(x,y,sz,sz,sz*28/100,app_defs[app].color);
    int gs=sz/24; if(gs<2)gs=2; if(gs>6)gs=6;
    draw_char_px(x+(sz-8*gs)/2,y+(sz-16*gs)/2,app_defs[app].glyph,0xFFFFFFFF,gs);
    int lh=0;
    if(label){
        int ls=phone_ts;
        if((int)strlen(label)*8*ls>sz+16)ls=1;
        int lw=(int)strlen(label)*8*ls;
        draw_string_px(x+(sz-lw)/2,y+sz+5,label,dark_mode?0xFFEAF0FF:0xFFFFFFFF,ls);
        lh=16*ls+8;
    }
    add_click(x,y,sz,sz+lh,A_PHONE_OPEN,app,-1,L_WINDOW);
}
static void draw_phone_status(int sx,int sy,int sw){
    int sbh=phone_status_h();
    int cy=sy+sbh/2;
    char hm[6]; fmt_hm(hm);
    ptext2(sx+14*phone_ts,sy+(sbh-16*phone_ts)/2,hm,0xFFFFFFFF);
    int right=sx+sw-12*phone_ts;
    /* battery */
    int bw2=20*phone_ts+8, bh2=10*phone_ts+3;
    int bx=right-bw2, by=cy-bh2/2;
    draw_rect_outline(bx,by,bw2,bh2,0xFFFFFFFF);
    fill_rect(bx+bw2+1,cy-2*phone_ts,2*phone_ts+1,4*phone_ts,0xFFFFFFFF);
    int fillw=(bw2-4)*bat_pct/100; if(fillw<2)fillw=2;
    fill_rect(bx+2,by+2,fillw,bh2-4,bat_pct>20?0xFF2BD98A:0xFFFF5F57);
    char pct[8]; fmt_i64(pct,bat_pct); append_str(pct,"%");
    ptext2(bx-ptext_w2(pct)-6*phone_ts,sy+(sbh-16*phone_ts)/2,pct,0xFFFFFFFF);
    /* wifi arcs */
    int wx=bx-ptext_w2(pct)-6*phone_ts-16*phone_ts-6*phone_ts;
    int wy=cy+3*phone_ts;
    for(int r=7*phone_ts+2;r>=2;r-=5*phone_ts+1){
        for(int yy=-r;yy<=0;yy++)for(int xx=-r;xx<=r;xx++){
            int d2=xx*xx+yy*yy;
            if(d2>(r-1)*(r-1)&&d2<=r*r)put_pixel(wx+xx,wy+yy,0xFFFFFFFF);
        }
    }
    fill_circle(wx,wy,phone_ts+1,0xFFFFFFFF);
    /* signal bars */
    int gx=wx-18*phone_ts-8*phone_ts;
    for(int i=0;i<4;i++){
        int bh3=(4+i*3)*phone_ts;
        fill_rect(gx+i*(3*phone_ts+2),cy+5*phone_ts-bh3,2*phone_ts+1,bh3,0xFFFFFFFF);
    }
}
static void draw_phone_nav(int sx,int sy,int sw,int sh){
    int nh=phone_nav_h();
    int y=sy+sh-nh;
    fill_rect_alpha(sx,y,sw,nh,0xFF0D1628,205);
    int cy=y+nh/2;
    int a=7*phone_ts+2;
    /* back triangle */
    int cx1=sx+sw/6;
    for(int dy=-a;dy<=a;dy++){
        int xs=cx1-a+(dy<0?-dy:dy);
        fill_rect(xs,cy+dy,cx1+a-xs+1,1,0xFFFFFFFF);
    }
    add_click(sx,y,sw/3,nh,A_PHONE_BACK,0,-1,L_TASKBAR);
    /* home circle */
    int cx2=sx+sw/2;
    for(int yy=-a;yy<=a;yy++)for(int xx=-a;xx<=a;xx++){
        int d2=xx*xx+yy*yy;
        if(d2>(a-1)*(a-1)&&d2<=a*a)put_pixel(cx2+xx,cy+yy,0xFFFFFFFF);
    }
    add_click(sx+sw/3,y,sw/3,nh,A_PHONE_HOME,0,-1,L_TASKBAR);
    /* recents square */
    int cx3=sx+sw*5/6;
    draw_rect_outline(cx3-a,cy-a,2*a+1,2*a+1,0xFFFFFFFF);
    add_click(sx+sw*2/3,y,sw-sx-sw*2/3,nh,A_PHONE_RECENTS,0,-1,L_TASKBAR);
}
static void phone_search_pill(int x,int y,int w,int h){
    fill_rrect(x,y,w,h,h/2,dark_mode?0xFF25304A:0xFFFFFFFF);
    int cy=y+h/2, cx=x+18*phone_ts+6;
    int r=6*phone_ts+2;
    for(int yy=-r;yy<=r;yy++)for(int xx=-r;xx<=r;xx++){
        int d2=xx*xx+yy*yy;
        if(d2>(r-2)*(r-2)&&d2<=r*r)put_pixel(cx+xx,cy+yy,c_muted());
    }
    for(int i=0;i<r+4;i++)put_pixel(cx+r/2+i/2,cy+r/2+i/2,c_muted());
    ptext2(cx+16*phone_ts,y+(h-16*phone_ts)/2,"Telusuri",c_muted());
    fill_circle(x+w-18*phone_ts-8,cy,7*phone_ts+2,0xFF2F6FED);
    draw_string_px(x+w-18*phone_ts-12,cy-8,"o",0xFFFFFFFF,1);
    add_click(x,y,w,h,A_PHONE_SEARCH,0,-1,L_WINDOW);
}
static void draw_phone_home(int sx,int sy,int sw,int sh){
    int sbh=phone_status_h(), nh=phone_nav_h();
    int y0=sy+sbh, y1=sy+sh-nh;
    int pt=phone_ts;
    /* clock widget */
    char hm[6]; fmt_hm(hm);
    int big=sw/120; if(big<3)big=3; if(big>8)big=8;
    int wx=sx+16*pt, wy=y0+18*pt, ww=sw-32*pt;
    int wh=14*pt+16*big+(16*pt+10*pt)+12*pt;
    fill_rrect(wx,wy,ww,wh,16*pt,dark_mode?0xFF1B2536:0xFFEAF2FF);
    draw_string_px(wx+18*pt,wy+12*pt,hm,dark_mode?0xFFFFFFFF:0xFF162033,big);
    char date[48]; fmt_date(date);
    ptext2(wx+18*pt,wy+12*pt+16*big+8*pt,date,c_muted());
    fill_circle(wx+ww-28*pt-10,wy+22*pt+6,11*pt+4,0xFFFFB020);
    ptext2(wx+ww-64*pt,wy+34*pt+12,"27C",dark_mode?0xFFFFFFFF:0xFF162033);
    /* search */
    int sy2=wy+wh+16*pt, sh2=24*pt+12;
    phone_search_pill(sx+16*pt,sy2,sw-32*pt,sh2);
    /* app grid */
    static const int grid_apps[6]={APP_FILES,APP_TERMINAL,APP_NOTES,APP_CALC,APP_SETTINGS,APP_ABOUT};
    static const char*grid_labels[6]={"Files","Terminal","Notes","Calc","Settings","About"};
    int marginx=18*pt, gap=10*pt+4;
    int cellw=(sw-2*marginx-3*gap)/4;
    int iconh=cellw*82/100;
    int gy=sy2+sh2+22*pt;
    for(int i=0;i<6;i++){
        int col=i%4,row=i/4;
        int cx=sx+marginx+col*(cellw+gap);
        int cyy=gy+row*(iconh+16+14*pt);
        /* phone_icon draws a square; shrink visually via square cell then label */
        phone_icon(cx,cyy,cellw,grid_apps[i],grid_labels[i],20);
        (void)iconh;
    }
    int gy2=gy+2*(cellw+20+14*pt);
    /* page dots */
    int dcx=sx+sw/2;
    fill_circle(dcx-14*pt,gy2+6*pt,3*pt+1,0xFFFFFFFF);
    for(int yy=-3*pt-1;yy<=3*pt+1;yy++)for(int xx=-3*pt-1;xx<=3*pt+1;xx++){
        int d2=xx*xx+yy*yy; int rr=3*pt+1;
        if(d2>(rr-2)*(rr-2)&&d2<=rr*rr)put_pixel(dcx+14*pt+xx,gy2+6*pt+yy,0xFFFFFFFF);
    }
    /* drawer button */
    int dw2=110*pt+50, dh2=22*pt+10;
    int dwy=gy2+18*pt;
    if(dwy+dh2<y1-70*pt){
        fill_rrect(dcx-dw2/2,dwy,dw2,dh2,dh2/2,dark_mode?0xFF25304A:0xFFFFFFFF);
        for(int r2=0;r2<3;r2++)for(int c2=0;c2<3;c2++)
            fill_circle(dcx-dw2/2+16*pt+c2*(5*pt+2),dwy+8*pt+r2*(5*pt+2),2*pt+1,c_muted());
        ptext2(dcx-dw2/2+32*pt,dwy+(dh2-16*pt)/2,"Semua aplikasi",dark_mode?0xFFFFFFFF:0xFF162033);
        add_click(dcx-dw2/2,dwy,dw2,dh2,A_PHONE_DRAWER,0,-1,L_WINDOW);
    }
    /* dock */
    int dockh=44*pt+38, docky=y1-dockh-10*pt;
    fill_rrect(sx+14*pt,docky,sw-28*pt,dockh,20*pt,dark_mode?0xFF1B2536:0xFFEAF2FF);
    static const int dock_apps[4]={APP_FILES,APP_TERMINAL,APP_NOTES,APP_SETTINGS};
    int dsz=36*pt+16;
    int totalw=4*dsz+3*(16*pt+6);
    int dx0=sx+(sw-totalw)/2;
    for(int i=0;i<4;i++)phone_icon(dx0+i*(dsz+16*pt+6),docky+(dockh-dsz)/2,dsz,dock_apps[i],NULL,0);
}
static void draw_phone_drawer(int sx,int sy,int sw,int sh){
    int sbh=phone_status_h(), nh=phone_nav_h();
    int y0=sy+sbh, y1=sy+sh-nh;
    fill_rect(sx,y0,sw,y1-y0,c_win_bg());
    int pt=phone_ts;
    ptext2(sx+16*pt,y0+12*pt,"Semua aplikasi",c_text());
    phone_search_pill(sx+16*pt,y0+16*pt+22*pt,sw-32*pt,24*pt+12);
    static const char*labels[APP_COUNT]={"Welcome","Settings","Notes","Calc","About","Files","Terminal"};
    int marginx=18*pt, gap=10*pt+4;
    int cellw=(sw-2*marginx-3*gap)/4;
    int gy=y0+16*pt+22*pt+24*pt+12+22*pt;
    for(int i=0;i<APP_COUNT;i++){
        int col=i%4,row=i/4;
        phone_icon(sx+marginx+col*(cellw+gap),gy+row*(cellw+20+14*pt),cellw,i,labels[i],20);
    }
}
static void draw_phone_recents(int sx,int sy,int sw,int sh){
    int sbh=phone_status_h(), nh=phone_nav_h();
    int y0=sy+sbh, y1=sy+sh-nh;
    fill_rect(sx,y0,sw,y1-y0,c_win_bg());
    int pt=phone_ts;
    ptext2(sx+16*pt,y0+12*pt,"Terakhir dibuka",c_text());
    if(phone_app>=0){
        int cy=y0+16*pt+text_h()+18*pt;
        int cw=sw-32*pt, ch=44*pt+30;
        fill_rrect(sx+16*pt,cy,cw,ch,16*pt,c_panel());
        phone_icon(sx+28*pt,cy+(ch-(36*pt+16))/2,36*pt+16,phone_app,NULL,0);
        ptext2(sx+28*pt+52*pt+12,cy+(ch-16*pt)/2,app_defs[phone_app].name,c_text());
        add_click(sx+16*pt,cy,cw,ch,A_PHONE_OPEN,phone_app,-1,L_WINDOW);
    }else{
        ptext2(sx+16*pt,y0+16*pt+text_h()+18*pt,"Belum ada aplikasi. Buka dari Home.",c_muted());
    }
    (void)y1;
}
static void content_phone_welcome(int ix,int iy,int iw,int ih){
    int pt=phone_ts;
    draw_string_px(ix,iy,"Halo!",c_text(),pt==2?2:2);
    int y=iy+32*pt+10*pt;
    ptext2(ix,y,"Selamat datang di Meluis OS.",c_muted()); y+=16*pt+8*pt;
    ptext2(ix,y,"Ketuk aplikasi untuk membukanya.",c_muted()); y+=16*pt+8*pt;
    ptext2(ix,y,"Tombol bawah: kembali / home / recent.",c_muted()); y+=16*pt+16*pt;
    int bh=24*pt+12;
    const int apps[3]={APP_TERMINAL,APP_FILES,APP_SETTINGS};
    const char*labels[3]={"Terminal","Files","Settings"};
    for(int i=0;i<3;i++){
        draw_button(ix,y,iw,bh,labels[i],i==0,A_PHONE_OPEN,apps[i],-1,L_WINDOW);
        y+=bh+12*pt;
    }
    (void)ih;
}
static void content_phone_settings(int ix,int iy,int iw,int ih){
    int pt=phone_ts;
    struct PRow{const char*label; int setting;} rows[6]={
        {"Wallpaper",0},{"Mode gelap",1},{"Animasi",2},
        {"Password",4},{"Kunci layar",5},{"Tampilan",6},
    };
    const char*vals[6];
    vals[0]=themes[theme_idx].name;
    vals[1]=dark_mode?"ON":"OFF";
    vals[2]=anim_on?"ON":"OFF";
    vals[3]="Atur";
    vals[4]="";
    long long dummy=0; (void)dummy;
    vals[5]="HP";
    int row_h=30*pt+16;
    for(int i=0;i<6;i++){
        int ry=iy+i*(row_h+10*pt);
        fill_rrect(ix,ry,iw,row_h,14*pt,c_panel());
        ptext2(ix+16*pt,ry+(row_h-16*pt)/2,rows[i].label,c_text());
        int vw=ptext_w2(vals[i]);
        ptext2(ix+iw-24*pt-vw,ry+(row_h-16*pt)/2,vals[i],0xFF2F6FED);
        if(i<=2)add_click(ix,ry,iw,row_h,A_SETTING,rows[i].setting,-1,L_WINDOW);
        else if(i==3)add_click(ix,ry,iw,row_h,A_SETTING,4,-1,L_WINDOW);
        else if(i==4)add_click(ix,ry,iw,row_h,A_LOCK,0,-1,L_WINDOW);
        else add_click(ix,ry,iw,row_h,A_SETTING,6,-1,L_WINDOW);
    }
    int fy=iy+6*(row_h+10*pt)+16*pt;
    if(pw_edit){
        char dots[40]=""; int di=0; while(di<pw_input_len&&di<32){dots[di]='*';di++;} dots[di]=0;
        char pl[96]="Password baru: "; append_str(pl,dots);
        ptext2(ix,fy,pl,c_text());
        ptext2(ix,fy+16*pt+8*pt,"Enter = simpan password",c_muted());
    }
    (void)ih;
}
static void content_phone_terminal(int ix,int iy,int iw,int ih){
    fill_rrect(ix,iy,iw,ih,10*phone_ts,0xFF10233F);
    draw_rect_outline(ix,iy,iw,ih,c_border());
    int pt=phone_ts;
    int lh=16*pt+4*pt;
    int visible=(ih-16*pt)/lh;
    int start=term_count-visible; if(start<0)start=0;
    int maxchars=iw/(8*pt);
    for(int i=start;i<term_count;i++){
        int yy=iy+8*pt+(i-start)*lh;
        if(yy+16*pt>iy+ih-4*pt)break;
        ptext_n(ix+10*pt,yy,term_lines[i],maxchars,0xFFCFFFE0);
    }
}
static void content_phone_about(int ix,int iy,int iw,int ih){
    int pt=phone_ts;
    int r=26*pt+10;
    fill_circle(ix+r,iy+r,r,0xFF2F6FED);
    draw_string_px(ix+r-8,iy+r-16,"M",0xFFFFFFFF,2);
    int y=iy+2*r+22*pt;
    ptext2(ix,y,"Meluis OS 17",c_text()); y+=16*pt+10*pt;
    ptext2(ix,y,"Tampilan: Phone (PixelOS-style)",c_muted()); y+=16*pt+10*pt;
    char res[32]; fmt_res(res);
    char l1[48]="Layar: "; append_str(l1,res);
    ptext2(ix,y,l1,c_muted()); y+=16*pt+10*pt;
    char hm[6]; fmt_hm(hm);
    char l2[32]="Jam: "; append_str(l2,hm);
    ptext2(ix,y,l2,c_muted()); y+=16*pt+10*pt;
    char l3[32]="Baterai: "; char bp[8]; fmt_i64(bp,bat_pct); append_str(l3,bp); append_str(l3,"%");
    ptext2(ix,y,l3,c_muted());
    (void)iw;(void)ih;
}
static void draw_phone_app(int sx,int sy,int sw,int sh){
    int sbh=phone_status_h(), nh=phone_nav_h();
    int pt=phone_ts;
    int top=sy+sbh, bottom=sy+sh-nh;
    fill_rect(sx,top,sw,bottom-top,c_win_bg());
    int abh=24*pt+14;
    /* app bar */
    int bcx=sx+16*pt+10*pt;
    fill_circle(bcx,top+abh/2,11*pt+3,c_panel());
    draw_string_px(bcx-4*pt,top+abh/2-8*pt,"<",c_text(),pt);
    add_click(sx+4*pt,top,44*pt+12,abh,A_PHONE_BACK,0,-1,L_WINDOW);
    ptext2(bcx+22*pt,top+(abh-16*pt)/2,app_defs[phone_app].name,c_text());
    int lcx=sx+sw-16*pt-10*pt;
    fill_circle(lcx,top+abh/2,11*pt+3,c_panel());
    draw_string_px(lcx-4*pt,top+abh/2-8*pt,"L",c_text(),pt);
    add_click(sx+sw-44*pt-12,top,44*pt+12,abh,A_LOCK,0,-1,L_WINDOW);
    fill_rect(sx,top+abh,sw,1,c_border());
    int ix=sx+12*pt, iy=top+abh+12*pt, iw=sw-24*pt, ih=bottom-iy-12*pt;
    if(iw<40||ih<40)return;
    if(fb_width>fb_height){
        /* landscape: reuse the wide desktop contents, filling the screen */
        int cix=ix, ciw=iw;
        if(phone_app==APP_CALC){
            ciw=300*pt+60; if(ciw>iw)ciw=iw;
            cix=sx+(sw-ciw)/2;
        }
        switch(phone_app){
            case APP_WELCOME:content_welcome(&wins[0],cix,iy,ciw,ih);break;
            case APP_SETTINGS:content_settings(&wins[0],cix,iy,ciw,ih);break;
            case APP_NOTES:content_notes(&wins[0],cix,iy,ciw,ih);break;
            case APP_CALC:content_calc(&wins[0],cix,iy,ciw,ih);break;
            case APP_ABOUT:content_about(&wins[0],cix,iy,ciw,ih);break;
            case APP_FILES:content_files(&wins[0],cix,iy,ciw,ih);break;
            case APP_TERMINAL:content_terminal(&wins[0],cix,iy,ciw,ih);break;
            default:break;
        }
        /* re-register clicks from the wide contents to the phone layer */
        return;
    }
    switch(phone_app){
        case APP_WELCOME:content_phone_welcome(ix,iy,iw,ih);break;
        case APP_SETTINGS:content_phone_settings(ix,iy,iw,ih);break;
        case APP_NOTES:content_notes(&wins[0],ix,iy,iw,ih);break;
        case APP_CALC:content_calc(&wins[0],ix,iy,iw,ih);break;
        case APP_ABOUT:content_phone_about(ix,iy,iw,ih);break;
        case APP_FILES:content_files(&wins[0],ix,iy,iw,ih);break;
        case APP_TERMINAL:content_phone_terminal(ix,iy,iw,ih);break;
        default:break;
    }
}
static void draw_phone_lock_screen(int sx,int sy,int sw,int sh){
    int pt=phone_ts;
    fill_rect_alpha(sx,sy,sw,sh,0x000000,150);
    int cx=sx+sw/2;
    int r=26*pt+10;
    int cy=sy+sh/4;
    fill_circle(cx,cy,r,0xFF2F6FED);
    draw_string_px(cx-8,cy-16,"M",0xFFFFFFFF,2);
    char hm[6]; fmt_hm(hm);
    int big=sw/90; if(big<3)big=3; if(big>8)big=8;
    int ty=cy+r+22*pt;
    draw_string_px(cx-(int)strlen(hm)*8*big/2,ty,hm,0xFFFFFFFF,big);
    char date[48]; fmt_date(date);
    ptext_center(sx,ty+16*big+10*pt,sw,date,0xFFEAF0FF);
    int by=ty+16*big+10*pt+16*pt+24*pt;
    int bw2=sw-56*pt; if(bw2>240*pt+40)bw2=240*pt+40;
    int bh=26*pt+12;
    int bx=cx-bw2/2;
    fill_rrect(bx,by,bw2,bh,12*pt,0xFF101A2E);
    draw_rect_outline(bx,by,bw2,bh,lock_failed?0xFFE05A5A:0xFF5A7AB0);
    if(pw_attempt_len==0){
        ptext2(bx+14*pt,by+(bh-16*pt)/2,"Password",0xFF8A9AB5);
    }else{
        int dx=bx+14*pt;
        for(int i=0;i<pw_attempt_len;i++){draw_char_px(dx,by+(bh-16*pt)/2,'*',0xFFFFFFFF,pt);dx+=8*pt;}
    }
    if(lock_failed)ptext_center(sx,by+bh+12*pt,sw,"Password salah, coba lagi",0xFFFF8A8A);
    ptext_center(sx,by+bh+12*pt+22*pt,sw,"Enter untuk membuka - default: 1234",0xFFB9CCE8);
}
static void draw_lock(void);
static void draw_phone_home_land(int sx,int sy,int sw,int sh){
    int sbh=phone_status_h(), nh=phone_nav_h();
    int y0=sy+sbh, y1=sy+sh-nh;
    int pt=phone_ts;
    int mx=28*pt, gap=20*pt+8;
    int ww=(sw-2*mx-gap)/2;
    char hm[6]; fmt_hm(hm);
    int big=sw/220; if(big<4)big=4; if(big>10)big=10;
    int wh=18*pt+16*big+16*pt+10*pt+14*pt;
    int wy=y0+22*pt;
    int wx=sx+mx;
    fill_rrect(wx,wy,ww,wh,16*pt,dark_mode?0xFF1B2536:0xFFEAF2FF);
    draw_string_px(wx+22*pt,wy+16*pt,hm,dark_mode?0xFFFFFFFF:0xFF162033,big);
    char date[48]; fmt_date(date);
    ptext2(wx+22*pt,wy+16*pt+16*big+8*pt,date,c_muted());
    fill_circle(wx+ww-30*pt-10,wy+24*pt+6,12*pt+4,0xFFFFB020);
    ptext2(wx+ww-68*pt,wy+38*pt+12,"27C",dark_mode?0xFFFFFFFF:0xFF162033);
    int pillh=30*pt+16;
    phone_search_pill(wx+ww+gap,wy+(wh-pillh)/2,ww,pillh);
    /* dock geometry (reserve space first) */
    int dsz=40*pt+14, dockh=dsz+24*pt;
    int docky=y1-dockh-14*pt;
    /* app grid: one row of six, big icons */
    static const int grid_apps[6]={APP_FILES,APP_TERMINAL,APP_NOTES,APP_CALC,APP_SETTINGS,APP_ABOUT};
    static const char*grid_labels[6]={"Files","Terminal","Notes","Calc","Settings","About"};
    int gy=wy+wh+30*pt;
    int gapg=16*pt+8;
    int sz=(sw-2*mx-5*gapg)/6;
    int maxsz=84*pt+24;
    if(sz>maxsz)sz=maxsz;
    int minsz=54*pt+16; if(sz<minsz)sz=minsz;
    int totalw=6*sz+5*gapg;
    int gx=sx+(sw-totalw)/2;
    for(int i=0;i<6;i++)
        phone_icon(gx+i*(sz+gapg),gy,sz,grid_apps[i],grid_labels[i],0);
    /* page dots + drawer button */
    int dy2=gy+sz+22*pt+18*pt;
    int dcx=sx+sw/2;
    fill_circle(dcx-14*pt,dy2,3*pt+1,0xFFFFFFFF);
    for(int yy=-3*pt-1;yy<=3*pt+1;yy++)for(int xx=-3*pt-1;xx<=3*pt+1;xx++){
        int d2=xx*xx+yy*yy; int rr=3*pt+1;
        if(d2>(rr-2)*(rr-2)&&d2<=rr*rr)put_pixel(dcx+14*pt+xx,dy2+yy,0xFFFFFFFF);
    }
    int dw2=120*pt+60, dh2=24*pt+12;
    int dwy2=dy2+16*pt;
    if(dwy2+dh2<docky-10*pt){
        fill_rrect(dcx-dw2/2,dwy2,dw2,dh2,dh2/2,dark_mode?0xFF25304A:0xFFFFFFFF);
        for(int r2=0;r2<3;r2++)for(int c2=0;c2<3;c2++)
            fill_circle(dcx-dw2/2+16*pt+c2*(5*pt+2),dwy2+9*pt+r2*(5*pt+2),2*pt+1,c_muted());
        ptext2(dcx-dw2/2+34*pt,dwy2+(dh2-16*pt)/2,"Semua aplikasi",dark_mode?0xFFFFFFFF:0xFF162033);
        add_click(dcx-dw2/2,dwy2,dw2,dh2,A_PHONE_DRAWER,0,-1,L_WINDOW);
    }
    /* dock */
    fill_rrect(sx+mx,docky,sw-2*mx,dockh,20*pt,dark_mode?0xFF1B2536:0xFFEAF2FF);
    static const int dock_apps[4]={APP_FILES,APP_TERMINAL,APP_NOTES,APP_SETTINGS};
    int totald=4*dsz+3*(16*pt+6);
    int dx0=sx+(sw-totald)/2;
    for(int i=0;i<4;i++)phone_icon(dx0+i*(dsz+16*pt+6),docky+(dockh-dsz)/2,dsz,dock_apps[i],NULL,0);
}
static void draw_phone_drawer_land(int sx,int sy,int sw,int sh){
    int sbh=phone_status_h(), nh=phone_nav_h();
    int y0=sy+sbh, y1=sy+sh-nh;
    fill_rect(sx,y0,sw,y1-y0,c_win_bg());
    int pt=phone_ts;
    ptext2(sx+28*pt,y0+16*pt,"Semua aplikasi",c_text());
    int pillw=360*pt+40; if(pillw>sw-56*pt)pillw=sw-56*pt;
    phone_search_pill(sx+(sw-pillw)/2,y0+16*pt+26*pt,pillw,26*pt+14);
    static const char*labels[APP_COUNT]={"Welcome","Settings","Notes","Calc","About","Files","Terminal"};
    int gapg=16*pt+8;
    int sz=(sw-56*pt-6*gapg)/7;
    int maxsz=84*pt+24; if(sz>maxsz)sz=maxsz;
    int minsz=54*pt+16; if(sz<minsz)sz=minsz;
    int totalw=7*sz+6*gapg;
    int gx=sx+(sw-totalw)/2;
    int gy=y0+16*pt+26*pt+26*pt+14+30*pt;
    for(int i=0;i<APP_COUNT;i++)
        phone_icon(gx+i*(sz+gapg),gy,sz,i,labels[i],0);
}
static void draw_phone_shell(void){
    int px,py,pw,ph;
    phone_rect(&px,&py,&pw,&ph);
    phone_ts=(pw>=600)?2:1;
    int pt=phone_ts;
    if(py>2)fill_rect_alpha(0,0,(int)fb_width,(int)fb_height,0x000000,80);
    /* side buttons */
    if(px>10){
        fill_rect(px-4,py+ph/5,4,ph/9,0xFF22262E);
        fill_rect(px+pw,py+ph/6,4,ph/12,0xFF22262E);
    }
    int radius=18*pt+10;
    fill_rrect(px,py,pw,ph,radius,0xFF111318);
    int sx,sy,sw,sh;
    phone_screen_rect(&sx,&sy,&sw,&sh);
    /* screen wallpaper gradient */
    const Theme*th=&themes[theme_idx];
    for(int y=sy;y<sy+sh;y++){
        int t=(y-sy)*255/(sh?sh:1);
        uint32_t r=(((th->bottom>>16)&255)-((th->top>>16)&255))*t/255+((th->top>>16)&255);
        uint32_t g=(((th->bottom>>8)&255)-((th->top>>8)&255))*t/255+((th->top>>8)&255);
        uint32_t b=(((th->bottom)&255)-((th->top)&255))*t/255+((th->top)&255);
        fill_rect(sx,y,sw,1,0xFF000000u|(r<<16)|(g<<8)|b);
    }
    fill_circle_alpha(sx+sw*4/5,sy+sh/5,pw/3,th->blob1,42);
    fill_circle_alpha(sx+sw/5,sy+sh*4/5,pw/3,th->blob2,36);
    /* rounded screen corners: mask outside circle with bezel color */
    int R=14*pt+8;
    const int cen[4][2]={{sx+R,sy+R},{sx+sw-R-1,sy+R},{sx+R,sy+sh-R-1},{sx+sw-R-1,sy+sh-R-1}};
    const int cor[4][2]={{sx,sy},{sx+sw-R,sy},{sx,sy+sh-R},{sx+sw-R,sy+sh-R}};
    for(int i=0;i<4;i++)
        for(int yy=cor[i][1];yy<cor[i][1]+R;yy++)
            for(int xx=cor[i][0];xx<cor[i][0]+R;xx++){
                int dx=xx-cen[i][0],dy=yy-cen[i][1];
                if(dx*dx+dy*dy>R*R)put_pixel(xx,yy,0xFF111318);
            }
    /* punch-hole camera (top-center portrait, top-left landscape) */
    {
        int camx=(fb_width>fb_height)?(sx+18*pt+6):(sx+sw/2);
        fill_circle(camx,sy+9*pt+5,4*pt+2,0xFF000000);
        fill_circle(camx-1,sy+9*pt+4,pt+1,0xFF2F6FED);
    }
    /* content clipped to screen */
    clip_on=true; clip_x0=sx; clip_y0=sy; clip_x1=sx+sw; clip_y1=sy+sh;
    if(locked){
        if(fb_width>fb_height)draw_lock();
        else draw_phone_lock_screen(sx,sy,sw,sh);
    }else if(phone_view==PV_HOME){
        if(fb_width>fb_height)draw_phone_home_land(sx,sy,sw,sh);
        else draw_phone_home(sx,sy,sw,sh);
    }else if(phone_view==PV_DRAWER){
        if(fb_width>fb_height)draw_phone_drawer_land(sx,sy,sw,sh);
        else draw_phone_drawer(sx,sy,sw,sh);
    }else if(phone_view==PV_RECENTS){
        draw_phone_recents(sx,sy,sw,sh);
    }else if(phone_view==PV_APP&&phone_app>=0){
        if(phone_trans!=PTR_NONE&&anim_on&&anim_from_valid){
            /* icon under the expanding/shrinking app card */
            if(anim_under_view==PV_DRAWER){
                if(fb_width>fb_height)draw_phone_drawer_land(sx,sy,sw,sh);
                else draw_phone_drawer(sx,sy,sw,sh);
            }
            else if(anim_under_view==PV_RECENTS)draw_phone_recents(sx,sy,sw,sh);
            else{
                if(fb_width>fb_height)draw_phone_home_land(sx,sy,sw,sh);
                else draw_phone_home(sx,sy,sw,sh);
            }
            int e=phone_ease();
            int ax=phone_lerp(anim_from_x,sx,e);
            int ay=phone_lerp(anim_from_y,sy,e);
            int aw=phone_lerp(anim_from_w,sw,e);
            int ah=phone_lerp(anim_from_h,sh,e);
            if(aw<8)aw=8; if(ah<8)ah=8;
            /* block clicks with an invisible card on top during transition */
            add_click(ax,ay,aw,ah,A_PHONE_HOME,0,-1,L_TASKBAR);
            clip_x0=ax; clip_y0=ay; clip_x1=ax+aw; clip_y1=ay+ah;
            int r_from=anim_from_w*28/100;
            if(r_from>ah/2)r_from=ah/2;
            int rad=phone_lerp(r_from,18*pt+10,e);
            fill_rrect(ax,ay,aw,ah,rad,c_win_bg());
            int offy=(100-e)*30/100;
            int offx=(100-e)*16/100;
            draw_phone_app(sx+offx,sy+offy,sw,sh);
            clip_x0=sx; clip_y0=sy; clip_x1=sx+sw; clip_y1=sy+sh;
        }else{
            draw_phone_app(sx,sy,sw,sh);
        }
    }
    if(!locked)draw_phone_status(sx,sy,sw);
    if(!locked)draw_phone_nav(sx,sy,sw,sh);
    clip_on=false;
}

/* lock screen */
static void draw_lock(void){
    fill_rect_alpha(0,0,(int)fb_width,(int)fb_height,0x000000,150);
    int cx=(int)fb_width/2;
    int r=30*ts+14;
    int cy=(int)fb_height/3;
    fill_circle(cx,cy,r,0xFF2F6FED);
    text(cx-8*ts,cy-text_h()/2,"M",0xFFFFFFFF);
    const char*nm="Meluis OS 17";
    text(cx-text_w(nm)/2,cy+r+16*ts,nm,0xFFFFFFFF);
    char clock[16]; fmt_clock(clock);
    int bs=(ts==2)?6:4;
    int clock_y=cy+r+16*ts+text_h()+18*ts;
    draw_string_px(cx-(int)strlen(clock)*8*bs/2,clock_y,clock,0xFFFFFFFF,bs);
    int by=clock_y+16*bs+26*ts;
    int box_w=170*ts+60, box_h=24*ts+14;
    int bx=cx-box_w/2;
    fill_rrect(bx,by,box_w,box_h,10*ts,0xFF101A2E);
    draw_rect_outline(bx,by,box_w,box_h,lock_failed?0xFFE05A5A:0xFF5A7AB0);
    if(pw_attempt_len==0){
        text(bx+14*ts,by+(box_h-text_h())/2,"Password",0xFF8A9AB5);
    }else{
        int dx=bx+14*ts;
        for(int i=0;i<pw_attempt_len;i++){draw_char_px(dx,by+(box_h-16)/2,'*',0xFFFFFFFF,1);dx+=8*ts;}
    }
    if(lock_failed){
        const char*em="Password salah, coba lagi";
        text(cx-text_w(em)/2,by+box_h+12*ts,em,0xFFFF8A8A);
    }
    const char*hint="Ketik password lalu Enter - default: 1234";
    text(cx-text_w(hint)/2,by+box_h+12*ts+text_h()+8*ts,hint,0xFFB9CCE8);
}

/* compositor */
static void present(void){
    if(!use_backbuf)return;
    for(uint64_t y=0;y<fb_height;y++){
        uint32_t*d=&fb_ptr[y*fb_pitch_pixels];
        uint32_t*s=&backbuf[y*fb_width];
        for(uint64_t x=0;x<fb_width;x++)d[x]=s[x];
    }
}
static void render_frame(void){
    click_count=0;
    if(use_backbuf){
        scr=backbuf; scr_pitch=fb_width;
        for(uint64_t y=0;y<fb_height;y++){
            uint32_t*d=&backbuf[y*fb_width];
            uint32_t*s=&wallbuf[y*fb_width];
            for(uint64_t x=0;x<fb_width;x++)d[x]=s[x];
        }
    }else{
        scr=fb_ptr; scr_pitch=fb_pitch_pixels;
        draw_wallpaper();
    }
    if(locked&&!phone_mode){
        draw_lock();
        draw_cursor(mouse_x,mouse_y);
        present();
        return;
    }
    if(phone_mode){
        draw_phone_shell();
        draw_cursor(mouse_x,mouse_y);
        present();
        return;
    }
    draw_desktop();
    for(int i=0;i<zcount;i++)draw_window(&wins[zorder[i]],zorder[i]);
    draw_start_menu();
    draw_taskbar();
    draw_cursor(mouse_x,mouse_y);
    present();
}

/* input processing */
static void handle_settings(int idx){
    switch(idx){
        case 0:theme_idx=(theme_idx+1)%4; render_wallpaper_cache(); break;
        case 1:dark_mode=!dark_mode; break;
        case 2:anim_on=!anim_on; if(!anim_on)for(int i=0;i<8;i++)wins[i].anim=14; break;
        case 3:show_icons=!show_icons; break;
        case 4:pw_edit=true; pw_input_len=0; pw_input[0]=0; break;
        case 5:locked=true; pw_attempt_len=0; pw_attempt[0]=0; lock_failed=false; break;
        case 6:phone_mode=!phone_mode; if(phone_mode){phone_view=PV_HOME;phone_app=-1;} break;
    }
    ui_dirty=true;
}
static void handle_click(int x,int y){
    if(locked)return;
    int top=phone_mode?-1:top_win_at(x,y);
    for(int i=click_count-1;i>=0;i--){
        Click*c=&clicks[i];
        if(!hit_click(c,x,y))continue;
        if(c->win>=0&&top>=0&&c->win!=top)continue;
        if(c->layer==L_DESKTOP&&top>=0)continue;
        last_click_x=c->x; last_click_y=c->y; last_click_w=c->w; last_click_h=c->h;
        switch(c->action){
            case A_OPEN:
                if(phone_mode){
                    if(phone_trans==PTR_NONE)start_phone_open(c->param,true,last_click_x,last_click_y,last_click_w,last_click_h);
                }else open_app(c->param);
                start_open=false; break;
            case A_START:start_open=!start_open; break;
            case A_CLOSE:close_win(c->param); break;
            case A_MIN:wins[c->param].min=true; if(focused==c->param)focused=-1; break;
            case A_MAX:focus_win(c->param); toggle_max(c->param); break;
            case A_TASK:
                if(focused==c->param&&!wins[c->param].min){wins[c->param].min=true;focused=-1;}
                else focus_win(c->param);
                break;
            case A_SETTING:if(c->win>=0)focus_win(c->win); handle_settings(c->param); break;
            case A_CALC:if(c->win>=0)focus_win(c->win); calc_key((char)c->param); break;
            case A_LOCK:locked=true; pw_attempt_len=0; pw_attempt[0]=0; lock_failed=false; start_open=false; break;
            case A_EXPL_BACK:{
                int len=(int)strlen(expl_dir); int pos=-1;
                for(int i=len-1;i>=0;i--)if(expl_dir[i]=='/'){pos=i;break;}
                if(pos<=0)str_copy(expl_dir,"/"); else expl_dir[pos]=0;
                expl_sel=-1; break;
            }
            case A_EXPL_OPEN:{
                VEntry*e=&vfs[c->param];
                if(e->is_dir){str_copy(expl_dir,e->path); expl_sel=-1;}
                else expl_sel=c->param;
                break;
            }
            case A_EXPL_OPEN_FILE:{
                VEntry*e=&vfs[c->param];
                if(!e->is_img){
                    int i=0;
                    while(e->content[i]&&i<(int)sizeof(notes_buf)-1){notes_buf[i]=e->content[i];i++;}
                    notes_buf[i]=0; notes_len=i;
                    str_copy(notes_path,e->path);
                    if(phone_mode)start_phone_open(APP_NOTES,true,last_click_x,last_click_y,last_click_w,last_click_h);
                    else open_app(APP_NOTES);
                }
                break;
            }
            case A_NOTES_SAVE:if(c->win>=0)focus_win(c->win); notes_save(); break;
            case A_PHONE_OPEN:
                if(phone_trans==PTR_NONE)start_phone_open(c->param,true,last_click_x,last_click_y,last_click_w,last_click_h);
                start_open=false; break;
            case A_PHONE_BACK:
                if(phone_trans==PTR_NONE){
                    if(phone_view==PV_APP)start_phone_close(PV_HOME);
                    else phone_view=PV_HOME;
                }
                break;
            case A_PHONE_HOME:
                if(phone_trans==PTR_NONE){
                    if(phone_view==PV_APP)start_phone_close(PV_HOME);
                    else phone_view=PV_HOME;
                }
                break;
            case A_PHONE_DRAWER:if(phone_trans==PTR_NONE)phone_view=PV_DRAWER; break;
            case A_PHONE_RECENTS:
                if(phone_trans==PTR_NONE){
                    if(phone_view==PV_APP)start_phone_close(PV_RECENTS);
                    else phone_view=PV_RECENTS;
                }
                break;
            case A_PHONE_SEARCH:
                if(phone_trans==PTR_NONE)start_phone_open(APP_TERMINAL,true,last_click_x,last_click_y,last_click_w,last_click_h);
                break;
            default:break;
        }
        ui_dirty=true; return;
    }
    if(start_open)start_open=false;
    if(top>=0){
        focus_win(top);
        Win*w=&wins[top];
        if(y>=w->y&&y<w->y+title_h()&&!w->max){
            dragging=top; drag_off_x=x-w->tx; drag_off_y=y-w->ty;
        }
    }else{
        focused=-1;
    }
    ui_dirty=true;
}
static void process_key(char ch){
    if(locked){
        if(ch=='\n'){
            if(str_eq(pw_attempt,password_buf)){locked=false;lock_failed=false;}
            else lock_failed=true;
            pw_attempt_len=0; pw_attempt[0]=0;
        }else if(ch=='\b'){
            if(pw_attempt_len>0)pw_attempt[--pw_attempt_len]=0;
        }else if(ch==27){
            pw_attempt_len=0; pw_attempt[0]=0;
        }else if(ch>=32&&ch<127&&pw_attempt_len<31){
            pw_attempt[pw_attempt_len++]=ch; pw_attempt[pw_attempt_len]=0;
        }
        ui_dirty=true;
        return;
    }
    if(pw_edit&&((focused>=0&&wins[focused].open&&wins[focused].app==APP_SETTINGS)||(phone_mode&&phone_view==PV_APP&&phone_app==APP_SETTINGS))){
        if(ch=='\n'){
            if(pw_input_len>0)str_copy(password_buf,pw_input);
            pw_edit=false;
        }else if(ch=='\b'){
            if(pw_input_len>0)pw_input[--pw_input_len]=0;
        }else if(ch==27){
            pw_edit=false;
        }else if(ch>=32&&ch<127&&pw_input_len<31){
            pw_input[pw_input_len++]=ch; pw_input[pw_input_len]=0;
        }
        ui_dirty=true;
        return;
    }
    int key_app;
    if(phone_mode){
        key_app=(phone_view==PV_APP)?phone_app:-1;
        if(key_app<0)return;
    }else{
        if(focused<0||!wins[focused].open||wins[focused].min)return;
        key_app=wins[focused].app;
    }
    switch(key_app){
        case APP_TERMINAL:term_add_char(ch);break;
        case APP_NOTES:notes_add_char(ch);break;
        case APP_CALC:
            if(ch=='\n')calc_key('=');
            else if(ch=='\b')calc_key('C');
            else if((ch>='0'&&ch<='9')||ch=='+'||ch=='-'||ch=='*'||ch=='/'||ch=='=')calc_key(ch);
            break;
        default:break;
    }
}
static bool animate_step(void){
    bool need=false;
    if(phone_mode&&phone_trans!=PTR_NONE){
        need=true;
        if(phone_trans==PTR_OPEN){
            if(phone_anim_p<14)phone_anim_p++;
            if(phone_anim_p>=14)phone_trans=PTR_NONE;
        }else{
            if(phone_anim_p>0)phone_anim_p--;
            if(phone_anim_p<=0){
                phone_trans=PTR_NONE;
                phone_view=anim_target_view;
            }
        }
    }
    for(int i=0;i<8;i++){
        Win*w=&wins[i]; if(!w->open)continue;
        if(anim_on&&w->anim<14){w->anim++;need=true;}
        const int cur[4]={w->x,w->y,w->w,w->h};
        int tgt[4]={w->tx,w->ty,w->tw,w->th};
        int*dst[4]={&w->x,&w->y,&w->w,&w->h};
        for(int k=0;k<4;k++){
            int d=tgt[k]-cur[k];
            if(d){int step=d/3; if(!step)step=d>0?1:-1; *dst[k]+=step; need=true;}
        }
    }
    return need;
}

/* IDT / PIC / PIT */
typedef struct{uint16_t off_lo,sel;uint8_t ist,flags;uint16_t off_mid;uint32_t off_hi,zero;} __attribute__((packed)) IdtEntry;
typedef struct{uint16_t lim;uint64_t base;} __attribute__((packed)) IdtPtr;
static IdtEntry idt[256]; static IdtPtr idtp;
extern void isr_irq0(void); extern void isr_irq1(void); extern void isr_irq12(void); extern void isr_default(void);
static uint16_t get_cs(void){uint16_t cs;__asm__ volatile("mov %%cs,%0":"=r"(cs));return cs;}
static void idt_set_gate(uint8_t n,uint64_t h,uint8_t f){
    idt[n].off_lo=h&0xFFFF; idt[n].sel=get_cs(); idt[n].ist=0; idt[n].flags=f;
    idt[n].off_mid=(h>>16)&0xFFFF; idt[n].off_hi=(h>>32)&0xFFFFFFFF; idt[n].zero=0;
}
static void pic_remap(void){
    outb(0x20,0x11);io_wait();outb(0xA0,0x11);io_wait();
    outb(0x21,0x20);io_wait();outb(0xA1,0x28);io_wait();
    outb(0x21,0x04);io_wait();outb(0xA1,0x02);io_wait();
    outb(0x21,0x01);io_wait();outb(0xA1,0x01);io_wait();
    outb(0x21,0xF8);io_wait();outb(0xA1,0xEF);io_wait();
}
static void pit_init(uint32_t hz){
    uint32_t div=1193182/hz;
    outb(0x43,0x36); outb(0x40,(uint8_t)(div&0xFF)); outb(0x40,(uint8_t)((div>>8)&0xFF));
}
static inline void pic_eoi(uint8_t irq){if(irq>=8)outb(0xA0,0x20);outb(0x20,0x20);}
static void idt_init(void){
    for(int i=0;i<256;i++)idt_set_gate((uint8_t)i,(uint64_t)isr_default,0x8E);
    idt_set_gate(32,(uint64_t)isr_irq0,0x8E);
    idt_set_gate(33,(uint64_t)isr_irq1,0x8E);
    idt_set_gate(44,(uint64_t)isr_irq12,0x8E);
    idtp.lim=sizeof(idt)-1; idtp.base=(uint64_t)&idt;
    __asm__ volatile("lidt %0"::"m"(idtp));
}

/* keyboard queue */
static char keymap[128]={0,27,'1','2','3','4','5','6','7','8','9','0','-','=','\b','\t','q','w','e','r','t','y','u','i','o','p','[',']','\n',0,'a','s','d','f','g','h','j','k','l',';','\'','`',0,'\\','z','x','c','v','b','n','m',',','.','/',0,'*',0,' ',0};
static char keymap_shift[128]={0,27,'!','@','#','$','%','^','&','*','(',')','_','+','\b','\t','Q','W','E','R','T','Y','U','I','O','P','{','}','\n',0,'A','S','D','F','G','H','J','K','L',':','"','~',0,'|','Z','X','C','V','B','N','M','<','>','?',0,'*',0,' ',0};
static bool shift_down=false;
static volatile char kbq[128];
static volatile int kb_head=0,kb_tail=0;

/* mouse */
static uint8_t mouse_cycle=0; static int8_t mouse_packet[3];
static void mouse_wait(uint8_t type){
    uint32_t t=100000;
    if(!type){while(t--){if(inb(0x64)&1)return;}}
    else{while(t--){if(!(inb(0x64)&2))return;}}
}
static void mouse_write(uint8_t v){mouse_wait(1);outb(0x64,0xD4);mouse_wait(1);outb(0x60,v);}
static uint8_t mouse_read(void){mouse_wait(0);return inb(0x60);}
static void mouse_init(void){
    mouse_wait(1);outb(0x64,0xA8);
    mouse_wait(1);outb(0x64,0x20);mouse_wait(0);
    uint8_t st=inb(0x60); st|=2; st&=~0x20;
    mouse_wait(1);outb(0x64,0x60);mouse_wait(1);outb(0x60,st);
    mouse_write(0xF6);mouse_read();
    mouse_write(0xF4);mouse_read();
}

/* IRQ handlers (no drawing here) */
void irq0_handler_c(void){timer_ticks++; pic_eoi(0);}
void irq1_handler_c(void){
    uint8_t sc=inb(0x60);
    if(sc&0x80){uint8_t r=sc&0x7F; if(r==42||r==54)shift_down=false;}
    else{
        if(sc==42||sc==54)shift_down=true;
        else{
            char c=shift_down?keymap_shift[sc]:keymap[sc];
            if(c){int nxt=(kb_head+1)%128; if(nxt!=kb_tail){kbq[kb_head]=c;kb_head=nxt;}}
        }
    }
    pic_eoi(1);
}
void irq12_handler_c(void){
    uint8_t st=inb(0x64);
    if(!(st&0x20)){pic_eoi(12);return;}
    uint8_t b=inb(0x60);
    if(mouse_cycle==0){
        if(!(b&0x08)){pic_eoi(12);return;}
        mouse_packet[0]=(int8_t)b;mouse_cycle=1;
    }else if(mouse_cycle==1){mouse_packet[1]=(int8_t)b;mouse_cycle=2;}
    else{
        mouse_packet[2]=(int8_t)b;mouse_cycle=0;
        if(!(mouse_packet[0]&0xC0)){
            mouse_x+=mouse_packet[1]; mouse_y-=mouse_packet[2];
            if(mouse_x<0)mouse_x=0; if(mouse_y<0)mouse_y=0;
            if(mouse_x>=(int)fb_width)mouse_x=(int)fb_width-1;
            if(mouse_y>=(int)fb_height)mouse_y=(int)fb_height-1;
            bool left=(mouse_packet[0]&0x01)!=0;
            if(left&&!mouse_left_down)mouse_clicked=true;
            if(!left&&mouse_left_down)mouse_released=true;
            mouse_left_down=left;
            mouse_moved=true;
        }
    }
    pic_eoi(12);
}
void default_handler_c(void){}

/* back-buffer allocation from Limine memmap via HHDM */
static bool find_backbuffers(void){
    if(!memmap_request.response||!hhdm_request.response)return false;
    uint64_t offset=hhdm_request.response->offset;
    uint64_t need=fb_width*fb_height*4;
    uint64_t need_aligned=(need+4095)&~4095ULL;
    uint64_t total=need_aligned*2;
    uint64_t count=memmap_request.response->entry_count;
    for(uint64_t i=0;i<count;i++){
        struct limine_memmap_entry*e=memmap_request.response->entries[i];
        if(e->type!=LIMINE_MEMMAP_USABLE)continue;
        if(e->base<0x100000)continue;
        if(e->length<total+4096)continue;
        uint64_t phys=(e->base+4095)&~4095ULL;
        backbuf=(uint32_t*)(offset+phys);
        wallbuf=(uint32_t*)(offset+phys+need_aligned);
        return true;
    }
    return false;
}

/* kernel entry */
void kernel_main(void){
    if(framebuffer_request.response==NULL||framebuffer_request.response->framebuffer_count<1){
        for(;;)__asm__ volatile("hlt");
    }
    fb=framebuffer_request.response->framebuffers[0];
    fb_ptr=(uint32_t*)fb->address;
    fb_width=fb->width; fb_height=fb->height; fb_pitch_pixels=fb->pitch/4;
    ts=(fb_width>=1400)?2:1;

    use_backbuf=find_backbuffers();
    if(use_backbuf){scr=backbuf;scr_pitch=fb_width;}
    else{scr=fb_ptr;scr_pitch=fb_pitch_pixels;}

    term_init(); notes_init(); vfs_init(); read_rtc();
    render_wallpaper_cache();
    open_app(APP_WELCOME);
    mouse_x=(int)fb_width/2; mouse_y=(int)fb_height/2;

    pic_remap(); idt_init(); pit_init(100); mouse_init();
    __asm__ volatile("sti");

    render_frame(); ui_dirty=false;
    uint32_t last_tick=timer_ticks;
    uint32_t last_sec=timer_ticks/100;
    for(;;){
        __asm__ volatile("hlt");
        bool need=ui_dirty;
        while(kb_tail!=kb_head){
            char c=kbq[kb_tail]; kb_tail=(kb_tail+1)%128;
            process_key(c); need=true;
        }
        if(mouse_moved){
            mouse_moved=false;
            if(dragging>=0){
                Win*w=&wins[dragging];
                w->tx=clampi(mouse_x-drag_off_x,0,(int)fb_width-80);
                w->ty=clampi(mouse_y-drag_off_y,0,(int)fb_height-task_h()-30);
            }
            need=true;
        }
        if(mouse_clicked){mouse_clicked=false; handle_click(mouse_x,mouse_y); need=true;}
        if(mouse_released){mouse_released=false; dragging=-1; need=true;}
        if(timer_ticks!=last_tick){
            last_tick=timer_ticks;
            if(animate_step())need=true;
            uint32_t sec=timer_ticks/100;
            if(sec!=last_sec){
                last_sec=sec; need=true;
                read_rtc();
                if(sec%60==0&&bat_pct>5)bat_pct--;
            }
            if(((focused>=0&&wins[focused].app==APP_NOTES)||(phone_mode&&phone_view==PV_APP&&phone_app==APP_NOTES))&&(timer_ticks%50)==0)need=true;
        }
        if(need){render_frame(); ui_dirty=false;}
    }
}
