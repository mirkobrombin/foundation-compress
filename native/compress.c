/* Decompression of xz, zstd and bzip2 streams through liblzma, libzstd
 * and libbz2.
 *
 * A stream keeps the bytes it made until the caller takes them. Every
 * call returns 0 on success, 1 for an input of the wrong shape, 2 for a
 * damaged stream, 3 when the output would pass the limit, and 4 when
 * the library fails. */

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <bzlib.h>
#include <lzma.h>
#include <zstd.h>

#include "foundation/library.h"

enum {
    COMPRESS_OK = 0,
    COMPRESS_INVALID = 1,
    COMPRESS_CORRUPT = 2,
    COMPRESS_TOO_LARGE = 3,
    COMPRESS_FAILED = 4
};

enum { COMPRESS_XZ = 0, COMPRESS_ZSTD = 1, COMPRESS_BZIP2 = 2 };

typedef struct {
    int format;
    int ended;
    int started;
    lzma_stream xz;
    ZSTD_DStream *zstd;
    bz_stream bzip2;
    uint64_t limit;
    uint64_t made;
    uint8_t *out;
    size_t used;
    size_t room;
} compress_state;

uint8_t *compress_buffer(uint64_t size) {
    return fdn_alloc(size > 0 ? (size_t)size : 1);
}

void compress_release(uint8_t *buffer) {
    fdn_dealloc(buffer);
}

static int compress_bzip2_start(compress_state *state) {
    memset(&state->bzip2, 0, sizeof(state->bzip2));
    return BZ2_bzDecompressInit(&state->bzip2, 0, 0) == BZ_OK;
}

/* Opens a decompressor that fails once it would make more than `limit`
 * bytes, when `limit` is not 0. */
int32_t compress_open(int32_t format, uint64_t limit, uint64_t *handle) {
    compress_state *state;
    int opened = 0;
    *handle = 0;
    if (format < COMPRESS_XZ || format > COMPRESS_BZIP2) {
        return COMPRESS_INVALID;
    }
    state = fdn_alloc(sizeof(*state));
    memset(state, 0, sizeof(*state));
    state->format = format;
    state->limit = limit;
    if (format == COMPRESS_XZ) {
        lzma_stream fresh = LZMA_STREAM_INIT;
        state->xz = fresh;
        /* Streams that follow one another read as one, as xz -d does. */
        opened = lzma_stream_decoder(&state->xz, UINT64_MAX, LZMA_CONCATENATED) == LZMA_OK;
    } else if (format == COMPRESS_ZSTD) {
        state->zstd = ZSTD_createDStream();
        opened = state->zstd != NULL && !ZSTD_isError(ZSTD_initDStream(state->zstd));
    } else {
        opened = compress_bzip2_start(state);
    }
    if (!opened) {
        if (state->zstd != NULL) {
            ZSTD_freeDStream(state->zstd);
        }
        fdn_dealloc(state);
        return COMPRESS_FAILED;
    }
    *handle = (uint64_t)(uintptr_t)state;
    return COMPRESS_OK;
}

void compress_close(uint64_t handle) {
    compress_state *state = (compress_state *)(uintptr_t)handle;
    if (state == NULL) {
        return;
    }
    if (state->format == COMPRESS_XZ) {
        lzma_end(&state->xz);
    } else if (state->format == COMPRESS_ZSTD) {
        ZSTD_freeDStream(state->zstd);
    } else {
        BZ2_bzDecompressEnd(&state->bzip2);
    }
    if (state->out != NULL) {
        fdn_dealloc(state->out);
    }
    fdn_dealloc(state);
}

static int compress_grow(compress_state *state, size_t wanted) {
    uint8_t *bigger;
    size_t room = state->room > 0 ? state->room : 4096;
    if (state->room - state->used >= wanted) {
        return 1;
    }
    while (room - state->used < wanted) {
        if (room > SIZE_MAX / 2) {
            return 0;
        }
        room *= 2;
    }
    bigger = fdn_alloc(room);
    if (state->used > 0) {
        memcpy(bigger, state->out, state->used);
    }
    if (state->out != NULL) {
        fdn_dealloc(state->out);
    }
    state->out = bigger;
    state->room = room;
    return 1;
}

/* Makes room for the next output and says how much may be written
 * there, keeping one byte beyond the limit to notice a stream that
 * passes it. */
static int compress_space(compress_state *state, size_t *space) {
    if (!compress_grow(state, 65536)) {
        return COMPRESS_TOO_LARGE;
    }
    *space = state->room - state->used;
    if (state->limit > 0) {
        const uint64_t left = state->limit - state->made;
        if (*space > left + 1) {
            *space = (size_t)(left + 1);
        }
    }
    return COMPRESS_OK;
}

static int compress_count(compress_state *state, size_t written) {
    state->used += written;
    state->made += written;
    if (state->limit > 0 && state->made > state->limit) {
        return COMPRESS_TOO_LARGE;
    }
    return COMPRESS_OK;
}

static int compress_xz(compress_state *state, const uint8_t **data, size_t *size, int finish) {
    state->xz.next_in = *data;
    state->xz.avail_in = *size;
    for (;;) {
        size_t space;
        int code = compress_space(state, &space);
        lzma_ret ret;
        if (code != COMPRESS_OK) {
            return code;
        }
        state->xz.next_out = state->out + state->used;
        state->xz.avail_out = space;
        ret = lzma_code(&state->xz, finish ? LZMA_FINISH : LZMA_RUN);
        code = compress_count(state, space - state->xz.avail_out);
        *data = state->xz.next_in;
        *size = state->xz.avail_in;
        if (code != COMPRESS_OK) {
            return code;
        }
        if (ret == LZMA_STREAM_END) {
            state->ended = 1;
            return COMPRESS_OK;
        }
        if (ret == LZMA_MEM_ERROR || ret == LZMA_MEMLIMIT_ERROR || ret == LZMA_PROG_ERROR) {
            return COMPRESS_FAILED;
        }
        if (ret == LZMA_BUF_ERROR) {
            return finish ? COMPRESS_CORRUPT : COMPRESS_OK;
        }
        if (ret != LZMA_OK) {
            return COMPRESS_CORRUPT;
        }
        if (state->xz.avail_in == 0 && state->xz.avail_out != 0 && !finish) {
            return COMPRESS_OK;
        }
    }
}

static int compress_zstd(compress_state *state, const uint8_t **data, size_t *size) {
    ZSTD_inBuffer input = {*data, *size, 0};
    size_t hint = 1;
    for (;;) {
        size_t space;
        ZSTD_outBuffer output;
        int code = compress_space(state, &space);
        if (code != COMPRESS_OK) {
            return code;
        }
        output.dst = state->out + state->used;
        output.size = space;
        output.pos = 0;
        hint = ZSTD_decompressStream(state->zstd, &output, &input);
        code = compress_count(state, output.pos);
        *data = (const uint8_t *)input.src + input.pos;
        *size = input.size - input.pos;
        if (code != COMPRESS_OK) {
            return code;
        }
        if (ZSTD_isError(hint)) {
            return COMPRESS_CORRUPT;
        }
        /* A frame ended: what follows is the next frame or nothing. */
        state->ended = hint == 0;
        if (input.pos == input.size && output.pos < output.size) {
            return COMPRESS_OK;
        }
    }
}

static int compress_bzip2(compress_state *state, const uint8_t **data, size_t *size) {
    for (;;) {
        size_t space;
        int ret;
        int code = compress_space(state, &space);
        if (code != COMPRESS_OK) {
            return code;
        }
        state->bzip2.next_in = (char *)*data;
        state->bzip2.avail_in = (unsigned)(*size > UINT32_MAX ? UINT32_MAX : *size);
        state->bzip2.next_out = (char *)(state->out + state->used);
        state->bzip2.avail_out = (unsigned)(space > UINT32_MAX ? UINT32_MAX : space);
        space = state->bzip2.avail_out;
        {
            const size_t offered = state->bzip2.avail_in;
            ret = BZ2_bzDecompress(&state->bzip2);
            *data += offered - state->bzip2.avail_in;
            *size -= offered - state->bzip2.avail_in;
        }
        code = compress_count(state, space - state->bzip2.avail_out);
        if (code != COMPRESS_OK) {
            return code;
        }
        if (ret == BZ_STREAM_END) {
            state->ended = 1;
            if (*size == 0) {
                return COMPRESS_OK;
            }
            /* Go reads bzip2 streams that follow one another as one. */
            BZ2_bzDecompressEnd(&state->bzip2);
            if (!compress_bzip2_start(state)) {
                return COMPRESS_FAILED;
            }
            state->ended = 0;
            continue;
        }
        if (ret == BZ_MEM_ERROR) {
            return COMPRESS_FAILED;
        }
        if (ret != BZ_OK) {
            return COMPRESS_CORRUPT;
        }
        if (*size == 0 && state->bzip2.avail_out != 0) {
            return COMPRESS_OK;
        }
    }
}

/* Gives a stream the next bytes. With `finish` set no more will come,
 * and an xz stream cut short there fails. */
int32_t compress_push(uint64_t handle, const uint8_t *data, uint64_t size, int32_t finish) {
    compress_state *state = (compress_state *)(uintptr_t)handle;
    size_t left = (size_t)size;
    if (state == NULL) {
        return COMPRESS_INVALID;
    }
    if (state->format == COMPRESS_XZ) {
        if (state->ended) {
            return COMPRESS_OK;
        }
        return compress_xz(state, &data, &left, finish != 0);
    }
    if (left == 0) {
        return COMPRESS_OK;
    }
    if (state->format == COMPRESS_ZSTD) {
        return compress_zstd(state, &data, &left);
    }
    return compress_bzip2(state, &data, &left);
}

/* Tells how many bytes wait to be taken. */
uint64_t compress_pending(uint64_t handle) {
    compress_state *state = (compress_state *)(uintptr_t)handle;
    return state == NULL ? 0 : (uint64_t)state->used;
}

/* Tells whether the stream reached its end. */
int32_t compress_ended(uint64_t handle) {
    compress_state *state = (compress_state *)(uintptr_t)handle;
    return state != NULL && state->ended;
}

/* Copies the waiting bytes out and forgets them. */
void compress_take(uint64_t handle, uint8_t *out) {
    compress_state *state = (compress_state *)(uintptr_t)handle;
    if (state == NULL || state->used == 0) {
        return;
    }
    memcpy(out, state->out, state->used);
    state->used = 0;
}
