/* Portable GTS7 USB shell framing.
 *
 * This file deliberately depends only on <stdint.h>/<stddef.h>/<string.h> so
 * that the exact same codec can be compiled into the XNU kernel and into a
 * Linux host test harness (tests/test_frame.c).
 *
 * Frame layout (little endian):
 *
 *   offset  size  field
 *   0       4     magic "G7S1"
 *   4       1     type (GTS7_FRAME_*)
 *   5       1     flags (reserved, 0)
 *   6       2     payload length (0..GTS7_FRAME_MAX_PAYLOAD)
 *   8       len   payload
 *   8+len   4     CRC-32/IEEE over bytes [0, 8+len)
 *
 * The kernel console channel (SXNU1 control frames) is ASCII and unrelated;
 * a demux instance separates G7S1 frames from console bytes in the same
 * host-to-device bulk stream.
 */
#ifndef GTS7_USB_FRAME_H
#define GTS7_USB_FRAME_H

#include <stddef.h>
#include <stdint.h>

#define GTS7_FRAME_MAGIC        "G7S1"
#define GTS7_FRAME_MAGIC_LEN    4
#define GTS7_FRAME_HEADER_LEN   8
#define GTS7_FRAME_CRC_LEN      4
#define GTS7_FRAME_MAX_PAYLOAD  64
#define GTS7_FRAME_MAX (GTS7_FRAME_HEADER_LEN + GTS7_FRAME_MAX_PAYLOAD + GTS7_FRAME_CRC_LEN)

/* Host -> device. */
#define GTS7_FRAME_DATA         1
/* Device -> host. */
#define GTS7_FRAME_DATA_OUT     2
/* Host -> device: flush both rings and bump the session generation. */
#define GTS7_FRAME_RESET        4
/* Host -> device: the host is going away; wake readers with EOF. */
#define GTS7_FRAME_CLOSE        5
/* Device -> host: unsolicited status/notice text. */
#define GTS7_FRAME_STATUS       6

struct gts7_frame {
	uint8_t  type;
	uint8_t  flags;
	uint16_t len;
	uint8_t  payload[GTS7_FRAME_MAX_PAYLOAD];
};

struct gts7_demux {
	uint8_t frame[GTS7_FRAME_MAX];
	size_t  frame_len;
	size_t  frame_need;
	uint8_t magic_len;
};

void     gts7_demux_init(struct gts7_demux *d);

/* Consume one chunk of a host->device byte stream.
 *
 * `buf` holds `n` bytes in place. Non-frame bytes are compacted to the front
 * of `buf` and the new length is returned, so the caller can hand the
 * remainder to the console parser. Complete frames are written to `frames`
 * (at most `max_frames`; extra frames are dropped whole) and counted in
 * `*frame_count`.
 */
size_t   gts7_demux_feed(struct gts7_demux *d, uint8_t *buf, size_t n,
    struct gts7_frame *frames, size_t max_frames, size_t *frame_count);

/* Encode one frame. Returns the frame length, or 0 if it does not fit. */
size_t   gts7_frame_encode(uint8_t *out, size_t cap, uint8_t type,
    uint8_t flags, const uint8_t *payload, size_t len);

uint32_t gts7_crc32(const uint8_t *data, size_t len);

#endif /* GTS7_USB_FRAME_H */
