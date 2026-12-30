/* Exercise borrowed MP4 input, short reads, error recovery and sample cursor behavior. */
#include "dcv_codec.h"
#include "dcv_mp4.h"

#include <stdio.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <sh4zam/shz_mem.h>

#if DCV_ENABLE_VCODEC_MP4

/* A two-sample container fixture. Its opaque payload is never sent to a video decoder. */
typedef struct input_fixture {
    uint8_t bytes[512];
    size_t used;
    size_t offset_field;
} input_fixture_t;

/* The callback owns its source and can limit or fail individual absolute reads. */
typedef struct input_source {
    const input_fixture_t *fixture;
    size_t limit;
    size_t read_limit;
    size_t calls;
    unsigned out_of_bounds;
    unsigned invalid_result;
    unsigned fail_packet;
} input_source_t;

static int failures;

static void check(int condition, const char *label)
{
    if (!condition) {
        printf("FAIL: MP4 input %s\n", label);
        failures++;
    }
}

static void write_be32(uint8_t *dst, uint32_t value)
{
    dst[0] = (uint8_t)(value >> 24u);
    dst[1] = (uint8_t)(value >> 16u);
    dst[2] = (uint8_t)(value >> 8u);
    dst[3] = (uint8_t)value;
}

static void push_word(input_fixture_t *f, uint32_t value)
{
    write_be32(f->bytes + f->used, value);
    f->used += 4u;
}

static size_t begin_box(input_fixture_t *f, const char *type)
{
    const size_t start = f->used;

    push_word(f, 0u);
    shz_memcpy(f->bytes + f->used, type, 4u);
    f->used += 4u;
    return start;
}

static void end_box(input_fixture_t *f, size_t start)
{
    write_be32(f->bytes + start, (uint32_t)(f->used - start));
}

static void sample_description(input_fixture_t *f)
{
    const size_t stsd = begin_box(f, "stsd");

    push_word(f, 0u);
    push_word(f, 1u);
    const size_t avc1 = begin_box(f, "avc1");

    shz_memset(f->bytes + f->used, 0, 78u);
    f->used += 78u;
    f->bytes[avc1 + 32u] = 1u;
    f->bytes[avc1 + 33u] = 64u;
    f->bytes[avc1 + 35u] = 240u;
    const size_t avcc = begin_box(f, "avcC");

    f->bytes[f->used++] = 1u;
    end_box(f, avcc);
    end_box(f, avc1);
    end_box(f, stsd);
}

static void sample_tables(input_fixture_t *f)
{
    size_t box = begin_box(f, "stts");

    push_word(f, 0u);
    push_word(f, 1u);
    push_word(f, 2u);
    push_word(f, 1000u);
    end_box(f, box);
    box = begin_box(f, "stsc");
    push_word(f, 0u);
    push_word(f, 1u);
    push_word(f, 1u);
    push_word(f, 2u);
    push_word(f, 1u);
    end_box(f, box);
    box = begin_box(f, "stsz");
    push_word(f, 0u);
    push_word(f, 0u);
    push_word(f, 2u);
    push_word(f, 3u);
    push_word(f, 2u);
    end_box(f, box);
    box = begin_box(f, "stco");
    push_word(f, 0u);
    push_word(f, 1u);
    f->offset_field = f->used;
    push_word(f, 8u);
    end_box(f, box);
}

static void make_fixture(input_fixture_t *f)
{
    const size_t mdat = begin_box(f, "mdat");

    f->bytes[f->used++] = 0x11u;
    f->bytes[f->used++] = 0x22u;
    f->bytes[f->used++] = 0x33u;
    f->bytes[f->used++] = 0x44u;
    f->bytes[f->used++] = 0x55u;
    end_box(f, mdat);
    const size_t moov = begin_box(f, "moov");
    const size_t trak = begin_box(f, "trak");
    const size_t mdia = begin_box(f, "mdia");
    const size_t mdhd = begin_box(f, "mdhd");

    push_word(f, 0u);
    push_word(f, 0u);
    push_word(f, 0u);
    push_word(f, 1000u);
    push_word(f, 2000u);
    push_word(f, 0u);
    end_box(f, mdhd);
    const size_t minf = begin_box(f, "minf");
    const size_t stbl = begin_box(f, "stbl");

    sample_description(f);
    sample_tables(f);
    end_box(f, stbl);
    end_box(f, minf);
    end_box(f, mdia);
    end_box(f, trak);
    end_box(f, moov);
}

static size_t read_source(void *ctx, uint64_t offset, uint8_t *dst, size_t bytes)
{
    input_source_t *const source = ctx;

    source->calls++;
    if (offset > source->fixture->used || bytes > source->fixture->used - offset) {
        source->out_of_bounds++;
        return 0u;
    }
    if (source->invalid_result) {
        return bytes + 1u;
    }
    if (offset >= source->limit || (offset == 8u && source->fail_packet)) {
        return 0u;
    }
    if (bytes > source->limit - offset) {
        bytes = source->limit - (size_t)offset;
    }
    if (bytes > source->read_limit) {
        bytes = source->read_limit;
    }
    shz_memcpy(dst, source->fixture->bytes + offset, bytes);
    return bytes;
}

static void test_samples(const input_fixture_t *fixture)
{
    input_source_t source = {.fixture = fixture, .limit = fixture->used, .read_limit = 3u};
    dcv_mp4_t demux = {0};
    dcv_mp4_packet_t packet = {0};

    check(dcv_mp4_open_cb(&demux, read_source, &source, fixture->used) == 0, "short reads");
    check(demux.fp == NULL && demux.video.width == 320u, "borrowed source metadata");
    check(dcv_mp4_read_video(&demux, &packet) == 1, "first video packet");
    check(packet.size == 3u && packet.data[0] == 0x11u && packet.pts_us == 0u, "first data");
    check(dcv_mp4_read_next(&demux, &packet) == 1, "second packet through interleaved API");
    check(packet.size == 2u && packet.data[1] == 0x55u && packet.pts_us == 1000000u,
          "second data and timestamp");
    check(dcv_mp4_read_video(&demux, &packet) == 0, "end of stream");
    check(dcv_mp4_seek_sec(&demux, 0.0f) == 0, "seek borrowed source");
    source.fail_packet = 1u;
    check(dcv_mp4_read_video(&demux, &packet) < 0, "packet read failure");
    source.fail_packet = 0u;
    check(dcv_mp4_read_video(&demux, &packet) == 1 && packet.sample_idx == 0u,
          "retry preserves sample cursor");
    check(source.out_of_bounds == 0u, "bounded callback reads");
    dcv_mp4_close(&demux);
    check(demux.read_at == NULL && demux.read_ctx == NULL, "close resets state");
    check(source.calls > 0u && fixture->bytes[8] == 0x11u, "borrowed input survives close");
    dcv_mp4_close(&demux);
}

static void test_failures(input_fixture_t *fixture)
{
    input_source_t source = {.fixture = fixture, .limit = fixture->used, .read_limit = 7u};
    dcv_mp4_t demux = {0};
    dcv_mp4_packet_t packet = {0};

    for (size_t limit = 0u; limit < fixture->used; limit++) {
        source.limit = limit;
        check(dcv_mp4_open_cb(&demux, read_source, &source, fixture->used) < 0,
              "truncated metadata rejected");
        dcv_mp4_close(&demux);
    }
    source.limit = fixture->used;
    source.invalid_result = 1u;
    check(dcv_mp4_open_cb(&demux, read_source, &source, fixture->used) < 0,
          "oversized callback result rejected");
    source.invalid_result = 0u;
    write_be32(fixture->bytes + fixture->offset_field, UINT32_MAX);
    check(dcv_mp4_open_cb(&demux, read_source, &source, fixture->used) == 0,
          "sample offset metadata opens");
    check(dcv_mp4_read_video(&demux, &packet) < 0 && source.out_of_bounds == 0u,
          "sample outside source rejected before callback");
    dcv_mp4_close(&demux);
    write_be32(fixture->bytes + fixture->offset_field, 8u);
    check(dcv_mp4_open_cb(NULL, read_source, &source, fixture->used) < 0, "null output");
    check(dcv_mp4_open_cb(&demux, NULL, &source, fixture->used) < 0, "null callback");
    check(dcv_mp4_open_cb(&demux, read_source, &source, 16u) < 0, "short source");
}

int dcv_test_mp4_input(void)
{
    input_fixture_t fixture = {0};

    failures = 0;
    make_fixture(&fixture);
    test_samples(&fixture);
    test_failures(&fixture);
    if (failures == 0) {
        printf("PASS: MP4 callback input, truncation, retry and bounds\n");
    }
    return failures;
}

static size_t read_file_source(void *ctx, uint64_t offset, uint8_t *dst, size_t bytes)
{
    FILE *const file = ctx;

    if (offset > 0x7fffffffu || fseek(file, (long)offset, SEEK_SET) != 0) {
        return 0u;
    }
    return fread(dst, 1u, bytes, file);
}

/* Compare both public open paths against the same supplied MP4 packets. */
int dcv_test_mp4_path(const char *path)
{
    dcv_mp4_t file_demux = {0};
    dcv_mp4_t callback_demux = {0};
    FILE *const borrowed = fopen(path, "rb");
    int result = 1;

    if (borrowed == NULL || fseek(borrowed, 0L, SEEK_END) != 0) {
        if (borrowed != NULL) fclose(borrowed);
        return 1;
    }
    const long size = ftell(borrowed);

    if (size > 0L && dcv_mp4_open(&file_demux, path) == 0
        && dcv_mp4_open_cb(&callback_demux, read_file_source, borrowed, (uint64_t)size) == 0) {
        result = 0;
        for (uint32_t i = 0u; i < 32u; i++) {
            dcv_mp4_packet_t file_packet = {0};
            dcv_mp4_packet_t callback_packet = {0};
            const int file_rc = dcv_mp4_read_video(&file_demux, &file_packet);
            const int callback_rc = dcv_mp4_read_video(&callback_demux, &callback_packet);

            if (file_rc < 0 || file_rc != callback_rc || file_packet.size != callback_packet.size
                || file_packet.pts_us != callback_packet.pts_us
                || (file_rc > 0 && memcmp(file_packet.data, callback_packet.data,
                                          file_packet.size) != 0)) {
                result = 1;
                break;
            }
            if (file_rc == 0) break;
        }
    }
    dcv_mp4_close(&callback_demux);
    if (ftell(borrowed) < 0L) result = 1;
    fclose(borrowed);
    dcv_mp4_close(&file_demux);
    printf("%s: MP4 file and callback packet equivalence\n", result == 0 ? "PASS" : "FAIL");
    return result;
}

#ifdef DCV_MP4_INPUT_TEST_MAIN
int main(int argc, char **argv)
{
    int result = dcv_test_mp4_input();

    for (int i = 1; i < argc; i++) result += dcv_test_mp4_path(argv[i]);
    return result == 0 ? 0 : 1;
}
#endif
#endif
