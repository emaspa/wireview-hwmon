/*
 * wireviewd - Daemon for WireView Pro II hwmon integration
 *
 * Reads sensor data from the WireView Pro II device over serial and
 * writes it to /dev/wireview-hwmon for the wireview_hwmon kernel module.
 * Also exposes a Unix socket for bidirectional command relay from apps.
 * Four products are driven: the WireView Pro II and its Noctua Edition
 * (vendor 0xEF, product 5 or 6), and the WireView II and its Phanteks
 * Edition (7 or 8), which have their own sensor frame and config layout and
 * no screen. Another Thermal Grizzly product is reported once as not
 * supported.
 *
 * Several devices are driven at once, up to MAX_DEVICES. Each gets a
 * stable index, kept in STATE_DIR/devices, and its own hwmon instance
 * (wireview, wireview1, ...) through the module's WIREVIEW_IOC_BIND. Command-socket
 * connections address the device chosen with WCMD_SELECT_DEVICE, or the
 * connected device with the lowest index (the primary) if they never chose.
 *
 * Usage: wireviewd [-i interval_ms] [-d device_path]... [-V]
 *
 * The command socket (/run/wireviewd.sock) is world-connectable, but commands
 * that can alter or brick the device (bootloader, NVM, config write, serial
 * handover) or change the daemon's settings (config reload) are only accepted
 * from root or members of the "wireview" group (see WIREVIEW_GROUP); other
 * peers get RESP_DENIED.
 *
 * The settings file (/etc/wireview/config, root:wireview 0660) is read at
 * start and again on SIGHUP or WCMD_RELOAD_CONFIG, see reload_config().
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <dirent.h>
#include <termios.h>
#include <stdint.h>
#include <stddef.h>
#include <limits.h>
#include <time.h>
#include <poll.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/ioctl.h>
#include <linux/limits.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <sys/time.h>
#include <sys/types.h>
#include <stdarg.h>
#include <pwd.h>
#include <grp.h>
#include "sha256.h"

#define WIREVIEW_VID "0483"
#define WIREVIEW_PID "5740"
/* Overridable (-D) only so test builds can run beside the live daemon. */
#ifndef HWMON_DEV
#define HWMON_DEV    "/dev/wireview-hwmon"
#endif
#ifndef SOCK_PATH
#define SOCK_PATH    "/run/wireviewd.sock"
#endif
#ifndef CONFIG_PATH
#define CONFIG_PATH  "/etc/wireview/config"
#endif
#ifndef STATE_DIR
#define STATE_DIR    "/var/lib/wireview"
#endif
#define HTTP_PORT    9876

/* Devices driven at once, and the hwmon instances the module offers. */
#define MAX_DEVICES       8
#define MAX_HWMON_INDEX   32
/* How often the device list is rescanned for arrivals. */
#define RESCAN_MS         3000
/* A port that did not answer as a WireView is probed again after this. */
#define PROBE_RETRY_MS    5000

/* WIREVIEW_IOC_BIND of the wireview_hwmon module (must match it). */
struct wv_hwmon_bind {
	uint32_t index;
	char     serial[16];
	char     uid[28];
	char     label[48];
};
_Static_assert(sizeof(struct wv_hwmon_bind) == 96, "bind struct size mismatch");
#define WIREVIEW_IOC_BIND _IOW('W', 0xA0, struct wv_hwmon_bind)

/* Members of this group (and root) may send privileged socket commands.
 * Overridable (-D) only so the e2e test can run the privileged path as an
 * ordinary user (its own primary group) and the denied path (a group
 * that does not exist). */
#ifndef WIREVIEW_GROUP
#define WIREVIEW_GROUP "wireview"
#endif

/* Package version, injected by the Makefile (-DWIREVIEW_PKG_VERSION=\"x.y.z\"). */
#ifndef WIREVIEW_PKG_VERSION
#define WIREVIEW_PKG_VERSION "unknown"
#endif

#define WIREVIEW_MAGIC   0x57565032
#define WIREVIEW_VERSION 3

/* Command-socket clients connected at once. When the table is full, a new
 * connection evicts the client that has been idle longest. */
#define MAX_CLIENTS 32

/* A socket request (3-byte header + payload) must arrive in full within
 * this many ms of its first byte, or the client is disconnected. */
#define CLIENT_REQ_TIMEOUT_MS 2000
#define CLIENT_MAX_PAYLOAD    512

/* A client that has sent no complete request for this long since it
 * connected or since its last request is disconnected, so abandoned
 * connections cannot hold slots forever. The GUI reconnects and retries
 * when it finds its connection closed. Overridable (-D) for tests. */
#ifndef CLIENT_IDLE_S
#define CLIENT_IDLE_S 60
#endif

/* Firmware command bytes */
#define CMD_READ_VENDOR_DATA   0x01
#define CMD_READ_UID           0x02
#define CMD_READ_SENSOR_VALUES 0x04
#define CMD_READ_CONFIG        0x05
#define CMD_WRITE_CONFIG       0x06
#define CMD_SCREEN_CHANGE      0x0C
#define CMD_READ_BUILD_INFO    0x0D
#define CMD_CLEAR_FAULTS       0x0E
#define CMD_BOOTLOADER         0xF1
#define CMD_NVM_CONFIG         0xF2

/* Socket protocol command types. Commands marked [priv] are refused with
 * RESP_DENIED unless the peer is root or in WIREVIEW_GROUP (primary or
 * supplementary); the rest are open to any local user. */
#define WCMD_GET_DEVICE_INFO   0x01
#define WCMD_CLEAR_FAULTS      0x02
#define WCMD_READ_CONFIG       0x03
#define WCMD_WRITE_CONFIG      0x04	/* [priv] */
#define WCMD_SCREEN_CMD        0x05
#define WCMD_NVM_CMD           0x06	/* [priv] store / factory reset */
#define WCMD_READ_BUILD        0x07
#define WCMD_ENTER_BOOTLOADER  0x08	/* [priv] */
/* Serial handover: the GUI asks the daemon to stop all serial I/O for N
 * seconds so it can drive the port directly (SPI-flash log reads, theme
 * asset transfers). The daemon keeps its fd open but goes quiet; sensor
 * polling resumes automatically at the deadline or on RESUME. */
#define WCMD_SUSPEND_SERIAL    0x09	/* [priv] */
#define WCMD_RESUME_SERIAL     0x0A	/* [priv] */
/* Re-read CONFIG_PATH and apply it (secret, log retention, LAN listener)
 * without a restart; the reply payload is the outcome as text. Works with
 * or without a device. Privileged because it can open a port; the file
 * itself is writable by the same group. */
#define WCMD_RELOAD_CONFIG     0x0B	/* [priv] */
/* Several devices: LIST_DEVICES describes every device this run has seen
 * (format in list_devices_reply()); SELECT_DEVICE (payload: the 12 UID
 * bytes, or nothing to go back to the primary) makes the commands of this
 * connection address that device. Both work with no device attached. */
#define WCMD_LIST_DEVICES      0x0C
#define WCMD_SELECT_DEVICE     0x0D

/* Response status */
#define RESP_OK            0
#define RESP_ERROR         1
#define RESP_NOT_CONNECTED 2
#define RESP_DENIED        3	/* privileged command from unprivileged peer */
#define RESP_NO_DEVICE     4	/* SELECT_DEVICE: no device with that UID */

static volatile int running = 1;
/* Set by SIGHUP; the main loop runs reload_config() and clears it. */
static volatile sig_atomic_t g_reload_requested;

/* Binary struct written to /dev/wireview-hwmon (must match kernel module) */
struct __attribute__((packed)) hwmon_data {
	uint32_t magic;
	uint32_t version;
	int32_t  voltage_mv[6];
	int32_t  current_ma[6];
	int64_t  total_power_uw;
	int32_t  temp_mc[4];
	int64_t  pin_power_uw[6];
	int32_t  total_current_ma;
	int32_t  avg_voltage_mv;
	int32_t  vdd_mv;
	uint8_t  fan_duty;
	uint8_t  psu_cap;
	uint16_t fault_status;
	uint16_t fault_log;
	uint16_t _pad;
	/* v3: energy since daemon start, microjoules, saturating at INT64_MAX */
	int64_t  energy_uj;
};

_Static_assert(sizeof(struct hwmon_data) == 156, "hwmon_data size mismatch");

/* A v2 record is the v3 one without energy_uj. A module from before v3
 * rejects the longer record with EINVAL; write_hwmon() then falls back. */
#define HWMON_V2_SIZE offsetof(struct hwmon_data, energy_uj)
_Static_assert(HWMON_V2_SIZE == 148, "hwmon_data v2 prefix mismatch");

/*
 * SensorStruct from the WireView firmware (Pack=4, little-endian).
 *
 * PowerSensor is 10 bytes of data but with Pack=4 alignment becomes 12 bytes.
 */
struct __attribute__((packed)) power_sensor {
	int16_t  voltage;    /* mV */
	uint16_t _pad;
	uint32_t current;    /* mA */
	uint32_t power;      /* mW */
};

struct __attribute__((packed)) sensor_struct {
	int16_t  ts[4];      /* temperatures in 0.1 degC */
	uint16_t vdd;        /* supply voltage mV */
	uint8_t  fan_duty;   /* fan duty % */
	uint8_t  _pad1;
	struct power_sensor pins[6];
	uint32_t total_power;   /* mW */
	uint32_t total_current; /* mA */
	uint16_t avg_voltage;   /* mV */
	uint8_t  hpwr_cap;
	uint8_t  _pad2;
	uint16_t fault_status;
	uint16_t fault_log;
};

/*
 * SensorStruct of the WireView II family (Pack=4): a fan tachometer after
 * the fan duty moves the pins 4 bytes on, to 104 bytes. ts[2] and ts[3]
 * are reserved: the family has two onboard sensors and no external ones.
 * Thermal Grizzly's client reads neither the duty nor the tachometer of
 * these devices, and the Phanteks Edition is passively cooled; the duty
 * goes to pwm1 as for the Pro II, the tachometer is not published.
 */
struct __attribute__((packed)) sensor_struct_wv2 {
	int16_t  ts[4];
	uint16_t vdd;
	uint8_t  fan_duty;
	uint8_t  _pad1;
	uint16_t fan_tach;
	uint16_t _pad_tach;
	struct power_sensor pins[6];
	uint32_t total_power;
	uint32_t total_current;
	uint16_t avg_voltage;
	uint8_t  hpwr_cap;
	uint8_t  _pad2;
	uint16_t fault_status;
	uint16_t fault_log;
};

_Static_assert(sizeof(struct sensor_struct) == 100, "Pro II frame size");
_Static_assert(sizeof(struct sensor_struct_wv2) == 104, "WireView II frame size");

/* A temperature the device does not report, out of every valid range. */
#define TS_ABSENT INT16_MAX

/* VendorDataStruct ids (CMD_READ_VENDOR_DATA bytes 0 and 1). Thermal
 * Grizzly's own client picks the device class by product id. */
#define WV_VENDOR_TG            0xEF
#define WV_PRODUCT_PRO2         0x05	/* WireView Pro II */
#define WV_PRODUCT_PRO2_NOCTUA  0x06	/* same protocol, frame and config */
#define WV_PRODUCT_WV2          0x07	/* WireView II: other frame/config */
#define WV_PRODUCT_WV2_PHANTEKS 0x08	/* WireView II Phanteks Edition */

/*
 * Device families. Both speak the same commands; the WireView II family
 * has its own sensor frame (struct sensor_struct_wv2) and config layout,
 * and no screen, as Thermal Grizzly's WireView2Device class shows.
 */
enum wv_family {
	WV_FAMILY_PRO2,		/* WireView Pro II, Noctua Edition */
	WV_FAMILY_WV2,		/* WireView II, Phanteks Edition */
};

/* Products this daemon drives, with the edition name the Thermal Grizzly
 * client shows for each. */
static const struct {
	uint8_t product_id;
	const char *name;
	enum wv_family family;
	int has_fan;		/* the Phanteks Edition is passively cooled */
} wv_editions[] = {
	{ WV_PRODUCT_PRO2,         "WireView Pro II",                WV_FAMILY_PRO2, 1 },
	{ WV_PRODUCT_PRO2_NOCTUA,  "WireView Pro II Noctua Edition", WV_FAMILY_PRO2, 1 },
	{ WV_PRODUCT_WV2,          "WireView II",                    WV_FAMILY_WV2,  1 },
	{ WV_PRODUCT_WV2_PHANTEKS, "WireView II Phanteks Edition",   WV_FAMILY_WV2,  0 },
};

/* fan_duty in the hwmon frame of a device without a fan: pwm1 then
 * reports no data (as WIREVIEW_FAN_NONE in the module). */
#define WIREVIEW_FAN_NONE 0xFF

/* Edition name of a supported device, or NULL if this daemon does not
 * drive that vendor/product. */
static const char *edition_name(uint8_t vendor_id, uint8_t product_id)
{
	if (vendor_id != WV_VENDOR_TG)
		return NULL;
	for (size_t i = 0; i < sizeof(wv_editions) / sizeof(wv_editions[0]); i++)
		if (wv_editions[i].product_id == product_id)
			return wv_editions[i].name;
	return NULL;
}

/* Does a supported device have a fan? Unknown devices count as having one. */
static int edition_has_fan(uint8_t vendor_id, uint8_t product_id)
{
	if (vendor_id == WV_VENDOR_TG)
		for (size_t i = 0; i < sizeof(wv_editions) / sizeof(wv_editions[0]); i++)
			if (wv_editions[i].product_id == product_id)
				return wv_editions[i].has_fan;
	return 1;
}

/* Family of a supported device (WV_FAMILY_PRO2 for anything else). */
static enum wv_family edition_family(uint8_t vendor_id, uint8_t product_id)
{
	if (vendor_id == WV_VENDOR_TG)
		for (size_t i = 0; i < sizeof(wv_editions) / sizeof(wv_editions[0]); i++)
			if (wv_editions[i].product_id == product_id)
				return wv_editions[i].family;
	return WV_FAMILY_PRO2;
}

/* A Thermal Grizzly product this daemon does not know: it answers the
 * vendor-data query, so it is a WireView, but its frame and config may
 * differ. Reported once instead of retried as a failed query. */
static int is_unsupported_tg(uint8_t vendor_id, uint8_t product_id)
{
	return vendor_id == WV_VENDOR_TG && !edition_name(vendor_id, product_id);
}

/* Device info read once on connect */
struct device_info {
	uint8_t  fw_version;
	uint8_t  config_version;  /* 0 if fw<=2, 1 if fw>2 */
	uint8_t  uid[12];
	char     build_string[64];
	uint8_t  vendor_id;       /* WV_VENDOR_TG */
	uint8_t  product_id;      /* a product listed in wv_editions[] */
	enum wv_family family;    /* edition_family() of the two */
	int      valid;
};

/*
 * One device this run has seen. A slot stays after a disconnect, so the
 * device keeps its energy counter, its hwmon instance (reporting no data)
 * and its place in LIST_DEVICES and /metrics until it is back; it is
 * reused only when every slot is taken.
 */
struct wv_device {
	int      used;
	int      index;			/* hwmon index, persisted in STATE_DIR */
	char     tty[256];		/* serial port in use or last used */
	char     usb_serial[32];	/* USB serial number; "" if unknown */
	char     usb_path[32];		/* USB port path, e.g. "3-4"; "" if unknown */
	char     tag[8];		/* short id for logs: last 4 of the serial */
	char     uid_hex[25];
	int      serial_fd;		/* -1 while disconnected */
	int      hwmon_fd;		/* -1 if no hwmon instance */
	int      hwmon_bound;		/* hwmon_fd is bound to instance index */
	struct device_info info;

	/* Latest accepted frame, for /sensors and /metrics. */
	struct sensor_struct last;
	int      have_last;

	/* Energy integrated from accepted frames since the device first
	 * connected in this run (never reset on reconnect). energy_frac
	 * carries the sub-microjoule remainder in uW*ns so no rounding
	 * accumulates; energy_ts is the CLOCK_MONOTONIC time of the previous
	 * accepted frame, valid while energy_ts_valid. */
	int64_t  energy_uj;
	int64_t  energy_frac;
	struct timespec energy_ts;
	int      energy_ts_valid;

	/* Set when the loaded module rejected a v3 record: write v2 (no
	 * energy) until the next connect. */
	int      hwmon_v2;

	/* Serial handover: CLOCK_MONOTONIC deadline (0 = active) and the
	 * client id that asked for it (0 = none). */
	struct timespec suspend_until;
	unsigned long suspend_owner;
	int      was_suspended;

	/* Fault bits of the previous frame (debounce), reset on connect. */
	uint16_t prev_status, prev_log;
	struct timespec next_poll;
	struct timespec gone_since;	/* when it disconnected */
};

static struct wv_device g_devs[MAX_DEVICES];

/* The loaded module has no WIREVIEW_IOC_BIND (an older wireview_hwmon):
 * it has one instance, which only the primary device feeds. */
static int g_hwmon_legacy;

/* HWMON_DEV was missing at the last scan: devices run without hwmon,
 * and only while the LAN listener is enabled (see rescan()). */
static int g_no_hwmon;
/* What rescan() last reported: 0 module there, 1 HTTP only, 2 ports
 * left free. */
static int g_no_hwmon_said;

/* Write-command auth for the HTTP POST /command endpoint. */
static char g_secret[128];      /* shared HMAC secret; empty => writes disabled */

static void wlog(const char *level, const char *fmt, ...);
static int reload_config(const char *who, char *msg, size_t cap);

static int dev_connected(const struct wv_device *d)
{
	return d && d->used && d->serial_fd >= 0;
}

/* The connected device with the lowest index, or NULL. Commands that do
 * not name a device go to it. */
static struct wv_device *dev_primary(void)
{
	struct wv_device *best = NULL;

	for (int i = 0; i < MAX_DEVICES; i++)
		if (dev_connected(&g_devs[i]) &&
		    (!best || g_devs[i].index < best->index))
			best = &g_devs[i];
	return best;
}

/* The device slot with this UID (connected or not), or NULL. */
static struct wv_device *dev_by_uid(const uint8_t uid[12])
{
	for (int i = 0; i < MAX_DEVICES; i++)
		if (g_devs[i].used && g_devs[i].info.valid &&
		    memcmp(g_devs[i].info.uid, uid, 12) == 0)
			return &g_devs[i];
	return NULL;
}

/* The device slot whose UID is hex (case-insensitive), or NULL. */
static struct wv_device *dev_by_uid_hex(const char *hex)
{
	for (int i = 0; i < MAX_DEVICES; i++)
		if (g_devs[i].used && g_devs[i].uid_hex[0] &&
		    strcasecmp(g_devs[i].uid_hex, hex) == 0)
			return &g_devs[i];
	return NULL;
}

/* The used slots, sorted by index; returns how many. */
static int dev_sorted(struct wv_device **out)
{
	int n = 0;

	for (int i = 0; i < MAX_DEVICES; i++)
		if (g_devs[i].used)
			out[n++] = &g_devs[i];
	for (int i = 1; i < n; i++)
		for (int j = i; j > 0 && out[j]->index < out[j - 1]->index; j--) {
			struct wv_device *t = out[j];

			out[j] = out[j - 1];
			out[j - 1] = t;
		}
	return n;
}

static int serial_suspended(struct wv_device *d)
{
	struct timespec now;
	if (d->suspend_until.tv_sec == 0)
		return 0;
	clock_gettime(CLOCK_MONOTONIC, &now);
	if (now.tv_sec > d->suspend_until.tv_sec ||
	    (now.tv_sec == d->suspend_until.tv_sec &&
	     now.tv_nsec >= d->suspend_until.tv_nsec)) {
		d->suspend_until.tv_sec = 0;
		d->suspend_until.tv_nsec = 0;
		return 0;
	}
	return 1;
}
static int  g_http_enabled = 0; /* network listener off unless config enables it */
static int  g_http_port = HTTP_PORT; /* listener port (config: port=) */
static char g_bind_addr[192];   /* numeric listen address (config: bind=); empty = all */
static int  g_log_retain_days = 14; /* days of audit logs to keep (config: log_days=) */
/* The LAN listener, opened from g_http_port and g_bind_addr as they were
 * when it was set up; -1 = none. Global because a reload (SIGHUP, or
 * WCMD_RELOAD_CONFIG from a socket client) may close or replace it in the
 * middle of the run. g_listen_desc names its address for messages. */
static int  g_http_fd = -1;
/* While the listener is enabled but could not be opened (its port was
 * taken at start or at a reload: WireView Mini publishes on 9876 itself
 * until it sees the daemon), the main loop tries again at this deadline,
 * every LISTEN_RETRY_MS, so the LAN comes up without a reload. */
#define LISTEN_RETRY_MS 10000
static struct timespec g_listen_retry;
static char g_listen_desc[256];

#define HTTP_MAX_BODY    8192
#define HTTP_MAX_HEADER  8192   /* request line + headers, before the blank line */
#define HTTP_DEADLINE_MS 3000   /* whole-connection budget for reading the request */
#define HTTP_AUTH_WINDOW 30     /* seconds of timestamp skew tolerated */

static void sig_handler(int sig)
{
	(void)sig;
	running = 0;
}

/* Only a flag: reloading opens sockets and writes the log, which a signal
 * handler must not do. A signal during poll() ends it with EINTR, so the
 * loop sees the flag at once; one that lands just before the poll() is
 * seen when that poll times out (the poll interval at most). */
static void sighup_handler(int sig)
{
	(void)sig;
	g_reload_requested = 1;
}

/* Set *deadline to CLOCK_MONOTONIC now + ms. */
static void deadline_in(struct timespec *deadline, long ms)
{
	clock_gettime(CLOCK_MONOTONIC, deadline);
	deadline->tv_sec += ms / 1000;
	deadline->tv_nsec += (ms % 1000) * 1000000L;
	if (deadline->tv_nsec >= 1000000000L) {
		deadline->tv_sec++;
		deadline->tv_nsec -= 1000000000L;
	}
}

/* Milliseconds left until a CLOCK_MONOTONIC deadline (<= 0 once passed). */
static long ms_until(const struct timespec *deadline)
{
	struct timespec now;

	clock_gettime(CLOCK_MONOTONIC, &now);
	return (deadline->tv_sec - now.tv_sec) * 1000L +
	       (deadline->tv_nsec - now.tv_nsec) / 1000000L;
}

/* Read exactly n bytes from fd with timeout. Returns 0 on success, -1 on
 * failure (EOF, error or timeout).
 *
 * Used on the serial fd, which is blocking with VMIN=0/VTIME=10: read()
 * returns what has arrived, or 0 after 1 s of silence (treated as
 * failure, as before). On a non-blocking fd read() returns EAGAIN
 * instead, and we poll() for the time remaining rather than spin. */
static int read_exact(int fd, void *buf, size_t n, int timeout_ms)
{
	size_t off = 0;
	struct timespec deadline;

	deadline_in(&deadline, timeout_ms);

	while (off < n) {
		ssize_t r = read(fd, (char *)buf + off, n - off);
		int wait = 0;

		if (r > 0)
			off += (size_t)r;
		else if (r == 0)
			return -1;
		else if (errno == EAGAIN || errno == EWOULDBLOCK)
			wait = 1;
		else if (errno != EINTR)
			return -1;

		if (off == n)
			break;
		long left = ms_until(&deadline);
		if (left <= 0)
			return -1;
		if (wait) {
			struct pollfd pfd = { .fd = fd, .events = POLLIN };
			if (poll(&pfd, 1, (int)left) == 0)
				return -1;
		}
	}
	return 0;
}

/* A serial port that may be a WireView. */
struct wv_candidate {
	char tty[256];		/* /dev/ttyACMn, or a -d path */
	char usb_serial[32];	/* "" if unknown */
	char usb_path[32];	/* "" if unknown */
	long order;		/* N of ttyACMn; -d paths: their position */
};

/* Overridable (-D) so the e2e test can serve fake ports from a fake tree. */
#ifndef SYS_CLASS_TTY
#define SYS_CLASS_TTY "/sys/class/tty"
#endif
#ifndef DEV_DIR
#define DEV_DIR "/dev"
#endif

/* First line of dir/name, newline stripped, into out. 0 on success. */
static int read_attr_line(const char *dir, const char *name, char *out, size_t cap)
{
	char path[PATH_MAX];
	FILE *f;

	out[0] = '\0';
	snprintf(path, sizeof(path), "%s/%s", dir, name);
	f = fopen(path, "r");
	if (!f)
		return -1;
	if (!fgets(out, (int)cap, f))
		out[0] = '\0';
	fclose(f);
	out[strcspn(out, "\r\n")] = '\0';
	return 0;
}

/*
 * The USB device a tty belongs to: from sysroot/<name> (a class link),
 * walk up the resolved sysfs path to the first directory with idVendor.
 * Fills its vendor and product ids, its serial number ("" without one) and
 * its port path, which is that directory's name ("3-4"). Returns 0, or -1
 * if the tty is not on USB.
 */
static int tty_usb_ident(const char *sysroot, const char *name,
			 char vid[16], char pid[16],
			 char *serial, size_t serial_cap,
			 char *usb_path, size_t path_cap)
{
	char link[PATH_MAX], resolved[PATH_MAX];

	snprintf(link, sizeof(link), "%s/%s", sysroot, name);
	if (!realpath(link, resolved))
		return -1;

	char *p = resolved;
	while (*p && strcmp(p, "/") != 0) {
		if (read_attr_line(p, "idVendor", vid, 16) == 0) {
			if (read_attr_line(p, "idProduct", pid, 16) < 0)
				return -1;
			read_attr_line(p, "serial", serial, serial_cap);
			const char *base = strrchr(p, '/');
			snprintf(usb_path, path_cap, "%s", base ? base + 1 : p);
			return 0;
		}
		char *slash = strrchr(p, '/');
		if (!slash || slash == p)
			break;
		*slash = '\0';
	}
	return -1;
}

/* Sort candidates by order (insertion sort; there are a handful). */
static void sort_candidates(struct wv_candidate *c, int n)
{
	for (int i = 1; i < n; i++)
		for (int j = i; j > 0 && c[j].order < c[j - 1].order; j--) {
			struct wv_candidate t = c[j];

			c[j] = c[j - 1];
			c[j - 1] = t;
		}
}

/* Every ttyACM under sysroot (SYS_CLASS_TTY) whose USB device is
 * WIREVIEW_VID:WIREVIEW_PID, by ttyACM number. Returns how many (at most
 * max), or -1 if sysroot cannot be read. */
static int scan_devices(const char *sysroot, struct wv_candidate *out, int max)
{
	DIR *d = opendir(sysroot);
	struct dirent *ent;
	int n = 0;

	if (!d)
		return -1;
	while ((ent = readdir(d)) != NULL && n < max) {
		char vid[16], pid[16];
		struct wv_candidate *c = &out[n];

		if (strncmp(ent->d_name, "ttyACM", 6) != 0)
			continue;
		if (tty_usb_ident(sysroot, ent->d_name, vid, pid,
				  c->usb_serial, sizeof(c->usb_serial),
				  c->usb_path, sizeof(c->usb_path)) < 0)
			continue;
		if (strcasecmp(vid, WIREVIEW_VID) != 0 ||
		    strcasecmp(pid, WIREVIEW_PID) != 0)
			continue;
		snprintf(c->tty, sizeof(c->tty), "%s/%s", DEV_DIR, ent->d_name);
		c->order = strtol(ent->d_name + 6, NULL, 10);
		n++;
	}
	closedir(d);
	sort_candidates(out, n);
	return n;
}

/* The -d paths that exist now, in the order given. USB serial and port
 * path are filled in when the path resolves to a ttyACM on USB. */
static int scan_user_paths(const char *sysroot, char paths[][256], int npaths,
			   struct wv_candidate *out, int max)
{
	int n = 0;

	for (int i = 0; i < npaths && n < max; i++) {
		struct wv_candidate *c = &out[n];
		char real[PATH_MAX], vid[16], pid[16];

		if (access(paths[i], F_OK) < 0)
			continue;
		memset(c, 0, sizeof(*c));
		snprintf(c->tty, sizeof(c->tty), "%s", paths[i]);
		c->order = i;
		if (realpath(paths[i], real)) {
			const char *base = strrchr(real, '/');

			base = base ? base + 1 : real;
			if (strncmp(base, "ttyACM", 6) == 0 &&
			    tty_usb_ident(sysroot, base, vid, pid,
					  c->usb_serial, sizeof(c->usb_serial),
					  c->usb_path, sizeof(c->usb_path)) < 0) {
				c->usb_serial[0] = '\0';
				c->usb_path[0] = '\0';
			}
		}
		n++;
	}
	return n;
}

/* Exclusive use of the tty (TIOCEXCL): other non-root openers get EBUSY
 * instead of sharing the byte stream. A second reader splits the device's
 * replies between the two processes, and opening the port makes the device
 * send its welcome string into ours. The flag belongs to the tty, not to
 * this fd, so a serial handover clears it for the GUI (whose .NET runtime
 * sets and clears it on each open/close) and the poll loop takes it back. */
static void serial_set_exclusive(int fd, int on)
{
	if (fd >= 0)
		ioctl(fd, on ? TIOCEXCL : TIOCNXCL);
}

/* Close the port, releasing the lock first: the tty can outlive this fd
 * (a pty while its master is open), and a non-root daemon could not
 * reopen a port it left locked. */
static void close_serial(int fd)
{
	serial_set_exclusive(fd, 0);
	close(fd);
}

/* Open serial port with WireView settings: 115200 8N1 */
static int open_serial(const char *path)
{
	int fd = open(path, O_RDWR | O_NOCTTY | O_NONBLOCK);
	if (fd < 0)
		return -1;

	/* Clear non-blocking for normal I/O */
	int flags = fcntl(fd, F_GETFL, 0);
	fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);

	struct termios tio;
	if (tcgetattr(fd, &tio) < 0) {
		close(fd);
		return -1;
	}

	cfmakeraw(&tio);
	cfsetispeed(&tio, B115200);
	cfsetospeed(&tio, B115200);
	tio.c_cflag = (tio.c_cflag & ~CSIZE) | CS8;
	tio.c_cflag &= ~(PARENB | CSTOPB);
	tio.c_cflag |= CLOCAL | CREAD;
	tio.c_cc[VMIN] = 0;
	tio.c_cc[VTIME] = 10; /* 1 second timeout */

	if (tcsetattr(fd, TCSANOW, &tio) < 0) {
		close(fd);
		return -1;
	}

	tcflush(fd, TCIOFLUSH);
	serial_set_exclusive(fd, 1);
	return fd;
}

/*
 * A WireView II frame in the Pro II layout everything else uses: the
 * reserved temperatures become absent, the tachometer is dropped. The
 * padding is not carried over: no unit of this family has been seen yet,
 * so frame_is_sane() cannot count on it being zero as on the Pro II, and
 * judges these frames by their readings alone.
 */
static void frame_from_wv2(const struct sensor_struct_wv2 *w,
			   struct sensor_struct *ss)
{
	memset(ss, 0, sizeof(*ss));
	ss->ts[0] = w->ts[0];
	ss->ts[1] = w->ts[1];
	ss->ts[2] = TS_ABSENT;
	ss->ts[3] = TS_ABSENT;
	ss->vdd = w->vdd;
	ss->fan_duty = w->fan_duty;
	memcpy(ss->pins, w->pins, sizeof(ss->pins));
	ss->total_power = w->total_power;
	ss->total_current = w->total_current;
	ss->avg_voltage = w->avg_voltage;
	ss->hpwr_cap = w->hpwr_cap;
	ss->fault_status = w->fault_status;
	ss->fault_log = w->fault_log;
}

/* Read sensor data from the device, in the Pro II layout. */
static int read_sensors(int fd, enum wv_family family, struct sensor_struct *ss)
{
	uint8_t cmd = CMD_READ_SENSOR_VALUES;

	tcflush(fd, TCIFLUSH);

	if (write(fd, &cmd, 1) != 1)
		return -1;

	if (family == WV_FAMILY_WV2) {
		struct sensor_struct_wv2 w;

		if (read_exact(fd, &w, sizeof(w), 1000) < 0)
			return -1;
		frame_from_wv2(&w, ss);
		return 0;
	}
	if (read_exact(fd, ss, sizeof(*ss), 1000) < 0)
		return -1;

	return 0;
}

/* Bytes of the device's config at its config version, or -1 when this
 * daemon does not know that layout. */
static int config_size(const struct device_info *di)
{
	if (di->family == WV_FAMILY_WV2)
		return di->config_version == 0 ? 52 : -1;
	return di->config_version == 0 ? 72 : di->config_version == 1 ? 74 : 96;
}

/* A config write must match the WireView II's layout exactly: it has no
 * older clients that send other sizes, and a Pro II config would land on
 * the wrong fields. Pro II writes pass as before. */
static int config_write_fits(const struct device_info *di, int len)
{
	return di->family != WV_FAMILY_WV2 || len == config_size(di);
}

/* The serial protocol has no framing or CRC, so a desynced read corrupts
 * arbitrary fields for one poll (a real corrupt frame in the field carried
 * fan=105, pad1=122, status=0x0607). Real frames always have zero padding
 * and a fan duty <= 100; anything else is discarded, and the next poll's
 * tcflush realigns the stream.
 *
 * Padding and fan duty alone let through a frame whose readings are
 * garbage, and one such frame is enough to spoil the energy counter for
 * good: 60 kW for a second adds 60 kJ. So the readings must also be
 * physically possible for a 12V-2x6 connector, with a wide margin: each
 * pin between -1 V and 20 V and at most 60 A (the connector is rated 9.5 A
 * per pin), and the 3.3 V rail at most 6 V. */
#define FRAME_PIN_MV_MIN   (-1000)
#define FRAME_PIN_MV_MAX   20000
#define FRAME_PIN_MA_MAX   60000u
#define FRAME_VDD_MV_MAX   6000

static int frame_is_sane(const struct sensor_struct *ss)
{
	if (ss->fan_duty > 100 || ss->_pad1 || ss->_pad2)
		return 0;
	if (ss->vdd > FRAME_VDD_MV_MAX)
		return 0;
	for (int i = 0; i < 6; i++) {
		if (ss->pins[i].voltage < FRAME_PIN_MV_MIN ||
		    ss->pins[i].voltage > FRAME_PIN_MV_MAX ||
		    ss->pins[i].current > FRAME_PIN_MA_MAX)
			return 0;
	}
	return 1;
}

/* Total power of a frame in uW: sum of the pins' mV * mA, as published
 * to hwmon. */
static int64_t frame_power_uw(const struct sensor_struct *ss)
{
	int64_t sum = 0;

	for (int i = 0; i < 6; i++)
		sum += (int64_t)ss->pins[i].voltage *
		       (int64_t)ss->pins[i].current;
	return sum;
}

#define NSEC_PER_SEC 1000000000LL

/* energy_uj += p_uw * dt_ns / 1e9, exactly (the remainder carries over in
 * d->energy_frac), saturating at INT64_MAX. Plain 64-bit arithmetic with
 * overflow checks, since 32-bit targets have no __int128:
 *   p * dt / 1e9 = p * s + a * n + (b * n) / 1e9
 * with dt = s * 1e9 + n and p = a * 1e9 + b, where b * n < 1e18. */
static void energy_add(struct wv_device *d, int64_t p_uw, int64_t dt_ns)
{
	int64_t s = dt_ns / NSEC_PER_SEC, n = dt_ns % NSEC_PER_SEC;
	int64_t a = p_uw / NSEC_PER_SEC, b = p_uw % NSEC_PER_SEC;
	int64_t add, t, bn;
	int ovf = 0;

	if (p_uw <= 0 || dt_ns <= 0 || d->energy_uj == INT64_MAX)
		return;
	ovf |= __builtin_mul_overflow(p_uw, s, &add);
	ovf |= __builtin_mul_overflow(a, n, &t);
	ovf |= __builtin_add_overflow(add, t, &add);
	bn = b * n + d->energy_frac;
	d->energy_frac = bn % NSEC_PER_SEC;
	ovf |= __builtin_add_overflow(add, bn / NSEC_PER_SEC, &add);
	ovf |= __builtin_add_overflow(d->energy_uj, add, &d->energy_uj);
	if (ovf)
		d->energy_uj = INT64_MAX;
}

/* Integrate an accepted frame's power over the time since the previous
 * accepted frame. After a gap longer than max_gap_ms (serial handover,
 * reconnect, system suspend) the step is skipped rather than attributing
 * the whole gap to this frame's power; the frame only restarts the clock. */
static void energy_accumulate(struct wv_device *d, const struct sensor_struct *ss,
			      long max_gap_ms)
{
	struct timespec now;

	clock_gettime(CLOCK_MONOTONIC, &now);
	if (d->energy_ts_valid) {
		int64_t dt_ns = (int64_t)(now.tv_sec - d->energy_ts.tv_sec) *
				NSEC_PER_SEC + (now.tv_nsec - d->energy_ts.tv_nsec);

		if (dt_ns <= (int64_t)max_gap_ms * 1000000)
			energy_add(d, frame_power_uw(ss), dt_ns);
	}
	d->energy_ts = now;
	d->energy_ts_valid = 1;
}

/* Convert sensor data to hwmon format and write it to the device's
 * hwmon instance (d->hwmon_fd). */
static int write_hwmon(struct wv_device *d, const struct sensor_struct *ss)
{
	int hwmon_fd = d->hwmon_fd;
	struct hwmon_data hd;
	int i;

	memset(&hd, 0, sizeof(hd));
	hd.magic = WIREVIEW_MAGIC;
	hd.version = WIREVIEW_VERSION;

	for (i = 0; i < 6; i++) {
		hd.voltage_mv[i] = ss->pins[i].voltage;
		hd.current_ma[i] = (int32_t)ss->pins[i].current;
		hd.pin_power_uw[i] = (int64_t)ss->pins[i].voltage *
				     (int64_t)ss->pins[i].current;
	}
	hd.total_power_uw = frame_power_uw(ss);

	for (i = 0; i < 4; i++) {
		int16_t raw = ss->ts[i];
		/* Disconnected sensors report out-of-range values */
		if (raw < -400 || raw > 2000)
			hd.temp_mc[i] = INT32_MIN;
		else
			hd.temp_mc[i] = (int32_t)raw * 100;
	}

	hd.total_current_ma = (int32_t)ss->total_current;
	hd.avg_voltage_mv = (int32_t)ss->avg_voltage;
	hd.vdd_mv = (int32_t)ss->vdd;
	hd.fan_duty = edition_has_fan(d->info.vendor_id, d->info.product_id) ?
		      ss->fan_duty : WIREVIEW_FAN_NONE;
	hd.psu_cap = ss->hpwr_cap;
	hd.fault_status = ss->fault_status;
	hd.fault_log = ss->fault_log;
	hd.energy_uj = d->energy_uj;

	if (!d->hwmon_v2) {
		if (write(hwmon_fd, &hd, sizeof(hd)) == sizeof(hd))
			return 0;
		if (errno != EINVAL)
			return -1;
		/* A module older than v3 is still loaded (e.g. upgraded
		 * package, no reboot yet): keep it fed with v2 records. */
		d->hwmon_v2 = 1;
		printf("wireviewd: hwmon module does not accept v3 records, writing v2 (no energy)\n");
		wlog("WARN", "%s: hwmon module rejected a v3 record; writing v2 until the next connect (reload wireview_hwmon for energy)",
		     d->tag);
	}
	hd.version = 2;
	if (write(hwmon_fd, &hd, HWMON_V2_SIZE) != (ssize_t)HWMON_V2_SIZE)
		return -1;

	return 0;
}

/* ---- Device info queries ---- */

/* query_device_info() result for a Thermal Grizzly product this daemon
 * does not know. info->vendor_id/product_id say which. */
#define QUERY_UNSUPPORTED (-2)

/* Read the device info into *info. Returns 0 for a supported device,
 * QUERY_UNSUPPORTED for another Thermal Grizzly product, or -1 if the
 * device did not answer or is not a WireView this daemon knows. */
static int query_device_info(int serial_fd, struct device_info *info)
{
	uint8_t cmd, buf[128];
	struct device_info *const di = info;

	memset(di, 0, sizeof(*di));

	/* CMD_READ_VENDOR_DATA (0x01): VendorDataStruct = 3 bytes
	 * (3 byte fields, Pack=4 doesn't pad since max field alignment is 1) */
	cmd = CMD_READ_VENDOR_DATA;
	tcflush(serial_fd, TCIFLUSH);
	if (write(serial_fd, &cmd, 1) != 1) return -1;
	if (read_exact(serial_fd, buf, 3, 1000) < 0) return -1;

	di->vendor_id = buf[0];
	di->product_id = buf[1];
	if (!edition_name(buf[0], buf[1]))
		return is_unsupported_tg(buf[0], buf[1]) ? QUERY_UNSUPPORTED : -1;
	di->family = edition_family(buf[0], buf[1]);

	di->fw_version = buf[2];

	/* CMD_READ_UID (0x02): 12 bytes */
	cmd = CMD_READ_UID;
	tcflush(serial_fd, TCIFLUSH);
	if (write(serial_fd, &cmd, 1) != 1) return -1;
	if (read_exact(serial_fd, di->uid, 12, 1000) < 0) return -1;

	/* CMD_READ_BUILD_INFO (0x0D): BuildStruct with Pack=4
	 * VendorData(3) + ProductName(32) + BuildInfo(32) + ProductNameLen(1) = 68 */
	cmd = CMD_READ_BUILD_INFO;
	tcflush(serial_fd, TCIFLUSH);
	if (write(serial_fd, &cmd, 1) != 1) goto done;
	if (read_exact(serial_fd, buf, 68, 1000) < 0) goto done;
	/* BuildInfo starts at offset 35 (3 + 32), 32 bytes max */
	memcpy(di->build_string, buf + 35, 32);
	di->build_string[32] = '\0';
	/* Zero everything after the first NUL so no device garbage lingers
	 * past the string. */
	{
		size_t bl = strnlen(di->build_string, 32);

		memset(di->build_string + bl, 0,
		       sizeof(di->build_string) - bl);
	}

	/* Read config version from the config struct's Version field (byte 2).
	 * Send CMD_READ_CONFIG, read first 4 bytes, extract version. */
	cmd = CMD_READ_CONFIG;
	tcflush(serial_fd, TCIFLUSH);
	if (write(serial_fd, &cmd, 1) != 1) goto done;
	if (read_exact(serial_fd, buf, 4, 1000) < 0) goto done;
	di->config_version = buf[2];

done:
	di->valid = 1;
	printf("wireviewd: %s (%02X%02X), FW v%d, config v%d\n",
	       edition_name(di->vendor_id, di->product_id),
	       di->vendor_id, di->product_id,
	       di->fw_version, di->config_version);
	return 0;
}

/* ---- Unix socket ---- */

static int setup_socket(void)
{
	int fd;
	struct sockaddr_un addr;

	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (fd < 0) return -1;

	unlink(SOCK_PATH);
	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	strncpy(addr.sun_path, SOCK_PATH, sizeof(addr.sun_path) - 1);

	if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		close(fd);
		return -1;
	}

	chmod(SOCK_PATH, 0666);

	if (listen(fd, MAX_CLIENTS) < 0) {
		close(fd);
		unlink(SOCK_PATH);
		return -1;
	}

	return fd;
}

static void cleanup_socket(int sock_fd)
{
	if (sock_fd >= 0) close(sock_fd);
	unlink(SOCK_PATH);
}

/* ---- Command socket peer privileges ---- */

/* One connected command-socket client. privileged is decided once at
 * accept time from SO_PEERCRED. The fd is non-blocking: request bytes are
 * accumulated in req[] as they arrive, and the request is dispatched only
 * once complete, so a slow or stalled peer never blocks the poll loop. */
struct client {
	int   fd;
	int   privileged;
	uid_t uid;
	unsigned long id;		/* unique per connection, never 0 */
	struct timespec last_active;	/* accept, then each complete request */
	size_t have;			/* bytes of the current request in req[] */
	struct timespec req_deadline;	/* valid while have > 0 */
	int   has_sel;			/* SELECT_DEVICE chose sel_uid */
	uint8_t sel_uid[12];
	uint8_t req[3 + CLIENT_MAX_PAYLOAD];
};

static unsigned long g_client_seq;	/* last client id handed out */

static gid_t g_wireview_gid;
static int   g_have_wireview_gid;	/* 0 => group missing, only root is privileged */

/* Resolve WIREVIEW_GROUP once at startup. */
static void resolve_wireview_group(void)
{
	struct group *gr = getgrnam(WIREVIEW_GROUP);

	if (gr) {
		g_wireview_gid = gr->gr_gid;
		g_have_wireview_gid = 1;
		return;
	}
	g_have_wireview_gid = 0;
	printf("wireviewd: group '%s' not found; privileged socket commands limited to root\n",
	       WIREVIEW_GROUP);
	wlog("INFO", "group '%s' not found; privileged socket commands (bootloader, NVM, "
	     "config write, serial suspend/resume) limited to root", WIREVIEW_GROUP);
}

/* Decide whether a peer (uid, primary gid) is privileged, given the
 * wireview group gid (have_gid == 0 => group does not exist). Supplementary
 * groups come from the group database for the uid's user name. */
static int peer_is_privileged(uid_t uid, gid_t gid, int have_gid, gid_t wv_gid)
{
	if (uid == 0)
		return 1;
	if (!have_gid)
		return 0;
	if (gid == wv_gid)
		return 1;

	struct passwd *pw = getpwuid(uid);
	if (!pw || !pw->pw_name)
		return 0;

	gid_t stackbuf[64];
	gid_t *groups = stackbuf;
	int ngroups = (int)(sizeof(stackbuf) / sizeof(stackbuf[0]));
	int ok = 0;

	if (getgrouplist(pw->pw_name, pw->pw_gid, groups, &ngroups) < 0) {
		/* ngroups now holds the required size */
		if (ngroups <= 0 || ngroups > 65536)
			return 0;
		groups = malloc((size_t)ngroups * sizeof(gid_t));
		if (!groups)
			return 0;
		if (getgrouplist(pw->pw_name, pw->pw_gid, groups, &ngroups) < 0) {
			free(groups);
			return 0;
		}
	}
	for (int i = 0; i < ngroups; i++) {
		if (groups[i] == wv_gid) {
			ok = 1;
			break;
		}
	}
	if (groups != stackbuf)
		free(groups);
	return ok;
}

/* Fetch the peer's credentials and classify it. Unknown peers are
 * unprivileged. */
static void client_init(struct client *c, int fd)
{
	struct ucred cred;
	socklen_t len = sizeof(cred);

	c->fd = fd;
	c->privileged = 0;
	c->uid = (uid_t)-1;
	c->id = ++g_client_seq;
	if (c->id == 0)
		c->id = ++g_client_seq;
	clock_gettime(CLOCK_MONOTONIC, &c->last_active);
	c->have = 0;
	c->has_sel = 0;
	if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) == 0 &&
	    len == sizeof(cred)) {
		c->uid = cred.uid;
		c->privileged = peer_is_privileged(cred.uid, cred.gid,
						   g_have_wireview_gid,
						   g_wireview_gid);
	}
}

static int cmd_is_privileged(uint8_t cmd_type)
{
	switch (cmd_type) {
	case WCMD_ENTER_BOOTLOADER:
	case WCMD_NVM_CMD:
	case WCMD_WRITE_CONFIG:
	case WCMD_SUSPEND_SERIAL:
	case WCMD_RESUME_SERIAL:
	case WCMD_RELOAD_CONFIG:
		return 1;
	default:
		return 0;
	}
}

static int send_response(int client_fd, uint8_t status,
			 const void *payload, uint16_t payload_len)
{
	uint8_t hdr[3];
	hdr[0] = status;
	hdr[1] = payload_len & 0xFF;
	hdr[2] = (payload_len >> 8) & 0xFF;

	if (write(client_fd, hdr, 3) != 3) return -1;
	if (payload_len > 0 && payload) {
		if (write(client_fd, payload, payload_len) != payload_len)
			return -1;
	}
	return 0;
}

static long client_uid(const struct client *c)
{
	return c->uid == (uid_t)-1 ? -1L : (long)c->uid;
}

/* GET_DEVICE_INFO reply: fw_version u8, config_version u8, uid[12], the
 * build string NUL-terminated, then vendor_id u8, product_id u8. The two
 * ids follow the NUL so clients that read the build string up to the
 * first NUL (GUI <= 1.2.5.0, wireviewctl <= 1.6.0) are unaffected; a
 * reply without them comes from an older daemon, which only ever
 * attached vendor 0xEF product 0x05. */
#define DEVICE_INFO_MAX (2 + 12 + sizeof(((struct device_info *)0)->build_string) + 2)

/* Fill out (DEVICE_INFO_MAX bytes) from *di; returns the length. */
static size_t device_info_reply(const struct device_info *di, uint8_t *out)
{
	size_t n = 0;
	size_t blen = strnlen(di->build_string,
			      sizeof(di->build_string) - 1) + 1;

	out[n++] = di->fw_version;
	out[n++] = di->config_version;
	memcpy(out + n, di->uid, 12);
	n += 12;
	memcpy(out + n, di->build_string, blen - 1);
	n += blen - 1;
	out[n++] = '\0';
	out[n++] = di->vendor_id;
	out[n++] = di->product_id;
	return n;
}

/*
 * LIST_DEVICES reply, format 1. All integers are single bytes; strings are
 * fixed-size fields, NUL-padded and always NUL-terminated.
 *
 *   header (3 bytes)
 *     0  format     1
 *     1  count      number of records
 *     2  rec_size   LIST_REC_SIZE (160); a later format may append fields,
 *                   so clients step by rec_size, not by 160
 *   record (rec_size bytes each, sorted by index)
 *     0   uid[12]       chip UID, raw bytes
 *     12  index         hwmon index (hwmon device wireview, wireview1, ...)
 *     13  state         0 connected, 1 connected with the serial port
 *                       handed over (SUSPEND_SERIAL), 2 disconnected
 *     14  vendor_id
 *     15  product_id
 *     16  fw_version
 *     17  config_version
 *     18  flags         bit 0: primary (where commands of a connection
 *                       without SELECT_DEVICE go); bit 1: selected by this
 *                       connection; bit 2: has its own hwmon instance
 *     19  reserved, 0
 *     20  usb_serial[16]  USB serial number ("" if unknown)
 *     36  tty[64]         serial port, e.g. "/dev/ttyACM0" (the last one
 *                         used while disconnected; cut to 63 bytes)
 *     100 usb_path[16]    USB port path, e.g. "3-4" ("" if unknown)
 *     116 build[40]       firmware build string
 *     156 reserved[4], 0
 */
#define LIST_FORMAT    1
#define LIST_REC_SIZE  160
#define LIST_MAX       (3 + MAX_DEVICES * LIST_REC_SIZE)

static void put_str(uint8_t *dst, size_t cap, const char *s)
{
	size_t n = strnlen(s, cap - 1);

	memset(dst, 0, cap);
	memcpy(dst, s, n);
}

/* Fill out (LIST_MAX bytes) for client c; returns the length. */
static size_t list_devices_reply(const struct client *c, uint8_t *out)
{
	struct wv_device *devs[MAX_DEVICES];
	struct wv_device *prim = dev_primary();
	int n = dev_sorted(devs);
	size_t len = 3;

	memset(out, 0, LIST_MAX);
	out[0] = LIST_FORMAT;
	out[1] = (uint8_t)n;
	out[2] = LIST_REC_SIZE;
	for (int i = 0; i < n; i++) {
		struct wv_device *d = devs[i];
		uint8_t *r = out + len;

		memcpy(r, d->info.uid, 12);
		r[12] = (uint8_t)d->index;
		r[13] = !dev_connected(d) ? 2 : serial_suspended(d) ? 1 : 0;
		r[14] = d->info.vendor_id;
		r[15] = d->info.product_id;
		r[16] = d->info.fw_version;
		r[17] = d->info.config_version;
		r[18] = (d == prim ? 1 : 0) |
			(c && c->has_sel && memcmp(c->sel_uid, d->info.uid, 12) == 0 ? 2 : 0) |
			(d->hwmon_fd >= 0 && d->hwmon_bound ? 4 : 0);
		put_str(r + 20, 16, d->usb_serial);
		put_str(r + 36, 64, d->tty);
		put_str(r + 100, 16, d->usb_path);
		put_str(r + 116, 40, d->info.build_string);
		len += LIST_REC_SIZE;
	}
	return len;
}

/* The device the commands of client c address: the one it selected, or
 * the primary. NULL if that device is not connected. */
static struct wv_device *client_target(const struct client *c)
{
	struct wv_device *d = c->has_sel ? dev_by_uid(c->sel_uid) : dev_primary();

	return dev_connected(d) ? d : NULL;
}

/* Execute the complete request held in c->req. */
static void handle_client_request(struct client *c)
{
	int client_fd = c->fd;
	uint8_t cmd_type = c->req[0];
	uint16_t payload_len = c->req[1] | ((uint16_t)c->req[2] << 8);
	const uint8_t *payload = c->req + 3;

	if (cmd_is_privileged(cmd_type) && !c->privileged) {
		wlog("WARN", "socket cmd 0x%02x from uid %ld denied: not root or in group '%s'",
		     cmd_type, client_uid(c), WIREVIEW_GROUP);
		send_response(client_fd, RESP_DENIED, NULL, 0);
		return;
	}

	/* Before the device check: settings do not need the device. */
	if (cmd_type == WCMD_RELOAD_CONFIG) {
		char who[48], msg[320];
		int rc;

		snprintf(who, sizeof(who), "uid %ld", client_uid(c));
		rc = reload_config(who, msg, sizeof(msg));
		send_response(client_fd, rc == 0 ? RESP_OK : RESP_ERROR,
			      msg, (uint16_t)strlen(msg));
		return;
	}

	if (cmd_type == WCMD_LIST_DEVICES) {
		uint8_t resp[LIST_MAX];
		size_t len = list_devices_reply(c, resp);

		send_response(client_fd, RESP_OK, resp, (uint16_t)len);
		return;
	}
	if (cmd_type == WCMD_SELECT_DEVICE) {
		if (payload_len == 0) {
			c->has_sel = 0;
			send_response(client_fd, RESP_OK, NULL, 0);
		} else if (payload_len != 12) {
			send_response(client_fd, RESP_ERROR, NULL, 0);
		} else if (!dev_by_uid(payload)) {
			send_response(client_fd, RESP_NO_DEVICE, NULL, 0);
		} else {
			memcpy(c->sel_uid, payload, 12);
			c->has_sel = 1;
			send_response(client_fd, RESP_OK, NULL, 0);
		}
		return;
	}

	struct wv_device *d = client_target(c);
	if (!d) {
		send_response(client_fd, RESP_NOT_CONNECTED, NULL, 0);
		return;
	}
	int serial_fd = d->serial_fd;

	if (cmd_type == WCMD_SUSPEND_SERIAL) {
		int secs = 60;
		if (payload_len >= 2)
			secs = payload[0] | ((int)payload[1] << 8);
		if (secs < 1) secs = 1;
		if (secs > 300) secs = 300;
		clock_gettime(CLOCK_MONOTONIC, &d->suspend_until);
		d->suspend_until.tv_sec += secs;
		/* This connection is not idle-closed until the handover
		 * ends (see client_idle_left()). */
		d->suspend_owner = c->id;
		/* Before the reply: the GUI opens the port as soon as it
		 * reads RESP_OK. */
		serial_set_exclusive(serial_fd, 0);
		wlog("INFO", "%s: serial suspended for %d s (GUI direct access)", d->tag, secs);
		send_response(client_fd, RESP_OK, NULL, 0);
		return;
	}
	if (cmd_type == WCMD_RESUME_SERIAL) {
		d->suspend_until.tv_sec = 0;
		d->suspend_until.tv_nsec = 0;
		d->suspend_owner = 0;
		tcflush(serial_fd, TCIFLUSH);
		serial_set_exclusive(serial_fd, 1);
		wlog("INFO", "%s: serial resumed", d->tag);
		send_response(client_fd, RESP_OK, NULL, 0);
		return;
	}
	/* While the GUI owns the port, refuse serial-touching commands; the
	 * cached GET_DEVICE_INFO is still fine. */
	if (serial_suspended(d) && cmd_type != WCMD_GET_DEVICE_INFO) {
		wlog("WARN", "%s: relay cmd 0x%02x rejected: serial suspended", d->tag, cmd_type);
		send_response(client_fd, RESP_ERROR, NULL, 0);
		return;
	}

	switch (cmd_type) {
	case WCMD_GET_DEVICE_INFO: {
		if (!d->info.valid) {
			send_response(client_fd, RESP_NOT_CONNECTED, NULL, 0);
			return;
		}
		uint8_t resp[DEVICE_INFO_MAX];
		size_t resp_len = device_info_reply(&d->info, resp);

		send_response(client_fd, RESP_OK, resp, (uint16_t)resp_len);
		break;
	}

	case WCMD_CLEAR_FAULTS: {
		if (payload_len < 4) {
			send_response(client_fd, RESP_ERROR, NULL, 0);
			return;
		}
		uint8_t cmd[5];
		cmd[0] = CMD_CLEAR_FAULTS;
		memcpy(cmd + 1, payload, 4);
		tcflush(serial_fd, TCIFLUSH);
		if (write(serial_fd, cmd, 5) == 5)
			send_response(client_fd, RESP_OK, NULL, 0);
		else
			send_response(client_fd, RESP_ERROR, NULL, 0);
		break;
	}

	case WCMD_READ_CONFIG: {
		int size;
		if (payload_len >= 2)
			size = payload[0] | ((int)payload[1] << 8);
		else
			size = config_size(&d->info);

		if (size > 512 || size < 1) {
			send_response(client_fd, RESP_ERROR, NULL, 0);
			break;
		}

		uint8_t cmd = CMD_READ_CONFIG;
		uint8_t resp[1 + 512];
		tcflush(serial_fd, TCIFLUSH);
		if (write(serial_fd, &cmd, 1) != 1) {
			send_response(client_fd, RESP_ERROR, NULL, 0);
			break;
		}
		if (read_exact(serial_fd, resp + 1, size, 2000) < 0) {
			send_response(client_fd, RESP_ERROR, NULL, 0);
			break;
		}
		resp[0] = d->info.config_version;
		send_response(client_fd, RESP_OK, resp, (uint16_t)(1 + size));
		break;
	}

	case WCMD_WRITE_CONFIG: {
		if (payload_len < 2) {
			send_response(client_fd, RESP_ERROR, NULL, 0);
			break;
		}
		/* payload[0] = config_version, payload[1..] = raw config bytes */
		int data_len = payload_len - 1;
		uint8_t frame[64];

		if (!config_write_fits(&d->info, data_len)) {
			wlog("WARN", "%s: config write of %d bytes refused: the %s takes %d",
			     d->tag, data_len, edition_name(d->info.vendor_id,
							    d->info.product_id),
			     config_size(&d->info));
			send_response(client_fd, RESP_ERROR, NULL, 0);
			break;
		}
		frame[0] = CMD_WRITE_CONFIG;

		tcflush(serial_fd, TCIFLUSH);

		int ok = 1;
		for (int offset = 0; offset < data_len && offset <= 255; offset += 62) {
			int bytes_to_write = data_len - offset;
			if (bytes_to_write > 62) bytes_to_write = 62;

			frame[1] = (uint8_t)offset;
			memcpy(frame + 2, payload + 1 + offset, bytes_to_write);

			if (write(serial_fd, frame, bytes_to_write + 2) !=
			    bytes_to_write + 2) {
				ok = 0;
				break;
			}
		}
		send_response(client_fd, ok ? RESP_OK : RESP_ERROR, NULL, 0);
		break;
	}

	case WCMD_SCREEN_CMD: {
		if (payload_len < 1) {
			send_response(client_fd, RESP_ERROR, NULL, 0);
			break;
		}
		if (d->info.family == WV_FAMILY_WV2) {
			wlog("WARN", "%s: screen command refused: the %s has no screen",
			     d->tag, edition_name(d->info.vendor_id, d->info.product_id));
			send_response(client_fd, RESP_ERROR, NULL, 0);
			break;
		}
		uint8_t cmd[2] = { CMD_SCREEN_CHANGE, payload[0] };
		tcflush(serial_fd, TCIFLUSH);
		ssize_t wr = write(serial_fd, cmd, 2);
		wlog("INFO", "%s: screen relay 0x%02x -> write=%zd", d->tag, payload[0], wr);
		if (wr == 2)
			send_response(client_fd, RESP_OK, NULL, 0);
		else
			send_response(client_fd, RESP_ERROR, NULL, 0);
		break;
	}

	case WCMD_NVM_CMD: {
		if (payload_len < 1) {
			send_response(client_fd, RESP_ERROR, NULL, 0);
			break;
		}
		uint8_t cmd[6] = { CMD_NVM_CONFIG, 0x55, 0xAA, 0x55, 0xAA,
				   payload[0] };
		tcflush(serial_fd, TCIFLUSH);
		if (write(serial_fd, cmd, 6) == 6)
			send_response(client_fd, RESP_OK, NULL, 0);
		else
			send_response(client_fd, RESP_ERROR, NULL, 0);
		break;
	}

	case WCMD_READ_BUILD: {
		int blen = (int)strlen(d->info.build_string) + 1;
		send_response(client_fd, RESP_OK, d->info.build_string,
			      (uint16_t)blen);
		break;
	}

	case WCMD_ENTER_BOOTLOADER: {
		uint8_t cmd = CMD_BOOTLOADER;
		tcflush(serial_fd, TCIFLUSH);
		if (write(serial_fd, &cmd, 1) == 1)
			send_response(client_fd, RESP_OK, NULL, 0);
		else
			send_response(client_fd, RESP_ERROR, NULL, 0);
		break;
	}

	default:
		send_response(client_fd, RESP_ERROR, NULL, 0);
		break;
	}
}

/* Bytes the current request needs in total: the header, plus the payload
 * once the header is in. */
static size_t client_need(const struct client *c)
{
	if (c->have < 3)
		return 3;
	return 3 + (size_t)(c->req[1] | ((uint16_t)c->req[2] << 8));
}

/* Called on POLLIN: read what the client has sent without blocking and
 * dispatch the request once it is complete. The request deadline starts
 * at its first POLLIN; main() drops clients that miss it. Returns -1 if
 * the client should be closed (EOF or read error), else 0. */
static int client_read(struct client *c)
{
	if (c->have == 0)
		deadline_in(&c->req_deadline, CLIENT_REQ_TIMEOUT_MS);

	while (c->have < client_need(c)) {
		ssize_t r = read(c->fd, c->req + c->have,
				 client_need(c) - c->have);
		if (r == 0)
			return -1;
		if (r < 0) {
			if (errno == EINTR)
				continue;
			if (errno == EAGAIN || errno == EWOULDBLOCK)
				return 0;	/* rest comes on a later POLLIN */
			return -1;
		}
		c->have += (size_t)r;

		if (c->have == 3 && client_need(c) - 3 > CLIENT_MAX_PAYLOAD) {
			/* Oversized: refuse without reading the payload. */
			c->have = 0;
			send_response(c->fd, RESP_ERROR, NULL, 0);
			return 0;
		}
	}

	handle_client_request(c);
	c->have = 0;
	clock_gettime(CLOCK_MONOTONIC, &c->last_active);
	return 0;
}

/* a - b in milliseconds. */
static long ts_diff_ms(const struct timespec *a, const struct timespec *b)
{
	return (a->tv_sec - b->tv_sec) * 1000L +
	       (a->tv_nsec - b->tv_nsec) / 1000000L;
}

/* Milliseconds left of the unexpired serial handovers client c holds
 * (the longest, if several), or 0 if it holds none at now. */
static long client_handover_left(const struct client *c,
				 const struct timespec *now)
{
	long left = 0;

	for (int i = 0; i < MAX_DEVICES; i++) {
		const struct wv_device *d = &g_devs[i];
		long l;

		if (!d->used || d->suspend_owner != c->id ||
		    d->suspend_until.tv_sec == 0)
			continue;
		l = ts_diff_ms(&d->suspend_until, now);
		if (l > left)
			left = l;
	}
	return left;
}

/* Is client c holding an unexpired serial handover at now? */
static int client_holds_handover(const struct client *c,
				 const struct timespec *now)
{
	return client_handover_left(c, now) > 0;
}

/* Milliseconds from now until client c is closed as idle (<= 0: due).
 * LONG_MAX while a request is in flight: CLIENT_REQ_TIMEOUT_MS governs
 * it then, and the idle clock restarts once the request completes. The
 * client that requested a serial handover is kept at least until the
 * handover ends: the GUI re-arms it only every 60 s, as long as
 * CLIENT_IDLE_S itself. */
static long client_idle_left(const struct client *c, const struct timespec *now)
{
	if (c->have > 0)
		return LONG_MAX;

	long left = CLIENT_IDLE_S * 1000L - ts_diff_ms(now, &c->last_active);

	long hold = client_handover_left(c, now);

	if (hold > 0 && hold > left)
		left = hold;
	return left;
}

/* The client a new connection replaces when all MAX_CLIENTS slots are
 * taken: the one idle longest, leaving out a client with a request in
 * flight and the one holding the serial handover. -1 if none qualifies. */
static int client_evict_pick(const struct client *cl, int n,
			     const struct timespec *now)
{
	int pick = -1;

	for (int i = 0; i < n; i++) {
		if (cl[i].have > 0 || client_holds_handover(&cl[i], now))
			continue;
		if (pick < 0 ||
		    cl[i].last_active.tv_sec < cl[pick].last_active.tv_sec ||
		    (cl[i].last_active.tv_sec == cl[pick].last_active.tv_sec &&
		     cl[i].last_active.tv_nsec < cl[pick].last_active.tv_nsec))
			pick = i;
	}
	return pick;
}

/* Close client i and move the last client into its slot. */
static void client_remove(struct client *cl, int *n, int i)
{
	close(cl[i].fd);
	cl[i] = cl[--*n];
	cl[*n].fd = -1;
}

/* ---- HTTP /sensors publisher (read-only LAN exposure) ---- */

static int psu_cap_watts(uint8_t cap)
{
	switch (cap) {
	case 0: return 600;
	case 1: return 450;
	case 2: return 300;
	case 3: return 150;
	default: return 0;
	}
}

/*
 * Escape a string for use inside a JSON string literal. Escapes '"' and '\\',
 * writes control characters (< 0x20) as \\u00XX, and replaces every byte
 * >= 0x80 with '?'. The inputs (hostname, firmware build string) are ASCII
 * in practice, so dropping non-ASCII is simpler than validating UTF-8 and
 * still guarantees valid JSON. Output is always NUL-terminated and never
 * ends in a partial escape sequence.
 */
static void json_escape(const char *in, char *out, size_t cap)
{
	size_t o = 0;

	if (cap == 0)
		return;
	for (; *in; in++) {
		unsigned char c = (unsigned char)*in;
		char esc[8];
		size_t n;

		if (c == '"' || c == '\\') {
			esc[0] = '\\';
			esc[1] = (char)c;
			n = 2;
		} else if (c < 0x20) {
			snprintf(esc, sizeof(esc), "\\u%04x", c);
			n = 6;
		} else if (c >= 0x80) {
			esc[0] = '?';
			n = 1;
		} else {
			esc[0] = (char)c;
			n = 1;
		}
		if (o + n >= cap)
			break;
		memcpy(out + o, esc, n);
		o += n;
	}
	out[o] = '\0';
}

/* Fixed-size output buffer; once a write does not fit, overflow is set
 * and later writes are ignored, so the caller never sends a torn body. */
struct outbuf {
	char   *p;
	size_t  cap;
	size_t  len;
	int     overflow;
};

static void __attribute__((format(printf, 2, 3)))
ob_printf(struct outbuf *b, const char *fmt, ...)
{
	va_list ap;
	int n;

	if (b->overflow)
		return;
	va_start(ap, fmt);
	n = vsnprintf(b->p + b->len, b->cap - b->len, fmt, ap);
	va_end(ap);
	if (n < 0 || (size_t)n >= b->cap - b->len) {
		b->overflow = 1;
		return;
	}
	b->len += (size_t)n;
}

/* One device of the GET /sensors "devices" array, appended to out. */
static void sensors_json_device(struct outbuf *b, const struct wv_device *d,
				const char *ts)
{
	const struct sensor_struct *last = &d->last;
	char build_js[33 * 6];
	json_escape(d->info.build_string, build_js, sizeof(build_js));

	/* hwRev as the Thermal Grizzly client formats it: vendor and
	 * product id, two uppercase hex digits each (EF05, EF06). */
	const char *edition = edition_name(d->info.vendor_id, d->info.product_id);
	char name_js[64 * 6];
	json_escape(edition ? edition : "WireView Pro II", name_js, sizeof(name_js));

	double pv[6], pc[6], sum_p = 0, sum_c = 0;
	for (int i = 0; i < 6; i++) {
		pv[i] = last->pins[i].voltage / 1000.0;
		pc[i] = last->pins[i].current / 1000.0;
		sum_p += pv[i] * pc[i];
		sum_c += pc[i];
	}
	/* Out-of-range readings (sensor disconnected) are sent as -100.0,
	 * what the device itself reports and the desktop app publishes, not
	 * null: the app's WireViewSensorDto declares TempInC/TempOutC/Ext1C/
	 * Ext2C as plain (non-nullable) double, so null would fail
	 * deserialization there. The app and wireviewctl top read anything
	 * at or below -100 / -40 as absent. */
	double t[4];
	for (int i = 0; i < 4; i++) {
		int16_t raw = last->ts[i];
		t[i] = (raw < -400 || raw > 2000) ? -100.0 : raw / 10.0;
	}

	ob_printf(b,
		"{\"id\":\"%s\",\"name\":\"%s\",\"connected\":true,"
		"\"hwRev\":\"%02X%02X\",\"fwVer\":\"%d\",\"buildString\":\"%s\",\"timestamp\":\"%s\","
		"\"pinVoltage\":[%.3f,%.3f,%.3f,%.3f,%.3f,%.3f],"
		"\"pinCurrent\":[%.3f,%.3f,%.3f,%.3f,%.3f,%.3f],"
		"\"tempInC\":%.1f,\"tempOutC\":%.1f,\"ext1C\":%.1f,\"ext2C\":%.1f,"
		"\"psuCapW\":%d,",
		d->uid_hex, name_js, d->info.vendor_id, d->info.product_id,
		d->info.fw_version, build_js, ts,
		pv[0], pv[1], pv[2], pv[3], pv[4], pv[5],
		pc[0], pc[1], pc[2], pc[3], pc[4], pc[5],
		t[0], t[1], t[2], t[3],
		psu_cap_watts(last->hpwr_cap));
	/* No "fan" for a device without one; clients read a missing key as
	 * no fan (the app's int Fan defaults to 0). */
	if (edition_has_fan(d->info.vendor_id, d->info.product_id))
		ob_printf(b, "\"fan\":%d,", last->fan_duty);
	ob_printf(b,
		"\"faultStatus\":%u,\"faultLog\":%u,"
		"\"sumCurrentA\":%.3f,\"sumPowerW\":%.3f,\"energyJ\":%.3f}",
		last->fault_status, last->fault_log,
		sum_c, sum_p, d->energy_uj / 1e6);
}

/*
 * Build the GET /sensors JSON body. Matches the WireViewSensorDto schema the
 * desktop app consumes (camelCase; UID is uppercase hex to match the app).
 * One entry per connected device that has sent a frame, by index, so a
 * consumer that reads devices[0] gets the primary. Returns the length, or
 * -1 if it did not fit.
 */
static int build_sensors_json(char *out, size_t cap)
{
	struct outbuf b = { .p = out, .cap = cap };
	struct wv_device *devs[MAX_DEVICES];
	int n = dev_sorted(devs), first = 1;

	char host[64] = "wireview";
	gethostname(host, sizeof(host) - 1);
	char host_js[sizeof(host) * 6];
	json_escape(host, host_js, sizeof(host_js));

	char ts[32];
	time_t now = time(NULL);
	struct tm tmv;
	gmtime_r(&now, &tmv);
	strftime(ts, sizeof(ts), "%Y-%m-%dT%H:%M:%SZ", &tmv);

	/* No device / no frame yet -> empty list so consumers drop it. */
	ob_printf(&b, "{\"host\":\"%s\",\"appVersion\":\"wireviewd\",\"devices\":[",
		  host_js);
	for (int i = 0; i < n; i++) {
		if (!dev_connected(devs[i]) || !devs[i]->have_last ||
		    !devs[i]->info.valid)
			continue;
		if (!first)
			ob_printf(&b, ",");
		first = 0;
		sensors_json_device(&b, devs[i], ts);
	}
	ob_printf(&b, "]}");
	return b.overflow ? -1 : (int)b.len;
}

/* ---- HTTP /metrics (Prometheus text exposition format 0.0.4) ---- */

/*
 * Escape a Prometheus label value: backslash, double quote and newline
 * are escaped as the format requires; other control characters and every
 * byte >= 0x80 become '?', as json_escape() does. Output is always
 * NUL-terminated and never ends in a partial escape sequence.
 */
static void prom_escape(const char *in, char *out, size_t cap)
{
	size_t o = 0;

	if (cap == 0)
		return;
	for (; *in; in++) {
		unsigned char c = (unsigned char)*in;
		char esc[2];
		size_t n = 1;

		if (c == '"' || c == '\\') {
			esc[0] = '\\';
			esc[1] = (char)c;
			n = 2;
		} else if (c == '\n') {
			esc[0] = '\\';
			esc[1] = 'n';
			n = 2;
		} else if (c < 0x20 || c >= 0x80) {
			esc[0] = '?';
		} else {
			esc[0] = (char)c;
		}
		if (o + n >= cap)
			break;
		memcpy(out + o, esc, n);
		o += n;
	}
	out[o] = '\0';
}

static void prom_family(struct outbuf *b, const char *name, const char *type,
			const char *help)
{
	ob_printf(b, "# HELP %s %s\n# TYPE %s %s\n", name, help, name, type);
}

/* Fault bits 0..5 of fault_status, as wireview_fault_active{fault=...}. */
static const char * const fault_names[] = {
	"chip_over_temp", "sensor_over_temp", "over_current",
	"wire_over_current", "over_power", "current_imbalance",
};

/* Is d reporting: connected, with an accepted frame? */
static int dev_up(const struct wv_device *d)
{
	return dev_connected(d) && d->have_last && d->info.valid;
}

/* Build the GET /metrics body from the latest accepted frames, every
 * series labelled device="<UID>". Each family is written once, with one
 * sample per device that is up (Prometheus wants a family's samples
 * together). wireview_up has a sample for every device this run has seen,
 * 0 while it is gone, so its series stays the same across a blip; with no
 * device ever seen it is a bare "wireview_up 0". Returns 0, or -1 if the
 * body did not fit. */
static int build_metrics(struct outbuf *b)
{
	static const char * const temp_names[4] = {
		"onboard_in", "onboard_out", "external_1", "external_2",
	};
	struct wv_device *devs[MAX_DEVICES];
	int n = dev_sorted(devs), nup = 0, k, i;
	char dev[MAX_DEVICES][40];

	for (k = 0; k < n; k++) {
		if (devs[k]->uid_hex[0])
			snprintf(dev[k], sizeof(dev[k]), "device=\"%s\"", devs[k]->uid_hex);
		else
			dev[k][0] = '\0';
		nup += dev_up(devs[k]);
	}

	prom_family(b, "wireview_up", "gauge",
		    "1 if the device is connected and reporting, else 0.");
	if (n == 0)
		ob_printf(b, "wireview_up 0\n");
	for (k = 0; k < n; k++) {
		if (dev[k][0])
			ob_printf(b, "wireview_up{%s} %d\n", dev[k], dev_up(devs[k]));
		else
			ob_printf(b, "wireview_up %d\n", dev_up(devs[k]));
	}
	if (!nup)
		return b->overflow ? -1 : 0;

#define EACH_UP for (k = 0; k < n; k++) if (dev_up(devs[k]))
#define L (&devs[k]->last)
	prom_family(b, "wireview_pin_voltage_volts", "gauge",
		    "Voltage per 12V-2x6 pin.");
	EACH_UP for (i = 0; i < 6; i++)
		ob_printf(b, "wireview_pin_voltage_volts{%s,pin=\"%d\"} %.3f\n",
			  dev[k], i + 1, L->pins[i].voltage / 1000.0);
	prom_family(b, "wireview_pin_current_amps", "gauge",
		    "Current per 12V-2x6 pin.");
	EACH_UP for (i = 0; i < 6; i++)
		ob_printf(b, "wireview_pin_current_amps{%s,pin=\"%d\"} %.3f\n",
			  dev[k], i + 1, L->pins[i].current / 1000.0);
	prom_family(b, "wireview_pin_power_watts", "gauge",
		    "Power per 12V-2x6 pin.");
	EACH_UP for (i = 0; i < 6; i++)
		ob_printf(b, "wireview_pin_power_watts{%s,pin=\"%d\"} %.3f\n",
			  dev[k], i + 1,
			  (double)L->pins[i].voltage *
			  (double)L->pins[i].current / 1e6);

	prom_family(b, "wireview_power_watts", "gauge",
		    "Total power, sum of the pins.");
	EACH_UP ob_printf(b, "wireview_power_watts{%s} %.3f\n",
			  dev[k], (double)frame_power_uw(L) / 1e6);
	prom_family(b, "wireview_current_amps", "gauge",
		    "Total current reported by the device.");
	EACH_UP ob_printf(b, "wireview_current_amps{%s} %.3f\n",
			  dev[k], L->total_current / 1000.0);
	prom_family(b, "wireview_voltage_average_volts", "gauge",
		    "Average pin voltage reported by the device.");
	EACH_UP ob_printf(b, "wireview_voltage_average_volts{%s} %.3f\n",
			  dev[k], L->avg_voltage / 1000.0);
	prom_family(b, "wireview_vdd_volts", "gauge",
		    "Device supply voltage.");
	EACH_UP ob_printf(b, "wireview_vdd_volts{%s} %.3f\n", dev[k], L->vdd / 1000.0);

	prom_family(b, "wireview_temperature_celsius", "gauge",
		    "Temperatures; disconnected sensors are omitted.");
	EACH_UP for (i = 0; i < 4; i++) {
		int16_t raw = L->ts[i];

		/* Disconnected sensors report out-of-range values */
		if (raw < -400 || raw > 2000)
			continue;
		ob_printf(b, "wireview_temperature_celsius{%s,sensor=\"%s\"} %.1f\n",
			  dev[k], temp_names[i], raw / 10.0);
	}

	prom_family(b, "wireview_fan_duty_ratio", "gauge",
		    "Fan duty cycle, 0 to 1; devices without a fan are omitted.");
	EACH_UP if (edition_has_fan(devs[k]->info.vendor_id, devs[k]->info.product_id))
		ob_printf(b, "wireview_fan_duty_ratio{%s} %.2f\n",
			  dev[k], L->fan_duty / 100.0);
	prom_family(b, "wireview_psu_cap_watts", "gauge",
		    "PSU power capability from the sideband pins (0 = unknown).");
	EACH_UP ob_printf(b, "wireview_psu_cap_watts{%s} %d\n",
			  dev[k], psu_cap_watts(L->hpwr_cap));

	prom_family(b, "wireview_fault_status", "gauge",
		    "Active fault bitmask (debounced).");
	EACH_UP ob_printf(b, "wireview_fault_status{%s} %u\n", dev[k], L->fault_status);
	prom_family(b, "wireview_fault_log", "gauge",
		    "Latched fault bitmask (debounced).");
	EACH_UP ob_printf(b, "wireview_fault_log{%s} %u\n", dev[k], L->fault_log);
	prom_family(b, "wireview_fault_active", "gauge",
		    "1 while the fault is active (fault_status bits 0-5).");
	EACH_UP for (i = 0; i < 6; i++)
		ob_printf(b, "wireview_fault_active{%s,fault=\"%s\"} %d\n",
			  dev[k], fault_names[i], (L->fault_status >> i) & 1);

	prom_family(b, "wireview_energy_joules_total", "counter",
		    "Energy delivered since wireviewd started.");
	EACH_UP ob_printf(b, "wireview_energy_joules_total{%s} %.6f\n",
			  dev[k], (double)devs[k]->energy_uj / 1e6);

	prom_family(b, "wireview_firmware_info", "gauge",
		    "Firmware version and build string, product id and edition.");
	EACH_UP {
		const struct device_info *di = &devs[k]->info;
		char build[33 * 2 + 1];
		prom_escape(di->build_string, build, sizeof(build));
		const char *ed = edition_name(di->vendor_id, di->product_id);
		char edition[64 * 2 + 1];
		prom_escape(ed ? ed : "", edition, sizeof(edition));
		ob_printf(b, "wireview_firmware_info{%s,version=\"%d\",build=\"%s\","
			  "product=\"%02X%02X\",edition=\"%s\"} 1\n",
			  dev[k], di->fw_version, build,
			  di->vendor_id, di->product_id, edition);
	}
#undef EACH_UP
#undef L

	return b->overflow ? -1 : 0;
}

/* Open a listening socket on sa. Returns the fd, or -1 with errno set. */
static int listen_on(const struct sockaddr *sa, socklen_t len)
{
	int fd = socket(sa->sa_family, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (fd < 0) return -1;

	int yes = 1, no = 0;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
	/* Dual-stack: IPv4 peers of an IPv6 socket arrive v4-mapped. */
	if (sa->sa_family == AF_INET6)
		setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &no, sizeof(no));

	if (bind(fd, sa, len) < 0 || listen(fd, 8) < 0) {
		int e = errno;

		close(fd);
		errno = e;
		return -1;
	}
	return fd;
}

/*
 * Open the LAN listener on bind= (a numeric IPv4 or IPv6 address) or, by
 * default, on every address: [::] dual-stack, falling back to 0.0.0.0 when
 * the host has no IPv6. desc receives the address for messages. Returns
 * the fd, or -1 with errno set. A bind= value that is not a numeric
 * address fails the listener rather than widening it to all addresses.
 */
static int setup_http(char *desc, size_t desc_len)
{
	int fd;

	if (g_bind_addr[0]) {
		struct addrinfo hints, *res;
		char port[8];
		int rc;

		if (strchr(g_bind_addr, ':'))
			snprintf(desc, desc_len, "[%s]:%d", g_bind_addr, g_http_port);
		else
			snprintf(desc, desc_len, "%s:%d", g_bind_addr, g_http_port);

		memset(&hints, 0, sizeof(hints));
		hints.ai_family = AF_UNSPEC;
		hints.ai_socktype = SOCK_STREAM;
		hints.ai_flags = AI_NUMERICHOST | AI_NUMERICSERV | AI_PASSIVE;
		snprintf(port, sizeof(port), "%d", g_http_port);
		rc = getaddrinfo(g_bind_addr, port, &hints, &res);
		if (rc != 0) {
			fprintf(stderr, "wireviewd: bind=%s is not a numeric IPv4/IPv6 address (%s)\n",
				g_bind_addr, gai_strerror(rc));
			errno = EINVAL;
			return -1;
		}
		fd = listen_on(res->ai_addr, res->ai_addrlen);
		freeaddrinfo(res);
		return fd;
	}

	struct sockaddr_in6 a6;
	memset(&a6, 0, sizeof(a6));
	a6.sin6_family = AF_INET6;
	a6.sin6_addr = in6addr_any;
	a6.sin6_port = htons((uint16_t)g_http_port);
	snprintf(desc, desc_len, "[::]:%d", g_http_port);
	fd = listen_on((struct sockaddr *)&a6, sizeof(a6));
	if (fd >= 0 || (errno != EAFNOSUPPORT && errno != EPROTONOSUPPORT &&
			errno != EADDRNOTAVAIL))
		return fd;

	/* No IPv6 on this host (ipv6.disable=1 or a sandbox without
	 * AF_INET6): IPv4 only. */
	struct sockaddr_in a4;
	memset(&a4, 0, sizeof(a4));
	a4.sin_family = AF_INET;
	a4.sin_addr.s_addr = htonl(INADDR_ANY);
	a4.sin_port = htons((uint16_t)g_http_port);
	snprintf(desc, desc_len, "0.0.0.0:%d", g_http_port);
	return listen_on((struct sockaddr *)&a4, sizeof(a4));
}

/* Numeric peer address for the audit log. IPv4 clients of the dual-stack
 * listener arrive v4-mapped (::ffff:a.b.c.d) and are shown as plain IPv4. */
static void peer_ip(const struct sockaddr_storage *ss, socklen_t len,
		    char *out, size_t outlen)
{
	snprintf(out, outlen, "?");
	if (ss->ss_family == AF_INET6) {
		const struct sockaddr_in6 *s6 = (const struct sockaddr_in6 *)ss;

		if (IN6_IS_ADDR_V4MAPPED(&s6->sin6_addr)) {
			if (!inet_ntop(AF_INET, &s6->sin6_addr.s6_addr[12],
				       out, (socklen_t)outlen))
				snprintf(out, outlen, "?");
			return;
		}
	}
	if (getnameinfo((const struct sockaddr *)ss, len, out, (socklen_t)outlen,
			NULL, 0, NI_NUMERICHOST) != 0)
		snprintf(out, outlen, "?");
}

/* ---- Daily-rotating audit log ---- */
#ifndef LOG_DIR
#define LOG_DIR "/var/log/wireview"
#endif

static FILE *g_logf;
static char  g_log_day[11];   /* YYYY-MM-DD of the currently open file */

/* Remove wireviewd-YYYY-MM-DD.log files older than g_log_retain_days (0 = keep all). */
static void prune_old_logs(void)
{
	if (g_log_retain_days <= 0) return;
	time_t cutoff_t = time(NULL) - (time_t)g_log_retain_days * 86400;
	struct tm tmv;
	char cutoff[11];
	localtime_r(&cutoff_t, &tmv);
	strftime(cutoff, sizeof(cutoff), "%Y-%m-%d", &tmv);

	DIR *d = opendir(LOG_DIR);
	if (!d) return;
	struct dirent *e;
	while ((e = readdir(d))) {
		if (strncmp(e->d_name, "wireviewd-", 10) != 0) continue;
		if (strncmp(e->d_name + 10, cutoff, 10) < 0) {
			char path[300];
			snprintf(path, sizeof(path), "%s/%s", LOG_DIR, e->d_name);
			unlink(path);
		}
	}
	closedir(d);
}

/* Append a timestamped line to today's log, rotating to a new file each day. */
static void wlog(const char *level, const char *fmt, ...)
{
	time_t now = time(NULL);
	struct tm tmv;
	localtime_r(&now, &tmv);
	char day[11];
	strftime(day, sizeof(day), "%Y-%m-%d", &tmv);

	if (!g_logf || strcmp(day, g_log_day) != 0) {
		if (g_logf) fclose(g_logf);
		mkdir(LOG_DIR, 0750);
		char path[300];
		snprintf(path, sizeof(path), "%s/wireviewd-%s.log", LOG_DIR, day);
		g_logf = fopen(path, "a");
		snprintf(g_log_day, sizeof(g_log_day), "%s", day);
		prune_old_logs();
	}
	if (!g_logf) return;

	char tsb[32];
	strftime(tsb, sizeof(tsb), "%Y-%m-%dT%H:%M:%S", &tmv);
	fprintf(g_logf, "%s [%s] ", tsb, level);
	va_list ap;
	va_start(ap, fmt);
	vfprintf(g_logf, fmt, ap);
	va_end(ap);
	fputc('\n', g_logf);
	fflush(g_logf);
}

/* ---- Write-command auth + relay (HTTP POST /command) ---- */

static int truthy(const char *s)
{
	return s && (s[0] == '1' || s[0] == 't' || s[0] == 'T' || s[0] == 'y' || s[0] == 'Y');
}

/* The daemon settings in CONFIG_PATH (/etc/wireview/config). */
struct wv_config {
	int  remote_enabled;	/* LAN listener on */
	int  port;		/* listener port */
	char bind[192];		/* numeric listen address; empty = all */
	char secret[128];	/* HMAC secret; empty = remote writes refused */
	int  log_days;		/* audit-log retention; 0 = keep all */
};

/*
 * Parse path into *c. The file holds "key=value" lines: "remote_enabled=0|1"
 * gates the listener (default OFF, so no port is opened unless explicitly
 * enabled), "port=" and "bind=" (numeric address, default all) place it,
 * "secret=<passphrase>" sets the write secret and "log_days=" the audit-log
 * retention; a bare line is taken as the secret (backward compatible). The
 * first non-empty secret wins, a later line of any other key replaces an
 * earlier one, and a key the file does not set keeps its default (so a
 * reload after deleting a line goes back to the default). $WIREVIEW_LISTEN
 * and $WIREVIEW_SECRET override the file. An empty secret leaves writes
 * refused (403) even when the listener is on.
 *
 * Returns 0, or -1 with errno set when the file could not be opened; *c
 * then holds the defaults plus the environment overrides.
 */
static int config_read(const char *path, struct wv_config *c)
{
	int rc = 0;

	memset(c, 0, sizeof(*c));
	c->port = HTTP_PORT;
	c->log_days = 14;

	FILE *f = fopen(path, "r");
	if (f) {
		char line[192];
		while (fgets(line, sizeof(line), f)) {
			size_t n = strlen(line);
			while (n && (line[n - 1] == '\n' || line[n - 1] == '\r' ||
				     line[n - 1] == ' ' || line[n - 1] == '\t'))
				line[--n] = '\0';

			char *p = line;
			while (*p == ' ' || *p == '\t') p++;
			if (*p == '#' || *p == '\0') continue;

			char *eq = strchr(p, '=');
			if (eq) {
				/* "key = value": trim blanks on both sides of '='. */
				char *kend = eq;
				while (kend > p && (kend[-1] == ' ' || kend[-1] == '\t'))
					kend--;
				*kend = '\0';
				char *val = eq + 1;
				while (*val == ' ' || *val == '\t') val++;
				if (strcmp(p, "remote_enabled") == 0)
					c->remote_enabled = truthy(val);
				else if (strcmp(p, "secret") == 0 && !c->secret[0])
					snprintf(c->secret, sizeof(c->secret), "%s", val);
				else if (strcmp(p, "bind") == 0)
					snprintf(c->bind, sizeof(c->bind), "%s", val);
				else if (strcmp(p, "log_days") == 0)
					c->log_days = atoi(val);
				else if (strcmp(p, "port") == 0) {
					int pp = atoi(val);
					if (pp > 0 && pp < 65536) c->port = pp;
				}
			} else if (!c->secret[0]) {
				snprintf(c->secret, sizeof(c->secret), "%s", p);
			}
		}
		explicit_bzero(line, sizeof(line));
		fclose(f);
	} else {
		rc = -1;
	}

	/* Environment overrides win over the file. */
	int e = errno;
	const char *env = getenv("WIREVIEW_SECRET");
	if (env && env[0])
		snprintf(c->secret, sizeof(c->secret), "%s", env);
	const char *listen = getenv("WIREVIEW_LISTEN");
	if (listen)
		c->remote_enabled = truthy(listen);
	errno = e;
	return rc;
}

/* Make *c the running settings. The listener is not touched here: main()
 * opens it at start, reload_config() reconciles it. */
static void config_apply(const struct wv_config *c)
{
	g_http_enabled = c->remote_enabled;
	g_http_port = c->port;
	snprintf(g_bind_addr, sizeof(g_bind_addr), "%s", c->bind);
	snprintf(g_secret, sizeof(g_secret), "%s", c->secret);
	/* wlog() prunes with the current value at every day rotation, so a
	 * new retention needs no restart either. */
	g_log_retain_days = c->log_days;
}

/* Start-up read of CONFIG_PATH. A missing file means the defaults, as it
 * always has. */
static void load_config(void)
{
	struct wv_config c;

	if (config_read(CONFIG_PATH, &c) < 0 && errno != ENOENT)
		fprintf(stderr, "wireviewd: warning: cannot read %s: %s; using the defaults\n",
			CONFIG_PATH, strerror(errno));
	config_apply(&c);
	explicit_bzero(&c, sizeof(c));
}

/* What a reload does with the LAN listener. */
enum {
	LISTENER_KEEP,		/* leave it as it is (open or closed) */
	LISTENER_OPEN,		/* close the old one, if any, and open anew */
	LISTENER_CLOSE,		/* close it */
};

/* listening: a listener is open, on cur_port and cur_bind. It is reopened
 * only when its address changes or it is not open (a listener that failed
 * to open is retried), so a reload that leaves the listener settings alone
 * never drops it. Connections already accepted are sockets of their own
 * and are not affected either way. */
static int listener_plan(int listening, int cur_port, const char *cur_bind,
			 const struct wv_config *c)
{
	if (!c->remote_enabled)
		return listening ? LISTENER_CLOSE : LISTENER_KEEP;
	if (!listening || c->port != cur_port || strcmp(c->bind, cur_bind) != 0)
		return LISTENER_OPEN;
	return LISTENER_KEEP;
}

/*
 * Re-read CONFIG_PATH and apply it to the running daemon (SIGHUP and
 * WCMD_RELOAD_CONFIG; who names the requester for the log). The secret and
 * log_days take effect at once and the listener is reconciled through
 * listener_plan(). The outcome goes to msg ("listener on [::]:9876",
 * "listener off", "listener on X failed: ...") and to one INFO line in
 * the log. A file that cannot be read changes nothing: the previous
 * settings stay. Returns 0, or -1 when the file could not be read or the
 * listener could not be opened.
 */
static int reload_config(const char *who, char *msg, size_t cap)
{
	struct wv_config c;
	int rc = 0;

	if (config_read(CONFIG_PATH, &c) < 0) {
		snprintf(msg, cap, "cannot read %s: %s; previous settings kept",
			 CONFIG_PATH, strerror(errno));
		explicit_bzero(&c, sizeof(c));
		wlog("WARN", "config reload (%s): %s", who, msg);
		fprintf(stderr, "wireviewd: config reload: %s\n", msg);
		return -1;
	}

	int plan = listener_plan(g_http_fd >= 0, g_http_port, g_bind_addr, &c);

	config_apply(&c);
	explicit_bzero(&c, sizeof(c));

	if (plan != LISTENER_KEEP && g_http_fd >= 0) {
		close(g_http_fd);
		g_http_fd = -1;
	}
	if (plan == LISTENER_OPEN) {
		g_http_fd = setup_http(g_listen_desc, sizeof(g_listen_desc));
		if (g_http_fd < 0) {
			snprintf(msg, cap, "listener on %s failed: %s",
				 g_listen_desc, strerror(errno));
			deadline_in(&g_listen_retry, LISTEN_RETRY_MS);
			rc = -1;
		}
	}
	if (rc == 0) {
		if (g_http_fd >= 0)
			snprintf(msg, cap, "listener on %s", g_listen_desc);
		else
			snprintf(msg, cap, "listener off");
	}
	wlog("INFO", "config reloaded: %s (%s)", msg, who);
	printf("wireviewd: config reloaded: %s; remote writes %s\n", msg,
	       g_secret[0] ? "enabled (secret set)" : "disabled (no secret)");
	return rc;
}

/* Case-insensitive HTTP header value extraction. Returns 1 if found. */
static int http_header(const char *req, const char *name, char *out, size_t outsz)
{
	char key[64];
	snprintf(key, sizeof(key), "\r\n%s:", name);
	const char *p = strcasestr(req, key);
	if (!p) return 0;
	p += strlen(key);
	while (*p == ' ' || *p == '\t') p++;
	size_t i = 0;
	while (*p && *p != '\r' && *p != '\n' && i < outsz - 1)
		out[i++] = *p++;
	out[i] = '\0';
	return 1;
}

/* ---- tiny JSON readers for our flat, controlled command schema ---- */

static const char *json_ws(const char *p)
{
	while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
		p++;
	return p;
}

/* p is at an opening '"'. Returns the byte after the closing quote, or
 * NULL if the string is not terminated. A backslash escapes the next
 * byte, whatever it is. */
static const char *json_skip_str(const char *p)
{
	for (p++; *p; p++) {
		if (*p == '\\') {
			if (!*++p)
				return NULL;
		} else if (*p == '"') {
			return p + 1;
		}
	}
	return NULL;
}

/* Skip the value at p: a string, an object or array (by depth, with the
 * strings inside skipped, so no brace or quote in them counts), or a
 * scalar up to the next ',', '}', ']' or blank. Returns the byte after
 * it, or NULL if the input ends first. */
static const char *json_skip_value(const char *p)
{
	int depth = 0;

	for (;;) {
		char c = *p;

		if (c == '\0')
			return NULL;
		if (c == '"') {
			p = json_skip_str(p);
			if (!p || depth == 0)
				return p;
			continue;
		}
		if (c == '{' || c == '[') {
			depth++;
		} else if (c == '}' || c == ']') {
			if (depth == 0)
				return p;	/* ends the enclosing object */
			if (--depth == 0)
				return p + 1;
		} else if (depth == 0 && (c == ',' || c == ' ' || c == '\t' ||
					  c == '\r' || c == '\n')) {
			return p;
		}
		p++;
	}
}

/* Value of a top-level member of the JSON object in json (blanks before
 * it skipped), or NULL. Walks the object member by member, so only keys
 * at depth 1 match: key text inside a string value or a nested object or
 * array is never taken for a key, and cannot shadow the real one. Keys
 * are compared as written (no unescaping); the first match wins. NULL as
 * well if the object is malformed or truncated before the key. */
static const char *json_find(const char *json, const char *key)
{
	size_t klen = strlen(key);
	const char *p = json_ws(json);

	if (*p != '{')
		return NULL;
	p = json_ws(p + 1);
	while (*p == '"') {
		const char *k = p + 1;
		const char *kend = json_skip_str(p);

		if (!kend)
			return NULL;
		int match = (size_t)(kend - 1 - k) == klen &&
			    memcmp(k, key, klen) == 0;
		p = json_ws(kend);
		if (*p != ':')
			return NULL;
		p = json_ws(p + 1);
		if (match)
			return *p ? p : NULL;
		p = json_skip_value(p);
		if (!p)
			return NULL;
		p = json_ws(p);
		if (*p != ',')
			return NULL;
		p = json_ws(p + 1);
	}
	return NULL;
}

/* String member key, unescaped into out (at most n - 1 bytes, always
 * NUL-terminated): a backslash takes the next byte literally. Returns 0
 * if key is missing, not a string, or the string is not terminated. */
static int json_str(const char *json, const char *key, char *out, size_t n)
{
	const char *p = json_find(json, key);
	if (!p || *p != '"' || !json_skip_str(p) || n == 0)
		return 0;
	p++;
	size_t i = 0;
	while (*p != '"' && i < n - 1) {
		if (*p == '\\')
			p++;
		out[i++] = *p++;
	}
	out[i] = '\0';
	return 1;
}

/* Integer member key. Returns 0, leaving *out alone, if key is missing
 * or its value is not a whole decimal integer ending the member (so
 * "5.5", "5x" and a value cut off by the end of input are refused). */
static int json_int(const char *json, const char *key, long *out)
{
	const char *p = json_find(json, key);
	if (!p) return 0;
	char *end;
	errno = 0;
	long v = strtol(p, &end, 10);
	if (end == p || errno == ERANGE) return 0;
	const char *q = json_ws(end);
	if (*q != ',' && *q != '}') return 0;
	*out = v;
	return 1;
}

static int b64val(char c)
{
	if (c >= 'A' && c <= 'Z') return c - 'A';
	if (c >= 'a' && c <= 'z') return c - 'a' + 26;
	if (c >= '0' && c <= '9') return c - '0' + 52;
	if (c == '+') return 62;
	if (c == '/') return 63;
	return -1;
}
static int b64_decode(const char *in, uint8_t *out, size_t outcap)
{
	size_t outlen = 0;
	uint32_t acc = 0;
	int bits = 0;
	for (const char *p = in; *p; p++) {
		if (*p == '=' || *p == '\r' || *p == '\n' || *p == ' ' || *p == '\t')
			continue;
		int v = b64val(*p);
		if (v < 0) return -1;
		acc = (acc << 6) | (uint32_t)v;
		bits += 6;
		if (bits >= 8) {
			bits -= 8;
			if (outlen >= outcap) return -1;
			out[outlen++] = (uint8_t)(acc >> bits);
		}
	}
	return (int)outlen;
}

/* ---- serial relay helpers (mirror the WCMD_* socket handlers) ---- */
static int relay_screen(struct wv_device *d, uint8_t cmd)
{
	if (serial_suspended(d))
		return 0;
	if (d->info.family == WV_FAMILY_WV2) {
		wlog("WARN", "%s: screen command refused: the %s has no screen",
		     d->tag, edition_name(d->info.vendor_id, d->info.product_id));
		return 0;
	}
	uint8_t c[2] = { CMD_SCREEN_CHANGE, cmd };
	tcflush(d->serial_fd, TCIFLUSH);
	return write(d->serial_fd, c, 2) == 2;
}
static int relay_nvm(struct wv_device *d, uint8_t cmd)
{
	if (serial_suspended(d))
		return 0;
	uint8_t c[6] = { CMD_NVM_CONFIG, 0x55, 0xAA, 0x55, 0xAA, cmd };
	tcflush(d->serial_fd, TCIFLUSH);
	return write(d->serial_fd, c, 6) == 6;
}
/* status/log are keep-masks: the firmware does fault &= mask. */
static int relay_clear_faults(struct wv_device *d, uint16_t status, uint16_t log)
{
	if (serial_suspended(d))
		return 0;
	uint8_t c[5] = { CMD_CLEAR_FAULTS, (uint8_t)(status & 0xFF),
			 (uint8_t)(status >> 8), (uint8_t)(log & 0xFF),
			 (uint8_t)(log >> 8) };
	tcflush(d->serial_fd, TCIFLUSH);
	return write(d->serial_fd, c, 5) == 5;
}
static int relay_write_config(struct wv_device *d, const uint8_t *data, int data_len)
{
	if (serial_suspended(d) || !config_write_fits(&d->info, data_len))
		return 0;
	uint8_t frame[64];
	frame[0] = CMD_WRITE_CONFIG;
	tcflush(d->serial_fd, TCIFLUSH);
	for (int off = 0; off < data_len && off <= 255; off += 62) {
		int n = data_len - off;
		if (n > 62) n = 62;
		frame[1] = (uint8_t)off;
		memcpy(frame + 2, data + off, n);
		if (write(d->serial_fd, frame, n + 2) != n + 2)
			return 0;
	}
	return 1;
}

/* Read the device config over serial into cfg[] (needs >= 512). Sets *version
 * and returns the config byte length, or -1 on error. */
static int relay_read_config(struct wv_device *d, uint8_t *cfg, uint8_t *version)
{
	if (serial_suspended(d))
		return -1;
	int size = config_size(&d->info);
	uint8_t cmd = CMD_READ_CONFIG;

	if (size < 0)
		return -1;
	tcflush(d->serial_fd, TCIFLUSH);
	if (write(d->serial_fd, &cmd, 1) != 1)
		return -1;
	if (read_exact(d->serial_fd, cfg, size, 2000) < 0)
		return -1;
	*version = d->info.config_version;
	return size;
}

static void b64_encode(const uint8_t *in, int len, char *out)
{
	static const char T[] =
		"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	int i, o = 0;
	for (i = 0; i + 2 < len; i += 3) {
		uint32_t n = ((uint32_t)in[i] << 16) | ((uint32_t)in[i + 1] << 8) | in[i + 2];
		out[o++] = T[(n >> 18) & 63]; out[o++] = T[(n >> 12) & 63];
		out[o++] = T[(n >> 6) & 63];  out[o++] = T[n & 63];
	}
	if (i < len) {
		uint32_t n = (uint32_t)in[i] << 16;
		if (i + 1 < len) n |= (uint32_t)in[i + 1] << 8;
		out[o++] = T[(n >> 18) & 63];
		out[o++] = T[(n >> 12) & 63];
		out[o++] = (i + 1 < len) ? T[(n >> 6) & 63] : '=';
		out[o++] = '=';
	}
	out[o] = '\0';
}

static void http_respond(int cfd, int status, const char *text, const char *body)
{
	char hdr[256];
	int blen = body ? (int)strlen(body) : 0;
	int hn = snprintf(hdr, sizeof(hdr),
		"HTTP/1.1 %d %s\r\nContent-Type: application/json\r\n"
		"Connection: close\r\nContent-Length: %d\r\n\r\n",
		status, text, blen);
	(void)!write(cfd, hdr, hn);
	if (blen) (void)!write(cfd, body, blen);
}

/* Bounded recent-nonce ring for replay rejection within the auth window. */
#define NONCE_RING 64
static struct { char nonce[64]; long ts; } g_nonces[NONCE_RING];
static int g_nonce_idx;
static int nonce_replay(const char *nonce, long now)
{
	for (int i = 0; i < NONCE_RING; i++)
		if (g_nonces[i].ts && now - g_nonces[i].ts <= HTTP_AUTH_WINDOW &&
		    strcmp(g_nonces[i].nonce, nonce) == 0)
			return 1;
	snprintf(g_nonces[g_nonce_idx].nonce, sizeof(g_nonces[0].nonce), "%s", nonce);
	g_nonces[g_nonce_idx].ts = now;
	g_nonce_idx = (g_nonce_idx + 1) % NONCE_RING;
	return 0;
}

/* Authenticated write: verify HMAC, then relay the command to the device. */
static void handle_post_command(int cfd, const char *req, const char *body,
				const char *client_ip)
{
	if (g_secret[0] == '\0') {
		wlog("WARN", "command from %s rejected: writes disabled (no secret)", client_ip);
		http_respond(cfd, 403, "Forbidden", "{\"error\":\"writes disabled\"}");
		return;
	}

	char ts[24] = {0}, nonce[48] = {0}, sig[80] = {0};
	if (!http_header(req, "X-Auth-Ts", ts, sizeof(ts)) ||
	    !http_header(req, "X-Auth-Nonce", nonce, sizeof(nonce)) ||
	    !http_header(req, "X-Auth-Sig", sig, sizeof(sig))) {
		wlog("WARN", "command from %s rejected: missing auth headers", client_ip);
		http_respond(cfd, 401, "Unauthorized", "{\"error\":\"missing auth\"}");
		return;
	}

	long t = strtol(ts, NULL, 10);
	long now = (long)time(NULL);
	if (now - t > HTTP_AUTH_WINDOW || t - now > HTTP_AUTH_WINDOW) {
		wlog("WARN", "command from %s rejected: stale timestamp", client_ip);
		http_respond(cfd, 401, "Unauthorized", "{\"error\":\"stale\"}");
		return;
	}

	char msg[HTTP_MAX_BODY + 128];
	int mlen = snprintf(msg, sizeof(msg), "%s\n%s\n%s", ts, nonce, body);
	uint8_t mac[32];
	char machex[65];
	hmac_sha256((uint8_t *)g_secret, strlen(g_secret),
		    (uint8_t *)msg, (size_t)mlen, mac);
	hex_encode(mac, 32, machex);
	if (!ct_str_equal(machex, sig)) {
		wlog("WARN", "command from %s rejected: bad signature", client_ip);
		http_respond(cfd, 401, "Unauthorized", "{\"error\":\"bad signature\"}");
		return;
	}
	if (nonce_replay(nonce, now)) {
		wlog("WARN", "command from %s rejected: replay", client_ip);
		http_respond(cfd, 401, "Unauthorized", "{\"error\":\"replay\"}");
		return;
	}

	/* deviceId (the UID in hex, as GET /sensors gives it) picks the
	 * device; without one, or empty, the command goes to the primary. */
	char dev_id[40] = {0};
	struct wv_device *d;
	if (json_str(body, "deviceId", dev_id, sizeof(dev_id)) && dev_id[0]) {
		d = dev_by_uid_hex(dev_id);
		if (!d) {
			wlog("WARN", "command from %s rejected: unknown device %s",
			     client_ip, dev_id);
			http_respond(cfd, 404, "Not Found", "{\"error\":\"unknown device\"}");
			return;
		}
		if (!dev_connected(d))
			d = NULL;
	} else {
		d = dev_primary();
	}
	if (!d) {
		http_respond(cfd, 503, "Service Unavailable", "{\"error\":\"no device\"}");
		return;
	}

	char op[24] = {0};
	if (!json_str(body, "op", op, sizeof(op))) {
		http_respond(cfd, 400, "Bad Request", "{\"error\":\"no op\"}");
		return;
	}

	int ok = -1; /* -1 = unknown op */
	long c;
	if (strcmp(op, "screen") == 0) {
		ok = json_int(body, "cmd", &c) ? relay_screen(d, (uint8_t)c) : 0;
	} else if (strcmp(op, "nvm") == 0) {
		ok = json_int(body, "cmd", &c) ? relay_nvm(d, (uint8_t)c) : 0;
	} else if (strcmp(op, "clearFaults") == 0) {
		/* Keep-masks, as the firmware and the GUI use them: fault &= mask,
		 * so 0 clears everything and ~(1 << bit) clears one fault. */
		long s = 0, l = 0;
		json_int(body, "statusMask", &s);
		json_int(body, "logMask", &l);
		ok = relay_clear_faults(d, (uint16_t)s, (uint16_t)l);
	} else if (strcmp(op, "writeConfig") == 0) {
		char data[4096] = {0};
		uint8_t cfg[1024];
		ok = 0;
		if (json_str(body, "data", data, sizeof(data))) {
			int n = b64_decode(data, cfg, sizeof(cfg));
			if (n > 0) ok = relay_write_config(d, cfg, n);
		}
	}

	if (ok < 0) {
		wlog("WARN", "command from %s: unknown op '%s'", client_ip, op);
		http_respond(cfd, 400, "Bad Request", "{\"error\":\"unknown op\"}");
	} else if (ok) {
		wlog("INFO", "command from %s: op=%s -> executed (%s)", client_ip, op, d->tag);
		http_respond(cfd, 200, "OK", "{\"ok\":true}");
	} else {
		wlog("WARN", "command from %s: op=%s -> relay failed (%s)", client_ip, op, d->tag);
		http_respond(cfd, 500, "Internal Server Error", "{\"error\":\"relay failed\"}");
	}
}

/* recv() that never waits past the deadline. Returns bytes read, 0 on
 * orderly close, -1 on error, or -2 once the deadline has passed. */
static ssize_t recv_deadline(int fd, void *buf, size_t len,
			     const struct timespec *deadline)
{
	for (;;) {
		long left = ms_until(deadline);
		if (left <= 0)
			return -2;

		struct pollfd pfd = { .fd = fd, .events = POLLIN };
		int pr = poll(&pfd, 1, (int)left);
		if (pr < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (pr == 0)
			return -2;

		ssize_t r = recv(fd, buf, len, MSG_DONTWAIT);
		if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK ||
			      errno == EINTR))
			continue;
		return r;
	}
}

/* Accept one HTTP connection, route GET /sensors, /metrics, /config and
 * POST /command, close.
 * Reading the request is bounded by HTTP_DEADLINE_MS in total (not per
 * recv), so a slow client cannot stall sensor polling. */
static void http_handle(int http_fd)
{
	struct sockaddr_storage peer;
	socklen_t plen = sizeof(peer);
	/* Left blocking: recv_deadline() polls before every recv and
	 * uses MSG_DONTWAIT, so reads never block. */
	int cfd = accept4(http_fd, (struct sockaddr *)&peer, &plen, SOCK_CLOEXEC);
	if (cfd < 0) return;
	char client_ip[64];
	peer_ip(&peer, plen, client_ip, sizeof(client_ip));

	struct timespec deadline;
	deadline_in(&deadline, HTTP_DEADLINE_MS);

	/* Room for a maximal header block plus a maximal body. */
	static char buf[HTTP_MAX_HEADER + 4 + HTTP_MAX_BODY + 1];
	size_t total = 0;
	char *hdr_end = NULL;
	while (total < HTTP_MAX_HEADER + 4) {
		ssize_t r = recv_deadline(cfd, buf + total,
					  sizeof(buf) - 1 - total, &deadline);
		if (r == -2)
			wlog("WARN", "http from %s: request deadline exceeded", client_ip);
		if (r <= 0) break;
		total += (size_t)r;
		buf[total] = '\0';
		if ((hdr_end = strstr(buf, "\r\n\r\n")) != NULL) break;
	}
	if (!hdr_end || (size_t)(hdr_end - buf) > HTTP_MAX_HEADER) {
		close(cfd);
		return;
	}

	char method[8] = {0}, path[64] = {0};
	if (sscanf(buf, "%7s %63s", method, path) != 2) { close(cfd); return; }

	if (strcmp(method, "GET") == 0 && strcmp(path, "/sensors") == 0) {
		static char body[16384];
		int bn = build_sensors_json(body, sizeof(body));
		if (bn < 0) {
			http_respond(cfd, 500, "Internal Server Error",
				     "{\"error\":\"sensors overflow\"}");
			close(cfd);
			return;
		}
		char hdr[256];
		int hn = snprintf(hdr, sizeof(hdr),
			"HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
			"Access-Control-Allow-Origin: *\r\nConnection: close\r\n"
			"Content-Length: %d\r\n\r\n", bn);
		(void)!write(cfd, hdr, hn);
		(void)!write(cfd, body, bn);
		close(cfd);
		return;
	}

	/* Prometheus scrapes: read-only, and not logged, like /sensors. */
	if (strcmp(method, "GET") == 0 && strcmp(path, "/metrics") == 0) {
		static char body[65536];
		struct outbuf ob = { .p = body, .cap = sizeof(body) };

		if (build_metrics(&ob) < 0) {
			http_respond(cfd, 500, "Internal Server Error",
				     "{\"error\":\"metrics overflow\"}");
			close(cfd);
			return;
		}
		char hdr[256];
		int hn = snprintf(hdr, sizeof(hdr),
			"HTTP/1.1 200 OK\r\n"
			"Content-Type: text/plain; version=0.0.4; charset=utf-8\r\n"
			"Connection: close\r\nContent-Length: %zu\r\n\r\n",
			ob.len);
		(void)!write(cfd, hdr, hn);
		(void)!write(cfd, body, ob.len);
		close(cfd);
		return;
	}

	/* /config, or /config?id=<UID> for a device other than the primary */
	if (strcmp(method, "GET") == 0 &&
	    (strcmp(path, "/config") == 0 || strncmp(path, "/config?", 8) == 0)) {
		struct wv_device *d = dev_primary();
		const char *q = strchr(path, '?');

		if (q) {
			char id[40];
			const char *v = strstr(q + 1, "id=");

			if (!v || (v != q + 1 && v[-1] != '&')) {
				http_respond(cfd, 400, "Bad Request", "{\"error\":\"bad query\"}");
				close(cfd);
				return;
			}
			snprintf(id, sizeof(id), "%.*s", (int)strcspn(v + 3, "&"), v + 3);
			d = dev_by_uid_hex(id);
			if (!d) {
				http_respond(cfd, 404, "Not Found", "{\"error\":\"unknown device\"}");
				close(cfd);
				return;
			}
		}
		if (!dev_connected(d)) {
			http_respond(cfd, 503, "Service Unavailable", "{\"error\":\"no device\"}");
			close(cfd);
			return;
		}
		uint8_t cfg[512], ver = 0;
		int n = relay_read_config(d, cfg, &ver);
		if (n < 0) {
			http_respond(cfd, 500, "Internal Server Error", "{\"error\":\"read failed\"}");
			close(cfd);
			return;
		}
		char b64[720];
		b64_encode(cfg, n, b64);
		char body[1024];
		snprintf(body, sizeof(body),
			"{\"deviceId\":\"%s\",\"version\":%d,\"data\":\"%s\"}", d->uid_hex, ver, b64);
		wlog("INFO", "%s: config read by %s", d->tag, client_ip);
		http_respond(cfd, 200, "OK", body);
		close(cfd);
		return;
	}

	if (strcmp(method, "POST") == 0 && strcmp(path, "/command") == 0) {
		char clbuf[16];
		size_t want = 0;
		if (http_header(buf, "Content-Length", clbuf, sizeof(clbuf)))
			want = (size_t)strtoul(clbuf, NULL, 10);
		if (want > HTTP_MAX_BODY) {
			http_respond(cfd, 413, "Payload Too Large", "{\"error\":\"too large\"}");
			close(cfd);
			return;
		}
		size_t body_off = (size_t)(hdr_end + 4 - buf);
		while (total - body_off < want && total < sizeof(buf) - 1) {
			ssize_t r = recv_deadline(cfd, buf + total,
						  sizeof(buf) - 1 - total, &deadline);
			if (r == -2) {
				wlog("WARN", "http from %s: request deadline exceeded", client_ip);
				close(cfd);
				return;
			}
			if (r <= 0) break;
			total += (size_t)r;
		}
		if (body_off + want < sizeof(buf))
			buf[body_off + want] = '\0';
		else
			buf[total] = '\0';
		handle_post_command(cfd, buf, buf + body_off, client_ip);
		close(cfd);
		return;
	}

	const char *resp = "HTTP/1.1 404 Not Found\r\n"
		"Connection: close\r\nContent-Length: 0\r\n\r\n";
	(void)!write(cfd, resp, strlen(resp));
	close(cfd);
}

/* ---- Probing: which ports to try, and when ---- */

/*
 * A port that was probed and did not become a device: when to try it again,
 * and whether it holds an unsupported Thermal Grizzly product, which is
 * reported once and not probed again until it goes away (leaves the scan,
 * or another USB serial shows up on the same path).
 */
struct probe_memo {
	char tty[256];
	char usb_serial[32];
	struct timespec retry_at;	/* 0 = now */
	int  unsupported;
	uint8_t product;
};

#define MAX_MEMO 16
static struct probe_memo g_memo[MAX_MEMO];

static struct probe_memo *memo_find(const char *tty)
{
	for (int i = 0; i < MAX_MEMO; i++)
		if (g_memo[i].tty[0] && strcmp(g_memo[i].tty, tty) == 0)
			return &g_memo[i];
	return NULL;
}

/* The memo for port tty with this USB serial, created if needed (a free
 * entry, else the first). A memo of another serial on that path is a
 * different device: it starts over. */
static struct probe_memo *memo_get(const char *tty, const char *usb_serial)
{
	struct probe_memo *m = memo_find(tty);

	if (m && strcmp(m->usb_serial, usb_serial) != 0) {
		memset(m, 0, sizeof(*m));
		m->tty[0] = '\0';
	}
	if (!m || !m->tty[0]) {
		if (!m)
			for (int i = 0; i < MAX_MEMO && !m; i++)
				if (!g_memo[i].tty[0])
					m = &g_memo[i];
		if (!m)
			m = &g_memo[0];
		memset(m, 0, sizeof(*m));
		snprintf(m->tty, sizeof(m->tty), "%s", tty);
		snprintf(m->usb_serial, sizeof(m->usb_serial), "%s", usb_serial);
	}
	return m;
}

/* Forget the memo of port tty (it became a device or went away). */
static void unsupported_forget(const char *tty)
{
	struct probe_memo *m = memo_find(tty);

	if (m)
		memset(m, 0, sizeof(*m));
}

/* Was the device at path already reported as an unsupported product? */
static int unsupported_known(const char *path)
{
	struct probe_memo *m = memo_find(path);

	return m && m->unsupported;
}

/* Report the unsupported product at path once, until the device there
 * changes. */
static void unsupported_report(const char *path, const char *usb_serial,
			       uint8_t product_id)
{
	struct probe_memo *m = memo_get(path, usb_serial);

	if (m->unsupported && m->product == product_id)
		return;
	fprintf(stderr, "wireviewd: %s: Thermal Grizzly product %u is not supported\n",
		path, product_id);
	wlog("WARN", "%s: Thermal Grizzly product %u is not supported", path, product_id);
	m->unsupported = 1;
	m->product = product_id;
}

/* Drop the memos of ports that are not among the n candidates any more. */
static void memo_prune(const struct wv_candidate *c, int n)
{
	for (int i = 0; i < MAX_MEMO; i++) {
		int seen = 0;

		if (!g_memo[i].tty[0])
			continue;
		for (int j = 0; j < n && !seen; j++)
			seen = strcmp(c[j].tty, g_memo[i].tty) == 0;
		if (!seen)
			memset(&g_memo[i], 0, sizeof(g_memo[i]));
	}
}

/* ---- Device indexes, kept across restarts in STATE_DIR/devices ---- */

/*
 * One line per device ever given an index: "<index> <UID hex> <USB serial
 * or ->". A device keeps its index, so its hwmon chip (wireview-isa-0000, wireviewN-isa-000N)
 * and the fan-control or monitoring settings that name it stay the same
 * across reboots and replugs. A new device takes the lowest index that no
 * device of this run holds and that does not belong to a device present
 * right now; the first device of a fresh install therefore gets 0, and a
 * replacement unit takes over the index of one that is gone.
 */
struct state_rec {
	int  index;
	char uid[25];
	char usb_serial[32];
};

static struct state_rec g_state[MAX_HWMON_INDEX];
static int g_nstate;
static int g_state_loaded;
static int g_state_warned;

static void state_path(char *out, size_t cap)
{
	snprintf(out, cap, "%s/devices", STATE_DIR);
}

static void state_load(void)
{
	char path[PATH_MAX], line[256];
	FILE *f;

	g_nstate = 0;
	g_state_loaded = 1;
	state_path(path, sizeof(path));
	f = fopen(path, "r");
	if (!f)
		return;
	while (fgets(line, sizeof(line), f) && g_nstate < MAX_HWMON_INDEX) {
		struct state_rec r;
		char uid[64], ser[64];
		int dup = 0;

		if (line[0] == '#')
			continue;
		if (sscanf(line, "%d %63s %63s", &r.index, uid, ser) != 3 ||
		    r.index < 0 || r.index >= MAX_HWMON_INDEX || strlen(uid) != 24)
			continue;
		snprintf(r.uid, sizeof(r.uid), "%s", uid);
		snprintf(r.usb_serial, sizeof(r.usb_serial), "%s",
			 strcmp(ser, "-") == 0 ? "" : ser);
		for (int i = 0; i < g_nstate; i++)
			dup |= g_state[i].index == r.index ||
			       strcasecmp(g_state[i].uid, r.uid) == 0;
		if (!dup)
			g_state[g_nstate++] = r;
	}
	fclose(f);
}

/* Write the records out (temp file, then rename). A failure is reported
 * once; the indexes still hold for this run. */
static void state_save(void)
{
	char path[PATH_MAX], tmp[PATH_MAX + 8];
	FILE *f;

	state_path(path, sizeof(path));
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	mkdir(STATE_DIR, 0755);
	f = fopen(tmp, "w");
	if (f) {
		fprintf(f, "# wireviewd device indexes: index uid usb-serial\n");
		for (int i = 0; i < g_nstate; i++)
			fprintf(f, "%d %s %s\n", g_state[i].index, g_state[i].uid,
				g_state[i].usb_serial[0] ? g_state[i].usb_serial : "-");
		if (fclose(f) == 0 && rename(tmp, path) == 0)
			return;
		unlink(tmp);
	}
	if (!g_state_warned) {
		fprintf(stderr, "wireviewd: warning: cannot write %s: %s; device indexes "
			"will not survive a restart\n", path, strerror(errno));
		wlog("WARN", "cannot write %s: %s", path, strerror(errno));
		g_state_warned = 1;
	}
}

/* Does a device slot of this run hold index? */
static int index_in_use(int index)
{
	for (int i = 0; i < MAX_DEVICES; i++)
		if (g_devs[i].used && g_devs[i].index == index)
			return 1;
	return 0;
}

/* The index for the device with this UID, which has no slot in this run.
 * cands are the ports present now (their USB serials tell which recorded
 * devices are plugged in). Returns the index, or -1 if none is free. */
static int assign_index(const char *uid_hex, const char *usb_serial,
			const struct wv_candidate *cands, int ncand)
{
	int pick = -1;

	if (!g_state_loaded)
		state_load();

	for (int i = 0; i < g_nstate; i++) {
		struct state_rec *r = &g_state[i];

		if (strcasecmp(r->uid, uid_hex) != 0 || index_in_use(r->index))
			continue;
		if (usb_serial[0] && strcmp(r->usb_serial, usb_serial) != 0) {
			snprintf(r->usb_serial, sizeof(r->usb_serial), "%s", usb_serial);
			state_save();
		}
		return r->index;
	}

	for (int idx = 0; idx < MAX_HWMON_INDEX && pick < 0; idx++) {
		int reserved = 0;

		if (index_in_use(idx))
			continue;
		for (int i = 0; i < g_nstate && !reserved; i++) {
			if (g_state[i].index != idx || !g_state[i].usb_serial[0])
				continue;
			for (int j = 0; j < ncand && !reserved; j++)
				reserved = strcmp(cands[j].usb_serial,
						  g_state[i].usb_serial) == 0;
		}
		if (!reserved)
			pick = idx;
	}
	if (pick < 0)
		return -1;

	/* The new record replaces whatever held that index or this UID. */
	for (int i = 0; i < g_nstate; ) {
		if (g_state[i].index == pick ||
		    strcasecmp(g_state[i].uid, uid_hex) == 0)
			g_state[i] = g_state[--g_nstate];
		else
			i++;
	}
	if (g_nstate < MAX_HWMON_INDEX) {
		struct state_rec *r = &g_state[g_nstate++];

		r->index = pick;
		snprintf(r->uid, sizeof(r->uid), "%s", uid_hex);
		snprintf(r->usb_serial, sizeof(r->usb_serial), "%s", usb_serial);
	}
	state_save();
	return pick;
}

/* ---- Device slots ---- */

static void dev_init(struct wv_device *d)
{
	memset(d, 0, sizeof(*d));
	d->serial_fd = -1;
	d->hwmon_fd = -1;
}

/* Free a slot: its hwmon instance goes away with the fd. */
static void dev_release(struct wv_device *d)
{
	if (d->serial_fd >= 0)
		close_serial(d->serial_fd);
	if (d->hwmon_fd >= 0)
		close(d->hwmon_fd);
	dev_init(d);
}

/* A free slot, else the one disconnected longest (released), else NULL. */
static struct wv_device *dev_alloc(void)
{
	struct wv_device *old = NULL;

	for (int i = 0; i < MAX_DEVICES; i++) {
		struct wv_device *d = &g_devs[i];

		if (!d->used)
			return d;
		if (!dev_connected(d) &&
		    (!old || d->gone_since.tv_sec < old->gone_since.tv_sec ||
		     (d->gone_since.tv_sec == old->gone_since.tv_sec &&
		      d->gone_since.tv_nsec < old->gone_since.tv_nsec)))
			old = d;
	}
	if (old) {
		wlog("INFO", "%s: forgotten to make room for another device", old->tag);
		dev_release(old);
	}
	return old;
}

/* Bind d's hwmon instance (once per slot; it stays while the slot does).
 * An older module without WIREVIEW_IOC_BIND has one instance, fed by the
 * primary device only; any other failure leaves d out of hwmon. */
static void hwmon_attach(struct wv_device *d)
{
	struct wv_hwmon_bind b;
	const char *ed;
	int fd;

	if (d->hwmon_fd >= 0 || g_no_hwmon)
		return;
	fd = open(HWMON_DEV, O_WRONLY | O_CLOEXEC);
	if (fd < 0) {
		fprintf(stderr, "wireviewd: failed to open %s: %s\n",
			HWMON_DEV, strerror(errno));
		return;
	}
	memset(&b, 0, sizeof(b));
	b.index = (uint32_t)d->index;
	snprintf(b.serial, sizeof(b.serial), "%s", d->usb_serial);
	snprintf(b.uid, sizeof(b.uid), "%s", d->uid_hex);
	ed = edition_name(d->info.vendor_id, d->info.product_id);
	snprintf(b.label, sizeof(b.label), "%s %s", ed ? ed : "WireView", d->tag);
	if (ioctl(fd, WIREVIEW_IOC_BIND, &b) == 0) {
		d->hwmon_bound = 1;
		g_hwmon_legacy = 0;
	} else if (errno == ENOTTY) {
		if (!g_hwmon_legacy) {
			printf("wireviewd: the loaded wireview_hwmon has a single instance: only the "
			       "primary device appears in hwmon (reload the module for one per device)\n");
			wlog("WARN", "wireview_hwmon without instances loaded: only the primary "
			     "device appears in hwmon until the module is reloaded");
		}
		g_hwmon_legacy = 1;
		d->hwmon_bound = 0;
	} else {
		fprintf(stderr, "wireviewd: %s: hwmon instance %d: %s; this device stays out of hwmon\n",
			d->tag, d->index, strerror(errno));
		wlog("WARN", "%s: hwmon instance %d: %s; this device stays out of hwmon",
		     d->tag, d->index, strerror(errno));
		close(fd);
		return;
	}
	d->hwmon_fd = fd;
}

/* Does d feed hwmon? Every device with its own instance does; with an
 * older module only the primary feeds the one instance there is. */
static int hwmon_feeds(struct wv_device *d)
{
	if (d->hwmon_fd < 0)
		return 0;
	return d->hwmon_bound || (g_hwmon_legacy && d == dev_primary());
}

static void dev_set_tag(struct wv_device *d)
{
	const char *src = d->usb_serial[0] ? d->usb_serial : d->uid_hex;
	size_t n = strlen(src);

	snprintf(d->tag, sizeof(d->tag), "%s", n > 4 ? src + n - 4 : src);
}

/*
 * Probe candidate c and bring it up as a device: open the port, read the
 * device info, find or make its slot, bind its hwmon instance. cands are
 * all ports present now. Returns 0 if c is now a connected device, else
 * -1 (its memo says when to try again). Never sleeps beyond the device's
 * own answers, so the poll loop keeps serving clients meanwhile.
 */
static int device_connect(const struct wv_candidate *c,
			  const struct wv_candidate *cands, int ncand,
			  int interval_ms)
{
	struct probe_memo *m = memo_find(c->tty);
	struct device_info info;
	struct wv_device *d;
	int sfd, rc;

	/* Another USB serial on this path: another device, start over. */
	if (m && strcmp(m->usb_serial, c->usb_serial) != 0) {
		memset(m, 0, sizeof(*m));
		m = NULL;
	}
	if (unsupported_known(c->tty))
		return -1;
	if (m && m->retry_at.tv_sec && ms_until(&m->retry_at) > 0)
		return -1;

	printf("wireviewd: using %s\n", c->tty);

	sfd = open_serial(c->tty);
	if (sfd < 0) {
		fprintf(stderr, "wireviewd: failed to open %s: %s\n",
			c->tty, strerror(errno));
		deadline_in(&memo_get(c->tty, c->usb_serial)->retry_at, PROBE_RETRY_MS);
		return -1;
	}
	tcflush(sfd, TCIFLUSH);

	rc = query_device_info(sfd, &info);
	if (rc == -1) {
		/* A port just opened can still deliver bytes from before (the
		 * welcome text, or the traffic of a previous owner that just
		 * let go): one more try on a quiet line, so a first scan does
		 * not hand the next port the lower index over a blip. */
		usleep(300000);
		tcflush(sfd, TCIFLUSH);
		rc = query_device_info(sfd, &info);
	}
	if (rc < 0) {
		if (rc == QUERY_UNSUPPORTED) {
			unsupported_report(c->tty, c->usb_serial, info.product_id);
		} else {
			fprintf(stderr, "wireviewd: device info query failed\n");
			deadline_in(&memo_get(c->tty, c->usb_serial)->retry_at, 2000);
		}
		close_serial(sfd);
		return -1;
	}
	unsupported_forget(c->tty);

	d = dev_by_uid(info.uid);
	if (d && dev_connected(d)) {
		/* The same device under a second path (two -d names for one
		 * port, say): keep the connection there is. */
		fprintf(stderr, "wireviewd: %s is the device already connected on %s\n",
			c->tty, d->tty);
		deadline_in(&memo_get(c->tty, c->usb_serial)->retry_at, 30000);
		close_serial(sfd);
		return -1;
	}
	if (!d) {
		char uid_hex[25];
		int index;

		for (int i = 0; i < 12; i++)
			snprintf(uid_hex + i * 2, 3, "%02X", info.uid[i]);
		index = assign_index(uid_hex, c->usb_serial, cands, ncand);
		d = index >= 0 ? dev_alloc() : NULL;
		if (!d) {
			fprintf(stderr, "wireviewd: %s: no room for another device (at most %d)\n",
				c->tty, MAX_DEVICES);
			deadline_in(&memo_get(c->tty, c->usb_serial)->retry_at, 30000);
			close_serial(sfd);
			return -1;
		}
		dev_init(d);
		d->used = 1;
		d->index = index;
		snprintf(d->uid_hex, sizeof(d->uid_hex), "%s", uid_hex);
	}

	d->info = info;
	d->serial_fd = sfd;
	snprintf(d->tty, sizeof(d->tty), "%s", c->tty);
	if (c->usb_serial[0])
		snprintf(d->usb_serial, sizeof(d->usb_serial), "%s", c->usb_serial);
	if (c->usb_path[0])
		snprintf(d->usb_path, sizeof(d->usb_path), "%s", c->usb_path);
	dev_set_tag(d);
	d->have_last = 0;
	d->prev_status = 0;
	d->prev_log = 0;
	d->hwmon_v2 = 0;
	d->energy_ts_valid = 0;
	d->was_suspended = 0;
	memset(&d->suspend_until, 0, sizeof(d->suspend_until));
	d->suspend_owner = 0;
	clock_gettime(CLOCK_MONOTONIC, &d->next_poll);

	hwmon_attach(d);

	printf("wireviewd: %s: %s on %s, index %d%s\n", d->tag, d->uid_hex, d->tty,
	       d->index, d->hwmon_bound ? "" : g_hwmon_legacy ? " (single-instance hwmon)" :
	       " (no hwmon)");
	printf("wireviewd: polling every %d ms\n", interval_ms);
	wlog("INFO", "%s: connected on %s (UID %s, index %d%s%s)", d->tag, d->tty,
	     d->uid_hex, d->index, d->usb_path[0] ? ", USB port " : "", d->usb_path);
	return 0;
}

/* d stopped answering: close its port, keep its slot, hwmon instance and
 * energy until it is back. */
static void device_disconnect(struct wv_device *d)
{
	close_serial(d->serial_fd);
	d->serial_fd = -1;
	d->have_last = 0;
	/* The next first frame restarts the energy clock. */
	d->energy_ts_valid = 0;
	/* A serial handover belonged to the old connection; do not let it
	 * hold off polling on the next one. */
	memset(&d->suspend_until, 0, sizeof(d->suspend_until));
	d->suspend_owner = 0;
	clock_gettime(CLOCK_MONOTONIC, &d->gone_since);
	wlog("INFO", "%s: disconnected from %s", d->tag, d->tty);
}

/* Look for ports and bring up the ones that are not devices yet. With -d
 * paths only those are considered, else every WireView ttyACM. */
static void rescan(char user_paths[][256], int nuser, int interval_ms)
{
	static int said_none;
	struct wv_candidate cands[2 * MAX_DEVICES];
	int n, pending = 0;

	n = nuser ? scan_user_paths(SYS_CLASS_TTY, user_paths, nuser, cands,
				    2 * MAX_DEVICES)
		  : scan_devices(SYS_CLASS_TTY, cands, 2 * MAX_DEVICES);
	if (n < 0)
		n = 0;
	memo_prune(cands, n);

	for (int i = 0; i < n; i++) {
		int have = 0;

		for (int j = 0; j < MAX_DEVICES && !have; j++)
			have = dev_connected(&g_devs[j]) &&
			       strcmp(g_devs[j].tty, cands[i].tty) == 0;
		if (!have)
			pending++;
	}

	if (n == 0 && !dev_primary()) {
		if (!said_none)
			fprintf(stderr, "wireviewd: device not found, waiting for one\n");
		said_none = 1;
		return;
	}
	said_none = 0;

	/* Without the module (not built, or refused by Secure Boot lockdown)
	 * the readings can leave the daemon only over HTTP: the socket has no
	 * sensor command. So devices run then only while the LAN listener is
	 * enabled. With it off, the ports stay free, as before, for the
	 * WireView app's direct-serial mode and wireviewctl --serial, which
	 * the app uses whenever no hwmon device is there. When the module
	 * shows up, the devices already up bind to it. */
	int no_hwmon = access(HWMON_DEV, W_OK) < 0;
	int mode = !no_hwmon ? 0 : g_http_enabled ? 1 : 2;

	if (mode != g_no_hwmon_said) {
		if (mode == 1) {
			fprintf(stderr, "wireviewd: %s not available (load wireview_hwmon "
				"module); serving readings over HTTP only\n", HWMON_DEV);
			wlog("WARN", "%s not available: serving readings over HTTP only",
			     HWMON_DEV);
		} else if (mode == 2) {
			fprintf(stderr, "wireviewd: %s not available (load wireview_hwmon "
				"module) and the LAN listener is off: leaving the serial "
				"ports free (remote_enabled=1 serves readings over HTTP "
				"without the module)\n", HWMON_DEV);
			wlog("WARN", "%s not available and the LAN listener is off: "
			     "serial ports left free", HWMON_DEV);
		} else if (g_no_hwmon_said) {
			printf("wireviewd: %s available, devices feed hwmon\n", HWMON_DEV);
			wlog("INFO", "%s available: devices feed hwmon", HWMON_DEV);
		}
		g_no_hwmon_said = mode;
	}
	if (!no_hwmon && g_no_hwmon) {
		g_no_hwmon = 0;
		for (int j = 0; j < MAX_DEVICES; j++)
			if (dev_connected(&g_devs[j]))
				hwmon_attach(&g_devs[j]);
	}
	g_no_hwmon = no_hwmon;
	if (mode == 2) {
		/* The listener was turned off by a reload: let go. */
		for (int j = 0; j < MAX_DEVICES; j++)
			if (dev_connected(&g_devs[j]))
				device_disconnect(&g_devs[j]);
		return;
	}

	if (!pending)
		return;

	for (int i = 0; i < n; i++) {
		int have = 0;

		for (int j = 0; j < MAX_DEVICES && !have; j++)
			have = dev_connected(&g_devs[j]) &&
			       strcmp(g_devs[j].tty, cands[i].tty) == 0;
		if (!have)
			device_connect(&cands[i], cands, n, interval_ms);
		if (!running)
			return;
	}
}

static void next_poll_in(struct wv_device *d, const struct timespec *now,
			 int interval_ms)
{
	d->next_poll.tv_sec = now->tv_sec;
	d->next_poll.tv_nsec = now->tv_nsec + (long)interval_ms * 1000000;
	if (d->next_poll.tv_nsec >= 1000000000L) {
		d->next_poll.tv_sec += d->next_poll.tv_nsec / 1000000000L;
		d->next_poll.tv_nsec %= 1000000000L;
	}
}

/* One sensor poll of d. Returns -1 if the device is gone (disconnected
 * here), else 0. */
static int poll_device(struct wv_device *d, int interval_ms)
{
	struct timespec now;

	clock_gettime(CLOCK_MONOTONIC, &now);
	if (serial_suspended(d)) {
		d->was_suspended = 1;
		next_poll_in(d, &now, interval_ms);
		return 0;
	}
	if (d->was_suspended) {
		/* Drop whatever the GUI's traffic left in the line
		 * discipline before reading frames. */
		tcflush(d->serial_fd, TCIFLUSH);
		d->was_suspended = 0;
	}
	/* Every poll, not only after a handover: an expired handover never
	 * sends RESUME, and the GUI's close clears the flag whenever it
	 * happens. */
	serial_set_exclusive(d->serial_fd, 1);

	struct sensor_struct ss;
	if (read_sensors(d->serial_fd, d->info.family, &ss) < 0) {
		fprintf(stderr, "wireviewd: %s: read failed, reconnecting\n", d->tag);
		device_disconnect(d);
		return -1;
	}

	/* A desynced read (no framing or CRC on the wire) is handled in two
	 * layers:
	 *
	 * 1. Discard frames that fail frame_is_sane().
	 * 2. Debounce fault bits - real faults persist (the device latches
	 *    them in fault_log until cleared), so publish a bit only if it
	 *    was set in both the previous and the current frame.
	 *    fault_status and fault_log are debounced independently and per
	 *    bit, so a bit already latched in the log cannot let a corrupt
	 *    status word (or vice versa) through. */
	if (!frame_is_sane(&ss)) {
		wlog("WARN",
		     "%s: discarded corrupt sensor frame (fan=%u pad1=%u pad2=%u vdd=%u mV power=%lld W status=0x%04x log=0x%04x)",
		     d->tag, ss.fan_duty, ss._pad1, ss._pad2, ss.vdd,
		     (long long)(frame_power_uw(&ss) / 1000000),
		     ss.fault_status, ss.fault_log);
	} else {
		uint16_t raw_status = ss.fault_status;
		uint16_t raw_log = ss.fault_log;
		uint16_t new_status = raw_status & ~d->prev_status;
		uint16_t new_log = raw_log & ~d->prev_log;

		if (new_status || new_log)
			wlog("WARN",
			     "%s: suppressed unconfirmed fault bits: status=0x%04x log=0x%04x",
			     d->tag, new_status, new_log);
		ss.fault_status = raw_status & d->prev_status;
		ss.fault_log = raw_log & d->prev_log;
		d->prev_status = raw_status;
		d->prev_log = raw_log;

		/* Allow a few missed polls, never less than 5 s. */
		energy_accumulate(d, &ss, interval_ms * 3 > 5000 ?
				  interval_ms * 3 : 5000);

		if (hwmon_feeds(d) && write_hwmon(d, &ss) < 0) {
			fprintf(stderr, "wireviewd: %s: hwmon write failed\n", d->tag);
			/* Reopened (and bound again) on the reconnect. */
			close(d->hwmon_fd);
			d->hwmon_fd = -1;
			d->hwmon_bound = 0;
			device_disconnect(d);
			return -1;
		}

		memcpy(&d->last, &ss, sizeof(d->last));
		d->have_last = 1;
	}

	next_poll_in(d, &now, interval_ms);
	return 0;
}

static void usage(const char *prog)
{
	fprintf(stderr, "Usage: %s [-i interval_ms] [-d /dev/ttyACMx]... [-V]\n", prog);
	fprintf(stderr, "  -i  Poll interval in milliseconds (default: 1000)\n");
	fprintf(stderr, "  -d  Serial device path; repeat for several (default: every WireView found)\n");
	fprintf(stderr, "  -V  Print version and exit\n");
	exit(1);
}

int main(int argc, char **argv)
{
	int interval_ms = 1000;
	char user_paths[MAX_DEVICES][256];	/* -d: only these ports */
	int nuser = 0;
	int opt;

	/* stdout is block-buffered when not a tty (systemd); make status
	 * lines reach the journal promptly and in order with stderr. */
	setvbuf(stdout, NULL, _IOLBF, 0);

	while ((opt = getopt(argc, argv, "i:d:hV")) != -1) {
		switch (opt) {
		case 'i':
			interval_ms = atoi(optarg);
			if (interval_ms < 100 || interval_ms > 10000) {
				fprintf(stderr, "Interval must be 100-10000 ms\n");
				return 1;
			}
			break;
		case 'd':
			if (nuser == MAX_DEVICES) {
				fprintf(stderr, "At most %d -d paths\n", MAX_DEVICES);
				return 1;
			}
			snprintf(user_paths[nuser++], sizeof(user_paths[0]), "%s", optarg);
			break;
		case 'V':
			printf("wireviewd %s\n", WIREVIEW_PKG_VERSION);
			return 0;
		default:
			usage(argv[0]);
		}
	}

	signal(SIGINT, sig_handler);
	signal(SIGTERM, sig_handler);
	/* systemctl reload (ExecReload=) sends SIGHUP: re-read the config. */
	signal(SIGHUP, sighup_handler);
	/* A peer that hangs up before its reply must not kill the daemon
	 * (systemd already ignores SIGPIPE; this covers manual runs). */
	signal(SIGPIPE, SIG_IGN);

	for (int i = 0; i < MAX_DEVICES; i++)
		dev_init(&g_devs[i]);

	load_config();
	resolve_wireview_group();

	if (g_http_enabled) {
		g_http_fd = setup_http(g_listen_desc, sizeof(g_listen_desc));
		if (g_http_fd < 0) {
			fprintf(stderr, "wireviewd: warning: network listener on %s failed: %s "
				"(retrying every %d s)\n",
				g_listen_desc, strerror(errno), LISTEN_RETRY_MS / 1000);
			wlog("WARN", "network listener on %s failed: %s (retrying every %d s)",
			     g_listen_desc, strerror(errno), LISTEN_RETRY_MS / 1000);
			deadline_in(&g_listen_retry, LISTEN_RETRY_MS);
		} else {
			printf("wireviewd: network listener ENABLED on %s; remote writes %s\n",
			       g_listen_desc, g_secret[0] ? "enabled (secret set)" : "disabled (no secret)");
		}
	} else {
		printf("wireviewd: network listener disabled (to publish: wireviewctl config set "
		       "remote_enabled=1, or remote_enabled=1 in %s)\n", CONFIG_PATH);
	}

	wlog("INFO", "wireviewd %s started; listener %s%s%s, remote writes %s, log retention %d days",
	     WIREVIEW_PKG_VERSION,
	     !g_http_enabled ? "disabled" : g_http_fd >= 0 ? "enabled" : "failed",
	     g_http_fd >= 0 ? " on " : "", g_http_fd >= 0 ? g_listen_desc : "",
	     g_secret[0] ? "enabled" : "disabled", g_log_retain_days);

	printf("wireviewd %s: starting\n", WIREVIEW_PKG_VERSION);

	/* The command socket lives for the whole run: a device disconnect
	 * no longer drops it, so clients (the GUI's long-lived connection
	 * in particular) stay connected and get RESP_NOT_CONNECTED until
	 * the device is back. */
	int sock_fd = setup_socket();
	if (sock_fd < 0)
		fprintf(stderr, "wireviewd: warning: could not create socket\n");

	struct client clients[MAX_CLIENTS];
	int num_clients = 0;

	/* next_scan is the next look for new ports; each device polls at
	 * its own next_poll. First scan: now. */
	struct timespec next_scan;

	memset(clients, 0, sizeof(clients));
	clock_gettime(CLOCK_MONOTONIC, &next_scan);

	/* Single event loop with poll(), devices present or not */
	while (running) {
		/* SIGHUP: before the poll set is built, so a replaced
		 * listener is polled from this iteration on. */
		if (g_reload_requested) {
			char msg[320];

			g_reload_requested = 0;
			reload_config("SIGHUP", msg, sizeof(msg));
		}

		/* A listener that could not be opened: try again now and
		 * then, before the poll set is built like a reload. */
		if (g_http_enabled && g_http_fd < 0 &&
		    ms_until(&g_listen_retry) <= 0) {
			g_http_fd = setup_http(g_listen_desc,
					       sizeof(g_listen_desc));
			if (g_http_fd >= 0) {
				wlog("INFO", "network listener on %s opened "
				     "on a retry", g_listen_desc);
				printf("wireviewd: network listener on %s opened "
				       "on a retry\n", g_listen_desc);
			} else {
				deadline_in(&g_listen_retry, LISTEN_RETRY_MS);
			}
		}

		if (ms_until(&next_scan) <= 0) {
			rescan(user_paths, nuser, interval_ms);
			deadline_in(&next_scan, RESCAN_MS);
			if (!running)
				break;
		}

		struct pollfd pfds[2 + MAX_CLIENTS];
		int nfds = 0;

		/* Listening socket */
		int sock_pfd_idx = -1;
		if (sock_fd >= 0) {
			sock_pfd_idx = nfds;
			pfds[nfds].fd = sock_fd;
			pfds[nfds].events = POLLIN;
			nfds++;
		}

		/* HTTP /sensors listener. Rebuilt every iteration like the
		 * rest of the set, so a reload that replaced or closed
		 * g_http_fd takes effect from the next poll. */
		int http_pfd_idx = -1;
		if (g_http_fd >= 0) {
			http_pfd_idx = nfds;
			pfds[nfds].fd = g_http_fd;
			pfds[nfds].events = POLLIN;
			nfds++;
		}

		/* Client sockets */
		int client_pfd_start = nfds;
		for (int i = 0; i < num_clients; i++) {
			pfds[nfds].fd = clients[i].fd;
			pfds[nfds].events = POLLIN;
			nfds++;
		}

		/* Time until the next scan or the next device poll ... */
		long wait_ms = ms_until(&next_scan);
		for (int i = 0; i < MAX_DEVICES; i++) {
			if (!dev_connected(&g_devs[i]))
				continue;
			long left = ms_until(&g_devs[i].next_poll);
			if (left < wait_ms)
				wait_ms = left;
		}
		/* ... or until the earliest partial request expires, or
		 * the earliest idle client is due to be closed */
		struct timespec tnow;
		clock_gettime(CLOCK_MONOTONIC, &tnow);
		for (int i = 0; i < num_clients; i++) {
			long left = clients[i].have > 0 ?
				    ms_until(&clients[i].req_deadline) :
				    client_idle_left(&clients[i], &tnow);
			if (left < wait_ms)
				wait_ms = left;
		}
		/* ... or until the listener is to be retried */
		if (g_http_enabled && g_http_fd < 0) {
			long left = ms_until(&g_listen_retry);
			if (left < wait_ms)
				wait_ms = left;
		}
		if (wait_ms < 0) wait_ms = 0;

		int ret = poll(pfds, nfds, (int)wait_ms);
		if (ret < 0) {
			/* revents are not valid after a failed poll(). EINTR
			 * is a signal (SIGTERM ends the loop via running);
			 * anything else is unexpected, so do not spin on it. */
			if (errno != EINTR) {
				fprintf(stderr, "wireviewd: poll: %s\n", strerror(errno));
				usleep(100000);
			}
			continue;
		}

		/* Serve an HTTP /sensors request. The listener is still the
		 * polled one here: only the client requests below (and the
		 * SIGHUP check above) can replace it. */
		if (http_pfd_idx >= 0 &&
		    (pfds[http_pfd_idx].revents & POLLIN))
			http_handle(g_http_fd);

		/* Handle client requests (a device that is absent answers
		 * RESP_NOT_CONNECTED). Walk backwards: removing client i
		 * swaps the last client into slot i, and that one has
		 * already been handled, so slot i is never re-read against
		 * the removed client's revents. New clients are accepted
		 * only after this loop. */
		for (int i = num_clients - 1; i >= 0; i--) {
			int idx = client_pfd_start + i;
			if (idx >= nfds || !pfds[idx].revents)
				continue;
			int drop = 0;
			if (pfds[idx].revents & POLLIN)
				drop = client_read(&clients[i]) < 0;
			if (drop || (pfds[idx].revents &
				     (POLLHUP | POLLERR)))
				client_remove(clients, &num_clients, i);
		}

		/* Drop clients sitting on an incomplete request, and close
		 * the ones idle for CLIENT_IDLE_S */
		clock_gettime(CLOCK_MONOTONIC, &tnow);
		for (int i = 0; i < num_clients; ) {
			if (clients[i].have > 0 &&
			    ms_until(&clients[i].req_deadline) <= 0) {
				wlog("WARN", "socket client uid %ld: request incomplete after %d ms (%zu bytes), disconnecting",
				     client_uid(&clients[i]),
				     CLIENT_REQ_TIMEOUT_MS,
				     clients[i].have);
				client_remove(clients, &num_clients, i);
				continue;
			}
			if (client_idle_left(&clients[i], &tnow) <= 0) {
				wlog("INFO", "socket client uid %ld: idle for %ld s, disconnecting",
				     client_uid(&clients[i]),
				     ts_diff_ms(&tnow, &clients[i].last_active) / 1000);
				client_remove(clients, &num_clients, i);
				continue;
			}
			i++;
		}

		/* Accept a new client. With every slot taken, it replaces
		 * the client idle longest; it is refused (status 1) only
		 * if every client is mid-request or holds a handover. */
		if (sock_pfd_idx >= 0 && (pfds[sock_pfd_idx].revents & POLLIN)) {
			int new_fd = accept4(sock_fd, NULL, NULL,
					     SOCK_NONBLOCK | SOCK_CLOEXEC);
			if (new_fd >= 0 && num_clients == MAX_CLIENTS) {
				int v = client_evict_pick(clients, num_clients,
							  &tnow);
				if (v >= 0) {
					wlog("INFO", "socket client uid %ld: idle for %ld s, disconnecting to make room (%d clients)",
					     client_uid(&clients[v]),
					     ts_diff_ms(&tnow, &clients[v].last_active) / 1000,
					     MAX_CLIENTS);
					client_remove(clients, &num_clients, v);
				}
			}
			if (new_fd >= 0) {
				if (num_clients < MAX_CLIENTS) {
					client_init(&clients[num_clients++],
						    new_fd);
				} else {
					send_response(new_fd, RESP_ERROR,
						      NULL, 0);
					close(new_fd);
				}
			}
		}

		/* Sensor polls of the devices that are due. A device that
		 * fails is disconnected; look for it again in 2 s. */
		for (int i = 0; i < MAX_DEVICES; i++) {
			struct wv_device *d = &g_devs[i];

			if (!dev_connected(d) || ms_until(&d->next_poll) > 0)
				continue;
			if (poll_device(d, interval_ms) < 0) {
				struct timespec soon;

				deadline_in(&soon, 2000);
				if (ts_diff_ms(&soon, &next_scan) < 0)
					next_scan = soon;
			}
		}
	}

	/* Cleanup */
	for (int i = 0; i < num_clients; i++) {
		if (clients[i].fd >= 0) close(clients[i].fd);
	}
	cleanup_socket(sock_fd);

	for (int i = 0; i < MAX_DEVICES; i++)
		if (g_devs[i].used)
			dev_release(&g_devs[i]);

	if (g_http_fd >= 0)
		close(g_http_fd);

	printf("wireviewd: stopped\n");
	return 0;
}
