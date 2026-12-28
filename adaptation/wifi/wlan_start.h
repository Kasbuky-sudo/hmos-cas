/* SPDX-License-Identifier: LicenseRef-MITNC-1.1 */
/* Rights-Reserved: TDM reserved under EU 2019/790 Art. 4(3), subject to LICENSE */
#ifndef WLAN_START_H
#define WLAN_START_H

#include <stddef.h>
#include <sys/types.h>

#define WL_MAX_INPUT_SIZE (64U * 1024U * 1024U)
#define WL_MAX_INPUTS 256U

struct wl_input {
    const char *name;
    size_t size;
    const char *sha256;
};

struct wl_ops {
    int (*open_input)(void *ctx, const char *name);
    ssize_t (*read_input)(void *ctx, int fd, void *data, size_t size);
    void (*close_input)(void *ctx, int fd);
    int (*check_target)(void *ctx);
    /* Atomically claim one attempt, including failed writes. Never release it here. */
    int (*claim_attempt)(void *ctx);
    int (*mark_files_ready)(void *ctx);
    int (*enable)(void *ctx);
};

enum wl_result {
    WL_WRITES_COMPLETE,
    WL_INVALID_PLAN,
    WL_INPUT_REJECTED,
    WL_TARGET_REJECTED,
    WL_ATTEMPT_UNAVAILABLE,
    WL_READY_WRITE_FAILED,
    WL_ENABLE_FAILED,
};

/* Names and digests come from trusted caller configuration. No result implies
 * that the driver has completed startup or that the network is ready. */
enum wl_result wl_start(const struct wl_input *inputs, size_t count,
                         const struct wl_ops *ops, void *ctx);

#endif
