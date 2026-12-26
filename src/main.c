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
static bool ui_dirty=true;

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
static int text_h(void){return 16*ts;}
static int text_w(const char*s){return (int)strlen(s)*8*ts;}
static int title_h(void){return 18*ts+14;}
static int task_h(void){return 22*ts+14;}
static int pad_ui(void){return 8*ts+6;}

/* drawing primitives (write to scr) */
static inline void put_pixel(int x,int y,uint32_t c){
    if(x<0||y<0||(uint64_t)x>=fb_width||(uint64_t)y>=fb_height) return;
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
    for(int yy=y0;yy<y1;yy++){uint32_t*r=&scr[(uint64_t)yy*scr_pitch]; for(int xx=x0;xx<x1;xx++)r[xx]=c;}
}
static void fill_rect_alpha(int x,int y,int w,int h,uint32_t c,uint8_t a){
    int x0=x<0?0:x, y0=y<0?0:y;
    int x1=(x+w>(int)fb_width)?(int)fb_width:x+w;
    int y1=(y+h>(int)fb_height)?(int)fb_height:y+h;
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
        if(x>=0&&y>=0&&(uint64_t)x<fb_width&&(uint64_t)y<fb_height)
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
enum { A_OPEN=1,A_START,A_CLOSE,A_MIN,A_MAX,A_TASK,A_SETTING,A_CALC };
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
enum { APP_WELCOME=0,APP_SETTINGS,APP_NOTES,APP_CALC,APP_ABOUT,APP_COUNT };
typedef struct {const char*name; uint32_t color; char glyph;} AppDef;
static const AppDef app_defs[APP_COUNT]={
    {"Welcome",0xFF2F6FED,'W'},
    {"Settings",0xFF5A6B84,'S'},
    {"Notes",0xFFF2A93B,'N'},
    {"Calculator",0xFF27AE60,'='},
    {"About",0xFF7C4DFF,'i'},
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
        case APP_SETTINGS:w=500;h=340;break;
        case APP_NOTES:w=500;h=330;break;
        case APP_CALC:w=270;h=320;break;
        case APP_ABOUT:w=430;h=310;break;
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
    term_new_line("Ketik bebas - Enter = prompt baru");
    term_new_line(term_prompt);
}
static void term_add_char(char c){
    char*line=term_lines[term_cur];
    if(c=='\n'){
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
    text(ix,iy,"Selamat datang di Meluis OS 17",0xFF1F4FA3);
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
    /* terminal box */
    int twd=iw, tht=86*ts+20;
    int ty=iy+ih-tht;
    if(ty>by+bh+30*ts){
        fill_rrect(ix,ty,twd,tht,8*ts,dark_mode?0xFF0B101C:0xFFFFFFFF);
        draw_rect_outline(ix,ty,twd,tht,c_border());
        fill_rect(ix,ty,twd,16*ts+8,c_panel());
        text(ix+10*ts,ty+4*ts,"Terminal",c_text());
        int lh=16*ts+4*ts;
        int visible=(tht-22*ts)/lh;
        int start=term_count-visible; if(start<0)start=0;
        for(int i=start;i<term_count;i++)
            text(ix+10*ts,ty+20*ts+(i-start)*lh,term_lines[i],dark_mode?0xFF7CFFB2:0xFF1A2436);
    }
}
static void content_settings(Win*w,int ix,int iy,int iw,int ih){
    (void)ih;
    text(ix,iy,"Settings",c_text());
    int row_h=24*ts+14;
    int bw=130*ts,bh=20*ts+10;
    struct Row{const char*label; const char*btn; int setting;} rows[4]={
        {"Wallpaper theme",themes[theme_idx].name,0},
        {"Dark mode",dark_mode?"ON":"OFF",1},
        {"Animations",anim_on?"ON":"OFF",2},
        {"Desktop icons",show_icons?"ON":"OFF",3},
    };
    for(int i=0;i<4;i++){
        int ry=iy+text_h()+16*ts+i*row_h;
        text(ix,ry+(bh-text_h())/2,rows[i].label,c_muted());
        draw_button(ix+iw-bw,ry,bw,bh,rows[i].btn,false,A_SETTING,rows[i].setting,-1,L_WINDOW);
    }
    char res[32]; fmt_res(res);
    text(ix,iy+text_h()+16*ts+4*row_h+14*ts,"Klik tombol untuk mengubah.",c_muted());
    text(ix,iy+text_h()+16*ts+4*row_h+34*ts,res,c_muted());
    (void)w;
}
static void content_notes(Win*w,int ix,int iy,int iw,int ih){
    (void)w;
    fill_rrect(ix,iy,iw,ih,8*ts,dark_mode?0xFF1B2436:0xFFFFFFFF);
    draw_rect_outline(ix,iy,iw,ih,c_border());
    int lh=16*ts+5*ts;
    int cx=ix+12*ts, cy=iy+12*ts, endx=cx, endy=cy;
    for(int i=0;i<notes_len;i++){
        char c=notes_buf[i];
        if(c=='\n'){cx=ix+12*ts;cy+=lh;endx=cx;endy=cy;continue;}
        if(cx+8*ts>ix+iw-12*ts){cx=ix+12*ts;cy+=lh;}
        if(cy+text_h()>iy+ih-10*ts)break;
        if(ts==2)draw_char_aa(cx,cy,c,c_text()); else draw_char_px(cx,cy,c,c_text(),1);
        cx+=8*ts; endx=cx; endy=cy;
    }
    if(((timer_ticks/50)%2)==0&&focused>=0)
        draw_rect_outline(endx,endy,4*ts+2,text_h(),0xFF2F6FED);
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
    for(int i=3;i>=1;i--)fill_rect_alpha(dx-2*i+3,dy-2*i+5,dw+4*i,dh+4*i,0x000000,(uint8_t)(10*i));
    /* body + border */
    fill_rrect(dx-1,dy-1,dw+2,dh+2,12*ts,c_border());
    fill_rrect(dx,dy,dw,dh,12*ts,c_win_bg());
    fill_rrect(dx,dy,dw,th,12*ts,c_titlebar());
    fill_rect(dx,dy+th-12*ts,dw,12*ts,c_titlebar());
    text(dx+pd,dy+(th-text_h())/2,w->title,0xFFFFFFFF);
    /* content (buttons registered with this slot) */
    int ix=dx+pd, iy=dy+th+pd, iw=dw-2*pd, ih=dh-th-2*pd;
    if(iw<40||ih<40)return;
    /* temporarily mark buttons: content funcs use win=-1 for some; patch after by remembering range */
    int saved_clicks=click_count;
    switch(w->app){
        case APP_WELCOME:content_welcome(w,ix,iy,iw,ih);break;
        case APP_SETTINGS:content_settings(w,ix,iy,iw,ih);break;
        case APP_NOTES:content_notes(w,ix,iy,iw,ih);break;
        case APP_CALC:content_calc(w,ix,iy,iw,ih);break;
        case APP_ABOUT:content_about(w,ix,iy,iw,ih);break;
        default:break;
    }
    for(int i=saved_clicks;i<click_count;i++)if(clicks[i].win==-1)clicks[i].win=slot;
    /* window buttons */
    int br=8*ts+2;
    int cyb=dy+th/2;
    int cx_close=dx+dw-14*ts-br;
    int cx_max=cx_close-(br*2+10*ts);
    int cx_min=cx_max-(br*2+10*ts);
    fill_circle(cx_close,cyb,br,0xFFE05A5A);
    draw_string_px(cx_close-4,cyb-8,"x",0xFFFFFFFF,1);
    add_click(cx_close-br-3,cyb-br-3,(br+3)*2,(br+3)*2,A_CLOSE,slot,slot,L_WINDOW);
    fill_circle(cx_max,cyb,br,dark_mode?0xFF3A4A68:0xFF46587A);
    draw_rect_outline(cx_max-br/2,cyb-br/2,br,br,0xFFFFFFFF);
    add_click(cx_max-br-3,cyb-br-3,(br+3)*2,(br+3)*2,A_MAX,slot,slot,L_WINDOW);
    fill_circle(cx_min,cyb,br,dark_mode?0xFF3A4A68:0xFF46587A);
    fill_rect(cx_min-br/2,cyb-1,br,2,0xFFFFFFFF);
    add_click(cx_min-br-3,cyb-br-3,(br+3)*2,(br+3)*2,A_MIN,slot,slot,L_WINDOW);
    if(focused==slot)draw_rect_outline(dx,dy,dw,dh,0xFF2F6FED);
}

/* desktop / start / taskbar */
static void draw_desktop(void){
    if(!show_icons)return;
    int cellw=44*ts+30, cellh=46*ts+30;
    int box=22*ts+12;
    for(int i=0;i<APP_COUNT;i++){
        int x=16*ts+6, y=18*ts+10+i*cellh;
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
    int mw=170*ts+60, mh=APP_COUNT*(26*ts+16)+52*ts+20;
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
}
static void draw_taskbar(void){
    int th=task_h(), y=(int)fb_height-th;
    fill_rect(0,y,(int)fb_width,th,0xFF0D1628);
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
    }
    ui_dirty=true;
}
static void handle_click(int x,int y){
    int top=top_win_at(x,y);
    for(int i=click_count-1;i>=0;i--){
        Click*c=&clicks[i];
        if(!hit_click(c,x,y))continue;
        if(c->win>=0&&top>=0&&c->win!=top)continue;
        if(c->layer==L_DESKTOP&&top>=0)continue;
        switch(c->action){
            case A_OPEN:open_app(c->param); start_open=false; break;
            case A_START:start_open=!start_open; break;
            case A_CLOSE:close_win(c->param); break;
            case A_MIN:wins[c->param].min=true; if(focused==c->param)focused=-1; break;
            case A_MAX:focus_win(c->param); toggle_max(c->param); break;
            case A_TASK:
                if(focused==c->param&&!wins[c->param].min){wins[c->param].min=true;focused=-1;}
                else focus_win(c->param);
                break;
            case A_SETTING:handle_settings(c->param); break;
            case A_CALC:calc_key((char)c->param); break;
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
    if(focused<0||!wins[focused].open||wins[focused].min)return;
    switch(wins[focused].app){
        case APP_WELCOME:term_add_char(ch);break;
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

    term_init(); notes_init();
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
            if(sec!=last_sec){last_sec=sec;need=true;}
            if(focused>=0&&wins[focused].app==APP_NOTES&&(timer_ticks%50)==0)need=true;
        }
        if(need){render_frame(); ui_dirty=false;}
    }
}
