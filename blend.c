/*
 * Parental Face Blend. A separate ASI for the two-parent human generator.
 * Never writes a Genesis object or a parental template. No RNG detour.
 * Addresses are relative to the selected host image. See TESTING.md.
 */
#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0600
#include <windows.h>
#include <stdint.h>
#include <errno.h>
#include <string.h>
#include "MinHook.h"
#include "notices.h"
#include "face_math.h"
#define COUNT(t) (sizeof(t)/sizeof((t)[0]))
_Static_assert(sizeof(void*)==4 && sizeof(float)==4,"Requires 32-bit Windows");
enum { BEGIN, PAIR, VECTOR, FINISH, NUM_HOOKS };
typedef struct Cpu { uintptr_t di,si,bp,saved_sp,bx,dx,cx,ax; } Cpu;
typedef struct Check { uint32_t rva,len; unsigned char expected[28]; } Check;
#include "profiles.h"
typedef struct Build {
    const char *name;
    unsigned ea, stamp, size, faceVT, key, vertices, blenderSlot, blender;
    unsigned faceReturn, humanReturn, humanDistance, applyReturn, format;
    const Check *checks; unsigned count;
} Build;
static const Build profiles[]={
    {"UC 1.17.0.66",0,0x48f12b6f,0x02c114e0,0xedcac0,0xc51160,0xc54d50,
     0xedcd04,0xc7e6c0,0x3f4a64,0x3f4cc6,0xc4,0x3f2295,0x5c,check_uc,COUNT(check_uc)},
    {"EA Legacy 1.18.0.189",1,0x67f41f02,0x01417000,0x1091224,0xe801c0,0xe8c350,
     0x10913d4,0xe7c600,0x4f8825,0x4f8a7f,0xb8,0x4f7aa4,0x58,check_ea,COUNT(check_ea)}
};
typedef struct Config { unsigned enabled, lo, hi, split[2]; } Config;
static Config config={1,1,99,{1,1}};
static HINSTANCE instance;
static const Build *game;
static uintptr_t image;
static DWORD tls=TLS_OUT_OF_INDEXES;
static volatile LONG serial;
static HANDLE owner;
volatile LONG live;
void *back[NUM_HOOKS];

static BOOL peek(uintptr_t p,void *out,unsigned n) {
    SIZE_T got=0;
    return p>=0x10000u && n && n<=UINTPTR_MAX-p &&
        ReadProcessMemory(GetCurrentProcess(),(const void*)p,out,n,&got) && got==n;
}
static uint32_t word(uintptr_t p) {
    uint32_t out;
    return peek(p,&out,4) ? out : 0;
}
static BOOL header(uintptr_t base,IMAGE_NT_HEADERS32 *nt) {
    IMAGE_DOS_HEADER dos;
    return peek(base,&dos,sizeof(dos)) && dos.e_magic==IMAGE_DOS_SIGNATURE &&
        dos.e_lfanew>0 && dos.e_lfanew<=0x100000 &&
        peek(base+dos.e_lfanew,nt,sizeof(*nt)) && nt->Signature==IMAGE_NT_SIGNATURE &&
        nt->FileHeader.Machine==IMAGE_FILE_MACHINE_I386 &&
        nt->OptionalHeader.Magic==IMAGE_NT_OPTIONAL_HDR32_MAGIC &&
        nt->OptionalHeader.SizeOfImage<=(UINTPTR_MAX-base);
}
static BOOL select_game(void) {
    IMAGE_NT_HEADERS32 nt;
    image=(uintptr_t)GetModuleHandleW(NULL);game=NULL;
    if (!header(image,&nt)) return FALSE;
    for (unsigned i=0;i<COUNT(profiles);++i)
        if (nt.FileHeader.TimeDateStamp==profiles[i].stamp &&
            nt.OptionalHeader.SizeOfImage==profiles[i].size) {game=profiles+i;return TRUE;}
    return FALSE;
}
static BOOL compatible(void) {
    BYTE copy[28];
    if (!game) return FALSE;
    for (unsigned i=0;i<game->count;++i) {
        const Check *c=game->checks+i;
        if (c->len>sizeof(copy) || !peek(image+c->rva,copy,c->len) ||
            memcmp(copy,c->expected,c->len)) return FALSE;
    }
    return word(image+game->faceVT+0x34)==image+game->vertices &&
        word(image+game->faceVT+0x3c)==image+game->key &&
        word(image+game->blenderSlot)==image+game->blender;
}
static unsigned option(const wchar_t *path,const wchar_t *sec,const wchar_t *key,unsigned def,unsigned max) {
    wchar_t buf[96];
    DWORD n=GetPrivateProfileStringW(sec,key,L"",buf,COUNT(buf),path);
    if (!n || n>=COUNT(buf)-1) return def;
    wchar_t *q=buf;unsigned v=0;
    while (*q==' ' || *q=='\t') ++q;
    if (*q<'0'||*q>'9') return def;
    while (*q>='0'&&*q<='9') {
        v=10*v+(*q++-'0');
        if (v>max) return def;
    }
    while (*q==' '||*q=='\t') ++q;
    return !*q||*q==';'||*q=='#' ? v : def;
}
static void read_ini(void) {
    static const wchar_t name[]=L"MishkaMidsummer_ParentalFaceBlend.ini";
    wchar_t path[MAX_PATH];
    config=(Config){1,1,99,{1,1}};
    DWORD n=GetModuleFileNameW(instance,path,MAX_PATH);
    if (!n||n>=MAX_PATH) return;
    while (n && path[n-1]!=L'\\' && path[n-1]!=L'/') --n;
    if (!n || n+COUNT(name)>MAX_PATH) return;
    memcpy(path+n,name,sizeof(name));
    config.enabled=option(path,L"General",L"Enabled",1,1);
    unsigned a=option(path,L"Blending",L"RandomMinPercentB",0,99);
    unsigned b=option(path,L"Blending",L"RandomMaxPercentB",0,99);
    if (a && a<=b) {config.lo=a;config.hi=b;}
    config.split[0]=option(path,L"FaceRegions",L"SeparateMouthAndCheeks",1,1);
    config.split[1]=option(path,L"FaceRegions",L"SeparateEyesAndCheekbones",1,1);
}

typedef struct Vec { uintptr_t first,end,cap; } Vec;
typedef struct Scope {
    struct Scope *prior;
    uintptr_t bp,frame,parents[2],masks[2],target;
    int rows[2];
    unsigned id,skip,split[2],ratio[8],applied,unchanged,passes,failed;
    uintptr_t origin;
    unsigned capacity;
    float *buffer;
    Vec view;
} Scope;
#include "choices.h"
static const char *const labels[]={"nose","brow","mouth","eyes","jaw","ears","cheek","cheekbones"};
static int identify(uintptr_t text) {
    uint32_t m[6],n;
    if (game->ea) {
        if (!peek(text,m,24) || m[4]>m[5]) return -1;
        n=m[4];if (m[5]>15) text=m[0];
    } else {
        if (!peek(text,m,12) || m[0]>=m[1] || m[1]>m[2]) return -1;
        n=m[1]-m[0];text=m[0];
    }
    char name[11]={0};
    if (!n || n>10 || !peek(text,name,n)) return -1;
    for (unsigned j=0;j<n;++j) if (name[j]>='A'&&name[j]<='Z') name[j]+='a'-'A';
    for (unsigned j=0;j<COUNT(labels);++j)
        if (n==strlen(labels[j]) && !memcmp(name,labels[j],n)) return (int)j;
    return -1;
}
static void release_scope(Scope *f) {
    if (f->buffer) HeapFree(GetProcessHeap(),0,f->buffer);
    HeapFree(GetProcessHeap(),0,f);
}
static BOOL parent_ok(uintptr_t p) {return p && word(p)==image+game->faceVT;}
static BOOL family(Scope *f) {
    uintptr_t bp=f->bp;
    if (bp<0x10000 || bp>UINT32_MAX-0x400) return FALSE;
    uintptr_t fr=game->ea ? word(bp)+4u : bp+0x11cu;
    if (fr<=bp || fr-bp>0x280 || word(fr)!=image+game->faceReturn ||
        word(fr+game->humanDistance)!=image+game->humanReturn ||
        word(fr+game->humanDistance+4)!=1 || !word(fr+20)) return FALSE;
    if (!peek(fr+4,f->parents,8) ||
        f->parents[0]==f->parents[1] || !parent_ok(f->parents[0]) || !parent_ok(f->parents[1]) ||
        word(bp+8)!=f->parents[0] || word(bp+12)!=f->parents[1]) return FALSE;
    /* Legacy reuses the DNA slots as loop locals, so only UC can recheck them here. */
    if (!game->ea && (!word(fr+12)||!word(fr+16))) return FALSE;
    f->frame=fr;return TRUE;
}
static void begin_scope(Cpu *cpu) {
    Scope *top=(Scope*)TlsGetValue(tls);
    /* A frame cannot remain active at the same or a lower stack address
     * on this thread. Discard leftovers from exceptional native unwinding. */
    while (top && cpu->bp>=top->bp) {
        Scope *prev=top->prior;
        if (!TlsSetValue(tls,prev)) return;
        release_scope(top);top=prev;
    }
    Scope trial={0};trial.bp=cpu->bp;
    if (!family(&trial) || !choices(&trial,word(trial.bp+4))) return;
    Scope *f=(Scope*)HeapAlloc(GetProcessHeap(),0,sizeof(*f));
    if (!f) return;
    *f=trial;f->prior=top;f->id=(unsigned)InterlockedIncrement(&serial);
    LARGE_INTEGER tick={0};QueryPerformanceCounter(&tick);
    uint32_t seed=tick.LowPart ^ tick.HighPart ^ (f->id*0x9e3779b9u) ^ GetCurrentThreadId();
    for (unsigned r=0;r<8;++r) {
        unsigned lead=face_leader(r,f->split);
        if (!(f->skip&(1u<<r)))
            f->ratio[r]=lead==r ? config.lo+face_roll(&seed,config.hi-config.lo+1u) : f->ratio[lead];
    }
    if (!TlsSetValue(tls,f)) {release_scope(f);return;}
}
static void pair(Scope *f,const Cpu *cpu,uintptr_t sp) {
    if (f->bp!=cpu->bp) return;
    uintptr_t str[2];
    if (game->ea) {
        f->target=word(cpu->bp-0x38);
        f->masks[0]=word(cpu->bp-0x4c);f->masks[1]=word(cpu->bp-0x48);
        str[0]=cpu->si;str[1]=cpu->si+24;
    } else {
        f->target=word(sp+0x30);
        f->masks[0]=word(sp+0x1c);f->masks[1]=word(sp+0x20);
        str[0]=word(sp+0x18);str[1]=word(sp+0x14);
    }
    f->rows[0]=identify(str[0]);f->rows[1]=identify(str[1]);
    f->origin=sp;
}
typedef uint32_t (__attribute__((thiscall)) *KeyFn)(uintptr_t,unsigned,unsigned,unsigned,unsigned,unsigned);
typedef uintptr_t (__attribute__((thiscall)) *PointsFn)(uintptr_t,unsigned);
static unsigned points(uintptr_t parent,const uint32_t *fmt,Vec *v,uintptr_t *where) {
    if (!parent_ok(parent)) return 0;
    unsigned key=((KeyFn)(image+game->key))(parent,fmt[0],fmt[1],fmt[3],fmt[2],1);
    *where=((PointsFn)(image+game->vertices))(parent,key);
    if (!peek(*where,v,8) || !v->first || v->first>=v->end) return 0;
    unsigned n=v->end-v->first;
    return (n%24u || n>4u*1024u*1024u) ? 0 : n;
}
static BOOL mix(Scope *f,uintptr_t original,uintptr_t parent,unsigned b) {
    uint32_t fmt[4];
    if (!peek(f->target+game->format,fmt,sizeof(fmt))) return FALSE;
    Vec a,z;uintptr_t av,zv;
    unsigned n=points(f->parents[0],fmt,&a,&av);
    if (!n || points(f->parents[1],fmt,&z,&zv)!=n ||
        (parent==f->parents[0]?av:zv)!=original) return FALSE;
    if (f->capacity<n) {
        float *p=(float*)HeapAlloc(GetProcessHeap(),0,n*2u);
        if (!p) return FALSE;
        if (f->buffer) HeapFree(GetProcessHeap(),0,f->buffer);
        f->buffer=p;f->capacity=n;
    }
    float *first=f->buffer,*second=first+n/4;
    if (!peek(a.first,first,n) || !peek(z.first,second,n) ||
        !face_lerp(first,first,second,n,n,b)) return FALSE;
    f->view.first=(uintptr_t)first;
    f->view.end=f->view.cap=f->view.first+n;
    return TRUE;
}
/* This site follows the game's GetVertices. At this point any Genesis
 * wrapper has already chosen the source. Keep all decided rows, including
 * slider endpoints and grandfather/grandmother resources, completely intact.
 * The engine consumes the vector synchronously before entering another pair.
 * In Legacy the pointer lives in a reused argument slot, in UC it is EAX. */
static void vector(Scope *f,Cpu *cpu,uintptr_t sp) {
    if (!f->target || !cpu->ax || sp>=f->origin || f->origin-sp>0x4000 ||
        (game->ea ? cpu->di : cpu->bx)!=f->target) return;
    unsigned off=game->ea ? 0x1c : 0x24;
    uintptr_t mask=word(sp+off);
    int which=(mask==f->masks[0])?0:(mask==f->masks[1])?1:-1;
    if (which<0 || !mask || (f->masks[0]==f->masks[1] && f->rows[0]!=f->rows[1])) return;
    int r=f->rows[which];
    if (r<0 || r>7) return;
    unsigned flag=1u<<r;
    if (f->skip&flag) {f->unchanged|=flag;return;}
    if ((cpu->si!=f->parents[0] && cpu->si!=f->parents[1]) ||
        word(sp+off+8)!=cpu->si || (game->ea && word(sp+0x20)!=cpu->ax) ||
        word(f->bp+8)!=f->parents[0] || word(f->bp+12)!=f->parents[1] ||
        !mix(f,cpu->ax,cpu->si,f->ratio[r])) {
        f->failed|=flag;return;
    }
    /* Only the checked stack-local slot carrying this call's vector pointer
     * is changed in EA. The data it originally referred to is borrowed. */
    if (game->ea) *(uintptr_t*)(sp+0x20)=(uintptr_t)&f->view;
    else cpu->ax=(uintptr_t)&f->view;
    f->applied|=flag;++f->passes;
}
static void finish(Scope *f,const Cpu *cpu) {
    if (cpu->bp!=f->bp || !TlsSetValue(tls,f->prior)) return;
    release_scope(f);
}
void __attribute__((cdecl,noinline,used)) on_event(Cpu *cpu,unsigned kind) {
    DWORD prior=GetLastError();int err=errno;
    uintptr_t sp=cpu->saved_sp+4;
    if (live && game && tls!=TLS_OUT_OF_INDEXES) {
        if (kind==BEGIN) begin_scope(cpu);
        else {
            Scope *f=(Scope*)TlsGetValue(tls);
            if (f) {
                if (kind==PAIR) pair(f,cpu,sp);
                else if (kind==VECTOR) vector(f,cpu,sp);
                else if (kind==FINISH) finish(f,cpu);
            }
        }
    }
    errno=err;SetLastError(prior);
}
#define STR_(a) #a
#define STR(a) STR_(a)
#define OBSERVER(name,id) \
static void __attribute__((naked,noinline,used)) name(void) { \
    __asm__("pushfd\n cmp DWORD PTR [_live],0\n je 1f\n" \
            "pushad\n cld\n mov ebp,esp\n sub esp,528\n and esp,-16\n" \
            "fxsave [esp]\n fninit\n sub esp,8\n mov DWORD PTR [esp],0x1f80\n" \
            "ldmxcsr [esp]\n push " STR(id) "\n push ebp\n call _on_event\n add esp,16\n" \
            "fxrstor [esp]\n mov esp,ebp\n popad\n 1: popfd\n" \
            "jmp DWORD PTR [_back+" STR(id) "*4]\n"); \
}
OBSERVER(start_observer,0)
OBSERVER(pair_observer,1)
OBSERVER(vector_observer,2)
OBSERVER(end_observer,3)
static void *const observers[NUM_HOOKS]={start_observer,pair_observer,vector_observer,end_observer};
static BOOL claim(void) {
    wchar_t name[]=L"Local\\MishkaMidsummer_ParentalFaceBlend_00000000";
    DWORD pid=GetCurrentProcessId();
    for (unsigned i=0;i<8;i++) name[COUNT(name)-2-i]=L"0123456789abcdef"[(pid>>(4*i))&15u];
    owner=CreateMutexW(NULL,FALSE,name);
    if (!owner) return FALSE;
    if (GetLastError()==ERROR_ALREADY_EXISTS) {CloseHandle(owner);owner=NULL;return FALSE;}
    return TRUE;
}
static DWORD WINAPI initialize(void *unused) {
    HMODULE pinned;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_PIN,
        (LPCWSTR)(uintptr_t)initialize,&pinned) || !claim()) return 0;
    read_ini();
    if (!config.enabled || !select_game()) return 0;
    /* Work outside DllMain. No Genesis or Independent Face Inheritance
     * hook site is touched, regardless of component load order. */
    DWORD first=GetTickCount();
    while (!compatible() && (DWORD)(GetTickCount()-first)<30000u) Sleep(250);
    if (!compatible()) return 0;
    tls=TlsAlloc();
    if (tls==TLS_OUT_OF_INDEXES) return 0;
    MH_STATUS status=MH_Initialize();
    if (status!=MH_OK) {TlsFree(tls);tls=TLS_OUT_OF_INDEXES;return 0;}
    for (unsigned i=0;i<NUM_HOOKS;++i) {
        void *site=(void*)(image+game->checks[i].rva);
        status=MH_CreateHook(site,observers[i],back+i);
        if (status!=MH_OK) goto failed;
        status=MH_QueueEnableHook(site);
        if (status!=MH_OK) goto failed;
    }
    if (!compatible()) goto failed;
    status=MH_ApplyQueued();
    if (status!=MH_OK) goto failed;
    InterlockedExchange(&live,1);
    return 0;
failed:
    /* The disabled gate forwards the native instructions even in the event
     * that disabling a partially installed observer itself fails. */
    MH_DisableHook(MH_ALL_HOOKS);
    TlsFree(tls);tls=TLS_OUT_OF_INDEXES;
    return 0;
}
BOOL WINAPI DllMain(HINSTANCE dll,DWORD reason,LPVOID unused) {
    if (reason==DLL_PROCESS_ATTACH) {
        instance=dll;DisableThreadLibraryCalls(dll);
        HANDLE worker=CreateThread(NULL,0,initialize,NULL,0,NULL);
        if (worker) CloseHandle(worker);
    }
    return TRUE;
}
__declspec(dllexport) uint32_t __cdecl ParentalFaceBlendBuild(void) {return 0x101u;}
/* Internal offline replay directory, not a user-facing settings API. */
static const uintptr_t replay_map[] __attribute__((used))={
    0x4d4d5250,0x35697641,(uintptr_t)&image,(uintptr_t)&live,(uintptr_t)select_game,
    (uintptr_t)compatible,(uintptr_t)&config,(uintptr_t)read_ini,(uintptr_t)initialize,
    (uintptr_t)on_event,(uintptr_t)&tls,(uintptr_t)&back,(uintptr_t)&observers,
    (uintptr_t)offsetof(Scope,ratio),(uintptr_t)offsetof(Scope,applied),
    (uintptr_t)offsetof(Scope,failed),(uintptr_t)offsetof(Scope,skip),
    (uintptr_t)offsetof(Scope,passes),(uintptr_t)&serial,(uintptr_t)face_lerp,
    (uintptr_t)layout_for,(uintptr_t)MH_Initialize,(uintptr_t)MH_CreateHook,
    (uintptr_t)MH_QueueEnableHook,(uintptr_t)MH_ApplyQueued
};
