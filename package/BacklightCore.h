// SPDX-License-Identifier: BSD-2-Clause-Patent
// The packet and level arithmetic for this board's panel brightness, kept out of the driver so a
// host test can check it against the vendor kernel's own rules without a device.
//
// gts7lwifi (SM-T870): the panel is the NT36523 CSOT, dual DSI C-PHY 3 lanes each, VIDEO mode
// (mainline patches 0015/0016). Brightness is the MIPI DCS 0x51 "set_display_brightness_large"
// (mipi_dsi_dcs_set_display_brightness_large): a 16-bit value, big-endian hi byte first, on BOTH
// links, range 0..462 (0015 desc.max_brightness=462, default min(512, 462/2)=231). That is the
// whole per-level sequence; there is no 0x68 gamma or 0x53 control write, unlike the T970
// S6TUUM3 panel this file originally described.
#ifndef BACKLIGHT_CORE_H
#define BACKLIGHT_CORE_H
#include <stdint.h>

enum {
  BL_MAX_LEVEL = 462,        // 0015 desc.max_brightness
  BL_MIN_LEVEL = 0,          // DCS 0x51 value 0 is accepted by the panel (init sequence writes it)
  BL_DEFAULT_LEVEL = 231,    // min(512, 462/2) as mainline's backlight default
  BL_DCS_BRIGHTNESS = 0x51, BL_DCS_BRIGHTNESS_GET = 0x52, BL_DCS_CONTROL = 0x53,
  BL_DCS_DISPLAY_ON = 0x29, BL_DCS_DISPLAY_OFF = 0x28,
  BL_DCS_SLEEP_OUT = 0x11, BL_DCS_SLEEP_IN = 0x10,
  BL_MAX_PACKET_WORDS = 6,   // header plus up to 20 payload bytes (one init-sequence write fits)
};

// The four header bytes of a MIPI packet, in order, as dsi_ctrl_copy_and_pad_cmd lays them out
// (techpack/display/msm/dsi/dsi_ctrl.c): byte 0 at bits 7:0, byte 1 at 15:8, byte 2 (the
// data type) at 23:16, byte 3 (the flags) at 31:24. Flags: bit 6 payload present, bit 7 last
// command, bit 5 turn the lane around for a read.
enum {BL_FLAG_PAYLOAD = 1u << 30, BL_FLAG_LAST = 1u << 31, BL_FLAG_BTA = 1u << 29};

// A DCS long write: the word count (command byte plus parameters) in header bytes 0..1.
static inline uint32_t bl_long_write_header(uint32_t bytes) {
  return BL_FLAG_PAYLOAD | BL_FLAG_LAST | (0x39u << 16) | (bytes & 0xffffu);
}
// A DCS short write with no parameter: 0x80050000 | command. The command byte is header byte 0.
static inline uint32_t bl_short_write(uint8_t command) {
  return BL_FLAG_LAST | (0x05u << 16) | (uint32_t)command;
}
// SET_MAXIMUM_RETURN_PACKET_SIZE (0x37) with the size as its one parameter.
static inline uint32_t bl_max_return_header(uint32_t size) {
  return BL_FLAG_PAYLOAD | BL_FLAG_LAST | (0x37u << 16) | 2u | ((size & 0xffu) << 8);
}
static inline uint32_t bl_max_return_payload(uint32_t size) {return (size >> 8) & 0xffu;}
// A DCS read: 0xA0060000 | command, with the BTA flag so the panel turns the lane around.
static inline uint32_t bl_read_header(uint8_t command) {
  return BL_FLAG_BTA | BL_FLAG_LAST | (0x06u << 16) | (uint32_t)command;
}

// A whole DCS long write: header, then the bytes packed little endian into words, padded with 0xff to a
// whole word as dsi_ctrl_copy_and_pad_cmd does. Returns the word count, 0 when it does not fit.
static inline unsigned bl_pack_long_write(const uint8_t *bytes, unsigned count, uint32_t *words, unsigned room) {
  const unsigned payload_words = (count + 3u) / 4u;
  if (!count || 1u + payload_words > room) return 0;
  words[0] = bl_long_write_header(count);
  for (unsigned w = 0; w < payload_words; ++w) {
    uint32_t word = 0;
    for (unsigned b = 0; b < 4; ++b) {
      const unsigned i = w * 4u + b;
      word |= (uint32_t)(i < count ? bytes[i] : 0xffu) << (8u * b);
    }
    words[1 + w] = word;
  }
  return 1u + payload_words;
}

// The DCS 0x51 parameters, big-endian 16-bit value (set_display_brightness_large): hi byte first.
static inline void bl_brightness_bytes(uint32_t level, uint8_t out[3]) {
  out[0] = BL_DCS_BRIGHTNESS;
  out[1] = (uint8_t)((level >> 8) & 0xffu);
  out[2] = (uint8_t)(level & 0xffu);
}

// A level the panel accepts: 0..462. Zero is a valid DCS 0x51 value (the init sequence writes it);
// display on/off is 0x29/0x28, not a brightness level.
static inline uint32_t bl_clamp_level(uint32_t level) {
  if (level > (uint32_t)BL_MAX_LEVEL) return BL_MAX_LEVEL;
  if (level < (uint32_t)BL_MIN_LEVEL) return BL_MIN_LEVEL;
  return level;
}

// The two bytes a DCS 0x52 read returns, in the order the panel sends them, from the word the controller
// latched. get_cmd_read_data reads RDBK_DATA highest word first and byte-swaps, so the caller passes the
// already-swapped word. Recorded raw: the byte order of this DDI's read-back is not documented.
static inline uint32_t bl_decode_brightness(uint32_t word) {
  return ((word >> 8) & 0xffu) << 8 | (word & 0xffu);
}
#endif
