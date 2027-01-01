#ifndef MCODE_ANDROID_GRPC_H
#define MCODE_ANDROID_GRPC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    int port;
    int serial_port; /* e.g. 5554 for emulator-5554 */
    char serial[64];
    char token[256];
    char avd_id[128];
    char avd_name[128];
    int lcd_width;
    int lcd_height;
    int skin_corner_radius;
} mcode_android_grpc_endpoint;

typedef struct {
    unsigned char *rgba; /* caller frees */
    int width;
    int height;
    int rotation;        /* 0=portrait, 1=landscape, 2=rev-portrait, 3=rev-landscape */
    uint32_t seq;
} mcode_android_grpc_frame;

typedef struct mcode_android_grpc_conn mcode_android_grpc_conn;

/* Pick an available ephemeral localhost TCP port (returns 0 on failure). */
int mcode_android_grpc_pick_port(void);

/* Parse a single Android emulator pid_<pid>.ini file. */
bool mcode_android_grpc_parse_ini(const char *text, mcode_android_grpc_endpoint *out);

/* Scan OS avd/running/pid_*.ini directory (or MCODE_ANDROID_GRPC_DIR) for an emulator matching serial. */
bool mcode_android_grpc_find_endpoint(const char *serial, mcode_android_grpc_endpoint *out);

/* Connect a cleartext HTTP/2 (h2c) gRPC connection to 127.0.0.1:port with optional Bearer token. */
mcode_android_grpc_conn *mcode_android_grpc_connect(int port, const char *token, int timeout_ms);

/* Thread-safe abort (shuts down socket to immediately unblock any blocking read/write). */
void mcode_android_grpc_abort(mcode_android_grpc_conn *conn);

/* Close socket and free connection resources. */
void mcode_android_grpc_close(mcode_android_grpc_conn *conn);

/* Query primary display natural dimensions via getDisplayConfigurations. */
bool mcode_android_grpc_get_display_size(mcode_android_grpc_conn *conn, int *out_w, int *out_h);

/* Open a server-streaming streamScreenshot(RGBA8888, req_w, req_h) call on this connection. */
bool mcode_android_grpc_start_screenshot_stream(mcode_android_grpc_conn *conn, int req_w, int req_h);

/* Read next decoded frame from an active screenshot stream.
 * Returns  1 on frame received, 0 on timeout (no new frame yet), -1 on stream end / error. */
int mcode_android_grpc_read_screenshot(mcode_android_grpc_conn *conn, int timeout_ms,
                                       mcode_android_grpc_frame *out_frame);

/* Open a persistent client-streaming streamInputEvent call on this connection. */
bool mcode_android_grpc_start_input_stream(mcode_android_grpc_conn *conn);

/* Send a single-finger TouchEvent on an active streamInputEvent (pressure > 0 down/move, 0 up). */
bool mcode_android_grpc_send_touch(mcode_android_grpc_conn *conn,
                                   int x, int y, int identifier, int pressure);

/* Send a KeyboardEvent with W3C key name (e.g. "GoBack", "GoHome", "AppSwitch", "Power", "Enter"). */
bool mcode_android_grpc_send_key(mcode_android_grpc_conn *conn, const char *key_name);

/* Send a KeyboardEvent with ASCII text string. */
bool mcode_android_grpc_send_text(mcode_android_grpc_conn *conn, const char *ascii_text);

/* Perform unary setPhysicalModel(ROTATION) to rotate the virtual device (degrees: 0, 90, 180, -90). */
bool mcode_android_grpc_set_rotation(int port, const char *token, float z_degrees);

/* Perform unary setVmState(SHUTDOWN) to cleanly shut down an emulator. */
bool mcode_android_grpc_shutdown_vm(int port, const char *token);

/* Perform unary setVmState(TERMINATE) to force-terminate a stalled emulator. */
bool mcode_android_grpc_terminate_vm(int port, const char *token);

/* Protobuf codec helpers (exposed for unit testing) */
bool mcode_android_grpc_decode_image_pb(const unsigned char *pb, size_t len,
                                        mcode_android_grpc_frame *out_frame);

#endif
