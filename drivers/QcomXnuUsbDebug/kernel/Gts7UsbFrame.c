/* Portable GTS7 USB shell framing; see Gts7UsbFrame.h. */
#include <string.h>

#include "Gts7UsbFrame.h"

static const uint8_t gts7_magic[GTS7_FRAME_MAGIC_LEN] = { 'G', '7', 'S', '1' };

uint32_t
gts7_crc32(const uint8_t *data, size_t len)
{
	uint32_t crc = 0xffffffffu;

	for (size_t i = 0; i < len; i++) {
		crc ^= data[i];
		for (int bit = 0; bit < 8; bit++) {
			crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
		}
	}
	return crc ^ 0xffffffffu;
}

static void
put32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}

static uint32_t
get32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	    ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

size_t
gts7_frame_encode(uint8_t *out, size_t cap, uint8_t type, uint8_t flags,
    const uint8_t *payload, size_t len)
{
	size_t total;

	if (out == NULL || len > GTS7_FRAME_MAX_PAYLOAD) {
		return 0;
	}
	total = GTS7_FRAME_HEADER_LEN + len + GTS7_FRAME_CRC_LEN;
	if (cap < total) {
		return 0;
	}
	memcpy(out, gts7_magic, GTS7_FRAME_MAGIC_LEN);
	out[4] = type;
	out[5] = flags;
	out[6] = (uint8_t)len;
	out[7] = (uint8_t)(len >> 8);
	if (len != 0) {
		memcpy(out + GTS7_FRAME_HEADER_LEN, payload, len);
	}
	put32(out + GTS7_FRAME_HEADER_LEN + len,
	    gts7_crc32(out, GTS7_FRAME_HEADER_LEN + len));
	return total;
}

void
gts7_demux_init(struct gts7_demux *d)
{
	memset(d, 0, sizeof(*d));
}

size_t
gts7_demux_feed(struct gts7_demux *d, uint8_t *buf, size_t n,
    struct gts7_frame *frames, size_t max_frames, size_t *frame_count)
{
	size_t out = 0;

	*frame_count = 0;
	for (size_t i = 0; i < n; i++) {
		uint8_t b = buf[i];

		if (d->frame_len == 0) {
			if (b == gts7_magic[d->magic_len]) {
				d->magic_len++;
				if (d->magic_len == GTS7_FRAME_MAGIC_LEN) {
					memcpy(d->frame, gts7_magic, GTS7_FRAME_MAGIC_LEN);
					d->frame_len = GTS7_FRAME_MAGIC_LEN;
					d->frame_need = 0;
					d->magic_len = 0;
				}
				continue;
			}
			/* The partial magic was console text after all. */
			for (uint8_t k = 0; k < d->magic_len; k++) {
				buf[out++] = gts7_magic[k];
			}
			d->magic_len = 0;
			if (b == gts7_magic[0]) {
				d->magic_len = 1;
				continue;
			}
			buf[out++] = b;
			continue;
		}

		d->frame[d->frame_len++] = b;
		if (d->frame_len == GTS7_FRAME_HEADER_LEN) {
			size_t len = (size_t)d->frame[6] |
			    ((size_t)d->frame[7] << 8);
			if (len > GTS7_FRAME_MAX_PAYLOAD) {
				/* Impossible length: resynchronise. */
				d->frame_len = 0;
				d->frame_need = 0;
				continue;
			}
			d->frame_need = GTS7_FRAME_HEADER_LEN + len +
			    GTS7_FRAME_CRC_LEN;
		}
		if (d->frame_need != 0 && d->frame_len == d->frame_need) {
			uint32_t want = get32(d->frame + d->frame_len -
			    GTS7_FRAME_CRC_LEN);
			uint32_t have = gts7_crc32(d->frame, d->frame_len -
			    GTS7_FRAME_CRC_LEN);
			if (want == have && *frame_count < max_frames) {
				struct gts7_frame *f = &frames[(*frame_count)++];
				f->type = d->frame[4];
				f->flags = d->frame[5];
				f->len = (uint16_t)(d->frame_need -
				    GTS7_FRAME_HEADER_LEN - GTS7_FRAME_CRC_LEN);
				memcpy(f->payload,
				    d->frame + GTS7_FRAME_HEADER_LEN, f->len);
			}
			d->frame_len = 0;
			d->frame_need = 0;
		}
	}
	return out;
}
