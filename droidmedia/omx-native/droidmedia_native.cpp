#define _GNU_SOURCE
#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <dlfcn.h>
#include <sys/mman.h>
#include <pthread.h>
#include <errno.h>

#include <atomic>
#include <vector>
#include <queue>
#include <mutex>
#include <condition_variable>
#include <unordered_map>
#include <chrono>

#include "../droidmedia.h"
#include "../droidmediacamera.h"
#include "../droidmediacodec.h"
#include "../droidmediaconstants.h"
#include "../droidmediaconvert.h"
#include "../droidmediarecorder.h"

#define LOGD(...) do { fprintf(stderr, __VA_ARGS__); fflush(stderr); } while(0)

#include <sys/syscall.h>
#include <sys/ioctl.h>

/* Android 16 libcutils' ashmem shim cannot open /dev/ashmem on this kernel.
 * Use memfd instead; hidl_memory mapping works on an ordinary fd. */
static int my_ashmem_create_region(const char *name, size_t size) {
    int fd = (int)syscall(__NR_memfd_create, name, 1 /* MFD_CLOEXEC */);
    if (fd < 0) {
        fd = open("/dev/ashmem", O_RDWR | O_CLOEXEC);
        if (fd < 0) {
            LOGD("[dmdbg] memfd and /dev/ashmem both failed: %s\n", strerror(errno));
            return -1;
        }
        ioctl(fd, 0x41007701 /* ASHMEM_SET_NAME */, name);
        ioctl(fd, 0x40087703 /* ASHMEM_SET_SIZE */, size);
        return fd;
    }
    if (ftruncate(fd, (off_t)size) != 0) {
        LOGD("[dmdbg] memfd ftruncate failed: %s\n", strerror(errno));
        close(fd);
        return -1;
    }
    LOGD("[dmdbg] memfd %s size=%zu fd=%d\n", name, size, fd);
    return fd;
}


/* Android Native Structures */
struct native_handle_t {
    int version;
    int numFds;
    int numInts;
    int data[0];
};

struct OMX_VIDEO_PORTDEFINITIONTYPE {
    uint32_t cMIMEType;
    uint32_t pNativeRender;
    uint32_t nFrameWidth;
    uint32_t nFrameHeight;
    int32_t nStride;
    uint32_t nSliceHeight;
    uint32_t nBitrate;
    uint32_t xFramerate;
    uint32_t bFlagErrorConcealment;
    uint32_t eCompressionFormat;
    uint32_t eColorFormat;
    uint32_t reserved;
};

struct OMX_PARAM_PORTDEFINITIONTYPE {
    uint32_t nSize;
    uint32_t nVersion;
    uint32_t nPortIndex;
    uint32_t eDir;
    uint32_t nBufferCountActual;
    uint32_t nBufferCountMin;
    uint32_t nBufferSize;
    uint32_t bEnabled;
    uint32_t bPopulated;
    uint32_t eDomain;
    union {
        uint8_t format[48];
        OMX_VIDEO_PORTDEFINITIONTYPE video;
    } format;
    uint32_t bBuffersContiguous;
    uint32_t nBufferAlignment;
};

struct omx_message {
    int32_t type;
    int32_t fenceFd;
    union {
        struct {
            int32_t event;
            int32_t data1;
            int32_t data2;
            int32_t data3;
        } eventData;
        struct {
            uint32_t buffer;
        } buffer_data;
        struct {
            uint32_t buffer;
            uint32_t range_offset;
            uint32_t range_length;
            uint32_t flags;
            int64_t timestamp;
        } extended_buffer_data;
    } u;
};

struct list_node {
    list_node *prev;
    list_node *next;
    omx_message msg;
};

struct std_list {
    list_node *prev;
    list_node *next;
    size_t size;
};

/* Global Android Runtime Function Pointers */
static void* (*_android_dlopen)(const char *, int) = nullptr;
static void* (*_android_dlsym)(void *, const char *) = nullptr;

static void (*g_refbase_incstrong)(void *this_ptr, const void *id) = nullptr;
static void (*g_lwomx_obs_ctor)(void *this_ptr, void **sp_iomx_obs) = nullptr;
static int (*g_ashmem_create_region)(const char *name, size_t size) = nullptr;
static native_handle_t* (*g_native_handle_create)(int numFds, int numInts) = nullptr;
static void (*g_hidl_handle_ctor)(void *this_ptr, const native_handle_t *h) = nullptr;
static void (*g_hidl_string_ctor)(void *this_ptr, const char *s) = nullptr;
static void (*g_str_init)(void *this_ptr, const char *s, size_t n) = nullptr;
static void *g_fn_iomx = nullptr;
static void (*g_lwomx_ctor)(void *this_ptr, void **sp_iomx) = nullptr;
static int32_t (*g_lwomx_alloc)(void *this_ptr, const char *name, void **sp_obs, void **sp_node) = nullptr;
static int32_t (*g_node_getParameter)(void *node, int32_t index, void *params, size_t size) = nullptr;
static int32_t (*g_node_setParameter)(void *node, int32_t index, const void *params, size_t size) = nullptr;
static int32_t (*g_node_sendCommand)(void *node, int32_t cmd, int32_t param) = nullptr;
static int32_t (*g_node_useBuffer)(void *node, uint32_t port, const void *omxBuffer, uint32_t *bufferId) = nullptr;
static int32_t (*g_node_freeBuffer)(void *node, uint32_t port, uint32_t bufferId) = nullptr;
static int32_t (*g_node_emptyBuffer)(void *node, uint32_t bufferId, const void *omxBuffer, uint32_t flags, int64_t timestamp, int fenceFd) = nullptr;
static int32_t (*g_node_fillBuffer)(void *node, uint32_t bufferId, const void *omxBuffer, int fenceFd) = nullptr;
static void (*g_omxbuf_ctor_hidl_mem)(void *this_ptr, const void *hmem) = nullptr;
static void (*g_omxbuf_ctor_range)(void *this_ptr, uint32_t rangeOffset, uint32_t rangeLength) = nullptr;
static void (*g_omxbuf_dtor)(void *this_ptr) = nullptr;

static void *g_libhidlbase = nullptr;
static void *g_libbinder = nullptr;
static void *g_omx_mod = nullptr;
static void *g_omx_client = nullptr;
static void *g_media_omx = nullptr;
static void *g_sp_iomx = nullptr;

static std::once_flag g_init_runtime_flag;
static bool g_runtime_initialized = false;

static uintptr_t get_lib_base(const char *name) {
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) return 0;
    char line[512];
    uintptr_t base = 0;
    while (fgets(line, sizeof(line), f)) {
        if (strstr(line, name)) {
            sscanf(line, "%lx-", &base);
            break;
        }
    }
    fclose(f);
    return base;
}

static void* binder_worker_hidl(void *arg) {
    void *libhidlbase = arg;
    void *(*ipc_self)() = (void*(*)())_android_dlsym(libhidlbase, "_ZN7android8hardware14IPCThreadState4selfEv");
    void (*ipc_join)(void*, bool) = (void(*)(void*, bool))_android_dlsym(libhidlbase, "_ZN7android8hardware14IPCThreadState14joinThreadPoolEb");
    if (ipc_self && ipc_join) {
        ipc_join(ipc_self(), true);
    }
    return nullptr;
}

static void* binder_worker_standard(void *arg) {
    void *libbinder = arg;
    void *(*ipc_self)() = (void*(*)())_android_dlsym(libbinder, "_ZN7android14IPCThreadState4selfEv");
    void (*ipc_join)(void*, bool) = (void(*)(void*, bool))_android_dlsym(libbinder, "_ZN7android14IPCThreadState14joinThreadPoolEb");
    if (ipc_self && ipc_join) {
        ipc_join(ipc_self(), true);
    }
    return nullptr;
}

static void init_android_runtime() {
    void *h = dlopen("libhybris-common.so.1", RTLD_LAZY);
    if (!h) {
        fprintf(stderr, "[droidmedia] Failed to load libhybris-common.so.1: %s\n", dlerror());
        return;
    }
    _android_dlopen = (void*(*)(const char*, int))dlsym(h, "android_dlopen");
    _android_dlsym = (void*(*)(void*, const char*))dlsym(h, "android_dlsym");
    if (!_android_dlopen || !_android_dlsym) {
        fprintf(stderr, "[droidmedia] Failed to resolve android_dlopen/dlsym\n");
        return;
    }

    void *libcxx = _android_dlopen("/system/lib64/libc++.so", RTLD_NOW);
    void *libutils = _android_dlopen("/system/lib64/libutils.so", RTLD_NOW);
    void *libcutils = _android_dlopen("/system/lib64/libcutils.so", RTLD_NOW);
    g_libbinder = _android_dlopen("/system/lib64/libbinder.so", RTLD_NOW);
    g_libhidlbase = _android_dlopen("/system/lib64/libhidlbase.so", RTLD_NOW);
    g_omx_mod = _android_dlopen("/system/lib64/android.hardware.media.omx@1.0.so", RTLD_NOW);
    g_omx_client = _android_dlopen("/system/lib64/libmedia_omx_client.so", RTLD_NOW);
    g_media_omx = _android_dlopen("/system/lib64/libmedia_omx.so", RTLD_NOW);

    uintptr_t base = get_lib_base("libmedia_omx.so");
    if (base) {
        for (uintptr_t p = base + 0x20000; p < base + 0x35000; p += 4096) {
            mprotect((void*)p, 4096, PROT_READ | PROT_WRITE | PROT_EXEC);
        }
    }

    if (g_libbinder) {
        void *fn_binder_ps_self = _android_dlsym(g_libbinder, "_ZN7android12ProcessState4selfEv");
        void *binder_proc_state = nullptr;
        if (fn_binder_ps_self) {
            __asm__ __volatile__(
                "mov x8, %0\n"
                "blr %1\n"
                :
                : "r"(&binder_proc_state), "r"(fn_binder_ps_self)
                : "x0", "x1", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "x18", "x30", "memory"
            );
            void (*binder_ps_start)(void *this_ptr) = (void (*)(void*))_android_dlsym(g_libbinder, "_ZN7android12ProcessState15startThreadPoolEv");
            if (binder_ps_start && binder_proc_state) {
                binder_ps_start(binder_proc_state);
            }
        }
        pthread_t bth_std;
        pthread_create(&bth_std, NULL, binder_worker_standard, g_libbinder);
        pthread_detach(bth_std);
    }

    if (g_libhidlbase) {
        void *fn_ps_self = _android_dlsym(g_libhidlbase, "_ZN7android8hardware12ProcessState4selfEv");
        void *proc_state = nullptr;
        if (fn_ps_self) {
            __asm__ __volatile__(
                "mov x8, %0\n"
                "blr %1\n"
                :
                : "r"(&proc_state), "r"(fn_ps_self)
                : "x0", "x1", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "x18", "x30", "memory"
            );
            void (*ps_start)(void *this_ptr) = (void (*)(void*))_android_dlsym(g_libhidlbase, "_ZN7android8hardware12ProcessState15startThreadPoolEv");
            if (ps_start && proc_state) {
                ps_start(proc_state);
            }
        }
        pthread_t bth_hidl;
        pthread_create(&bth_hidl, NULL, binder_worker_hidl, g_libhidlbase);
        pthread_detach(bth_hidl);
    }

    g_refbase_incstrong = (void (*)(void*, const void*))_android_dlsym(libutils, "_ZNK7android7RefBase9incStrongEPKv");
    g_lwomx_obs_ctor = (void (*)(void*, void**))_android_dlsym(g_media_omx, "_ZN7android8hardware5media3omx4V1_05utils13LWOmxObserverC1ERKNS_2spINS3_12IOmxObserverEEE");
    g_ashmem_create_region = (int (*)(const char*, size_t))_android_dlsym(libcutils, "ashmem_create_region");
    g_native_handle_create = (native_handle_t* (*)(int, int))_android_dlsym(libcutils, "native_handle_create");
    g_hidl_handle_ctor = (void (*)(void*, const native_handle_t*))_android_dlsym(g_libhidlbase, "_ZN7android8hardware11hidl_handleC1EPK13native_handle");
    g_hidl_string_ctor = (void (*)(void*, const char*))_android_dlsym(g_libhidlbase, "_ZN7android8hardware11hidl_stringC1EPKc");
    g_str_init = (void (*)(void*, const char*, size_t))_android_dlsym(libcxx, "_ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE6__initEPKcm");
    g_fn_iomx = _android_dlsym(g_omx_mod, "_ZN7android8hardware5media3omx4V1_04IOmx10getServiceERKNSt3__112basic_stringIcNS5_11char_traitsIcEENS5_9allocatorIcEEEEb");
    g_lwomx_ctor = (void (*)(void*, void**))_android_dlsym(g_omx_client, "_ZN7android8hardware5media3omx4V1_05utils5LWOmxC1ERKNS_2spINS3_4IOmxEEE");
    g_lwomx_alloc = (int32_t (*)(void*, const char*, void**, void**))_android_dlsym(g_omx_client, "_ZN7android8hardware5media3omx4V1_05utils5LWOmx12allocateNodeEPKcRKNS_2spINS_12IOMXObserverEEEPNS8_INS_8IOMXNodeEEE");
    g_node_getParameter = (int32_t (*)(void*, int32_t, void*, size_t))_android_dlsym(g_media_omx, "_ZN7android8hardware5media3omx4V1_05utils9LWOmxNode12getParameterE13OMX_INDEXTYPEPvm");
    g_node_setParameter = (int32_t (*)(void*, int32_t, const void*, size_t))_android_dlsym(g_media_omx, "_ZN7android8hardware5media3omx4V1_05utils9LWOmxNode12setParameterE13OMX_INDEXTYPEPKvm");
    g_node_sendCommand = (int32_t (*)(void*, int32_t, int32_t))_android_dlsym(g_media_omx, "_ZN7android8hardware5media3omx4V1_05utils9LWOmxNode11sendCommandE15OMX_COMMANDTYPEi");
    g_node_useBuffer = (int32_t (*)(void*, uint32_t, const void*, uint32_t*))_android_dlsym(g_media_omx, "_ZN7android8hardware5media3omx4V1_05utils9LWOmxNode9useBufferEjRKNS_9OMXBufferEPj");
    g_node_freeBuffer = (int32_t (*)(void*, uint32_t, uint32_t))_android_dlsym(g_media_omx, "_ZN7android8hardware5media3omx4V1_05utils9LWOmxNode10freeBufferEjj");
    g_node_emptyBuffer = (int32_t (*)(void*, uint32_t, const void*, uint32_t, int64_t, int))_android_dlsym(g_media_omx, "_ZN7android8hardware5media3omx4V1_05utils9LWOmxNode11emptyBufferEjRKNS_9OMXBufferEjxi");
    g_node_fillBuffer = (int32_t (*)(void*, uint32_t, const void*, int))_android_dlsym(g_media_omx, "_ZN7android8hardware5media3omx4V1_05utils9LWOmxNode10fillBufferEjRKNS_9OMXBufferEi");
    g_omxbuf_ctor_hidl_mem = (void (*)(void*, const void*))_android_dlsym(g_media_omx, "_ZN7android9OMXBufferC1ERKNS_8hardware11hidl_memoryE");
    g_omxbuf_ctor_range = (void (*)(void*, uint32_t, uint32_t))_android_dlsym(g_media_omx, "_ZN7android9OMXBufferC1Ejj");
    g_omxbuf_dtor = (void (*)(void*))_android_dlsym(g_media_omx, "_ZN7android9OMXBufferD1Ev");

    uint8_t str_buf[32] = {0};
    g_str_init(str_buf, "default", 7);
    void *omx_ptr = nullptr;
    __asm__ __volatile__(
        "mov x8, %0\n"
        "mov x0, %1\n"
        "mov x1, #0\n"
        "blr %2\n"
        :
        : "r"(&omx_ptr), "r"(str_buf), "r"(g_fn_iomx)
        : "x0", "x1", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "x18", "x30", "memory"
    );
    g_sp_iomx = omx_ptr;
    fprintf(stderr, "[droidmedia] Android OMX service connected: %p\n", g_sp_iomx);
    g_runtime_initialized = (g_sp_iomx != nullptr);
}

/* Observer Callback Dispatcher */
struct DecodedFrame {
    uint32_t buf_id;
    uint32_t offset;
    uint32_t length;
    uint32_t flags;
    int64_t timestamp_us;
};

struct _DroidMediaCodec {
    char type[64];
    bool is_encoder;
    int32_t width;
    int32_t height;
    int32_t stride;
    int32_t slice_height;
    int32_t color_format;

    DroidMediaCodecCallbacks cb;
    void *cb_data;
    DroidMediaCodecDataCallbacks data_cb;
    void *data_cb_data;

    std::atomic<bool> running;
    std::atomic<bool> eos;

    void *sp_node;
    void *obs;

    std::mutex mutex;
    std::atomic<bool> state_idle;
    std::atomic<bool> state_executing;
    std::atomic<bool> state_loaded;
    std::atomic<bool> port_disabled;
    std::atomic<bool> port_enabled;
    std::atomic<bool> port_settings_changed;
    std::atomic<bool> port_reconfiguring;

    // Port 0 (input)
    uint32_t in_buf_ids[32];
    void *in_buf_ptrs[32];
    int in_ash_fds[32];
    size_t in_buf_size;
    size_t in_buf_count;
    std::atomic<bool> in_buf_available[32];

    // Port 1 (output)
    uint32_t out_buf_ids[32];
    void *out_buf_ptrs[32];
    int out_ash_fds[32];
    size_t out_buf_size;
    size_t out_buf_count;

    // Output frame queue
    std::queue<DecodedFrame> ready_frames;
    std::condition_variable cv_out;

    void on_messages(const std_list *messages);
    bool do_port_reconfig();
    int get_free_input_slot();
    void free_output_buffers();
    bool allocate_output_buffers(size_t count, size_t size);
};

static std::mutex g_obs_mutex;
static std::unordered_map<void*, DroidMediaCodec*> g_obs_map;

static void my_on_messages(void *this_ptr, const std_list *messages) {
    DroidMediaCodec *codec = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_obs_mutex);
        auto it = g_obs_map.find(this_ptr);
        if (it != g_obs_map.end()) {
            codec = it->second;
        }
    }
    if (codec) {
        codec->on_messages(messages);
    }
}

void _DroidMediaCodec::on_messages(const std_list *messages) {
    if (!messages) return;
    list_node *curr = messages->next;
    size_t sz = messages->size;

    for (size_t i = 0; i < sz && curr != (list_node*)messages; i++) {
        const omx_message &m = curr->msg;
        if (m.type == 0) { // EVENT
            LOGD("[droidmedia OBS EVENT] event=%d, data1=%d (0x%x), data2=%d (0x%x)\n",
                 m.u.eventData.event, m.u.eventData.data1, m.u.eventData.data1, m.u.eventData.data2, m.u.eventData.data2);
            if (m.u.eventData.event == 0) { // OMX_EventCmdComplete
                if (m.u.eventData.data1 == 0 && m.u.eventData.data2 == 2) {
                    LOGD("[droidmedia] >>> REACHED STATE IDLE! <<<\n");
                    state_idle = true;
                } else if (m.u.eventData.data1 == 0 && m.u.eventData.data2 == 3) {
                    LOGD("[droidmedia] >>> REACHED STATE EXECUTING! <<<\n");
                    state_executing = true;
                } else if (m.u.eventData.data1 == 0 && m.u.eventData.data2 == 1) {
                    LOGD("[droidmedia] >>> REACHED STATE LOADED! <<<\n");
                    state_loaded = true;
                } else if (m.u.eventData.data1 == 2 && m.u.eventData.data2 == 1) {
                    LOGD("[droidmedia] >>> PORT 1 DISABLED! <<<\n");
                    port_disabled = true;
                } else if (m.u.eventData.data1 == 3 && m.u.eventData.data2 == 1) {
                    LOGD("[droidmedia] >>> PORT 1 ENABLED! <<<\n");
                    port_enabled = true;
                }
            } else if (m.u.eventData.event == 3) { // OMX_EventPortSettingsChanged
                if (m.u.eventData.data1 == 1) {
                    LOGD("[droidmedia] >>> OMX_EventPortSettingsChanged on Port 1! <<<\n");
                    port_settings_changed = true;
                    port_reconfiguring = true;
                    cv_out.notify_all();
                }
            } else if (m.u.eventData.event == 1) { // OMX_EventError
                LOGD("[droidmedia] OMX error event: data1=0x%x, data2=0x%x\n",
                     m.u.eventData.data1, m.u.eventData.data2);
                if (cb.error) {
                    cb.error(cb_data, m.u.eventData.data1);
                }
            }
        } else if (m.type == 1) { // EMPTY_BUFFER_DONE
            uint32_t buf_id = m.u.buffer_data.buffer;
            for (size_t k = 0; k < in_buf_count; k++) {
                if (in_buf_ids[k] == buf_id) {
                    in_buf_available[k] = true;
                    break;
                }
            }
            LOGD("[droidmedia OBS EMPTY_DONE] bufId=%u\n", buf_id);
        } else if (m.type == 2) { // FILL_BUFFER_DONE
            uint32_t buf_id = m.u.extended_buffer_data.buffer;
            uint32_t len = m.u.extended_buffer_data.range_length;
            uint32_t off = m.u.extended_buffer_data.range_offset;
            uint32_t flags = m.u.extended_buffer_data.flags;
            int64_t ts = m.u.extended_buffer_data.timestamp;

            if (flags & 0x01) { // OMX_BUFFERFLAG_EOS
                LOGD("[droidmedia OBS FILL_DONE EOS]\n");
                eos = true;
                cv_out.notify_all();
            }

            if (len > 0) {
                LOGD("[droidmedia OBS FILL_DONE FRAME] bufId=%u, len=%u, off=%u, ts=%lld, flags=0x%x\n",
                     buf_id, len, off, (long long)ts, flags);
                DecodedFrame df;
                df.buf_id = buf_id;
                df.offset = off;
                df.length = len;
                df.flags = flags;
                df.timestamp_us = ts;
                {
                    std::lock_guard<std::mutex> lk(mutex);
                    ready_frames.push(df);
                }
                cv_out.notify_all();
            } else {
                LOGD("[droidmedia OBS FILL_DONE empty/flush] bufId=%u\n", buf_id);
                if (!port_reconfiguring.load()) {
                    uint8_t omx_range[128] = {0};
                    g_omxbuf_ctor_range(omx_range, 0, 0);
                    g_node_fillBuffer(sp_node, buf_id, omx_range, -1);
                    g_omxbuf_dtor(omx_range);
                }
            }
        }
        curr = curr->next;
    }
}

void _DroidMediaCodec::free_output_buffers() {
    for (size_t i = 0; i < out_buf_count; i++) {
        if (out_buf_ids[i]) {
            g_node_freeBuffer(sp_node, 1, out_buf_ids[i]);
            out_buf_ids[i] = 0;
        }
        if (out_buf_ptrs[i]) {
            munmap(out_buf_ptrs[i], out_buf_size);
            out_buf_ptrs[i] = nullptr;
        }
        if (out_ash_fds[i] >= 0) {
            close(out_ash_fds[i]);
            out_ash_fds[i] = -1;
        }
    }
    out_buf_count = 0;
}

bool _DroidMediaCodec::allocate_output_buffers(size_t count, size_t size) {
    if (count == 0 || size == 0) {
        fprintf(stderr, "[droidmedia] allocate_output_buffers: invalid count=%zu or size=%zu\n", count, size);
        return false;
    }
    out_buf_size = size;
    out_buf_count = count > 32 ? 32 : count;
    for (size_t i = 0; i < out_buf_count; i++) {
        char name[32];
        snprintf(name, sizeof(name), "omx_out_%zu", i);
        out_ash_fds[i] = my_ashmem_create_region(name, out_buf_size);
        if (out_ash_fds[i] < 0) return false;
        out_buf_ptrs[i] = mmap(NULL, out_buf_size, PROT_READ | PROT_WRITE, MAP_SHARED, out_ash_fds[i], 0);
        if (!out_buf_ptrs[i] || out_buf_ptrs[i] == MAP_FAILED) return false;

        native_handle_t *nh = g_native_handle_create(1, 0);
        nh->data[0] = out_ash_fds[i];
        struct { uint8_t handle[16]; uint64_t size; uint8_t name[16]; } hmem;
        memset(&hmem, 0, sizeof(hmem));
        g_hidl_handle_ctor(hmem.handle, nh);
        hmem.size = out_buf_size;
        g_hidl_string_ctor(hmem.name, "ashmem");
        uint8_t omx_buf_obj[128] = {0};
        g_omxbuf_ctor_hidl_mem(omx_buf_obj, &hmem);
        g_node_useBuffer(sp_node, 1, omx_buf_obj, &out_buf_ids[i]);
        g_omxbuf_dtor(omx_buf_obj);
    }
    fprintf(stderr, "[droidmedia] Allocated %zu output buffers of size %zu\n", out_buf_count, out_buf_size);
    return true;
}

bool _DroidMediaCodec::do_port_reconfig() {
    fprintf(stderr, "[droidmedia] >>> STARTING PORT 1 RECONFIGURATION <<<\n");
    port_reconfiguring = true;

    /* OMX ordering for an output PortSettingsChanged:
     *   1. disable the port and wait until the codec has released it
     *   2. free the old buffers (illegal while the port is still enabled)
     *   3. query the new port definition
     *   4. register the new buffers while the port is disabled
     *   5. enable the port and only then start filling buffers
     */
    port_disabled = false;
    g_node_sendCommand(sp_node, 2, 1); // PortDisable(1)
    int w = 0;
    for (; w < 1500 && !port_disabled.load(); w++) usleep(10000);
    fprintf(stderr, "[droidmedia] PORT 1 DISABLED confirmed (%d) after %dms\n", port_disabled.load(), w * 10);

    // Free old output buffers now that the port is disabled
    free_output_buffers();

    // Clear any residual output queue frames
    {
        std::lock_guard<std::mutex> lk(mutex);
        while (!ready_frames.empty()) ready_frames.pop();
    }

    // Query the updated port definition (valid while the port is disabled)
    struct OMX_PARAM_PORTDEFINITIONTYPE def1;
    memset(&def1, 0, sizeof(def1));
    def1.nSize = sizeof(def1);
    def1.nVersion = 0x00000001;
    def1.nPortIndex = 1;
    int32_t ret = g_node_getParameter(sp_node, 0x02000001, &def1, sizeof(def1));
    fprintf(stderr, "[droidmedia] getParameter(Port 1) ret=%d: countActual=%u, bufSize=%u, %ux%u, stride=%d, slice=%u, color=0x%x\n",
            ret, def1.nBufferCountActual, def1.nBufferSize,
            def1.format.video.nFrameWidth, def1.format.video.nFrameHeight,
            def1.format.video.nStride, def1.format.video.nSliceHeight,
            def1.format.video.eColorFormat);

    uint32_t new_count = (def1.nBufferCountActual > 0) ? def1.nBufferCountActual : out_buf_count;
    uint32_t new_size = (def1.nBufferSize > 0) ? def1.nBufferSize : out_buf_size;
    if (def1.format.video.nFrameWidth > 0) width = def1.format.video.nFrameWidth;
    if (def1.format.video.nFrameHeight > 0) height = def1.format.video.nFrameHeight;
    if (def1.format.video.nStride > 0) stride = def1.format.video.nStride;
    if (def1.format.video.nSliceHeight > 0) slice_height = def1.format.video.nSliceHeight;
    if (def1.format.video.eColorFormat > 0) color_format = def1.format.video.eColorFormat;

    /* The MTK decoder only reports PortEnabled after the new buffers are
     * registered, so send PortEnable first and then hand it the buffers. */
    port_enabled = false;
    g_node_sendCommand(sp_node, 3, 1); // PortEnable(1)
    allocate_output_buffers(new_count, new_size);

    int we = 0;
    for (; we < 1500 && !port_enabled.load(); we++) usleep(10000);
    fprintf(stderr, "[droidmedia] PORT 1 ENABLED confirmed (%d) after %dms\n", port_enabled.load(), we * 10);

    port_reconfiguring = false;
    port_settings_changed = false;

    // Pre-queue all new output buffers
    for (size_t i = 0; i < out_buf_count; i++) {
        uint8_t omx_range[128] = {0};
        g_omxbuf_ctor_range(omx_range, 0, 0);
        g_node_fillBuffer(sp_node, out_buf_ids[i], omx_range, -1);
        g_omxbuf_dtor(omx_range);
    }
    fprintf(stderr, "[droidmedia] >>> PORT 1 RECONFIGURATION COMPLETE! Pre-queued %zu buffers <<<\n", out_buf_count);

    if (cb.size_changed) {
        cb.size_changed(cb_data, width, height);
    }

    return true;
}

int _DroidMediaCodec::get_free_input_slot() {
    for (int retry = 0; retry < 500; retry++) {
        for (size_t i = 0; i < in_buf_count; i++) {
            if (in_buf_available[i].load()) {
                return (int)i;
            }
        }
        usleep(2000);
    }
    return -1;
}

extern "C" {

/* Public Init / Deinit */
bool droid_media_init(void) {
    setvbuf(stderr, NULL, _IONBF, 0);
    setvbuf(stdout, NULL, _IONBF, 0);
    fprintf(stderr, "[droidmedia] Native droid_media_init() called\n");
    fflush(stderr);
    std::call_once(g_init_runtime_flag, init_android_runtime);
    return g_runtime_initialized;
}

void _droid_media_init(void) {
    droid_media_init();
}

void droid_media_deinit(void) {
    fprintf(stderr, "[droidmedia] Native droid_media_deinit() called\n");
}

/* Constants */
void droid_media_camera_constants_init(DroidMediaCameraConstants *c) {
    memset(c, 0, sizeof(*c));
}

void droid_media_pixel_format_constants_init(DroidMediaPixelFormatConstants *c) {
    memset(c, 0, sizeof(*c));
    c->HAL_PIXEL_FORMAT_RGBA_8888 = 1;
    c->HAL_PIXEL_FORMAT_RGBX_8888 = 2;
    c->HAL_PIXEL_FORMAT_RGB_888 = 3;
    c->HAL_PIXEL_FORMAT_RGB_565 = 4;
    c->HAL_PIXEL_FORMAT_BGRA_8888 = 5;
    c->HAL_PIXEL_FORMAT_YV12 = 0x32315659;
    c->HAL_PIXEL_FORMAT_RAW_SENSOR = 0x20;
    c->HAL_PIXEL_FORMAT_YCrCb_420_SP = 0x11;
    c->HAL_PIXEL_FORMAT_YCbCr_422_SP = 0x10;
    c->HAL_PIXEL_FORMAT_YCbCr_422_I = 0x14;
    c->QOMX_COLOR_FormatYUV420PackedSemiPlanar32m = 0x7FA30C04;
    c->QOMX_COLOR_FormatYUV420PackedSemiPlanar64x32Tile2m8ka = 0x7FA30C03;
}

void droid_media_colour_format_constants_init(DroidMediaColourFormatConstants *c) {
    memset(c, 0, sizeof(*c));
    c->QOMX_COLOR_FormatYUV420PackedSemiPlanar32m = 0x7FA30C04;
    c->QOMX_COLOR_FormatYUV420PackedSemiPlanar64x32Tile2m8ka = 0x7FA30C03;
    c->OMX_COLOR_FormatYUV420Planar = 19;
    c->OMX_COLOR_FormatYUV420PackedPlanar = 20;
    c->OMX_COLOR_FormatYUV420SemiPlanar = 21;
    c->OMX_COLOR_FormatYUV422SemiPlanar = 22;
    c->OMX_COLOR_FormatL8 = 23;
    c->OMX_COLOR_FormatYCbYCr = 25;
    c->OMX_COLOR_FormatYCrYCb = 26;
    c->OMX_COLOR_FormatCbYCrY = 27;
    c->OMX_COLOR_Format32bitARGB8888 = 28;
    c->OMX_COLOR_Format32bitBGRA8888 = 29;
    c->OMX_COLOR_Format16bitRGB565 = 30;
    c->OMX_COLOR_Format16bitBGR565 = 31;
    c->OMX_COLOR_FormatYUV420Flexible = 0x7F420888;
}

/* Codec Implementation */
bool droid_media_codec_is_supported(DroidMediaCodecMetaData *meta, bool encoder) {
    if (!meta || !meta->type) return false;
    if (encoder) return false;

    if (strcmp(meta->type, "video/avc") == 0 ||
        strcmp(meta->type, "video/hevc") == 0 ||
        strcmp(meta->type, "video/mp4v-es") == 0 ||
        strcmp(meta->type, "video/3gpp") == 0 ||
        strcmp(meta->type, "video/x-vnd.on2.vp8") == 0 ||
        strcmp(meta->type, "video/x-vnd.on2.vp9") == 0) {
        return true;
    }
    return false;
}

unsigned int droid_media_codec_get_supported_color_formats(DroidMediaCodecMetaData *meta, int encoder,
                               uint32_t *formats, unsigned int maxFormats) {
    if (formats && maxFormats > 0) {
        formats[0] = 19; // OMX_COLOR_FormatYUV420Planar
        return 1;
    }
    return 0;
}

DroidMediaBufferQueue *droid_media_codec_get_buffer_queue(DroidMediaCodec *codec) {
    return NULL;
}

DroidMediaCodec *droid_media_codec_create_decoder(DroidMediaCodecDecoderMetaData *meta) {
    std::call_once(g_init_runtime_flag, init_android_runtime);
    if (!g_runtime_initialized) {
        fprintf(stderr, "[droidmedia] Cannot create decoder: Android runtime not initialized\n");
        return NULL;
    }

    const char *component = "OMX.MTK.VIDEO.DECODER.AVC";
    if (meta->parent.type) {
        if (strcmp(meta->parent.type, "video/avc") == 0) {
            component = "OMX.MTK.VIDEO.DECODER.AVC";
        } else if (strcmp(meta->parent.type, "video/hevc") == 0) {
            component = "OMX.MTK.VIDEO.DECODER.HEVC";
        } else if (strcmp(meta->parent.type, "video/mp4v-es") == 0) {
            component = "OMX.MTK.VIDEO.DECODER.MPEG4";
        } else if (strcmp(meta->parent.type, "video/3gpp") == 0) {
            component = "OMX.MTK.VIDEO.DECODER.H263";
        } else if (strcmp(meta->parent.type, "video/x-vnd.on2.vp8") == 0) {
            component = "OMX.MTK.VIDEO.DECODER.VPX";
        } else if (strcmp(meta->parent.type, "video/x-vnd.on2.vp9") == 0) {
            component = "OMX.MTK.VIDEO.DECODER.VP9";
        }
    }

    fprintf(stderr, "[droidmedia] Creating hardware decoder: %s for %s (%dx%d)\n",
            component, meta->parent.type, meta->parent.width, meta->parent.height);

    DroidMediaCodec *c = new DroidMediaCodec();
    memset(c->type, 0, sizeof(c->type));
    strncpy(c->type, meta->parent.type, sizeof(c->type) - 1);
    c->is_encoder = false;
    c->width = meta->parent.width > 0 ? meta->parent.width : 1280;
    c->height = meta->parent.height > 0 ? meta->parent.height : 720;
    c->stride = c->width;
    c->slice_height = ((c->height + 15) & ~15);
    c->color_format = 19; // OMX_COLOR_FormatYUV420Planar

    c->running = false;
    c->eos = false;
    c->state_idle = false;
    c->state_executing = false;
    c->port_disabled = false;
    c->port_enabled = false;
    c->port_settings_changed = false;
    c->port_reconfiguring = false;

    // Create LWOmx wrapper
    uint8_t lwomx_buf[64] = {0};
    void *sp_iomx = g_sp_iomx;
    g_lwomx_ctor(lwomx_buf, &sp_iomx);

    // Create observer
    void *obs = malloc(128);
    memset(obs, 0, 128);
    void *null_sp = nullptr;
    g_lwomx_obs_ctor(obs, &null_sp);
    fprintf(stderr, "[dmdbg] obs=%p null_sp=%p vtable=%p\n", obs, null_sp, *(void **)obs);
    uintptr_t vtable_addr = *(uintptr_t*)obs;
    ((void**)vtable_addr)[4] = (void*)my_on_messages;

    c->obs = obs;
    {
        std::lock_guard<std::mutex> lk(g_obs_mutex);
        g_obs_map[obs] = c;
    }

    void *sp_obs = obs;
    void *sp_node = nullptr;
    int32_t status = g_lwomx_alloc(lwomx_buf, component, &sp_obs, &sp_node);
    if (status != 0 || !sp_node) {
        fprintf(stderr, "[droidmedia] allocateNode failed for %s (status=%d)\n", component, status);
        delete c;
        return NULL;
    }
    c->sp_node = sp_node;
    fprintf(stderr, "[droidmedia] Allocated OMX node: %p\n", sp_node);

    // Configure Port 0 (input)
    struct OMX_PARAM_PORTDEFINITIONTYPE def0;
    memset(&def0, 0, sizeof(def0));
    def0.nSize = sizeof(def0);
    def0.nVersion = 0x00000001;
    def0.nPortIndex = 0;
    g_node_getParameter(sp_node, 0x02000001, &def0, sizeof(def0));
    def0.format.video.nFrameWidth = c->width;
    def0.format.video.nFrameHeight = c->height;
    def0.format.video.nStride = c->width;
    def0.format.video.nSliceHeight = c->height;
    g_node_setParameter(sp_node, 0x02000001, &def0, sizeof(def0));
    g_node_getParameter(sp_node, 0x02000001, &def0, sizeof(def0));

    // Configure Port 1 (output)
    struct OMX_PARAM_PORTDEFINITIONTYPE def1;
    memset(&def1, 0, sizeof(def1));
    def1.nSize = sizeof(def1);
    def1.nVersion = 0x00000001;
    def1.nPortIndex = 1;
    g_node_getParameter(sp_node, 0x02000001, &def1, sizeof(def1));
    def1.format.video.nFrameWidth = c->width;
    def1.format.video.nFrameHeight = c->height;
    def1.format.video.nStride = c->stride;
    def1.format.video.nSliceHeight = c->slice_height;
    def1.format.video.eColorFormat = 19; // OMX_COLOR_FormatYUV420Planar
    size_t expected_size = ((c->width + 15) & ~15) * ((c->height + 31) & ~31) * 3 / 2;
    if (def1.nBufferSize < expected_size) {
        def1.nBufferSize = expected_size + 4096;
    }
    g_node_setParameter(sp_node, 0x02000001, &def1, sizeof(def1));
    g_node_getParameter(sp_node, 0x02000001, &def1, sizeof(def1));

    fprintf(stderr, "[droidmedia] Configured Port 0: count=%u, size=%u | Port 1: count=%u, size=%u, stride=%d, slice=%u\n",
            def0.nBufferCountActual, def0.nBufferSize, def1.nBufferCountActual, def1.nBufferSize,
            def1.format.video.nStride, def1.format.video.nSliceHeight);

    // Transition to StateIdle
    c->state_idle = false;
    fprintf(stderr, "[dmdbg] sendCommand idle ->\n");
    g_node_sendCommand(sp_node, 0, 2);
    fprintf(stderr, "[dmdbg] sendCommand idle done\n");

    // Allocate Port 0 buffers
    c->in_buf_size = def0.nBufferSize;
    c->in_buf_count = def0.nBufferCountActual > 32 ? 32 : def0.nBufferCountActual;
    for (size_t i = 0; i < c->in_buf_count; i++) {
        char name[32];
        snprintf(name, sizeof(name), "omx_in_%zu", i);
        c->in_ash_fds[i] = my_ashmem_create_region(name, c->in_buf_size);
        c->in_buf_ptrs[i] = mmap(NULL, c->in_buf_size, PROT_READ | PROT_WRITE, MAP_SHARED, c->in_ash_fds[i], 0);
        fprintf(stderr, "[dmdbg] in[%zu] fd=%d mmap=%p\n", i, c->in_ash_fds[i], c->in_buf_ptrs[i]);

        native_handle_t *nh = g_native_handle_create(1, 0);
        nh->data[0] = c->in_ash_fds[i];
        struct { uint8_t handle[16]; uint64_t size; uint8_t name[16]; } hmem;
        memset(&hmem, 0, sizeof(hmem));
        g_hidl_handle_ctor(hmem.handle, nh);
        hmem.size = c->in_buf_size;
        g_hidl_string_ctor(hmem.name, "ashmem");
        uint8_t omx_buf_obj[128] = {0};
        g_omxbuf_ctor_hidl_mem(omx_buf_obj, &hmem);
        fprintf(stderr, "[dmdbg] in[%zu] useBuffer ->\n", i);
        g_node_useBuffer(sp_node, 0, omx_buf_obj, &c->in_buf_ids[i]);
        fprintf(stderr, "[dmdbg] in[%zu] useBuffer done id=%d\n", i, c->in_buf_ids[i]);
        g_omxbuf_dtor(omx_buf_obj);
        c->in_buf_available[i] = true;
    }

    // Allocate Port 1 buffers
    fprintf(stderr, "[dmdbg] allocate_output_buffers ->\n");
    c->allocate_output_buffers(def1.nBufferCountActual, def1.nBufferSize);
    fprintf(stderr, "[dmdbg] allocate_output_buffers done\n");

    // Wait for StateIdle
    for (int w = 0; w < 100 && !c->state_idle.load(); w++) usleep(10000);
    fprintf(stderr, "[droidmedia] StateIdle reached (%d)\n", c->state_idle.load());

    // Transition to StateExecuting
    c->state_executing = false;
    g_node_sendCommand(sp_node, 0, 3);
    for (int w = 0; w < 100 && !c->state_executing.load(); w++) usleep(10000);
    fprintf(stderr, "[droidmedia] StateExecuting reached (%d)\n", c->state_executing.load());

    // Pre-queue output buffers
    for (size_t i = 0; i < c->out_buf_count; i++) {
        uint8_t omx_range[128] = {0};
        g_omxbuf_ctor_range(omx_range, 0, 0);
        g_node_fillBuffer(sp_node, c->out_buf_ids[i], omx_range, -1);
        g_omxbuf_dtor(omx_range);
    }

    // Parse and queue SPS/PPS from codec_data if present (AVCC format for H.264)
    if (meta->parent.type && strcmp(meta->parent.type, "video/avc") == 0 &&
        meta->codec_data.size >= 7 && ((uint8_t*)meta->codec_data.data)[0] == 1) {
        uint8_t *p = (uint8_t*)meta->codec_data.data;
        size_t sz = meta->codec_data.size;
        int numSps = p[5] & 0x1F;
        size_t idx = 6;
        for (int i = 0; i < numSps && idx + 2 <= sz; i++) {
            uint16_t spsLen = (p[idx] << 8) | p[idx + 1];
            idx += 2;
            if (idx + spsLen <= sz) {
                int slot = c->get_free_input_slot();
                if (slot >= 0) {
                    c->in_buf_available[slot] = false;
                    uint8_t *buf = (uint8_t*)c->in_buf_ptrs[slot];
                    buf[0] = 0; buf[1] = 0; buf[2] = 0; buf[3] = 1;
                    memcpy(buf + 4, p + idx, spsLen);
                    uint8_t omx_range[128] = {0};
                    g_omxbuf_ctor_range(omx_range, 0, spsLen + 4);
                    g_node_emptyBuffer(sp_node, c->in_buf_ids[slot], omx_range, 0x80, 0, -1);
                    g_omxbuf_dtor(omx_range);
                    fprintf(stderr, "[droidmedia] Queued codec_data SPS (%u bytes)\n", spsLen);
                }
                idx += spsLen;
            }
        }
        if (idx < sz) {
            int numPps = p[idx++];
            for (int i = 0; i < numPps && idx + 2 <= sz; i++) {
                uint16_t ppsLen = (p[idx] << 8) | p[idx + 1];
                idx += 2;
                if (idx + ppsLen <= sz) {
                    int slot = c->get_free_input_slot();
                    if (slot >= 0) {
                        c->in_buf_available[slot] = false;
                        uint8_t *buf = (uint8_t*)c->in_buf_ptrs[slot];
                        buf[0] = 0; buf[1] = 0; buf[2] = 0; buf[3] = 1;
                        memcpy(buf + 4, p + idx, ppsLen);
                        uint8_t omx_range[128] = {0};
                        g_omxbuf_ctor_range(omx_range, 0, ppsLen + 4);
                        g_node_emptyBuffer(sp_node, c->in_buf_ids[slot], omx_range, 0x80, 0, -1);
                        g_omxbuf_dtor(omx_range);
                        fprintf(stderr, "[droidmedia] Queued codec_data PPS (%u bytes)\n", ppsLen);
                    }
                    idx += ppsLen;
                }
            }
        }
    } else if (meta->parent.type && strcmp(meta->parent.type, "video/hevc") == 0 &&
               meta->codec_data.size >= 23 && ((uint8_t*)meta->codec_data.data)[0] == 1) {
        // HVCC format for HEVC (VPS / SPS / PPS)
        uint8_t *p = (uint8_t*)meta->codec_data.data;
        size_t sz = meta->codec_data.size;
        int numOfArrays = p[22];
        size_t idx = 23;
        for (int a = 0; a < numOfArrays && idx + 3 <= sz; a++) {
            uint8_t nalType = p[idx] & 0x3F;
            uint16_t numNalus = (p[idx + 1] << 8) | p[idx + 2];
            idx += 3;
            for (int n = 0; n < numNalus && idx + 2 <= sz; n++) {
                uint16_t nalLen = (p[idx] << 8) | p[idx + 1];
                idx += 2;
                if (idx + nalLen <= sz) {
                    int slot = c->get_free_input_slot();
                    if (slot >= 0) {
                        c->in_buf_available[slot] = false;
                        uint8_t *buf = (uint8_t*)c->in_buf_ptrs[slot];
                        buf[0] = 0; buf[1] = 0; buf[2] = 0; buf[3] = 1;
                        memcpy(buf + 4, p + idx, nalLen);
                        uint8_t omx_range[128] = {0};
                        g_omxbuf_ctor_range(omx_range, 0, nalLen + 4);
                        g_node_emptyBuffer(sp_node, c->in_buf_ids[slot], omx_range, 0x80, 0, -1);
                        g_omxbuf_dtor(omx_range);
                        fprintf(stderr, "[droidmedia] Queued HEVC NAL type %u (%u bytes)\n", nalType, nalLen);
                    }
                    idx += nalLen;
                }
            }
        }
    }

    fprintf(stderr, "[droidmedia] Hardware decoder initialized successfully!\n");
    return c;
}

DroidMediaCodec *droid_media_codec_create_encoder(DroidMediaCodecEncoderMetaData *meta) {
    fprintf(stderr, "[droidmedia] Encoder requested: not implemented\n");
    return NULL;
}

void droid_media_codec_set_callbacks(DroidMediaCodec *codec, DroidMediaCodecCallbacks *cb, void *data) {
    if (codec && cb) {
        codec->cb = *cb;
        codec->cb_data = data;
    }
}

void droid_media_codec_set_data_callbacks(DroidMediaCodec *codec, DroidMediaCodecDataCallbacks *cb, void *data) {
    if (codec && cb) {
        codec->data_cb = *cb;
        codec->data_cb_data = data;
    }
}

bool droid_media_codec_start(DroidMediaCodec *codec) {
    if (!codec) return false;
    fprintf(stderr, "[droidmedia] Codec started: %s\n", codec->type);
    codec->running = true;
    return true;
}

void droid_media_codec_stop(DroidMediaCodec *codec) {
    if (!codec) return;
    fprintf(stderr, "[droidmedia] Codec stopped: %s\n", codec->type);
    codec->running = false;
    codec->cv_out.notify_all();
}

void droid_media_codec_destroy(DroidMediaCodec *codec) {
    if (!codec) return;
    fprintf(stderr, "[droidmedia] Destroying codec: %s\n", codec->type);
    codec->running = false;
    codec->cv_out.notify_all();

    if (codec->sp_node) {
        // Step 1: Transition Executing -> Idle
        codec->state_idle = false;
        g_node_sendCommand(codec->sp_node, 0, 2); // StateIdle
        for (int w = 0; w < 50 && !codec->state_idle.load(); w++) usleep(10000);
        fprintf(stderr, "[droidmedia] StateIdle confirmed (%d)\n", codec->state_idle.load());

        // Step 2: Transition Idle -> Loaded
        codec->state_loaded = false;
        g_node_sendCommand(codec->sp_node, 0, 1); // StateLoaded

        // Free Port 0
        for (size_t i = 0; i < codec->in_buf_count; i++) {
            if (codec->in_buf_ids[i]) {
                g_node_freeBuffer(codec->sp_node, 0, codec->in_buf_ids[i]);
                codec->in_buf_ids[i] = 0;
            }
            if (codec->in_buf_ptrs[i]) {
                munmap(codec->in_buf_ptrs[i], codec->in_buf_size);
                codec->in_buf_ptrs[i] = nullptr;
            }
            if (codec->in_ash_fds[i] >= 0) {
                close(codec->in_ash_fds[i]);
                codec->in_ash_fds[i] = -1;
            }
        }
        codec->in_buf_count = 0;

        // Free Port 1
        codec->free_output_buffers();

        // Step 3: Wait for StateLoaded
        for (int w = 0; w < 50 && !codec->state_loaded.load(); w++) usleep(10000);
        fprintf(stderr, "[droidmedia] StateLoaded confirmed (%d)\n", codec->state_loaded.load());
    }

    {
        std::lock_guard<std::mutex> lk(g_obs_mutex);
        g_obs_map.erase(codec->obs);
    }

    delete codec;
}

void droid_media_codec_queue(DroidMediaCodec *codec, DroidMediaCodecData *data, DroidMediaBufferCallbacks *cb) {
    if (!codec || !data || !codec->running) {
        if (cb && cb->unref) cb->unref(cb->data);
        return;
    }

    // Wait if port is currently reconfiguring
    for (int w = 0; w < 100 && codec->port_reconfiguring.load() && codec->running.load(); w++) {
        usleep(5000);
    }
    if (!codec->running) {
        if (cb && cb->unref) cb->unref(cb->data);
        return;
    }

    int slot = codec->get_free_input_slot();
    if (slot < 0) {
        fprintf(stderr, "[droidmedia] Warning: no free input buffer slot, dropping frame\n");
        if (cb && cb->unref) cb->unref(cb->data);
        return;
    }

    codec->in_buf_available[slot] = false;
    uint32_t buf_id = codec->in_buf_ids[slot];
    void *buf_ptr = codec->in_buf_ptrs[slot];
    size_t copy_len = data->data.size;
    if (copy_len > codec->in_buf_size) {
        copy_len = codec->in_buf_size;
    }
    memcpy(buf_ptr, data->data.data, copy_len);

    uint32_t flags = 0;
    if (data->sync) flags |= 0x20; // SYNCFRAME
    if (data->codec_config) flags |= 0x80; // CODECCONFIG
    /* GstDroidVDec passes data->ts in microseconds (GST_TIME_AS_USECONDS). */
    int64_t pts_us = data->ts;

    uint8_t omx_range[128] = {0};
    g_omxbuf_ctor_range(omx_range, 0, copy_len);
    g_node_emptyBuffer(codec->sp_node, buf_id, omx_range, flags, pts_us, -1);
    g_omxbuf_dtor(omx_range);
    LOGD("[droidmedia queue] len=%zu, ts=%lld, sync=%d, slot=%d, bufId=%u\n",
         copy_len, (long long)pts_us, data->sync, slot, buf_id);

    if (cb && cb->unref) {
        cb->unref(cb->data);
    }
}

void droid_media_codec_flush(DroidMediaCodec *codec) {
    if (!codec || !codec->sp_node) return;
    g_node_sendCommand(codec->sp_node, 1, 0); // Flush Port 0
    g_node_sendCommand(codec->sp_node, 1, 1); // Flush Port 1
}

void droid_media_codec_drain(DroidMediaCodec *codec) {
    if (!codec || !codec->sp_node) return;
    int slot = codec->get_free_input_slot();
    if (slot >= 0) {
        codec->in_buf_available[slot] = false;
        uint32_t buf_id = codec->in_buf_ids[slot];
        uint8_t omx_range[128] = {0};
        g_omxbuf_ctor_range(omx_range, 0, 0);
        g_node_emptyBuffer(codec->sp_node, buf_id, omx_range, 0x01 /* EOS */, 0, -1);
        g_omxbuf_dtor(omx_range);
    }
}

DroidMediaCodecLoopReturn droid_media_codec_loop(DroidMediaCodec *codec) {
    if (!codec || !codec->running) return DROID_MEDIA_CODEC_LOOP_ERROR;

    if (codec->port_settings_changed.load()) {
        codec->do_port_reconfig();
        return DROID_MEDIA_CODEC_LOOP_OK;
    }

    DecodedFrame frame;
    bool has_frame = false;
    {
        std::unique_lock<std::mutex> lk(codec->mutex);
        if (codec->ready_frames.empty()) {
            if (codec->eos.load()) {
                if (codec->cb.signal_eos) {
                    codec->cb.signal_eos(codec->cb_data);
                }
                return DROID_MEDIA_CODEC_LOOP_EOS;
            }
            codec->cv_out.wait_for(lk, std::chrono::milliseconds(20));
        }

        if (codec->port_settings_changed.load()) {
            lk.unlock();
            codec->do_port_reconfig();
            return DROID_MEDIA_CODEC_LOOP_OK;
        }

        if (!codec->ready_frames.empty()) {
            frame = codec->ready_frames.front();
            codec->ready_frames.pop();
            has_frame = true;
        }
    }

    if (has_frame) {
        void *buf_ptr = nullptr;
        for (size_t i = 0; i < codec->out_buf_count; i++) {
            if (codec->out_buf_ids[i] == frame.buf_id) {
                buf_ptr = codec->out_buf_ptrs[i];
                break;
            }
        }

#ifdef DROIDMEDIA_DUMP_FRAME
        /* Debug aid used while bringing the decoder up: write the first
         * decoded frame as raw I420 so it can be compared against a software
         * decode.  Build with -DDROIDMEDIA_DUMP_FRAME to enable. */
        static bool dumped_frame = false;
        if (buf_ptr && !dumped_frame) {
            dumped_frame = true;
            FILE *f = fopen("/tmp/frame0.yuv", "wb");
            if (f) {
                fwrite((uint8_t *)buf_ptr + frame.offset, 1, frame.length, f);
                fclose(f);
                LOGD("[dmdbg] dumped first decoded frame: %u bytes\n", frame.length);
            }
        }
#endif

        if (buf_ptr && codec->data_cb.data_available) {
            DroidMediaCodecData out_data;
            memset(&out_data, 0, sizeof(out_data));
            out_data.data.data = (uint8_t*)buf_ptr + frame.offset;
            out_data.data.size = frame.length;
            out_data.ts = frame.timestamp_us * 1000; // ns
            out_data.decoding_ts = out_data.ts;
            out_data.sync = (frame.flags & 0x20) != 0;
            out_data.codec_config = false;

            LOGD("[droidmedia loop] Delivering frame to GStreamer: bufId=%u, len=%u, ts=%lld, sync=%d\n",
                 frame.buf_id, frame.length, (long long)frame.timestamp_us, out_data.sync);
            codec->data_cb.data_available(codec->data_cb_data, &out_data);
        }

        if (!codec->port_reconfiguring.load()) {
            uint8_t omx_range[128] = {0};
            g_omxbuf_ctor_range(omx_range, 0, 0);
            g_node_fillBuffer(codec->sp_node, frame.buf_id, omx_range, -1);
            g_omxbuf_dtor(omx_range);
        }
    }

    return DROID_MEDIA_CODEC_LOOP_OK;
}

void droid_media_codec_get_output_info(DroidMediaCodec *codec, DroidMediaCodecMetaData *info, DroidMediaRect *crop) {
    int32_t w = (codec && codec->width > 0) ? codec->width : 1280;
    int32_t h = (codec && codec->height > 0) ? codec->height : 720;
    int32_t stride = (codec && codec->stride > 0) ? codec->stride : w;
    int32_t slice = (codec && codec->slice_height > 0) ? codec->slice_height : h;
    int32_t color = (codec && codec->color_format > 0) ? codec->color_format : 19;

    fprintf(stderr, "[droidmedia] >>> get_output_info: codec=%p (w=%d, h=%d, str=%d, sli=%d, col=0x%x), info=%p, crop=%p\n",
            codec, w, h, stride, slice, color, info, crop);

    if (info) {
        info->width = w;
        info->height = h;
        info->stride = stride;
        info->slice_height = slice;
        info->hal_format = color;
    }
    if (crop) {
        crop->left = 0;
        crop->top = 0;
        crop->right = w;
        crop->bottom = h;
        fprintf(stderr, "[droidmedia] >>> get_output_info crop set: 0,0 - %d,%d\n", crop->right, crop->bottom);
    }
}

bool droid_media_codec_set_video_encoder_bitrate(DroidMediaCodec *codec, int32_t bitrate) {
    return true;
}

/* Stubs for Camera / Recorder / Convert */
int droid_media_camera_get_number_of_cameras(void) { return 0; }
bool droid_media_camera_get_info(DroidMediaCameraInfo *info, int camera_number) { return false; }
bool droid_media_camera_set_torch_mode(bool enabled) { return false; }
DroidMediaCamera *droid_media_camera_connect(int camera_number) { return NULL; }
bool droid_media_camera_reconnect(DroidMediaCamera *camera) { return false; }
void droid_media_camera_disconnect(DroidMediaCamera *camera) {}
bool droid_media_camera_lock(DroidMediaCamera *camera) { return false; }
bool droid_media_camera_unlock(DroidMediaCamera *camera) { return false; }
bool droid_media_camera_start_preview(DroidMediaCamera *camera) { return false; }
void droid_media_camera_stop_preview(DroidMediaCamera *camera) {}
bool droid_media_camera_is_preview_enabled(DroidMediaCamera *camera) { return false; }
bool droid_media_camera_start_recording(DroidMediaCamera *camera) { return false; }
void droid_media_camera_stop_recording(DroidMediaCamera *camera) {}
bool droid_media_camera_is_recording_enabled(DroidMediaCamera *camera) { return false; }
bool droid_media_camera_start_auto_focus(DroidMediaCamera *camera) { return false; }
bool droid_media_camera_cancel_auto_focus(DroidMediaCamera *camera) { return false; }
void droid_media_camera_set_callbacks(DroidMediaCamera *camera, DroidMediaCameraCallbacks *cb, void *data) {}
bool droid_media_camera_send_command(DroidMediaCamera *camera, int32_t cmd, int32_t arg1, int32_t arg2) { return false; }
bool droid_media_camera_store_meta_data_in_buffers(DroidMediaCamera *camera, bool enabled) { return false; }
void droid_media_camera_set_preview_callback_flags(DroidMediaCamera *camera, int preview_callback_flag) {}
bool droid_media_camera_set_parameters(DroidMediaCamera *camera, const char *params) { return false; }
char *droid_media_camera_get_parameters(DroidMediaCamera *camera) { return NULL; }
bool droid_media_camera_take_picture(DroidMediaCamera *camera, int msgType) { return false; }
void droid_media_camera_release_recording_frame(DroidMediaCamera *camera, DroidMediaCameraRecordingData *data) {}
nsecs_t droid_media_camera_recording_frame_get_timestamp(DroidMediaCameraRecordingData *data) { return 0; }
size_t droid_media_camera_recording_frame_get_size(DroidMediaCameraRecordingData *data) { return 0; }
void *droid_media_camera_recording_frame_get_data(DroidMediaCameraRecordingData *data) { return NULL; }
int32_t droid_media_camera_get_video_color_format(DroidMediaCamera *camera) { return 0; }
bool droid_media_camera_enable_face_detection(DroidMediaCamera *camera, DroidMediaCameraFaceDetectionType type, bool enable) { return false; }

DroidMediaBuffer *droid_media_buffer_create(uint32_t w, uint32_t h, uint32_t format) { return NULL; }
void *droid_media_buffer_lock(DroidMediaBuffer *buffer, uint32_t usage) { return NULL; }
bool droid_media_buffer_lock_ycbcr(DroidMediaBuffer *buffer, uint32_t usage, DroidMediaBufferYCbCr *ycbcr) { return false; }
void droid_media_buffer_unlock(DroidMediaBuffer *buffer) {}
void droid_media_buffer_set_user_data(DroidMediaBuffer *buffer, void *user_data) {}
void *droid_media_buffer_get_user_data(DroidMediaBuffer *buffer) { return NULL; }
void droid_media_buffer_get_info(DroidMediaBuffer *buffer, DroidMediaBufferInfo *info) {}
uint32_t droid_media_buffer_get_transform(DroidMediaBuffer *buffer) { return 0; }
uint32_t droid_media_buffer_get_scaling_mode(DroidMediaBuffer *buffer) { return 0; }
int64_t droid_media_buffer_get_timestamp(DroidMediaBuffer *buffer) { return 0; }
uint64_t droid_media_buffer_get_frame_number(DroidMediaBuffer *buffer) { return 0; }
DroidMediaRect droid_media_buffer_get_crop_rect(DroidMediaBuffer *buffer) { DroidMediaRect r = {0,0,0,0}; return r; }
uint32_t droid_media_buffer_get_width(DroidMediaBuffer *buffer) { return 0; }
uint32_t droid_media_buffer_get_height(DroidMediaBuffer *buffer) { return 0; }
const void *droid_media_buffer_get_handle(DroidMediaBuffer *buffer) { return NULL; }
int droid_media_buffer_queue_length(void) { return 0; }
DroidMediaBuffer *droid_media_buffer_queue_acquire_buffer(DroidMediaBufferQueue *queue, DroidMediaBufferCallbacks *cb) { return NULL; }
void droid_media_buffer_queue_set_callbacks(DroidMediaBufferQueue *queue, DroidMediaBufferQueueCallbacks *cb, void *data) {}
bool droid_media_buffer_queue_acquire_and_release(DroidMediaBufferQueue *queue, DroidMediaBufferInfo *info) { return false; }

struct _DroidMediaConvert {
    DroidMediaRect crop;
    int32_t width;
    int32_t height;
};

DroidMediaConvert *droid_media_convert_create(void) {
    fprintf(stderr, "[droidmedia] droid_media_convert_create returning NULL (using gst-droid native I420)\n");
    return NULL;
}

void droid_media_convert_destroy(DroidMediaConvert *convert) {
    if (convert) free(convert);
}

bool droid_media_convert_to_i420(DroidMediaConvert *convert, DroidMediaData *in, void *out) {
    if (!convert || !in || !out) return false;
    if (in->size > 0) {
        memcpy(out, in->data, in->size);
    }
    return true;
}

void droid_media_convert_set_crop_rect(DroidMediaConvert *convert, DroidMediaRect rect, int32_t width, int32_t height) {
    if (!convert) return;
    convert->crop = rect;
    convert->width = width;
    convert->height = height;
}

bool droid_media_convert_is_i420(DroidMediaConvert *convert) {
    return true;
}

DroidMediaRecorder *droid_media_recorder_create(DroidMediaCamera *camera, DroidMediaCodecEncoderMetaData *meta) { return NULL; }
void droid_media_recorder_destroy(DroidMediaRecorder *recorder) {}
bool droid_media_recorder_start(DroidMediaRecorder *recorder) { return false; }
void droid_media_recorder_stop(DroidMediaRecorder *recorder) {}
void droid_media_recorder_set_data_callbacks(DroidMediaRecorder *recorder, DroidMediaCodecDataCallbacks *cb, void *data) {}

} // extern "C"
