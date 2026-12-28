/* SPDX-License-Identifier: LicenseRef-MITNC-1.1 */
/* Rights-Reserved: TDM reserved under EU 2019/790 Art. 4(3), subject to LICENSE */
#include "wlan_start.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

struct fake_io {
    const char *input;
    size_t cursor;
    int target_error, ready_error, enable_error;
    unsigned opens, closes, claims, ready, enables;
};

static int fake_open(void *data, const char *name)
{
    struct fake_io *io = data;
    assert(strcmp(name, "example-input") == 0);
    io->cursor = 0;
    ++io->opens;
    return 1;
}

static ssize_t fake_read(void *data, int fd, void *out, size_t size)
{
    struct fake_io *io = data;
    assert(fd == 1 && size);
    if (!io->input[io->cursor])
        return 0;
    *(char *)out = io->input[io->cursor++];
    return 1;
}

static void fake_close(void *data, int fd)
{
    struct fake_io *io = data;
    assert(fd == 1);
    ++io->closes;
}

static int fake_target(void *data)
{
    return ((struct fake_io *)data)->target_error;
}

static int fake_claim(void *data)
{
    struct fake_io *io = data;
    return io->claims++ ? -1 : 0;
}

static int fake_ready(void *data)
{
    struct fake_io *io = data;
    assert(io->claims && !io->enables);
    ++io->ready;
    return io->ready_error;
}

static int fake_enable(void *data)
{
    struct fake_io *io = data;
    assert(io->ready == 1);
    ++io->enables;
    return io->enable_error;
}

int main(void)
{
    const struct wl_ops ops = {
        .open_input = fake_open, .read_input = fake_read, .close_input = fake_close,
        .check_target = fake_target, .claim_attempt = fake_claim,
        .mark_files_ready = fake_ready, .enable = fake_enable,
    };
    const struct wl_input entry = {
        "example-input", 3,
        "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
    };
    struct fake_io io = {.input = "abc"};
    assert(wl_start(&entry, 1, &ops, &io) == WL_WRITES_COMPLETE);
    assert(wl_start(&entry, 1, &ops, &io) == WL_ATTEMPT_UNAVAILABLE);
    assert(io.ready == 1 && io.enables == 1 && io.opens == io.closes);

    const char *bad_contents[] = {"abd", "ab", "abcd"};
    for (size_t i = 0; i < sizeof(bad_contents) / sizeof(*bad_contents); ++i) {
        io = (struct fake_io){.input = bad_contents[i]};
        assert(wl_start(&entry, 1, &ops, &io) == WL_INPUT_REJECTED);
        assert(io.opens == 1 && io.closes == 1 && !io.claims && !io.ready && !io.enables);
    }

    io = (struct fake_io){.input = "abc", .target_error = 1};
    assert(wl_start(&entry, 1, &ops, &io) == WL_TARGET_REJECTED);
    assert(!io.claims && !io.ready && !io.enables);

    io = (struct fake_io){.input = "abc", .ready_error = 1};
    assert(wl_start(&entry, 1, &ops, &io) == WL_READY_WRITE_FAILED);
    assert(wl_start(&entry, 1, &ops, &io) == WL_ATTEMPT_UNAVAILABLE);
    assert(io.ready == 1 && !io.enables);

    io = (struct fake_io){.input = "abc", .enable_error = 1};
    assert(wl_start(&entry, 1, &ops, &io) == WL_ENABLE_FAILED);
    assert(wl_start(&entry, 1, &ops, &io) == WL_ATTEMPT_UNAVAILABLE);
    assert(io.ready == 1 && io.enables == 1);

    const struct wl_input duplicates[] = {entry, entry};
    struct wl_input invalid = entry;
    invalid.name = "../example-input";
    io = (struct fake_io){0};
    assert(wl_start(duplicates, 2, &ops, &io) == WL_INVALID_PLAN);
    assert(wl_start(&invalid, 1, &ops, &io) == WL_INVALID_PLAN);
    assert(!io.opens && !io.claims);
    puts("wlan startup contract checks complete");
    return 0;
}
