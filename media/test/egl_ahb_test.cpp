#define GL_GLEXT_PROTOTYPES
#define EGL_EGLEXT_PROTOTYPES
#include <android/hardware_buffer.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <android/log.h>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cstdarg>
#include <dlfcn.h>
#include <unistd.h>

#define TAG "egl_ahb_test"
static void log_line(const char* lvl, const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    fprintf(stdout, "%s/%s: %s\n", lvl, TAG, buf);
    fflush(stdout);
    __android_log_print(!strcmp(lvl, "E") ? ANDROID_LOG_ERROR : ANDROID_LOG_INFO, TAG, "%s", buf);
}
#define LOGI(...) log_line("I", __VA_ARGS__)
#define LOGE(...) log_line("E", __VA_ARGS__)

static EGLDisplay g_dpy = EGL_NO_DISPLAY;
static EGLContext g_ctx = EGL_NO_CONTEXT;
static EGLSurface g_surf = EGL_NO_SURFACE;

static bool init_egl() {
    g_dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    EGLint maj = 0, min = 0;
    if (!eglInitialize(g_dpy, &maj, &min)) {
        LOGE("eglInitialize failed: %#x", eglGetError());
        return false;
    }
    LOGI("EGL vendor=%s version=%s", eglQueryString(g_dpy, EGL_VENDOR),
         eglQueryString(g_dpy, EGL_VERSION));
    EGLint cfg_attr[] = {
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
        EGL_NONE
    };
    EGLConfig cfg = nullptr;
    EGLint ncfg = 0;
    if (!eglChooseConfig(g_dpy, cfg_attr, &cfg, 1, &ncfg) || ncfg < 1) {
        LOGE("eglChooseConfig failed: %#x n=%d", eglGetError(), ncfg);
        return false;
    }
    EGLint pb_attr[] = { EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE };
    g_surf = eglCreatePbufferSurface(g_dpy, cfg, pb_attr);
    EGLint ctx_attr[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
    g_ctx = eglCreateContext(g_dpy, cfg, EGL_NO_CONTEXT, ctx_attr);
    if (g_surf == EGL_NO_SURFACE || g_ctx == EGL_NO_CONTEXT) {
        LOGE("egl pbuffer/context failed: %#x", eglGetError());
        return false;
    }
    if (!eglMakeCurrent(g_dpy, g_surf, g_surf, g_ctx)) {
        LOGE("eglMakeCurrent failed: %#x", eglGetError());
        return false;
    }
    return true;
}


struct DumpHandle {
    int version;
    int numFds;
    int numInts;
    int prime_fd;
    int reserved_fd;
    int fd_extra[8];
    uint32_t magic;
    int flags;
    int size;
    int offset;
    uint64_t base_addr;
    uint64_t phys_addr;
    int width;
    int height;
    int format;
    int stride;
    int bpp;
    int usage;
    int pid;
    uint32_t id;
    uint32_t num_planes;
    uint32_t padded_height;
    uint32_t plane_strides[4];
    uint32_t plane_offsets[4];
    uint32_t plane_sizes[4];
    uint64_t format_modifier;
    uint64_t reserved_region_size;
    uint64_t total_size;
    char name[64];
    uint64_t modifier;
    uint64_t f_unknown[3];
    uint64_t s_unknown;
    uint64_t d_unknown;
    uint64_t r_unknown[3];
};
static void dump_handle(const char* name, const AHardwareBuffer* buf) {
    const void* cb = eglGetNativeClientBufferANDROID(buf);
    if (!cb) { LOGI("%s: dump_handle no cb", name); return; }
    const unsigned char* b = (const unsigned char*)cb;
    const DumpHandle* h = (const DumpHandle*)(*(const void* const*)(b + 96));
    LOGI("%s: ANWB cb=%p handle=%p", name, cb, (const void*)h);
    if (!h) return;
    LOGI("%s: hdr ver=%d numFds=%d numInts=%d magic=%#x flags=%#x size=%u off=%u",
         name, h->version, h->numFds, h->numInts, h->magic, h->flags, h->size, h->offset);
    LOGI("%s: geom w=%d h=%d fmt=%#x stride=%d bpp=%d usage=%#x pid=%d nplanes=%u padded_h=%u",
         name, h->width, h->height, h->format, h->stride, h->bpp, h->usage, h->pid,
         h->num_planes, h->padded_height);
    LOGI("%s: fds prime=%d res=%d extra0=%d", name, h->prime_fd, h->reserved_fd, h->fd_extra[0]);
    LOGI("%s: planes stride=%u/%u/%u/%u off=%u/%u/%u/%u size=%u/%u/%u/%u",
         name, h->plane_strides[0], h->plane_strides[1], h->plane_strides[2], h->plane_strides[3],
         h->plane_offsets[0], h->plane_offsets[1], h->plane_offsets[2], h->plane_offsets[3],
         h->plane_sizes[0], h->plane_sizes[1], h->plane_sizes[2], h->plane_sizes[3]);
    LOGI("%s: mod=%#llx mod2=%#llx res_size=%llu total=%llu addr=%#llx phys=%#llx bo=%#llx",
         name, (unsigned long long)h->format_modifier, (unsigned long long)h->modifier,
         (unsigned long long)h->reserved_region_size, (unsigned long long)h->total_size,
         (unsigned long long)h->base_addr, (unsigned long long)h->phys_addr,
         (unsigned long long)h->d_unknown);
}

typedef int (*get_tiling_fn)(void*, void*);
static get_tiling_fn g_get_tiling = nullptr;
static void init_drm_tiling() {
    void* lib = dlopen("libdrm_FTG340.so", RTLD_NOW);
    if (!lib) lib = dlopen("/vendor/lib64/libdrm_FTG340.so", RTLD_NOW);
    if (lib) g_get_tiling = (get_tiling_fn)dlsym(lib, "drm_vivante_bo_get_tiling");
}
static void dump_tiling(const char* tag, const DumpHandle* h) {
    if (!h || !h->d_unknown || !g_get_tiling) { LOGI("%s: tiling unavailable bo=%p", tag, h ? (void*)(uintptr_t)h->d_unknown : nullptr); return; }
    void* bo = (void*)(uintptr_t)h->d_unknown;
    void* drm_bo = *(void* const*)((const char*)bo + 32);
    uint32_t t[6] = {0};
    int r = g_get_tiling(drm_bo, t);
    LOGI("%s: tiling r=%d t=%u/%u/%u/%u/%u/%u", tag, r, t[0],t[1],t[2],t[3],t[4],t[5]);
}
static void test_format(const char* name, uint32_t format, uint64_t usage,
                        uint32_t w, uint32_t h) {
    AHardwareBuffer_Desc desc;
    memset(&desc, 0, sizeof(desc));
    desc.width = w;
    desc.height = h;
    desc.layers = 1;
    desc.format = format;
    desc.usage = usage;
    AHardwareBuffer* buf = nullptr;
    int r = AHardwareBuffer_allocate(&desc, &buf);
    LOGI("%s fmt=%#x usage=%#llx: allocate r=%d buf=%p", name, format,
         (unsigned long long)usage, r, buf);
    if (r != 0 || !buf) return;
    AHardwareBuffer_Desc got;
    memset(&got, 0, sizeof(got));
    AHardwareBuffer_describe(buf, &got);
    LOGI("%s: describe %ux%u fmt=%#x usage=%#llx stride=%u",
         name, got.width, got.height, got.format,
         (unsigned long long)got.usage, got.stride);

    dump_handle(name, buf);
    { EGLClientBuffer cb0 = eglGetNativeClientBufferANDROID(buf); const DumpHandle* hh = cb0 ? (const DumpHandle*)(*(const void* const*)((const unsigned char*)cb0 + 96)) : nullptr; dump_tiling(name, hh); }
    EGLClientBuffer cb = eglGetNativeClientBufferANDROID(buf);
    LOGI("%s: clientBuffer=%p err=%#x", name, cb, eglGetError());
    EGLint img_attr[] = { EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE };
    EGLImageKHR img = eglCreateImageKHR(g_dpy, EGL_NO_CONTEXT,
                                        EGL_NATIVE_BUFFER_ANDROID, cb, img_attr);
    LOGI("%s: eglCreateImageKHR img=%p err=%#x", name, img, eglGetError());
    if (img != EGL_NO_IMAGE_KHR) {
        GLuint tex = 0;
        glGenTextures(1, &tex);
        glBindTexture(GL_TEXTURE_EXTERNAL_OES, tex);
        GLenum e1 = glGetError();
        glEGLImageTargetTexture2DOES(GL_TEXTURE_EXTERNAL_OES, img);
        GLenum e2 = glGetError();
        LOGI("%s: tex=%u glBindErr=%#x glTargetErr=%#x", name, tex, e1, e2);
        eglDestroyImageKHR(g_dpy, img);
    }
    AHardwareBuffer_release(buf);
}

int main(int argc, char** argv) {
    uint32_t w = argc > 1 ? (uint32_t)atoi(argv[1]) : 1024;
    uint32_t h = argc > 2 ? (uint32_t)atoi(argv[2]) : 480;
    init_drm_tiling();
    if (!init_egl()) return 1;
    uint64_t usage_sw_gpu = AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN |
                            AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN |
                            AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE;
    uint64_t usage_gpu = AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE;
    test_format("YUV420_sw", AHARDWAREBUFFER_FORMAT_Y8Cb8Cr8_420, usage_sw_gpu, w, h);
    test_format("YUV420_gpu", AHARDWAREBUFFER_FORMAT_Y8Cb8Cr8_420, usage_gpu, w, h);
    test_format("YV12_sw", static_cast<uint32_t>(0x32315659) /* YV12 */, usage_sw_gpu, w, h);
    test_format("RGBA8888", AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM, usage_gpu, w, h);
    return 0;
}
