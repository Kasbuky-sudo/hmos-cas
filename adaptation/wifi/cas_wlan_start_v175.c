/* SPDX-License-Identifier: LicenseRef-MITNC-1.1 */
/* Rights-Reserved: TDM reserved under EU 2019/790 Art. 4(3), subject to LICENSE */
#include "wlan_start.h"

#include <openssl/evp.h>
#include <string.h>

static int valid_input(const struct wl_input *input)
{
    static const char names[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_.";
    static const char hex[] = "0123456789abcdef";
    const char *name = input->name;
    return name && *name && strlen(name) <= 127 && strcmp(name, ".") &&
           strcmp(name, "..") && name[strspn(name, names)] == '\0' &&
           input->size <= WL_MAX_INPUT_SIZE && input->sha256 &&
           strlen(input->sha256) == 64 && strspn(input->sha256, hex) == 64;
}

static int verify_input(const struct wl_input *input, const struct wl_ops *ops, void *ctx)
{
    static const char hex[] = "0123456789abcdef";
    unsigned char data[4096], digest[EVP_MAX_MD_SIZE];
    char text[65];
    unsigned int length;
    size_t total = 0;
    int fd = ops->open_input(ctx, input->name);
    if (fd < 0)
        return 0;

    int ok = 0;
    EVP_MD_CTX *hash = EVP_MD_CTX_new();
    if (!hash || EVP_DigestInit_ex(hash, EVP_sha256(), NULL) != 1)
        goto out;
    for (;;) {
        ssize_t n = ops->read_input(ctx, fd, data, sizeof(data));
        if (n < 0 || (size_t)n > sizeof(data) || (size_t)n > input->size - total)
            goto out;
        if (!n)
            break;
        if (EVP_DigestUpdate(hash, data, (size_t)n) != 1)
            goto out;
        total += (size_t)n;
    }
    if (total != input->size || EVP_DigestFinal_ex(hash, digest, &length) != 1 || length != 32)
        goto out;
    for (unsigned int i = 0; i < length; ++i) {
        text[i * 2] = hex[digest[i] >> 4];
        text[i * 2 + 1] = hex[digest[i] & 15];
    }
    text[64] = '\0';
    ok = strcmp(text, input->sha256) == 0;
out:
    EVP_MD_CTX_free(hash);
    ops->close_input(ctx, fd);
    return ok;
}

enum wl_result wl_start(const struct wl_input *inputs, size_t count,
                         const struct wl_ops *ops, void *ctx)
{
    if (!inputs || !count || count > WL_MAX_INPUTS || !ops ||
        !ops->open_input || !ops->read_input || !ops->close_input || !ops->check_target ||
        !ops->claim_attempt || !ops->mark_files_ready || !ops->enable)
        return WL_INVALID_PLAN;
    for (size_t i = 0; i < count; ++i) {
        if (!valid_input(&inputs[i]))
            return WL_INVALID_PLAN;
        for (size_t j = 0; j < i; ++j) {
            if (!strcmp(inputs[i].name, inputs[j].name))
                return WL_INVALID_PLAN;
        }
    }
    for (size_t i = 0; i < count; ++i) {
        if (!verify_input(&inputs[i], ops, ctx))
            return WL_INPUT_REJECTED;
    }
    if (ops->check_target(ctx))
        return WL_TARGET_REJECTED;
    if (ops->claim_attempt(ctx))
        return WL_ATTEMPT_UNAVAILABLE;
    /* A failed write is not proof that the backend had no side effects. */
    if (ops->mark_files_ready(ctx))
        return WL_READY_WRITE_FAILED;
    if (ops->enable(ctx))
        return WL_ENABLE_FAILED;
    return WL_WRITES_COMPLETE;
}
