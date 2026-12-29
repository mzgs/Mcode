#import <Foundation/Foundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <IOSurface/IOSurface.h>

#include "mcode_ios_native.h"

#include <dlfcn.h>
#include <math.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

typedef void *(*ios_fn_mouse_t)(CGPoint *p0, CGPoint *p1, uint32_t target,
                                uint32_t event_type, uint32_t edge, CGSize size);
typedef void *(*ios_fn_btn_t)(uint32_t source, uint32_t op, uint32_t target);
typedef void *(*ios_fn_key_t)(uint32_t key_code, uint32_t op);

enum {
    IOS_INDIGO_TARGET_HARDWARE = 0x32,
    IOS_INDIGO_BTN_HOME = 0,
    IOS_INDIGO_BTN_LOCK = 1,
    IOS_INDIGO_OP_DOWN = 1,
    IOS_INDIGO_OP_UP = 2,
    IOS_NSEVENT_LEFT_DOWN = 1,
    IOS_NSEVENT_LEFT_UP = 2,
    IOS_NSEVENT_LEFT_DRAGGED = 6,
    IOS_HID_LEFT_SHIFT = 0xE1,
    IOS_MAX_DIM_MIN = 320,
    IOS_MAX_DIM_MAX = 1080,
};

typedef struct {
    bool tried;
    bool loaded;
    char dev_dir[1024];
    Class sim_ctx_cls;
    Class hid_cls;
    Protocol *surf_proto;
    Protocol *rend_proto;
    ios_fn_mouse_t fn_mouse;
    ios_fn_btn_t fn_btn;
    ios_fn_key_t fn_key;
} ios_fw_state;

static pthread_mutex_t g_fw_mu = PTHREAD_MUTEX_INITIALIZER;
static ios_fw_state g_fw;

static bool ios_load_frameworks(const char *developer_dir) {
    pthread_mutex_lock(&g_fw_mu);
    if (g_fw.tried) {
        bool ok = g_fw.loaded;
        pthread_mutex_unlock(&g_fw_mu);
        return ok;
    }
    g_fw.tried = true;

    const char *dd = (developer_dir && developer_dir[0]) ? developer_dir : getenv("DEVELOPER_DIR");
    if (!dd || !dd[0]) dd = "/Applications/Xcode.app/Contents/Developer";
    snprintf(g_fw.dev_dir, sizeof g_fw.dev_dir, "%s", dd);

    void *cs = dlopen("/Library/Developer/PrivateFrameworks/CoreSimulator.framework/CoreSimulator",
                      RTLD_NOW | RTLD_GLOBAL);
    if (!cs) {
        char alt[1280];
        snprintf(alt, sizeof alt,
                 "%s/Library/PrivateFrameworks/CoreSimulator.framework/CoreSimulator",
                 g_fw.dev_dir);
        cs = dlopen(alt, RTLD_NOW | RTLD_GLOBAL);
    }
    if (!cs) {
        pthread_mutex_unlock(&g_fw_mu);
        return false;
    }

    char sk_path[1280];
    snprintf(sk_path, sizeof sk_path,
             "%s/Library/PrivateFrameworks/SimulatorKit.framework/SimulatorKit", g_fw.dev_dir);
    void *sk = dlopen(sk_path, RTLD_NOW | RTLD_GLOBAL);

    g_fw.sim_ctx_cls = objc_getClass("SimServiceContext");
    g_fw.surf_proto = objc_getProtocol("SimDisplayIOSurfaceRenderable");
    g_fw.rend_proto = objc_getProtocol("SimDisplayRenderable");

    if (sk) {
        g_fw.hid_cls = objc_getClass("SimulatorKit.SimDeviceLegacyHIDClient");
        if (!g_fw.hid_cls) g_fw.hid_cls = objc_getClass("_TtC12SimulatorKit24SimDeviceLegacyHIDClient");
        g_fw.fn_mouse = (ios_fn_mouse_t)dlsym(sk, "IndigoHIDMessageForMouseNSEvent");
        g_fw.fn_btn = (ios_fn_btn_t)dlsym(sk, "IndigoHIDMessageForButton");
        g_fw.fn_key = (ios_fn_key_t)dlsym(sk, "IndigoHIDMessageForKeyboardArbitrary");
    }

    g_fw.loaded = (g_fw.sim_ctx_cls != Nil && g_fw.surf_proto != NULL);
    bool ok = g_fw.loaded;
    pthread_mutex_unlock(&g_fw_mu);
    return ok;
}

static int ios_clamp_max_dim(int d) {
    if (d <= 0) return 720;
    if (d < IOS_MAX_DIM_MIN) return IOS_MAX_DIM_MIN;
    if (d > IOS_MAX_DIM_MAX) return IOS_MAX_DIM_MAX;
    return d;
}

static uint64_t ios_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static bool ios_convert_surface_bilinear(IOSurfaceRef surf, int max_dim,
                                         unsigned char **io_buf, size_t *io_cap,
                                         int *out_w, int *out_h,
                                         int *out_dev_w, int *out_dev_h) {
    if (!surf) return false;
    OSType fmt = IOSurfaceGetPixelFormat(surf);
    bool is_bgra = (fmt == 0x42475241u /* 'BGRA' */ || fmt == 0x42475258u /* 'BGRX' */);
    bool is_rgba = (fmt == 0x52474241u /* 'RGBA' */ || fmt == 0x52474258u /* 'RGBX' */);
    if ((!is_bgra && !is_rgba) || IOSurfaceGetBytesPerElement(surf) != 4) return false;

    if (IOSurfaceLock(surf, kIOSurfaceLockReadOnly, NULL) != kIOReturnSuccess) return false;

    size_t sw = IOSurfaceGetWidth(surf);
    size_t sh = IOSurfaceGetHeight(surf);
    size_t bpr = IOSurfaceGetBytesPerRow(surf);
    const unsigned char *base = (const unsigned char *)IOSurfaceGetBaseAddress(surf);

    if (!base || sw < 2 || sh < 2 || bpr < sw * 4 || sw > 8192 || sh > 8192) {
        IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);
        return false;
    }

    size_t max_side = sw > sh ? sw : sh;
    int dw = (int)sw;
    int dh = (int)sh;
    if ((int)max_side > max_dim) {
        double scale = (double)max_dim / (double)max_side;
        dw = (int)lround((double)sw * scale);
        dh = (int)lround((double)sh * scale);
        if (dw < 2) dw = 2;
        if (dh < 2) dh = 2;
    }

    size_t need = (size_t)dw * (size_t)dh * 4;
    if (need > *io_cap) {
        unsigned char *nb = (unsigned char *)realloc(*io_buf, need);
        if (!nb) {
            IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);
            return false;
        }
        *io_buf = nb;
        *io_cap = need;
    }

    unsigned char *dst = *io_buf;
    int x0_lut[IOS_MAX_DIM_MAX + 4];
    int x1_lut[IOS_MAX_DIM_MAX + 4];
    unsigned fx_lut[IOS_MAX_DIM_MAX + 4];

    if (dw == (int)sw && dh == (int)sh) {
        for (int y = 0; y < dh; ++y) {
            const unsigned char *src = base + (size_t)y * bpr;
            unsigned char *drow = dst + (size_t)y * (size_t)dw * 4;
            if (is_bgra) {
                for (int x = 0; x < dw; ++x) {
                    drow[0] = src[2];
                    drow[1] = src[1];
                    drow[2] = src[0];
                    drow[3] = 255;
                    src += 4;
                    drow += 4;
                }
            } else {
                for (int x = 0; x < dw; ++x) {
                    drow[0] = src[0];
                    drow[1] = src[1];
                    drow[2] = src[2];
                    drow[3] = 255;
                    src += 4;
                    drow += 4;
                }
            }
        }
    } else {
        double sx_step = (double)sw / (double)dw;
        double sy_step = (double)sh / (double)dh;
        for (int x = 0; x < dw; ++x) {
            double gx = ((double)x + 0.5) * sx_step - 0.5;
            if (gx < 0.0) gx = 0.0;
            if (gx > (double)(sw - 1)) gx = (double)(sw - 1);
            int ix = (int)gx;
            int ix1 = ix + 1 < (int)sw ? ix + 1 : ix;
            x0_lut[x] = ix * 4;
            x1_lut[x] = ix1 * 4;
            fx_lut[x] = (unsigned)((gx - (double)ix) * 256.0 + 0.5);
        }

        const int r_off = is_bgra ? 2 : 0;
        const int g_off = 1;
        const int b_off = is_bgra ? 0 : 2;

        for (int y = 0; y < dh; ++y) {
            double gy = ((double)y + 0.5) * sy_step - 0.5;
            if (gy < 0.0) gy = 0.0;
            if (gy > (double)(sh - 1)) gy = (double)(sh - 1);
            int iy = (int)gy;
            int iy1 = iy + 1 < (int)sh ? iy + 1 : iy;
            unsigned fy = (unsigned)((gy - (double)iy) * 256.0 + 0.5);
            unsigned ify = 256u - fy;

            const unsigned char *row0 = base + (size_t)iy * bpr;
            const unsigned char *row1 = base + (size_t)iy1 * bpr;
            unsigned char *drow = dst + (size_t)y * (size_t)dw * 4;

            for (int x = 0; x < dw; ++x) {
                int o0 = x0_lut[x];
                int o1 = x1_lut[x];
                unsigned fx = fx_lut[x];
                unsigned ifx = 256u - fx;

                unsigned w00 = ifx * ify;
                unsigned w10 = fx * ify;
                unsigned w01 = ifx * fy;
                unsigned w11 = fx * fy;

                const unsigned char *p00 = row0 + o0;
                const unsigned char *p10 = row0 + o1;
                const unsigned char *p01 = row1 + o0;
                const unsigned char *p11 = row1 + o1;

                drow[0] = (unsigned char)((p00[r_off] * w00 + p10[r_off] * w10 +
                                           p01[r_off] * w01 + p11[r_off] * w11 + 32768u) >> 16);
                drow[1] = (unsigned char)((p00[g_off] * w00 + p10[g_off] * w10 +
                                           p01[g_off] * w01 + p11[g_off] * w11 + 32768u) >> 16);
                drow[2] = (unsigned char)((p00[b_off] * w00 + p10[b_off] * w10 +
                                           p01[b_off] * w01 + p11[b_off] * w11 + 32768u) >> 16);
                drow[3] = 255;
                drow += 4;
            }
        }
    }

    IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);
    *out_w = dw;
    *out_h = dh;
    *out_dev_w = (int)sw;
    *out_dev_h = (int)sh;
    return true;
}

static void ios_hid_send_msg(id hid, void *msg) {
    if (!hid || !msg) return;
    ((void (*)(id, SEL, void *, BOOL, id, id))objc_msgSend)(
        hid, sel_registerName("sendWithMessage:freeWhenDone:completionQueue:completion:"),
        msg, YES, nil, nil);
}

/* ARC-managed session keeps locks/queues alive across late CoreSimulator XPC or dispatch_after callbacks. */
@interface McodeIosNativeSession : NSObject {
@public
    pthread_mutex_t _mu;
    bool _stopped;
    bool _paused;
    bool _dirty;
    bool _scheduled;
    int _maxDim;
    uint64_t _lastEmitNs;
    mcode_ios_frame_cb _onFrame;
    void *_user;
    IOSurfaceRef _surface;
    unsigned char *_rgbaBuf;
    size_t _rgbaCap;
    id _displayDesc;
    NSUUID *_cbUUID;
    id _hidClient;
    dispatch_queue_t _convertQueue;
    dispatch_queue_t _hidQueue;
}
- (void)scheduleConvert;
@end

@implementation McodeIosNativeSession

- (instancetype)init {
    self = [super init];
    if (self) {
        pthread_mutex_init(&_mu, NULL);
        _maxDim = 720;
    }
    return self;
}

- (void)dealloc {
    if (_surface) {
        CFRelease(_surface);
        _surface = NULL;
    }
    free(_rgbaBuf);
    _rgbaBuf = NULL;
    pthread_mutex_destroy(&_mu);
}

- (void)runConvert {
    IOSurfaceRef surf = NULL;
    int maxDim = 720;
    mcode_ios_frame_cb cb = NULL;
    void *user = NULL;

    pthread_mutex_lock(&_mu);
    if (_stopped || _paused) {
        _scheduled = false;
        pthread_mutex_unlock(&_mu);
        return;
    }
    _dirty = false;
    if (_surface) surf = (IOSurfaceRef)CFRetain(_surface);
    maxDim = _maxDim;
    cb = _onFrame;
    user = _user;
    pthread_mutex_unlock(&_mu);

    if (surf && cb) {
        int fw = 0, fh = 0, dw = 0, dh = 0;
        if (ios_convert_surface_bilinear(surf, maxDim, &_rgbaBuf, &_rgbaCap,
                                         &fw, &fh, &dw, &dh)) {
            bool okEmit = false;
            pthread_mutex_lock(&_mu);
            okEmit = !_stopped && !_paused && _onFrame == cb;
            _lastEmitNs = ios_now_ns();
            pthread_mutex_unlock(&_mu);
            if (okEmit) {
                cb(_rgbaBuf, fw, fh, dw, dh, user);
            }
        }
    }
    if (surf) CFRelease(surf);

    bool more = false;
    pthread_mutex_lock(&_mu);
    _scheduled = false;
    more = !_stopped && !_paused && _dirty;
    pthread_mutex_unlock(&_mu);
    if (more) [self scheduleConvert];
}

- (void)scheduleConvert {
    pthread_mutex_lock(&_mu);
    if (_stopped || _paused || _scheduled || !_convertQueue) {
        pthread_mutex_unlock(&_mu);
        return;
    }
    _scheduled = true;
    uint64_t now = ios_now_ns();
    uint64_t nextAllowed = _lastEmitNs + 16000000ULL; /* ~60fps cap */
    uint64_t delayNs = (now < nextAllowed) ? (nextAllowed - now) : 0ULL;
    dispatch_queue_t q = _convertQueue;
    pthread_mutex_unlock(&_mu);

    if (delayNs == 0) {
        dispatch_async(q, ^{ [self runConvert]; });
    } else {
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)delayNs), q, ^{
            [self runConvert];
        });
    }
}

@end

static id ios_lookup_sim_device(const char *developer_dir, const char *udid,
                                char *err_out, size_t err_cap) {
    if (err_out && err_cap > 0) err_out[0] = '\0';
    const char *ov = getenv("MCODE_IOS_XCRUN_BIN");
    if (ov && ov[0]) return nil;
    if (!udid || !udid[0]) return nil;
    if (!ios_load_frameworks(developer_dir)) return nil;

    NSError *err = nil;
    NSString *devDirStr = [NSString stringWithUTF8String:g_fw.dev_dir];
    id ctx = ((id (*)(id, SEL, id, NSError **))objc_msgSend)(
        g_fw.sim_ctx_cls, sel_registerName("sharedServiceContextForDeveloperDir:error:"),
        devDirStr, &err);
    if (!ctx) {
        if (err && err_out && err_cap > 0) {
            snprintf(err_out, err_cap, "%s", err.localizedDescription.UTF8String);
        }
        return nil;
    }

    id dset = ((id (*)(id, SEL, NSError **))objc_msgSend)(
        ctx, sel_registerName("defaultDeviceSetWithError:"), &err);
    if (!dset) {
        if (err && err_out && err_cap > 0) {
            snprintf(err_out, err_cap, "%s", err.localizedDescription.UTF8String);
        }
        return nil;
    }

    NSDictionary *byUdid = ((id (*)(id, SEL))objc_msgSend)(
        dset, sel_registerName("devicesByUDID"));
    NSUUID *uuid = [[NSUUID alloc] initWithUUIDString:[NSString stringWithUTF8String:udid]];
    if (!uuid || !byUdid) return nil;
    id dev = byUdid[uuid];
    if (!dev && err_out && err_cap > 0) {
        snprintf(err_out, err_cap, "Simulator device not found.");
    }
    return dev;
}

mcode_ios_native *mcode_ios_native_connect(const char *developer_dir, const char *udid,
                                           int max_dim,
                                           mcode_ios_frame_cb on_frame, void *user) {
    /* Respect unit/UI test mock overrides so tests never touch real CoreSimulator. */
    const char *ov = getenv("MCODE_IOS_XCRUN_BIN");
    if (ov && ov[0]) return NULL;
    if (!udid || !udid[0] || !on_frame) return NULL;
    if (!ios_load_frameworks(developer_dir)) return NULL;

    @autoreleasepool {
        id dev = ios_lookup_sim_device(developer_dir, udid, NULL, 0);
        if (!dev) return NULL;

        id io = ((id (*)(id, SEL))objc_msgSend)(dev, sel_registerName("io"));
        NSArray *ports = io ? ((id (*)(id, SEL))objc_msgSend)(io, sel_registerName("ioPorts")) : nil;
        if (!ports || ports.count == 0) return NULL;

        id displayDesc = nil;
        for (id port in ports) {
            id desc = ((id (*)(id, SEL))objc_msgSend)(port, sel_registerName("descriptor"));
            if (!desc || ![desc conformsToProtocol:g_fw.surf_proto]) continue;
            unsigned short dcls = 999;
            if ([desc respondsToSelector:sel_registerName("state")]) {
                id st = ((id (*)(id, SEL))objc_msgSend)(desc, sel_registerName("state"));
                if (st && [st respondsToSelector:sel_registerName("displayClass")]) {
                    dcls = ((unsigned short (*)(id, SEL))objc_msgSend)(
                        st, sel_registerName("displayClass"));
                }
            }
            if (dcls == 0) {
                displayDesc = desc;
                break;
            }
            if (!displayDesc) displayDesc = desc;
        }
        if (!displayDesc) return NULL;

        id hidClient = nil;
        if (g_fw.hid_cls) {
            NSError *herr = nil;
            hidClient = ((id (*)(id, SEL, id, NSError **))objc_msgSend)(
                [g_fw.hid_cls alloc], sel_registerName("initWithDevice:error:"), dev, &herr);
        }

        McodeIosNativeSession *s = [[McodeIosNativeSession alloc] init];
        if (!s) return NULL;
        s->_maxDim = ios_clamp_max_dim(max_dim);
        s->_onFrame = on_frame;
        s->_user = user;
        s->_displayDesc = displayDesc;
        s->_cbUUID = [NSUUID UUID];
        s->_hidClient = hidClient;
        s->_convertQueue = dispatch_queue_create("com.mcode.ios.capture", DISPATCH_QUEUE_SERIAL);
        s->_hidQueue = dispatch_queue_create("com.mcode.ios.hid", DISPATCH_QUEUE_SERIAL);

        id existingSurf = ((id (*)(id, SEL))objc_msgSend)(
            displayDesc, sel_registerName("framebufferSurface"));
        if (existingSurf) {
            s->_surface = (IOSurfaceRef)CFRetain((__bridge IOSurfaceRef)existingSurf);
            s->_dirty = true;
        }

        __weak McodeIosNativeSession *weakS = s;
        void (^surfCb)(IOSurfaceRef, IOSurfaceRef) = ^(IOSurfaceRef mainSurf, IOSurfaceRef maskedSurf) {
            (void)maskedSurf;
            McodeIosNativeSession *st = weakS;
            if (!st) return;
            pthread_mutex_lock(&st->_mu);
            if (!st->_stopped) {
                if (st->_surface) {
                    CFRelease(st->_surface);
                    st->_surface = NULL;
                }
                if (mainSurf) {
                    st->_surface = (IOSurfaceRef)CFRetain(mainSurf);
                    st->_dirty = true;
                }
            }
            bool want = !st->_stopped && !st->_paused && st->_surface != NULL;
            pthread_mutex_unlock(&st->_mu);
            if (want) [st scheduleConvert];
        };
        ((void (*)(id, SEL, id, id))objc_msgSend)(
            displayDesc, sel_registerName("registerCallbackWithUUID:ioSurfacesChangeCallback:"),
            s->_cbUUID, surfCb);

        if (g_fw.rend_proto && [displayDesc conformsToProtocol:g_fw.rend_proto]) {
            void (^dmgCb)(NSArray *) = ^(NSArray *rects) {
                (void)rects;
                McodeIosNativeSession *st = weakS;
                if (!st) return;
                pthread_mutex_lock(&st->_mu);
                if (!st->_stopped) st->_dirty = true;
                bool want = !st->_stopped && !st->_paused && st->_surface != NULL;
                pthread_mutex_unlock(&st->_mu);
                if (want) [st scheduleConvert];
            };
            ((void (*)(id, SEL, id, id))objc_msgSend)(
                displayDesc, sel_registerName("registerCallbackWithUUID:damageRectanglesCallback:"),
                s->_cbUUID, dmgCb);
        }

        if (s->_surface) {
            [s scheduleConvert];
        }
        return (mcode_ios_native *)CFBridgingRetain(s);
    }
}

void mcode_ios_native_set_max_dim(mcode_ios_native *nat, int max_dim) {
    if (!nat) return;
    McodeIosNativeSession *s = (__bridge McodeIosNativeSession *)nat;
    int clamped = ios_clamp_max_dim(max_dim);
    pthread_mutex_lock(&s->_mu);
    bool changed = (s->_maxDim != clamped);
    s->_maxDim = clamped;
    bool want = changed && s->_surface != NULL && !s->_stopped && !s->_paused;
    if (want) s->_dirty = true;
    pthread_mutex_unlock(&s->_mu);
    if (want) [s scheduleConvert];
}

void mcode_ios_native_set_paused(mcode_ios_native *nat, bool paused) {
    if (!nat) return;
    McodeIosNativeSession *s = (__bridge McodeIosNativeSession *)nat;
    pthread_mutex_lock(&s->_mu);
    bool was = s->_paused;
    s->_paused = paused;
    bool resume = (was && !paused && !s->_stopped && s->_surface != NULL);
    if (resume) s->_dirty = true;
    pthread_mutex_unlock(&s->_mu);
    if (resume) [s scheduleConvert];
}

bool mcode_ios_native_has_hid(const mcode_ios_native *nat) {
    if (!nat) return false;
    McodeIosNativeSession *s = (__bridge McodeIosNativeSession *)nat;
    return s->_hidClient != nil && g_fw.fn_mouse != NULL;
}

void mcode_ios_native_disconnect(mcode_ios_native *nat) {
    if (!nat) return;
    @autoreleasepool {
        McodeIosNativeSession *s = CFBridgingRelease(nat);
        pthread_mutex_lock(&s->_mu);
        s->_stopped = true;
        s->_onFrame = NULL;
        s->_user = NULL;
        pthread_mutex_unlock(&s->_mu);

        if (s->_displayDesc && s->_cbUUID) {
            if (g_fw.rend_proto && [s->_displayDesc conformsToProtocol:g_fw.rend_proto]) {
                ((void (*)(id, SEL, id))objc_msgSend)(
                    s->_displayDesc, sel_registerName("unregisterDamageRectanglesCallbackWithUUID:"),
                    s->_cbUUID);
            }
            ((void (*)(id, SEL, id))objc_msgSend)(
                s->_displayDesc, sel_registerName("unregisterIOSurfacesChangeCallbackWithUUID:"),
                s->_cbUUID);
        }

        /* Guarantee any currently-executing on_frame callback returns before disconnect() returns. */
        if (s->_convertQueue) {
            dispatch_sync(s->_convertQueue, ^{});
        }
        if (s->_hidQueue) {
            dispatch_sync(s->_hidQueue, ^{});
        }
        s->_displayDesc = nil;
        s->_hidClient = nil;
    }
}

void mcode_ios_native_touch(mcode_ios_native *nat, float nx, float ny, int phase) {
    if (!nat || !g_fw.fn_mouse) return;
    McodeIosNativeSession *s = (__bridge McodeIosNativeSession *)nat;
    id hid = s->_hidClient;
    if (!hid) return;
    if (nx < 0.0f) nx = 0.0f;
    if (nx > 1.0f) nx = 1.0f;
    if (ny < 0.0f) ny = 0.0f;
    if (ny > 1.0f) ny = 1.0f;

    uint32_t ev_type = IOS_NSEVENT_LEFT_DRAGGED;
    if (phase == 0) ev_type = IOS_NSEVENT_LEFT_DOWN;
    else if (phase == 2) ev_type = IOS_NSEVENT_LEFT_UP;

    CGPoint pt = { (double)nx, (double)ny };
    CGSize sz = { 1.0, 1.0 };
    void *msg = g_fw.fn_mouse(&pt, NULL, IOS_INDIGO_TARGET_HARDWARE, ev_type, 0, sz);
    if (!msg) return;
    ios_hid_send_msg(hid, msg);
}

void mcode_ios_native_button(mcode_ios_native *nat, int button) {
    if (!nat || !g_fw.fn_btn) return;
    McodeIosNativeSession *s = (__bridge McodeIosNativeSession *)nat;
    id hid = s->_hidClient;
    dispatch_queue_t hq = s->_hidQueue;
    if (!hid || !hq) return;
    uint32_t src = (button == 1) ? IOS_INDIGO_BTN_LOCK : IOS_INDIGO_BTN_HOME;
    void *down = g_fw.fn_btn(src, IOS_INDIGO_OP_DOWN, IOS_INDIGO_TARGET_HARDWARE);
    if (down) ios_hid_send_msg(hid, down);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 45 * NSEC_PER_MSEC), hq, ^{
        void *up = g_fw.fn_btn(src, IOS_INDIGO_OP_UP, IOS_INDIGO_TARGET_HARDWARE);
        if (up) ios_hid_send_msg(hid, up);
    });
}

void mcode_ios_native_key(mcode_ios_native *nat, uint32_t hid_usage, bool shift) {
    if (!nat || !g_fw.fn_key || hid_usage == 0) return;
    McodeIosNativeSession *s = (__bridge McodeIosNativeSession *)nat;
    id hid = s->_hidClient;
    dispatch_queue_t hq = s->_hidQueue;
    if (!hid || !hq) return;
    dispatch_async(hq, ^{
        if (shift) {
            void *sd = g_fw.fn_key(IOS_HID_LEFT_SHIFT, IOS_INDIGO_OP_DOWN);
            if (sd) ios_hid_send_msg(hid, sd);
        }
        void *kd = g_fw.fn_key(hid_usage, IOS_INDIGO_OP_DOWN);
        if (kd) ios_hid_send_msg(hid, kd);
        void *ku = g_fw.fn_key(hid_usage, IOS_INDIGO_OP_UP);
        if (ku) ios_hid_send_msg(hid, ku);
        if (shift) {
            void *su = g_fw.fn_key(IOS_HID_LEFT_SHIFT, IOS_INDIGO_OP_UP);
            if (su) ios_hid_send_msg(hid, su);
        }
    });
}

bool mcode_ios_native_available(const char *developer_dir) {
    const char *ov = getenv("MCODE_IOS_XCRUN_BIN");
    if (ov && ov[0]) return false;
    return ios_load_frameworks(developer_dir);
}

bool mcode_ios_native_app_installed(const char *developer_dir, const char *udid,
                                    const char *bundle_id) {
    if (!bundle_id || !bundle_id[0]) return false;
    @autoreleasepool {
        id dev = ios_lookup_sim_device(developer_dir, udid, NULL, 0);
        if (!dev) return false;
        SEL sel = sel_registerName("propertiesOfApplication:error:");
        if (![dev respondsToSelector:sel]) return false;
        NSError *err = nil;
        NSString *bid = [NSString stringWithUTF8String:bundle_id];
        if (!bid) return false;
        id props = ((id (*)(id, SEL, id, NSError **))objc_msgSend)(dev, sel, bid, &err);
        return props != nil;
    }
}

bool mcode_ios_native_install_app(const char *developer_dir, const char *udid,
                                  const char *app_path, char *err_out, size_t err_cap) {
    if (err_out && err_cap > 0) err_out[0] = '\0';
    if (!app_path || !app_path[0]) return false;
    @autoreleasepool {
        id dev = ios_lookup_sim_device(developer_dir, udid, err_out, err_cap);
        if (!dev) return false;
        SEL sel = sel_registerName("installApplication:withOptions:error:");
        if (![dev respondsToSelector:sel]) return false;
        NSString *pstr = [NSString stringWithUTF8String:app_path];
        if (!pstr) return false;
        NSURL *url = [NSURL fileURLWithPath:pstr];
        NSString *watchDir = [pstr stringByAppendingPathComponent:@"Watch"];
        BOOL hasWatch = NO;
        BOOL watchExists = [[NSFileManager defaultManager] fileExistsAtPath:watchDir
                                                                isDirectory:&hasWatch];
        NSDictionary *opts = (watchExists && hasWatch) ? @{} : @{ @"SkipWatchAppInstall": @YES };
        NSError *err = nil;
        BOOL ok = ((BOOL (*)(id, SEL, id, id, NSError **))objc_msgSend)(dev, sel, url, opts, &err);
        if (!ok && err && err_out && err_cap > 0) {
            snprintf(err_out, err_cap, "%s", err.localizedDescription.UTF8String);
        }
        return ok == YES;
    }
}

bool mcode_ios_native_launch_app(const char *developer_dir, const char *udid,
                                 const char *bundle_id, bool terminate_running,
                                 const char *stdio_path,
                                 int *out_pid, char *err_out, size_t err_cap) {
    if (out_pid) *out_pid = -1;
    if (err_out && err_cap > 0) err_out[0] = '\0';
    if (!bundle_id || !bundle_id[0]) return false;
    @autoreleasepool {
        id dev = ios_lookup_sim_device(developer_dir, udid, err_out, err_cap);
        if (!dev) return false;
        NSString *bid = [NSString stringWithUTF8String:bundle_id];
        if (!bid) return false;
        /* Matches Xcode DVTiPhoneSimulator: atomic terminate + relaunch in one CoreSimulator MIG
         * call, plus optional PTY stdout/stderr path so Swift print() streams into Simulator Logs. */
        NSMutableDictionary *opts = [NSMutableDictionary dictionary];
        if (terminate_running) opts[@"terminate_running_process"] = @YES;
        if (stdio_path && stdio_path[0]) {
            NSString *sp = [NSString stringWithUTF8String:stdio_path];
            if (sp) {
                opts[@"stdout"] = sp;
                opts[@"stderr"] = sp;
            }
        }
        NSError *err = nil;
        SEL pidSel = sel_registerName("launchApplicationWithID:options:pid:error:");
        if ([dev respondsToSelector:pidSel]) {
            pid_t pid = -1;
            BOOL ok = ((BOOL (*)(id, SEL, id, id, pid_t *, NSError **))objc_msgSend)(
                dev, pidSel, bid, opts, &pid, &err);
            if (ok && out_pid) *out_pid = (int)pid;
            if (!ok && err && err_out && err_cap > 0) {
                snprintf(err_out, err_cap, "%s", err.localizedDescription.UTF8String);
            }
            return ok == YES;
        }
        SEL basicSel = sel_registerName("launchApplicationWithID:options:error:");
        if ([dev respondsToSelector:basicSel]) {
            pid_t pid = ((pid_t (*)(id, SEL, id, id, NSError **))objc_msgSend)(
                dev, basicSel, bid, opts, &err);
            if (pid > 0) {
                if (out_pid) *out_pid = (int)pid;
                return true;
            }
            if (err && err_out && err_cap > 0) {
                snprintf(err_out, err_cap, "%s", err.localizedDescription.UTF8String);
            }
        }
        return false;
    }
}
