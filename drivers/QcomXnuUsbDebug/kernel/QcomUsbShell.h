/* /dev/gts7usb: the userland side of the GTS7 USB debug shell.
 *
 * The kernel half lives in QcomUsbShell.c and is driven by the existing
 * QcomXnuUsbDebug poll owner. The iPadOS daemon opens the cdev, relays it to a
 * PTY and a shell; see userland/gts7usb-shell.c.
 *
 * This header is shared by kernel and userland, so it uses fixed width types
 * and raw ioctl numbers instead of <sys/ioccom.h>.
 */
#ifndef QCOM_USB_SHELL_H
#define QCOM_USB_SHELL_H

#include <stddef.h>
#include <stdint.h>

#define GTS7USB_CDEV_NAME "gts7usb"
#define GTS7USB_CDEV_PATH "/dev/gts7usb"

#define GTS7USB_STATUS_VERSION 1u

struct gts7usb_status {
	uint32_t version;
	uint32_t open;
	uint32_t generation;
	uint32_t rx_used;
	uint32_t tx_used;
	uint32_t rx_frames;
	uint32_t tx_frames;
	uint32_t rx_dropped;
	uint32_t tx_dropped;
	uint32_t frame_errors;
};

/* Private driver ioctls (raw values; no _IO* macros outside the kernel). */
#define GTS7USB_GET_STATUS 0x6701ul
#define GTS7USB_RESET      0x6702ul

#ifdef __cplusplus
extern "C" {
#endif

/* Create /dev/gts7usb. Callable from BSD context only; idempotent. */
int  qcom_usb_shell_init(void);
/* BootLog diagnostic snapshot: [0..2] init calls/stage/rc, [3..5] major/node/inited,
 * [6..14] open/generation/rx_used/tx_used/rx_frames/tx_frames/rx_dropped/tx_dropped/frame_errors,
 * [15..16] demux/transmit calls, [17..18] open/close calls, [19..20] read/write calls,
 * [21..22] read/write bytes, [23] busy-open failures. */
extern volatile uint32_t qcom_usb_shell_diag[24];
/* Tear the cdev down (kexts never unload in practice; kept for symmetry). */
void qcom_usb_shell_stop(void);
/* Nonzero while a userland client has the cdev open. */
int  qcom_usb_shell_running(void);
/* Demux host->device bytes: returns the console remainder length. */
size_t qcom_usb_shell_demux(uint8_t *bytes, size_t count);
/* Encode queued shell output into frames; returns the encoded length. */
size_t qcom_usb_shell_transmit(uint8_t *out, size_t capacity);

#ifdef __cplusplus
}
#endif

#endif /* QCOM_USB_SHELL_H */
