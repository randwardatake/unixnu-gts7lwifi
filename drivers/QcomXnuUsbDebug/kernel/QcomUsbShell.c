/* /dev/gts7usb: character device + byte rings for the GTS7 USB debug shell.
 *
 * Data flow:
 *
 *   host --G7S1 frame--> DWC3 RX --> qcom_usb_shell_demux() --> rx ring
 *        --> cdev read() --> gts7usb-shell daemon --> PTY --> shell
 *
 *   shell --> PTY --> daemon --> cdev write() --> tx ring
 *        --> qcom_usb_shell_transmit() --> G7S1 frame --> DWC3 TX --> host
 *
 * The USB side is polled by the existing QcomXnuUsbDebug poll owner (see
 * drivers/QcomXnuUsbDebug/README.md); this file never touches DWC3 registers.
 * Lock order is QcomXnuUsbDebug's USB lock first, then qus.lock. The cdev
 * paths take only qus.lock and may sleep in msleep(), which releases it.
 */
#include <sys/types.h>
#include <sys/param.h>
#include <sys/conf.h>
#include <sys/uio.h>
#include <sys/proc.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/select.h>
#include <sys/vnode.h>
#include <sys/malloc.h>
#include <miscfs/devfs/devfs.h>
#include <kern/locks.h>
#include <libkern/copyio.h>

#include <string.h>

#include "QcomUsbShell.h"
#include "Gts7UsbFrame.h"

#define QUS_RX_BYTES 4096u
#define QUS_TX_BYTES 4096u
#define QUS_MAX_FRAMES 4u

struct qus_ring {
	uint8_t *data;
	uint32_t cap;
	uint32_t head;
	uint32_t tail;
	uint32_t used;
};

static struct {
	int              inited;
	int              major;
	void            *node;
	lck_grp_t       *grp;
	lck_attr_t      *attr;
	lck_mtx_t       *lock;
	struct qus_ring  rx;
	struct qus_ring  tx;
	uint8_t          rx_store[QUS_RX_BYTES];
	uint8_t          tx_store[QUS_TX_BYTES];
	struct selinfo   sel;
	struct gts7_demux demux;
	int              open;
	uint32_t         generation;
	uint32_t         eof_pending;
	uint32_t         rx_frames;
	uint32_t         tx_frames;
	uint32_t         rx_dropped;
	uint32_t         tx_dropped;
	uint32_t         frame_errors;
} qus;

volatile uint32_t qcom_usb_shell_diag[24];

static void
qus_diag_sync_locked(void)
{
	qcom_usb_shell_diag[3] = qus.major;
	qcom_usb_shell_diag[4] = (qus.node != NULL);
	qcom_usb_shell_diag[5] = qus.inited;
	qcom_usb_shell_diag[6] = qus.open;
	qcom_usb_shell_diag[7] = (int32_t)qus.generation;
	qcom_usb_shell_diag[8] = (int32_t)qus.rx.used;
	qcom_usb_shell_diag[9] = (int32_t)qus.tx.used;
	qcom_usb_shell_diag[10] = (int32_t)qus.rx_frames;
	qcom_usb_shell_diag[11] = (int32_t)qus.tx_frames;
	qcom_usb_shell_diag[12] = (int32_t)qus.rx_dropped;
	qcom_usb_shell_diag[13] = (int32_t)qus.tx_dropped;
	qcom_usb_shell_diag[14] = (int32_t)qus.frame_errors;
}

static void
ring_init(struct qus_ring *r, uint8_t *data, uint32_t cap)
{
	r->data = data;
	r->cap = cap;
	r->head = r->tail = r->used = 0;
}

static void
ring_reset(struct qus_ring *r)
{
	r->head = r->tail = r->used = 0;
}

static uint32_t
ring_push(struct qus_ring *r, const uint8_t *src, uint32_t n)
{
	uint32_t space = r->cap - r->used;

	if (n > space) {
		n = space;
	}
	for (uint32_t i = 0; i < n; i++) {
		r->data[r->head] = src[i];
		r->head = (r->head + 1u) % r->cap;
	}
	r->used += n;
	return n;
}

static uint32_t
ring_pop(struct qus_ring *r, uint8_t *dst, uint32_t n)
{
	if (n > r->used) {
		n = r->used;
	}
	for (uint32_t i = 0; i < n; i++) {
		dst[i] = r->data[r->tail];
		r->tail = (r->tail + 1u) % r->cap;
	}
	r->used -= n;
	return n;
}

/* ------------------------------------------------------------------ cdev */

static int
gts7_open(dev_t dev, int flags, int devtype, struct proc *p)
{
	(void)dev;
	(void)flags;
	(void)devtype;
	(void)p;

	if (!qus.inited) {
		return ENXIO;
	}
	lck_mtx_lock(qus.lock);
	qcom_usb_shell_diag[17]++;
	if (qus.open) {
		qcom_usb_shell_diag[23]++;
		lck_mtx_unlock(qus.lock);
		return EBUSY;
	}
	qus.open = 1;
	qus.generation++;
	qus.eof_pending = 0;
	ring_reset(&qus.rx);
	ring_reset(&qus.tx);
	gts7_demux_init(&qus.demux);
	qus_diag_sync_locked();
	lck_mtx_unlock(qus.lock);
	return 0;
}

static int
gts7_close(dev_t dev, int flags, int devtype, struct proc *p)
{
	(void)dev;
	(void)flags;
	(void)devtype;
	(void)p;

	lck_mtx_lock(qus.lock);
	qcom_usb_shell_diag[18]++;
	qus.open = 0;
	qus.generation++;
	qus.eof_pending = 0;
	ring_reset(&qus.rx);
	ring_reset(&qus.tx);
	gts7_demux_init(&qus.demux);
	qus_diag_sync_locked();
	lck_mtx_unlock(qus.lock);
	wakeup((caddr_t)&qus.rx);
	wakeup((caddr_t)&qus.tx);
	selwakeup(&qus.sel);
	return 0;
}

static int
gts7_read(dev_t dev, struct uio *uio, int ioflag)
{
	uint8_t bounce[256];
	uint32_t generation;
	int error = 0;

	(void)dev;

	qcom_usb_shell_diag[19]++;
	if (uio_resid(uio) <= 0) {
		return 0;
	}
	lck_mtx_lock(qus.lock);
	generation = qus.generation;
	for (;;) {
		if (!qus.open || qus.generation != generation) {
			lck_mtx_unlock(qus.lock);
			return 0;
		}
		if (qus.eof_pending != 0) {
			qus.eof_pending--;
			lck_mtx_unlock(qus.lock);
			return 0;
		}
		if (qus.rx.used != 0) {
			size_t want = uio_resid(uio);
			uint32_t n;

			if (want > sizeof(bounce)) {
				want = sizeof(bounce);
			}
			n = ring_pop(&qus.rx, bounce, (uint32_t)want);
			qcom_usb_shell_diag[21] += (uint32_t)n;
			qus_diag_sync_locked();
			lck_mtx_unlock(qus.lock);
			error = uiomove((const char *)bounce, (int)n, uio);
			return error;
		}
		if ((ioflag & IO_NDELAY) != 0) {
			lck_mtx_unlock(qus.lock);
			return EWOULDBLOCK;
		}
		msleep(&qus.rx, qus.lock, PRIBIO, "gts7usb rx", NULL);
	}
}

static int
gts7_write(dev_t dev, struct uio *uio, int ioflag)
{
	uint8_t bounce[256];
	int error;

	(void)dev;

	qcom_usb_shell_diag[20]++;
	while (uio_resid(uio) > 0) {
		size_t want = uio_resid(uio);
		uint32_t off = 0;

		if (want > sizeof(bounce)) {
			want = sizeof(bounce);
		}
		error = uiomove((const char *)bounce, (int)want, uio);
		if (error != 0) {
			return error;
		}
		while (off < want) {
			lck_mtx_lock(qus.lock);
			if (!qus.open) {
				lck_mtx_unlock(qus.lock);
				return 0;
			}
			if (qus.tx.used == qus.tx.cap) {
				if ((ioflag & IO_NDELAY) != 0) {
					lck_mtx_unlock(qus.lock);
					return EWOULDBLOCK;
				}
				msleep(&qus.tx, qus.lock, PRIBIO,
				    "gts7usb tx", NULL);
				lck_mtx_unlock(qus.lock);
				continue;
			}
			{
				uint32_t room = qus.tx.cap - qus.tx.used;
				uint32_t n = (uint32_t)(want - off);

				if (n > room) {
					n = room;
				}
				(void)ring_push(&qus.tx, bounce + off, n);
				qcom_usb_shell_diag[22] += (uint32_t)n;
				off += n;
			}
			qus_diag_sync_locked();
			lck_mtx_unlock(qus.lock);
		}
	}
	return 0;
}

static int
gts7_select(dev_t dev, int which, void *wql, struct proc *p)
{
	int ready = 0;

	(void)dev;

	lck_mtx_lock(qus.lock);
	if ((which & FREAD) != 0 && (qus.rx.used != 0 ||
	    qus.eof_pending != 0 || !qus.open)) {
		ready = 1;
	}
	if ((which & FWRITE) != 0 && qus.tx.used < qus.tx.cap) {
		ready = 1;
	}
	if (!ready) {
		selrecord(p, &qus.sel, wql);
	}
	lck_mtx_unlock(qus.lock);
	return ready;
}

static int
gts7_ioctl(dev_t dev, u_long cmd, caddr_t data, int flag, struct proc *p)
{
	(void)dev;
	(void)flag;
	(void)p;

	switch (cmd) {
	case GTS7USB_GET_STATUS: {
		struct gts7usb_status st;

		memset(&st, 0, sizeof(st));
		lck_mtx_lock(qus.lock);
		st.version = GTS7USB_STATUS_VERSION;
		st.open = (uint32_t)qus.open;
		st.generation = qus.generation;
		st.rx_used = qus.rx.used;
		st.tx_used = qus.tx.used;
		st.rx_frames = qus.rx_frames;
		st.tx_frames = qus.tx_frames;
		st.rx_dropped = qus.rx_dropped;
		st.tx_dropped = qus.tx_dropped;
		st.frame_errors = qus.frame_errors;
		lck_mtx_unlock(qus.lock);
		return copyout(&st, (user_addr_t)data, sizeof(st));
	}
	case GTS7USB_RESET:
		lck_mtx_lock(qus.lock);
		qus.generation++;
		qus.eof_pending++;
		ring_reset(&qus.rx);
		ring_reset(&qus.tx);
		gts7_demux_init(&qus.demux);
		lck_mtx_unlock(qus.lock);
		wakeup((caddr_t)&qus.rx);
		wakeup((caddr_t)&qus.tx);
		selwakeup(&qus.sel);
		return 0;
	default:
		return ENOTTY;
	}
}

static struct cdevsw gts7_cdevsw = {
	.d_open = gts7_open,
	.d_close = gts7_close,
	.d_read = gts7_read,
	.d_write = gts7_write,
	.d_ioctl = gts7_ioctl,
	.d_stop = eno_stop,
	.d_reset = eno_reset,
	.d_ttys = 0,
	.d_select = gts7_select,
	.d_mmap = eno_mmap,
	.d_strategy = eno_strat,
	.d_reserved_1 = eno_getc,
	.d_reserved_2 = eno_putc,
	.d_type = 0,
};

/* ------------------------------------------------------- USB side hooks */

int
qcom_usb_shell_running(void)
{
	return qus.inited && qus.open;
}

size_t
qcom_usb_shell_demux(uint8_t *bytes, size_t count)
{
	struct gts7_frame frames[QUS_MAX_FRAMES];
	size_t frame_count = 0;
	size_t remain;
	int wake_rx = 0;
	int wake_tx = 0;

	qcom_usb_shell_diag[15]++;
	if (!qus.inited || count == 0) {
		return count;
	}
	lck_mtx_lock(qus.lock);
	remain = gts7_demux_feed(&qus.demux, bytes, count, frames,
	    QUS_MAX_FRAMES, &frame_count);
	for (size_t i = 0; i < frame_count; i++) {
		const struct gts7_frame *f = &frames[i];

		switch (f->type) {
		case GTS7_FRAME_DATA: {
			uint32_t pushed = ring_push(&qus.rx, f->payload,
			    f->len);
			if (pushed != f->len) {
				qus.rx_dropped += f->len - pushed;
			}
			qus.rx_frames++;
			wake_rx = 1;
			break;
		}
		case GTS7_FRAME_RESET:
			qus.generation++;
			qus.eof_pending++;
			ring_reset(&qus.rx);
			ring_reset(&qus.tx);
			gts7_demux_init(&qus.demux);
			wake_rx = 1;
			wake_tx = 1;
			break;
		case GTS7_FRAME_CLOSE:
			qus.generation++;
			qus.eof_pending++;
			wake_rx = 1;
			break;
		default:
			qus.frame_errors++;
			break;
		}
	}
	qus_diag_sync_locked();
	lck_mtx_unlock(qus.lock);
	if (wake_rx) {
		wakeup((caddr_t)&qus.rx);
		selwakeup(&qus.sel);
	}
	if (wake_tx) {
		wakeup((caddr_t)&qus.tx);
	}
	return remain;
}

size_t
qcom_usb_shell_transmit(uint8_t *out, size_t capacity)
{
	size_t out_len = 0;
	int wake_tx = 0;

	qcom_usb_shell_diag[16]++;
	if (!qus.inited || out == NULL) {
		return 0;
	}
	lck_mtx_lock(qus.lock);
	while (qus.tx.used != 0) {
		uint8_t chunk[GTS7_FRAME_MAX_PAYLOAD];
		uint32_t n = qus.tx.used;

		if (n > sizeof(chunk)) {
			n = sizeof(chunk);
		}
		if (capacity - out_len <
		    GTS7_FRAME_HEADER_LEN + n + GTS7_FRAME_CRC_LEN) {
			break;
		}
		n = ring_pop(&qus.tx, chunk, n);
		out_len += gts7_frame_encode(out + out_len,
		    capacity - out_len, GTS7_FRAME_DATA_OUT, 0, chunk, n);
		qus.tx_frames++;
		wake_tx = 1;
	}
	qus_diag_sync_locked();
	lck_mtx_unlock(qus.lock);
	if (wake_tx) {
		wakeup((caddr_t)&qus.tx);
		selwakeup(&qus.sel);
	}
	return out_len;
}

/* ------------------------------------------------------------- lifetime */

int
qcom_usb_shell_init(void)
{
	qcom_usb_shell_diag[0]++;
	if (qus.inited) {
		qcom_usb_shell_diag[1] = 6;
		qcom_usb_shell_diag[2] = 0;
		return 0;
	}
	qcom_usb_shell_diag[1] = 1;
	qus.grp = lck_grp_alloc_init("gts7usb", LCK_GRP_ATTR_NULL);
	qus.attr = lck_attr_alloc_init();
	qus.lock = lck_mtx_alloc_init(qus.grp, qus.attr);
	if (qus.lock == NULL) {
		qcom_usb_shell_diag[1] = -1;
		qcom_usb_shell_diag[2] = ENOMEM;
		return ENOMEM;
	}
	ring_init(&qus.rx, qus.rx_store, QUS_RX_BYTES);
	ring_init(&qus.tx, qus.tx_store, QUS_TX_BYTES);
	gts7_demux_init(&qus.demux);
	qus.major = cdevsw_add(-1, &gts7_cdevsw);
	qcom_usb_shell_diag[3] = qus.major;
	if (qus.major < 0) {
		qcom_usb_shell_diag[1] = -2;
		qcom_usb_shell_diag[2] = ENODEV;
		return ENODEV;
	}
	qus.node = devfs_make_node(makedev(qus.major, 0), DEVFS_CHAR,
	    UID_ROOT, GID_WHEEL, 0600, GTS7USB_CDEV_NAME);
	qcom_usb_shell_diag[4] = (qus.node != NULL);
	if (qus.node == NULL) {
		(void)cdevsw_remove(qus.major, &gts7_cdevsw);
		qcom_usb_shell_diag[3] = -1;
		qcom_usb_shell_diag[1] = -3;
		qcom_usb_shell_diag[2] = ENODEV;
		return ENODEV;
	}
	qus.inited = 1;
	qcom_usb_shell_diag[1] = 5;
	qcom_usb_shell_diag[2] = 0;
	qus_diag_sync_locked();
	printf("gts7usb: /dev/%s ready (major %d)\n", GTS7USB_CDEV_NAME,
	    qus.major);
	return 0;
}
void
qcom_usb_shell_stop(void)
{
	if (!qus.inited) {
		return;
	}
	/* Kexts never unload here; keep the node for the life of the kernel. */
	qus.inited = 0;
}
