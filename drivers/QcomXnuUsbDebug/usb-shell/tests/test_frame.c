/* Host test for the portable G7S1 codec (kernel/Gts7UsbFrame.c). */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "../kernel/Gts7UsbFrame.h"

static void
test_roundtrip(void)
{
	uint8_t buf[GTS7_FRAME_MAX];
	uint8_t stream[512];
	size_t n = 0;
	struct gts7_demux d;
	struct gts7_frame frames[4];
	size_t count = 0;
	size_t remain;

	n += gts7_frame_encode(buf, sizeof(buf), GTS7_FRAME_DATA, 0,
	    (const uint8_t *)"hello", 5);
	assert(n == GTS7_FRAME_HEADER_LEN + 5 + GTS7_FRAME_CRC_LEN);

	gts7_demux_init(&d);
	memcpy(stream, buf, n);
	remain = gts7_demux_feed(&d, stream, n, frames, 4, &count);
	assert(remain == 0);
	assert(count == 1);
	assert(frames[0].type == GTS7_FRAME_DATA);
	assert(frames[0].len == 5);
	assert(memcmp(frames[0].payload, "hello", 5) == 0);
}

static void
test_byte_by_byte(void)
{
	uint8_t frame[GTS7_FRAME_MAX];
	struct gts7_demux d;
	struct gts7_frame frames[4];
	size_t count = 0;
	size_t n = gts7_frame_encode(frame, sizeof(frame), GTS7_FRAME_DATA_OUT,
	    0, (const uint8_t *)"abcdef", 6);

	assert(n > 0);
	gts7_demux_init(&d);
	for (size_t i = 0; i < n; i++) {
		uint8_t one = frame[i];
		size_t remain = gts7_demux_feed(&d, &one, 1, frames, 4,
		    &count);
		assert(remain == 0);
		if (i + 1 < n) {
			assert(count == 0);
		}
	}
	assert(count == 1);
	assert(frames[0].type == GTS7_FRAME_DATA_OUT);
	assert(frames[0].len == 6);
	assert(memcmp(frames[0].payload, "abcdef", 6) == 0);
}

static void
test_console_interleaved(void)
{
	const char *console = "SXNU1 0011223344556677 00000001 PING 0badc0de\n";
	uint8_t stream[512];
	uint8_t frame[GTS7_FRAME_MAX];
	size_t flen = gts7_frame_encode(frame, sizeof(frame), GTS7_FRAME_DATA,
	    0, (const uint8_t *)"x", 1);
	size_t clen = strlen(console);
	struct gts7_demux d;
	struct gts7_frame frames[4];
	size_t count = 0;
	size_t remain;

	assert(flen > 0);
	memcpy(stream, console, clen / 2);
	memcpy(stream + clen / 2, frame, flen);
	memcpy(stream + clen / 2 + flen, console + clen / 2, clen - clen / 2);
	gts7_demux_init(&d);
	remain = gts7_demux_feed(&d, stream,
	    clen + flen, frames, 4, &count);
	assert(count == 1);
	assert(remain == clen);
	assert(memcmp(stream, console, clen) == 0);
}

static void
test_bad_crc(void)
{
	uint8_t frame[GTS7_FRAME_MAX];
	struct gts7_demux d;
	struct gts7_frame frames[4];
	size_t count = 0;
	size_t n = gts7_frame_encode(frame, sizeof(frame), GTS7_FRAME_DATA,
	    0, (const uint8_t *)"1234", 4);

	assert(n > 0);
	frame[n - 1] ^= 0xff;
	gts7_demux_init(&d);
	(void)gts7_demux_feed(&d, frame, n, frames, 4, &count);
	assert(count == 0);
}

static void
test_oversize_resync(void)
{
	uint8_t bad[8] = { 'G', '7', 'S', '1', GTS7_FRAME_DATA, 0, 0xff, 0x00 };
	uint8_t frame[GTS7_FRAME_MAX];
	struct gts7_demux d;
	struct gts7_frame frames[4];
	size_t count = 0;
	size_t n = gts7_frame_encode(frame, sizeof(frame), GTS7_FRAME_DATA,
	    0, (const uint8_t *)"ok", 2);
	uint8_t stream[64];

	assert(n > 0);
	memcpy(stream, bad, sizeof(bad));
	memcpy(stream + sizeof(bad), frame, n);
	gts7_demux_init(&d);
	(void)gts7_demux_feed(&d, stream, sizeof(bad) + n, frames, 4, &count);
	assert(count == 1);
	assert(frames[0].len == 2);
	assert(memcmp(frames[0].payload, "ok", 2) == 0);
}

int
main(void)
{
	test_roundtrip();
	test_byte_by_byte();
	test_console_interleaved();
	test_bad_crc();
	test_oversize_resync();
	printf("test_frame: ok\n");
	return 0;
}
