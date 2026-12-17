/* Guest-visible SDL structs/FP returns and GL/Vulkan pointer marshalling.
 * Scripts/Testing/run_thunk_compat.sh supplies small host probes for GL/Vulkan. */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static uint64_t thunk_dlopen(const char *path) {
    register uint64_t x0 __asm__("x0") = (uintptr_t)path;
    register uint64_t x1 __asm__("x1") = 1;
    register uint64_t x8 __asm__("x8") = 0x1002;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x8) : "memory");
    return x0;
}
static void *sym(uint64_t lib, const char *name) {
    register uint64_t x0 __asm__("x0") = lib;
    register uint64_t x1 __asm__("x1") = (uintptr_t)name;
    register uint64_t x8 __asm__("x8") = 0x1003;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x8) : "memory");
    if (!x0) { fprintf(stderr,"missing symbol: %s\n", name); exit(2); }
    return (void *)(uintptr_t)x0;
}
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"FAIL line %d: %s\n",__LINE__,#x); return 1; } } while(0)
typedef struct { int ncolors; uint32_t *colors; uint32_t version; int refcount; } Palette;
typedef struct Format { uint32_t format; Palette *palette; uint8_t bpp, bytes, pad[2];
    uint32_t rmask,gmask,bmask,amask; uint8_t loss[4],shift[4]; int refcount; struct Format *next; } Format;
typedef struct { uint32_t flags; Format *format; int w,h,pitch; void *pixels; void *userdata;
    int locked; void *list; int clip[4]; void *map; int refcount; } Surface;
_Static_assert(sizeof(Surface)==96 && sizeof(Format)==56, "SDL LP64 layout");

typedef union {
    uint64_t alignment;
    unsigned char bytes[56];
    struct { uint32_t type,timestamp,window,which,state; int32_t x,y,xrel,yrel; } motion;
} InputEvent;
_Static_assert(sizeof(InputEvent)==56, "SDL2 event LP64 size");
static int (*input_push)(InputEvent*);
static int (*input_get_filter)(int(**)(void*,InputEvent*),void**);
static int input_calls, input_failures;
static int input_filter(void* userdata, InputEvent* event) {
    int (*filter)(void*,InputEvent*)=NULL; void* data=NULL;
    if (!input_get_filter(&filter,&data) || filter!=input_filter || data!=userdata)
        input_failures++;
    input_calls++;
    if (event->motion.type!=0x400) return 1;
    if (event->motion.xrel==123) {
        /* Re-enter the bridge: the outer callback's frame/event must survive. */
        InputEvent nested={0}; nested.motion.type=0x400; nested.motion.xrel=456;
        if (input_push(&nested)!=0 || event->motion.xrel!=123) input_failures++;
    }
    if (event->motion.xrel<0) return 1;
    return 0;
}
static int input_test(uint64_t lib) {
    input_push=sym(lib,"SDL_PushEvent");
    input_get_filter=sym(lib,"SDL_GetEventFilter");
    void (*set_filter)(int(*)(void*,InputEvent*),void*)=sym(lib,"SDL_SetEventFilter");
    int (*poll)(InputEvent*)=sym(lib,"SDL_PollEvent");
    uint32_t (*relative)(int*,int*)=sym(lib,"SDL_GetRelativeMouseState");
    InputEvent event;
    while(poll(&event)) {}
    for(int sign=-1;sign<=1;sign+=2) {
        memset(&event,0,sizeof(event)); event.motion.type=0x400;
        event.motion.xrel=sign*23; event.motion.yrel=sign*-47;
        CHECK(input_push(&event)==1);
        int found=0;
        for(int tries=0;tries<32;tries++) {
            if(poll(&event) && event.motion.type==0x400) {found=1;break;}
        }
        CHECK(found && event.motion.xrel==sign*23 && event.motion.yrel==sign*-47);
    }
    struct { uint32_t before; int x,y; uint32_t after; } xy={0x12345678,999,999,0x87654321};
    relative(&xy.x,&xy.y);
    CHECK(xy.before==0x12345678 && xy.after==0x87654321 && xy.x==0 && xy.y==0);
    int (*filter)(void*,InputEvent*)=NULL;
    void* userdata=NULL;
    CHECK(input_get_filter(&filter,&userdata)==0);
    int cookie=37;
    set_filter(input_filter,&cookie);
    CHECK(input_get_filter(&filter,&userdata)==1 && filter==input_filter && userdata==&cookie);
    CHECK(input_get_filter(NULL,NULL)==1);
    memset(&event,0,sizeof(event)); event.motion.type=0x400; event.motion.xrel=123;
    CHECK(input_push(&event)==0 && input_calls==2 && input_failures==0);
    event.motion.xrel=-123; event.motion.yrel=-456;
    CHECK(input_push(&event)==1 && input_calls==3 && input_failures==0);
    int found=0;
    for(int tries=0;tries<32;tries++) {
        if(poll(&event) && event.motion.type==0x400) {found=1;break;}
    }
    CHECK(found && event.motion.xrel==-123 && event.motion.yrel==-456);
    set_filter(NULL,NULL);
    CHECK(input_get_filter(&filter,&userdata)==0 && !filter && !userdata);
    memset(&event,0,sizeof(event)); event.motion.type=0x400; event.motion.xrel=123;
    CHECK(input_push(&event)==1 && input_calls==3);
    while(poll(&event)) {}
    puts("SDL input/filter regression passed");
    return 0;
}

/* SDL2 reset, partial-progress writeback and status values are the same
 * through the thunk as for a native SDL2 conversion descriptor. */
static int sdl_iconv_test(uint64_t lib) {
    void *(*open_conv)(const char*,const char*)=sym(lib,"SDL_iconv_open");
    size_t (*convert)(void*,const char**,size_t*,char**,size_t*)=sym(lib,"SDL_iconv");
    int (*close_conv)(void*)=sym(lib,"SDL_iconv_close");
    void *failed=(void*)(uintptr_t)-1;
    CHECK(open_conv("not-an-encoding", "UTF-8")==failed);
    void *cd=open_conv("UTF-16LE","UTF-8"), *back=open_conv("UTF-8","UTF-16LE");
    CHECK(cd && back && cd!=failed && back!=failed && cd!=back);
    static const char utf8[]="A\xc3\xa9\xf0\x9f\x99\x82";
    static const unsigned char utf16[]={0x41,0,0xe9,0,0x3d,0xd8,0x42,0xde};
    char out[12], rev[12];
    memset(out,0x6b,sizeof(out)); memset(rev,0x6b,sizeof(rev));
    const char *in=utf8; char *output=out;
    size_t in_count=sizeof(utf8)-1, out_count=3;
    CHECK(convert(cd,&in,&in_count,&output,&out_count)==(size_t)-2);
    CHECK(in==utf8+1 && in_count==6 && output==out+2 && out_count==1);
    CHECK(out[0]=='A' && out[1]==0 && out[2]==0x6b);
    out_count=sizeof(out)-2;
    CHECK(convert(cd,&in,&in_count,&output,&out_count)==0);
    CHECK(in==utf8+7 && in_count==0 && output==out+8 && out_count==4);
    CHECK(!memcmp(out,utf16,sizeof(utf16)) && out[8]==0x6b);
    CHECK(convert(cd,NULL,NULL,NULL,NULL)==0);
    const char *empty=NULL;
    CHECK(convert(cd,&empty,NULL,NULL,NULL)==0);
    in=out; in_count=sizeof(utf16); output=rev; out_count=sizeof(rev);
    CHECK(convert(back,&in,&in_count,&output,&out_count)==0);
    CHECK(output==rev+7 && out_count==5 && in==out+8 && in_count==0);
    CHECK(!memcmp(rev,utf8,sizeof(utf8)-1) && rev[7]==0x6b);

    const char bad[]="A\xff", short_seq[]="A\xe2\x82";
    for (unsigned i=0;i<2;i++) {
        const char *original=i ? short_seq : bad;
        in=original; in_count=i ? 3 : 2; output=out; out_count=sizeof(out);
        memset(out,0x6b,sizeof(out));
        CHECK(convert(cd,&in,&in_count,&output,&out_count)==(size_t)(i ? -4 : -3));
        CHECK(in==original+1 && in_count==(i ? 2u : 1u));
        CHECK(output==out+2 && out_count==sizeof(out)-2 && out[0]=='A' && out[2]==0x6b);
        CHECK(convert(cd,NULL,NULL,NULL,NULL)==0);
    }
    CHECK(close_conv(cd)==0 && close_conv(back)==0);
    puts("SDL iconv conversion/reset regression passed");
    return 0;
}

static int sdl_base_path_and_ceil_test(uint64_t lib) {
    char *(*base_path)(void) = sym(lib, "SDL_GetBasePath");
    void (*free_path)(void*) = sym(lib, "SDL_free");
    double (*round_up)(double) = sym(lib, "SDL_ceil");
    char executable[4096];
    ssize_t n = readlink("/proc/self/exe", executable, sizeof(executable) - 1);
    CHECK(n > 0 && (size_t)n < sizeof(executable) - 1);
    executable[n] = '\0';
    char *separator = strrchr(executable, '/');
    CHECK(separator && executable[0] == '/');
    separator[1] = '\0';

    char *a = base_path(), *b = base_path();
    CHECK(a && b && a != b && !strcmp(a, executable) && !strcmp(b, executable));
    a[0] = '!';
    free_path(a);
    CHECK(!strcmp(b, executable));
    free_path(b);

    CHECK(round_up(3.25) == 4.0 && round_up(-3.25) == -3.0);
    CHECK(round_up(0x1.00000001p+0) == 2.0);
    double minus_zero = round_up(-0.25);
    CHECK(minus_zero == 0.0 && signbit(minus_zero));
    CHECK(isinf(round_up(INFINITY)) && isnan(round_up(NAN)));
    puts("SDL guest base path and double ceil regression passed");
    return 0;
}

/* SDL2 Linux LP64 public callback prefix. The state after type is
 * deliberately owned by the guest instead of an SDL-created host stream. */
typedef struct Stream Stream;
struct Stream {
    int64_t (*size)(Stream*);
    int64_t (*seek)(Stream*,int64_t,int);
    size_t (*read)(Stream*,void*,size_t,size_t);
    size_t (*write)(Stream*,const void*,size_t,size_t);
    int (*close)(Stream*);
    uint32_t type;
    unsigned char bytes[8];
    int64_t length, position;
};
static int64_t (*guest_rw_size)(Stream*);
static unsigned rw_closed;
static int64_t rw_size_callback(Stream *s) { return s->length; }
static int64_t rw_seek_callback(Stream *s,int64_t off,int whence) {
    // A nested ordinary SDL call requires separate guest callback frames.
    const int64_t anchor=whence==SEEK_CUR ? s->position :
                         whence==SEEK_END ? guest_rw_size(s) : 0;
    if(off < -anchor || off > s->length - anchor) return -1;
    return s->position=anchor+off;
}
static size_t rw_read_callback(Stream *s,void *out,size_t size,size_t count) {
    if(!size) return 0;
    size_t available=(size_t)(s->length-s->position)/size;
    if(count>available) count=available;
    if(count) memcpy(out,s->bytes+s->position,size*count);
    s->position+=size*count;
    return count;
}
static size_t rw_write_callback(Stream *s,const void *in,size_t size,size_t count) {
    if(!size) return 0;
    size_t available=(size_t)(s->length-s->position)/size;
    if(count>available) count=available;
    if(count) memcpy(s->bytes+s->position,in,size*count);
    s->position+=size*count;
    return count;
}
static int rw_close_callback(Stream *s) { ++rw_closed; free(s); return 0; }
static int sdl_rwops_test(uint64_t lib) {
    guest_rw_size=sym(lib,"SDL_RWsize");
    int64_t (*seek)(Stream*,int64_t,int)=sym(lib,"SDL_RWseek");
    int64_t (*tell)(Stream*)=sym(lib,"SDL_RWtell");
    size_t (*read)(Stream*,void*,size_t,size_t)=sym(lib,"SDL_RWread");
    size_t (*write)(Stream*,const void*,size_t,size_t)=sym(lib,"SDL_RWwrite");
    int (*close)(Stream*)=sym(lib,"SDL_RWclose");
    uint16_t (*le16)(Stream*)=sym(lib,"SDL_ReadLE16");
    uint32_t (*le32)(Stream*)=sym(lib,"SDL_ReadLE32");
    uint32_t (*be32)(Stream*)=sym(lib,"SDL_ReadBE32");
    Stream *s=calloc(1,sizeof(*s)); CHECK(s);
    *s=(Stream){rw_size_callback,rw_seek_callback,rw_read_callback,rw_write_callback,
        rw_close_callback,0,{0x11,0x22,0x33,0x44,0x55,0x66,0x77,0x88},8,0};
    CHECK(guest_rw_size(s)==8 && le16(s)==0x2211 && tell(s)==2);
    CHECK(seek(s,0,SEEK_SET)==0 && le32(s)==0x44332211 && tell(s)==4);
    CHECK(be32(s)==0x55667788 && le16(s)==0 && tell(s)==8);
    CHECK(seek(s,-4,SEEK_END)==4);
    unsigned char out[8]={0};
    CHECK(read(s,out,2,2)==2 && !memcmp(out,"\x55\x66\x77\x88",4));
    CHECK(seek(s,-1,SEEK_CUR)==7 && write(s,"ab",1,2)==1 && s->bytes[7]=='a');
    CHECK(close(s)==0 && rw_closed==1);
    puts("SDL custom RWops and endian reads regression passed");
    return 0;
}

static int sdl_test(void) {
    uint64_t lib=thunk_dlopen("libSDL2.so"); CHECK(lib);
    CHECK(sdl_iconv_test(lib)==0);
    CHECK(sdl_base_path_and_ceil_test(lib)==0);
    CHECK(sdl_rwops_test(lib)==0);
    Surface *(*create)(uint32_t,int,int,int,uint32_t)=sym(lib,"SDL_CreateRGBSurfaceWithFormat");
    Surface *(*from)(void*,int,int,int,int,uint32_t)=sym(lib,"SDL_CreateRGBSurfaceWithFormatFrom");
    Surface *(*from_masks)(void*,int,int,int,int,uint32_t,uint32_t,uint32_t,uint32_t)=sym(lib,"SDL_CreateRGBSurfaceFrom");
    Surface *(*duplicate)(Surface*)=sym(lib,"SDL_DuplicateSurface");
    Surface *(*convert)(Surface*,Format*,uint32_t)=sym(lib,"SDL_ConvertSurface");
    void (*free_surface)(Surface*)=sym(lib,"SDL_FreeSurface");
    int (*fill)(Surface*,const void*,uint32_t)=sym(lib,"SDL_FillRect");
    int (*blit)(Surface*,const void*,Surface*,void*)=sym(lib,"SDL_UpperBlit");
    int (*lock)(Surface*)=sym(lib,"SDL_LockSurface");
    void (*unlock)(Surface*)=sym(lib,"SDL_UnlockSurface");
    uint32_t (*rgba)(Format*,uint8_t,uint8_t,uint8_t,uint8_t)=sym(lib,"SDL_MapRGBA");
    void (*getrgba)(uint32_t,Format*,uint8_t*,uint8_t*,uint8_t*,uint8_t*)=sym(lib,"SDL_GetRGBA");
    int (*set_blend)(Surface*,int)=sym(lib,"SDL_SetSurfaceBlendMode");
    const uint8_t *(*keyboard)(int*)=sym(lib,"SDL_GetKeyboardState");
    void (*pump)(void)=sym(lib,"SDL_PumpEvents");
    float (*sqrtf_fn)(float)=sym(lib,"SDL_sqrtf");
    float (*atan2f_fn)(float,float)=sym(lib,"SDL_atan2f");
    double (*pow_fn)(double,double)=sym(lib,"SDL_pow");
    double (*sqrt_fn)(double)=sym(lib,"SDL_sqrt");
    CHECK(sqrtf_fn(9)==3 && sqrt_fn(16)==4 && pow_fn(2,5)==32);
    CHECK(atan2f_fn(0,1)==0);
    int count=0; const uint8_t *keys=keyboard(&count); CHECK(keys && count==512);
    for(int i=0;i<count;i++) CHECK(keys[i]<=1);
    /* Cached pointers must get refreshed, not just subsequent getter calls. */
    ((uint8_t*)keys)[0]=0xff;
    pump(); CHECK(keys[0]<=1);
    CHECK(keyboard(NULL)==keys);
    for(int iteration=0;iteration<16;iteration++) {
        Surface *s=create(0,8,4,32,0x16362004); CHECK(s);
        CHECK(s->w==8 && s->h==4 && s->pitch>=32 && s->pixels && s->format);
        CHECK(s->format->bpp==32 && s->format->amask==0xff000000 && !s->format->next);
        CHECK(!s->map && !s->list);
        uint32_t color=rgba(s->format,17,34,51,255); CHECK(color==0xff112233);
        uint8_t r,g,b,a; getrgba(color,s->format,&r,&g,&b,&a);
        CHECK(r==17 && g==34 && b==51 && a==255);
        CHECK(fill(s,NULL,color)==0);
        CHECK(((uint32_t*)s->pixels)[0]==color);
        CHECK(lock(s)==0); ((uint32_t*)s->pixels)[0]=0xffabcdef; unlock(s);
        Surface *copy=duplicate(s); CHECK(copy && ((uint32_t*)copy->pixels)[0]==0xffabcdef);
        Surface *converted=convert(s,copy->format,0); CHECK(converted && converted->w==8);
        CHECK(set_blend(s,0)==0 && blit(s,NULL,copy,NULL)==0);
        CHECK(((uint32_t*)copy->pixels)[0]==0xffabcdef);
        s->userdata=(void*)(uintptr_t)0x12345678;
        CHECK(fill(s,NULL,color)==0 && s->userdata==(void*)(uintptr_t)0x12345678);
        free_surface(converted); free_surface(copy); free_surface(s);
    }
    Surface *indexed=create(0,2,2,8,0x13000801); CHECK(indexed && indexed->format->palette);
    CHECK(indexed->format->palette->ncolors==256);
    volatile uint32_t palcolor=indexed->format->palette->colors[255]; (void)palcolor;
    /* Neverball passes a stack copy with swapped masks. SDL_ttf's
     * padded input pitch must become tightly packed on conversion. */
    uint32_t padded[24];
    for (int i=0;i<24;i++) padded[i]=0xff112233;
    Surface *font_like=from(padded,3,3,32,32,0x16362004); CHECK(font_like);
    Format copied=*font_like->format;
    copied.rmask=0xff; copied.bmask=0xff0000;
    Surface *packed=convert(font_like,&copied,0);
    CHECK(packed && packed->w==3 && packed->h==3 && packed->pitch==12);
    for (int i=0;i<9;i++) CHECK(((uint32_t*)packed->pixels)[i]==0xff332211);
    free_surface(packed); free_surface(font_like);
    /* A copied indexed format carries nested guest palette pointers. */
    Palette copied_palette=*indexed->format->palette;
    uint32_t palette_colors[256];
    for (int i=0;i<256;i++) palette_colors[i]=0xff000000u|(uint32_t)i;
    copied_palette.colors=palette_colors;
    copied=*indexed->format; copied.palette=&copied_palette;
    Surface *palette_copy=convert(indexed,&copied,0); CHECK(palette_copy);
    CHECK(palette_copy->format->palette &&
          palette_copy->format->palette->colors[37]==palette_colors[37]);
    free_surface(palette_copy);
    free_surface(indexed);
    /* Both direct-window and sparse guest pixels must outlive the create call. */
    uint32_t low_pixels[16]={0};
    uint32_t *high_pixels=mmap((void*)(uintptr_t)0x5000000000ULL,4096,PROT_READ|PROT_WRITE,
                              MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED,-1,0);
    CHECK(high_pixels!=MAP_FAILED && (uintptr_t)high_pixels>UINT32_MAX);
    for(int high=0;high<2;high++) {
        uint32_t *pixels=high ? high_pixels : low_pixels;
        Surface *s=from(pixels,4,4,32,16,0x16362004);
        CHECK(s && s->pixels==pixels);
        pixels[0]=0xff765432;
        Surface *copy=duplicate(s); CHECK(copy && ((uint32_t*)copy->pixels)[0]==pixels[0]);
        CHECK(fill(s,NULL,0xff010203)==0 && pixels[15]==0xff010203);
        free_surface(copy); free_surface(s);
        pixels[0]=0xff123456; /* FreeSurface must not free caller's pixels. */
        s=from_masks(pixels,4,4,32,16,0xff0000,0xff00,0xff,0xff000000);
        CHECK(s && s->format->amask==0xff000000 && s->pixels==pixels);
        free_surface(s);
    }
    /* A right/bottom sprite crop borrows its parent's pitch, not bytes
     * after the final pixel. Exercise both constructors and read/write sync. */
    for (int mask_format=0;mask_format<2;mask_format++) {
        uint32_t *atlas=high_pixels+1024-32;
        for (uint32_t i=0;i<32;i++) atlas[i]=0xff000000u | i;
        uint32_t *crop=atlas+20;
        Surface *view=mask_format
            ? from_masks(crop,4,2,32,32,0xff0000,0xff00,0xff,0xff000000)
            : from(crop,4,2,32,32,0x16362004);
        CHECK(view && view->pixels==crop && view->pitch==32 && view->w==4 && view->h==2);
        crop[11]=0xff012345;
        Surface *copy=duplicate(view); CHECK(copy);
        CHECK(((uint32_t*)copy->pixels)[0]==0xff000014);
        CHECK(((uint32_t*)((uint8_t*)copy->pixels+copy->pitch))[3]==0xff012345);
        free_surface(copy);
        CHECK(fill(view,NULL,0xff765432)==0);
        free_surface(view);
        for (uint32_t i=0;i<32;i++) {
            uint32_t expected=((i>=20 && i<24) || i>=28) ? 0xff765432u : (0xff000000u | i);
            CHECK(atlas[i]==expected);
        }
    }
    CHECK(munmap(high_pixels,4096)==0);
    int (*init)(uint32_t)=sym(lib,"SDL_Init");
    void (*quit)(void)=sym(lib,"SDL_Quit");
    void *(*window)(const char*,int,int,int,int,uint32_t)=sym(lib,"SDL_CreateWindow");
    Surface *(*window_surface)(void*)=sym(lib,"SDL_GetWindowSurface");
    int (*update)(void*)=sym(lib,"SDL_UpdateWindowSurface");
    void (*size)(void*,int,int)=sym(lib,"SDL_SetWindowSize");
    void (*destroy)(void*)=sym(lib,"SDL_DestroyWindow");
    const char *features[]={"SDL_Has3DNow","SDL_HasAltiVec","SDL_HasSSE2","SDL_HasMMX","SDL_HasSSE"};
    for (unsigned i=0;i<sizeof(features)/sizeof(features[0]);i++) {
        int (*feature)(void)=sym(lib,features[i]); CHECK(feature && feature()==0);
    }
    unsigned long (*thread_id)(void)=sym(lib,"SDL_ThreadID");
    unsigned long (*get_thread_id)(void*)=sym(lib,"SDL_GetThreadID");
    CHECK(thread_id() && get_thread_id(NULL)==thread_id());
    CHECK(get_thread_id((void*)0x1234)==0);
    CHECK(init(0x20)==0);
    void *w=window("surface regression",0,0,16,16,8); CHECK(w);
    Surface *s=window_surface(w); CHECK(s && s->w==16 && s->pixels);
    ((uint32_t*)s->pixels)[0]=0xff998877;
    CHECK(window_surface(w)==s && ((uint32_t*)s->pixels)[0]==0xff998877);
    CHECK(update(w)==0);
    size(w,24,20); s=window_surface(w); CHECK(s && s->w==24 && s->h==20);
    // Sparse outputs near a guard: only the ABI object's bytes may change.
    unsigned char *outputs=mmap((void*)0x6200000000ull,8192,PROT_READ|PROT_WRITE,
        MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED,-1,0); CHECK(outputs!=MAP_FAILED);
    CHECK(mprotect(outputs+4096,4096,PROT_NONE)==0);
    memset(outputs,0xa5,4096);
    int *wh=(int*)(outputs+4080);
    void (*get_size)(void*,int*,int*)=sym(lib,"SDL_GetWindowSize");
    get_size(w,&wh[0],&wh[1]); CHECK(wh[0]==24 && wh[1]==20);
    CHECK(outputs[4079]==0xa5 && outputs[4088]==0xa5);
    void (*get_position)(void*,int*,int*)=sym(lib,"SDL_GetWindowPosition");
    get_position(w,&wh[0],&wh[1]); CHECK(outputs[4088]==0xa5);
    CHECK(munmap(outputs,8192)==0);
    CHECK(update(w)==0); CHECK(input_test(lib)==0); destroy(w); quit();
    CHECK(keyboard(NULL)==keys); /* block lifetime survives subsystem restart */
    puts("thunk SDL compatibility passed"); return 0;
}

static int gl_test(void) {
    uint64_t lib=thunk_dlopen("libGL.so.1"); CHECK(lib);
    void (*ip)(unsigned,int,unsigned,int,const void*)=sym(lib,"glVertexAttribIPointer");
    void (*fp)(unsigned,int,unsigned,unsigned char,int,const void*)=sym(lib,"glVertexAttribPointer");
    void (*bind)(unsigned,unsigned)=sym(lib,"glBindBuffer");
    unsigned (*error)(void)=sym(lib,"glGetError");
    int values[4]={10,20,30,40};
    ip(0,4,0x1404,0,values); CHECK(error()==0);
    fp(1,4,0x1404,0,0,values); CHECK(error()==0);
    bind(0x8892,3); ip(0,4,0x1404,0,(void*)16); CHECK(error()==0);
    void (*map1d)(unsigned,double,double,int,int,const double*)=sym(lib,"glMap1d");
    void *(*get_proc)(const unsigned char*)=sym(lib,"glXGetProcAddress");
    void (*resolved_map)(unsigned,double,double,int,int,const double*)=get_proc((const unsigned char*)"glMap1d");
    CHECK(resolved_map);
    /* Interleaved integer/double ABI, every target's component count, and
       padded input extents ending exactly at a protected page boundary. */
    const unsigned components[9]={4,1,3,1,2,3,4,3,4};
    double local_points[16];
    for(int i=0;i<16;i++) local_points[i]=(double)i+0.125;
    map1d(0xd97,-1.25,2.5,5,3,local_points); CHECK(error()==0);
    resolved_map(0xd97,-1.25,2.5,5,3,local_points); CHECK(error()==0);
    unsigned char *map_pages=mmap((void*)0x6300000000ull,8192,PROT_READ|PROT_WRITE,
                                 MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED,-1,0);
    CHECK(map_pages!=MAP_FAILED && mprotect(map_pages+4096,4096,PROT_NONE)==0);
    for(unsigned t=0;t<9;t++) {
        size_t count=2*5+components[t];
        CHECK(mprotect(map_pages,4096,PROT_READ|PROT_WRITE)==0);
        double *points=(double*)(map_pages+4096-count*sizeof(double));
        for(size_t i=0;i<count;i++) points[i]=(double)i+0.125;
        CHECK(mprotect(map_pages,4096,PROT_READ)==0);
        map1d(0xd90+t,-1.25,2.5,5,3,points); CHECK(error()==0);
    }
    CHECK(munmap(map_pages,8192)==0);
    /* Input larger than the generic 64 KiB bounce, with stride padding. */
    size_t count=199*64+4, bytes=count*sizeof(double);
    size_t mapped=(bytes+4095)&~(size_t)4095;
    map_pages=mmap((void*)0x6400000000ull,mapped+4096,PROT_READ|PROT_WRITE,
                   MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED,-1,0); CHECK(map_pages!=MAP_FAILED);
    CHECK(mprotect(map_pages+mapped,4096,PROT_NONE)==0);
    double *points=(double*)(map_pages+mapped-bytes);
    for(size_t i=0;i<count;i++) points[i]=(double)i+0.125;
    CHECK(mprotect(map_pages,mapped,PROT_READ)==0);
    map1d(0xd98,-1.25,2.5,64,200,points); CHECK(error()==0);
    CHECK(munmap(map_pages,mapped+4096)==0);
    /* Invalid parameters must reach GL's error path without reading points. */
    map1d(0,-1.25,2.5,5,3,NULL); CHECK(error()==0x500);
    map1d(0xd97,-1.25,2.5,0,3,NULL); CHECK(error()==0x501);
    map1d(0xd97,-1.25,2.5,5,0,NULL); CHECK(error()==0x501);
    map1d(0xd97,2.5,2.5,5,3,NULL); CHECK(error()==0x501);
    puts("thunk GL compatibility passed"); return 0;
}
typedef struct Node {uint32_t type; const void *next; uint32_t count; const uint64_t *devices;} Node;
typedef struct {uint32_t type; const void *next; uint32_t flags,queues; const void *queueinfo;
    uint32_t layers; const void *layernames; uint32_t extensions; const void *extnames,*features;} DeviceInfo;
static int vk_test(void) {
    uint64_t lib=thunk_dlopen("libvulkan.so.1"); CHECK(lib);
    int (*create)(uint64_t,const void*,const void*,uint64_t*)=sym(lib,"vkCreateDevice");
    uint64_t physical[1024]; for(int i=0;i<1024;i++) physical[i]=0x1234+i;
    Node node={1000070001,NULL,1,physical};
    DeviceInfo info={3,&node,0,0,NULL,0,NULL,0,NULL,NULL}; uint64_t device=0;
    CHECK(create(0x1234,&info,NULL,&device)==0 && device==0x12345678);
    /* Synthetic repeated nodes exercise >64KiB of nested staging without
       requiring a GPU. The probe validates every array and chain link. */
    Node nodes[8];
    for(int i=0;i<8;i++) nodes[i]=(Node){1000070001,i==7 ? NULL : &nodes[i+1],1024,physical};
    info.next=nodes; CHECK(create(0x1234,&info,NULL,&device)==0 && device==0x12345678);
    nodes[0].count=0x40000000; CHECK(create(0x1234,&info,NULL,&device)!=0);
    nodes[0].count=1; nodes[0].next=&nodes[0];
    CHECK(create(0x1234,&info,NULL,&device)!=0); // cycle must not reach host
    int (*present)(uint64_t,const void*)=sym(lib,"vkQueuePresentKHR");
    struct {uint32_t type; const void *next; uint32_t count; const uint32_t *masks; uint32_t mode;}
        group={1000060011,NULL,1,NULL,1};
    uint32_t mask=1,index=0; uint64_t swapchain=0x5678; group.masks=&mask;
    struct {uint32_t type; const void *next; uint32_t waits; const void *semaphores;
        uint32_t swaps; const uint64_t *swapchains; const uint32_t *indices; void *results;}
        pi={1000001001,&group,0,NULL,1,&swapchain,&index,NULL};
    CHECK(present(0x1234,&pi)==0);
    group.count=0x40000000; CHECK(present(0x1234,&pi)!=0);
    int (*allocate)(uint64_t,const void*,const void*,uint64_t*)=sym(lib,"vkAllocateMemory");
    int (*map)(uint64_t,uint64_t,uint64_t,uint64_t,uint32_t,void**)=sym(lib,"vkMapMemory");
    void (*unmap)(uint64_t,uint64_t)=sym(lib,"vkUnmapMemory");
    void (*free_memory)(uint64_t,uint64_t,const void*)=sym(lib,"vkFreeMemory");
    int (*wait)(uint64_t,uint32_t,const uint64_t*,uint32_t,uint64_t)=sym(lib,"vkWaitForFences");
    int (*submit)(uint64_t,uint32_t,const void*,uint64_t)=sym(lib,"vkQueueSubmit");
    int (*flush)(uint64_t,uint32_t,const void*)=sym(lib,"vkFlushMappedMemoryRanges");
    int (*invalidate)(uint64_t,uint32_t,const void*)=sym(lib,"vkInvalidateMappedMemoryRanges");
    for(uint64_t offset=0;offset<=64;offset+=64) {
        struct {uint32_t type; const void *next; uint64_t size; uint32_t memory_type;}
            ai={5,NULL,8192,0};
        uint64_t memory=0,fence=1; unsigned char *data=NULL;
        CHECK(allocate(device,&ai,NULL,&memory)==0 && memory);
        CHECK(map(device,memory,offset,4160,0,(void**)&data)==0 && data);
        data[3]=0x31;
        struct {uint32_t type;const void *next;uint64_t memory,offset,size;}
            range={6,NULL,memory,offset+3,1};
        CHECK(flush(device,1,&range)==0);
        /* Pending CPU upload in the same page as unrelated GPU readback.
           A blanket pull erases data[7]; disabling pulls loses data[128]. */
        data[7]=0x52;
        CHECK(wait(device,1,&fence,1,UINT64_MAX)==0);
        CHECK(data[3]==0x31 && data[7]==0x52);
        CHECK(data[128]==0xd7 && data[4096]==0xb4);
        CHECK(wait(device,1,&fence,1,UINT64_MAX)==0 && data[7]==0x52);
        CHECK(submit(0x1234,0,NULL,0)==0);
        range.offset=offset+256; range.size=1;
        CHECK(invalidate(device,1,&range)==0 && data[256]==0xab);
        CHECK(submit(0x1234,0,NULL,0)==0);
        unmap(device,memory); free_memory(device,memory,NULL);
    }
    puts("thunk Vulkan compatibility passed"); return 0;
}
int main(int argc,char **argv) {
    if(argc!=2) return 2;
    if(!strcmp(argv[1],"sdl")) return sdl_test();
    if(!strcmp(argv[1],"gl")) return gl_test();
    if(!strcmp(argv[1],"vk")) return vk_test();
    return 2;
}
