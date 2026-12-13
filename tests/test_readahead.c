/* Host tests for td_readahead: aligned read-ahead window (hits, misses, end-of-image clamp,
 * sequential detection, every invalidation rule, randomized byte-exact comparison against a
 * reference reader), worker urgency/scheduling policy, lazy boot scan policy, trace-save filter,
 * and bounded SD retry policy. */
#include "td_readahead.h"
#include "td_cdframe.h"
#include "td_scsi.h"
#include "td_trace.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const uint8_t *img;
    uint64_t size;
    uint32_t reads;
    uint64_t bytes_read;
    uint32_t fail_on_call;  /* 1-based call to fail, 0 = never */
} mock_medium_t;

static int32_t mock_read(void *ctx, uint64_t byte_off, void *dst, uint32_t size)
{
    mock_medium_t *m = (mock_medium_t *)ctx;
    m->reads++;
    if (m->fail_on_call && m->reads == m->fail_on_call) {
        return -1;
    }
    if (byte_off > m->size || size > m->size - byte_off) {
        return -1;
    }
    memcpy(dst, m->img + byte_off, size);
    m->bytes_read += size;
    return (int32_t)size;
}

static uint32_t prng_next(uint32_t *state)
{
    uint32_t x = *state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

static void fill_pattern(uint8_t *buf, size_t n, uint32_t seed)
{
    for (size_t i = 0; i < n; i++) {
        buf[i] = (uint8_t)((i * 131U + seed * 17U + (i >> 9) * 37U) & 0xFFU);
    }
}

static void test_hits_misses_and_sequential(void)
{
    /* 128 KiB image (64 x 2048-byte blocks), 16 KiB buffer = 2 x 8 KiB slots. */
    const uint32_t img_bytes = 128U * 1024U;
    uint8_t *img = malloc(img_bytes);
    uint8_t *win = malloc(TD_READAHEAD_DEFAULT_BYTES);
    uint8_t out[8192];
    assert(img && win);
    fill_pattern(img, img_bytes, 1U);

    mock_medium_t m = {.img = img, .size = img_bytes};
    td_readahead_t ra;
    td_readahead_init(&ra, win, TD_READAHEAD_DEFAULT_BYTES, 0U, 2048U, img_bytes / 2048U);
    assert(ra.slot_bytes == 8192U);

    /* First read at offset 0: not yet sequential -> bypasses cache (1 medium read of 4 KiB). */
    assert(td_readahead_read(&ra, 0U, 0U, out, 4096U, mock_read, &m) == 4096);
    assert(memcmp(out, img, 4096U) == 0);
    assert(m.reads == 1U && !ra.valid && !ra.sequential);

    /* Second contiguous read at 4096: sequential detected -> aligned slot 0 refill [0, 8192), 1 read. */
    assert(td_readahead_read(&ra, 0U, 4096U, out, 4096U, mock_read, &m) == 4096);
    assert(memcmp(out, img + 4096U, 4096U) == 0);
    assert(m.reads == 2U && ra.valid && ra.sequential && ra.win_off == 0U && ra.win_len == 8192U);
    assert(ra.active_slot == 0U && ra.slots[0].valid && !ra.slots[1].valid);

    /* Next chunk [8192, 12288): refills slot 1 [8192, 16384) while preserving slot 0 [0, 8192). */
    assert(td_readahead_read(&ra, 0U, 8192U, out, 4096U, mock_read, &m) == 4096);
    assert(memcmp(out, img + 8192U, 4096U) == 0);
    assert(m.reads == 3U && ra.active_slot == 1U && ra.slots[0].valid && ra.slots[1].valid);

    /* [12288, 16384) hits slot 1 with zero medium reads. */
    assert(td_readahead_read(&ra, 0U, 12288U, out, 4096U, mock_read, &m) == 4096);
    assert(memcmp(out, img + 12288U, 4096U) == 0);
    assert(m.reads == 3U);

    /* Backward hit into still-resident slot 0 [0, 8192) costs zero medium reads. */
    assert(td_readahead_read(&ra, 0U, 2048U, out, 2048U, mock_read, &m) == 2048);
    assert(memcmp(out, img + 2048U, 2048U) == 0);
    assert(m.reads == 3U && ra.active_slot == 0U);

    /* Re-establish sequential flow from 12288..16384 (hit in slot 1), then stream 64 KiB (16 x 4 KiB)
     * from 16384..81920: 8 refills of 8 KiB slots (2x fewer SD reads than 4 KiB). */
    assert(td_readahead_read(&ra, 0U, 12288U, out, 4096U, mock_read, &m) == 4096);
    assert(m.reads == 3U);
    uint32_t before = m.reads;
    for (uint32_t off = 16384U; off < 81920U; off += 4096U) {
        assert(td_readahead_read(&ra, 0U, off, out, 4096U, mock_read, &m) == 4096);
        assert(memcmp(out, img + off, 4096U) == 0);
    }
    assert(m.reads - before == 8U);

    /* Random jump far away (not in either slot, not contiguous): bypasses without trashing cached slots
     * or paying an 8 KiB read for a 512 B probe, and marks sequential=false. */
    before = m.reads;
    assert(td_readahead_read(&ra, 0U, 102400U, out, 512U, mock_read, &m) == 512);
    assert(memcmp(out, img + 102400U, 512U) == 0);
    assert(m.reads == before + 1U && !ra.sequential && ra.slots[0].valid && ra.slots[1].valid);

    /* 32 KiB buffer = 2 x 16 KiB slots: 64 KiB sequential stream takes 1 bypass + 4 refills = 5 reads. */
    uint8_t *win32 = malloc(TD_READAHEAD_MAX_BYTES);
    assert(win32);
    td_readahead_init(&ra, win32, TD_READAHEAD_MAX_BYTES, 0U, 512U, img_bytes / 512U);
    assert(ra.slot_bytes == 16384U);
    m.reads = 0U;
    assert(td_readahead_read(&ra, 0U, 0U, out, 4096U, mock_read, &m) == 4096);    /* bypass */
    assert(td_readahead_read(&ra, 0U, 4096U, out, 4096U, mock_read, &m) == 4096); /* refill slot 0 [0,16K) */
    for (uint32_t off = 8192U; off < 65536U; off += 4096U) {
        assert(td_readahead_read(&ra, 0U, off, out, 4096U, mock_read, &m) == 4096);
        assert(memcmp(out, img + off, 4096U) == 0);
    }
    assert(m.reads == 5U);

    /* Minimum 1024-byte buffer (2 x 512 B slots) works; 512-byte buffer safely falls back to bypass. */
    uint8_t win1k[1024];
    td_readahead_init(&ra, win1k, sizeof(win1k), 0U, 512U, img_bytes / 512U);
    m.reads = 0U;
    assert(td_readahead_read(&ra, 0U, 0U, out, 512U, mock_read, &m) == 512);
    assert(td_readahead_read(&ra, 0U, 512U, out, 512U, mock_read, &m) == 512);
    assert(ra.valid && ra.slot_bytes == 512U && ra.win_off == 512U && ra.win_len == 512U);
    assert(td_readahead_read(&ra, 0U, 512U, out, 512U, mock_read, &m) == 512);
    assert(m.reads == 2U);

    td_readahead_init(&ra, win1k, 512U, 0U, 512U, img_bytes / 512U);
    m.reads = 0U;
    assert(td_readahead_read(&ra, 0U, 0U, out, 512U, mock_read, &m) == 512);
    assert(td_readahead_read(&ra, 0U, 512U, out, 512U, mock_read, &m) == 512);
    assert(m.reads == 2U && !ra.valid);

    /* Disabled mode (buf == NULL): always bypasses cleanly. */
    td_readahead_init(&ra, NULL, 0U, 0U, 512U, img_bytes / 512U);
    m.reads = 0U;
    assert(td_readahead_read(&ra, 0U, 0U, out, 4096U, mock_read, &m) == 4096);
    assert(td_readahead_read(&ra, 0U, 4096U, out, 4096U, mock_read, &m) == 4096);
    assert(m.reads == 2U && !ra.valid);

    free(win32);
    free(win);
    free(img);
    puts("PASS readahead hits/misses/sequential: 2x8K/2x16K/2x512B slots, random bypass, disabled fallback");
}

static void test_prefetch_and_peek(void)
{
    /* 38 KiB image (non-slot-multiple) with 16 KiB buffer = 2 x 8 KiB slots. */
    const uint32_t img_bytes = 38U * 1024U;
    uint8_t *img = malloc(img_bytes);
    uint8_t *win = malloc(TD_READAHEAD_DEFAULT_BYTES);
    uint8_t out[4096];
    assert(img && win);
    fill_pattern(img, img_bytes, 23U);

    mock_medium_t m = {.img = img, .size = img_bytes};
    td_readahead_t ra;
    td_readahead_init(&ra, win, TD_READAHEAD_DEFAULT_BYTES, 0U, 2048U, img_bytes / 2048U);

    uint64_t pf_off = 0;
    uint32_t pf_len = 0;
    uint8_t *pf_buf = NULL;
    uint8_t pf_idx = 0xFFU;

    /* Before sequential mode is active, no prefetch is planned and peek returns NULL. */
    assert(!td_readahead_prefetch_plan(&ra, 0U, &pf_off, &pf_len, &pf_buf, &pf_idx));
    assert(td_readahead_peek(&ra, 0U, 0U, 2048U) == NULL);

    /* Prime sequential mode: [0, 2048) bypasses, [2048, 4096) refills slot 0 [0, 8192). */
    assert(td_readahead_read(&ra, 0U, 0U, out, 2048U, mock_read, &m) == 2048);
    assert(!td_readahead_prefetch_plan(&ra, 0U, &pf_off, &pf_len, &pf_buf, &pf_idx));
    assert(td_readahead_read(&ra, 0U, 2048U, out, 2048U, mock_read, &m) == 2048);
    assert(memcmp(out, img + 2048U, 2048U) == 0);
    assert(ra.active_slot == 0U && ra.slots[0].valid && ra.slots[0].off == 0U && ra.slots[0].len == 8192U);

    /* Peek inside slot 0 returns a direct zero-copy pointer into win; crossing boundary returns NULL. */
    const uint8_t *p = td_readahead_peek(&ra, 0U, 4096U, 2048U);
    assert(p == win + 4096U && memcmp(p, img + 4096U, 2048U) == 0);
    assert(td_readahead_peek(&ra, 0U, 6144U, 4096U) == NULL);
    assert(td_readahead_peek(&ra, 1U, 4096U, 2048U) == NULL);
    assert(td_readahead_peek(&ra, 0U, 4096U, 0U) == NULL);

    /* Prefetch plan targets slot 1 [8192, 16384) at win + 8192. */
    assert(!td_readahead_prefetch_plan(&ra, 1U, &pf_off, &pf_len, &pf_buf, &pf_idx));
    assert(td_readahead_prefetch_plan(&ra, 0U, &pf_off, &pf_len, &pf_buf, &pf_idx));
    assert(pf_off == 8192U && pf_len == 8192U && pf_buf == win + 8192U && pf_idx == 1U);

    /* Abort on slot 1 keeps slot 0 valid and still allows retrying the prefetch plan. */
    td_readahead_prefetch_abort(&ra, pf_idx);
    assert(ra.slots[0].valid && !ra.slots[1].valid);
    assert(td_readahead_prefetch_plan(&ra, 0U, &pf_off, &pf_len, &pf_buf, &pf_idx));

    /* Execute and commit prefetch into slot 1; plan now returns false (next slot already resident). */
    assert(mock_read(&m, pf_off, pf_buf, pf_len) == (int32_t)pf_len);
    td_readahead_prefetch_commit(&ra, pf_idx, pf_off, pf_len);
    assert(ra.active_slot == 0U && ra.slots[1].valid && ra.slots[1].off == 8192U && ra.slots[1].len == 8192U);
    assert(!td_readahead_prefetch_plan(&ra, 0U, &pf_off, &pf_len, &pf_buf, &pf_idx));

    /* Peek works on BOTH slots concurrently without copying. */
    p = td_readahead_peek(&ra, 0U, 10240U, 2048U);
    assert(p == win + 8192U + 2048U && memcmp(p, img + 10240U, 2048U) == 0);
    p = td_readahead_peek(&ra, 0U, 0U, 2048U);
    assert(p == win && memcmp(p, img, 2048U) == 0);

    /* Stream through the rest of the 38 KiB image using prefetch-ahead: zero foreground misses! */
    uint32_t fg_reads_before = m.reads;
    for (uint32_t off = 4096U; off < img_bytes; off += 2048U) {
        uint32_t before_read = m.reads;
        assert(td_readahead_read(&ra, 0U, off, out, 2048U, mock_read, &m) == 2048);
        assert(memcmp(out, img + off, 2048U) == 0);
        assert(m.reads == before_read);  /* every foreground read was a pure hit */
        if (td_readahead_prefetch_plan(&ra, 0U, &pf_off, &pf_len, &pf_buf, &pf_idx)) {
            assert(pf_off + pf_len <= img_bytes);
            assert(pf_buf == win + (size_t)pf_idx * ra.slot_bytes);
            td_readahead_prefetch_abort(&ra, pf_idx);
            assert(mock_read(&m, pf_off, pf_buf, pf_len) == (int32_t)pf_len);
            td_readahead_prefetch_commit(&ra, pf_idx, pf_off, pf_len);
        }
    }
    /* Prefetches filled [16K,24K), [24K,32K), and clamped tail [32K,38K) = 3 background reads. */
    assert(m.reads - fg_reads_before == 3U);
    /* At the final slot [32K, 38K), no further prefetch is planned past EOF. */
    assert(ra.win_off == 32768U && ra.win_len == 6144U);
    assert(!td_readahead_prefetch_plan(&ra, 0U, &pf_off, &pf_len, &pf_buf, &pf_idx));

    /* Abort the active slot: summary falls back to the other valid slot. */
    uint8_t cur = ra.active_slot;
    uint8_t other = (uint8_t)(cur ^ 1U);
    td_readahead_prefetch_abort(&ra, cur);
    assert(!ra.slots[cur].valid && ra.slots[other].valid && ra.valid && ra.win_off == ra.slots[other].off);
    td_readahead_prefetch_abort(&ra, other);
    assert(!ra.valid);

    free(win);
    free(img);
    puts("PASS readahead prefetch & peek: zero-miss double-buffered stream, EOF clamp, abort, zero-copy peek");
}

static void test_end_of_image_clamp_and_spanning(void)
{
    /* Non-slot-multiple image: 38 KiB (76 x 512 B sectors) with 16 KiB buffer (2 x 8 KiB slots) -> tail is 6 KiB. */
    const uint32_t img_bytes = 38U * 1024U;
    uint8_t *img = malloc(img_bytes);
    uint8_t *win = malloc(TD_READAHEAD_DEFAULT_BYTES);
    uint8_t out[8192];
    assert(img && win);
    fill_pattern(img, img_bytes, 7U);

    mock_medium_t m = {.img = img, .size = img_bytes};
    td_readahead_t ra;
    td_readahead_init(&ra, win, TD_READAHEAD_DEFAULT_BYTES, 0U, 512U, img_bytes / 512U);

    /* Read sequentially up to and including the tail slot [32 KiB, 38 KiB). */
    for (uint32_t off = 0U; off < img_bytes; off += 2048U) {
        uint32_t chunk = (img_bytes - off) < 2048U ? (img_bytes - off) : 2048U;
        assert(td_readahead_read(&ra, 0U, off, out, chunk, mock_read, &m) == (int32_t)chunk);
        assert(memcmp(out, img + off, chunk) == 0);
    }
    /* Active slot must clamp exactly to 6 KiB at offset 32 KiB, never reading past image_bytes. */
    assert(ra.valid && ra.win_off == 32768U && ra.win_len == 6144U);

    /* Request spanning the boundary between slot [0,8K) and slot [8K,16K). */
    td_readahead_invalidate(&ra);
    assert(td_readahead_read(&ra, 0U, 4096U, out, 2048U, mock_read, &m) == 2048); /* prime last_end=6144 */
    assert(td_readahead_read(&ra, 0U, 6144U, out, 4096U, mock_read, &m) == 4096); /* spans 6144..8192 and 8192..10240 */
    assert(memcmp(out, img + 6144U, 4096U) == 0);
    assert(ra.valid && ra.win_off == 8192U && ra.win_len == 8192U);
    assert(ra.slots[0].valid && ra.slots[1].valid);
    assert(td_readahead_peek(&ra, 0U, 0U, 8192U) != NULL);
    assert(td_readahead_peek(&ra, 0U, 8192U, 8192U) != NULL);

    /* Out-of-bounds read fails cleanly and never returns data past image_bytes. */
    assert(td_readahead_read(&ra, 0U, img_bytes - 512U, out, 1024U, mock_read, &m) == -1);
    assert(!ra.valid);

    free(win);
    free(img);
    puts("PASS readahead end-of-image: tail clamp at image_bytes, slot-spanning read, OOB refusal");
}

static void test_invalidation_rules(void)
{
    const uint32_t img_bytes = 64U * 1024U;
    uint8_t *img = malloc(img_bytes);
    uint8_t *win = malloc(TD_READAHEAD_DEFAULT_BYTES);
    uint8_t out[8192];
    assert(img && win);
    fill_pattern(img, img_bytes, 13U);

    mock_medium_t m = {.img = img, .size = img_bytes};
    td_readahead_t ra;
    td_readahead_init(&ra, win, TD_READAHEAD_DEFAULT_BYTES, 0U, 512U, img_bytes / 512U);

    /* Helper to populate both slots: [0, 8K) and [8K, 16K). */
    #define POPULATE() do { \
        assert(td_readahead_read(&ra, 0U, 0U, out, 4096U, mock_read, &m) == 4096); \
        assert(td_readahead_read(&ra, 0U, 4096U, out, 4096U, mock_read, &m) == 4096); \
        assert(td_readahead_read(&ra, 0U, 8192U, out, 4096U, mock_read, &m) == 4096); \
        assert(ra.valid && ra.slots[0].valid && ra.slots[1].valid); \
    } while (0)

    /* 1. Write to a DIFFERENT LUN does NOT invalidate LUN 0. */
    POPULATE();
    td_readahead_on_write(&ra, 1U);
    assert(ra.valid && ra.slots[0].valid && ra.slots[1].valid);

    /* 2. Write to SAME LUN invalidates both slots immediately; updated backing byte is observed. */
    img[8192] ^= 0xFFU;
    td_readahead_on_write(&ra, 0U);
    assert(!ra.valid && !ra.slots[0].valid && !ra.slots[1].valid && !ra.have_last && !ra.sequential);
    assert(td_readahead_peek(&ra, 0U, 8192U, 512U) == NULL);
    assert(td_readahead_read(&ra, 0U, 8192U, out, 512U, mock_read, &m) == 512);
    assert(out[0] == img[8192]);

    /* 3. Eject on DIFFERENT LUN does not invalidate; eject on SAME LUN invalidates. */
    POPULATE();
    td_readahead_on_eject(&ra, 2U);
    assert(ra.valid);
    td_readahead_on_eject(&ra, 0U);
    assert(!ra.valid && !ra.slots[0].valid && !ra.slots[1].valid && !ra.have_last);

    /* 4. LUN mismatch during plan/read invalidates and bypasses. */
    POPULATE();
    td_ra_step_t st = td_readahead_plan(&ra, 1U, 0U, 512U);
    assert(st.action == TD_RA_BYPASS && !ra.valid && !ra.slots[0].valid && !ra.slots[1].valid);

    /* 5. Mount change / size change via td_readahead_set_media invalidates unconditionally. */
    POPULATE();
    td_readahead_set_media(&ra, 0U, 2048U, 16U);  /* size changed to 32 KiB, block size 2048 */
    assert(!ra.valid && ra.block_size == 2048U && ra.block_count == 16U && ra.image_bytes == 32768U);

    /* 6. Medium I/O error during refill leaves both slots invalid (never exposes partial/stale bytes). */
    td_readahead_set_media(&ra, 0U, 512U, img_bytes / 512U);
    POPULATE();
    m.reads = 0U;
    m.fail_on_call = 1U;
    /* Advance to [16K, 24K) sequentially -> triggers refill -> fails -> invalid. */
    assert(td_readahead_read(&ra, 0U, 12288U, out, 4096U, mock_read, &m) == 4096); /* hit [12K, 16K) */
    assert(td_readahead_read(&ra, 0U, 16384U, out, 4096U, mock_read, &m) == -1);   /* refill fails */
    assert(!ra.valid && !ra.slots[0].valid && !ra.slots[1].valid && !ra.have_last);
    m.fail_on_call = 0U;

    #undef POPULATE
    free(win);
    free(img);
    puts("PASS readahead invalidation: write, eject, LUN change, mount/size change, I/O error");
}

static void test_randomized_reference_comparison(void)
{
    /* Compare td_readahead_read + prefetch + peek byte-for-byte against a direct reference reader
     * across 3000 mixed sequential, strided, random, spanning, prefetch, write, and eject operations
     * on 16K (2x8K) and 32K (2x16K) buffers. */
    const uint32_t img_bytes = 99U * 512U;  /* deliberately non-slot-multiple: 50688 bytes */
    uint8_t *img = malloc(img_bytes);
    uint8_t *win = malloc(TD_READAHEAD_MAX_BYTES);
    uint8_t got[8192], ref[8192];
    assert(img && win);
    fill_pattern(img, img_bytes, 42U);

    uint32_t rng = 0xC0FFEE11U;
    uint32_t prefetches_committed = 0U;
    uint32_t prefetches_aborted = 0U;
    uint32_t peek_hits = 0U;
    const uint32_t win_sizes[2] = {TD_READAHEAD_DEFAULT_BYTES, TD_READAHEAD_MAX_BYTES};
    for (unsigned w = 0; w < 2U; w++) {
        mock_medium_t m = {.img = img, .size = img_bytes};
        td_readahead_t ra;
        td_readahead_init(&ra, win, win_sizes[w], 0U, 512U, img_bytes / 512U);
        uint32_t cur_off = 0U;
        for (unsigned iter = 0; iter < 1500U; iter++) {
            uint32_t r = prng_next(&rng);
            unsigned mode = r % 12U;
            if (mode == 0U) {
                /* Mutate image and notify write invalidation. */
                uint32_t sec = (r >> 8) % (img_bytes / 512U);
                uint32_t off = sec * 512U;
                img[off] ^= (uint8_t)(iter + 1U);
                img[off + 511U] ^= (uint8_t)(iter * 3U + 7U);
                td_readahead_on_write(&ra, 0U);
                continue;
            }
            if (mode == 1U) {
                td_readahead_on_eject(&ra, 0U);
                continue;
            }
            if (mode == 2U || mode == 3U) {
                /* Attempt an async prefetch (commit or simulate failure/abort). */
                uint64_t pf_off = 0;
                uint32_t pf_len = 0;
                uint8_t *pf_buf = NULL;
                uint8_t pf_idx = 0;
                if (td_readahead_prefetch_plan(&ra, 0U, &pf_off, &pf_len, &pf_buf, &pf_idx)) {
                    assert(pf_off + pf_len <= img_bytes);
                    assert(pf_buf == win + (size_t)pf_idx * ra.slot_bytes);
                    td_readahead_prefetch_abort(&ra, pf_idx);
                    if (mode == 2U) {
                        assert(mock_read(&m, pf_off, pf_buf, pf_len) == (int32_t)pf_len);
                        td_readahead_prefetch_commit(&ra, pf_idx, pf_off, pf_len);
                        prefetches_committed++;
                    } else {
                        /* Simulate a failed background prefetch: buffer scrambled, slot stays invalid. */
                        memset(pf_buf, 0xA5, pf_len);
                        prefetches_aborted++;
                    }
                }
                continue;
            }
            uint32_t max_secs = 16U;
            uint32_t secs = 1U + ((r >> 4) % max_secs);
            uint32_t len = secs * 512U;
            uint32_t off;
            if (mode <= 8U && cur_off < img_bytes) {
                /* Sequential continuation. */
                off = cur_off;
            } else {
                off = ((r >> 12) % (img_bytes / 512U)) * 512U;
            }
            if (off >= img_bytes) { off = 0U; }
            if (len > img_bytes - off) { len = img_bytes - off; }
            assert(len > 0U && len <= sizeof(got));

            /* Verify peek before the read whenever the slice is already resident. */
            const uint8_t *pk = td_readahead_peek(&ra, 0U, off, len);
            if (pk) {
                assert(memcmp(pk, img + off, len) == 0);
                peek_hits++;
            }

            int32_t rc = td_readahead_read(&ra, 0U, off, got, len, mock_read, &m);
            assert(rc == (int32_t)len);
            memcpy(ref, img + off, len);
            assert(memcmp(got, ref, len) == 0);

            /* Verify invariants: slots never duplicate the same offset when both valid. */
            if (ra.slots[0].valid && ra.slots[1].valid) {
                assert(ra.slots[0].off != ra.slots[1].off);
            }
            cur_off = off + len;
            if (cur_off >= img_bytes) { cur_off = 0U; }
        }
    }
    assert(prefetches_committed > 0U && prefetches_aborted > 0U && peek_hits > 0U);
    free(win);
    free(img);
    printf("PASS readahead randomized: 3000 ops byte-exact vs reference "
           "(prefetches=%u, aborts=%u, peek_hits=%u)\n",
           prefetches_committed, prefetches_aborted, peek_hits);
}

static void test_worker_policy_and_lazy_scan(void)
{
    /* Every job is classified in the table: urgency, card file system use, file system writes (one row per job;
     * the expected rows are written out here independently of the table in td_readahead.c). */
    static const struct { td_worker_job_t job; td_job_urgency_t urgency; bool card_fs, writes_fs; } rows[] = {
        {TD_WJOB_SCAN, TD_JOB_BACKGROUND, true, false},     {TD_WJOB_VERIFY, TD_JOB_BACKGROUND, true, false},
        {TD_WJOB_INSPECT, TD_JOB_BACKGROUND, true, false},  {TD_WJOB_ACTIVATE, TD_JOB_URGENT, true, false},
        {TD_WJOB_MOUNT, TD_JOB_URGENT, true, false},        {TD_WJOB_UMOUNT, TD_JOB_URGENT, false, false},
        {TD_WJOB_IMAGES, TD_JOB_BACKGROUND, true, false},   {TD_WJOB_BOOT_CLEAR, TD_JOB_URGENT, false, false},
        {TD_WJOB_BOOT_RELEASE, TD_JOB_URGENT, false, false}, {TD_WJOB_TOOLS, TD_JOB_URGENT, false, false},
        {TD_WJOB_ANSWERS, TD_JOB_BACKGROUND, true, false},  {TD_WJOB_ANSWER_SHOW, TD_JOB_BACKGROUND, true, false},
        {TD_WJOB_ANSWER_SET, TD_JOB_URGENT, true, false},   {TD_WJOB_ANSWER_APPLY, TD_JOB_URGENT, true, false},
        {TD_WJOB_SCRIPTS, TD_JOB_BACKGROUND, true, false},  {TD_WJOB_SCRIPT_READ, TD_JOB_URGENT, true, false},
        {TD_WJOB_SEED, TD_JOB_URGENT, true, true},          {TD_WJOB_FM, TD_JOB_BACKGROUND, true, true},
        {TD_WJOB_FM_SETTLE, TD_JOB_BACKGROUND, true, true}, {TD_WJOB_READER_ON, TD_JOB_URGENT, false, false},
        {TD_WJOB_READER_OFF, TD_JOB_URGENT, false, false},
    };
    unsigned covered = 0;
    for (unsigned i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        assert(td_worker_job_urgency(rows[i].job) == rows[i].urgency);
        assert(td_worker_job_uses_card_fs(rows[i].job) == rows[i].card_fs);
        assert(td_worker_job_writes_fs(rows[i].job) == rows[i].writes_fs);
        covered |= 1U << rows[i].job;
    }
    assert(TD_WJOB_COUNT < 32 && covered == (1U << TD_WJOB_COUNT) - 1U);  /* every job has exactly its row here */
    /* Out of range: urgent, treated as using the card file system, never writing it. */
    assert(td_worker_job_urgency(TD_WJOB_COUNT) == TD_JOB_URGENT);
    assert(td_worker_job_uses_card_fs(TD_WJOB_COUNT) && !td_worker_job_writes_fs(TD_WJOB_COUNT));
    assert(td_worker_job_uses_card_fs((td_worker_job_t)200) && !td_worker_job_writes_fs((td_worker_job_t)200));

    /* Urgent job always runs immediately, even mid-stream. */
    assert(td_worker_job_ready(TD_JOB_URGENT, true, 1000U, 1000U, 1000U, 200U, 2000U));
    assert(td_worker_job_wait_ms(TD_JOB_URGENT, true, 1000U, 1000U, 1000U, 200U, 2000U) == 0U);

    /* Background job with no prior I/O runs immediately. */
    assert(td_worker_job_ready(TD_JOB_BACKGROUND, false, 0U, 500U, 500U, 200U, 2000U));

    /* Background job while streaming was active < 200 ms ago waits for the quiet window. */
    assert(!td_worker_job_ready(TD_JOB_BACKGROUND, true, 1000U, 1000U, 1050U, 200U, 2000U));
    assert(td_worker_job_wait_ms(TD_JOB_BACKGROUND, true, 1000U, 1000U, 1050U, 200U, 2000U) == 150U);
    assert(!td_worker_job_ready(TD_JOB_BACKGROUND, true, 1000U, 1000U, 1199U, 200U, 2000U));
    assert(td_worker_job_wait_ms(TD_JOB_BACKGROUND, true, 1000U, 1000U, 1199U, 200U, 2000U) == 1U);
    assert(td_worker_job_ready(TD_JOB_BACKGROUND, true, 1000U, 1000U, 1200U, 200U, 2000U));
    assert(td_worker_job_wait_ms(TD_JOB_BACKGROUND, true, 1000U, 1000U, 1200U, 200U, 2000U) == 0U);

    /* Bounded deferral: continuous I/O cannot starve a background job beyond max_defer_ms (2000 ms). */
    assert(!td_worker_job_ready(TD_JOB_BACKGROUND, true, 2950U, 1000U, 2990U, 200U, 2000U));
    assert(td_worker_job_wait_ms(TD_JOB_BACKGROUND, true, 2950U, 1000U, 2990U, 200U, 2000U) == 10U);
    assert(td_worker_job_ready(TD_JOB_BACKGROUND, true, 2995U, 1000U, 3000U, 200U, 2000U));

    /* Wrap-around across UINT32_MAX ms boundary. */
    uint32_t t0 = UINT32_MAX - 50U;
    assert(!td_worker_job_ready(TD_JOB_BACKGROUND, true, t0, t0, t0 + 100U, 200U, 2000U));
    assert(td_worker_job_ready(TD_JOB_BACKGROUND, true, t0, t0, t0 + 200U, 200U, 2000U));

    /* Lazy boot scan: waits 3 s after boot/last I/O, never while mounted or busy or already done. */
    assert(!td_worker_lazy_scan_due(false, true,  false, false, 100U, 0U, 10000U, 3000U));  /* mounted */
    assert(!td_worker_lazy_scan_due(true,  false, false, false, 100U, 0U, 10000U, 3000U));  /* already done */
    assert(!td_worker_lazy_scan_due(false, false, true,  false, 100U, 0U, 10000U, 3000U));  /* busy */
    assert(!td_worker_lazy_scan_due(false, false, false, false, 100U, 0U, 3099U,  3000U));  /* < 3 s */
    assert( td_worker_lazy_scan_due(false, false, false, false, 100U, 0U, 3100U,  3000U));  /* >= 3 s */
    assert(!td_worker_lazy_scan_due(false, false, false, true,  100U, 2500U, 5499U, 3000U)); /* I/O resets idle */
    assert( td_worker_lazy_scan_due(false, false, false, true,  100U, 2500U, 5500U, 3000U));

    puts("PASS worker policy: job table (urgency, card fs, fs writes) for all jobs, 200 ms quiet window, "
         "2 s starvation bound, 3 s lazy scan");
}

static void test_trace_save_and_retry_policy(void)
{
    /* Trace save policy: 10 s idle + non-handoff anomaly filter. */
    td_trace_t tr;
    td_trace_clear(&tr);
    td_trace_init(&tr, 0U, 0U);
    td_trace_begin(&tr, 100U, 0U, 0x28U, 4096U, true, 0U, 8U, 4096U);
    td_trace_end(&tr, 105U, 0U, 4096U, 0U, 0U, 0U);
    td_trace_event(&tr, 200U, TD_TRACE_BUS_RESET, 0U);  /* TD_TRACE_R_HANDOFF only */
    assert((tr.reasons == TD_TRACE_R_HANDOFF) && tr.anomaly_seq == 1U);
    /* td_trace_due returns false at 1 s and 9.999 s with 10 s idle, true at 10 s;
     * td_trace_save_due still suppresses save when only HANDOFF occurred. */
    assert(!td_trace_due(&tr, 0U, 0U, false, 1200U, TD_TRACE_SAVE_IDLE_MS, TD_TRACE_SAVE_GAP_MS));
    assert(!td_trace_due(&tr, 0U, 0U, false, 10199U, TD_TRACE_SAVE_IDLE_MS, TD_TRACE_SAVE_GAP_MS));
    bool raw_due = td_trace_due(&tr, 0U, 0U, false, 10200U, TD_TRACE_SAVE_IDLE_MS, TD_TRACE_SAVE_GAP_MS);
    assert(raw_due);
    assert(!td_trace_save_due(raw_due, false));
    /* Once a non-handoff anomaly (e.g. medium error) arrives, save is due after 10 s idle. */
    assert(td_trace_save_due(raw_due, true));

    /* SD retry policy: 1st failure -> backoff, 2nd -> recover, 3rd -> backoff, 4th -> stop; budget stops early. */
    assert(td_sd_retry_decide(1U, 100U, 2000U, 4U) == TD_SD_RETRY_BACKOFF);
    assert(td_sd_retry_decide(2U, 500U, 2000U, 4U) == TD_SD_RETRY_RECOVER);
    assert(td_sd_retry_decide(3U, 1200U, 2000U, 4U) == TD_SD_RETRY_BACKOFF);
    assert(td_sd_retry_decide(4U, 1500U, 2000U, 4U) == TD_SD_RETRY_STOP);
    assert(td_sd_retry_decide(1U, 2000U, 2000U, 4U) == TD_SD_RETRY_STOP);
    assert(td_sd_retry_decide(2U, 2500U, 2000U, 4U) == TD_SD_RETRY_STOP);

    puts("PASS trace-save & retry policy: 10 s idle, HANDOFF suppressed, bounded 2 s retry with 2nd-fail recover");
}

/* Verify the READ CD 1-sector boundary cache algorithm produces byte-identical output to uncached
 * td_scsi_fill_cd while synthesizing each boundary sector only once. */
typedef struct {
    const uint8_t *disc;
    uint32_t reads;
    uint32_t user_calls;
} cd_ref_t;

static const uint8_t *cd_ref_user(void *ctx, uint32_t k)
{
    cd_ref_t *c = (cd_ref_t *)ctx;
    c->user_calls++;
    return c->disc + (size_t)k * TD_CD_USER_BYTES;
}

typedef struct {
    const uint8_t *disc;
    td_span_t span;
    uint32_t base_lba;
    uint8_t user[3][TD_CD_USER_BYTES];
    uint8_t frame[TD_CD_FRAME_BYTES];
    uint8_t sector[TD_CD_FRAME_BYTES + 296 + TD_CD_SUB_BYTES];
    bool last_valid;
    uint32_t last_lba;
    td_cd_layout_t last_layout;
    uint32_t user_calls;
} cd_cached_t;

static const uint8_t *cd_cached_user(void *ctx, uint32_t k)
{
    cd_cached_t *c = (cd_cached_t *)ctx;
    c->user_calls++;
    return (k >= c->span.first && k < c->span.last) ? c->user[k - c->span.first] : NULL;
}

static bool cd_layout_eq(const td_cd_layout_t *a, const td_cd_layout_t *b)
{
    return a->first == b->first && a->last == b->last && a->edc_ecc == b->edc_ecc &&
           a->c2_bytes == b->c2_bytes && a->sub == b->sub && a->bytes == b->bytes;
}

static bool cd_cached_chunk(cd_cached_t *c, const td_plan_t *p, uint64_t off, uint8_t *out, uint32_t rem)
{
    if (rem > 0U && c->last_valid && cd_layout_eq(&c->last_layout, &p->layout)) {
        uint32_t first_k = (uint32_t)(off / p->unit);
        if (p->lba + first_k == c->last_lba) {
            uint32_t within = (uint32_t)(off % p->unit);
            uint32_t take = p->unit - within;
            if (take > rem) { take = rem; }
            memcpy(out, c->sector + within, take);
            out += take;
            off += take;
            rem -= take;
        }
    }
    if (rem == 0U) { return true; }
    c->span = td_scsi_stream_span(p, off, rem);
    uint32_t blocks = c->span.last - c->span.first;
    assert(blocks > 0U && blocks <= 3U);
    if (p->layout.last > 16U) {
        memcpy(c->user, c->disc + (size_t)(p->lba + c->span.first) * TD_CD_USER_BYTES,
               (size_t)blocks * TD_CD_USER_BYTES);
    }
    if (!td_scsi_fill_cd(p, off, out, rem, cd_cached_user, c, c->frame, c->sector)) {
        c->last_valid = false;
        return false;
    }
    c->last_lba = p->lba + c->span.last - 1U;
    c->last_layout = p->layout;
    c->last_valid = true;
    return true;
}

static void test_cd_boundary_cache(void)
{
    const uint32_t sectors = 20U;
    uint8_t *disc = malloc((size_t)sectors * TD_CD_USER_BYTES);
    assert(disc);
    fill_pattern(disc, (size_t)sectors * TD_CD_USER_BYTES, 99U);

    td_plan_t plan = {0};
    assert(td_cd_layout(0x00U, 0xF8U, 0x00U, &plan.layout) == TD_CD_LAYOUT_OK);  /* full 2352-byte Mode 1 */
    assert(plan.layout.bytes == 2352U);
    plan.cd = true;
    plan.lba = 0U;
    plan.count = sectors;
    plan.unit = plan.layout.bytes;
    plan.length = sectors * plan.unit;

    uint8_t *ref_buf = malloc(plan.length);
    uint8_t *got_buf = malloc(plan.length);
    uint8_t frame[TD_CD_FRAME_BYTES], sector[TD_CD_FRAME_BYTES + 296 + TD_CD_SUB_BYTES];
    assert(ref_buf && got_buf);

    cd_ref_t ref = {.disc = disc};
    cd_cached_t cached = {.disc = disc};

    for (uint32_t off = 0U; off < plan.length; off += 4096U) {
        uint32_t chunk = (plan.length - off) < 4096U ? (plan.length - off) : 4096U;
        assert(td_scsi_fill_cd(&plan, off, ref_buf + off, chunk, cd_ref_user, &ref, frame, sector));
        assert(cd_cached_chunk(&cached, &plan, off, got_buf + off, chunk));
    }
    assert(memcmp(ref_buf, got_buf, plan.length) == 0);
    /* Uncached synthesizes every boundary sector twice (> sectors); cached synthesizes each sector once. */
    assert(ref.user_calls > sectors);
    assert(cached.user_calls == sectors);

    free(got_buf);
    free(ref_buf);
    free(disc);
    puts("PASS CD boundary cache: 20 x 2352 B READ CD byte-identical, each sector synthesized once");
}

int main(void)
{
    test_hits_misses_and_sequential();
    test_prefetch_and_peek();
    test_end_of_image_clamp_and_spanning();
    test_invalidation_rules();
    test_randomized_reference_comparison();
    test_worker_policy_and_lazy_scan();
    test_trace_save_and_retry_policy();
    test_cd_boundary_cache();
    return 0;
}
