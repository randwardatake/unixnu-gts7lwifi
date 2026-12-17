/* gts7usb-shell: relay /dev/gts7usb to a PTY running an interactive shell.
 *
 * Runs as root from launchd on iPadOS:
 *
 *   /dev/gts7usb  <-- G7S1 frames over the USB debug port
 *        |
 *      select() relay (this file)
 *        |
 *      PTY master  <-->  PTY slave  <-->  gts7sh / mksh / zsh
 *
 * The kernel side is kernel/QcomUsbShell.c. The host side is
 * host/usb-console.py. Only one client may open the cdev; this daemon is it.
 *
 * Build (Linux cross check is not supported, this is Darwin only):
 *   xcrun --sdk iphoneos clang -arch arm64 -miphoneos-version-min=17.0 \
 *       -O2 -Wall -Wextra -o gts7usb-shell gts7usb-shell.c
 */
#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "QcomUsbShell.h"

#ifndef TIOCSCTTY
#define TIOCSCTTY 0x20007461
#endif

#define RELAY_READ      4096
#define RELAY_PENDING   16384
#define RESTART_DELAY_MS 500

static volatile sig_atomic_t g_stop;
static volatile sig_atomic_t g_child_changed;

static void
on_stop(int sig)
{
	(void)sig;
	g_stop = 1;
}

static void
on_child(int sig)
{
	(void)sig;
	g_child_changed = 1;
}

static void
logmsg(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	fprintf(stderr, "gts7usb-shell: ");
	vfprintf(stderr, fmt, ap);
	fprintf(stderr, "\n");
	va_end(ap);
	fflush(stderr);
}

static void
sleep_ms(unsigned int ms)
{
	struct timespec ts;

	ts.tv_sec = ms / 1000u;
	ts.tv_nsec = (long)(ms % 1000u) * 1000000L;
	(void)nanosleep(&ts, NULL);
}

/* The path is overridable so the relay can be tested against a PTY on a
 * development host (tests/test_relay.py). */
static const char *
cdev_path(void)
{
	const char *p = getenv("GTS7USB_CDEV");

	return (p != NULL && *p != '\0') ? p : GTS7USB_CDEV_PATH;
}

/* Retry until the kernel cdev appears (T970WifiProbe creates it ~25 s after
 * boot when t970-qud-retry=1 and gts7usb-shell=1). */
static int
open_cdev(void)
{
	for (;;) {
		int fd;

		if (g_stop) {
			return -1;
		}
		fd = open(cdev_path(), O_RDWR | O_NOCTTY | O_NONBLOCK);
		if (fd >= 0) {
			return fd;
		}
		if (errno != ENOENT && errno != ENXIO && errno != EBUSY) {
			logmsg("open %s: %s", cdev_path(), strerror(errno));
		}
		sleep_ms(1000);
	}
}

static void
log_cdev_status(int fd)
{
	struct gts7usb_status st;

	memset(&st, 0, sizeof(st));
	if (ioctl(fd, GTS7USB_GET_STATUS, &st) == 0) {
		logmsg("cdev status: version=%u open=%u gen=%u rx=%u tx=%u "
		    "frames=%u/%u dropped=%u/%u errors=%u", st.version,
		    st.open, st.generation, st.rx_used, st.tx_used,
		    st.rx_frames, st.tx_frames, st.rx_dropped, st.tx_dropped,
		    st.frame_errors);
	}
}

static const char *const g_shell_candidates[] = {
	"/private/var/ngpu/gts7usb/bin/gts7sh",
	"/private/var/ngpu/gts7usb/bin/mksh",
	"/var/jb/usr/bin/mksh",
	"/bin/sh",
	"/usr/bin/sh",
	"/usr/bin/zsh",
	"/bin/zsh",
	NULL,
};

static const char *
pick_shell(const char *requested)
{
	if (requested != NULL && access(requested, X_OK) == 0) {
		return requested;
	}
	for (size_t i = 0; g_shell_candidates[i] != NULL; i++) {
		if (access(g_shell_candidates[i], X_OK) == 0) {
			return g_shell_candidates[i];
		}
	}
	return NULL;
}

/* Fork a shell on a new PTY. Returns the master fd, or -1. */
static int
spawn_shell(const char *shell, pid_t *pid_out)
{
	int master;
	char *slave_name;
	pid_t pid;
	struct winsize ws;

	master = posix_openpt(O_RDWR | O_NOCTTY);
	if (master < 0) {
		logmsg("posix_openpt: %s", strerror(errno));
		return -1;
	}
	if (grantpt(master) != 0 || unlockpt(master) != 0) {
		logmsg("grantpt/unlockpt: %s", strerror(errno));
		close(master);
		return -1;
	}
	slave_name = ptsname(master);
	if (slave_name == NULL) {
		logmsg("ptsname failed");
		close(master);
		return -1;
	}
	memset(&ws, 0, sizeof(ws));
	ws.ws_row = 24;
	ws.ws_col = 80;
	(void)ioctl(master, TIOCSWINSZ, &ws);

	pid = fork();
	if (pid < 0) {
		logmsg("fork: %s", strerror(errno));
		close(master);
		return -1;
	}
	if (pid == 0) {
		int slave;

		(void)setsid();
		slave = open(slave_name, O_RDWR);
		if (slave < 0) {
			_exit(126);
		}
		(void)ioctl(slave, TIOCSCTTY, 0);
		dup2(slave, STDIN_FILENO);
		dup2(slave, STDOUT_FILENO);
		dup2(slave, STDERR_FILENO);
		if (slave > STDERR_FILENO) {
			close(slave);
		}
		setenv("TERM", "xterm-256color", 1);
		setenv("HOME", "/var/root", 1);
		setenv("PATH", "/private/var/ngpu/gts7usb/bin:/var/jb/usr/bin:"
		    "/usr/bin:/bin:/usr/sbin:/sbin", 1);
		execl(shell, shell, "-i", (char *)NULL);
		execl("/bin/sh", "sh", (char *)NULL);
		dprintf(STDERR_FILENO, "gts7usb-shell: cannot exec %s: %s\n",
		    shell, strerror(errno));
		_exit(127);
	}
	*pid_out = pid;
	return master;
}

static void
stop_child(pid_t pid)
{
	int status;
	pid_t r;

	if (pid <= 0) {
		return;
	}
	(void)kill(pid, SIGHUP);
	for (int i = 0; i < 20; i++) {
		r = waitpid(pid, &status, WNOHANG);
		if (r == pid || (r < 0 && errno == ECHILD)) {
			return;
		}
		sleep_ms(50);
	}
	(void)kill(pid, SIGKILL);
	(void)waitpid(pid, &status, 0);
}

int
main(int argc, char **argv)
{
	const char *requested = argc > 1 ? argv[1] : NULL;
	struct sigaction sa;
	int cdev = -1;
	int master = -1;
	pid_t child = -1;
	uint8_t pending[RELAY_PENDING];
	size_t pending_len = 0;
	int restart = 1;

	setvbuf(stderr, NULL, _IONBF, 0);
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_stop;
	(void)sigaction(SIGTERM, &sa, NULL);
	(void)sigaction(SIGINT, &sa, NULL);
	sa.sa_handler = on_child;
	sa.sa_flags = SA_RESTART;
	(void)sigaction(SIGCHLD, &sa, NULL);
	(void)signal(SIGPIPE, SIG_IGN);

	logmsg("starting (pid %d)", getpid());
	cdev = open_cdev();
	if (cdev < 0) {
		return 1;
	}
	log_cdev_status(cdev);

	while (!g_stop) {
		const char *shell;

		if (restart) {
			int status;

			if (child > 0) {
				stop_child(child);
				child = -1;
			}
			if (master >= 0) {
				close(master);
				master = -1;
			}
			pending_len = 0;
			shell = pick_shell(requested);
			if (shell == NULL) {
				logmsg("no shell candidate found; "
				    "install gts7sh first");
				sleep_ms(2000);
				continue;
			}
			master = spawn_shell(shell, &child);
			if (master < 0) {
				sleep_ms(2000);
				continue;
			}
			logmsg("shell %s on pty (pid %d)", shell, child);
			restart = 0;
			(void)waitpid(child, &status, WNOHANG);
		}

		fd_set rfds, wfds;
		int maxfd = cdev > master ? cdev : master;
		struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };

		FD_ZERO(&rfds);
		FD_ZERO(&wfds);
		FD_SET(cdev, &rfds);
		if (pending_len < sizeof(pending)) {
			FD_SET(master, &rfds);
		}
		if (pending_len > 0) {
			FD_SET(cdev, &wfds);
		}
		int r = select(maxfd + 1, &rfds, &wfds, NULL, &tv);
		if (r < 0) {
			if (errno == EINTR) {
				continue;
			}
			logmsg("select: %s", strerror(errno));
			restart = 1;
			continue;
		}

		if (FD_ISSET(cdev, &rfds)) {
			uint8_t buf[RELAY_READ];
			ssize_t n = read(cdev, buf, sizeof(buf));

			if (n > 0) {
				size_t off = 0;

				while (off < (size_t)n) {
					ssize_t w = write(master, buf + off,
					    (size_t)n - off);
					if (w > 0) {
						off += (size_t)w;
					} else if (w < 0 && errno == EINTR) {
						continue;
					} else if (w < 0 && (errno == EAGAIN ||
					    errno == EWOULDBLOCK)) {
						/* PTY full: drop the rest of
						 * this chunk, the shell can
						 * redraw. */
						break;
					} else {
						logmsg("pty write: %s",
						    strerror(errno));
						restart = 1;
						break;
					}
				}
			} else if (n == 0) {
				logmsg("cdev session reset (EOF); restarting");
				restart = 1;
			} else if (errno != EAGAIN && errno != EWOULDBLOCK &&
			    errno != EINTR) {
				logmsg("cdev read: %s", strerror(errno));
				restart = 1;
			}
		}

		if (!restart && FD_ISSET(master, &rfds)) {
			ssize_t n = read(master, pending + pending_len,
			    sizeof(pending) - pending_len);

			if (n > 0) {
				pending_len += (size_t)n;
			} else if (n < 0 && errno != EAGAIN &&
			    errno != EWOULDBLOCK && errno != EINTR) {
				logmsg("pty read: %s", strerror(errno));
				restart = 1;
			}
		}

		if (!restart && FD_ISSET(cdev, &wfds) && pending_len > 0) {
			ssize_t n = write(cdev, pending, pending_len);

			if (n > 0) {
				memmove(pending, pending + n,
				    pending_len - (size_t)n);
				pending_len -= (size_t)n;
			} else if (n < 0 && errno != EAGAIN &&
			    errno != EWOULDBLOCK && errno != EINTR) {
				logmsg("cdev write: %s", strerror(errno));
				restart = 1;
			}
		}

		if (g_child_changed) {
			int status;
			pid_t r = waitpid(child, &status, WNOHANG);

			g_child_changed = 0;
			if (r == child) {
				if (WIFEXITED(status)) {
					logmsg("shell exited (%d); restarting",
					    WEXITSTATUS(status));
				} else if (WIFSIGNALED(status)) {
					logmsg("shell killed by signal %d; "
					    "restarting", WTERMSIG(status));
				}
				restart = 1;
			}
		}
		if (restart) {
			sleep_ms(RESTART_DELAY_MS);
		}
	}

	logmsg("stopping");
	stop_child(child);
	if (master >= 0) {
		close(master);
	}
	if (cdev >= 0) {
		close(cdev);
	}
	return 0;
}
