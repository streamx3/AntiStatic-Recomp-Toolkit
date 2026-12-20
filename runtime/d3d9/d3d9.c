/* The Direct3D 9 bridge to DXVK: the program's D3D9 runs on DXVK's native Linux build (the
   ports' DXVK line; README.md here). The program's COM objects are ours (com.c): their vtables
   point at runtime functions, mostly generated (the port's gen/d3d9_gen.c, tools/d3d9/d3d9gen.py),
   which call DXVK's object behind them. Written here: the objects' identity and reference counts,
   the methods whose arguments differ between the program's 32-bit layout and DXVK's 64-bit one
   (present parameters, locked rectangles, window handles), and locks: the program cannot address
   DXVK's memory (above 4 GB), so a lock hands it a copy in its own memory (persistent for vertex
   and index buffers, per lock for textures and surfaces, or kept for dynamic and system-memory
   textures with PORT_D3D9_KEEP_LOCK_COPIES), copied into DXVK's at unlock.
   From etm-native (Enter the Matrix, the base), with Stranglehold's picture shape and kept lock
   copies as port settings; the game's own parts are the port_d3d9_* hooks (d3d9_bridge.h). */
#define _GNU_SOURCE
#define INITGUID
#include <dlfcn.h>
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <unistd.h>
#include "d3d9_bridge.h"
#include "win.h"
#include "options.h"
#include <strings.h>

/* Settings (port.h; runtime/win32/port_example.h lists them) */
#ifndef PORT_D3D9_ANTIALIASING
#define PORT_D3D9_ANTIALIASING "off"     /* option antialiasing's default (d3d9_msaa.c) */
#endif
#ifndef PORT_D3D9_ANISOTROPIC
#define PORT_D3D9_ANISOTROPIC "16"       /* option anisotropic's default */
#endif
#ifndef PORT_D3D9_SHADOW_FILTER
#define PORT_D3D9_SHADOW_FILTER "original"   /* option shadow_filter's default */
#endif
#ifndef PORT_D3D9_KEEP_ASPECT
#define PORT_D3D9_KEEP_ASPECT 0
#endif
#ifndef PORT_D3D9_KEEP_LOCK_COPIES
#define PORT_D3D9_KEEP_LOCK_COPIES 0
#endif
const char *const d3d9_antialiasing_default = PORT_D3D9_ANTIALIASING;   /* (d3d9_msaa.c) */

/* ------------------------------------------------------------------ the port's hooks (weak) */
__attribute__((weak)) void *port_d3d9_renderer(uint32_t sdk_version) { (void)sdk_version; return NULL; }
__attribute__((weak)) void port_d3d9_buffer_host(void *buffer, void *host_copy) { (void)buffer; (void)host_copy; }
__attribute__((weak)) void port_d3d9_screen(uint32_t w, uint32_t h) { (void)w; (void)h; }
__attribute__((weak)) void port_d3d9_viewport(uint32_t *x, uint32_t *y, uint32_t *w, uint32_t *h)
{ (void)x; (void)y; (void)w; (void)h; }
__attribute__((weak)) uint32_t port_d3d9_render_state(uint32_t state, uint32_t value) { (void)state; return value; }
__attribute__((weak)) int port_d3d9_ui2d_layout(uint32_t caller, float minx, float maxx, float miny, float maxy,
                                                float *xscale, float *xoffset, float *yscale, float *yoffset)
{
    (void)caller; (void)minx; (void)maxx; (void)miny; (void)maxy;
    (void)xscale; (void)xoffset; (void)yscale; (void)yoffset;
    return 0;
}
__attribute__((weak)) const char *port_d3d9_dxvk_config(void) { return NULL; }

static void kept_drop_locked(void *host);

/* ------------------------------------------------------------------ objects */
typedef struct {
    void *host;
    uint32_t guest;
    int kind;
    /* vertex/index buffers: the program's copy */
    uint32_t shadow, size;
    int nlocks;
    struct { uint32_t off, len; void *hp; } locks[4];
    int watched;                         /* a death watcher is attached (ent_watch) */
} Ent;

#define HCAP 65536
static Ent *ents[HCAP];                  /* open addressing on the host pointer */
static pthread_mutex_t dlock = PTHREAD_MUTEX_INITIALIZER;

static uint32_t hslot(void *h) { return (uint32_t)(((uintptr_t)h >> 4) * 2654435761u) & (HCAP - 1); }

static Ent *ent_find(void *h)
{
    for (uint32_t i = hslot(h), n = 0; n < HCAP; i = (i + 1) & (HCAP - 1), n++) {
        if (!ents[i]) return NULL;
        if (ents[i] != (Ent *)1 && ents[i]->host == h) return ents[i];
    }
    return NULL;
}

static void ent_put(Ent *e)
{
    for (uint32_t i = hslot(e->host), n = 0; n < HCAP; i = (i + 1) & (HCAP - 1), n++)
        if (!ents[i] || ents[i] == (Ent *)1) { ents[i] = e; return; }
    fatal("too many Direct3D objects");
}

static void ent_del(Ent *e)
{
    for (uint32_t i = hslot(e->host), n = 0; n < HCAP; i = (i + 1) & (HCAP - 1), n++) {
        if (!ents[i]) return;
        if (ents[i] == e) { ents[i] = (Ent *)1; return; }
    }
}


static Ent *ent_of_guest(uint32_t guest)
{
    void *h = com_host(guest);
    pthread_mutex_lock(&dlock);
    Ent *e = ent_find(h);
    pthread_mutex_unlock(&dlock);
    return e;
}

/* a resource's own class from its type (the program may hold it as a base texture) */
static int kind_of_resource(void *h)
{
    uint32_t t = ((uint32_t (*)(void *))VT(h)[10])(h);       /* IDirect3DResource9::GetType */
    switch (t) {
    case 1: return DK_IDirect3DSurface9;
    case 2: return DK_IDirect3DVolume9;
    case 3: return DK_IDirect3DTexture9;
    case 4: return DK_IDirect3DVolumeTexture9;
    case 5: return DK_IDirect3DCubeTexture9;
    case 6: return DK_IDirect3DVertexBuffer9;
    case 7: return DK_IDirect3DIndexBuffer9;
    }
    fatal("Direct3D resource of unknown type %u", t);
}

/* DEATH WATCHERS. A resource can die without the program releasing it (a texture's surfaces go
   with the texture). Each resource carries a small object of ours as private data
   (D3DSPD_IUNKNOWN); DXVK releases it when the resource is destroyed, on the thread whose release
   did it, and the entry goes then. Before, a dead entry was only noticed when DXVK put a new
   object at the same address (below), which happened or not depending on DXVK's allocator, so
   the program's memory differed from run to run. */
static void ent_free_locked(Ent *e);
typedef struct { void **vt; Ent *e; volatile long ref; } Watcher;
static long __stdcall watcher_qi(Watcher *w, const GUID *g, void **o) { (void)g; *o = w; w->ref++; return 0; }
static unsigned long __stdcall watcher_addref(Watcher *w) { return (unsigned long)++w->ref; }
static unsigned long __stdcall watcher_release(Watcher *w)
{
    long r = --w->ref;
    if (r == 0) {
        pthread_mutex_lock(&dlock);
        if (w->e) ent_free_locked(w->e);
        pthread_mutex_unlock(&dlock);
        free(w);
    }
    return (unsigned long)r;
}
static void *watcher_vt[3] = {(void *)watcher_qi, (void *)watcher_addref, (void *)watcher_release};
static const GUID watcher_guid = {0x4c615275, 0x7368, 0x4e61, {0x74, 0x69, 0x76, 0x65, 0x44, 0x65, 0x61, 0x64}};

static void ent_watch(Ent *e)
{
    switch (e->kind) {
    case DK_IDirect3DSurface9: case DK_IDirect3DVolume9: case DK_IDirect3DTexture9:
    case DK_IDirect3DVolumeTexture9: case DK_IDirect3DCubeTexture9: case DK_IDirect3DVertexBuffer9:
    case DK_IDirect3DIndexBuffer9: break;
    default: return;
    }
    Watcher *w = calloc(1, sizeof *w);
    w->vt = watcher_vt;
    w->e = e;
    w->ref = 1;
    HRESULT r = ((HRESULT (*)(void *, const GUID *, const void *, DWORD, DWORD))VT(e->host)[4])(
        e->host, &watcher_guid, w, sizeof(void *), 1 /* D3DSPD_IUNKNOWN: the data is the object */);
    if (r >= 0) e->watched = 1;
    else w->e = NULL;
    watcher_release(w);                  /* DXVK holds the only reference now */
}

/* under dlock: the entry goes (released, destroyed, or found dead) */
static void ent_free_locked(Ent *e)
{
    ent_del(e);
    LOG(LOG_D3D, "%s %08x gone", d3d_classes[e->kind].iface, e->guest);
    kept_drop_locked(e->host);           /* (a texture's kept lock copies: PORT_D3D9_KEEP_LOCK_COPIES) */
    if (e->shadow) gfree(e->shadow);
    W32(e->guest, 0);                    /* a use after it finds no vtable */
    free(e);
}

/* An entry left for a host object that died without the program releasing it (a texture's
   surfaces go with the texture) must not be handed out for a new object DXVK puts at the same
   address: objects from Create* calls are always new (d3d_wrap_new), and an entry of another
   kind is stale. (Seen as a new texture coming back as an old surface: the game then called a
   texture method on it and crashed, now and then, loading a race.) */
static uint32_t wrap(int kind, void *host, int is_new)
{
    if (!host) return 0;
    pthread_mutex_lock(&dlock);
    Ent *e = ent_find(host);
    if (e && (is_new || (kind != DK_IDirect3DResource9 && kind != DK_IDirect3DBaseTexture9 &&
                         kind != DK_IUnknown && e->kind != kind))) {
        LOG(LOG_D3D, "%s %p: the old %s %08x there is gone", d3d_classes[kind].iface, host,
            d3d_classes[e->kind].iface, e->guest);
        ent_free_locked(e);
        e = NULL;
    }
    if (e) {
        pthread_mutex_unlock(&dlock);
        return e->guest;
    }
    pthread_mutex_unlock(&dlock);
    if (kind == DK_IDirect3DResource9 || kind == DK_IDirect3DBaseTexture9)
        kind = kind_of_resource(host);
    e = calloc(1, sizeof *e);
    e->host = host;
    e->kind = kind;
    e->guest = com_new(&d3d_classes[kind], host);
    pthread_mutex_lock(&dlock);
    Ent *again = ent_find(host);         /* another thread wrapped it meanwhile */
    if (again) {
        pthread_mutex_unlock(&dlock);
        free(e);
        return again->guest;
    }
    ent_put(e);
    pthread_mutex_unlock(&dlock);
    ent_watch(e);
    LOG(LOG_D3D, "%s %p -> %08x", d3d_classes[kind].iface, host, e->guest);
    return e->guest;
}

uint32_t d3d_wrap(int kind, void *host) { return wrap(kind, host, 0); }
uint32_t d3d_wrap_new(int kind, void *host) { return wrap(kind, host, 1); }

void *d3d_hwnd(uint32_t hwnd)
{
    (void)hwnd;                          /* every window is the host window */
    return host_sdl_window();
}

float d3d_argf(CPU *c, int n)
{
    uint32_t u = ARG(n);
    float f;
    memcpy(&f, &u, 4);
    return f;
}

void d3d_unsupported(CPU *c, const char *name, int nargs)
{
    LOG(LOG_ALWAYS, "%s is not supported (called from %08x)", name, R32(c->esp));
    api_return(c, 0x8876086cu, nargs);   /* D3DERR_INVALIDCALL */
}

/* ------------------------------------------------------------------ IUnknown */
static const struct { const GUID *iid; int kind; } iids[] = {
    {&IID_IDirect3D9, DK_IDirect3D9}, {&IID_IDirect3DDevice9, DK_IDirect3DDevice9},
    {&IID_IDirect3DResource9, DK_IDirect3DResource9}, {&IID_IDirect3DVertexBuffer9, DK_IDirect3DVertexBuffer9},
    {&IID_IDirect3DVolume9, DK_IDirect3DVolume9}, {&IID_IDirect3DSwapChain9, DK_IDirect3DSwapChain9},
    {&IID_IDirect3DSurface9, DK_IDirect3DSurface9}, {&IID_IDirect3DIndexBuffer9, DK_IDirect3DIndexBuffer9},
    {&IID_IDirect3DBaseTexture9, DK_IDirect3DBaseTexture9}, {&IID_IDirect3DTexture9, DK_IDirect3DTexture9},
    {&IID_IDirect3DCubeTexture9, DK_IDirect3DCubeTexture9}, {&IID_IDirect3DVolumeTexture9, DK_IDirect3DVolumeTexture9},
    {&IID_IDirect3DVertexDeclaration9, DK_IDirect3DVertexDeclaration9},
    {&IID_IDirect3DVertexShader9, DK_IDirect3DVertexShader9}, {&IID_IDirect3DPixelShader9, DK_IDirect3DPixelShader9},
    {&IID_IDirect3DStateBlock9, DK_IDirect3DStateBlock9}, {&IID_IDirect3DQuery9, DK_IDirect3DQuery9},
};

HOSTFN(sp_any_QueryInterface, 3)
{
    void *self = d3d_host(ARG(0));
    Ent *me = ent_of_guest(ARG(0));
    GUID g;
    memcpy(&g, gptr(ARG(1)), sizeof g);
    void *o = NULL;
    uint32_t r = (uint32_t)((HRESULT (*)(void *, const GUID *, void **))VT(self)[0])(self, &g, &o);
    if ((int32_t)r < 0 || !o) {
        if (ARG(2)) W32(ARG(2), 0);
        LOG(LOG_D3D, "QueryInterface(" GUID_FMT ") on %s -> %08x", GUID_ARGS(ARG(1)), me ? d3d_classes[me->kind].iface : "?", r);
        return r;
    }
    int kind = me ? me->kind : DK_IDirect3DResource9;
    for (size_t i = 0; i < sizeof iids / sizeof *iids; i++)
        if (!memcmp(&g, iids[i].iid, sizeof g)) { kind = iids[i].kind; break; }
    if (o == self && me)
        kind = me->kind;                 /* the same object: keep its class */
    W32(ARG(2), d3d_wrap(kind, o));
    return r;
}

HOSTFN(sp_any_AddRef, 1)
{
    void *self = d3d_host(ARG(0));
    return ((uint32_t (*)(void *))VT(self)[1])(self);
}

HOSTFN(sp_any_Release, 1)
{
    void *self = d3d_host(ARG(0));
    Ent *e = ent_of_guest(ARG(0));
    int watched = e && e->watched;       /* (its watcher frees it as the object dies) */
    uint32_t r = ((uint32_t (*)(void *))VT(self)[2])(self);
    if (r == 0 && e && !watched) {
        pthread_mutex_lock(&dlock);
        ent_free_locked(e);
        pthread_mutex_unlock(&dlock);
    }
    return r;
}

/* SetPrivateData with D3DSPD_IUNKNOWN would hand DXVK a program object to reference count: kept
   out of DXVK (the data is stored as plain bytes instead, the pointer included) */
HOSTFN(sp_any_SetPrivateData, 5)
{
    void *self = d3d_host(ARG(0));
    GUID g;
    memcpy(&g, gptr(ARG(1)), sizeof g);
    uint32_t flags = ARG(4) & ~1u;
    return (uint32_t)((HRESULT (*)(void *, const GUID *, const void *, DWORD, DWORD))VT(self)[4])(
        self, &g, gptr(ARG(2)), ARG(3), flags);
}

HOSTFN(sp_any_GetPrivateData, 4)
{
    void *self = d3d_host(ARG(0));
    GUID g;
    memcpy(&g, gptr(ARG(1)), sizeof g);
    DWORD n = ARG(3) ? R32(ARG(3)) : 0;
    uint32_t r = (uint32_t)((HRESULT (*)(void *, const GUID *, void *, DWORD *))VT(self)[5])(
        self, &g, ARG(2) ? gptr(ARG(2)) : NULL, &n);
    if (ARG(3)) W32(ARG(3), n);
    return r;
}

/* ------------------------------------------------------------------ present parameters */
/* the program's D3DPRESENT_PARAMETERS: 14 dwords, hDeviceWindow at +28 */
static uint32_t bb_w, bb_h;              /* the back buffer's size (PORT_D3D9_KEEP_ASPECT) */

static void pp_in(uint32_t g, D3DPRESENT_PARAMETERS *pp, uint32_t focus)
{
    memset(pp, 0, sizeof *pp);
    pp->BackBufferWidth = R32(g);
    pp->BackBufferHeight = R32(g + 4);
    bb_w = pp->BackBufferWidth;
    bb_h = pp->BackBufferHeight;
    pp->BackBufferFormat = (D3DFORMAT)R32(g + 8);
    pp->BackBufferCount = R32(g + 12);
    pp->MultiSampleType = (D3DMULTISAMPLE_TYPE)R32(g + 16);
    pp->MultiSampleQuality = R32(g + 20);
    pp->SwapEffect = (D3DSWAPEFFECT)R32(g + 24);
    pp->hDeviceWindow = d3d_hwnd(R32(g + 28) ? R32(g + 28) : focus);
    pp->Windowed = R32(g + 32);
    pp->EnableAutoDepthStencil = R32(g + 36);
    pp->AutoDepthStencilFormat = (D3DFORMAT)R32(g + 40);
    pp->Flags = R32(g + 44);
    pp->FullScreen_RefreshRateInHz = R32(g + 48);
    pp->PresentationInterval = R32(g + 52);
    /* option vsync (off by default): frames wait for the screen's refresh (the game asks for
       immediate presents); with render_rate = screen the drawn frames then follow the screen */
    if (option_bool("vsync", 0))
        pp->PresentationInterval = 1;           /* D3DPRESENT_INTERVAL_ONE */
    else if (pp->PresentationInterval == 1)
        pp->PresentationInterval = 0x80000000u; /* D3DPRESENT_INTERVAL_IMMEDIATE */
    LOG(LOG_ALWAYS, "present parameters: %ux%u format %u x%u, ms %u, swap %u, %s, depth %u (format %u), "
        "flags %x, %u Hz, interval %x", pp->BackBufferWidth, pp->BackBufferHeight, pp->BackBufferFormat,
        pp->BackBufferCount, pp->MultiSampleType, pp->SwapEffect, pp->Windowed ? "windowed" : "full screen",
        pp->EnableAutoDepthStencil, pp->AutoDepthStencilFormat, pp->Flags, pp->FullScreen_RefreshRateInHz,
        pp->PresentationInterval);
    /* the desktop's mode is never changed: full screen becomes a window of the back buffer's size
       (the host window goes full screen on its own, borderless, with Alt+Enter) */
    if (!pp->Windowed) {
        pp->Windowed = TRUE;
        pp->FullScreen_RefreshRateInHz = 0;
    }
    if (pp->BackBufferWidth && pp->BackBufferHeight)
        host_window_resize((int)pp->BackBufferWidth, (int)pp->BackBufferHeight);
    port_d3d9_screen(pp->BackBufferWidth, pp->BackBufferHeight);
}

static void pp_out(uint32_t g, const D3DPRESENT_PARAMETERS *pp)
{
    W32(g, pp->BackBufferWidth);
    W32(g + 4, pp->BackBufferHeight);
    W32(g + 8, pp->BackBufferFormat);
    W32(g + 12, pp->BackBufferCount);
}

/* ------------------------------------------------------------------ IDirect3D9 */
static void *dxvk;
static void *(*dxvk_create9)(UINT);

static int alt_renderer;                /* the port's own renderer is the one running (port_d3d9_renderer) */

/* <PORT>_DUMP_CAPS=1 (a measuring aid for a port's own renderer: etm-native's VULKAN.md): the answers
   the game asks for at the start (caps, adapter, formats, modes), from whichever renderer runs, in
   the log */
static void dump_caps(void *d)
{
    D3DCAPS9 caps;
    D3DADAPTER_IDENTIFIER9 id;
    char hex[2 * sizeof caps + 1];
    if (((HRESULT (*)(void *, UINT, D3DDEVTYPE, D3DCAPS9 *))VT(d)[14])(d, 0, D3DDEVTYPE_HAL, &caps) >= 0) {
        for (size_t i = 0; i < sizeof caps; i++) sprintf(hex + 2 * i, "%02x", ((uint8_t *)&caps)[i]);
        LOG(LOG_ALWAYS, "caps %zu bytes: %s", sizeof caps, hex);
    }
    if (((HRESULT (*)(void *, UINT, DWORD, D3DADAPTER_IDENTIFIER9 *))VT(d)[5])(d, 0, 0, &id) >= 0)
        LOG(LOG_ALWAYS, "adapter: driver '%s' description '%s' device name '%s' vendor %04x device %04x "
            "subsys %08x revision %u whql %u version %llx", id.Driver, id.Description, id.DeviceName,
            (unsigned)id.VendorId, (unsigned)id.DeviceId, (unsigned)id.SubSysId, (unsigned)id.Revision,
            (unsigned)id.WHQLLevel, (unsigned long long)id.DriverVersion.QuadPart);
    static const uint32_t fmts[] = {D3DFMT_X8R8G8B8, D3DFMT_A8R8G8B8, D3DFMT_R5G6B5, D3DFMT_D24S8, D3DFMT_D24X8, D3DFMT_D24X4S4,
                                    D3DFMT_D32, D3DFMT_D16, D3DFMT_DXT1, D3DFMT_DXT5, D3DFMT_A4R4G4B4};
    for (size_t k = 0; k < sizeof fmts / sizeof *fmts; k++)
        for (uint32_t usage = 0; usage < 3; usage++)
            for (uint32_t rt = D3DRTYPE_SURFACE; rt <= D3DRTYPE_TEXTURE; rt += 2) {
                HRESULT r = ((HRESULT (*)(void *, UINT, D3DDEVTYPE, D3DFORMAT, DWORD, D3DRESOURCETYPE, D3DFORMAT))VT(d)[10])(
                    d, 0, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8, usage, (D3DRESOURCETYPE)rt, (D3DFORMAT)fmts[k]);
                LOG(LOG_ALWAYS, "CheckDeviceFormat(X8R8G8B8, usage %u, type %u, %u) -> %08x", usage, rt, fmts[k], (unsigned)r);
            }
    static const uint32_t msf[] = {D3DFMT_A8R8G8B8, D3DFMT_X8R8G8B8, D3DFMT_D24S8, D3DFMT_D24X8};
    for (size_t k = 0; k < sizeof msf / sizeof *msf; k++)
        for (uint32_t ms = 0; ms <= 16; ms++) {
            DWORD q = 0;
            HRESULT r = ((HRESULT (*)(void *, UINT, D3DDEVTYPE, D3DFORMAT, BOOL, D3DMULTISAMPLE_TYPE, DWORD *))VT(d)[11])(
                d, 0, D3DDEVTYPE_HAL, (D3DFORMAT)msf[k], TRUE, (D3DMULTISAMPLE_TYPE)ms, &q);
            LOG(LOG_ALWAYS, "CheckDeviceMultiSampleType(%u, windowed, %u) -> %08x quality %u", msf[k], ms, (unsigned)r, (unsigned)q);
        }
    LOG(LOG_ALWAYS, "CheckDeviceType(X8R8G8B8, X8R8G8B8, windowed) -> %08x, CheckDepthStencilMatch(D24X8) -> %08x",
        (unsigned)((HRESULT (*)(void *, UINT, D3DDEVTYPE, D3DFORMAT, D3DFORMAT, BOOL))VT(d)[9])(d, 0, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8, D3DFMT_X8R8G8B8, TRUE),
        (unsigned)((HRESULT (*)(void *, UINT, D3DDEVTYPE, D3DFORMAT, D3DFORMAT, D3DFORMAT))VT(d)[12])(d, 0, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8, D3DFMT_X8R8G8B8, D3DFMT_D24X8));
    UINT nm = ((UINT (*)(void *, UINT, D3DFORMAT))VT(d)[6])(d, 0, D3DFMT_X8R8G8B8);
    for (UINT i = 0; i < nm && i < 64; i++) {
        D3DDISPLAYMODE m;
        if (((HRESULT (*)(void *, UINT, D3DFORMAT, UINT, D3DDISPLAYMODE *))VT(d)[7])(d, 0, D3DFMT_X8R8G8B8, i, &m) >= 0)
            LOG(LOG_ALWAYS, "mode %u of %u: %ux%u %u Hz format %u", i, nm, m.Width, m.Height, m.RefreshRate, m.Format);
    }
    D3DDISPLAYMODE dm;
    if (((HRESULT (*)(void *, UINT, D3DDISPLAYMODE *))VT(d)[8])(d, 0, &dm) >= 0)
        LOG(LOG_ALWAYS, "adapter display mode: %ux%u %u Hz format %u", dm.Width, dm.Height, dm.RefreshRate, dm.Format);
}

/* option shadow_filter = original | 3 | 5 | 7: DXVK's d3d9.shadowFilter (third_party/dxvk/
   dxvk-soft-shadows.patch; without the patch DXVK ignores it), the shadow map read through a smooth
   filter that many texels square where a game's shaders take one hardware 2x2 comparison sample */
static int shadow_filter_opt(void)
{
    int n = atoi(option_str("shadow_filter", PORT_D3D9_SHADOW_FILTER));
    return n == 3 || n == 5 || n == 7 ? n : 0;
}

/* option anisotropic = off | 2 | 4 | 8 | 16: the level, or -1 (the game's own) */
/* The card the program is told it has under --test (sp_IDirect3D9_GetAdapterIdentifier, below):
   option test_card = nvidia (the default) | amd | intel | real, and test_vram = MB (default 2047).
   Each but real is the same on every PC, so a game that does something of its own for a vendor can
   have that tested, and recorded, on any PC; real is the PC's own card (runs that can't be compared
   between PCs). */
/* max_point: D3DCAPS9.MaxPointSize, which DXVK takes from the Vulkan driver's pointSizeRange (the one
   capability that comes from the card: Nitronic Rush kept it, 8191.875 on RADV, 2047.9375 on NVIDIA's
   driver [verified: its memory at frame 100]); each test card gives its vendor's driver's value
   (Intel's: ANV's 255.875 [guess: from Mesa's limits, not measured]) */
typedef struct { const char *name; uint32_t vendor, device; const char *pci_vendor, *pci_device, *desc, *driver; float max_point; } TestCard;
static const TestCard test_cards[] = {
    {"nvidia", 0x10de, 0x2487, "10DE", "2487", "NVIDIA GeForce RTX 3060", "nvd3dum.dll", 2047.9375f},
    {"amd", 0x1002, 0x73df, "1002", "73DF", "AMD Radeon RX 6700 XT", "aticfx32.dll", 8191.875f},
    {"intel", 0x8086, 0x3e92, "8086", "3E92", "Intel(R) UHD Graphics 630", "igdumd32.dll", 255.875f},
};
/* the test card, or NULL: not --test, or test_card = real */
static const TestCard *test_card(void)
{
    static const TestCard *card;
    static int known;
    if (!deterministic)
        return NULL;
    if (!known) {
        const char *v = option_str("test_card", "nvidia");
        known = 1;
        for (size_t i = 0; i < sizeof test_cards / sizeof *test_cards; i++)
            if (!strcasecmp(v, test_cards[i].name))
                card = &test_cards[i];
        if (!card && strcasecmp(v, "real"))
            fatal("option test_card = %s: nvidia, amd, intel or real", v);
        LOG(LOG_ALWAYS, "test card: %s", card ? card->desc : "the PC's own");
    }
    return card;
}
static uint32_t test_vram_bytes(void)
{
    long mb = atol(option_str("test_vram", "2047"));
    return mb < 1 ? 1u << 20 : mb > 4095 ? 4095u << 20 : (uint32_t)mb << 20;
}

static int anisotropic_opt(void)
{
    int an = atoi(option_str("anisotropic", PORT_D3D9_ANISOTROPIC));
    return an == 2 || an == 4 || an == 8 || an == 16 ? an : -1;
}

/* Both applied while the game runs (a row in its own Video Options: Stranglehold), through DXVK's
   DXVK_D3D9SetSamplerAnisotropy / DXVK_D3D9SetShadowFilter on the device (third_party/dxvk/
   dxvk-live-options.patch; a DXVK without the patch takes them at the next start). From L.A. Rush's
   d3d9.c. Called by options_changed() (options.c) */
static void (*dxvk_set_aniso)(void *, int32_t), (*dxvk_set_shadow)(void *, int32_t);
static void *dxvk_device;               /* the device DXVK made (not a port's own renderer's) */
void d3d9_options(void)
{
    if (!dxvk_device)
        return;
    if (dxvk_set_aniso)
        dxvk_set_aniso(dxvk_device, anisotropic_opt());
    if (dxvk_set_shadow)
        dxvk_set_shadow(dxvk_device, shadow_filter_opt());
    LOG(LOG_ALWAYS, "options: anisotropic %d, shadow filter %d%s", anisotropic_opt(), shadow_filter_opt(),
        dxvk_set_aniso ? "" : " (this DXVK takes them at the next start)");
}

API(D3D9, Direct3DCreate9, 1)
{
    /* the port's own renderer if it gives one (etm-native: option renderer = vulkan): the same COM
       interfaces, so everything below and d3d9_msaa.c call either the same way; asked until it
       first says no, then DXVK */
    static int alt_off;
    if (!alt_off) {
        void *d = port_d3d9_renderer(ARG(0));
        if (d) {
            /* (the classes' guest vtables made once, as on DXVK's path: made at every call, a
               game's second Direct3DCreate9 allocated them again and moved every later object) */
            if (!alt_renderer) d3d_classes_init();
            alt_renderer = 1;
            LOG(LOG_ALWAYS, "Direct3DCreate9(%u) -> %p (the port's own renderer)", ARG(0), d);
            if (port_getenv("DUMP_CAPS")) dump_caps(d);
            return d3d_wrap_new(DK_IDirect3D9, d);
        }
        alt_off = 1;
    }
    if (!dxvk) {
        char dir[1024], path[1200];
        ssize_t n = readlink("/proc/self/exe", dir, sizeof dir - 1);
        dir[n > 0 ? n : 0] = 0;
        char *slash = strrchr(dir, '/');
        if (slash) *slash = 0;
        snprintf(path, sizeof path, "%s/lib/libdxvk_d3d9.so.0", dir);
        setenv("DXVK_WSI_DRIVER", "SDL3", 0);
        static char logdir[1100];
        snprintf(logdir, sizeof logdir, "%s", user_dir);
        setenv("DXVK_LOG_PATH", logdir, 0);
        setenv("DXVK_STATE_CACHE_PATH", logdir, 0);
        /* option anisotropic = off | 2 | 4 | 8 | 16 (default PORT_D3D9_ANISOTROPIC, "16"): textures
           stay sharp at a slant; option shadow_filter (above); the port's own settings after them */
        {
            static char conf[1024];
            int an = anisotropic_opt();
            int sf = shadow_filter_opt();
            const char *more = port_d3d9_dxvk_config();
            /* (a hidden window, --hidden, is never shown: presenting without waiting for the
               screen keeps a compositor that never draws it from holding the frame up) */
            const TestCard *tc = test_card();
            char card[200] = "";
            if (tc)                 /* (DXVK's own answers that follow the vendor: the same card) */
                snprintf(card, sizeof card, " d3d9.customVendorId = %s; d3d9.customDeviceId = %s;"
                         " d3d9.customDeviceDesc = \"%s\";", tc->pci_vendor, tc->pci_device, tc->desc);
            snprintf(conf, sizeof conf, "d3d9.samplerAnisotropy = %d; d3d9.shadowFilter = %d;%s%s%s%s", an, sf,
                     hidden_window ? " d3d9.presentInterval = 0;" : "", card,
                     more ? " " : "", more ? more : "");
            setenv("DXVK_CONFIG", conf, 0);
        }
        dxvk = dlopen(path, RTLD_NOW | RTLD_LOCAL);
        if (!dxvk)
            fatal("cannot load DXVK (%s): %s", path, dlerror());
        dxvk_create9 = (void *(*)(UINT))dlsym(dxvk, "Direct3DCreate9");
        if (!dxvk_create9)
            fatal("DXVK has no Direct3DCreate9");
        dxvk_set_aniso = (void (*)(void *, int32_t))dlsym(dxvk, "DXVK_D3D9SetSamplerAnisotropy");
        dxvk_set_shadow = (void (*)(void *, int32_t))dlsym(dxvk, "DXVK_D3D9SetShadowFilter");
        d3d_classes_init();
    }
    if (!host_sdl_window())
        LOG(LOG_ALWAYS, "Direct3DCreate9 without a host window (headless run): DXVK cannot present");
    void *d = dxvk_create9(ARG(0));
    LOG(LOG_ALWAYS, "Direct3DCreate9(%u) -> %p", ARG(0), d);
    if (d && port_getenv("DUMP_CAPS")) dump_caps(d);
    return d3d_wrap_new(DK_IDirect3D9, d);
}

HOSTFN(sp_IDirect3D9_CreateDevice, 7)
{
    void *self = d3d_host(ARG(0));
    uint32_t flags = ARG(4);
    D3DPRESENT_PARAMETERS pp;
    pp_in(ARG(5), &pp, ARG(3));
    /* Direct3D 9 sets the FPU to single precision unless told to preserve it: so does this, on the
       program's control word; DXVK always preserves (the host FPU is not its to change) */
    if (!(flags & D3DCREATE_FPU_PRESERVE))
        fpu_setcw(c, c->fcw & ~0x300u);
    void *dev = NULL;
    HRESULT (*create)(void *, UINT, D3DDEVTYPE, HWND, DWORD, D3DPRESENT_PARAMETERS *, void **) =
        (HRESULT (*)(void *, UINT, D3DDEVTYPE, HWND, DWORD, D3DPRESENT_PARAMETERS *, void **))VT(self)[16];
    uint32_t r = (uint32_t)create(self, ARG(1), (D3DDEVTYPE)ARG(2), d3d_hwnd(ARG(3)), flags | D3DCREATE_FPU_PRESERVE, &pp, &dev);
    if ((int32_t)r >= 0) msaa_device(dev);
    if ((int32_t)r >= 0 && !alt_renderer) dxvk_device = dev;
    LOG(LOG_ALWAYS, "CreateDevice(adapter %u, type %u, flags %x) -> %08x", ARG(1), ARG(2), flags, r);
    pp_out(ARG(5), &pp);
    if (ARG(6)) W32(ARG(6), (int32_t)r >= 0 ? d3d_wrap_new(DK_IDirect3DDevice9, dev) : 0);
    return r;
}

/* THE DISPLAY MODES: the renderer (DXVK, or ours copying it) lists the first screen's modes, so a
   test run saw whichever monitors were plugged in, and its memory followed (the game keeps the
   list): an A/B baseline saved with three screens connected no longer matched with one
   [verified: 2026-10-29, the level loader's finding; frame 10, six calls fewer]. Under --test
   the modes are a fixed list and the desktop 1920x1080 at 60 Hz (as host_desktop_size says for
   test runs); otherwise the renderer's answers. */
static const uint16_t test_modes[][2] = {
    {640, 480}, {800, 600}, {1024, 768}, {1152, 864}, {1280, 720}, {1280, 768}, {1280, 800}, {1280, 960},
    {1280, 1024}, {1360, 768}, {1366, 768}, {1440, 900}, {1600, 900}, {1600, 1200}, {1680, 1050},
    {1920, 1080}, {1920, 1200}, {2560, 1440}, {2560, 1600}};
#define NTEST_MODES ((UINT)(sizeof test_modes / sizeof *test_modes))
static int test_mode_format(D3DFORMAT f) { return f == D3DFMT_X8R8G8B8 || f == D3DFMT_A8R8G8B8; }

/* the fixed modes and desktop: under --test, and on a PC with no screen (SDL's offscreen driver,
   where DXVK's desktop is 0x0: Stranglehold sized its window from it and never made its device) */
static int fixed_modes(uint32_t d3d)
{
    static int none = -1;
    if (deterministic)
        return 1;
    extern int host_no_screen(void);
    if (none < 0 && host_no_screen()) {
        none = 1;
        LOG(LOG_ALWAYS, "D3D9: no screen (SDL offscreen): the fixed modes and a 1920x1080 desktop");
    }
    if (none < 0) {
        D3DDISPLAYMODE m = {0};
        void *self = d3d_host(d3d);
        HRESULT r = ((HRESULT (*)(void *, UINT, D3DDISPLAYMODE *))VT(self)[8])(self, 0, &m);
        none = r < 0 || m.Width < 320 || m.Height < 240;
        if (none)
            LOG(LOG_ALWAYS, "D3D9: no screen (desktop %ux%u): the fixed modes and a 1920x1080 desktop", m.Width, m.Height);
    }
    return none;
}

HOSTFN(sp_IDirect3D9_GetAdapterModeCount, 3)
{
    if (fixed_modes(ARG(0)))
        return ARG(1) == 0 && test_mode_format((D3DFORMAT)ARG(2)) ? NTEST_MODES : 0;
    void *self = d3d_host(ARG(0));
    return (uint32_t)((UINT (*)(void *, UINT, D3DFORMAT))VT(self)[6])(self, (UINT)ARG(1), (D3DFORMAT)ARG(2));
}

HOSTFN(sp_IDirect3D9_EnumAdapterModes, 5)
{
    if (fixed_modes(ARG(0))) {
        if (ARG(1) != 0 || !test_mode_format((D3DFORMAT)ARG(2)) || ARG(3) >= NTEST_MODES || !ARG(4))
            return D3DERR_INVALIDCALL;
        D3DDISPLAYMODE m = {test_modes[ARG(3)][0], test_modes[ARG(3)][1], 60, (D3DFORMAT)ARG(2)};
        memcpy((void *)(uintptr_t)ARG(4), &m, sizeof m);
        return D3D_OK;
    }
    void *self = d3d_host(ARG(0));
    uint32_t r = (uint32_t)((HRESULT (*)(void *, UINT, D3DFORMAT, UINT, D3DDISPLAYMODE *))VT(self)[7])(
        self, (UINT)ARG(1), (D3DFORMAT)ARG(2), (UINT)ARG(3), (D3DDISPLAYMODE *)(uintptr_t)ARG(4));
    if ((int32_t)r < 0 && r != 0x8876086au) LOG(LOG_D3D, "IDirect3D9::EnumAdapterModes -> %08x", r);
    return r;
}

/* The graphics card as the program sees it. Under --test the test card (test_card, above: the
   same on every PC; 2047 MB of texture memory by default, as L.A. Rush's and Enter the Matrix's
   renderers answer), so a recorded run doesn't depend on the PC's card: Nitronic Rush kept a float
   that was 8191.9 on an AMD card and 2047.9 on two GeForces. The program's structure is 1100
   bytes and the host's 1104 (padding): DXVK fills a host copy and the program gets its 1100. */
HOSTFN(sp_IDirect3D9_GetAdapterIdentifier, 4)
{
    uint32_t out = ARG(3);
    if (!out)
        return D3DERR_INVALIDCALL;
    D3DADAPTER_IDENTIFIER9 id;
    memset(&id, 0, sizeof id);
    uint32_t r;
    const TestCard *tc = test_card();
    if (tc) {
        if (ARG(1) != 0)
            return D3DERR_INVALIDCALL;
        snprintf(id.Driver, sizeof id.Driver, "%s", tc->driver);
        snprintf(id.Description, sizeof id.Description, "%s", tc->desc);
        snprintf(id.DeviceName, sizeof id.DeviceName, "\\\\.\\DISPLAY1");
        id.DriverVersion.QuadPart = INT64_MAX;
        id.VendorId = tc->vendor;
        id.DeviceId = tc->device;
        static const uint8_t guid[16] = {0x41, 0x6e, 0x74, 0x69, 0x53, 0x74, 0x61, 0x74,
                                         0x69, 0x63, 0x20, 0x74, 0x65, 0x73, 0x74, 0x21};
        memcpy(&id.DeviceIdentifier, guid, 16);
        r = D3D_OK;
    } else {
        void *self = d3d_host(ARG(0));
        r = (uint32_t)((HRESULT (*)(void *, UINT, DWORD, D3DADAPTER_IDENTIFIER9 *))VT(self)[5])(self, (UINT)ARG(1),
            (DWORD)ARG(2), &id);
        if ((int32_t)r < 0) {
            LOG(LOG_D3D, "IDirect3D9::GetAdapterIdentifier -> %08x", r);
            return r;
        }
    }
    memcpy(gptr(out), &id, 1100);
    return r;
}
/* the capabilities: DXVK's, with the card's own one (MaxPointSize) the test card's under --test (the
   structure is 304 bytes on both sides, all 4-byte fields) */
static void caps_test(uint32_t caps, uint32_t r)
{
    const TestCard *tc = test_card();
    if (tc && caps && (int32_t)r >= 0)
        ((D3DCAPS9 *)gptr(caps))->MaxPointSize = tc->max_point;
}
HOSTFN(sp_IDirect3D9_GetDeviceCaps, 4)
{
    void *self = d3d_host(ARG(0));
    uint32_t r = (uint32_t)((HRESULT (*)(void *, UINT, D3DDEVTYPE, D3DCAPS9 *))VT(self)[14])(self, (UINT)ARG(1),
        (D3DDEVTYPE)ARG(2), (D3DCAPS9 *)(uintptr_t)ARG(3));
    if ((int32_t)r < 0 && r != 0x8876086au) LOG(LOG_D3D, "IDirect3D9::GetDeviceCaps -> %08x", r);
    caps_test(ARG(3), r);
    return r;
}
HOSTFN(sp_IDirect3DDevice9_GetDeviceCaps, 2)
{
    void *self = d3d_host(ARG(0));
    uint32_t r = (uint32_t)((HRESULT (*)(void *, D3DCAPS9 *))VT(self)[7])(self, (D3DCAPS9 *)(uintptr_t)ARG(1));
    if ((int32_t)r < 0 && r != 0x8876086au) LOG(LOG_D3D, "IDirect3DDevice9::GetDeviceCaps -> %08x", r);
    caps_test(ARG(1), r);
    return r;
}
HOSTFN(sp_IDirect3DDevice9_GetAvailableTextureMem, 1)
{
    if (test_card())
        return test_vram_bytes();
    void *self = d3d_host(ARG(0));
    return (uint32_t)((UINT (*)(void *))VT(self)[4])(self);
}

HOSTFN(sp_IDirect3D9_GetAdapterDisplayMode, 3)
{
    if (fixed_modes(ARG(0))) {
        if (ARG(1) != 0 || !ARG(2))
            return D3DERR_INVALIDCALL;
        D3DDISPLAYMODE m = {1920, 1080, 60, D3DFMT_X8R8G8B8};
        memcpy((void *)(uintptr_t)ARG(2), &m, sizeof m);
        return D3D_OK;
    }
    void *self = d3d_host(ARG(0));
    uint32_t r = (uint32_t)((HRESULT (*)(void *, UINT, D3DDISPLAYMODE *))VT(self)[8])(self, (UINT)ARG(1),
        (D3DDISPLAYMODE *)(uintptr_t)ARG(2));
    if ((int32_t)r < 0 && r != 0x8876086au) LOG(LOG_D3D, "IDirect3D9::GetAdapterDisplayMode -> %08x", r);
    return r;
}

HOSTFN(sp_IDirect3D9_GetAdapterMonitor, 2) { return 0x00120001u; }
HOSTFN(sp_IDirect3D9_RegisterSoftwareDevice, 2) { return 0x8876086cu; }

/* ------------------------------------------------------------------ IDirect3DDevice9 */
HOSTFN(sp_IDirect3DDevice9_Reset, 2)
{
    void *self = d3d_host(ARG(0));
    D3DPRESENT_PARAMETERS pp;
    pp_in(ARG(1), &pp, 0);
    msaa_reset();                               /* (its targets go before the device's reset) */
    uint32_t r = (uint32_t)((HRESULT (*)(void *, D3DPRESENT_PARAMETERS *))VT(self)[16])(self, &pp);
    if ((int32_t)r >= 0) msaa_device(self);
    LOG(LOG_ALWAYS, "Reset -> %08x", r);
    pp_out(ARG(1), &pp);
    return r;
}

HOSTFN(sp_IDirect3DDevice9_CreateAdditionalSwapChain, 3)
{
    void *self = d3d_host(ARG(0));
    D3DPRESENT_PARAMETERS pp;
    pp_in(ARG(1), &pp, 0);
    void *sc = NULL;
    uint32_t r = (uint32_t)((HRESULT (*)(void *, D3DPRESENT_PARAMETERS *, void **))VT(self)[13])(self, &pp, &sc);
    pp_out(ARG(1), &pp);
    if (ARG(2)) W32(ARG(2), (int32_t)r >= 0 ? d3d_wrap_new(DK_IDirect3DSwapChain9, sc) : 0);
    return r;
}

HOSTFN(sp_IDirect3DDevice9_GetCreationParameters, 2)
{
    void *self = d3d_host(ARG(0));
    D3DDEVICE_CREATION_PARAMETERS p;
    uint32_t r = (uint32_t)((HRESULT (*)(void *, D3DDEVICE_CREATION_PARAMETERS *))VT(self)[9])(self, &p);
    W32(ARG(1), p.AdapterOrdinal);
    W32(ARG(1) + 4, p.DeviceType);
    W32(ARG(1) + 8, main_hwnd);
    W32(ARG(1) + 12, p.BehaviorFlags & ~(uint32_t)D3DCREATE_FPU_PRESERVE);
    return r;
}

/* PICTURES OF FRAMES. <PORT>_SHOT="frame,frame,...": the back buffer of those presented frames saved
   as shot_<frame>.png in the user folder (checking the picture without capturing the desktop);
   "+frame" counts from the scripted input's mark (input.h: a level loader sets it). And the
   runtime's --shot FRAME FILE (main.c): the back buffer is read before the frame is presented, when
   shot_due() says so, and written when main.c asks for it (d3d_write_png, after the present). */
#include <zlib.h>
static void png_chunk(FILE *f, const char *type, const uint8_t *d, uint32_t n)
{
    uint8_t h[8] = {n >> 24, n >> 16, n >> 8, n, type[0], type[1], type[2], type[3]};
    fwrite(h, 1, 8, f);
    if (n) fwrite(d, 1, n, f);
    uint32_t crc = crc32(0, (const uint8_t *)type, 4);
    if (n) crc = crc32(crc, d, n);         /* (zlib's crc32 of a null buffer is its initial value, 0) */
    uint8_t t[4] = {crc >> 24, crc >> 16, crc >> 8, crc};
    fwrite(t, 1, 4, f);
}

/* the last frame read: PNG rows (a filter byte, then R G B a pixel) */
static struct { uint8_t *raw; uint32_t w, h, format; unsigned long frame; } shot;

/* the back buffer (a surface of dev's) read into shot: 1 if it was */
static int shot_read(void *dev, void *bb)
{
    void *sys = NULL;
    int ok = 0;
    D3DSURFACE_DESC d;
    ((HRESULT (*)(void *, D3DSURFACE_DESC *))VT(bb)[12])(bb, &d);
    if (((HRESULT (*)(void *, UINT, UINT, D3DFORMAT, D3DPOOL, void **, HANDLE *))VT(dev)[36])(
            dev, d.Width, d.Height, d.Format, D3DPOOL_SYSTEMMEM, &sys, NULL) >= 0 &&
        ((HRESULT (*)(void *, void *, void *))VT(dev)[32])(dev, bb, sys) >= 0) {
        D3DLOCKED_RECT lr;
        if (((HRESULT (*)(void *, D3DLOCKED_RECT *, const RECT *, DWORD))VT(sys)[13])(sys, &lr, NULL, D3DLOCK_READONLY) >= 0) {
            uint32_t w = d.Width, h = d.Height;
            size_t rowb = 1 + 3 * (size_t)w;
            free(shot.raw);
            shot.raw = malloc(rowb * h);
            for (uint32_t y = 0; y < h; y++) {
                const uint8_t *src = (const uint8_t *)lr.pBits + (size_t)y * lr.Pitch;
                uint8_t *dst = shot.raw + y * rowb;
                dst[0] = 0;
                for (uint32_t x = 0; x < w; x++) {          /* X8R8G8B8 / A8R8G8B8: B G R A */
                    dst[1 + 3 * x] = src[4 * x + 2];
                    dst[2 + 3 * x] = src[4 * x + 1];
                    dst[3 + 3 * x] = src[4 * x];
                }
            }
            ((HRESULT (*)(void *))VT(sys)[14])(sys);
            shot.w = w;
            shot.h = h;
            shot.format = d.Format;
            shot.frame = frame_count + 1;
            ok = 1;
        }
    }
    if (sys) ((ULONG (*)(void *))VT(sys)[2])(sys);
    return ok;
}

static int shot_write(const char *path)
{
    if (!shot.raw) return 0;
    size_t rowb = 1 + 3 * (size_t)shot.w;
    uLongf zn = compressBound(rowb * shot.h);
    uint8_t *z = malloc(zn);
    compress2(z, &zn, shot.raw, rowb * shot.h, 6);
    FILE *f = fopen(path, "wb");
    if (f) {
        static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 13, 10, 26, 10};
        uint32_t w = shot.w, h = shot.h;
        fwrite(sig, 1, 8, f);
        uint8_t ih[13] = {w >> 24, w >> 16, w >> 8, w, h >> 24, h >> 16, h >> 8, h, 8, 2, 0, 0, 0};
        png_chunk(f, "IHDR", ih, 13);
        png_chunk(f, "IDAT", z, (uint32_t)zn);
        png_chunk(f, "IEND", NULL, 0);
        fclose(f);
        LOG(LOG_ALWAYS, "frame %lu saved to %s (%ux%u, format %u)", shot.frame, path, w, h, shot.format);
    }
    free(z);
    return f != NULL;
}

/* main.c's --shot, after the frame read below was presented */
int d3d_write_png(const char *path)
{
    return shot.raw && shot.frame == frame_count && shot_write(path);
}

/* before a present: is a picture of this frame wanted? (1: <PORT>_SHOT's, written at once to the
   user folder; 2: --shot's, kept for d3d_write_png; 3: both) */
long input_script_mark_frame(void);
static int shot_wanted(void)
{
    static int parsed;
    static unsigned long want[1024];
    static char rel[1024];
    static int nwant;
    if (!parsed) {
        parsed = 1;
        const char *e = port_getenv("SHOT");
        for (const char *p = e; p && *p && nwant < 1024; ) {
            rel[nwant] = *p == '+';
            want[nwant++] = strtoul(p + (*p == '+'), (char **)&p, 10);
            while (*p == ',' || *p == ' ') p++;
        }
    }
    int hit = 0;
    long mark = nwant ? input_script_mark_frame() : -1;
    for (int i = 0; i < nwant; i++)
        hit |= rel[i] ? mark >= 0 && want[i] + (unsigned long)mark == frame_count + 1 : want[i] == frame_count + 1;
    return hit | (shot_due() ? 2 : 0);
}

/* the back buffer bb of device dev read, and saved as <PORT>_SHOT asks */
static void shot_take(void *dev, void *bb, int wanted)
{
    if (!shot_read(dev, bb) || !(wanted & 1)) return;
    char path[1200];
    snprintf(path, sizeof path, "%s/shot_%lu.png", user_dir, frame_count + 1);
    shot_write(path);
}

static void shot_device(void *dev)
{
    int wanted = shot_wanted();
    if (!wanted) return;
    void *bb = NULL;
    if (((HRESULT (*)(void *, UINT, UINT, D3DBACKBUFFER_TYPE, void **))VT(dev)[18])(dev, 0, 0, D3DBACKBUFFER_TYPE_MONO, &bb) < 0)
        return;
    shot_take(dev, bb, wanted);
    ((ULONG (*)(void *))VT(bb)[2])(bb);
}

/* PORT_D3D9_KEEP_ASPECT (stranglehold-native): the picture keeps its shape. A back buffer whose
   shape is not the window's (a game's 1024 x 768 on a 16:10 screen) is shown centred at the
   window's height or width, the rest black (DXVK clears what the destination rectangle leaves),
   not stretched. At the window's own shape it fills the window as before. */
static const RECT *present_dest(RECT *r)
{
    if (!PORT_D3D9_KEEP_ASPECT)
        return NULL;
    int ww, wh;
    host_window_pixels(&ww, &wh);
    {
        static int lw, lh; static uint32_t lbw, lbh;
        if (ww != lw || wh != lh || bb_w != lbw || bb_h != lbh) {
            LOG(LOG_ALWAYS, "present: window %dx%d pixels, back buffer %ux%u", ww, wh, bb_w, bb_h);
            lw = ww; lh = wh; lbw = bb_w; lbh = bb_h;
        }
    }
    if (ww <= 0 || wh <= 0 || !bb_w || !bb_h)
        return NULL;
    double wa = (double)ww / wh, ba = (double)bb_w / bb_h;
    if (fabs(wa - ba) < 0.01 * ba)
        return NULL;
    if (wa > ba) {                          /* the window is wider: bars at the sides */
        int w = (int)lround(wh * ba);
        r->left = (ww - w) / 2; r->right = r->left + w; r->top = 0; r->bottom = wh;
    } else {                                /* taller: bars above and below */
        int h = (int)lround(ww / ba);
        r->top = (wh - h) / 2; r->bottom = r->top + h; r->left = 0; r->right = ww;
    }
    return r;
}

HOSTFN(sp_IDirect3DDevice9_Present, 5)
{
    void *self = d3d_host(ARG(0));
    shot_device(self);
    RECT dr;
    const RECT *dest = ARG(2) ? (const RECT *)gptr(ARG(2)) : present_dest(&dr);
    uint32_t r = (uint32_t)((HRESULT (*)(void *, const RECT *, const RECT *, HWND, const RGNDATA *))VT(self)[17])(
        self, (const RECT *)gptr(ARG(1)), dest, NULL, (const RGNDATA *)gptr(ARG(4)));
    d3d_present_done();
    return r;
}

HOSTFN(sp_IDirect3DDevice9_GetNPatchMode, 1)
{
    LOG(LOG_ALWAYS, "GetNPatchMode: returns 0 (N-patches are never on)");
    return 0;
}

/* ------------------------------------------------------------------ shader substitution */
/* Option shaders = original (the default) | improved (larush-native's mechanism). With improved, a shader whose bytecode's FNV-1a 64 hash names a
   replacement in data/shaders/ (<hash>.vsh / .psh, shader assembly; tools/d3dasm.py assembles them
   at build time into gen/shaders_gen.c: tools/d3d9/d3dasm.py ctable) is created from ours instead; the program gets the object
   as before (its shader table holds whatever CreateVertexShader returns), so nothing above the
   device sees a difference. original never looks. */
/* (a port without replacements needs no table: these empty ones stand in) */
__attribute__((weak)) const int shader_sub_count = 0;
__attribute__((weak)) const uint64_t shader_sub_hash[1];
__attribute__((weak)) const uint32_t shader_sub_len[1];
__attribute__((weak)) const uint32_t *const shader_sub_code[1];
__attribute__((weak)) const char *const shader_sub_name[1];

static int shaders_improved(void)
{
    static int improved = -1;
    if (improved < 0)
        improved = !strcasecmp(option_str("shaders", "original"), "improved");
    return improved;
}

/* the bytecode's length in tokens, end token included (0: not a shader). Shader model 2 and up
   give each instruction's length; in 1.x an instruction's parameters are the tokens after it with
   bit 31 set (def's four floats aside). */
static uint32_t shader_tokens(const uint32_t *w)
{
    if (w[0] >> 16 != 0xfffe && w[0] >> 16 != 0xffff)
        return 0;
    uint32_t major = (w[0] >> 8) & 0xff, i = 1;
    while (i < 0x10000) {
        uint32_t t = w[i], op = t & 0xffff, n;
        if (t == 0xffff)
            return i + 1;
        if (op == 0xfffe) n = (t >> 16) & 0x7fff;
        else if (major >= 2) n = (t >> 24) & 15;
        else if (op == 81) n = 5;
        else for (n = 0; w[i + 1 + n] & 0x80000000u; n++) ;
        i += 1 + n;
    }
    return 0;
}

static const DWORD *shader_code(uint32_t guest, int ps)
{
    static uint8_t logged[256];
    const DWORD *code = (const DWORD *)gptr(guest);
    if (!shaders_improved() || !guest)
        return code;
    uint32_t n = shader_tokens(code);
    uint64_t h = 0xcbf29ce484222325ull;
    const uint8_t *b = (const uint8_t *)code;
    for (uint32_t i = 0; i < n * 4; i++)
        h = (h ^ b[i]) * 0x100000001b3ull;
    for (int i = 0; i < shader_sub_count; i++)
        if (shader_sub_hash[i] == h) {
            if (i < 256 && !logged[i]) {
                logged[i] = 1;
                LOG(LOG_ALWAYS, "shaders: %s %016llx replaced by data/shaders/%s", ps ? "pixel shader" : "vertex shader",
                    (unsigned long long)h, shader_sub_name[i]);
            }
            return (const DWORD *)shader_sub_code[i];
        }
    LOG(LOG_D3D, "shaders: %s %016llx (%u tokens) kept", ps ? "pixel shader" : "vertex shader", (unsigned long long)h, n);
    return code;
}

HOSTFN(sp_IDirect3DDevice9_CreateVertexShader, 3)
{
    void *self = d3d_host(ARG(0));
    void *o = NULL;
    const DWORD *code = shader_code(ARG(1), 0);
    uint32_t r = (uint32_t)((HRESULT (*)(void *, const DWORD *, void **))VT(self)[91])(self, code, ARG(2) ? &o : NULL);
    if (ARG(2)) W32(ARG(2), o ? d3d_wrap_new(DK_IDirect3DVertexShader9, o) : 0);
    if ((int32_t)r < 0 && (r != 0x8876086au || code != (const DWORD *)gptr(ARG(1))))
        LOG(code != (const DWORD *)gptr(ARG(1)) ? LOG_ALWAYS : LOG_D3D, "IDirect3DDevice9::CreateVertexShader -> %08x", r);
    return r;
}

HOSTFN(sp_IDirect3DDevice9_CreatePixelShader, 3)
{
    void *self = d3d_host(ARG(0));
    void *o = NULL;
    const DWORD *code = shader_code(ARG(1), 1);
    uint32_t r = (uint32_t)((HRESULT (*)(void *, const DWORD *, void **))VT(self)[106])(self, code, ARG(2) ? &o : NULL);
    if (ARG(2)) W32(ARG(2), o ? d3d_wrap_new(DK_IDirect3DPixelShader9, o) : 0);
    if ((int32_t)r < 0 && (r != 0x8876086au || code != (const DWORD *)gptr(ARG(1))))
        LOG(code != (const DWORD *)gptr(ARG(1)) ? LOG_ALWAYS : LOG_D3D, "IDirect3DDevice9::CreatePixelShader -> %08x", r);
    return r;
}

/* ------------------------------------------------------------------ pass-throughs
   (larush-native changed these for LA Rush: UI squeezing, fog distances, lighting constants;
   here a port changes them through its hooks) */

HOSTFN(sp_IDirect3DDevice9_SetStreamSource, 5)
{
    void *self = d3d_host(ARG(0));
    return (uint32_t)((HRESULT (*)(void *, UINT, void *, UINT, UINT))VT(self)[100])(
        self, (UINT)ARG(1), (void *)d3d_host_or_null(ARG(2)), (UINT)ARG(3), (UINT)ARG(4));
}

HOSTFN(sp_IDirect3DDevice9_SetVertexShaderConstantF, 4)
{
    void *self = d3d_host(ARG(0));
    return (uint32_t)((HRESULT (*)(void *, UINT, const float *, UINT))VT(self)[94])(
        self, ARG(1), (const float *)gptr(ARG(2)), ARG(3));
}

/* THE DEVICE LOCK (d3d9_bridge.h): recursive, with each thread's depth kept so that a present can
   let go of it entirely around frame_presented() and take it back as deep as it was */
static pthread_mutex_t device_lock;
static pthread_once_t device_lock_once = PTHREAD_ONCE_INIT;
static __thread int device_depth;       /* how deep this thread holds it */
static void device_lock_init(void)
{
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&device_lock, &a);
}

void d3d_lock(void)
{
    pthread_once(&device_lock_once, device_lock_init);
    pthread_mutex_lock(&device_lock);
    device_depth++;
}

void d3d_unlock(void)
{
    device_depth--;
    pthread_mutex_unlock(&device_lock);
}

/* the frame's end outside the device lock: in --test it hands the turn to another thread (det_yield),
   which may be waiting for the device (a game's loading-frames thread and its main thread) */
void d3d_present_done(void)
{
    int depth = device_depth;
    for (int i = 0; i < depth; i++)
        d3d_unlock();
    frame_presented();
    for (int i = 0; i < depth; i++)
        d3d_lock();
}

HOSTFN(sp_IDirect3DDevice9_SetRenderState, 3)
{
    void *self = d3d_host(ARG(0));
    uint32_t state = ARG(1), value = ARG(2);
    if (state == D3DRS_MULTISAMPLEANTIALIAS)
        value = msaa_render_state(state, value);
    value = port_d3d9_render_state(state, value);   /* (etm-native: option draw_distance's fog) */
    return (uint32_t)((HRESULT (*)(void *, D3DRENDERSTATETYPE, DWORD))VT(self)[57])(self, (D3DRENDERSTATETYPE)state, value);
}

HOSTFN(sp_IDirect3DDevice9_DrawPrimitive, 4)
{
    void *self = d3d_host(ARG(0));
    return (uint32_t)((HRESULT (*)(void *, D3DPRIMITIVETYPE, UINT, UINT))VT(self)[81])(
        self, (D3DPRIMITIVETYPE)ARG(1), ARG(2), ARG(3));
}

/* ------------------------------------------------------------------ screen-space draws
   Vertices with a pre-transformed position (FVF XYZRHW) drawn from memory are the game's 2D:
   menus, text, HUD, movies, fades and full-screen effects. The port (port_d3d9_ui2d_layout) is
   asked, with the caller and the x and y range, for a scale and offset of x and y (etm-native: the
   game lays its 2D out for 4:3, stretched to the width); <PORT>_LOG_2D=1 logs each such draw. */
static uint32_t cur_fvf;               /* 0 while a vertex declaration is in use */

/* the viewport, as the port may want it (etm-native: the in-engine scenes' band widened to the screen) */
HOSTFN(sp_IDirect3DDevice9_SetViewport, 2)
{
    void *self = d3d_host(ARG(0));
    D3DVIEWPORT9 vp;
    memcpy(&vp, gptr(ARG(1)), sizeof vp);
    uint32_t x = vp.X, y = vp.Y, w = vp.Width, h = vp.Height;
    port_d3d9_viewport(&x, &y, &w, &h);
    vp.X = x; vp.Y = y; vp.Width = w; vp.Height = h;
    return (uint32_t)((HRESULT (*)(void *, const D3DVIEWPORT9 *))VT(self)[47])(self, &vp);
}

HOSTFN(sp_IDirect3DDevice9_SetFVF, 2)
{
    void *self = d3d_host(ARG(0));
    cur_fvf = ARG(1);
    return (uint32_t)((HRESULT (*)(void *, DWORD))VT(self)[89])(self, (DWORD)ARG(1));
}

HOSTFN(sp_IDirect3DDevice9_SetVertexDeclaration, 2)
{
    void *self = d3d_host(ARG(0));
    cur_fvf = 0;
    return (uint32_t)((HRESULT (*)(void *, void *))VT(self)[87])(self, (void *)d3d_host_or_null(ARG(1)));
}

static uint32_t prim_vertices(uint32_t prim, uint32_t count)
{
    switch (prim) {
    case D3DPT_POINTLIST: return count;
    case D3DPT_LINELIST: return count * 2;
    case D3DPT_LINESTRIP: return count + 1;
    case D3DPT_TRIANGLELIST: return count * 3;
    default: return count + 2;          /* strip, fan */
    }
}

/* the copy to draw instead (NULL: draw the program's own) */
static const void *ui2d_vertices(CPU *c, uint32_t data, uint32_t nv, uint32_t stride)
{
    static int log2d = -1;
    if (log2d < 0)
        log2d = port_getenv("LOG_2D") != NULL;
    if ((cur_fvf & D3DFVF_POSITION_MASK) != D3DFVF_XYZRHW || !data || stride < 16 || !nv || nv > 65536)
        return NULL;
    const uint8_t *src = (const uint8_t *)gptr(data);
    float minx = 1e30f, maxx = -1e30f, miny = 1e30f, maxy = -1e30f;
    for (uint32_t i = 0; i < nv; i++) {
        const float *v = (const float *)(src + i * stride);
        if (v[0] < minx) minx = v[0];
        if (v[0] > maxx) maxx = v[0];
        if (v[1] < miny) miny = v[1];
        if (v[1] > maxy) maxy = v[1];
    }
    uint32_t caller = R32(c->esp);
    float sc = 1, off = 0, ysc = 1, yoff = 0;
    int t = port_d3d9_ui2d_layout(caller, minx, maxx, miny, maxy, &sc, &off, &ysc, &yoff);
    if (log2d)
        LOG(LOG_ALWAYS, "2d: frame %lu caller %08x fvf %x %u vertices x %.1f..%.1f y %.1f..%.1f%s", frame_count, caller,
            cur_fvf, nv, minx, maxx, miny, maxy, t ? " (laid out)" : "");
    if (!t)
        return NULL;
    static uint8_t *buf;
    static size_t cap;
    if ((size_t)nv * stride > cap) {
        cap = (size_t)nv * stride * 2;
        buf = realloc(buf, cap);
    }
    memcpy(buf, src, (size_t)nv * stride);
    for (uint32_t i = 0; i < nv; i++) {
        float *v = (float *)(buf + i * stride);
        v[0] = v[0] * sc + off;
        v[1] = v[1] * ysc + yoff;
    }
    return buf;
}

HOSTFN(sp_IDirect3DDevice9_DrawPrimitiveUP, 5)
{
    void *self = d3d_host(ARG(0));
    const void *data = ui2d_vertices(c, ARG(3), prim_vertices(ARG(1), ARG(2)), ARG(4));
    if (!data)
        data = (const void *)(uintptr_t)ARG(3);
    return (uint32_t)((HRESULT (*)(void *, D3DPRIMITIVETYPE, UINT, const void *, UINT))VT(self)[83])(
        self, (D3DPRIMITIVETYPE)ARG(1), (UINT)ARG(2), data, (UINT)ARG(4));
}

/* (prim, min index, vertices, count, indices, index format, vertex data, stride) */
HOSTFN(sp_IDirect3DDevice9_DrawIndexedPrimitiveUP, 9)
{
    void *self = d3d_host(ARG(0));
    uint32_t nv = ARG(2) + ARG(3), stride = ARG(8);       /* (the vertices from index 0 up) */
    const void *data = ui2d_vertices(c, ARG(7), nv, stride);
    if (!data)
        data = (const void *)(uintptr_t)ARG(7);
    return (uint32_t)((HRESULT (*)(void *, D3DPRIMITIVETYPE, UINT, UINT, UINT, const void *, D3DFORMAT, const void *, UINT))VT(self)[84])(
        self, (D3DPRIMITIVETYPE)ARG(1), (UINT)ARG(2), (UINT)ARG(3), (UINT)ARG(4), (const void *)(uintptr_t)ARG(5),
        (D3DFORMAT)ARG(6), data, stride);
}

HOSTFN(sp_IDirect3DSwapChain9_Present, 6)
{
    void *self = d3d_host(ARG(0));
    int wanted = shot_wanted();
    if (wanted) {   /* (a picture of it: the swap chain's back buffer, read through its device) */
        void *dev = NULL, *bb = NULL;
        if (((HRESULT (*)(void *, void **))VT(self)[8])(self, &dev) >= 0 && dev) {
            if (((HRESULT (*)(void *, UINT, D3DBACKBUFFER_TYPE, void **))VT(self)[5])(self, 0, D3DBACKBUFFER_TYPE_MONO, &bb) >= 0 && bb) {
                shot_take(dev, bb, wanted);
                ((ULONG (*)(void *))VT(bb)[2])(bb);
            }
            ((ULONG (*)(void *))VT(dev)[2])(dev);
        }
    }
    RECT dr;
    const RECT *dest = ARG(2) ? (const RECT *)gptr(ARG(2)) : present_dest(&dr);
    uint32_t r = (uint32_t)((HRESULT (*)(void *, const RECT *, const RECT *, HWND, const RGNDATA *, DWORD))VT(self)[3])(
        self, (const RECT *)gptr(ARG(1)), dest, NULL, (const RGNDATA *)gptr(ARG(4)), ARG(5));
    /* (outside the device lock, as the device's Present: etm-native held it here) */
    d3d_present_done();
    return r;
}

HOSTFN(sp_IDirect3DSwapChain9_GetPresentParameters, 2)
{
    void *self = d3d_host(ARG(0));
    D3DPRESENT_PARAMETERS pp;
    uint32_t r = (uint32_t)((HRESULT (*)(void *, D3DPRESENT_PARAMETERS *))VT(self)[9])(self, &pp);
    uint32_t g = ARG(1);
    W32(g, pp.BackBufferWidth); W32(g + 4, pp.BackBufferHeight); W32(g + 8, pp.BackBufferFormat);
    W32(g + 12, pp.BackBufferCount); W32(g + 16, pp.MultiSampleType); W32(g + 20, pp.MultiSampleQuality);
    W32(g + 24, pp.SwapEffect); W32(g + 28, main_hwnd); W32(g + 32, pp.Windowed);
    W32(g + 36, pp.EnableAutoDepthStencil); W32(g + 40, pp.AutoDepthStencilFormat); W32(g + 44, pp.Flags);
    W32(g + 48, pp.FullScreen_RefreshRateInHz); W32(g + 52, pp.PresentationInterval);
    return r;
}

/* READING DXVK'S MEMORY. A locked buffer or texture level is Vulkan memory mapped by the driver. Where the
   driver has no memory type that is both coherent and cached (Intel's driver on Meteor Lake: its types are
   coherent-uncached and cached-not-coherent), DXVK takes the uncached one (dxvk_memory.cpp: "likely slow"),
   and the mapping is write-combined: writes are fast, an ordinary read is 90 to 240 MB/s (a 4 MB texture
   level: 17 to 45 ms a lock) [verified: a native program reading a locked 4 MB level, Mesa 25.2, DXVK 3.1.1].
   Streaming loads (MOVNTDQA, SSE4.1) read write-combined memory a cache line at a time: 3 to 5 GB/s on the
   same memory. On ordinary memory they are plain loads. The fence first: Intel's SDM (MOVNTDQA) asks for one
   to order streaming loads after writes by other agents, here the GPU. Hosts without SSE4.1 (checked at
   run time) and other CPUs take memcpy. */
#if defined(__x86_64__)
#include <smmintrin.h>
__attribute__((target("sse4.1"))) static void host_read_stream(uint8_t *d, const uint8_t *s, size_t n)
{
    size_t head = (64 - ((uintptr_t)s & 63)) & 63;
    if (head > n) head = n;
    _mm_mfence();
    memcpy(d, s, head);
    d += head; s += head; n -= head;
    for (; n >= 64; n -= 64, s += 64, d += 64) {
        __m128i a = _mm_stream_load_si128((__m128i *)s), b = _mm_stream_load_si128((__m128i *)(s + 16));
        __m128i e = _mm_stream_load_si128((__m128i *)(s + 32)), f = _mm_stream_load_si128((__m128i *)(s + 48));
        _mm_storeu_si128((__m128i *)d, a);
        _mm_storeu_si128((__m128i *)(d + 16), b);
        _mm_storeu_si128((__m128i *)(d + 32), e);
        _mm_storeu_si128((__m128i *)(d + 48), f);
    }
    memcpy(d, s, n);
}
#endif
static void host_read(void *dst, const void *src, size_t n)
{
#if defined(__x86_64__)
    if (n >= 1024 && __builtin_cpu_supports("sse4.1")) { host_read_stream(dst, src, n); return; }
#endif
    memcpy(dst, src, n);
}

/* ------------------------------------------------------------------ buffer locks */
static uint32_t buffer_lock(CPU *c, int desc_index_size)
{
    void *self = d3d_host(ARG(0));
    Ent *e = ent_of_guest(ARG(0));
    uint32_t off = ARG(1), len = ARG(2), flags = ARG(4);
    if (!e) fatal("buffer lock on an unknown object");
    if (!e->shadow) {
        /* D3DVERTEXBUFFER_DESC / D3DINDEXBUFFER_DESC: Size at 16 */
        uint8_t desc[32];
        ((HRESULT (*)(void *, void *))VT(self)[13])(self, desc);
        memcpy(&e->size, desc + desc_index_size, 4);
        e->shadow = galloc(e->size + 16);
        memset(gptr(e->shadow), 0, e->size);
        if (alt_renderer)               /* (the port's renderer's host copy: this one, etm-native's vk_d3d9.c) */
            port_d3d9_buffer_host(self, gptr(e->shadow));
    }
    if (off > e->size) off = e->size;
    if (!len || off + len > e->size) len = e->size - off;
    void *hp = NULL;
    uint32_t r = (uint32_t)((HRESULT (*)(void *, UINT, UINT, void **, DWORD))VT(self)[11])(self, off, len, &hp, flags);
    if ((int32_t)r < 0 || !hp) {
        W32(ARG(3), 0);
        return r;
    }
    if ((flags & D3DLOCK_READONLY) && hp != gptr(e->shadow + off))   /* (a port's renderer: the same bytes) */
        host_read(gptr(e->shadow + off), hp, len);
    if (e->nlocks < 4)
        e->locks[e->nlocks] = (typeof(e->locks[0])){off, (flags & D3DLOCK_READONLY) ? 0 : len, hp};
    e->nlocks++;
    W32(ARG(3), e->shadow + off);
    return r;
}

static uint32_t buffer_unlock(CPU *c)
{
    void *self = d3d_host(ARG(0));
    Ent *e = ent_of_guest(ARG(0));
    if (e && e->nlocks > 0) {
        e->nlocks--;
        if (e->nlocks < 4 && e->locks[e->nlocks].len) {
            if (e->locks[e->nlocks].hp != gptr(e->shadow + e->locks[e->nlocks].off))
                memcpy(e->locks[e->nlocks].hp, gptr(e->shadow + e->locks[e->nlocks].off), e->locks[e->nlocks].len);
            if (draw_hashing)
                draw_hash_bytes(gptr(e->shadow + e->locks[e->nlocks].off), e->locks[e->nlocks].len);
            if (dev_recording)
                devrec_upload(e->shadow + e->locks[e->nlocks].off, e->locks[e->nlocks].len);
        }
    }
    return (uint32_t)((HRESULT (*)(void *))VT(self)[12])(self);
}

HOSTFN(sp_IDirect3DVertexBuffer9_Lock, 5) { return buffer_lock(c, 16); }
HOSTFN(sp_IDirect3DVertexBuffer9_Unlock, 1) { return buffer_unlock(c); }
HOSTFN(sp_IDirect3DIndexBuffer9_Lock, 5) { return buffer_lock(c, 16); }
HOSTFN(sp_IDirect3DIndexBuffer9_Unlock, 1) { return buffer_unlock(c); }

/* ------------------------------------------------------------------ texture and surface locks */
/* bytes per block and block size of a format (4 for the DXT formats, else 1) */
static int fmt_info(uint32_t f, int *block)
{
    *block = 1;
    switch (f) {
    case D3DFMT_DXT1: *block = 4; return 8;
    case D3DFMT_DXT2: case D3DFMT_DXT3: case D3DFMT_DXT4: case D3DFMT_DXT5: *block = 4; return 16;
    case D3DFMT_A8R8G8B8: case D3DFMT_X8R8G8B8: case D3DFMT_A8B8G8R8: case D3DFMT_X8B8G8R8:
    case D3DFMT_A2R10G10B10: case D3DFMT_A2B10G10R10: case D3DFMT_G16R16: case D3DFMT_Q8W8V8U8:
    case D3DFMT_V16U16: case D3DFMT_X8L8V8U8: case D3DFMT_R32F: case D3DFMT_G16R16F:
    case D3DFMT_D32: case D3DFMT_D24S8: case D3DFMT_D24X8: case D3DFMT_D24X4S4: case D3DFMT_D32F_LOCKABLE:
    case D3DFMT_A2W10V10U10: case D3DFMT_INDEX32:
        return 4;
    case D3DFMT_R8G8B8: return 3;
    case D3DFMT_R5G6B5: case D3DFMT_X1R5G5B5: case D3DFMT_A1R5G5B5: case D3DFMT_A4R4G4B4:
    case D3DFMT_X4R4G4B4: case D3DFMT_A8R3G3B2: case D3DFMT_A8L8: case D3DFMT_V8U8: case D3DFMT_L6V5U5:
    case D3DFMT_D16: case D3DFMT_D16_LOCKABLE: case D3DFMT_D15S1: case D3DFMT_L16: case D3DFMT_R16F:
    case D3DFMT_A8P8: case D3DFMT_INDEX16:
        return 2;
    case D3DFMT_A8: case D3DFMT_L8: case D3DFMT_P8: case D3DFMT_R3G3B2: case D3DFMT_A4L4:
        return 1;
    case D3DFMT_A16B16G16R16: case D3DFMT_A16B16G16R16F: case D3DFMT_Q16W16V16U16: case D3DFMT_G32R32F:
        return 8;
    case D3DFMT_A32B32G32R32F: return 16;
    }
    return 4;
}

typedef struct Lk { struct Lk *next; void *host; uint32_t sub; uint32_t shadow, bytes; void *hp; int readonly, keep; } Lk;
static Lk *lks;

/* <PORT>_LOG_LOCKS=1 (a measuring aid): the first texture locks' descriptions, and the big ones'
   contents at unlock */
static int log_locks(void)
{
    static int on = -1;
    if (on < 0) on = port_getenv("LOG_LOCKS") != NULL;
    return on;
}

/* KEPT LOCK COPIES (PORT_D3D9_KEEP_LOCK_COPIES, from stranglehold-native): a DYNAMIC or SYSTEMMEM
   texture's lock gives the program the same copy every time, kept between locks, as Direct3D 9's
   own system-memory pointers stay put. Bink's frame buffers are SYSTEMMEM L8 textures; it decodes
   into the buffers it was given whenever it likes and redraws only the blocks that changed, so the
   other blocks must still hold the last frame (with a fresh copy per lock Stranglehold's movies
   showed blocks of stale memory [verified there: SHOLD_LOG_LOCKS]). The copy is the texture's truth
   (the GPU never writes these); it goes with the texture (ent_free_locked). Off by default: the
   copies' allocations move later program allocations, so a port's memory hashes change. */
typedef struct Kept { struct Kept *next; void *host; uint32_t sub, shadow, bytes; } Kept;
static Kept *kept;

static void kept_drop_locked(void *host)        /* (under dlock) */
{
    for (Kept **pk = &kept; *pk; ) {
        Kept *k = *pk;
        if (k->host == host) { *pk = k->next; gfree(k->shadow); free(k); }
        else pk = &k->next;
    }
}

/* a lock rectangle (box) must be inside the level and not empty; compressed formats lock whole
   blocks (a part block only at the right or bottom edge). Else D3DERR_INVALIDCALL, as Direct3D 9:
   the whole level is locked on the host, so a rectangle outside it pointed past the program's copy
   (SwARc d5e9e94) */
static int lock_span_ok(int32_t lo, int32_t hi, uint32_t size, int block)
{
    if (lo < 0 || lo >= hi || (uint32_t)hi > size)
        return 0;
    return block <= 1 || (lo % block == 0 && ((uint32_t)hi == size || hi % block == 0));
}

static uint32_t rect_lock(CPU *c, void *self, uint32_t sub, int lock_i, D3DSURFACE_DESC *d, uint32_t lr,
                          uint32_t rect, uint32_t flags, HRESULT (*lock)(void *, uint32_t, D3DLOCKED_RECT *, const RECT *, DWORD))
{
    D3DLOCKED_RECT hl;
    if (rect) {
        int blk;
        fmt_info(d->Format, &blk);
        if (!lock_span_ok((int32_t)R32(rect), (int32_t)R32(rect + 8), d->Width, blk) ||
            !lock_span_ok((int32_t)R32(rect + 4), (int32_t)R32(rect + 12), d->Height, blk)) {
            W32(lr, 0); W32(lr + 4, 0);
            return 0x8876086cu;         /* D3DERR_INVALIDCALL */
        }
    }
    /* the whole surface on the host: the program's copy covers it, and a rectangle is an offset */
    HRESULT r = lock(self, sub, &hl, NULL, flags & ~(uint32_t)D3DLOCK_NO_DIRTY_UPDATE);
    (void)lock_i;
    if (r < 0) { W32(lr, 0); W32(lr + 4, 0); return (uint32_t)r; }
    int block, bpb = fmt_info(d->Format, &block);
    uint32_t rows = (d->Height + block - 1) / block;
    uint32_t bytes = (uint32_t)hl.Pitch * rows;
    uint32_t sh = 0;
    int keep = PORT_D3D9_KEEP_LOCK_COPIES && ((d->Usage & D3DUSAGE_DYNAMIC) || d->Pool == D3DPOOL_SYSTEMMEM);
    if (log_locks()) {
        static int n;
        if (d->Format < 0x100 && n++ < 80)
            LOG(LOG_ALWAYS, "lock %p sub %u: %ux%u format %u usage %x pool %u flags %x", self, sub,
                d->Width, d->Height, d->Format, (unsigned)d->Usage, d->Pool, flags);
    }
    if (keep) {
        pthread_mutex_lock(&dlock);
        for (Kept *k = kept; k; k = k->next)
            if (k->host == self && k->sub == sub && k->bytes == bytes) { sh = k->shadow; break; }
        pthread_mutex_unlock(&dlock);
    }
    if (!sh) {
        sh = galloc(bytes + 16);
        if (!(flags & D3DLOCK_DISCARD))
            host_read(gptr(sh), hl.pBits, bytes);
        if (keep) {
            Kept *k = malloc(sizeof *k);
            *k = (Kept){NULL, self, sub, sh, bytes};
            pthread_mutex_lock(&dlock);
            k->next = kept;
            kept = k;
            pthread_mutex_unlock(&dlock);
        }
    }
    uint32_t off = 0;
    if (rect) {
        int32_t x = (int32_t)R32(rect), y = (int32_t)R32(rect + 4);
        off = (uint32_t)(y / block) * (uint32_t)hl.Pitch + (uint32_t)(x / block) * (uint32_t)bpb;
    }
    Lk *k = malloc(sizeof *k);
    *k = (Lk){NULL, self, sub, sh, bytes, hl.pBits, (flags & D3DLOCK_READONLY) != 0, keep};
    pthread_mutex_lock(&dlock);
    k->next = lks;
    lks = k;
    pthread_mutex_unlock(&dlock);
    W32(lr, (uint32_t)hl.Pitch);
    W32(lr + 4, sh + off);
    return (uint32_t)r;
}

static void rect_unlock_copy(void *self, uint32_t sub)
{
    pthread_mutex_lock(&dlock);
    Lk **pk = &lks, *k = NULL;
    for (; *pk; pk = &(*pk)->next)
        if ((*pk)->host == self && (*pk)->sub == sub) { k = *pk; *pk = k->next; break; }
    pthread_mutex_unlock(&dlock);
    if (!k) {
        LOG(LOG_ALWAYS, "unlock of %p (%u) that was not locked", self, sub);
        return;
    }
    if (log_locks()) {
        static int n;
        if (k->bytes >= 262144 && n++ < 40) {
            uint32_t nz = 0;
            for (uint32_t i = 0; i < k->bytes; i += 4) nz += (R32(k->shadow + i) & 0xffffffu) != 0;
            LOG(LOG_ALWAYS, "unlock %p sub %u: %u bytes, %u nonzero dwords", self, sub, k->bytes, nz);
        }
    }
    if (!k->readonly)
        memcpy(k->hp, gptr(k->shadow), k->bytes);
    if (!k->keep)
        gfree(k->shadow);
    free(k);
}

/* the per-interface lock functions, with the subresource in a common form */
static HRESULT tex_lock(void *s, uint32_t sub, D3DLOCKED_RECT *l, const RECT *r, DWORD f)
{ return ((HRESULT (*)(void *, UINT, D3DLOCKED_RECT *, const RECT *, DWORD))VT(s)[19])(s, sub, l, r, f); }
static HRESULT cube_lock(void *s, uint32_t sub, D3DLOCKED_RECT *l, const RECT *r, DWORD f)
{ return ((HRESULT (*)(void *, D3DCUBEMAP_FACES, UINT, D3DLOCKED_RECT *, const RECT *, DWORD))VT(s)[19])(s, (D3DCUBEMAP_FACES)(sub >> 16), sub & 0xffff, l, r, f); }
static HRESULT surf_lock(void *s, uint32_t sub, D3DLOCKED_RECT *l, const RECT *r, DWORD f)
{ (void)sub; return ((HRESULT (*)(void *, D3DLOCKED_RECT *, const RECT *, DWORD))VT(s)[13])(s, l, r, f); }

HOSTFN(sp_IDirect3DTexture9_LockRect, 5)
{
    void *self = d3d_host(ARG(0));
    D3DSURFACE_DESC d;
    ((HRESULT (*)(void *, UINT, D3DSURFACE_DESC *))VT(self)[17])(self, ARG(1), &d);
    return rect_lock(c, self, ARG(1), 19, &d, ARG(2), ARG(3), ARG(4), tex_lock);
}

HOSTFN(sp_IDirect3DTexture9_UnlockRect, 2)
{
    void *self = d3d_host(ARG(0));
    rect_unlock_copy(self, ARG(1));
    return (uint32_t)((HRESULT (*)(void *, UINT))VT(self)[20])(self, ARG(1));
}

HOSTFN(sp_IDirect3DCubeTexture9_LockRect, 6)
{
    void *self = d3d_host(ARG(0));
    D3DSURFACE_DESC d;
    ((HRESULT (*)(void *, UINT, D3DSURFACE_DESC *))VT(self)[17])(self, ARG(2), &d);
    return rect_lock(c, self, (ARG(1) << 16) | ARG(2), 19, &d, ARG(3), ARG(4), ARG(5), cube_lock);
}

HOSTFN(sp_IDirect3DCubeTexture9_UnlockRect, 3)
{
    void *self = d3d_host(ARG(0));
    rect_unlock_copy(self, (ARG(1) << 16) | ARG(2));
    return (uint32_t)((HRESULT (*)(void *, D3DCUBEMAP_FACES, UINT))VT(self)[20])(self, (D3DCUBEMAP_FACES)ARG(1), ARG(2));
}

HOSTFN(sp_IDirect3DSurface9_LockRect, 4)
{
    void *self = d3d_host(ARG(0));
    D3DSURFACE_DESC d;
    ((HRESULT (*)(void *, D3DSURFACE_DESC *))VT(self)[12])(self, &d);
    return rect_lock(c, self, 0, 13, &d, ARG(1), ARG(2), ARG(3), surf_lock);
}

HOSTFN(sp_IDirect3DSurface9_UnlockRect, 1)
{
    void *self = d3d_host(ARG(0));
    rect_unlock_copy(self, 0);
    return (uint32_t)((HRESULT (*)(void *))VT(self)[14])(self);
}

/* volumes: boxes of slices */
static uint32_t box_lock(CPU *c, void *self, uint32_t sub, const D3DVOLUME_DESC *d, uint32_t lb, uint32_t box,
                         uint32_t flags, HRESULT (*lock)(void *, uint32_t, D3DLOCKED_BOX *, const D3DBOX *, DWORD))
{
    D3DLOCKED_BOX hb;
    if (box) {                          /* (Left, Top, Right, Bottom, Front, Back) */
        int blk;
        fmt_info(d->Format, &blk);
        if (!lock_span_ok((int32_t)R32(box), (int32_t)R32(box + 8), d->Width, blk) ||
            !lock_span_ok((int32_t)R32(box + 4), (int32_t)R32(box + 12), d->Height, blk) ||
            !lock_span_ok((int32_t)R32(box + 16), (int32_t)R32(box + 20), d->Depth, 1)) {
            W32(lb, 0); W32(lb + 4, 0); W32(lb + 8, 0);
            return 0x8876086cu;         /* D3DERR_INVALIDCALL */
        }
    }
    HRESULT r = lock(self, sub, &hb, NULL, flags);
    if (r < 0) { W32(lb, 0); W32(lb + 4, 0); W32(lb + 8, 0); return (uint32_t)r; }
    int block, bpb = fmt_info(d->Format, &block);
    uint32_t bytes = (uint32_t)hb.SlicePitch * d->Depth;
    uint32_t sh = galloc(bytes + 16);
    if (!(flags & D3DLOCK_DISCARD))
        host_read(gptr(sh), hb.pBits, bytes);
    uint32_t off = 0;
    if (box)
        off = R32(box + 16) * (uint32_t)hb.SlicePitch + (R32(box + 4) / block) * (uint32_t)hb.RowPitch +
              (R32(box) / block) * (uint32_t)bpb;
    Lk *k = malloc(sizeof *k);
    *k = (Lk){NULL, self, sub, sh, bytes, hb.pBits, (flags & D3DLOCK_READONLY) != 0, 0};
    pthread_mutex_lock(&dlock);
    k->next = lks;
    lks = k;
    pthread_mutex_unlock(&dlock);
    W32(lb, (uint32_t)hb.RowPitch);
    W32(lb + 4, (uint32_t)hb.SlicePitch);
    W32(lb + 8, sh + off);
    return (uint32_t)r;
}

static HRESULT voltex_lock(void *s, uint32_t sub, D3DLOCKED_BOX *l, const D3DBOX *b, DWORD f)
{ return ((HRESULT (*)(void *, UINT, D3DLOCKED_BOX *, const D3DBOX *, DWORD))VT(s)[19])(s, sub, l, b, f); }
static HRESULT vol_lock(void *s, uint32_t sub, D3DLOCKED_BOX *l, const D3DBOX *b, DWORD f)
{ (void)sub; return ((HRESULT (*)(void *, D3DLOCKED_BOX *, const D3DBOX *, DWORD))VT(s)[9])(s, l, b, f); }

HOSTFN(sp_IDirect3DVolumeTexture9_LockBox, 5)
{
    void *self = d3d_host(ARG(0));
    D3DVOLUME_DESC d;
    ((HRESULT (*)(void *, UINT, D3DVOLUME_DESC *))VT(self)[17])(self, ARG(1), &d);
    return box_lock(c, self, ARG(1), &d, ARG(2), ARG(3), ARG(4), voltex_lock);
}

HOSTFN(sp_IDirect3DVolumeTexture9_UnlockBox, 2)
{
    void *self = d3d_host(ARG(0));
    rect_unlock_copy(self, ARG(1));
    return (uint32_t)((HRESULT (*)(void *, UINT))VT(self)[20])(self, ARG(1));
}

HOSTFN(sp_IDirect3DVolume9_LockBox, 4)
{
    void *self = d3d_host(ARG(0));
    D3DVOLUME_DESC d;
    ((HRESULT (*)(void *, D3DVOLUME_DESC *))VT(self)[8])(self, &d);
    return box_lock(c, self, 0, &d, ARG(1), ARG(2), ARG(3), vol_lock);
}

HOSTFN(sp_IDirect3DVolume9_UnlockBox, 1)
{
    void *self = d3d_host(ARG(0));
    rect_unlock_copy(self, 0);
    return (uint32_t)((HRESULT (*)(void *))VT(self)[10])(self);
}

/* ------------------------------------------------------------------ the rest */
static uint32_t get_container(CPU *c, int index)
{
    void *self = d3d_host(ARG(0));
    GUID g;
    memcpy(&g, gptr(ARG(1)), sizeof g);
    void *o = NULL;
    uint32_t r = (uint32_t)((HRESULT (*)(void *, const GUID *, void **))VT(self)[index])(self, &g, &o);
    int kind = DK_IDirect3DResource9;
    for (size_t i = 0; i < sizeof iids / sizeof *iids; i++)
        if (!memcmp(&g, iids[i].iid, sizeof g)) { kind = iids[i].kind; break; }
    W32(ARG(2), (int32_t)r >= 0 && o ? d3d_wrap(kind, o) : 0);
    return r;
}

HOSTFN(sp_IDirect3DSurface9_GetContainer, 3) { return get_container(c, 11); }
HOSTFN(sp_IDirect3DVolume9_GetContainer, 3) { return get_container(c, 7); }

HOSTFN(sp_IDirect3DSurface9_GetDC, 2)
{
    LOG(LOG_ALWAYS, "IDirect3DSurface9::GetDC is not supported");
    if (ARG(1)) W32(ARG(1), 0);
    return 0x8876086cu;
}

HOSTFN(sp_IDirect3DSurface9_ReleaseDC, 2) { return 0x8876086cu; }
