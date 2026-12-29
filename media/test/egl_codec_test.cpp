#define GL_GLEXT_PROTOTYPES
#define EGL_EGLEXT_PROTOTYPES
#include <android/log.h>
#include <media/NdkImage.h>
#include <media/NdkImageReader.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaExtractor.h>
#include <android/hardware_buffer.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <dirent.h>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cstdarg>
#include <vector>

#define TAG "egl_codec_test"
static void log_line(const char* lvl, const char* fmt, ...) {
    char buf[1024]; va_list ap; va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap); va_end(ap);
    fprintf(stdout, "%s/%s: %s\n", lvl, TAG, buf); fflush(stdout);
}
#define LOGI(...) log_line("I", __VA_ARGS__)
#define LOGE(...) log_line("E", __VA_ARGS__)

static int count_fds(int *meta, int *dma) {
    DIR* d = opendir("/proc/self/fd");
    if (!d) return -1;
    int total=0, m=0, dm=0; char path[512], link[512];
    struct dirent* de;
    while ((de=readdir(d))) {
        if (de->d_name[0]=='.') continue;
        total++;
        snprintf(path,sizeof(path),"/proc/self/fd/%s",de->d_name);
        ssize_t n=readlink(path,link,sizeof(link)-1);
        if (n<0) continue; link[n]=0;
        if (strstr(link,"fde-gralloc-meta")) m++;
        else if (strstr(link,"dmabuf")) dm++;
    }
    closedir(d);
    if (meta) *meta=m; if (dma) *dma=dm;
    return total;
}

static EGLDisplay g_dpy = EGL_NO_DISPLAY;
static EGLContext g_ctx = EGL_NO_CONTEXT;
static EGLSurface g_surf = EGL_NO_SURFACE;
static GLuint g_prog = 0;
static bool init_egl() {
    g_dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    EGLint maj=0,min=0;
    if (!eglInitialize(g_dpy,&maj,&min)) { LOGE("eglInitialize %#x", eglGetError()); return false; }
    EGLint ca[] = { EGL_SURFACE_TYPE,EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE,EGL_OPENGL_ES2_BIT,
                    EGL_RED_SIZE,8,EGL_GREEN_SIZE,8,EGL_BLUE_SIZE,8,EGL_ALPHA_SIZE,8,EGL_NONE };
    EGLConfig cfg=nullptr; EGLint n=0;
    if (!eglChooseConfig(g_dpy,ca,&cfg,1,&n)||n<1) { LOGE("chooseConfig %#x",eglGetError()); return false; }
    EGLint pa[] = { EGL_WIDTH,64, EGL_HEIGHT,64, EGL_NONE };
    g_surf = eglCreatePbufferSurface(g_dpy,cfg,pa);
    EGLint cta[] = { EGL_CONTEXT_CLIENT_VERSION,2,EGL_NONE };
    g_ctx = eglCreateContext(g_dpy,cfg,EGL_NO_CONTEXT,cta);
    if (!eglMakeCurrent(g_dpy,g_surf,g_surf,g_ctx)) { LOGE("makeCurrent %#x",eglGetError()); return false; }
    const char* vs = "attribute vec4 aPos; attribute vec2 aTex; varying vec2 vTex;"
                     "void main(){ gl_Position=aPos; vTex=aTex; }";
    const char* fs = "#extension GL_OES_EGL_image_external : require\n"
                     "precision mediump float; varying vec2 vTex;"
                     "uniform samplerExternalOES tex;"
                     "void main(){ gl_FragColor=texture2D(tex,vTex); }";
    auto compile = [](GLenum type, const char* src) -> GLuint {
        GLuint sh = glCreateShader(type); glShaderSource(sh,1,&src,nullptr);
        glCompileShader(sh); return sh;
    };
    GLuint v = compile(GL_VERTEX_SHADER, vs), f = compile(GL_FRAGMENT_SHADER, fs);
    g_prog = glCreateProgram(); glAttachShader(g_prog,v); glAttachShader(g_prog,f);
    glBindAttribLocation(g_prog,0,"aPos"); glBindAttribLocation(g_prog,1,"aTex");
    glLinkProgram(g_prog); glUseProgram(g_prog);
    glDeleteShader(v); glDeleteShader(f);
    return glGetError() == GL_NO_ERROR;
}
static bool process_frame(AHardwareBuffer* buf) {
    EGLClientBuffer cb = eglGetNativeClientBufferANDROID(buf);
    EGLint ia[] = { EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE };
    EGLImageKHR img = eglCreateImageKHR(g_dpy, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, cb, ia);
    if (img == EGL_NO_IMAGE_KHR) { LOGE("eglCreateImageKHR failed err=%#x", eglGetError()); return false; }
    GLuint tex=0; glGenTextures(1,&tex);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, tex);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glEGLImageTargetTexture2DOES(GL_TEXTURE_EXTERNAL_OES, img);
    static const GLfloat verts[] = { -1,-1, 0,0, 1,-1, 1,0, -1,1, 0,1, 1,1, 1,1 };
    glUseProgram(g_prog);
    glVertexAttribPointer(0,2,GL_FLOAT,GL_FALSE,4*sizeof(GLfloat), verts);
    glVertexAttribPointer(1,2,GL_FLOAT,GL_FALSE,4*sizeof(GLfloat), verts+2);
    glEnableVertexAttribArray(0); glEnableVertexAttribArray(1);
    glViewport(0,0,64,64); glClearColor(0,0,0,1); glClear(GL_COLOR_BUFFER_BIT);
    glDrawArrays(GL_TRIANGLE_STRIP,0,4);
    uint8_t pix[64*64*4];
    glReadPixels(0,0,64,64,GL_RGBA,GL_UNSIGNED_BYTE,pix);
    GLenum err = glGetError();
    glDeleteTextures(1,&tex);
    eglDestroyImageKHR(g_dpy, img);
    return err == GL_NO_ERROR;
}

int main(int argc, char** argv) {
    if (argc < 2) { LOGE("usage: %s video [frames]"); return 2; }
    int limit = argc > 2 ? atoi(argv[2]) : 300;
    AMediaExtractor* ex = AMediaExtractor_new(); if (!ex) return 1;
    int fd = open(argv[1], O_RDONLY); struct stat st;
    if (fd < 0 || fstat(fd,&st)!=0 || AMediaExtractor_setDataSourceFd(ex,fd,0,st.st_size)!=AMEDIA_OK) {
        LOGE("setDataSource failed"); return 1;
    }
    size_t nt=AMediaExtractor_getTrackCount(ex), vt=nt; std::string mime; int32_t w=0,h=0;
    AMediaFormat* fmt=nullptr;
    for (size_t i=0;i<nt;i++) {
        AMediaFormat* f=AMediaExtractor_getTrackFormat(ex,i); if(!f) continue;
        const char* m=nullptr;
        if (AMediaFormat_getString(f,AMEDIAFORMAT_KEY_MIME,&m)&&m&&!strncmp(m,"video/",6)) {
            AMediaFormat_getInt32(f,AMEDIAFORMAT_KEY_WIDTH,&w);
            AMediaFormat_getInt32(f,AMEDIAFORMAT_KEY_HEIGHT,&h);
            mime=m; fmt=f; vt=i; break;
        }
        AMediaFormat_delete(f);
    }
    if (vt==nt||!fmt) { LOGE("no video track"); return 1; }
    LOGI("track mime=%s %dx%d limit=%d", mime.c_str(), w, h, limit);
    if (AMediaExtractor_selectTrack(ex,vt)!=AMEDIA_OK) return 1;
    AImageReader* reader=nullptr;
    if (AImageReader_new(w,h,AIMAGE_FORMAT_YUV_420_888,6,&reader)!=AMEDIA_OK) return 1;
    ANativeWindow* win=nullptr; if (AImageReader_getWindow(reader,&win)!=AMEDIA_OK) return 1;
    AMediaCodec* codec=AMediaCodec_createDecoderByType(mime.c_str()); if(!codec) return 1;
    if (AMediaCodec_configure(codec,fmt,win,nullptr,0)!=AMEDIA_OK) { LOGE("configure"); return 1; }
    if (AMediaCodec_start(codec)!=AMEDIA_OK) { LOGE("start"); return 1; }
    if (!init_egl()) return 1;
    int total=0,m=0,d=0;
    int f0 = count_fds(&m,&d);
    LOGI("start fds=%d meta=%d dma=%d", f0, m, d);
    int images=0, outputs=0; bool inputDone=false, outputDone=false;
    while (images < limit && !outputDone) {
        if (!inputDone) {
            ssize_t idx=AMediaCodec_dequeueInputBuffer(codec,0);
            if (idx>=0) {
                size_t sz=0; uint8_t* p=AMediaCodec_getInputBuffer(codec,(size_t)idx,&sz);
                ssize_t n=AMediaExtractor_readSampleData(ex,p,sz);
                if (n<0) { AMediaCodec_queueInputBuffer(codec,(size_t)idx,0,0,0,AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM); inputDone=true; }
                else { int64_t pts=AMediaExtractor_getSampleTime(ex); AMediaCodec_queueInputBuffer(codec,(size_t)idx,0,(size_t)n,pts,0); AMediaExtractor_advance(ex); }
            }
        }
        AMediaCodecBufferInfo info; memset(&info,0,sizeof(info));
        ssize_t oi=AMediaCodec_dequeueOutputBuffer(codec,&info,10000);
        if (oi>=0) {
            outputs++;
            bool eos = (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) != 0;
            AMediaCodec_releaseOutputBuffer(codec,(size_t)oi,true);
            AImage* img=nullptr;
            if (AImageReader_acquireNextImage(reader,&img)==AMEDIA_OK && img) {
                AHardwareBuffer* ahb=nullptr;
                if (AImage_getHardwareBuffer(img,&ahb)==AMEDIA_OK && ahb && !process_frame(ahb)) {
                    LOGE("process_frame failed at image %d", images);
                }
                AImage_delete(img);
                images++;
                if (images % 50 == 0) {
                    int cm=0,cd=0; int cf=count_fds(&cm,&cd);
                    LOGI("images=%d fds=%d meta=%d dma=%d", images, cf, cm, cd);
                }
            }
            if (eos) outputDone=true;
        }
    }
    int fm=0,fdm=0; int f1=count_fds(&fm,&fdm);
    int fdmeta=0,fddma=0; int f2=count_fds(&fdmeta,&fddma);
    LOGI("end images=%d outputs=%d fds=%d meta=%d dma=%d", images, outputs, f1, fdmeta, fddma);
    AMediaCodec_stop(codec); AMediaCodec_delete(codec); AMediaFormat_delete(fmt);
    AMediaExtractor_delete(ex); AImageReader_delete(reader);
    return 0;
}
