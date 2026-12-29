#ifndef MCODE_IOS_NATIVE_H
#define MCODE_IOS_NATIVE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct mcode_ios_native mcode_ios_native;

typedef void (*mcode_ios_frame_cb)(const unsigned char *rgba, int w, int h,
                                   int dev_w, int dev_h, void *user);

#ifdef __APPLE__

/* Connects directly to a booted iOS Simulator's CoreSimulator IOSurface framebuffer
 * and SimulatorKit Legacy HID client via dlopen (no link dependency on private frameworks).
 * Returns NULL when unavailable or when MCODE_IOS_XCRUN_BIN is set (test mocks). */
mcode_ios_native *mcode_ios_native_connect(const char *developer_dir, const char *udid,
                                           int max_dim,
                                           mcode_ios_frame_cb on_frame, void *user);
void mcode_ios_native_set_max_dim(mcode_ios_native *nat, int max_dim);
void mcode_ios_native_set_paused(mcode_ios_native *nat, bool paused);
bool mcode_ios_native_has_hid(const mcode_ios_native *nat);
void mcode_ios_native_disconnect(mcode_ios_native *nat);

/* Low-latency (<1ms) HID input injection (normalized 0..1 coords, y=0 top, y=1 bottom). */
void mcode_ios_native_touch(mcode_ios_native *nat, float nx, float ny, int phase); /* 0=down, 1=move, 2=up */
void mcode_ios_native_button(mcode_ios_native *nat, int button); /* 0=home, 1=lock */
void mcode_ios_native_key(mcode_ios_native *nat, uint32_t hid_usage, bool shift);

/* Direct CoreSimulator app lifecycle via SimDevice MIG (matches Xcode DVTiPhoneSimulator).
 * Returns false when CoreSimulator is unavailable or MCODE_IOS_XCRUN_BIN mock override is set. */
bool mcode_ios_native_available(const char *developer_dir);
bool mcode_ios_native_app_installed(const char *developer_dir, const char *udid,
                                    const char *bundle_id);
bool mcode_ios_native_install_app(const char *developer_dir, const char *udid,
                                  const char *app_path, char *err_out, size_t err_cap);
bool mcode_ios_native_launch_app(const char *developer_dir, const char *udid,
                                 const char *bundle_id, bool terminate_running,
                                 const char *stdio_path,
                                 int *out_pid, char *err_out, size_t err_cap);

#else

static inline mcode_ios_native *mcode_ios_native_connect(const char *developer_dir, const char *udid,
                                                         int max_dim,
                                                         mcode_ios_frame_cb on_frame, void *user) {
    (void)developer_dir; (void)udid; (void)max_dim; (void)on_frame; (void)user;
    return NULL;
}
static inline void mcode_ios_native_set_max_dim(mcode_ios_native *nat, int max_dim) {
    (void)nat; (void)max_dim;
}
static inline void mcode_ios_native_set_paused(mcode_ios_native *nat, bool paused) {
    (void)nat; (void)paused;
}
static inline bool mcode_ios_native_has_hid(const mcode_ios_native *nat) {
    (void)nat;
    return false;
}
static inline void mcode_ios_native_disconnect(mcode_ios_native *nat) { (void)nat; }
static inline void mcode_ios_native_touch(mcode_ios_native *nat, float nx, float ny, int phase) {
    (void)nat; (void)nx; (void)ny; (void)phase;
}
static inline void mcode_ios_native_button(mcode_ios_native *nat, int button) {
    (void)nat; (void)button;
}
static inline void mcode_ios_native_key(mcode_ios_native *nat, uint32_t hid_usage, bool shift) {
    (void)nat; (void)hid_usage; (void)shift;
}
static inline bool mcode_ios_native_available(const char *developer_dir) {
    (void)developer_dir;
    return false;
}
static inline bool mcode_ios_native_app_installed(const char *developer_dir, const char *udid,
                                                  const char *bundle_id) {
    (void)developer_dir; (void)udid; (void)bundle_id;
    return false;
}
static inline bool mcode_ios_native_install_app(const char *developer_dir, const char *udid,
                                                const char *app_path, char *err_out, size_t err_cap) {
    (void)developer_dir; (void)udid; (void)app_path;
    if (err_out && err_cap > 0) err_out[0] = '\0';
    return false;
}
static inline bool mcode_ios_native_launch_app(const char *developer_dir, const char *udid,
                                               const char *bundle_id, bool terminate_running,
                                               const char *stdio_path,
                                               int *out_pid, char *err_out, size_t err_cap) {
    (void)developer_dir; (void)udid; (void)bundle_id; (void)terminate_running; (void)stdio_path;
    if (out_pid) *out_pid = -1;
    if (err_out && err_cap > 0) err_out[0] = '\0';
    return false;
}

#endif /* __APPLE__ */

#endif /* MCODE_IOS_NATIVE_H */
